#include "sessions.h"
#include "snap-main.hpp"
#include "video-ipc.h"
#include "video-process.hpp"
#include <QString>
#include <QStringList>
#include <cstdio>
#include <vector>

namespace {
// snapMain with `args` in place of this process's arguments.
int runSnap(char *program, const QStringList &args) {
    std::vector<QByteArray> storage;
    for (const auto &arg : args)
        storage.push_back(arg.toLocal8Bit());
    std::vector<char *> argv{program};
    for (auto &arg : storage)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    return snapMain(int(argv.size()) - 1, argv.data());
}
} // namespace

// The command everything starts with: the Omasnap-derived capture and screenshots. Recording
// and editing are a second program, turin-video (src/video-main.cpp), so the picker never
// waits for the media and QML libraries only that one needs. Its arguments go to it as they
// are, in this process (see docs/architecture.md).
//
//   turin [--screenshot]        the capture overlay's smart capture
//   turin shot.png              the screenshot editor
//   turin --record              stop the recording, offer an unfinished edit, or pick an
//                                area to record
//   turin --version
//   for turin-video:
//   turin --record-request JSON record a picked area (from the picker)
//   turin video.mp4             open a video in the editor
//   turin --export JOB          the offscreen export worker
int main(int argc, char **argv) {
    QStringList args;
    for (int i = 1; i < argc; ++i)
        args << QString::fromLocal8Bit(argv[i]);
    if (args == QStringList{"--version"}) {
        std::puts(TURIN_VERSION);
        return 0;
    }
    if (args.contains("--export") || args.contains("--record-request") ||
        !videoArgument(args).isEmpty())
        return becomeVideoProcess(argv);
    if (args == QStringList{"--record"}) {
        // The video process answers once the user has decided about an unsaved edit.
        const auto reply = askVideoOwner({{"cmd", "record-key"}}, answerTimeoutMs);
        if (reply && (*reply)["action"].toString() != "pick")
            return 0;
        // With no video process running, an earlier session's unfinished edit is offered
        // first; the record key then picks as usual.
        nameVideoApp();
        if (!reply && !recoverableSession(scratchRoot()).isEmpty())
            return becomeVideoProcess(argv);
        return runSnap(argv[0], {"--record-picker"});
    }
    // The old flag now means Omasnap's default smart capture.
    args.removeAll("--screenshot");
    return runSnap(argv[0], args);
}
