#include "movie-writer.h"

#import <AVFoundation/AVFoundation.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace {
constexpr double soundRate = 48000;
constexpr CMTimeScale pictureScale = 90000;
// How far a sound buffer's timestamp may stray from where the one before it ended before that
// counts as a gap or an overlap. A device's timestamps jitter by a few milliseconds.
constexpr qint64 jitter = qint64(soundRate * .02);
// A device's clock runs a little fast or slow of the host's. Once the sound has strayed this far
// on average, each buffer is stretched or squeezed by up to this share until it is back: a change
// of pitch nobody hears, and more than any device needs.
constexpr double straying = soundRate * .001, stretch = .003;
// A picture still for this long is repeated, from this far back: the real next one is stamped
// when it was drawn, a little before it arrives.
constexpr double stillAfter = 1, repeatFrom = .25;
// The least time a picture lasts, for one that arrives after its place was taken.
constexpr CMTime shortest = {1, 600, kCMTimeFlags_Valid, 0};

template <typename Ref> class Held {
  public:
    Held() = default;
    explicit Held(Ref ref) : ref(ref) {
        if (ref)
            CFRetain(ref);
    }
    static Held adopt(Ref ref) {
        Held held;
        held.ref = ref;
        return held;
    }
    Held(Held &&other) noexcept : ref(std::exchange(other.ref, nullptr)) {}
    Held &operator=(Held other) noexcept {
        std::swap(ref, other.ref);
        return *this;
    }
    ~Held() {
        if (ref)
            CFRelease(ref);
    }
    Ref get() const { return ref; }
    explicit operator bool() const { return ref != nullptr; }

  private:
    Ref ref = nullptr;
};

QString describe(NSError *error) {
    return QString::fromNSString(error.localizedDescription ?: @"unknown error");
}

NSArray<AVMetadataItem *> *trackName(NSString *name) {
    // Written as ©nam, the one of QuickTime's names that FFmpeg reads as a track's title. The
    // common title is not written at all, and the track name (`name`) reads as something else.
    AVMutableMetadataItem *item = [AVMutableMetadataItem metadataItem];
    item.identifier = AVMetadataIdentifierQuickTimeUserDataFullName;
    item.value = name;
    item.extendedLanguageTag = @"und";
    return @[ item ];
}

// A track of pictures that each last until the next.
struct PictureTrack {
    AVAssetWriterInput *input = nil;
    AVAssetWriterInputPixelBufferAdaptor *adaptor = nil;
    QSize size;
    Held<CVPixelBufferRef> newest;
    // The time of the last picture written, from the movie's start.
    std::optional<CMTime> last;
    // The newest picture the encoder had no room for: the next chance writes it.
    bool owed = false;

    void prepare(NSString *name, int bitRate) {
        NSDictionary *settings = @{
            AVVideoCodecKey : AVVideoCodecTypeH264,
            AVVideoWidthKey : @(size.width()),
            AVVideoHeightKey : @(size.height()),
            // Said outright. A Mac's own screens are wider than sRGB, and a reader left to guess
            // the matrix of an untagged video shifts every colour in it.
            AVVideoColorPropertiesKey : @{
                AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
                AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
                AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2,
            },
            AVVideoCompressionPropertiesKey : @{
                AVVideoAverageBitRateKey : @(bitRate),
                AVVideoProfileLevelKey : AVVideoProfileLevelH264HighAutoLevel,
                // Turin's import takes packet order for the order pictures show in.
                AVVideoAllowFrameReorderingKey : @NO,
                // Seeking in the editor decodes from the key frame before.
                AVVideoMaxKeyFrameIntervalDurationKey : @1,
            },
        };
        input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo
                                                   outputSettings:settings];
        input.expectsMediaDataInRealTime = YES;
        input.mediaTimeScale = pictureScale;
        input.metadata = trackName(name);
        adaptor = [AVAssetWriterInputPixelBufferAdaptor
            assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input
                                       sourcePixelBufferAttributes:nil];
    }

    // Writes the newest picture from `at`, or from the first free moment after it.
    void write(CMTime at) {
        if (last)
            at = CMTimeMaximum(at, CMTimeAdd(*last, shortest));
        at = CMTimeConvertScale(at, pictureScale, kCMTimeRoundingMethod_RoundHalfAwayFromZero);
        if (last && CMTimeCompare(at, *last) <= 0)
            return;
        owed = !input.readyForMoreMediaData ||
               ![adaptor appendPixelBuffer:newest.get() withPresentationTime:at];
        if (!owed)
            last = at;
    }
};

