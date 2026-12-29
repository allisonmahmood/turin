#!/bin/bash
# Records for real on a disposable GitHub-hosted Mac: the packaged Turin.app, started by macOS as a
# user starts it and driven by its command line, with nothing but its own permissions. It checks the
# files it leaves. Then it works the picker with the mouse and the keyboard. What a real microphone
# or a camera do, only a person at a Mac can see (docs/verifying.md).
# Usage: tests/mac-live.sh [OUTPUT]   after scripts/macos/package.sh
set -euo pipefail
if [[ ${RUNNER_ENVIRONMENT:-} != github-hosted || ${GITHUB_ACTIONS:-} != true ]]; then
  echo "This records the screen and grants permissions: it needs a disposable GitHub-hosted Mac." >&2
  exit 1
fi
cd "$(dirname "$0")/.."
out=${1:-$PWD/tests/out/mac-live}
mkdir -p "$out" "$HOME/Applications"
app=$HOME/Applications/Turin.app
turin=$app/Contents/MacOS/Turin
export PATH=$app/Contents/MacOS:$PATH
rm -rf "$app"
ditto dist/Turin.app "$app"

# What a person allows in System Settings. Keyed to the app alone, so a recording that starts at all
# shows that turin-video records as Turin.
user=$HOME/Library/Application\ Support/com.apple.TCC/TCC.db
system=/Library/Application\ Support/com.apple.TCC/TCC.db
if [[ ! -e $user ]]; then
  # macOS 27 keeps it in a container of the permission service's, which has it open.
  tccutil reset Microphone dev.omacap.OmaCap > /dev/null 2>&1 || true
  user=$(sudo lsof -Fn -a -u "$(id -un)" -c tccd | sed -n 's/^n\(.*TCC\.db\)$/\1/p' | sed -n 1p)
  [[ -n $user ]] || { echo "Can't find where this Mac keeps the user's permissions." >&2; exit 1; }
fi
tcc() { # As root, which may leave the user's database with files of its own.
  sudo sqlite3 "$1" "$2"
  sudo chown "$(id -un)" "$user"*
}
grant() {
  local database=$1 service=$2 requirement
  codesign -d -r- "$app" 2>&1 | sed -nE 's/^(# )?designated => /=/p' > "$out/requirement"
  csreq -r "$(cat "$out/requirement")" -b "$out/requirement.bin"
  requirement=$(xxd -p "$out/requirement.bin" | tr -d '\n')
  tcc "$database" "INSERT OR REPLACE INTO access
    (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags, indirect_object_identifier)
    VALUES ('$service', 'dev.omacap.OmaCap', 0, 2, 4, 1, X'$requirement', 0, 'UNUSED');"
}
grant "$system" kTCCServiceScreenCapture
grant "$user" kTCCServiceMicrophone
# What this script itself runs as may work the mouse and the keyboard.
for client in /bin/bash /opt/hca/hosted-compute-agent /usr/local/opt/runner/provisioner/provisioner; do
  tcc "$system" "INSERT OR REPLACE INTO access
    (service, client, client_type, auth_value, auth_reason, auth_version, flags, indirect_object_identifier)
    VALUES ('kTCCServicePostEvent', '$client', 1, 2, 4, 1, 0, 'UNUSED');"
done
# macOS also asks every month whether an app may go on capturing without its own picker.
approvals="$HOME/Library/Group Containers/group.com.apple.replayd/ScreenCaptureApprovals.plist"
mkdir -p "$(dirname "$approvals")"
for name in "$turin" "$app/Contents/MacOS/turin-video" dev.omacap.OmaCap; do
  defaults write "$approvals" "$name" -date '3024-01-01 00:00:00 +0000'
done
sudo killall tccd 2> /dev/null || true
killall cfprefsd replayd 2> /dev/null || true
# The Dock would lie over where the HUD must not show. The settings' daemon has just been ended.
until [[ $(defaults read com.apple.dock autohide 2> /dev/null) == 1 ]]; do
  defaults write com.apple.dock autohide -bool true
  sleep 1
done
killall Dock || true

xcrun clang++ -std=c++20 -fobjc-arc -mmacosx-version-min=15.0 -framework AppKit \
  -framework AVFoundation -framework QuartzCore tests/mac-target.mm -o "$out/target"
