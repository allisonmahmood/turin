#!/usr/bin/env bash
# The screenshot picker, preview and editor across monitors, in a nested Hyprland.
#
#   tests/picker-nested.sh STATE_DIR TURIN_BINARY
#
# STATE_DIR is one scripts/nested-hyprland.sh started. Two headless outputs are added beside
# its own, away from the layout's origin and at different scales, and removed at the end.
# The picker must open on the output under the pointer and stay there, move when the pointer
# goes to the other one, and find a pointer that left before its overlay appeared. The first
# two have broken without Turin changing: what Hyprland sends an overlay about a pointer on
# another monitor, and what Qt reports for a pointer entering one, are outside every other test.
# Neither a usage error, a second capture nor an image opened while the first capture is still
# being copied may take what that one has.
set -euo pipefail
state=$(realpath -- "${1:?the nested Hyprland state directory}")
turin=$(realpath -- "${2:?a turin binary}")
unset LD_LIBRARY_PATH OMARCHY_SCREENSHOT_DIR
instance=$(sed -n 's/^HYPRLAND_INSTANCE_SIGNATURE=//p' "$state/env")
display=$(sed -n 's/^WAYLAND_DISPLAY=//p' "$state/env")
[[ -n $instance && -n $display ]] || { echo "$state/env names no nested Hyprland" >&2; exit 1; }
export HYPRLAND_INSTANCE_SIGNATURE=$instance WAYLAND_DISPLAY=$display

run=$(mktemp -d -p "$state" picker-XXXXXX)
mkdir -p "$run"/{config,data,state,cache,runtime,pictures,tmp}
printf 'XDG_PICTURES_DIR="%s/pictures"\n' "$run" >"$run/config/user-dirs.dirs"
picker=''
cleanup() {
  [[ -z $picker ]] || kill "$picker" 2>/dev/null || true
  hyprctl output remove PICKER-A >/dev/null 2>&1 || true
  hyprctl output remove PICKER-B >/dev/null 2>&1 || true
}
trap cleanup EXIT

# Hyprland answers `ok` only to what it carried out.
ask() {
  local answer
  answer=$(hyprctl "$@")
  [[ $answer == ok ]] || { echo "Hyprland answered '$answer' to: hyprctl $*" >&2; exit 1; }
}
# To the right of the nested window's own output (1600 wide, at the origin): A is 2048x1152
# logical at 1600,0 and B 1280x800 at 3648,377.
ask output create headless PICKER-A
ask output create headless PICKER-B
ask eval 'hl.monitor({ output = "PICKER-A", mode = "2560x1440", position = "1600x0", scale = 1.25 })'
ask eval 'hl.monitor({ output = "PICKER-B", mode = "2560x1600", position = "3648x377", scale = 2 })'
sleep 1

pointer_to() {
  ask dispatch "hl.dsp.cursor.move({ x = $1, y = $2 })"
  sleep 0.3
  local at
  at=$(hyprctl cursorpos)
  [[ $at == "$1, $2" ]] || { echo "The pointer is at $at, not $1, $2" >&2; exit 1; }
}
overlay_on() {
  hyprctl layers -j | jq -r 'to_entries[] | select([.value.levels[][] | .namespace] | index("turin")) | .key' | paste -sd,
}

# For the check that arms it, the picker asks this hyprctl rather than Hyprland's socket, as it
# does without an instance signature: the real one, which moves the pointer to PICKER-B once the
# picker has asked for its monitor and before it gets the answer.
real=$(command -v hyprctl)
mkdir "$run/bin"
cat >"$run/bin/hyprctl" <<WRAPPER
#!/bin/sh
export HYPRLAND_INSTANCE_SIGNATURE='$instance'
answer=\$("$real" "\$@") || exit \$?
if [ "\$1" = monitors ] && [ -e "$run/armed" ]; then
  rm "$run/armed"
  "$real" dispatch 'hl.dsp.cursor.move({ x = 4200, y = 800 })' >"$run/moved"
