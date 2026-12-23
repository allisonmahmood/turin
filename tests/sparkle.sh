#!/bin/bash
# Exercise the release packaging and Sparkle tools without the release keys.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
swift - "$work/key" <<'SWIFT'
import Foundation
import CryptoKit
let key = Curve25519.Signing.PrivateKey()
let path = URL(fileURLWithPath: CommandLine.arguments.last!)
try key.rawRepresentation.base64EncodedData().write(to: path)
try key.publicKey.rawRepresentation.base64EncodedData().write(to: path.appendingPathExtension("pub"))
SWIFT
export TURIN_SPARKLE_PUBLIC_KEY
TURIN_SPARKLE_PUBLIC_KEY=$(cat "$work/key.pub")
OMACAP_CODESIGN_IDENTITY=- scripts/macos/package.sh --no-build
scripts/macos/appcast.sh "$work/key"
test "$(plutil -extract SUPublicEDKey raw -o - dist/Turin.app/Contents/Info.plist)" = "$TURIN_SPARKLE_PUBLIC_KEY"

# This part takes a menu bar item and a shortcut. Only run it on a fresh
# GitHub-hosted desktop, never on a developer's login session.
[[ ${RUNNER_ENVIRONMENT:-} == github-hosted && ${GITHUB_ACTIONS:-} == true ]] || exit 0
version=$(cat VERSION)
# Exercise the verifier used on Linux before replacing the versioned URL with loopback.
python3 scripts/updates/verify-appcast.py dist "$version"
url=http://127.0.0.1:8765/
scripts/macos/appcast.sh "$work/key" "$url"
mkdir "$work/feed"
cp "dist/Turin-$version-arm64.dmg" dist/appcast.xml "$work/feed/"
python3 -u -m http.server 8765 --bind 127.0.0.1 --directory "$work/feed" > "$work/http.log" 2>&1 &
server=$!
install_dir=
cleanup() {
  kill "$server" 2>/dev/null || true
  cat "$work/http.log"
  rm -rf -- "$work"
  if [[ -n $install_dir ]]; then rm -rf -- "$install_dir"; fi
}
trap cleanup EXIT

# Start an older copy of the exact app, with only its build number and
# feed URL changed. The new bundle in the DMG stays byte-for-byte intact.
mkdir -p "$HOME/Applications"
install_dir=$(mktemp -d "$HOME/Applications/turin-update.XXXXXX")
app=$install_dir/Turin.app
exe=$app/Contents/MacOS/Turin
plist=$app/Contents/Info.plist
ditto dist/Turin.app "$app"
plutil -replace CFBundleVersion -string 0.1.0 "$plist"
plutil -replace SUFeedURL -string "${url}appcast.xml" "$plist"
codesign --force --sign - "$app"
QT_QPA_PLATFORM=offscreen "$exe" --self-check "$work/example.png"
# Exercise Finder's Open With path. Passing --file would bypass the invitation
# unconditionally, hiding any race with the initial open-document event.
mkdir -p "$work/state/omacap"
printf '[editor]\nmode=window\n' > "$work/state/omacap/omacap.conf"
open -n -a "$app" --env "OMACAP_STATE_DIR=$work/state" "$work/example.png"
wait_for() {
  local elapsed=0
  until "$@"; do
    if ((elapsed >= 90)); then
      /usr/bin/log show --last 3m --style compact --predicate 'process == "Turin" OR process == "Autoupdate"' | tail -100
      return 1
    fi
    sleep 1
    elapsed=$((elapsed+1))
  done
}
# The app, not the process it may have started to get text recognition ready.
running() {
  local pid
  for pid in $(pgrep -x Turin); do
    [[ $(ps -o args= -p "$pid") == *--warm-text-recognition* ]] || echo "$pid"
  done
}
wait_for grep -q "GET /Turin-$version-arm64.dmg" "$work/http.log"
old=$(running)
[[ $old =~ ^[0-9]+$ ]]
sleep 6
test "$(plutil -extract CFBundleVersion raw -o - "$plist")" = 0.1.0
# Opening an image must not prompt. The normal launch after Sparkle installs
# the new app is the first opportunity to offer Open at Login.
offered() { [[ $(defaults read dev.omacap.OmaCap TurinOfferedOpenAtLogin 2>/dev/null) == 1 ]]; }
if offered; then echo "Offered Open at Login during an editor request" >&2; exit 1; fi
# A second capture toggles the open editor closed, allowing the update.
"$exe"
relaunched() {
  local pid
  pid=$(running)
  [[ $pid =~ ^[0-9]+$ && $pid != "$old" ]] && cmp -s "$plist" dist/Turin.app/Contents/Info.plist
}
wait_for relaunched
wait_for offered
# An incoming request must still reach the editor while the invitation is up.
"$exe" --editor window --file "$work/example.png"
"$exe"
codesign --verify --strict --deep "$app"
kill "$(running)"
echo "Sparkle installed and relaunched Turin $version after the editor closed."