// `count` frames of `data` drawn out, or in, to `wanted`.
std::vector<int16_t> stretched(const int16_t *data, qint64 count, qint64 wanted, int channels) {
    std::vector<int16_t> frames(size_t(wanted) * size_t(channels));
    const double step = double(count - 1) / double(std::max<qint64>(wanted - 1, 1));
    for (qint64 i = 0; i < wanted; i++) {
        const double at = double(i) * step;
        const qint64 from = std::min(qint64(at), count - 2);
        for (int channel = 0; channel < channels; channel++) {
            const int16_t *pair = data + from * channels + channel;
            frames[size_t(i * channels + channel)] =
                int16_t(std::lround(pair[0] + (pair[channels] - pair[0]) * (at - double(from))));
        }
    }
    return frames;
}

// A track of sound at 48 kHz, one or two channels.
struct SoundTrack {
    AVAssetWriterInput *input = nil;
    AVAudioFormat *format = nil;
    AVAudioConverter *converter = nil;
    // Samples written or waiting, from the movie's start.
    qint64 length = 0;
    // How far the timestamps have lately been ahead of `length`, in samples.
    double ahead = 0;
    // The movie's length in samples, once it has an end.
    std::optional<qint64> limit;
    // How far into the movie the device has been heard, by its timestamps.
    qint64 through = 0;
    std::deque<Held<CMSampleBufferRef>> waiting;
    bool heard = false;