fi
printf '%s\n' "\$answer"
WRAPPER
chmod +x "$run/bin/hyprctl"
asking=("HYPRLAND_INSTANCE_SIGNATURE=$instance")
open_capture() {
  env "${asking[@]}" XDG_CONFIG_HOME="$run/config" XDG_DATA_HOME="$run/data" XDG_STATE_HOME="$run/state" \
    XDG_CACHE_HOME="$run/cache" TMPDIR="$run/tmp" OMACAP_RUNTIME_DIR="$run/runtime" \
    QT_QPA_PLATFORM=wayland "$turin" "$@" >"$run/log" 2>&1 &
  picker=$!
}
# Waits up to 3 s for the picker to be on the output $1.
lands_on() {
  for _ in $(seq 60); do
    [[ $(overlay_on) == "$1" ]] && return
    sleep 0.05
  done
  return 1
}

# 900 px into PICKER-A. Counting A's origin twice puts that point at 4100, on PICKER-B, which is
# where a picker that misreads the pointer's enter goes.
pointer_to 2500 600
open_capture
seen=''
last=''
for _ in $(seq 60); do
  now=$(overlay_on)
  [[ -z $now || $now == "$last" ]] || { seen+="${seen:+ -> }$now"; last=$now; }
  sleep 0.05
done
[[ $seen == PICKER-A ]] ||
  { echo "FAIL: opened with the pointer on PICKER-A, the picker went: ${seen:-nowhere}" >&2; sed 's/^/  /' "$run/log" >&2; exit 1; }
echo "The picker opened under the pointer, on an output away from the origin, and stayed."

pointer_to 4200 800
lands_on PICKER-B ||
  { echo "FAIL: the pointer went to PICKER-B, the picker is on: $(overlay_on)" >&2; sed 's/^/  /' "$run/log" >&2; exit 1; }
echo "The picker followed the pointer to the next output, at another scale."

# The pointer leaves after the picker chose PICKER-A and before its overlay appears there: the
# overlay gets no enter and no leave, and has to ask.
kill "$picker"
wait "$picker" 2>/dev/null || true
pointer_to 2500 600
touch "$run/armed"
asking=(-u HYPRLAND_INSTANCE_SIGNATURE "PATH=$run/bin:$PATH")
open_capture
asking=("HYPRLAND_INSTANCE_SIGNATURE=$instance")
lands_on PICKER-A ||
  { echo "FAIL: chosen with the pointer on PICKER-A, the picker opened on: $(overlay_on)" >&2; sed 's/^/  /' "$run/log" >&2; exit 1; }
[[ ! -e $run/armed && $(cat "$run/moved") == ok && $(hyprctl cursorpos) == "4200, 800" ]] ||
  { echo "FAIL: the pointer was not moved while the picker started" >&2; exit 1; }
lands_on PICKER-B ||
  { echo "FAIL: the pointer left for PICKER-B before the overlay appeared, the picker is on: $(overlay_on)" >&2; sed 's/^/  /' "$run/log" >&2; exit 1; }
echo "The picker found a pointer that left before its overlay appeared."

# A command line Turin does not understand, or that asks for help, is no second capture, which
# would close the picker.
turin_here() {
  env "${asking[@]}" XDG_CONFIG_HOME="$run/config" XDG_DATA_HOME="$run/data" XDG_STATE_HOME="$run/state" \
    XDG_CACHE_HOME="$run/cache" TMPDIR="$run/tmp" OMACAP_RUNTIME_DIR="$run/runtime" \
    QT_QPA_PLATFORM=wayland "$turin" "$@" >"$run/second.log" 2>&1
}
for usage in -copy '--file -qdebug'; do
  # shellcheck disable=SC2086 # two arguments
  ! turin_here $usage || { echo "FAIL: turin $usage is no usage error" >&2; exit 1; }
