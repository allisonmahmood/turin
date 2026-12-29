/** @fileoverview Hyprland and Wayland desktop glue behind capture.hpp: the
 *  monitor, pointer and window probes, the wl-copy/wl-paste clipboard,
 *  tesseract OCR and Omarchy's notifications. */
#include "capture.hpp"
#include "hyprctl.hpp"
#include "video-ipc.h"
#include "png.hpp"
#include "recording-state.hpp"
#include "startup-timing.hpp"

#include <QBuffer>
#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QProcess>
#include <QUrl>
#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

namespace {
struct ProcessResult {
  QByteArray output;
  QByteArray error;
  int exitCode = -1;
  bool finished = false;
};

ProcessResult runProcess(const QString &program, const QStringList &arguments,
                         const QByteArray &input = {}, int timeoutMs = 10000,
                         const QProcessEnvironment &environment = {}) {
  QProcess process;
  process.setProcessChannelMode(QProcess::SeparateChannels);
  if (!environment.isEmpty())
    process.setProcessEnvironment(environment);
  process.start(program, arguments);
  if (!process.waitForStarted(2000))
    return {{}, process.errorString().toUtf8(), -1, false};

  if (!input.isEmpty())
    process.write(input);
  process.closeWriteChannel();
  const bool finished = process.waitForFinished(timeoutMs);
  if (!finished)
    process.kill();
  return {process.readAllStandardOutput(), process.readAllStandardError(),
          finished ? process.exitCode() : -1, finished};
}

bool copyToWaylandClipboard(const QString &mimeType, const QByteArray &payload,
                            QString &error) {
  QByteArray lastError;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const ProcessResult copied =
        runProcess(QStringLiteral("wl-copy"),
                   {QStringLiteral("--type"), mimeType}, payload, 5000);
    if (!copied.finished || copied.exitCode != 0) {
      lastError = copied.error;
      continue;
    }

    const ProcessResult verified = runProcess(
        QStringLiteral("wl-paste"),
        {QStringLiteral("--no-newline"), QStringLiteral("--type"), mimeType},
        {}, 5000);
    if (verified.finished && verified.exitCode == 0 &&
        verified.output == payload)
      return true;
    lastError = verified.error;
    if (lastError.isEmpty())
      lastError = QByteArrayLiteral("clipboard verification did not match");
  }
  error = QStringLiteral("Could not persist clipboard: %1")
              .arg(QString::fromUtf8(lastError).trimmed());
  return false;
}

// The focused monitor in `hyprctl monitors -j` output, or with `at` (layout
// coordinates) the one containing that point.
bool parseMonitor(const QByteArray &json, MonitorInfo &monitor, QString &error,
                  std::optional<QPoint> at = std::nullopt) {
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isArray()) {
    error = QStringLiteral("Could not parse Hyprland monitors: %1")
                .arg(parseError.errorString());
    return false;
  }

  for (const QJsonValue value : document.array()) {
    const QJsonObject object = value.toObject();
    if (!at && !object.value(QStringLiteral("focused")).toBool())
      continue;

    const qreal scale = object.value(QStringLiteral("scale")).toDouble(1.0);
    const int rawWidth = object.value(QStringLiteral("width")).toInt();
    const int rawHeight = object.value(QStringLiteral("height")).toInt();
    const int transform = object.value(QStringLiteral("transform")).toInt();
    int logicalWidth = qRound(rawWidth / std::max<qreal>(scale, 0.01));
    int logicalHeight = qRound(rawHeight / std::max<qreal>(scale, 0.01));
    if (transform == 1 || transform == 3 || transform == 5 || transform == 7)
      std::swap(logicalWidth, logicalHeight);
    const QRect geometry(object.value(QStringLiteral("x")).toInt(),
                         object.value(QStringLiteral("y")).toInt(), logicalWidth,
                         logicalHeight);
    if (at && !geometry.contains(*at))
      continue;

    monitor.name = object.value(QStringLiteral("name")).toString();
    monitor.geometry = geometry;
    monitor.pixelSize = {rawWidth, rawHeight};
    monitor.scale = scale;
    monitor.transform = transform;
    monitor.workspaceId = object.value(QStringLiteral("activeWorkspace"))
                              .toObject()
                              .value(QStringLiteral("id"))
                              .toInt();
    return !monitor.name.isEmpty() && logicalWidth > 0 && logicalHeight > 0;
  }

  error = at ? QStringLiteral("No monitor contains %1, %2").arg(at->x()).arg(at->y())
             : QStringLiteral("Hyprland did not report a focused monitor");
  return false;
}