    void prepare(NSString *name) {
        // Lossless: AAC starts with a few milliseconds of its own that readers of an unfinished
        // movie don't know to skip.
        input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio
                                                   outputSettings:@{
                                                       AVFormatIDKey : @(kAudioFormatAppleLossless),
                                                       AVSampleRateKey : @(soundRate),
                                                       AVNumberOfChannelsKey : @(format.channelCount),
                                                       AVEncoderBitDepthHintKey : @16,
                                                   }];
        input.expectsMediaDataInRealTime = YES;
        input.metadata = trackName(name);
    }

    // `samples` as this track holds them; nil when they can't be read. A device's format may
    // change under a recording, as a headset's does when its microphone opens.
    AVAudioPCMBuffer *convert(CMSampleBufferRef samples) {
        CMFormatDescriptionRef description = CMSampleBufferGetFormatDescription(samples);
        const AVAudioFrameCount frames = AVAudioFrameCount(CMSampleBufferGetNumSamples(samples));
        if (!description || !frames)
            return nil;
        AVAudioFormat *from = [[AVAudioFormat alloc] initWithCMAudioFormatDescription:description];
        if (!from)
            return nil;
        AVAudioPCMBuffer *source = [[AVAudioPCMBuffer alloc] initWithPCMFormat:from
                                                                 frameCapacity:frames];
        source.frameLength = frames;
        if (!source || CMSampleBufferCopyPCMDataIntoAudioBufferList(
                           samples, 0, int32_t(frames), source.mutableAudioBufferList) != noErr)
            return nil;
        if (!format)
            format = [[AVAudioFormat alloc]
                initWithCommonFormat:AVAudioPCMFormatInt16
                          sampleRate:soundRate
                            channels:std::min<AVAudioChannelCount>(from.channelCount, 2)
                         interleaved:YES];
        if (!converter || ![converter.inputFormat isEqual:from]) {
            converter = [[AVAudioConverter alloc] initFromFormat:from toFormat:format];
            converter.primeMethod = AVAudioConverterPrimeMethod_None;
            // An interface's further inputs are other microphones, not more of this one. A mono
            // device plays on both sides of a track that has two.
            NSMutableArray<NSNumber *> *map = [NSMutableArray array];
            for (AVAudioChannelCount channel = 0; channel < format.channelCount; ++channel)
                [map addObject:@(std::min(channel, from.channelCount - 1))];
            converter.channelMap = map;
        }
        const auto capacity = AVAudioFrameCount(std::ceil(frames * soundRate / from.sampleRate)) + 64;
        AVAudioPCMBuffer *converted = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format
                                                                    frameCapacity:capacity];
        __block BOOL given = NO;
        NSError *error = nil;
        const AVAudioConverterOutputStatus status =
            [converter convertToBuffer:converted
                                 error:&error
                    withInputFromBlock:^AVAudioBuffer *(AVAudioPacketCount,
                                                        AVAudioConverterInputStatus *have) {
                      *have = given ? AVAudioConverterInputStatus_NoDataNow
                                    : AVAudioConverterInputStatus_HaveData;
                      return std::exchange(given, YES) ? nil : source;
                    }];
        return status == AVAudioConverterOutputStatus_Error ? nil : converted;
    }

    // Adds `count` frames from `data`, or of silence without any, at the end, up to the limit.
    void add(const int16_t *data, qint64 count) {
        if (limit)
            count = std::min(count, *limit - length);
        while (count > 0) {
            // A long silence goes in pieces.
            const qint64 part = std::min<qint64>(count, qint64(soundRate));
            const size_t bytes = size_t(part) * format.channelCount * sizeof(int16_t);
            CMBlockBufferRef block = nullptr;
            CMSampleBufferRef buffer = nullptr;
            if (CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, bytes, nullptr, nullptr, 0,
                                                   bytes, kCMBlockBufferAssureMemoryNowFlag,
                                                   &block) != noErr)
                return;
            const auto held = Held<CMBlockBufferRef>::adopt(block);
            if (data)
                CMBlockBufferReplaceDataBytes(data, block, 0, bytes);
            else
                CMBlockBufferFillDataBytes(0, block, 0, bytes);
            if (CMAudioSampleBufferCreateReadyWithPacketDescriptions(
                    nullptr, block, format.formatDescription, part,
                    CMTimeMake(length, CMTimeScale(soundRate)), nullptr, &buffer) != noErr)
                return;
            waiting.push_back(Held<CMSampleBufferRef>::adopt(buffer));
            length += part;
            count -= part;
            if (data)
                data += part * format.channelCount;
        }
        pump();
    }

    // Places `converted`, whose first sample was heard `at` seconds into the movie.
    void place(AVAudioPCMBuffer *converted, double at) {
        const int16_t *data = converted.int16ChannelData[0];
        const int channels = int(format.channelCount);
        qint64 count = converted.frameLength;
        const qint64 from = std::llround(at * soundRate);
        through = std::max(through, from + count);
        // Heard after the end: not in the movie, even where a drifting track has room left.
        if (limit)
            count = std::clamp<qint64>(*limit - from, 0, count);
        if (count == 0)
            return;
        const qint64 off = from - length;
        // The first samples go exactly where they belong, and so do those after a real gap.
        if (length == 0 || std::abs(off) > jitter) {
            ahead = 0;
            if (off > 0) {
                add(nullptr, off);
            } else {
                const qint64 skipped = std::min(-off, count);
                data += skipped * channels;
                count -= skipped;
            }
            return add(data, count);
        }
        ahead += (double(off) - ahead) * .1;
        const double most = std::max(1., double(count) * stretch);
        const qint64 change = std::llround(std::clamp(ahead, -most, most));
        if (std::abs(ahead) < straying || count < 2 || count + change < 2)
            return add(data, count);
        add(stretched(data, count, count + change, channels).data(), count + change);
        ahead -= double(change);
    }

    void pump() {
        while (input && !waiting.empty() && input.readyForMoreMediaData) {
            if (![input appendSampleBuffer:waiting.front().get()])
                return;
            waiting.pop_front();
        }
    }
};
} // namespace

