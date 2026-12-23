/** @fileoverview Hyprland's pin host (pin-host.hpp): Hyprland for rules,
 *  placement and focus, the user's file manager over D-Bus for reveal, and
 *  evdev for the primary button. */
#include "pin-host.hpp"

#include "hyprctl.hpp"
#include "pin-layout.hpp"
#include "unix-socket.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPair>
#include <QProcess>
#include <QSocketNotifier>
#include <QStringList>
#include <QUrl>
#include <QWidget>
#include <Qt>
#include <QtConcurrent/QtConcurrentRun>

#include <cerrno>

#include <fcntl.h>
#include <linux/input.h>
#include <unistd.h>

#include <algorithm>

namespace pinhost {

namespace {

// Every pin's title starts with this, followed by the process id, so pins
// can recognize each other in the compositor's client list and a dispatcher
// can name exactly one of them. Without the unique half a title pattern
// matches every pin and the compositor acts on whichever it finds first.
const QString kPinTitlePrefix = QStringLiteral("turin-pin");

QString runForOutput(const QString &program, const QStringList &arguments,
                     bool *ok = nullptr, int timeoutMs = 500) {
  if (ok)
    *ok = false;
  QProcess process;
  process.start(program, arguments);
  if (!process.waitForFinished(timeoutMs)) {
    process.kill();
    process.waitForFinished(500);
    return {};
  }
  if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
    return {};
  if (ok)
    *ok = true;
  return QString::fromUtf8(process.readAllStandardOutput());
}

bool hyprDispatch(const QString &expression) {
  return hyprctl({QStringLiteral("dispatch"), expression})
             .value_or(QByteArray()).trimmed() == "ok";
}

bool preservePinFrame(const QString &address) {
  // A theme reload discards runtime window rules. Per-window properties
  // survive it, so the compositor cannot add a second frame around our card.
  QStringList commands;
  for (const auto &property : {
           qMakePair(QStringLiteral("border_size"), QStringLiteral("0")),
           qMakePair(QStringLiteral("rounding"), QStringLiteral("0")),
           qMakePair(QStringLiteral("no_shadow"), QStringLiteral("true")),
           qMakePair(QStringLiteral("no_blur"), QStringLiteral("true")),
           qMakePair(QStringLiteral("no_follow_mouse"), QStringLiteral("false"))}) {
    commands.push_back(
        QStringLiteral("dispatch hl.dsp.window.set_prop({ prop = \"%1\", "
                       "value = \"%2\", window = \"address:%3\" })")
            .arg(property.first, property.second, address));
  }
  const auto output =
      hyprctl({QStringLiteral("--batch"), commands.join(QStringLiteral("; "))});
  const QStringList replies = QString::fromUtf8(output.value_or(QByteArray()))
                                  .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
  return replies.size() == commands.size() &&
         std::all_of(replies.cbegin(), replies.cend(), [](const QString &reply) {
           return reply.trimmed() == QStringLiteral("ok");
         });
}

} // namespace

void configureWindow(QWidget &pin) {
  pin.setWindowFlags(Qt::Window | Qt::FramelessWindowHint);

  // Hyprbars has no per-window property for no_bar. A theme reload drops
  // the runtime rule, so restore it while the pin is alive.
  const QString instance = qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE");
  const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
  if (instance.isEmpty() || runtime.isEmpty())
    return;
  const int events = connectUnixSocket(QFile::encodeName(
      runtime + QStringLiteral("/hypr/") + instance + QStringLiteral("/.socket2.sock")));
  if (events < 0)
    return;
  auto *readable = new QSocketNotifier(events, QSocketNotifier::Read, &pin);
  QObject::connect(readable, &QObject::destroyed, [events] { ::close(events); });
  QObject::connect(readable, &QSocketNotifier::activated, &pin,
                   [events, readable, pending = QByteArray()]() mutable {
    char part[4096];
    ssize_t size = 0;
    while ((size = ::read(events, part, sizeof(part))) > 0)
      pending.append(part, size);
    // Hyprland has gone. Any other failure would only repeat, at once.
    if (size == 0 || (errno != EAGAIN && errno != EINTR))
      readable->setEnabled(false);
    const qsizetype complete = pending.lastIndexOf('\n') + 1;
    if (pending.startsWith("configreloaded>>") ||
        QByteArrayView(pending).first(complete).contains("\nconfigreloaded>>"))
      static_cast<void>(QtConcurrent::run(prepare));
    pending.remove(0, complete);
  });
}

QString uniqueTitle() {
  return QStringLiteral("%1 %2").arg(kPinTitlePrefix).arg(
      QCoreApplication::applicationPid());
}

bool prepare() {
  // Register before mapping: a post-capture preview must not take keyboard
  // focus from the app the user is returning to. Hovering subsequently
  // follows normal mouse focus so pin shortcuts target the hovered capture.
  const auto output = hyprctl(
      {QStringLiteral("eval"),
       QStringLiteral(R"lua(
         local rule = {
           name = "turin-pins",
           match = { class = "^turin$", title = "^turin-pin [0-9]+$" },
           float = true, pin = true, no_initial_focus = true,
           move = { "(monitor_w-window_w-%1)", "(monitor_h-window_h-%1)" },
           no_follow_mouse = false, border_size = 0, rounding = 0,
           no_shadow = true, no_blur = true, no_dim = true,
         }
         if hl.plugin and hl.plugin.hyprbars then
           rule["hyprbars:no_bar"] = true
         end
         hl.window_rule(rule)
       )lua").arg(kPinCornerMargin)});
  return output && !output->toLower().contains("error");
}

bool adopt(const Surface &pin) {
  if (!pin.floating && !hyprDispatch(pinFloatDispatch(pin.handle)))
    return false;
  if (!pin.pinned && !hyprDispatch(pinPinDispatch(pin.handle)))
    return false;
  return preservePinFrame(pin.handle);
}

QVector<Surface> surfaces() {
  QVector<Surface> pins;
  const QJsonArray clients = QJsonDocument::fromJson(
      hyprctl({QStringLiteral("-j"), QStringLiteral("clients")}).value_or(QByteArray())).array();
  for (const QJsonValue &value : clients) {
    const QJsonObject client = value.toObject();
    const QString title = client.value(QStringLiteral("title")).toString();
    if (client.value(QStringLiteral("class")).toString() != QStringLiteral("turin") ||
        !title.startsWith(kPinTitlePrefix + QLatin1Char(' ')) ||
        client.value(QStringLiteral("address")).toString().isEmpty())
      continue;
    const QJsonArray at = client.value(QStringLiteral("at")).toArray();
    const QJsonArray size = client.value(QStringLiteral("size")).toArray();
    if (at.size() == 2 && size.size() == 2)
      pins.push_back({title, client.value(QStringLiteral("address")).toString(), QRect(at.at(0).toInt(), at.at(1).toInt(),
                                   size.at(0).toInt(), size.at(1).toInt()),
                      client.value(QStringLiteral("floating")).toBool(),
                      client.value(QStringLiteral("pinned")).toBool()});
  }
  return pins;
}

QVector<Monitor> monitors() {
  QVector<Monitor> result;
  const QJsonArray monitors = QJsonDocument::fromJson(
      hyprctl({QStringLiteral("-j"), QStringLiteral("monitors")}).value_or(QByteArray())).array();
  for (const QJsonValue &value : monitors) {
    const QJsonObject monitor = value.toObject();
    result.push_back({pinMonitorGeometry(monitor), pinMonitorWorkArea(monitor),
                      monitor.value(QStringLiteral("focused")).toBool()});
  }
  return result;
}

std::optional<QPoint> pointer() {
  const QJsonObject cursor = QJsonDocument::fromJson(
      hyprctl({QStringLiteral("-j"), QStringLiteral("cursorpos")}).value_or(QByteArray())).object();
  if (!cursor.contains(QStringLiteral("x")) || !cursor.contains(QStringLiteral("y")))
    return std::nullopt;
  return QPoint(cursor.value(QStringLiteral("x")).toInt(),
                cursor.value(QStringLiteral("y")).toInt());
}

bool move(const QString &handle, QPoint topLeft) {
  return hyprDispatch(pinMoveDispatch(handle, topLeft.x(), topLeft.y()));
}

bool raise(const QString &handle) {
  return hyprDispatch(pinRaiseDispatch(handle));
}

bool focus(const QString &handle) {
  return hyprDispatch(pinFocusDispatch(handle));
}

bool revealFile(const QString &path, QString &error) {
  const QFileInfo file(path);
  if (!file.isFile()) {
    error = QStringLiteral("Screenshot file is no longer available");
    return false;
  }
  // The generic FileManager1 service can belong to a different application
  // than the user's folder default. Ask the configured application itself;
  // D-Bus-activatable desktop IDs name their service without ".desktop".
  QString application = runForOutput(
      QStringLiteral("xdg-mime"), {QStringLiteral("query"),
                                    QStringLiteral("default"),
                                    QStringLiteral("inode/directory")}).trimmed();
  if (application.endsWith(QLatin1StringView(".desktop"))) {
    application.chop(8);
    bool revealed = false;
    static_cast<void>(runForOutput(
        QStringLiteral("busctl"),
        {QStringLiteral("--user"), QStringLiteral("--timeout=3s"),
         QStringLiteral("--"), QStringLiteral("call"), application,
         QStringLiteral("/org/freedesktop/FileManager1"),
         QStringLiteral("org.freedesktop.FileManager1"), QStringLiteral("ShowItems"),
         QStringLiteral("ass"), QStringLiteral("1"),
         QUrl::fromLocalFile(file.absoluteFilePath()).toString(QUrl::FullyEncoded),
         QString()}, &revealed, 4000));
    if (revealed)
      return true;
  }
  // File managers without ShowItems still open their containing folder via
  // the user's association. Detach: the chosen browser may stay in this process.
  if (QProcess::startDetached(
          QStringLiteral("xdg-open"),
          {QUrl::fromLocalFile(file.absolutePath()).toString(QUrl::FullyEncoded)}))
    return true;
  error = QStringLiteral("Could not open the file browser");
  return false;
}

// The kernel pushes the button the instant it changes, no matter whether the
// pointer ever moves again; the compositor tells the window nothing until it
// does. Without permission to read the devices this reports nothing.
struct PrimaryButtonWatch::State {
  QVector<QPair<int, QSocketNotifier *>> devices;
  /// Advances on every stop(), so a read loop can tell it was stopped.
  quint64 generation = 0;
};

PrimaryButtonWatch::PrimaryButtonWatch(QObject *parent)
    : QObject(parent), state_(std::make_unique<State>()) {}

PrimaryButtonWatch::~PrimaryButtonWatch() { stop(); }

void PrimaryButtonWatch::start() {
  stop();
  QDir devices(QStringLiteral("/dev/input/by-id"));
  const QStringList entries =
      devices.entryList({QStringLiteral("*-event-mouse")},
                        QDir::System | QDir::Files | QDir::NoDotAndDotDot);
  for (const QString &entry : entries) {
    const int fd =
        ::open(QFile::encodeName(devices.filePath(entry)).constData(),
               O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
      continue;
    auto *notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(notifier, &QSocketNotifier::activated, this, [this, fd] {
      const quint64 generation = state_->generation;
      struct input_event events[16];
      for (;;) {
        const ssize_t bytes = ::read(fd, events, sizeof events);
        if (bytes <= 0)
          return;
        const int count = static_cast<int>(bytes / sizeof(input_event));
        for (int index = 0; index < count; ++index) {
          if (events[index].type != EV_KEY || events[index].code != BTN_LEFT)
            continue;
          emit changed(events[index].value != 0);
          // A listener that stopped the watch also closed this device.
          if (state_->generation != generation)
            return;
        }
      }
    });
    state_->devices.push_back({fd, notifier});
  }
}

void PrimaryButtonWatch::stop() {
  ++state_->generation;
  for (const auto &[fd, notifier] : state_->devices) {
    notifier->setEnabled(false);
    notifier->deleteLater();
    ::close(fd);
  }
  state_->devices.clear();
}

} // namespace pinhost
