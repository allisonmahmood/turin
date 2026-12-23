/** @fileoverview hyprctl.hpp over Hyprland's request socket: one connection a
 *  request, which Hyprland closes once it has answered. */
#include "hyprctl.hpp"

#include "unix-socket.h"

#include <QProcess>
#include <QtEnvironmentVariables>

namespace {
/// The request as hyprctl words it: its flags, a slash, the command.
QByteArray worded(QStringList arguments) {
  if (arguments.first() == QStringLiteral("--batch"))
    return "[[BATCH]]" + arguments.sliced(1).join(QLatin1Char(' ')).toUtf8();
  // hyprctl takes -j on either side of the command.
  const bool json = arguments.removeAll(QStringLiteral("-j")) > 0;
  return (json ? "j/" : "/") + arguments.join(QLatin1Char(' ')).toUtf8();
}

std::optional<QByteArray> runHyprctl(const QStringList &arguments, int timeoutMs) {
  QProcess process;
  process.start(QStringLiteral("hyprctl"), arguments);
  if (!process.waitForFinished(timeoutMs)) {
    process.kill();
    process.waitForFinished(500);
    return std::nullopt;
  }
  if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
    return std::nullopt;
  return process.readAllStandardOutput();
}
} // namespace

std::optional<QByteArray> hyprctl(const QStringList &arguments, int timeoutMs) {
  const QByteArray instance = qgetenv("HYPRLAND_INSTANCE_SIGNATURE");
  if (instance.isEmpty())
    return runHyprctl(arguments, timeoutMs);
  return askUnixSocket(qgetenv("XDG_RUNTIME_DIR") + "/hypr/" + instance + "/.socket.sock",
                       worded(arguments), Answer::UntilClosed, timeoutMs);
}