struct MovieWriter::State : std::enable_shared_from_this<MovieWriter::State> {
    dispatch_queue_t queue = nil;
    QString path;
    Sources sources;
    AVAssetWriter *writer = nil;
    PictureTrack screen, camera;
    SoundTrack microphone, desktop;
    std::optional<CMTime> start, stop;

    double seconds(CMTime at) const { return CMTimeGetSeconds(CMTimeSubtract(at, *start)); }
    bool writing() const { return start && writer.status == AVAssetWriterStatusWriting; }

    // Keeps `picture` as the track's newest, and writes it when it falls in the movie.
    void show(PictureTrack &track, CVPixelBufferRef picture, CMTime at) {
        if (stop && CMTimeCompare(at, *stop) >= 0)
            return;
        track.newest = Held(picture);
        if (writing())
            track.write(CMTimeMaximum(CMTimeSubtract(at, *start), kCMTimeZero));
    }

    template <typename Each> void eachSound(Each each) {
        if (sources.microphone)
            each(microphone);
        if (sources.desktop)
            each(desktop);
    }
    template <typename Each> void eachPicture(Each each) {
        each(screen);
        if (sources.camera)
            each(camera);
    }

    // Ends every track where the movie does, then closes the file. The encoders take what is
    // left as they find room, for as many rounds as `patience`.
    void complete(int patience, std::function<void(const QString &)> done) {
        const CMTime length = CMTimeSubtract(*stop, *start);
        // A picture this close to the end needs none to hold it until then.
        const CMTime final = CMTimeMaximum(CMTimeSubtract(length, CMTimeMake(1, 60)), kCMTimeZero);
        bool waiting = false;
        if (writing()) {
            eachSound([&](SoundTrack &track) {
                track.pump();
                waiting |= !track.waiting.empty();
            });
            eachPicture([&](PictureTrack &track) {
                if (track.owed || !track.last || CMTimeCompare(*track.last, final) < 0)
                    track.write(final);
                waiting |= track.owed;
            });
        }
        if (waiting && patience > 0) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC), queue,
                           [self = shared_from_this(), patience, done = std::move(done)] {
                               self->complete(patience - 1, done);
                           });
            return;
        }
        // The movie is closed with what it has all the same, and the user told.
        const QString late = waiting ? QStringLiteral("this Mac couldn't write its end fast enough") : QString();
        if (!writing())
            return done(writer.error ? describe(writer.error) : QStringLiteral("nothing was written"));
        [writer endSessionAtSourceTime:length];
        eachPicture([](PictureTrack &track) { [track.input markAsFinished]; });
        eachSound([](SoundTrack &track) { [track.input markAsFinished]; });
        [writer finishWritingWithCompletionHandler:[self = shared_from_this(), late,
                                                    done = std::move(done)] {
            dispatch_async(self->queue, [self, late, done] {
                done(self->writer.status == AVAssetWriterStatusCompleted ? late
                                                                         : describe(self->writer.error));
            });
        }];
    }
};

MovieWriter::MovieWriter(dispatch_queue_t queue, const QString &path, QSize screen, Sources sources)
    : state(std::make_shared<State>()) {
    state->queue = queue;
    state->path = path;
    state->sources = sources;
    state->screen.size = screen;
    // What the system mixes is stereo, whether anything plays by the time the file is made or not.
    state->desktop.format = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16
                                                             sampleRate:soundRate
                                                               channels:2
                                                            interleaved:YES];
}

MovieWriter::~MovieWriter() {
    // Never begun: there is nothing in the file.
    if (state->writer.status == AVAssetWriterStatusWriting && !state->start)
        [state->writer cancelWriting];
}

void MovieWriter::showScreen(CVPixelBufferRef picture, CMTime at) {
    state->show(state->screen, picture, at);
}

void MovieWriter::showCamera(CVPixelBufferRef picture, CMTime at) {
    if (state->camera.size.isEmpty())
        // The encoder takes even sides only.
        state->camera.size = {int(CVPixelBufferGetWidth(picture)) / 2 * 2,
                              int(CVPixelBufferGetHeight(picture)) / 2 * 2};
    state->show(state->camera, picture, at);
}

