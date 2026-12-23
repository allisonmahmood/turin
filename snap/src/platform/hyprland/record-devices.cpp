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
  RecordDevices devices;
  QProcess lister;
  lister.setProcessChannelMode(QProcess::ForwardedErrorChannel);
  lister.start(videoProgram(), {QStringLiteral("--record-devices")});
  const bool finished = lister.waitForFinished(10000);
  if (!finished) {
    lister.kill();
    lister.waitForFinished(500);
  }
  const QJsonObject listed =
      QJsonDocument::fromJson(lister.readAllStandardOutput()).object();
  if (!finished || lister.exitStatus() != QProcess::NormalExit || lister.exitCode() != 0 ||
      !listed.value(QStringLiteral("mics")).isArray() ||
      !listed.value(QStringLiteral("cameras")).isArray()) {
    devices.error = QStringLiteral("Could not list microphones and cameras");
    return devices;
  }
  const auto read = [&listed](const QString &kind) {
    QVector<RecordDevice> found;
    for (const QJsonValue &device : listed.value(kind).toArray())
      found.push_back({device[QStringLiteral("id")].toString(),
                         device[QStringLiteral("label")].toString()});
    return found;
  };
  devices.mics = read(QStringLiteral("mics"));
  devices.cameras = read(QStringLiteral("cameras"));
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
