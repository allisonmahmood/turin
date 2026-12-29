// Recorder on macOS: the countdown and the states, around a capture that runs on a queue of its
// own. See recorder.h.
#include "capture-sources.h"
#include "hotkey-config.hpp"
#include "recorder.h"
#include "recording-chrome.h"
#include "video-ipc.h"
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#import <CoreMedia/CoreMedia.h>
#include <utility>

namespace {
// How often the capture looks after itself, and how many looks make half a second.
constexpr int64_t lookEvery = 20 * NSEC_PER_MSEC;
constexpr int looksPerTick = 25;
// How long every source has to deliver something, once the user has said what Turin may use.
constexpr double startPatience = 12;
// After a stop: how long what was captured before it has to arrive. A screen picture is a frame or
// two behind and says nothing of the ones that didn't change, so it always gets the least.
constexpr double leastWait = .12, longestWait = 1;

QString stopHint() {
    const QKeySequence key = savedHotkey(Hotkey::Record);
    return key.isEmpty() ? "Stop from the menu bar"
                         : "Press " + key.toString(QKeySequence::NativeText) + " to stop";
}

CMTime hostNow() { return CMClockGetTime(CMClockGetHostTimeClock()); }
} // namespace

struct Recorder::Capture : std::enable_shared_from_this<Recorder::Capture> {
    // To the recorder, on its thread. It may have moved on to another capture, or gone.
    QPointer<Recorder> recorder;
    dispatch_queue_t queue = dispatch_queue_create("dev.omacap.recording", DISPATCH_QUEUE_SERIAL);
    std::shared_ptr<CaptureSources> sources;
    // From here on, the queue's alone.
    std::shared_ptr<MovieWriter> writer;
    dispatch_source_t looking = nil;
    CMTime since = kCMTimeInvalid; // when the sources started delivering, then when it was stopped
    int looks = 0;
    bool open = false, stopping = false, done = false;

    void tell(std::function<void(Recorder &)> what) {
        QMetaObject::invokeMethod(
            qApp,
            [self = shared_from_this(), what = std::move(what)] {
                if (self->recorder && self->recorder->capture == self)
                    what(*self->recorder);
            },
            Qt::QueuedConnection);
    }

    void start(const QString &path, MovieWriter::Sources wanted) {
        const std::weak_ptr<Capture> weak = weak_from_this();
        sources->start({.sized =
                            [weak, path, wanted](QSize size, double corner) -> std::shared_ptr<MovieWriter> {
                                const auto self = weak.lock();
                                if (!self || self->done)
                                    return nullptr;
                                self->writer = std::make_shared<MovieWriter>(self->queue, path, size, wanted);
                                self->since = hostNow();
                                self->tell([corner](Recorder &recorder) { recorder.corner = corner; });
                                self->look();
                                return self->writer;
                            },
                        .ended =
                            [weak](const QString &problem) {
                                if (const auto self = weak.lock())
                                    self->broke(problem);
                            }});
    }

    // Looks after the movie from when its sources start until it is finished.
    void look() {
        looking = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
        dispatch_source_set_timer(looking, DISPATCH_TIME_NOW, lookEvery, lookEvery / 4);
        const std::weak_ptr<Capture> weak = weak_from_this();
        dispatch_source_set_event_handler(looking, ^{
            if (const auto self = weak.lock())
                self->looked();
        });
        dispatch_resume(looking);
    }

    void looked() {
        const double passed = CMTimeGetSeconds(CMTimeSubtract(hostNow(), since));
        if (stopping) {
            if ((passed >= leastWait && writer->settled()) || passed >= longestWait)
                finish();
        } else if (!open) {
            const QString missing = writer->missing();
            if (missing.isEmpty()) {
                open = true;
                const QString problem = writer->open();
                if (!problem.isEmpty())
                    return broke("Turin can't write the recording: " + problem + ".");
                tell([](Recorder &recorder) { recorder.startCountdown(); });
            } else if (passed > startPatience) {
                broke("The " + missing + " isn't sending anything, so Turin couldn't record.");
            }
        } else if (++looks % looksPerTick == 0) {
            writer->tick(hostNow());
            if (const QString failure = writer->failure(); !failure.isEmpty())
                broke("Turin couldn't go on writing the recording: " + failure + ".");
        }
    }

    // The capture ended by itself. The recorder keeps what there is.
    void broke(const QString &problem) {
        if (stopping || done)
            return;
        tell([problem](Recorder &recorder) {
            recorder.error = problem;
            recorder.end();
        });
    }

    // Keeps nothing from `at` on, and finishes once what came before has arrived.
    void stop(CMTime at) {
        if (stopping || done)
            return;
        if (!writer || !writer->begun())
            return abandon();
        stopping = true;
        since = hostNow();
        writer->end(at);
    }