void MovieWriter::hear(Sound sound, CMSampleBufferRef samples) {
    SoundTrack &track = sound == Sound::Microphone ? state->microphone : state->desktop;
    AVAudioPCMBuffer *converted = track.convert(samples);
    if (!converted)
        return;
    track.heard = true;
    if (state->writing())
        track.place(converted, state->seconds(CMSampleBufferGetPresentationTimeStamp(samples)));
}

QString MovieWriter::missing() const {
    if (!state->screen.newest)
        return QStringLiteral("screen");
    if (state->sources.camera && !state->camera.newest)
        return QStringLiteral("camera");
    if (state->sources.microphone && !state->microphone.heard)
        return QStringLiteral("microphone");
    return {};
}

QString MovieWriter::open() {
    NSError *error = nil;
    state->writer = [[AVAssetWriter alloc] initWithURL:[NSURL fileURLWithPath:state->path.toNSString()]
                                              fileType:AVFileTypeQuickTimeMovie
                                                 error:&error];
    if (!state->writer)
        return describe(error);
    state->writer.movieFragmentInterval = CMTimeMake(2, 1);
    // About a tenth of a bit for each pixel of 60 pictures a second keeps text sharp while it
    // scrolls. A still screen takes next to nothing whatever this says.
    const auto rate = [](QSize size) {
        return int(std::clamp(size.width() * double(size.height()) * 60 * .1, 4e6, 5e7));
    };
    state->screen.prepare(@"Screen", rate(state->screen.size));
    if (state->sources.camera)
        state->camera.prepare(@"Camera", 6'000'000);
    if (state->sources.microphone)
        state->microphone.prepare(@"Microphone");
    if (state->sources.desktop)
        state->desktop.prepare(@"Desktop");
    // Turin's import takes the tracks of a kind in this order.
    for (AVAssetWriterInput *input :
         {state->screen.input, state->camera.input, state->microphone.input, state->desktop.input})
        if (input) {
            if (![state->writer canAddInput:input])
                return QStringLiteral("macOS can't record in this format");
            [state->writer addInput:input];
        }
    // Now, so that begin() has nothing to wait for.
    if (![state->writer startWriting])
        return describe(state->writer.error);
    [state->writer startSessionAtSourceTime:kCMTimeZero];
    return {};
}

void MovieWriter::begin(CMTime at) {
    state->start = at;
    state->eachPicture([](PictureTrack &track) { track.write(kCMTimeZero); });
}

bool MovieWriter::begun() const { return state->start.has_value(); }

void MovieWriter::tick(CMTime now) {
    if (!state->writing() || state->stop)
        return;
    const CMTime at = CMTimeSubtract(now, *state->start);
    state->eachPicture([&](PictureTrack &track) {
        if (track.owed)
            track.write(at);
        else if (track.last && CMTimeGetSeconds(CMTimeSubtract(at, *track.last)) > stillAfter)
            track.write(CMTimeSubtract(at, CMTimeMakeWithSeconds(repeatFrom, pictureScale)));
    });
    state->eachSound([](SoundTrack &track) { track.pump(); });
}

void MovieWriter::end(CMTime at) {
    if (!state->start || state->stop)
        return;
    state->stop = CMTimeMaximum(at, *state->start);
    const qint64 limit = std::llround(state->seconds(*state->stop) * soundRate);
    state->eachSound([&](SoundTrack &track) { track.limit = limit; });
}

bool MovieWriter::settled() const {
    bool all = true;
    state->eachSound([&](SoundTrack &track) { all &= track.limit && track.through >= *track.limit; });
    return all;
}

void MovieWriter::finish(std::function<void(const QString &)> done) {
    // A device that fell silent, or never made a sound, still has a track as long as the movie.
    state->eachSound([](SoundTrack &track) { track.add(nullptr, *track.limit - track.length); });
    state->complete(500, std::move(done));
}

QString MovieWriter::failure() const {
    return state->writer.status == AVAssetWriterStatusFailed ? describe(state->writer.error) : QString();
}
