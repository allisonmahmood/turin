# Vendored Omasnap

`snap/` started as a copy of [Omasnap](https://github.com/omacom/omasnap), MIT licensed,
© 2026 Tobi Lütke. See `LICENSE` in this directory.

- Upstream: https://github.com/omacom/omasnap
- Commit: 6771b19de8bcead2b17c16b49f1a8a97445dd8e3 (2026-10-03)
- Left out: the demo `assets/omasnap.gif` and `assets/omasnap.mp4`.

Turin modifies this code freely. The bundled fonts keep their OFL licences and the Lucide
icons their ISC licence (`assets/`).

## What Turin changed

On Omarchy, Turin runs alongside the system Omasnap. They keep separate settings, runtime files and history. Turin retains the `omacap` directories from earlier installations. See [macOS](#macos) for Mac paths.

| | Omasnap | Turin |
| --- | --- | --- |
| App id, layer namespace, window class | `omasnap` | `turin` |
| Runtime files (snapshots, pins, handoffs, region memory) | `$XDG_RUNTIME_DIR/omasnap/` | `turinRuntimeDir()/snap/` |
| Capture instance lock | `…/omasnap.instance` | `turinRuntimeDir()/snap/capture.lock` |
| Recents | `~/.local/state/omasnap/recent` | `~/.local/state/omacap/recent` |
| Config | `~/.config/omasnap/omasnap.conf` | `~/.config/omacap/omacap.conf` ([settings](../README.md#files-and-settings)) |
| Environment | `OMASNAP_*` | `OMACAP_*`; `OMARCHY_SCREENSHOT_DIR` is honoured after `[output] directory` |
| Default filename | `screenshot-{date}_{time}-{app}` | `turin-{date}_{time}-{app}` |
| Self-spawns, notification "Click to edit" | `omasnap` | this executable (a fresh capture's preview is not a spawn) |

### Speed

Turin captures the screen while Qt starts, shows the preview from the capturing process,
and writes and reads PNGs on every core. See [From the key press to the
preview](../docs/architecture.md#from-the-key-press-to-the-preview).

### Interface themes

The picker, editor, pins and recording controls share [`ChromeTheme`](src/chrome-theme.hpp).
Turin follows the active Omarchy theme on Linux and the system appearance
on Mac. [Appearance settings](../README.md#appearance) change
the interface independently of the look applied to screenshots.

### Turin's look

Screenshots wear Turin's look rather than Omasnap's fixed frame. `CaptureLook`
(`src/look.hpp`) holds the backdrop (Omarchy wallpaper, Omasnap's Slate and gradients,
a colour, a chosen image, or Off), padding and corner radius as shares of the canvas
width (Turin's video units: 7% and 1.5% by default), shadow strength (45%), glass
(opaque, light 96%, or a custom opacity) and the canvas aspect (Auto, 16:9, 4:3, 1:1).
`captureLayout()` is the one place the canvas, card and radius are computed, and
`paintCaptureBase()` the one painter for backdrop, shadow and card, so the editor,
exports and spotlight sampling cannot disagree.

- Looks are op-log operations (`Operation::Type::Look`), one undo step each; a slider
  drag commits once, on release.
- Fresh captures start with the last-used look, remembered in
  `~/.local/state/omacap/capture.ini`; the first default is the wallpaper. Opened files
  start plain. Omasnap's `[background]` config is gone.
- The wallpaper is resolved when a document is created, or when a document that never
  had one first shows it; nothing is pinned, kept or handed off before that. Pictures are
  stored once, by content, in `~/.local/state/omacap/backdrops/` and documents refer to
  them by id, so undo, reopening and recents survive a wallpaper change. Recording a
  recent prunes day-old pictures that no recent, pin or open document refers to.
- A fixed aspect grows the canvas around the card and never crops or downscales. It
  applies while the canvas is no larger than 8192 × 8192 logical px (or the Auto
  canvas, if larger); a tall scroll stitch, or a layer dragged far off, keeps Auto.
  Framed growth adds 15 px beyond a layer, then widens back to the aspect. Overflow and
  Image never frame.
- The toolbar's style group has Backdrop, Frame and Glass popovers (`src/editor-look.cpp`).
  Colour… and Image… use the Save As chooser handoff (`src/editor-choosers.cpp`).

### Picker and key guide

- The picker follows the pointer to another monitor until something is picked
  (`CaptureEditor::followPointer()`). Hyprland 0.57 and later send the overlay
  a leave when the pointer goes to another monitor and nothing from there, so
  the leave asks `hyprctl cursorpos` where it went, and the overlay goes on
  asking twice a second for as long as it is up without the pointer: it may
  have left before the overlay appeared, or by way of another overlay. Earlier
  ones gave an exclusive overlay the pointer's motion and presses on other
  monitors too, at positions outside it. Either way that monitor is captured
  on a worker, then the layer surface is recreated on its output; presses
  there are ignored. A monitor that fails is not tried again in that pick.
- A pointer enter never moves the picker by its own position. Which of Qt's
  two positions for a layer surface's enter holds the surface's own coordinates
  has differed between desktops, and the wrong one, on a monitor away from the
  layout's origin, is a point on another monitor: the picker opened under the
  pointer and left for the monitor to its right. The enter asks
  `hyprctl cursorpos` instead, and shows the crosshair at the event's local
  position until the answer.
- The key guide starts folded; `?` or its header opens it.

### Record mode and recordings

- The picker has a Screenshot | Record switch (a click or V) and `--record-picker`
  (internal; `turin --record` uses it). In record mode a picked area gets a record bar
  (`src/editor-record.cpp`) and Enter hands a `RecordRequest` to the video process
  (`src/record-picker.hpp`), starting one with `--record-request` if none answers. The
  overlay closes before the handoff completes. Microphone, camera and desktop audio
  choices are remembered in `capture.ini`, and can be changed once the devices are
  listed.
- While the recording marker exists and names a live process, the video process or its
  capture worker, one PID per line (`src/recording-state.hpp`: inotify plus a pidfd per
  process, no polling), previews and pins paint nothing, take no input and pause their
  countdown, and other screenshot UI refuses to open. Every other window of an open
  editor or pin process (the editor, its choosers, their message boxes, menus and
  tooltips) goes off screen until it ends, and none shown meanwhile maps
  (`RecordingConcealment`). A drag in progress is cancelled, and none starts.
  Desktop notifications are logged instead.
- Every notification's summary is "Turin", with the message as its (escaped) body, so a
  recording can take Turin's toasts down with `omarchy-shell notifications dismiss
  Turin`. A detached shell sends it with `omarchy-notification-send -p`, bounded by
  `timeout`, and lists it in `turinRuntimeDir()/notifications` under that file's lock, as
  the video process's `sendNotification()` does: `?` before sending, then the id it prints.

### macOS

The [menu bar app](../macos/app/app-host.mm) hosts the shared editor. The
Mac platform layer uses [ScreenCaptureKit](src/platform/macos/capture-macos.mm)
for screenshots and [Vision](src/platform/macos/ocr-macos.mm) for text
recognition. See [verification on a Mac](../docs/verifying.md#on-a-mac).

Omasnap is Hyprland-only; Turin also builds this directory for macOS, as `Turin.app`
(`../macos/`). `TURIN_PLATFORM` picks `src/platform/hyprland` or `src/platform/macos`
at link time. Shared code has no `#ifdef`: it branches only on the constants in each
platform's `platform-traits.hpp`, which fold away, so the Hyprland build carries none of
macOS.

- Scroll capture and record mode are Linux's; the command line refuses them on macOS.
- State, recents, backdrops and the config live in `~/Library/Application Support/omacap/`
  (`OMACAP_STATE_DIR` replaces the Application Support parent), runtime files in `~/Library/Caches/omacap/run/`
  (`OMACAP_RUNTIME_DIR`). Nothing goes in `~/Library/Preferences`.
- libdeflate is built in (CMake fetches 1.27).
- Key hints read as macOS writes them: Ctrl+Shift+S is ⌘⇧S.

`README.md` in this directory is upstream's, kept for reference.
