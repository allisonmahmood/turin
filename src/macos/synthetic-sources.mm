// A recording's sources made up, for tests. See capture-sources.h.
#include "capture-sources.h"
#include "recording-layout.h"
#include <cmath>
#include <vector>
#import <AVFoundation/AVFoundation.h>

namespace {
constexpr double rate = 48000;
constexpr int picturesPerSecond = 30, soundFrames = int(rate / picturesPerSecond);

class SyntheticSources final : public CaptureSources,
                               public std::enable_shared_from_this<SyntheticSources> {
  public:
    SyntheticSources(dispatch_queue_t queue, const RecordRequest &request)
        : queue(queue), request(request) {}
    ~SyntheticSources() override { stop(); }

    void start(Events events) override {
        writer = events.sized(encodedArea(request).size(), 0);
        if (!writer)
            return;
        timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
        dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / picturesPerSecond, 0);
        const std::weak_ptr<SyntheticSources> weak = weak_from_this();
        dispatch_source_set_event_handler(timer, ^{
          if (const auto self = weak.lock())
              self->deliver();
        });
        dispatch_resume(timer);
    }

    void stop() override {
        if (timer)
            dispatch_source_cancel(timer);
        timer = nil;
        writer.reset();
    }

  private:
    void deliver() {
        const CMTime now = CMClockGetTime(CMClockGetHostTimeClock());
        CVPixelBufferRef screen = draw(encodedArea(request).size(), 40);
        writer->showScreen(screen, now);
        CVPixelBufferRelease(screen);
        if (!request.camera.isEmpty()) {
            CVPixelBufferRef camera = draw({640, 480}, 90);
            writer->showCamera(camera, now);
            CVPixelBufferRelease(camera);
        }
        if (!request.mic.isEmpty())
            tone(MovieWriter::Sound::Microphone, now, 1, 660);
        if (request.desktopAudio)
            tone(MovieWriter::Sound::Desktop, now, 2, 440);
        ++count;
    }

    // Bars that move with every picture.
    CVPixelBufferRef draw(QSize size, int shade) const {
        CVPixelBufferRef pixels = nullptr;
        CVPixelBufferCreate(nullptr, size_t(size.width()), size_t(size.height()),
                            kCVPixelFormatType_32BGRA,
                            (__bridge CFDictionaryRef) @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}},
                            &pixels);
        CVPixelBufferLockBaseAddress(pixels, 0);
        auto *row = static_cast<uint32_t *>(CVPixelBufferGetBaseAddress(pixels));
        const size_t stride = CVPixelBufferGetBytesPerRow(pixels) / 4;
        std::vector<uint32_t> line(size_t(size.width()));
        for (size_t x = 0; x < line.size(); x++) {
            const uint32_t light = ((x + count * 8) / 64) % 2 ? 200 : uint32_t(shade);
            line[x] = 0xff000000 | light << 16 | (light / 2 + 60) << 8 | (255 - light);
        }
        for (int y = 0; y < size.height(); y++, row += stride)
            std::copy(line.begin(), line.end(), row);
        CVPixelBufferUnlockBaseAddress(pixels, 0);
        return pixels;
    }

    // The thirtieth of a second of sound that ends at `now`, following on from the last.
    void tone(MovieWriter::Sound sound, CMTime now, int channels, double pitch) {
        AVAudioFormat *format =
            [[AVAudioFormat alloc] initStandardFormatWithSampleRate:rate
                                                           channels:AVAudioChannelCount(channels)];
        AVAudioPCMBuffer *buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format
                                                                frameCapacity:soundFrames];
        buffer.frameLength = soundFrames;
        for (int i = 0; i < soundFrames; i++)
            for (int channel = 0; channel < channels; channel++)
                buffer.floatChannelData[channel][i] =
                    float(.2 * std::sin(2 * M_PI * pitch * double(count * soundFrames + i) / rate));
        const CMSampleTimingInfo timing{CMTimeMake(1, int32_t(rate)),
                                        CMTimeSubtract(now, CMTimeMake(soundFrames, int32_t(rate))),
                                        kCMTimeInvalid};
        CMSampleBufferRef samples = nullptr;
        CMSampleBufferCreate(nullptr, nullptr, false, nullptr, nullptr, format.formatDescription,
                             soundFrames, 1, &timing, 0, nullptr, &samples);
        if (CMSampleBufferSetDataBufferFromAudioBufferList(samples, nullptr, nullptr, 0,
                                                           buffer.audioBufferList) == noErr)
            writer->hear(sound, samples);
        CFRelease(samples);
    }

    dispatch_queue_t queue;
    const RecordRequest request;
    std::shared_ptr<MovieWriter> writer;
    dispatch_source_t timer = nil;
    size_t count = 0;
};
} // namespace

std::shared_ptr<CaptureSources> syntheticSources(dispatch_queue_t queue, const RecordRequest &request) {
    return std::make_shared<SyntheticSources>(queue, request);
}
