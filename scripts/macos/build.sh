#!/usr/bin/env bash
# Builds Turin.app and turin-mac-tests (arm64, macOS 15+) into build-macos/, then runs the tests.
# Usage: scripts/macos/build.sh [--no-test] [cmake --build arguments, e.g. --target Turin]
# Qt: $OMACAP_QT_DIR, else $CMAKE_PREFIX_PATH, else the newest ~/omacap-deps/Qt/*/macos.
# Official Qt only: Homebrew's links Homebrew's ICU and glib, which no other Mac has.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
build=${BUILD_DIR:-$repo/build-macos}

run_tests=1
if [[ ${1:-} == --no-test ]]; then
  run_tests=0
  shift
fi
if [[ $(uname -s) != Darwin || $(uname -m) != arm64 ]]; then
  echo 'Turin.app builds on an Apple silicon Mac.' >&2
  exit 1
fi

qt=${OMACAP_QT_DIR:-}
if [[ -z $qt && -z ${CMAKE_PREFIX_PATH:-} && -d $HOME/omacap-deps/Qt ]]; then
  qt=$(find "$HOME/omacap-deps/Qt" -mindepth 2 -maxdepth 2 -type d -name macos | sort -V | tail -n 1)
fi
cmake -S "$repo" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE="${BUILD_TYPE:-Release}" \
  ${qt:+"-DCMAKE_PREFIX_PATH=$qt"} -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON --log-level=NOTICE
# The Qt CMake found, whichever way it was pointed there.
qt6_dir=$(sed -n 's/^Qt6_DIR:PATH=//p' "$build/CMakeCache.txt")
case $qt6_dir in
  /opt/homebrew/* | /usr/local/*)
    echo "Refusing Homebrew Qt ($qt6_dir): set OMACAP_QT_DIR to an official Qt (aqtinstall)." >&2
    exit 1
    ;;
esac
# Keeps the build out of `git status` without a repo-wide ignore rule.
echo '*' > "$build/.gitignore"
cmake --build "$build" --parallel "${JOBS:-$(sysctl -n hw.ncpu)}" "$@"
if ((run_tests)); then
  build=$(cd -- "$build" && pwd) # ctest runs each test in its own directory
  # turin-movie-tests reads its movies back with the FFmpeg the app carries.
  "$repo/scripts/macos/ffmpeg.sh" "$build/ffmpeg"
  PATH=$build/ffmpeg:$PATH ctest --test-dir "$build" --output-on-failure --no-tests=error
fi
