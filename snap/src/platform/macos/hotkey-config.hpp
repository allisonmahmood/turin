/** @fileoverview Turin's two global shortcuts as the user's config keeps
 *  them. The app registers them; the video process names the recording one
 *  in its countdown. */
#pragma once

#include <QKeySequence>

enum class Hotkey {
  Capture, ///< Opens the picker for a screenshot: ⌥⇧4, beside macOS's ⌘⇧4.
  Record,  ///< Starts and stops a recording: ⌥⇧5, beside macOS's ⌘⇧5.
};

/// The user's shortcut, or the default when they never chose one. Empty when
/// they turned it off.
[[nodiscard]] QKeySequence savedHotkey(Hotkey hotkey);
void saveHotkey(Hotkey hotkey, const QKeySequence &chosen);