QVector<WindowTarget> parseWindows(const QByteArray &json,
                                   const MonitorInfo &monitor) {
  QVector<WindowTarget> result;
  const QJsonDocument document = QJsonDocument::fromJson(json);
  if (!document.isArray())
    return result;

  for (const QJsonValue value : document.array()) {
    const QJsonObject object = value.toObject();
    if (object.value(QStringLiteral("workspace"))
            .toObject()
            .value(QStringLiteral("id"))
            .toInt() != monitor.workspaceId)
      continue;

    const QJsonArray at = object.value(QStringLiteral("at")).toArray();
    const QJsonArray size = object.value(QStringLiteral("size")).toArray();
    if (at.size() < 2 || size.size() < 2)
      continue;

    QRect rect(at.at(0).toInt() - monitor.geometry.x(),
               at.at(1).toInt() - monitor.geometry.y(), size.at(0).toInt(),
               size.at(1).toInt());
    rect = rect.intersected(QRect(QPoint(), monitor.geometry.size()));
    if (rect.isEmpty())
      continue;

    QString appClass = object.value(QStringLiteral("class")).toString();
    QString title = object.value(QStringLiteral("title")).toString();
    if (title.isEmpty())
      title = appClass.isEmpty() ? QStringLiteral("window") : appClass;
    result.push_back({rect, object.value(QStringLiteral("stableId")).toString(),
                      std::move(title), std::move(appClass)});
  }
  return result;
}

bool probeMonitor(MonitorInfo &monitor, QString &error,
                  std::optional<QPoint> at = std::nullopt) {
  const auto monitors = hyprctl({QStringLiteral("monitors"), QStringLiteral("-j")}, 10000);
  if (!monitors) {
    error = QStringLiteral("Hyprland did not list its monitors");
    return false;
  }
  return parseMonitor(*monitors, monitor, error, at);
}
} // namespace

bool probeFocusedMonitor(MonitorInfo &monitor, QString &error) {
  StartupTimingScope timing("hyprctl monitors + parse");
  return probeMonitor(monitor, error);
}

bool probeMonitorAt(QPoint at, MonitorInfo &monitor, QString &error) {
  return probeMonitor(monitor, error, at);
}

std::optional<QPoint> probePointer() {
  const auto cursor = hyprctl({QStringLiteral("cursorpos"), QStringLiteral("-j")}, 2000);
  const QJsonObject position =
      QJsonDocument::fromJson(cursor.value_or(QByteArray())).object();
  if (!position.contains(QStringLiteral("x")) ||
      !position.contains(QStringLiteral("y")))
    return std::nullopt;
  return QPoint(
      static_cast<int>(std::floor(position.value(QStringLiteral("x")).toDouble())),
      static_cast<int>(std::floor(position.value(QStringLiteral("y")).toDouble())));
}

bool captureMonitorPixels(const MonitorInfo &monitor, CaptureData &capture,
                          bool includeWindows, QString &error,
                          const std::function<void()> &beforeFrame) {
  StartupTimingScope timing("monitor pixels + window discovery");
  capture.monitor = monitor;
  capture.preserveSourceResolution = false;
  const QRect geometry = capture.monitor.geometry;
  if (geometry.size().isEmpty()) {
    error = QStringLiteral("Focused monitor reported an empty geometry");
    return false;
  }

  // The windows as they are when the capture is asked for. Without them, a
  // click on one takes the whole monitor, so a slow answer is waited for.
  if (includeWindows) {
    capture.windows = parseWindows(
        hyprctl({QStringLiteral("clients"), QStringLiteral("-j")}, 10000)
            .value_or(QByteArray()),
        capture.monitor);
    startupTimingMark("windows listed");
  }

  const QString testCapture = qEnvironmentVariable("OMACAP_TEST_CAPTURE");
  if (!testCapture.isEmpty()) {
    if (beforeFrame)
      beforeFrame();
    if (!capture.source.load(testCapture)) {
      error = QStringLiteral("Screen capture failed: could not load test "
                             "capture %1")
                  .arg(testCapture);
      return false;
    }
  } else if (!captureOutputSurface(monitor, capture.source, error, beforeFrame)) {
    if (!error.startsWith(QStringLiteral("Screen capture failed:")))
      error = QStringLiteral("Screen capture failed: %1").arg(error);
    return false;
  }
  startupTimingMark("output pixels available");

  capture.previewSize = geometry.size();
  return true;
}

