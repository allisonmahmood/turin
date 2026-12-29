# Verifying Turin

Passing tests are not proof that Turin records. 0.2.0 shipped with every check green and could not record on a machine with an NVIDIA encoder, because no test ran that encoder. A change is proven when the build that ships has done the thing, on the path a user takes, and left evidence.

## Three levels of proof

| Level | Run | Proves | Cannot see |
| --- | --- | --- | --- |
| Tests | `./scripts/test.sh` | The recorder's cut on every encoder path, editing, preview against export, with synthetic sources | Hyprland, the portal, a hardware encoder you don't have |
| CI | every PR, every night, every release | The same on Omarchy stable and on current Arch, then the package installed in a fresh container: the editor opens and the exporter renders a blurred camera | The same; it runs in containers |
| Desktop | `./scripts/verify-desktop.sh PACKAGE_OR_BINARY` | A recording through the real portal with the encoder this machine records with, display changes mid-recording, the screenshot picker opening on and following the pointer across monitors, exports through this session's display | Your real camera and microphone, the picker on your own session |

The nightly run exists because Turin breaks without changing: a dependency update did it twice in one week. When it fails it opens an issue.

`scripts/doctor.sh` checks the desktop first. Run it when a recording or export fails for no visible reason; its messages name causes the app's own errors don't.

## What each change needs

Match the change to its row and run the proof before calling it done. CI runs the first two levels by itself; the desktop level is yours to run.

