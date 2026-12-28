/** @fileoverview hotkey-config.hpp over omacap.conf. A key that is absent
 *  means the default; one that is empty means the user turned it off. */
#include "hotkey-config.hpp"

#include "output-config.hpp"

#include <QDir>
#include <QFileInfo>
#include <QSettings>

namespace {
QString settingOf(Hotkey hotkey) {
  return hotkey == Hotkey::Capture ? QStringLiteral("capture/hotkey")
                                   : QStringLiteral("record/hotkey");
}
} // namespace

QKeySequence savedHotkey(Hotkey hotkey) {
  const QSettings settings(defaultConfigPath(), QSettings::IniFormat);
  if (!settings.contains(settingOf(hotkey)))
    return QKeySequence(Qt::AltModifier | Qt::ShiftModifier |
                        (hotkey == Hotkey::Capture ? Qt::Key_4 : Qt::Key_5));
  return QKeySequence::fromString(settings.value(settingOf(hotkey)).toString(),
                                  QKeySequence::PortableText);
}

void saveHotkey(Hotkey hotkey, const QKeySequence &chosen) {
  const QString path = defaultConfigPath();
  QDir().mkpath(QFileInfo(path).absolutePath());
  QSettings settings(path, QSettings::IniFormat);
  settings.setValue(settingOf(hotkey), chosen.toString(QKeySequence::PortableText));
}
