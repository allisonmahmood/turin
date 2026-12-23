#!/usr/bin/env bash
# Run only in a disposable environment, after installing the release package.
set -euo pipefail
expected_version=${1:?Pass the expected application version}
pacman -Qk turin
desktop-file-validate /usr/share/applications/turin.desktop
test -s /usr/share/icons/hicolor/scalable/apps/turin.svg
test -s /usr/share/licenses/turin/LICENSE
actual_version=$(QT_QPA_PLATFORM=offscreen /usr/bin/turin --version)
test "$actual_version" = "$expected_version"
test /usr/bin/omacap -ef /usr/bin/turin
# Asking for help starts no capture, which would close one that is open.
QT_QPA_PLATFORM=offscreen /usr/bin/turin --help-all | grep '^Usage:' >/dev/null
test -x /usr/lib/turin/turin-video
# The picker opens while the user waits: the video editor's libraries stay out of it.
if ldd /usr/bin/turin | grep -E 'libQt6(Quick|Qml|Multimedia)'; then
  exit 1
fi

test_state=$(mktemp -d)
trap 'rm -rf -- "$test_state"' EXIT
mkdir -p "$test_state"/{data,config,cache,runtime}
chmod 700 "$test_state/runtime"
# Running turin alone opens the capture overlay, which needs Hyprland. The video editor runs
# anywhere: a healthy one stays open on a video, while missing libraries or QML modules, or a
# video it can't open, end the process.
ffmpeg -v error -f lavfi -i testsrc=size=320x180:rate=30:duration=2 -c:v ffv1 "$test_state/demo.mkv"
status=0
XDG_DATA_HOME="$test_state/data" XDG_CONFIG_HOME="$test_state/config" \
  XDG_CACHE_HOME="$test_state/cache" XDG_RUNTIME_DIR="$test_state/runtime" \
  QT_QPA_PLATFORM=xcb QSG_RHI_BACKEND=opengl LIBGL_ALWAYS_SOFTWARE=1 \
  dbus-run-session -- xvfb-run -a timeout 8 /usr/bin/turin "$test_state/demo.mkv" \
  > "$test_state/launch.log" 2>&1 || status=$?
cat "$test_state/launch.log"
test "$status" -eq 124
# A broken binding doesn't end the process, but it is logged.
if grep -E 'qrc:/qml/.*(Error|undefined|Cannot)' "$test_state/launch.log"; then
  exit 1
fi

# The installed exporter renders an edit with a blurred camera, on nothing but the package's
# declared dependencies.
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
for kind in mp4 gif; do
  XDG_DATA_HOME="$test_state/data" XDG_CONFIG_HOME="$test_state/config" \
    XDG_CACHE_HOME="$test_state/cache" XDG_RUNTIME_DIR="$test_state/runtime" LIBGL_ALWAYS_SOFTWARE=1 \
    dbus-run-session -- xvfb-run -a "$repo/tests/packaged-export.sh" /usr/bin/turin "$test_state/export" "$kind"
done

# Hide the blur API for one process. A requested blur must fail explicitly,
# without crashing Turin or silently exporting the original background.
ln -s /usr/lib/libc.so.6 "$test_state/libonnxruntime.so.1"
status=0
LD_LIBRARY_PATH="$test_state" QT_QPA_PLATFORM=offscreen QSG_RHI_BACKEND=opengl QT_QUICK_BACKEND=rhi \
  LIBGL_ALWAYS_SOFTWARE=1 dbus-run-session -- xvfb-run -a timeout 30 /usr/bin/turin \
  --export "$test_state/export/export.json" > "$test_state/error.log" 2>&1 || status=$?
cat "$test_state/error.log"
test "$status" -eq 1
grep -q '"event":"error".*ONNX Runtime' "$test_state/error.log"