| Change touches | Proof |
| --- | --- |
| `scripts/capture.py`, `src/recorder*`, `src/recording-*` | Desktop. The encoder, the portal and Hyprland's answers are all outside CI. |
| `src/exporter.cpp`, `src/export-*`, `src/background-blur.*`, `models/` | Tests, plus `tests/packaged-export.sh` on the packaged binary (CI does this). Desktop if the OpenGL setup changed. |
| `packaging/`, `CMakeLists.txt`, a new dependency | CI's fresh-container install. A dependency missing from `PKGBUILD.in` only shows there. |
| `snap/`, the picker, the screenshot editor | `build/snap/omasnap-smoke`. Desktop if the picker's pointer, monitor or layer-surface handling changed: `tests/picker-nested.sh` runs it on two monitors in the nested Hyprland. The picker on a real session is checked by hand. |
| `qml/`, the video editor | Tests: the preview is compared with the export. |
| `src/macos/`, or anything in `src/` and `qml/` a Mac runs too | On a Mac: `scripts/macos/build.sh` and the [shared suite](#the-shared-suite-on-a-mac). Capture itself needs `tests/mac-live.sh`, which the macOS workflow runs. |
| `macos/`, `snap/src/platform/macos/` | On a Mac: `scripts/macos/build.sh`, which runs `turin-mac-tests` offscreen and out of `~/Library`. Shared `snap/` changes need this too. Live proof if the menu bar, the overlay or capture changed; see [On a Mac](#on-a-mac). |
| `scripts/macos/`, what `Turin.app` links or bundles | On a Mac: `scripts/macos/package.sh`, which fails unless `verify-bundle.sh` passes on the bundle it makes. The macOS workflow runs it too. |
| A release | `./scripts/verify-release.sh --publish VERSION`, see [Releasing](releasing.md). Never publish a draft that hasn't passed it. |

## The proof bar

- **Run what ships.** Verify the package from CI or `./scripts/package.sh`, or `build/turin`; say which in the evidence.
- **A stand-in counts only behind the boundary it replaces.** Synthetic sources replace the portal and the devices, nothing after them: the encoder, the hold and the muxer in a test are the ones a recording uses. When a path is chosen at runtime (the encoder is), the tests run every choice, and a software stand-in covers the ones CI has no hardware for.
- **Check that the trigger happened.** Hyprland answers `ok`, or exits 0 with `unknown request`, to requests it didn't carry out. A test that changes the display asserts the answer, or it proves nothing.
- **Show the result, not the launch.** Evidence is a file with the expected frames, a decoded recording with no Turin pixel in it, `VERIFICATION.txt`. "It opened" is not evidence.
- **Name what you could not reach**, and why, in the same message as the result.

## Working on a desktop someone is using

- Record and drive overlays in the nested Hyprland (`scripts/nested-hyprland.sh`, `scripts/nested-portal.sh`), never on the live session. `verify-desktop.sh` does this for you and stops the nested compositor when it ends.
- Use a disposable desktop for release checks. Older test launchers can log out the entire Omarchy session on exit. The child must run without `NOTIFY_SOCKET` and with Hyprland's systemd integration disabled. Never run an old checkout's launcher on an occupied desktop.
- After stopping it, `hyprctl instances` lists one instance. A leftover one keeps rendering on a hidden workspace.
- The camera and microphone are the user's. Turn them on only when asked.

## On a Mac

`Turin.app` is for Apple silicon on macOS 15 or later. It builds against official Qt for macOS (aqtinstall), never Homebrew's: Homebrew Qt links Homebrew's ICU and glib, which no other Mac has, and `build.sh` refuses it.

From a checkout on Apple silicon, install the Xcode command line tools, CMake, Ninja and the official Qt macOS kit. The [macOS workflow](../.github/workflows/macos.yml) pins the Qt version and shows how to install the kit with `aqtinstall`. If it lives outside the default search paths, point `OMACAP_QT_DIR` at the kit’s `macos` directory.

```sh
./scripts/macos/package.sh
(cd dist && shasum -a 256 -c "Turin-$(cat ../VERSION)-arm64.dmg.sha256")
```

Open the matching disk image in `dist/` for the live checks below. For an edit that only needs the build and offscreen tests, run `./scripts/macos/build.sh`.

| Run | Proves |
| --- | --- |
| `scripts/macos/build.sh` | `Turin.app` and `turin-mac-tests` build into `build-macos/` for arm64 and macOS 15, and the tests pass (`ctest` fails if it finds none). Qt comes from `$OMACAP_QT_DIR`, `$CMAKE_PREFIX_PATH`, or the newest `~/omacap-deps/Qt/*/macos`. |
| `scripts/macos/package.sh` | The same, then `dist/Turin.app`: Qt deployed, unused plugins (TLS, network information, SQL) removed, the Cocoa platform plugin present, thinned to arm64, signed inside-out, passed through `verify-bundle.sh`. It carries `turin-video` and the FFmpeg that `ffmpeg.sh` builds once into `build-macos/ffmpeg`. Then the disk image, made in scratch space and mounted to check its copy keeps the signature; only then does it move to `dist/Turin-VERSION-arm64.dmg` with its `.sha256`. Prints both sizes and the image's SHA-256. `--no-build` packages the existing build. |
| `scripts/macos/crashes.py` | Nothing by itself: prints where Turin crashed on this Mac, from the reports macOS keeps. The macOS workflow runs it when a step fails. |
| `scripts/macos/verify-bundle.sh APP` | The six checks below, on any `Turin.app`. Exits 1 if one fails. |

`verify-bundle.sh` checks that:

1. Every library and rpath in every Mach-O resolves inside the bundle or to `/System` and `/usr/lib`, so nothing comes from Homebrew, `/usr/local`, a home directory or a build. Each path is resolved from the Mach-O that declares it and its `..` normalized first, so `@loader_path/../../..` or `/usr/lib/../local` cannot climb out. `Contents/PlugIns/platforms/libqcocoa.dylib` must be there too: Qt opens it by name, so no load command shows it missing.
2. Every Mach-O is arm64 only, built for the macOS platform and macOS 15.0 or earlier (`lipo`, `vtool`).
3. `codesign --verify --deep --strict` passes.
4. `--self-check` renders a styled screenshot offscreen through the bundle's Qt and fonts and checks the PNG it writes, in a clean environment and private state directories, while `DYLD_PRINT_LIBRARIES` shows nothing loaded from outside the bundle, `/System` and `/usr/lib`, each path judged as check 1 judges one (`/System/Volumes`, the data volume, is outside). The bundled offscreen plugin must be in that list: a hardened runtime silences dyld's printing, and an empty list proves nothing.
5. `Info.plist` names `dev.omacap.OmaCap`, with `LSUIElement`, an `LSMinimumSystemVersion` of 15.0 or earlier and a bundled `Turin.icns` icon.
6. `Turin --export` renders a second of video with a blurred camera to MP4 and GIF, using the bundled FFmpeg on a `PATH` with only the system's programs, and loads nothing from outside.

#### The shared suite on a Mac

`build-macos/turin-tests` is the suite `scripts/test.sh` runs on Omarchy: editing, exports, the recorder's states and the commands, with synthetic sources behind the Mac's own movie writer. `tests/mac-suite.sh` runs it in groups, away from your files. Two of its checks compare rendered effects and open windows for that. Playing over cuts is checked on real Macs only: a virtual one is too slow for it. `turin-movie-tests` checks the movie writer alone against FFmpeg: a late picture, a still screen, a microphone that drifts and drops out, and a crash.

#### Recording for real

`tests/mac-live.sh` installs the packaged app on a disposable GitHub-hosted Mac, grants the app alone its permissions, starts it as Finder does and records through its command line. A window flashes and beeps at once, and the movies are judged by what they hold: the exact size, sound in step with the picture, no pixel of Turin's, and a window that stays itself while it is covered, moved, resized and closed. It refuses to run anywhere else. Then it works the picker with the mouse and the keyboard. It has no camera and a virtual microphone.

The macOS workflow (`.github/workflows/macos.yml`, not required) runs `package.sh` on a `macos-15` runner for pull requests that touch `macos/`, `packaging/turin.svg`, `snap/`, the IPC headers `snap/` shares with Linux (`src/record-request.*`, `src/video-ipc.h`), `scripts/macos/` or CMake, and uploads the image. It signs ad hoc. The first build fetches the pinned Sparkle framework. Only a packaged release with an embedded update key checks for updates. The bundle check also requires the Sparkle helpers and validates update settings when a key is supplied.

On a GitHub-hosted Mac, `tests/sparkle.sh` packages with a disposable key and exercises an automatic upgrade over loopback. A windowed editor must hold the old app open. After the editor closes, the new bundle must replace it and relaunch. On a developer Mac the script stops after verifying the signed archive and feed. It replaces the local DMG in `dist/`.

The Mac workflow also runs `tests/login-item.sh` on a disposable desktop. It signs a test app with a temporary self-signed certificate and exercises the real Open at Login menu item against macOS. It checks both answers, a re-signed build, relaunch after opting out and a change made outside Turin. The Sparkle test also checks that the installed app offers Open at Login after the update and still handles an image request. Keep these interactive tests off personal accounts.

On Omarchy stable CI, `tests/pacman-updates.sh` does a fresh install and upgrades the published OmaCap package in a disposable container. It checks the refresh hook and old command, then damages the repository to prove rejection and offline recovery. Never run this script on a host.

### Headless proof and live proof

The bundle checks run offscreen. The hosted upgrade test uses a real editor window and a generated image. Neither proves ScreenCaptureKit, the Screen Recording permission (TCC), or the menu and overlay on a person's desktop. For a change that touches those, someone at the Mac:

1. Opens the image, drags Turin to Applications, and opens it from there.
2. Grants Screen Recording in System Settings, Privacy & Security, then quits and reopens Turin.
3. Presses the capture shortcut (`⌥⇧4` by default), presses Esc to dismiss the picker, then starts another capture from the menu bar.
4. Captures a region, opens its preview, adds an annotation, copies and saves it, then opens the saved file.
5. Points at a window that another covers, checks that it comes to the front in the picker, and captures it.
6. Presses the recording shortcut (`⌥⇧5` by default), picks a window, chooses a real microphone, a camera and app audio, and allows both when asked. Claps at the start and at the end, moves the window behind another, and stops with the shortcut.
7. Edits the recording: a cut, a zoom, the camera moved and its background blurred. Exports it, and checks both claps in the MP4.
8. Records the whole screen and stops from the menu bar. Checks that neither the timer nor the countdown is in it.

### Open at Login

Use the signed release in Applications on a test account. Development builds and copies on the disk image skip this feature. Launch Turin normally. Choose **Open at Login**, then check the menu and System Settings → General → Login Items & Extensions. Sign out and back in. Check that Turin starts quietly, the shortcut works and there is only one menu icon. Disable it in System Settings, reopen the menu and check that the checkmark is gone. After the next Sparkle update, confirm Turin respects that choice. Never log someone out to test this.

### Appearance checks

With isolated settings, check that a fresh launch follows the current desktop theme on macOS and Omarchy. On a test Mac, start in Dark Mode and check for a light flash on the first capture. Switch between Light and Dark with the editor open. Test a [custom palette](../README.md#appearance) by editing its colours while the editor is open. The controls should update without moving annotations or changing the exported PNG. Use a generated image for documentation screenshots. Take recording and picker examples only inside the nested desktop described above.

### Signing and moving the app

- macOS remembers Screen Recording by the app's designated requirement. Signed with a certificate, that is the certificate, which every build shares, so the grant survives rebuilds. Signed ad hoc, it is the build's hash, so every rebuild is a new app to TCC and has to be granted again.
- `package.sh` signs with `$OMACAP_CODESIGN_IDENTITY`; else with a self-signed "OmaCap Local Signing" identity (Keychain Access, Certificate Assistant, Create a Certificate, type Code Signing) if a keychain has one; else ad hoc, with a warning. `$OMACAP_SIGN_KEYCHAIN` names a keychain outside the search list. Unlock it in each SSH session first, or `codesign` fails with `errSecInternalComponent`.
- Local signing uses no hardened runtime: the signature verifies and the designated requirement holds without it. A Developer ID build for other people's Macs needs the hardened runtime and notarization, which `package.sh` does not do yet.
- The disk image keeps the frameworks' symlinks and the signature. To zip the app instead, use `ditto -c -k --keepParent Turin.app Turin.zip`: `ditto` keeps the symlinks and extended attributes, and `--keepParent` puts the `Turin.app` directory itself in the archive, not only its contents. A plain `zip` without `-y` follows the symlinks and breaks the signature.
- A self-signed or ad-hoc app that arrives by browser download or AirDrop is quarantined, and Gatekeeper refuses to open it. On your own Mac, run `xattr -dr com.apple.quarantine /Applications/Turin.app` or choose Open Anyway in Privacy & Security. Only Developer ID and notarization open it without that elsewhere.
- macOS's `/bin/bash` is 3.2. `scripts/macos/` runs on it: no `mapfile`, no associative arrays, and no `"${array[@]}"` of an empty array under `set -u`.

## Gotchas no config confesses

- What the picker hears about the pointer is not a contract. Hyprland 0.57 stopped sending an exclusive overlay the pointer's motion on other monitors, and the position Qt gives for a pointer entering a layer surface has been read wrongly once already. The picker asks `hyprctl cursorpos`; a smoke test that feeds it events proves only what the events assumed.
- FFmpeg moves under the exporter and the preview. 9.1's AAC encoder never finishes one channel at 192 kb/s that starts in silence, and its Matroska reader made each frame end where the next starts, which changed the frame Qt shows at a seek. The exporter waits for FFmpeg without a timeout, so an encoder that spins is an export that never ends, and the tests that export are what catch it.
- Encoders may restamp buffers. `nvh264enc` and every gst-libav encoder start at 1000 hours; `vp8enc` keeps the input's time. Code after an encoder reads capture time from running time (`captured()` in `scripts/capture.py`).
- The exporter needs Xwayland, and finds it by the socket file `/tmp/.X11-unix/X0`. If that file is gone, every export fails with "No OpenGL context" while the X server is still running. `doctor.sh` detects it and prints the repair.
- An agent's shell may carry `LD_LIBRARY_PATH` from an AppImage, which breaks system binaries such as `hyprctl`. Unset it.
- Omarchy stable lags Arch, and desktops run ahead of both. CI installs the same stable package on both Omarchy stable and current Arch, then checks startup and blurred exports. Rebuilding separately on Arch once hid a startup failure when ONNX Runtime changed its symbol version. The last check runs on a desktop.