bool loadClipboardImage(QImage &image, QString &error) {
  image = {};
  error.clear();

  const ProcessResult listed =
      runProcess(QStringLiteral("wl-paste"), {QStringLiteral("--list-types")},
                 {}, 5000);
  if (!listed.finished || listed.exitCode != 0) {
    const QString detail = QString::fromUtf8(listed.error).trimmed();
    error = detail.isEmpty()
                ? QStringLiteral("Could not read the Wayland clipboard")
                : QStringLiteral("Could not read the Wayland clipboard: %1")
                      .arg(detail);
    return false;
  }

  const QStringList offered =
      QString::fromUtf8(listed.output)
          .split('\n', Qt::SkipEmptyParts, Qt::CaseSensitive);
  QStringList imageTypes;
  const QStringList preferred{QStringLiteral("image/png"),
                              QStringLiteral("image/jpeg"),
                              QStringLiteral("image/webp"),
                              QStringLiteral("image/bmp")};
  for (const QString &mimeType : preferred) {
    if (offered.contains(mimeType))
      imageTypes.append(mimeType);
  }
  for (const QString &mimeType : offered) {
    const QString trimmed = mimeType.trimmed();
    if (trimmed.startsWith(QStringLiteral("image/")) &&
        !imageTypes.contains(trimmed))
      imageTypes.append(trimmed);
  }
  if (imageTypes.isEmpty()) {
    error = QStringLiteral("Clipboard does not contain an image");
    return false;
  }

  bool receivedImageData = false;
  QString readError;
  for (const QString &mimeType : imageTypes) {
    const ProcessResult pasted = runProcess(
        QStringLiteral("wl-paste"),
        {QStringLiteral("--no-newline"), QStringLiteral("--type"), mimeType},
        {}, 5000);
    if (!pasted.finished || pasted.exitCode != 0) {
      const QString detail = QString::fromUtf8(pasted.error).trimmed();
      if (!detail.isEmpty())
        readError = detail;
      continue;
    }
    receivedImageData = true;
    image = readImage(pasted.output);
    if (!image.isNull())
      return true;
  }

  if (!receivedImageData) {
    error = readError.isEmpty()
                ? QStringLiteral("Could not read clipboard image")
                : QStringLiteral("Could not read clipboard image: %1")
                      .arg(readError);
    return false;
  }
  error = QStringLiteral("Clipboard image could not be decoded");
  return false;
}

bool copyPngFileToClipboard(const QString &path, QString &error) {
  StartupTimingScope timing("copy PNG to clipboard");
  QFile input(path);
  if (!input.open(QIODevice::ReadOnly)) {
    error = QStringLiteral("Could not read screenshot snapshot: %1").arg(path);
    return false;
  }
  const QByteArray png = input.readAll();
  if (png.isEmpty()) {
    error = QStringLiteral("Screenshot snapshot is empty: %1").arg(path);
    return false;
  }
  return copyPngToClipboard(png, error);
}

bool copyImageToClipboard(const QImage &image, QString &error) {
  const QByteArray png = encodePng(image);
  if (png.isEmpty()) {
    error = QStringLiteral("Could not encode screenshot as PNG");
    return false;
  }
  return copyPngToClipboard(png, error);
}

bool copyPngToClipboard(const QByteArray &png, QString &error) {
  return copyToWaylandClipboard(QStringLiteral("image/png"), png, error);
}

bool copyTextToClipboard(const QString &text, QString &error) {
  if (text.isEmpty()) {
    error = QStringLiteral("No text found in selection");
    return false;
  }
  return copyToWaylandClipboard(QStringLiteral("text/plain;charset=utf-8"),
                                text.toUtf8(), error);
}

