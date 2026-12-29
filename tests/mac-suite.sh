#!/bin/bash
# The suite scripts/test.sh runs on Omarchy, on a Mac: editing, exports, the recorder's states and
# the video process's commands, with synthetic sources behind the Mac's own movie writer. Nothing is
# captured, no device is opened, and everything it writes stays in a scratch directory and tests/out.
# Usage: tests/mac-suite.sh   after scripts/macos/build.sh; needs an ffmpeg with libx264 on PATH,
#        which only the fixtures do. JOBS groups run at once, 4 unless set.
set -euo pipefail
cd "$(dirname "$0")/.."
suite=${BUILD_DIR:-$PWD/build-macos}/turin-tests
mkdir -p tests/out
python3 tests/make-sync-fixture.py
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT

# Runs functions $3... on Qt platform $2 as group $1, away from this account's files.
group() {
  local name=$1 platform=$2 home=$scratch/$1
  shift 2
  mkdir -p "$home/Movies" "$home/state" "$home/run"
  chmod 700 "$home/run"
  env HOME="$home" CFFIXED_USER_HOME="$home" OMACAP_STATE_DIR="$home/state" \
    OMACAP_RUNTIME_DIR="$home/run" QT_QPA_PLATFORM="$platform" QT_MEDIA_BACKEND=ffmpeg \
    QT_FORCE_STDERR_LOGGING=1 "$suite" "$@" > "tests/out/mac-$name.txt" 2>&1
}

# By themselves, after the rest: they judge a playing preview, which a busy Mac shows late. Two of
# them compare rendered effects, which the offscreen platform doesn't draw.
alone=(windowTransparency styledPreviewMatchesExport continuousPreviewAudio playbackCuts)
played=("${alone[@]}")
if [[ $(sysctl -n kern.hv_vmm_present) == 1 ]]; then
  # A virtual Mac takes 80 ms to jump over a cut, and a picture from before it still arrives.
  played=(windowTransparency styledPreviewMatchesExport continuousPreviewAudio:still-window
    continuousPreviewAudio:all-tracks)
  echo 'SKIP   : playing over cuts, which needs a real Mac'
fi
jobs=${JOBS:-4}
running=()
index=0
for ((job = 0; job < jobs; job++)); do groups[job]=; done
while IFS= read -r function; do
  if [[ " ${alone[*]} " != *" $function "* ]]; then
    groups[index % jobs]+=" $function"
    index=$((index + 1))
  fi
done < <("$suite" -platform offscreen -functions 2> /dev/null | sed -n 's/()$//p')
if ((index == 0)); then
  echo 'turin-tests lists no functions.' >&2
  exit 1
fi
for ((job = 0; job < jobs; job++)); do
  # shellcheck disable=SC2086  # a list of names
  group "$job" offscreen ${groups[job]} &
  running+=($!)
done
failed=0
for process in "${running[@]}"; do wait "$process" || failed=1; done
group alone cocoa "${played[@]}" || failed=1
grep -hE '^(PASS|FAIL|SKIP|QFATAL)|^   (Loc|Actual|Expected)|PREVIEW_EXPORT' tests/out/mac-{[0-9],alone}.txt |
  grep -v 'initTestCase\|cleanupTestCase'
if ((failed)); then
  echo 'Some checks failed: see tests/out/mac-*.txt.' >&2
  exit 1
fi
