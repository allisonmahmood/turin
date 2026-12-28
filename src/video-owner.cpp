#include "video-owner.h"
#include "backend.h"
#include "child-process.h"
#include "record-request.h"
#ifdef Q_OS_MACOS
#include "capture.hpp"
#include "macos/app-channel.h"
#endif
#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonDocument>
#include <QTimer>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <signal.h>
#include <unistd.h>
#include <utility>

namespace {
int quitPipe[2] = {-1, -1};
// Async-signal-safe: the event loop sees the byte and quits. The pipe never blocks; when
// it's full, a quit is already pending.
void requestQuit(int) {
    const int saved = errno;
    const char byte = 1;
    [[maybe_unused]] const auto written = ::write(quitPipe[1], &byte, 1);
    errno = saved;
}

QJsonObject requestArgument(const QStringList &args) {
    const qsizetype i = args.indexOf("--record-request");
    return i >= 0 && i + 1 < args.size()
               ? QJsonDocument::fromJson(args[i + 1].toUtf8()).object()
               : QJsonObject();
}

QJsonObject result(const QString &error) {
    return error.isEmpty() ? QJsonObject{{"ok", true}} : QJsonObject{{"ok", false}, {"error", error}};
}

// Runs one command against the backend; `reply` is called exactly once. Anything that would
// replace unsaved edits waits for the user's answer first.
void handle(Backend &backend, const QJsonObject &command, const VideoOwnerServer::Reply &reply) {
    const QString cmd = command["cmd"].toString(), phase = backend.phase();
    if (cmd == "record-key") {
        // The record hotkey stops a recording. Otherwise it starts over: the session ends, so
        // nothing of it is under the picker, and the caller opens the picker.
        if (phase == "countdown" || phase == "recording") {
            backend.stop();
            reply({{"action", "stopped"}});
        } else {
            backend.confirmReplace([&backend, reply](bool yes) {
                if (yes)
                    backend.discard();
                reply({{"action", yes ? "pick" : "busy"}});
            });
        }
    } else if (cmd == "record") {
        const auto request = RecordRequest::fromJson(command["request"].toObject());
        if (const QString problem =
                request ? request->unsupported() : "Not a valid recording request.";
            !problem.isEmpty())
            return reply(result(problem));
        backend.confirmReplace([&backend, request = *request, reply](bool yes) {
            reply(result(yes ? backend.startRecording(request) : "Turin is busy."));
        });
    } else if (cmd == "open") {
        const QString path = QFileInfo(command["path"].toString()).absoluteFilePath();
        backend.confirmReplace([&backend, path, reply](bool yes) {
            if (yes)
                backend.loadFile(path);
            reply(result(yes ? "" : "Turin is busy."));
        });
    } else {
        reply(result("Unknown command: " + cmd));
    }
}
} // namespace

// As Omasnap does, says what went wrong when nothing is open to say it.
void notifyError(const QString &message) {
    std::fprintf(stderr, "%s\n", qPrintable(message));
#ifdef Q_OS_MACOS
    sendCaptureNotification(message);
#else
    // The summary is "Turin", by which a recording takes it down; the body is markup.
    sendNotification({"--app-name", "turin", "-t", "4500", "Turin", message.toHtmlEscaped()});
#endif
}

VideoOwner::VideoOwner() : lock(turinRuntimeDir() + "/video.lock") {}

bool VideoOwner::acquire() {
    if (!lock.tryLock(100))
        return false;
    clearStaleMarker();
    handleQuitSignals();
    return true;
}

// Only the lock holder writes the marker, so one found now outlived its owner. Its worker may
// still be finishing, and Turin stays hidden until it has.
void VideoOwner::clearStaleMarker() {
    const QList<qint64> pids = recordingMarkerPids();
    if (pids.contains(QCoreApplication::applicationPid()))
        return; // this process is recording now
    if (std::ranges::none_of(pids, processRunning))
        QFile::remove(recordingMarkerPath());
    else
        QTimer::singleShot(500, this, &VideoOwner::clearStaleMarker);
}

bool VideoOwner::capturing() const {
    const QString phase = backend ? backend->phase() : QString();
    return phase == "countdown" || phase == "recording" || phase == "stopping";
}

