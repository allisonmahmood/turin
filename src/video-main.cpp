#include "record-devices.h"
#include "video-app.h"
#include "video-owner.h"

// turin-video: recording, the card, the video editor and exports. turin hands it every
// argument that asks for one of them; the picker asks it for the devices to offer.
int main(int argc, char **argv) {
    QStringList args;
    for (int i = 1; i < argc; ++i)
        args << QString::fromLocal8Bit(argv[i]);
    if (args == QStringList{"--record-devices"})
        return printRecordDevices(argc, argv);
    if (!args.contains("--export"))
        if (const auto command = videoCommand(args))
            if (const auto forwarded = forwardToVideoOwner(*command))
                return *forwarded;
    return runVideoApp(argc, argv);
}
