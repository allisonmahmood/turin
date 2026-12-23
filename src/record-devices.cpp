#include "record-devices.h"
#include <QAudioDevice>
#include <QCameraDevice>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMediaDevices>
#include <cstdio>

int printRecordDevices(int argc, char **argv) {
    // Qt Multimedia wants an application, but nothing here shows a window.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    const QGuiApplication app(argc, argv);
    const auto entry = [](const auto &device) {
        return QJsonObject{{"id", QString::fromUtf8(device.id())}, {"label", device.description()}};
    };
    QJsonArray mics, cameras;
    for (const QAudioDevice &device : QMediaDevices::audioInputs())
        mics << entry(device);
    for (const QCameraDevice &device : QMediaDevices::videoInputs())
        cameras << entry(device);
    const QByteArray json =
        QJsonDocument(
            QJsonObject{{"mics", mics},
                        {"cameras", cameras},
                        {"defaultMic", QString::fromUtf8(QMediaDevices::defaultAudioInput().id())}})
            .toJson(QJsonDocument::Compact);
    return std::fwrite(json.constData(), 1, size_t(json.size()), stdout) == size_t(json.size()) &&
                   std::fflush(stdout) == 0
               ? 0
               : 1;
}