// A notification now would be recorded: it waits until the capture has ended.
void VideoOwner::notify(const QString &message) {
    if (capturing())
        pending << message;
    else
        notifyError(message);
}

// SIGINT and SIGTERM quit through the event loop rather than killing the process, so the
// backend's destructor still finalizes a running recording.
void VideoOwner::handleQuitSignals() {
    if (!openPipe(quitPipe, true))
        return;
    quitting = std::make_unique<QSocketNotifier>(quitPipe[0], QSocketNotifier::Read);
    connect(quitting.get(), &QSocketNotifier::activated, this, [this] {
        char bytes[256];
        while (::read(quitPipe[0], bytes, sizeof bytes) > 0) {
        }
        quitting->setEnabled(false);
        QCoreApplication::quit();
    });
    struct sigaction action = {};
    action.sa_handler = requestQuit;
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
#ifdef Q_OS_MACOS
    // Turin.app gone: what it recorded with is too, and nobody is left to stop a recording.
    whenParentExits([] { requestQuit(0); });
#endif
}

bool VideoOwner::attach(Backend &backend) {
    this->backend = &backend;
    if (!server.listen())
        qWarning("Turin cannot accept commands: %s", qPrintable(server.errorString()));
    connect(&server, &VideoOwnerServer::command, &backend,
            [this, &backend](const QJsonObject &command, const VideoOwnerServer::Reply &reply) {
                if (closing)
                    return;
                const QString cmd = command["cmd"].toString();
                if ((cmd == "record" || cmd == "open") && capturing()) {
                    const QString what =
                        cmd == "record"
                            ? "start another recording"
                            : "open " + QFileInfo(command["path"].toString()).fileName();
                    notify("Turin was recording, so it didn't " + what + ".");
                    return reply({{"ok", false},
                                  {"error", "Turin is recording, so it can't " + what + "."},
                                  {"deferred", true}});
                }
                handle(backend, command, reply);
            });
    // The backend asks from its exit check, which has just found nothing open and nothing
    // running, so the exit is decided there and then. A command that still arrives gets no
    // reply: its caller starts a video process of its own. A failed startup, such as an
    // invalid request, exits 1.
    connect(&backend, &Backend::exitRequested, this, [this](int code) {
        closing = true;
        server.close();
        QCoreApplication::exit(code);
    });
    connect(&backend, &Backend::backgroundError, this, &VideoOwner::notify);
    connect(&backend, &Backend::changed, this, [this] {
        if (!capturing())
            for (const QString &message : std::exchange(pending, {}))
                notifyError(message);
    });
#ifdef Q_OS_MACOS
    connect(&backend, &Backend::changed, this, [&backend, last = QString()]() mutable {
        if (const QString phase = backend.phase(); std::exchange(last, phase) != phase)
            tellApp({{"event", "phase"}, {"phase", phase}});
    });
#endif
    const QStringList args = QCoreApplication::arguments().mid(1);
    if (args.contains("--record-request")) {
        const auto request = RecordRequest::fromJson(requestArgument(args));
        const QString error = request ? backend.startRecording(*request)
                                      : "Turin was given an invalid recording request.";
        if (!error.isEmpty())
            backend.fail(error);
        return true;
    }
    const QString video = videoArgument(args);
    if (video.isEmpty())
        return false;
    backend.loadFile(video);
    return true;
}

std::optional<QJsonObject> videoCommand(const QStringList &args) {
    if (args.contains("--record-request"))
        return QJsonObject{{"cmd", "record"}, {"request", requestArgument(args)}};
    if (const QString video = videoArgument(args); !video.isEmpty())
        return QJsonObject{{"cmd", "open"}, {"path", video}};
    return std::nullopt;
}

std::optional<int> forwardToVideoOwner(const QJsonObject &command) {
    const auto reply = askVideoOwner(command, answerTimeoutMs);
    if (!reply)
        return std::nullopt;
    if ((*reply)["ok"].toBool())
        return 0;
    // The picker starts this process detached, so stderr alone would go unseen. A refusal
    // during a capture, the video process shows once it has ended.
    const QString error = (*reply)["error"].toString();
    if ((*reply)["deferred"].toBool())
        std::fprintf(stderr, "%s\n", qPrintable(error));
    else
        notifyError(error);
    return 1;
}
