/** @fileoverview What Turin.app does with a command line once Qt is set
 *  up (main.mm): hand it to the resident app, or be that app. */
#pragma once

#include "capture-request.hpp"

#include <QString>
#include <QStringList>

#include <optional>

/// How this process was started, and what for.
struct AppLaunch {
  /// The command line's request; none when only the app itself was asked
  /// for (Finder, `open`, --agent with nothing else).
  std::optional<CaptureRequest> request;
  /// What to do with a video instead: --record, as the record shortcut;
  /// --record-request and its JSON (src/record-request.h); or the path of
  /// one to open. Empty for none of them.
  QStringList video;
  /// Whether this process may become the resident app: LaunchServices
  /// started it, or --agent asked. A terminal's Turin instead hands its
  /// request to one LaunchServices starts, so the Screen Recording
  /// permission is Turin's rather than the terminal's.
  bool resident = false;
};

/// Delivers `launch.request` to the resident Turin, starting it through
/// LaunchServices when none runs, or, when `launch.resident`, becomes it:
/// the menu bar item, the global hotkey and the agent socket, until the user
/// quits. A command line LaunchServices cannot start one for exits 1 rather
/// than becoming it. Returns the exit code: the request's (2 for usage, 1
/// for failure) once the app knows what became of it, the app's otherwise.
[[nodiscard]] int runApp(const AppLaunch &launch);

/// Reads some text and forgets it, so that macOS has what it needs to do that
/// quickly from then on (warmTextRecognitionOnce()). 0 once it has.
int runTextWarmup();

/// Renders a styled, annotated synthetic screenshot to the PNG at `path`
/// through the export path: the bundled fonts, the look, the PNG writer. Needs
/// no display. 0 once the file reads back at the layout's size with the
/// screenshot's pixels in the card; 1 with the reason on stderr otherwise.
[[nodiscard]] int runSelfCheck(const QString &path);
