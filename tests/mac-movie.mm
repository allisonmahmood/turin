// The movie a Mac recording is written to (src/macos/movie-writer.*), fed by hand and read back
// with FFmpeg, as Turin's import does. Nothing is captured and no device is opened.
#include "capture-sources.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#import <AVFoundation/AVFoundation.h>
#include <cmath>
#include <functional>
#include <memory>

namespace {
// Where the host clock stands when the movie begins: nothing may depend on it being near zero.
constexpr double epoch = 86400.25;
constexpr double length = 6;

CMTime hostTime(double movieTime) { return CMTimeMakeWithSeconds(epoch + movieTime, 1'000'000'000); }

// One flat grey picture. The writer keeps no more of it than it needs.
CVPixelBufferRef picture(QSize size, int grey) {
    CVPixelBufferRef pixels = nullptr;
    CVPixelBufferCreate(nullptr, size_t(size.width()), size_t(size.height()), kCVPixelFormatType_32BGRA,
                        (__bridge CFDictionaryRef) @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}},
                        &pixels);
    CVPixelBufferLockBaseAddress(pixels, 0);
    memset(CVPixelBufferGetBaseAddress(pixels), grey,
           CVPixelBufferGetBytesPerRow(pixels) * size_t(size.height()));
    CVPixelBufferUnlockBaseAddress(pixels, 0);
    return pixels;
}

// `frames` of a device's sound, 32-bit float and planar as ScreenCaptureKit gives it: a tone
// wherever `loud` says so of a moment in the movie, silence elsewhere.
CMSampleBufferRef sound(double at, int frames, double rate, int channels, double realRate,
                        const std::function<bool(double)> &loud) {
    AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:rate
                                                                           channels:AVAudioChannelCount(channels)];
    AVAudioPCMBuffer *buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format
                                                            frameCapacity:AVAudioFrameCount(frames)];
    buffer.frameLength = AVAudioFrameCount(frames);
    for (int i = 0; i < frames; i++) {
        const double moment = at + i / realRate;
        for (int channel = 0; channel < channels; channel++)
            buffer.floatChannelData[channel][i] =
                loud(moment) ? float(.5 * std::sin(2 * M_PI * 1000 * moment)) : 0;
    }
    CMSampleBufferRef samples = nullptr;
    const CMSampleTimingInfo timing{CMTimeMake(1, int32_t(rate)), hostTime(at), kCMTimeInvalid};
    CMSampleBufferCreate(nullptr, nullptr, false, nullptr, nullptr, format.formatDescription, frames, 1,
                         &timing, 0, nullptr, &samples);
    CMSampleBufferSetDataBufferFromAudioBufferList(samples, nullptr, nullptr, 0,
                                                   buffer.audioBufferList);
    return samples;
}

QByteArray run(const QString &program, const QStringList &args) {
    QProcess process;
    process.start(program, args);
    if (!process.waitForFinished(30000) || process.exitCode() != 0)
        qWarning() << program << process.errorString() << process.readAllStandardError();
    return process.readAllStandardOutput();
}

// The moments a track of the movie turns loud, in seconds.
QList<double> onsets(const QString &movie, int track) {
    const QByteArray pcm = run("ffmpeg", {"-v", "error", "-i", movie, "-map", QString("0:a:%1").arg(track),
                                          "-af", "aresample=async=1:first_pts=0", "-ac", "1", "-ar", "48000",
                                          "-f", "s16le", "pipe:1"});
    const auto *samples = reinterpret_cast<const int16_t *>(pcm.constData());
    QList<double> found;
    double quietSince = -1;
    for (qsizetype i = 0; i < pcm.size() / 2; i++)
        if (std::abs(samples[i]) > 3000) {
            if (i / 48000. - quietSince > .05)
                found << i / 48000.;
            quietSince = i / 48000.;
        }
    return found;
}

// The grey a video track shows at each thirtieth of a second.
QList<int> greys(const QString &movie, int track) {
    const QByteArray pixels = run("ffmpeg", {"-v", "error", "-i", movie, "-map", QString("0:v:%1").arg(track),
                                             "-vf", "fps=30:start_time=0,scale=1:1,format=gray", "-f",
                                             "rawvideo", "pipe:1"});
    QList<int> shown;
    for (const char grey : pixels)
        shown << uchar(grey);
    return shown;
}
} // namespace

