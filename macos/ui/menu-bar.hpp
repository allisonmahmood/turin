/** @fileoverview Turin's menu bar item: the app's only lasting UI, since
 *  it has no Dock icon (LSUIElement). The app says what each item does; the
 *  menu bar only draws them and calls back. */
#pragma once

#include "hotkey-config.hpp"

#include <QKeySequence>
#include <QString>

#include <functional>

/// What the menu bar's items do, each called on the GUI thread.
struct MenuBarActions {
  /// Opens the picker.
  std::function<void()> onCapture;
  /// Starts a recording, or stops the one that runs.
  std::function<void()> onRecord;
  /// Opens the clipboard's image in the editor.
  std::function<void()> onEditClipboard;
  /// Opens `path`, an image or a video, in its editor. The menu bar chooses it (an open panel, or
  /// an image dropped on the item).
  std::function<void(const QString &path)> onOpenFile;
  /// Shows the first-run window again (onboarding.hpp).
  std::function<void()> onOpenOnboarding;
  /// The user picked `chosen` for one of the shortcuts. False when it cannot
  /// be registered, so the menu bar keeps showing the old one.
  std::function<bool(Hotkey which, const QKeySequence &chosen)> onHotkeyChanged;
  std::function<bool()> canRestart;
  std::function<void(bool)> setRestarting;
  std::function<void()> onQuit;
};

/// Adds the item to the menu bar for the rest of the process, showing
/// `capture` and `record` as the shortcuts. GUI thread, once.
void installMenuBar(MenuBarActions actions, const QKeySequence &capture,
                    const QKeySequence &record);

/// Whether a recording runs: the item turns into a red dot, and its menu
/// opens on Stop Recording. GUI thread.
void showRecording(bool recording);

/// Cancel a pending or visible invitation before a capture or file open.
void dismissLoginOffer();
