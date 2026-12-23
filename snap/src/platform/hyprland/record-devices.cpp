/** @fileoverview The microphones and cameras record mode offers. turin-video
 *  lists them: Qt Multimedia is too much for the picker to load. */
#include "record-picker.hpp"
#include "video-process.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>

#include <algorithm>

RecordDevices listRecordDevices() {
  QProcess lister;
  lister.setProcessChannelMode(QProcess::ForwardedErrorChannel);
  lister.start(videoProgram(), {QStringLiteral("--record-devices")});
  if (!lister.waitForFinished(10000)) {
    lister.kill();
    lister.waitForFinished(500);
    return {};
  }
  const QJsonObject listed =
      QJsonDocument::fromJson(lister.readAllStandardOutput()).object();
  const auto read = [&listed](const QString &kind) {
    QVector<RecordDevice> devices;
    for (const QJsonValue &device : listed.value(kind).toArray())
      devices.push_back({device[QStringLiteral("id")].toString(),
                         device[QStringLiteral("label")].toString()});
    return devices;
  };
  RecordDevices devices{read(QStringLiteral("mics")), read(QStringLiteral("cameras")), {}};
  // A monitor source is what the speakers play, not a microphone.
  devices.mics.removeIf([](const RecordDevice &mic) {
    return mic.id.contains(QStringLiteral("monitor"));
  });
  const QString fallback = listed.value(QStringLiteral("defaultMic")).toString();
  if (std::ranges::any_of(devices.mics, [&](const RecordDevice &mic) {
        return mic.id == fallback;
      }))
    devices.defaultMic = fallback;
  return devices;
}