mkfifo "$out/words"
"$out/target" < "$out/words" > "$out/target.json" 2> "$out/target.log" &
exec 3> "$out/words"
trap 'echo quit >&3 || true; pkill -x turin-video || true; pkill -x Turin || true' EXIT
sleep 3
cat "$out/target.json"

# Turin starts as from Finder; the command line then hands it what to do.
open "$app"
sleep 4
mic=$(system_profiler SPAudioDataType -json 2> /dev/null | grep -c BlackHole || true)
# The last recording; nothing when there is none yet.
newest() { { ls -t "$HOME/Movies/"turin-*.mov 2> /dev/null || true; } | head -1; }
# Records request $2 while running $3, ends it as the shortcut does unless $4 says it ends by
# itself, and leaves the movie as $1.mov.
record() {
  local name=$1 request=$2 before after
  before=$(newest)
  "$turin" --record-request "$request"
  # The devices, the countdown, and a little of nothing happening.
  sleep 8
  screencapture -x "$out/$name-screen.png" || true
  eval "$3"
  [[ ${4:-} == itself ]] || "$turin" --record
  for _ in $(seq 20); do
    after=$(newest)
    if [[ -n $after && $after != "$before" && ! -e $HOME/Library/Caches/omacap/run/recording ]]; then
      cp "$after" "$out/$name.mov"
      echo "$name: $(ffprobe -v error -show_entries stream=codec_type,duration:stream_tags=title -of csv=p=0 "$after" | tr '\n' ' ')"
      return
    fi
    sleep .5
  done
  echo "FAIL: $name left no recording" >&2
  log show --last 1m --predicate 'process CONTAINS[c] "turin" OR process == "tccd"' 2> /dev/null | tail -60 >&2
  return 1
}
request() { python3 -I tests/mac-live-check.py request "$out/target.json" "$1" "$mic"; }

record screen "$(request screen)" 'sleep 5'
record area "$(request area)" 'sleep 4'
record window "$(request window)" 'echo cover >&3; sleep 1.5; echo move >&3; sleep 1.5; echo menu >&3; sleep 2; echo grow >&3; sleep 2; echo uncover >&3; sleep 1'
record closed "$(request window)" 'echo close >&3; sleep 3' itself
sleep 1
screencapture -x "$out/card-screen.png" || true

# The picker. A fresh target, since the last one closed, half under the cover.
echo quit >&3
sleep 1
"$out/target" < "$out/words" > "$out/target.json" 2>> "$out/target.log" &
exec 3> "$out/words"
sleep 3
echo cover >&3
sleep 1
read -r open_x open_y covered_x covered_y edit_x edit_y <<< "$(python3 -I tests/mac-live-check.py places "$out/target.json")"
rm -f "$HOME/Pictures/Screenshots/"turin-*.png
echo "optionshift 21" >&3 # ⌥⇧4
sleep 3
echo "point $open_x $open_y" >&3
sleep 1.5
screencapture -x "$out/picker-screen.png"
echo "click $open_x $open_y" >&3
sleep 3
cp "$HOME/Pictures/Screenshots/"turin-*.png "$out/clicked.png"
before=$(newest)
echo "optionshift 23" >&3 # ⌥⇧5
sleep 3
echo "click $open_x $open_y" >&3
sleep 1.5
screencapture -x "$out/bar-screen.png"
echo "key 36" >&3 # Return
sleep 9
screencapture -x "$out/hud-screen.png"
echo "optionshift 23" >&3
sleep 5
screencapture -x "$out/after-screen.png"
[[ $(newest) != "$before" ]] || { echo "FAIL: the picker recorded nothing" >&2; exit 1; }
cp "$(newest)" "$out/picked.mov"
# Edit on the card: the editor hovers over the desktop, with the keyboard, until Escape.
echo "point $edit_x $edit_y" >&3
sleep 1
echo "click $edit_x $edit_y" >&3
sleep 4
screencapture -x "$out/editor-screen.png"
echo "key 53" >&3
sleep 2
screencapture -x "$out/escaped-screen.png"
python3 -I tests/mac-live-check.py check "$out" "$covered_x" "$covered_y" "$mic"