    // Stopped before anything was recorded.
    void abandon() {
        release();
        tell([](Recorder &recorder) { recorder.conclude({}); });
    }

    void finish() {
        release();
        writer->finish([self = shared_from_this()](const QString &problem) {
            self->finished = problem;
            dispatch_semaphore_signal(self->written);
            self->tell([problem](Recorder &recorder) { recorder.conclude(problem); });
        });
    }

    void release() {
        done = true;
        if (looking)
            dispatch_source_cancel(looking);
        looking = nil;
        sources->stop();
        if (!writer || !writer->begun()) {
            writer.reset();
            dispatch_semaphore_signal(written);
        }
    }
    // For a recorder that is going away and can't wait to be told.
    dispatch_semaphore_t written = dispatch_semaphore_create(0);
    QString finished;
};

Recorder::Recorder(QObject *parent) : QObject(parent) {
    countdownTimer.setInterval(1000);
    connect(&countdownTimer, &QTimer::timeout, this, &Recorder::tick);
}

Recorder::~Recorder() {
    if (!capture)
        return;
    // The owner is going away: nobody is left to open the recording, which stays for recovery.
    const auto ending = std::exchange(capture, nullptr);
    const CMTime now = hostNow();
    dispatch_async(ending->queue, ^{ ending->stop(now); });
    dispatch_semaphore_wait(ending->written, dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC));
    if (!recording)
        QFile::remove(output);
    removeRecordingMarker();
}

QString Recorder::start(const RecordRequest &next, const QString &path, bool synthetic) {
    if (m_state != State::Idle)
        return "Turin is already recording.";
    if (const QString problem = publishRecordingMarker({QCoreApplication::applicationPid()});
        !problem.isEmpty())
        return "Turin can't record: " + problem;
    request = next;
    output = path;
    error.clear();
    recording = false;
    corner = 0;
    m_countdown = 3;
    setState(State::Countdown);
    chrome = std::make_unique<RecordingChrome>(request, stopHint());
    connect(chrome.get(), &RecordingChrome::stopClicked, this, &Recorder::stop);
    connect(chrome.get(), &RecordingChrome::displayChanged, this, &Recorder::displayChanged);
    // ScreenCaptureKit can leave out only apps it knows, and it knows those with a window up.
    chrome->showBlank();
    capture = std::make_shared<Capture>();
    capture->recorder = this;
    capture->sources = synthetic ? syntheticSources(capture->queue, request)
                                 : liveSources(capture->queue, request);
    const MovieWriter::Sources wanted{.camera = !request.camera.isEmpty(),
                                      .microphone = !request.mic.isEmpty(),
                                      .desktop = request.desktopAudio};
    dispatch_async(capture->queue, [capture = capture, path, wanted] { capture->start(path, wanted); });
    return {};
}

// Every source delivers.
void Recorder::startCountdown() {
    if (m_state != State::Countdown)
        return;
    chrome->showCountdown(m_countdown);
    countdownTimer.start();
}

void Recorder::tick() {
    if (--m_countdown > 0) {
        chrome->showCountdown(m_countdown);
        return;
    }
    countdownTimer.stop();
    chrome->clearCountdown();
    const CMTime now = hostNow();
    dispatch_async(capture->queue, [capture = capture, now] {
        if (!capture->done)
            capture->writer->begin(now);
    });
    recording = true;
    chrome->startClock();
    setState(State::Recording);
}

void Recorder::stop() {
    if (m_state == State::Countdown || m_state == State::Recording)
        end();
}

void Recorder::end() {
    if (m_state != State::Countdown && m_state != State::Recording)
        return;
    const CMTime now = hostNow();
    countdownTimer.stop();
    chrome->hide();
    setState(State::Stopping);
    dispatch_async(capture->queue, [capture = capture, now] { capture->stop(now); });
}

// The monitor's size or scale changed, and the crop was made for the one before. A recorded window
// has no crop: it is the same window whatever its monitor does.
void Recorder::displayChanged() {
    if (request.window || (m_state != State::Countdown && m_state != State::Recording))
        return;
    error = "The display changed, so Turin stopped recording.";
    end();
}

// The capture is over and the file, if there is to be one, complete.
void Recorder::conclude(const QString &problem) {
    capture.reset();
    chrome.reset();
    removeRecordingMarker();
    // A movie that couldn't be completed still opens up to its last fragment.
    const bool recorded = recording && QFileInfo(output).size() > 1024;
    if (!recorded)
        QFile::remove(output);
    if (!problem.isEmpty() && error.isEmpty())
        error = "Turin couldn't finish the recording: " + problem + ".";
    setState(State::Idle);
    emit finished(recorded, error);
}

void Recorder::setState(State next) {
    if (m_state == next)
        return;
    m_state = next;
    emit stateChanged();
}
