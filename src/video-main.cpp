#include "video-app.h"
#include "video-owner.h"
#ifndef Q_OS_MACOS // the picker there lists them itself
#include "record-devices.h"
#endif

// turin-video: recording, the card, the video editor and exports. turin hands it every
// argument that asks for one of them; the picker asks it for the devices to offer.
int main(int argc, char **argv) {
    QStringList args;
    for (int i = 1; i < argc; ++i)
        args << QString::fromLocal8Bit(argv[i]);
#ifndef Q_OS_MACOS
    if (args == QStringList{"--record-devices"})
        return printRecordDevices(argc, argv);
#endif
    if (!args.contains("--export"))
        if (const auto command = videoCommand(args))
            if (const auto forwarded = forwardToVideoOwner(*command))
                return *forwarded;
    return runVideoApp(argc, argv);
}