class MacMovie : public QObject {
    Q_OBJECT
  private slots:
    // Two claps 3.7 seconds apart, seen and heard. Between them the screen stands still, the
    // microphone drops out, and its clock, which claims 44.1 kHz, runs a thousandth fast.
    void everyTrackKeepsTime_data() {
        QTest::addColumn<int>("packet");
        QTest::newRow("small packets") << 512;
        QTest::newRow("large packets") << 4096;
    }
    void everyTrackKeepsTime() {
        QFETCH(int, packet);
        QTemporaryDir directory;
        const QString path = directory.filePath("movie.mov");
        const QSize screenSize(1280, 720), cameraSize(640, 480);
        const auto clap = [](double at) { return (at >= 1 && at < 1.1) || (at >= 4.7 && at < 4.8); };
        dispatch_queue_t queue = dispatch_queue_create("test", DISPATCH_QUEUE_SERIAL);
        auto *writer = new MovieWriter(queue, path, screenSize, {true, true, true});
        __block QString opened;
        const auto finished = std::make_shared<QString>("never finished");
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        const auto show = [&](bool camera, double at, int grey) {
            CVPixelBufferRef pixels = picture(camera ? cameraSize : screenSize, grey);
            dispatch_sync(queue, ^{
                camera ? writer->showCamera(pixels, hostTime(at)) : writer->showScreen(pixels, hostTime(at));
            });
            CVPixelBufferRelease(pixels);
        };
        constexpr double micRate = 44100, micReal = micRate * 1.001;
        double micAt = -.5, desktopAt = -.5;
        const auto hearUntil = [&](double until) {
            for (; micAt < until; micAt += packet / micReal) {
                if (micAt > 2 && micAt < 2.6) // unplugged, nearly
                    continue;
                CMSampleBufferRef samples = sound(micAt, packet, micRate, 1, micReal, clap);
                dispatch_sync(queue, ^{ writer->hear(MovieWriter::Sound::Microphone, samples); });
                CFRelease(samples);
            }
            for (; desktopAt < until; desktopAt += .02) {
                CMSampleBufferRef samples = sound(desktopAt, 960, 48000, 2, 48000, clap);
                dispatch_sync(queue, ^{ writer->hear(MovieWriter::Sound::Desktop, samples); });
                CFRelease(samples);
            }
        };
        dispatch_sync(queue, ^{ opened = writer->missing(); });
        QCOMPARE(opened, QString("screen"));
        show(false, -.4, 200); // the countdown's time: none of this is in the movie
        show(true, -.4, 40);
        hearUntil(-.1);
        dispatch_sync(queue, ^{ opened = writer->missing() + writer->open(); });
        QCOMPARE(opened, QString());
        dispatch_sync(queue, ^{ writer->begin(hostTime(0)); });
        // The last thing to change before the movie began, which only arrives now. Nothing else
        // happens for a second: the movie must not go on showing what was there before it.
        show(false, -.01, 40);
        for (int step = 1; step < int(length * 10); step++) {
            const double at = step / 10.;
            hearUntil(at);
            if (std::abs(at - 1) < .01 || std::abs(at - 4.7) < .01) {
                show(false, at, 220);
                show(true, at, 220);
            } else if (std::abs(at - 1.1) < .01 || std::abs(at - 4.8) < .01) {
                show(false, at, 40);
                show(true, at, 40);
            }
            dispatch_sync(queue, ^{ writer->tick(hostTime(at)); });
            QTest::qWait(5); // the encoder keeps up with real time, not with this loop
        }
        __block bool settled = true;
        dispatch_sync(queue, ^{
            writer->end(hostTime(length));
            settled = writer->settled();
        });
        QVERIFY(!settled); // sound from before the end is still on its way
        show(false, length + .01, 220); // after the end: not in the movie
        hearUntil(length + .2);
        dispatch_sync(queue, ^{
            settled = writer->settled();
            writer->finish([finished, done](const QString &problem) {
                *finished = problem;
                dispatch_semaphore_signal(done);
            });
        });
        QVERIFY(settled);
        QCOMPARE(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)), 0);
        dispatch_sync(queue, ^{ delete writer; });
        QCOMPARE(*finished, QString());

        const auto probed = QJsonDocument::fromJson(
            run("ffprobe", {"-v", "error", "-show_streams", "-show_format", "-of", "json", path}));
        QStringList names;
        for (const QJsonValue &stream : probed["streams"].toArray()) {
            names << stream[u"tags"][u"title"].toString();
            QVERIFY2(std::abs(stream[u"duration"].toString().toDouble() - length) < .034,
                     qPrintable(names.last() + " lasts " + stream[u"duration"].toString()));
            QVERIFY(std::abs(stream[u"start_time"].toString().toDouble()) < .001);
            if (stream[u"codec_type"] == "video") {
                QCOMPARE(stream[u"has_b_frames"].toInt(), 0);
                QCOMPARE(stream[u"color_space"].toString(), QString("bt709"));
            }
        }
        QCOMPARE(names, (QStringList{"Screen", "Camera", "Microphone", "Desktop"}));
        // Between the claps the microphone's clock has gained three and a half milliseconds.
        for (const int track : {0, 1}) {
            const QList<double> heard = onsets(path, track);
            qInfo() << (track ? "desktop" : "microphone") << heard;
            QCOMPARE(heard.size(), 2);
            QVERIFY(std::abs(heard[0] - 1) < .008 && std::abs(heard[1] - 4.7) < .008); // a quarter of a picture
            const QList<int> shown = greys(path, track);
            // The last picture's packet may claim to last past the end, which the stream's own
            // length, checked above, is what Turin goes by.
            QVERIFY(shown.size() >= int(length * 30));
            for (qsizetype frame = 0; frame < int(length * 30); frame++) {
                const double at = frame / 30.;
                // The first frame may show what was there as the movie began.
                if (frame > 0 && std::abs(at - 1) > .04 && std::abs(at - 1.1) > .04 &&
                    std::abs(at - 4.7) > .04 && std::abs(at - 4.8) > .04)
                    QVERIFY2((shown[frame] > 128) == clap(at),
                             qPrintable(QString("track %1 shows %2 at %3").arg(track).arg(shown[frame]).arg(at)));
            }
        }
    }
    // A movie whose process dies opens all the same, up to its last fragment.
    // As ScreenCaptureKit stamped and delivered them on a hosted Mac.
    void heldPicturesShowWhenTheyArrive() {
        const auto drawn = [](double stamped, double arrived, double previous) {
            return CMTimeGetSeconds(drawnAt(hostTime(stamped), hostTime(arrived), hostTime(previous))) - epoch;
        };
        QVERIFY(std::abs(drawn(6.131, 6.469, 5.465) - 6.419) < .001);  // held since the HUD's tick
        QVERIFY(std::abs(drawn(5.398, 5.391, 5.065) - 5.398) < .001);  // after a still moment, on time
        QVERIFY(std::abs(drawn(10.531, 10.659, 10.498) - 10.531) < .001); // a busy Mac, late but right
        const CMTime first = drawnAt(hostTime(1), hostTime(1.5), kCMTimeInvalid);
        QVERIFY(std::abs(CMTimeGetSeconds(first) - epoch - 1.45) < .001);
    }

    void unfinishedMovieOpens() {
        QTemporaryDir directory;
        const QString path = directory.filePath("movie.mov");
        dispatch_queue_t queue = dispatch_queue_create("test", DISPATCH_QUEUE_SERIAL);
        auto *writer = new MovieWriter(queue, path, {640, 360}, {.desktop = true});
        __block QString problem;
        for (int i = 0; i < 300; i++) {
            const double at = i / 30.;
            CVPixelBufferRef pixels = picture({640, 360}, i % 200);
            CMSampleBufferRef samples = sound(at, 1600, 48000, 2, 48000, [](double) { return true; });
            dispatch_sync(queue, ^{
                writer->showScreen(pixels, hostTime(at));
                if (i == 0) {
                    problem = writer->open();
                    writer->begin(hostTime(0));
                }
                writer->hear(MovieWriter::Sound::Desktop, samples);
            });
            CVPixelBufferRelease(pixels);
            CFRelease(samples);
            QTest::qWait(5);
        }
        QCOMPARE(problem, QString());
        QTest::qWait(500);
        const QString left = directory.filePath("left.mov"); // as a crash leaves it
        QVERIFY(QFile::copy(path, left));
        QVERIFY(greys(left, 0).size() > 6 * 30);
        QVERIFY(!onsets(left, 0).isEmpty());
        dispatch_sync(queue, ^{ delete writer; });
    }
};
QTEST_GUILESS_MAIN(MacMovie)
#include "mac-movie.moc"
