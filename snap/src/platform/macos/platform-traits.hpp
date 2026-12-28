/** @fileoverview What macOS offers, as constants shared code branches on.
 *  Each platform has its own copy; the include path picks one, so the
 *  branches fold away at compile time. */
#pragma once

#include <QString>
#include <QStringView>
#include <Qt>

#include <array>
#include <utility>

/// Recording from the picker's record mode.
inline constexpr bool kPlatformRecord = true;
/// Scroll capture (S in the picker).
inline constexpr bool kPlatformScrollCapture = false;
/// The modifier of the desktop's window chords, such as ⌘W to close. Qt
/// calls the Command key Control on macOS.
inline constexpr Qt::KeyboardModifier kPlatformWindowModifier = Qt::ControlModifier;
/// The key behind kPlatformWindowModifier.
inline constexpr Qt::Key kPlatformWindowKey = Qt::Key_Control;

/// Key names as macOS writes them: "Ctrl+Shift+S" is "⌘⇧S", and a modifier
/// named on its own ("Shift snaps") becomes its symbol. Ctrl and Super are
/// both ⌘, since Qt's Control is the Command key and the window chords use
/// it. Only whole words are modifiers, so "Alternate" stays as it is.
inline QString platformKeyText(const QString &text) {
  static constexpr std::array<std::pair<QStringView, QChar>, 4> modifiers{{
      {u"Ctrl", QChar(0x2318)},  // ⌘
      {u"Super", QChar(0x2318)}, // ⌘
      {u"Alt", QChar(0x2325)},   // ⌥
      {u"Shift", QChar(0x21E7)}, // ⇧
  }};
  QString shown;
  shown.reserve(text.size());
  for (qsizetype index = 0; index < text.size();) {
    const bool wordStart = index == 0 || !text.at(index - 1).isLetterOrNumber();
    bool replaced = false;
    for (const auto &[name, symbol] : modifiers) {
      const qsizetype end = index + name.size();
      if (!wordStart || !QStringView(text).sliced(index).startsWith(name) ||
          (end < text.size() && text.at(end).isLetterOrNumber()))
        continue;
      shown += symbol;
      index = end < text.size() && text.at(end) == u'+' ? end + 1 : end;
      replaced = true;
      break;
    }
    if (!replaced)
      shown += text.at(index++);
  }
  return shown;
}

/// Where Turin keeps state between runs (`omacap/` under it):
/// ~/Library/Application Support, or $OMACAP_STATE_DIR when set.
[[nodiscard]] QString platformStateRoot();
/// Where the user's config lives (`omacap/omacap.conf` under it): the state
/// root, since QStandardPaths' config location on macOS is
/// ~/Library/Preferences, which belongs to the system's plists.
[[nodiscard]] QString platformConfigRoot();
/// `caches`/omacap/run, the runtime directory turinRuntimeDir() uses
/// without $OMACAP_RUNTIME_DIR, with it and `caches`/omacap each made or
/// kept a private 0700 directory of this user's, never a link. Empty when
/// either is not.
[[nodiscard]] QString runtimeDirUnder(const QString &caches);

class QImage;
/// The picture in the file at `path`: what Qt reads, else what ImageIO
/// reads (HEIC, TIFF, WebP) within the clipboard's decode budget. Null, with
/// `error` set, when neither reads it. Any thread.
[[nodiscard]] QImage loadImageFile(const QString &path, QString &error);