done
turin_here --help-all
sleep 0.3
[[ $(overlay_on) == PICKER-B ]] ||
  { echo "FAIL: a usage error or --help-all closed the picker" >&2; exit 1; }
echo "A usage error and --help-all left the picker open."

# A second capture while the first is still being copied: there is no picker to close any more,
# and the preview, the clipboard and the file are the first one's to finish.
kill "$picker"
wait "$picker" 2>/dev/null || true
pointer_to 2500 600
cat >"$run/bin/wl-copy" <<WRAPPER
#!/bin/sh
sleep 2.5
exec "$(command -v wl-copy)" "\$@"
WRAPPER
chmod +x "$run/bin/wl-copy"
asking=("HYPRLAND_INSTANCE_SIGNATURE=$instance" "PATH=$run/bin:$PATH")
open_capture fullscreen
previewed() { hyprctl clients -j | jq -e --argjson pid "$picker" 'any(.[]; .pid == $pid and .mapped)' >/dev/null; }
saved() { compgen -G "$run/pictures/Screenshots/*.png" >/dev/null; }
for _ in $(seq 60); do
  previewed && break
  sleep 0.05
done
previewed && ! saved ||
  { echo "FAIL: no preview ahead of a slow copy" >&2; sed 's/^/  /' "$run/log" >&2; exit 1; }
turin_here
for _ in $(seq 100); do
  saved && break
  sleep 0.05
done
sleep 0.5
saved && previewed && [[ -z $(overlay_on) ]] ||
  { echo "FAIL: a second capture took the first one's preview or file" >&2; sed 's/^/  /' "$run/log" >&2; exit 1; }
echo "A second capture during a slow copy left the first one's preview and file."

# An image to open takes the capture's place, once that has been copied and saved.
kill "$picker"
wait "$picker" 2>/dev/null || true
rm -f "$run/pictures/Screenshots/"*.png
printf 'P3\n1 1\n255\n32 64 128\n' >"$run/test.ppm"
open_capture fullscreen
first=$picker
for _ in $(seq 60); do
  previewed && break
  sleep 0.05
done
open_capture "$run/test.ppm"
editor=$picker
picker=$first
for _ in $(seq 120); do
  [[ -n $(overlay_on) ]] && saved && break
  sleep 0.05
done
[[ -n $(overlay_on) ]] && saved && previewed ||
  { echo "FAIL: an image opened during a slow copy lost the image, the preview or the file" >&2; sed 's/^/  /' "$run/log" >&2; exit 1; }
kill "$editor"
wait "$editor" 2>/dev/null || true
asking=("HYPRLAND_INSTANCE_SIGNATURE=$instance")
echo "An image opened during a slow copy waited for it, and the preview stayed."

# Exercise the real preview process, including Qt's title as Hyprland sees it.
kill "$picker"
wait "$picker" 2>/dev/null || true
pointer_to 2500 600
open_capture --preview "$run/test.ppm"
# PICKER-A ends at (3648, 1152). The preview is inset 14 logical pixels.
in_corner() {
  hyprctl clients -j | jq -e --argjson pid "$picker" '
    any(.[]; .pid == $pid and .pinned and .floating and
        .at[0] + .size[0] == 3634 and .at[1] + .size[1] == 1138)' >/dev/null
}
for _ in $(seq 60); do
  in_corner && break
  sleep 0.05
done
in_corner || { echo "FAIL: preview missed the corner of PICKER-A" >&2; sed 's/^/  /' "$run/log" >&2; exit 1; }
pointer_to 3534 1080
ask dispatch 'hl.dsp.send_shortcut({ mods = "", key = "e" })'
# Leave immediately. The editor belongs to the preview we acted on.
pointer_to 4200 800
lands_on PICKER-A || { echo "FAIL: Edit opened on $(overlay_on) instead of PICKER-A" >&2; exit 1; }
ask dispatch 'hl.dsp.send_shortcut({ mods = "", key = "Escape" })'
echo "The preview landed in the corner and Edit opened on its monitor."