QString recognizeText(const QImage &image, QString &error) {
  const QByteArray payload = encodePng(image);
  if (payload.isEmpty()) {
    error = QStringLiteral("Could not prepare image for OCR");
    return {};
  }

  QString languages = qEnvironmentVariable("OMACAP_OCR_LANGS");
  if (languages.isEmpty())
    languages =
        qEnvironmentVariable("OMARCHY_OCR_LANGS", QStringLiteral("eng"));
  languages = languages.trimmed();
  // Tesseract's OpenMP build starts a thread per core and spins them; on a
  // screenshot that costs about three times the CPU and adds wall time
  // instead of saving it. One thread reads the same text faster.
  QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
  environment.insert(QStringLiteral("OMP_THREAD_LIMIT"), QStringLiteral("1"));
  const ProcessResult result = runProcess(
      QStringLiteral("tesseract"),
      {QStringLiteral("stdin"), QStringLiteral("stdout"),
       QStringLiteral("--oem"), QStringLiteral("1"),
       QStringLiteral("--psm"), QStringLiteral("6"),
       QStringLiteral("-l"), languages,
       QStringLiteral("--dpi"), QStringLiteral("300"),
       QStringLiteral("-c"), QStringLiteral("preserve_interword_spaces=1")},
      payload, 30000, environment);
  if (!result.finished || result.exitCode != 0) {
    error = QStringLiteral("OCR failed for languages %1: %2")
                .arg(languages, QString::fromUtf8(result.error).trimmed());
    return {};
  }
  const QString text = QString::fromUtf8(result.output).trimmed();
  if (text.isEmpty())
    error = QStringLiteral("No text found in selection");
  return text;
}

QStringList captureNotificationArguments(const QString &message,
                                         const QString &imagePath) {
  // -p prints the new notification's id, which sendCaptureNotification keeps.
  // The summary is "Turin", as each Turin notification's is: a recording
  // takes them down on Omarchy by that. The message is the body, which the
  // shell reads as markup.
  QString body = message.toHtmlEscaped();
  if (!imagePath.isEmpty())
    body += QStringLiteral("\nClick to edit");
  QStringList arguments{QStringLiteral("-p"), QStringLiteral("-g"), QStringLiteral(""),
                        QStringLiteral("--app-name"), QStringLiteral("Turin"),
                        QStringLiteral("-t"), QStringLiteral("4500"),
                        QStringLiteral("Turin"), body};
  if (!imagePath.isEmpty()) {
    const QString imageUrl =
        QUrl::fromLocalFile(imagePath).toString(QUrl::FullyEncoded);
    // --exec consumes the rest of the command line as the click command's
    // argv, which omarchy-notification-send runs without shell parsing. It
    // must come last and be given as separate words, never one quoted string.
    arguments << QStringLiteral("--image") << imagePath << QStringLiteral("--exec")
              << QCoreApplication::applicationFilePath() << imageUrl;
  }
  return arguments;
}

void sendCaptureNotification(const QString &message, const QString &imagePath) {
  // A notification would show up in Turin's own recording.
  if (recordingInProgress()) {
    qInfo().noquote() << message;
    return;
  }
  // One sent just before a recording could still be up once it starts: the
  // recorder takes Turin's notifications file then and takes them down. A
  // detached shell lists it there as sendNotification() does: under the
  // file's lock, it checks the marker again, appends `?`, sends within
  // notificationSendMs (killing a send that takes longer, so the lock is never
  // held for long), and appends the id. A send that timed out or printed no
  // id may be up all the same, so its `?` stays; one that failed takes it
  // back. A recording either sees the notification listed or starts before it
  // is sent at all. Neither this thread nor this process's exit waits for it.
  static constexpr auto keepId = R"sh(
ids=$1 marker=$2 seconds=$3; shift 3
exec 9>>"$ids" && flock -w 3 9 || exit
if [ -f "$marker" ]; then
  while read -r pid; do kill -0 "$pid" 2>/dev/null && exit; done < "$marker"
fi
listed=$(stat -c %s "$ids") && printf '?\n' >&9 || exit
id=$(timeout -k 0.5 "$seconds" "$@")
case $? in
0) case $id in '' | *[!0-9]* | 0) ;; *) printf '%s\n' "$id" >&9 ;; esac ;;
124 | 137) ;;
*) truncate -s "$listed" "$ids" ;;
esac)sh";
  QProcess::startDetached(
      QStringLiteral("sh"),
      QStringList{QStringLiteral("-c"), QString::fromLatin1(keepId),
                  QStringLiteral("sh"), notificationIdsPath(),
                  recordingMarkerPath(),
                  QString::number(notificationSendMs / 1000.0),
                  QStringLiteral("omarchy-notification-send")} +
          captureNotificationArguments(message, imagePath));
}

bool captureWindowPixels(const MonitorInfo &, const WindowTarget &, QImage &, QString &error) {
  error = QStringLiteral("Hyprland's windows are captured as the monitor shows them");
  return false;
}
