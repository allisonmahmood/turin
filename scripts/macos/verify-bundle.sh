#!/usr/bin/env bash
# Proves a Turin.app stands alone, so it runs on a Mac that has never seen a build:
#   1. every library and rpath in every Mach-O resolves inside the bundle or to the system,
#      and the Cocoa platform plugin is bundled
#   2. every Mach-O is arm64 only, built for macOS 15.0 or earlier
#   3. the signature verifies (--deep --strict)
#   4. the bundle renders a screenshot offscreen (--self-check) and dyld loads nothing from
#      outside the bundle, /System or /usr/lib while it does
#   5. Info.plist names dev.omacap.OmaCap as a menu bar app (LSUIElement) for macOS 15.0
#   6. the bundled turin-video, ffmpeg and ffprobe export an edit with a blurred camera to MP4 and
#      GIF, again loading nothing from outside
# Runs every check, then exits 1 if any failed.
# Usage: scripts/macos/verify-bundle.sh path/to/Turin.app
set -euo pipefail

if [[ $# -ne 1 || ! -x $1/Contents/MacOS/Turin ]]; then
  echo 'Usage: verify-bundle.sh path/to/Turin.app' >&2
  exit 2
fi
# Physical path: dyld reports the files it loads by their real paths.
app=$(cd -- "$1" && pwd -P)
exe=$app/Contents/MacOS/Turin
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
failed=0

# Prints check $1's result: ok, or FAIL followed by $3, the problems one per line.
report() {
  if [[ -z $3 ]]; then
    printf 'ok    %s. %s\n' "$1" "$2"
  else
    printf 'FAIL  %s. %s\n' "$1" "$2"
    printf '%s' "$3" | sed 's/^/        /'
    failed=$((failed + 1))
  fi
}

# Prints what dyld reads from Mach-O $1, one per line: "load<TAB>NAME" per library and
# "rpath<TAB>PATH" per rpath, spaces in names kept.
load_commands() {
  otool -l "$1" | awk '
    $1 == "cmd" { cmd = $2; next }
    ($1 == "name" && cmd ~ /^LC_(LOAD|LOAD_WEAK|REEXPORT|LAZY_LOAD|LOAD_UPWARD)_DYLIB$/) ||
    ($1 == "path" && cmd == "LC_RPATH") {
      kind = ($1 == "name") ? "load" : "rpath"
      sub(/^[ \t]*(name|path) /, "")
      sub(/ \(offset [0-9]+\)$/, "")
      print kind "\t" $0
    }'
}

# Prints absolute path $1 with "." and ".." resolved and repeated slashes collapsed, from its
# text alone: where a load path points, whether or not a file is there.
normalize() {
  NORMALIZE=$1 awk 'BEGIN {
    n = split(ENVIRON["NORMALIZE"], part, "/")
    for (i = 1; i <= n; i++) {
      if (part[i] == "" || part[i] == ".") continue
      if (part[i] == "..") { if (k) k--; continue }
      out[++k] = part[i]
    }
    for (i = 1; i <= k; i++) path = path "/" out[i]
    print (k ? path : "/")
  }'
}

# Prints load path $2 of Mach-O $1 as the absolute, normalized path dyld reads: @loader_path is
# $1's directory, @executable_path the executable's. Prints nothing for @rpath or a relative path.
expand() {
  case $2 in
    @executable_path | @executable_path/*) normalize "$app/Contents/MacOS${2#@executable_path}" ;;
    @loader_path | @loader_path/*) normalize "$(dirname "$1")${2#@loader_path}" ;;
    /*) normalize "$2" ;;
  esac
}

# Prints the rpath directories of Mach-O $1, given its load_commands $2, one per line.
rpath_dirs() {
  local kind path
  while IFS=$'\t' read -r kind path; do
    if [[ $kind == rpath ]]; then
      expand "$1" "$path"
    fi
  done <<< "$2"
}

# Prints the file dyld would load for install name $2 in Mach-O $1, searching the rpath
# directories $3 for an @rpath name, or nothing when it finds none.
resolve() {
  local dir
  case $2 in
    @rpath/*)
      while IFS= read -r dir; do
        if [[ -n $dir && -e $dir/${2#@rpath/} ]]; then
          normalize "$dir/${2#@rpath/}"
          return
        fi
      done <<< "$3"
      ;;
    *) expand "$1" "$2" ;;
  esac
}

# True when normalized path $1 is in the bundle or the system's own libraries. /System/Volumes
# is the data volume, which holds Homebrew and /usr/local.
inside() {
  case $1 in
    "$app" | "$app"/*) return 0 ;;
    /System/Volumes/*) return 1 ;;
    /System/* | /usr/lib/*) return 0 ;;
    *) return 1 ;;
  esac
}

# True when macOS version $1, such as 15.0 or 14.6.1, is 15.0 or earlier.
at_most_15() {
  local version='^[0-9]+(\.[0-9]+){0,2}$'
  [[ $1 =~ $version ]] &&
    awk -v v="$1" 'BEGIN { split(v, p, "."); exit !(p[1] * 10000 + p[2] * 100 + p[3] <= 150000) }'
}

machos=()
while IFS= read -r -d '' file; do
  if [[ $(file -b "$file") == Mach-O* ]]; then
    machos+=("$file")
  fi
done < <(find "$app" -type f -print0)
if ((${#machos[@]} == 0)); then
  echo "FAIL  $app holds no Mach-O file" >&2
  exit 1
fi
echo "Verifying $app (${#machos[@]} Mach-O files)"

# 1. Load paths. A library dyld finds only on this Mac (Homebrew, /usr/local, a build or Qt
# directory) is a crash on every other Mac. Every path is resolved from the Mach-O that names
# it and normalized before it is judged, so ".." cannot climb out of the bundle or /usr/lib.
# @rpath resolves along the image's own rpaths, then the executable's, as dyld searches for a
# plugin Qt opens. A bundled library must also be a real file in the bundle, not a symlink out.
problems=
exe_dirs=$(rpath_dirs "$exe" "$(load_commands "$exe")")
for image in "${machos[@]}"; do
  rel=${image#"$app"/}
  commands=$(load_commands "$image")
  dirs=$(rpath_dirs "$image" "$commands")$'\n'$exe_dirs
  while IFS=$'\t' read -r kind path; do
    case $kind in
      rpath)
        dir=$(expand "$image" "$path")
        if [[ -z $dir ]] || ! inside "$dir"; then
          problems+="$rel: rpath $path is outside the bundle and the system"$'\n'
        fi
        ;;
      load)
        target=$(resolve "$image" "$path" "$dirs")
        if [[ -z $target ]]; then
          problems+="$rel: loads $path, which is neither in the bundle nor the system's"$'\n'
        elif ! inside "$target"; then
          problems+="$rel: loads $path, which is $target, outside the bundle and the system"$'\n'
        elif [[ $target == "$app"/* && $(realpath "$target" 2> /dev/null || true) != "$app"/* ]]; then
          problems+="$rel: loads $path, which is not a file in the bundle"$'\n'
        fi
        ;;
    esac
  done <<< "$commands"
done
# Qt opens its platform plugin by name at launch, so no load command names it.
if [[ ! -f $app/Contents/PlugIns/platforms/libqcocoa.dylib ]]; then
  problems+="Contents/PlugIns/platforms/libqcocoa.dylib is missing: Qt has no Cocoa platform"$'\n'
fi
report 1 'Every library and rpath resolves inside the bundle or to /System, /usr/lib; Cocoa plugin bundled' "$problems"

# 2. Architecture, platform and deployment target.
problems=
for image in "${machos[@]}"; do
  rel=${image#"$app"/}
  # macOS kills lipo reading a Mach-O whose signature already failed at launch, so a failure
  # here is a problem to report, not the end of the run.
  archs=$(lipo -archs "$image" 2> /dev/null || true)
  if [[ $archs != arm64 ]]; then
    problems+="$rel: ${archs:-no architecture lipo can read}, not arm64 alone"$'\n'
  fi
  # "PLATFORM MINOS" per LC_BUILD_VERSION.
  builds=$(vtool -show-build "$image" | awk '$1 == "platform" { platform = $2 } $1 == "minos" { print platform, $2 }' || true)
  if [[ -z $builds ]]; then
    problems+="$rel: no LC_BUILD_VERSION"$'\n'
    continue
  fi
  while read -r platform minos; do
    if [[ $platform != MACOS ]]; then
      problems+="$rel: built for $platform, not macOS"$'\n'
    fi
    if ! at_most_15 "$minos"; then
      problems+="$rel: needs macOS $minos"$'\n'
    fi
  done <<< "$builds"
done
report 2 'Every Mach-O is arm64 only, built for macOS 15.0 or earlier' "$problems"

# 3. Signature.
problems=
if ! codesign --verify --deep --strict --verbose=2 "$app" > "$tmp/codesign" 2>&1; then
  problems=$(grep -v -e '^--prepared:' -e '^--validated:' "$tmp/codesign" || true)$'\n'
fi
signer=$(codesign -dvv "$app" 2>&1 | awk -F= '
  $1 == "Authority" && !found { print "signed by " $2; found = 1 }
  $1 == "Signature" && $2 == "adhoc" { print "ad-hoc signature"; found = 1 }' || true)
report 3 "codesign --verify --deep --strict passes (${signer:-unsigned})" "$problems"
# What TCC keys a permission on: ad hoc, the cdhash, which every build changes; signed, the
# certificate, which every build shares.
codesign -d -r- "$app" 2>&1 | sed -nE 's/^(# )?designated => /        designated requirement: /p' || true

# 4. A real render through the bundle, in a clean environment and private state directories.
# DYLD_PRINT_LIBRARIES lists every file dyld maps; a hardened runtime would silence it, so
# the bundled offscreen plugin must appear in the list for the check to count.
problems=
png=$tmp/self-check.png
mkdir -m 700 "$tmp/state" "$tmp/run"
status=0
env -i HOME="$HOME" PATH=/usr/bin:/bin TMPDIR="${TMPDIR:-/tmp}" \
  OMACAP_STATE_DIR="$tmp/state" OMACAP_RUNTIME_DIR="$tmp/run" \
  QT_QPA_PLATFORM=offscreen DYLD_PRINT_LIBRARIES=1 \
  "$exe" --self-check "$png" > "$tmp/stdout" 2> "$tmp/stderr" || status=$?
if ((status != 0)); then
  problems+="--self-check exited $status"$'\n'
fi
if [[ ! -s $png || $(od -An -tx1 -N8 "$png" | tr -d ' \n') != 89504e470d0a1a0a ]]; then
  problems+="--self-check wrote no PNG"$'\n'
fi
# "dyld[PID]: <UUID> PATH", or "<no uuid>" for a Mach-O built without one.
sed -nE 's/^dyld\[[0-9]+\]: <[^>]*> //p' "$tmp/stderr" | sort -u > "$tmp/loaded"
# Judged as check 1 judges load paths: normalized, and /System/Volumes is outside.
while IFS= read -r path; do
  if ! inside "$(normalize "$path")"; then
    problems+="loaded from outside: $path"$'\n'
  fi
done < "$tmp/loaded"
if ! grep -qxF "$app/Contents/PlugIns/platforms/libqoffscreen.dylib" "$tmp/loaded"; then
  problems+="dyld never listed the bundled offscreen plugin"$'\n'
fi
if [[ -n $problems ]]; then
  problems+=$(grep -v '^dyld\[' "$tmp/stderr" | tail -n 20 || true)$'\n'
fi
listed=$(wc -l < "$tmp/loaded" | tr -d ' ')
bundled=$(grep -cF "$app/" "$tmp/loaded" || true)
report 4 "--self-check renders offscreen, loading only the bundle's libraries and the system's ($listed listed, $bundled from the bundle)" "$problems"
if [[ -s $png ]]; then
  echo "        $(file -b "$png")"
fi

# 5. Bundle metadata.
problems=
plist=$app/Contents/Info.plist
identifier=$(plutil -extract CFBundleIdentifier raw -o - "$plist" 2> /dev/null || true)
menu_bar=$(plutil -extract LSUIElement raw -o - "$plist" 2> /dev/null || true)
minimum=$(plutil -extract LSMinimumSystemVersion raw -o - "$plist" 2> /dev/null || true)
version=$(plutil -extract CFBundleShortVersionString raw -o - "$plist" 2> /dev/null || true)
icon=$(plutil -extract CFBundleIconFile raw -o - "$plist" 2> /dev/null || true)
if [[ $icon != Turin.icns || ! -s $app/Contents/Resources/Turin.icns ]]; then
  problems+="Missing Turin.icns or CFBundleIconFile"$'\n'
fi
if [[ $identifier != dev.omacap.OmaCap ]]; then
  problems+="CFBundleIdentifier is '$identifier', not dev.omacap.OmaCap"$'\n'
fi
if [[ $menu_bar != true ]]; then
  problems+="LSUIElement is '$menu_bar', not true"$'\n'
fi
if ! at_most_15 "$minimum"; then
  problems+="LSMinimumSystemVersion is '$minimum', not 15.0 or earlier"$'\n'
fi
sparkle=$app/Contents/Frameworks/Sparkle.framework
if [[ ! -x $sparkle/Autoupdate || ! -x $sparkle/Updater.app/Contents/MacOS/Updater ]]; then
  problems+="Missing Sparkle installer or progress app"$'\n'
fi
if [[ -n ${TURIN_SPARKLE_PUBLIC_KEY:-} ]]; then
  if [[ $(plutil -extract SUPublicEDKey raw -o - "$plist") != "$TURIN_SPARKLE_PUBLIC_KEY" ||
        $(plutil -extract CFBundleVersion raw -o - "$plist") != "$version" ||
        $(plutil -extract SUFeedURL raw -o - "$plist") != https://allisonmahmood.github.io/turin/appcast.xml ]]; then
    problems+="Wrong update key, version or feed"$'\n'
  fi
  for setting in SUEnableAutomaticChecks SUAutomaticallyUpdate SURequireSignedFeed SURequireFeedBundleIdentifier SUVerifyUpdateBeforeExtraction; do
    if [[ $(plutil -extract "$setting" raw -o - "$plist") != true ]]; then
      problems+="Missing $setting"$'\n'
    fi
  done
fi
report 5 "Info.plist names dev.omacap.OmaCap, LSUIElement true, LSMinimumSystemVersion $minimum (version $version)" "$problems"

# 6. An export, as the editor starts one: Qt Quick, its QML modules, Metal, Vision and FFmpeg, on
# a PATH with nothing but the system's own programs.
problems=
video=$tmp/video
mkdir "$video"
bundled=$app/Contents/MacOS
if ! { "$bundled/ffmpeg" -v error -f lavfi -i testsrc2=size=640x360:rate=30:duration=1 -c:v ffv1 "$video/screen.mkv" &&
  "$bundled/ffmpeg" -v error -f lavfi -i testsrc2=size=640x480:rate=30:duration=1 -c:v ffv1 "$video/camera.mkv" &&
  "$bundled/ffmpeg" -v error -f lavfi -i sine=duration=1 -c:a pcm_s16le "$video/mic.wav"; } 2> "$tmp/stderr"; then
  problems+="ffmpeg could not make a recording to export: $(tail -n 3 "$tmp/stderr")"$'\n'
fi
for kind in mp4 gif; do
  gif=false
  [[ $kind == gif ]] && gif=true
  cat > "$video/$kind.json" << JSON
{"edit": {"duration": 1, "spans": [[0, 1]], "cameraBlur": 0.6}, "session": "$video",
 "output": "$video/export.$kind", "gif": $gif, "width": 640, "fps": 30, "aspect": 1.7777,
 "sourceWidth": 640, "screenStart": 0, "cameraStart": 0}
JSON
  env -i HOME="$HOME" PATH=/usr/bin:/bin TMPDIR="${TMPDIR:-/tmp}" \
    OMACAP_STATE_DIR="$tmp/state" OMACAP_RUNTIME_DIR="$tmp/run" QT_QPA_PLATFORM=offscreen \
    QT_QUICK_BACKEND=rhi DYLD_PRINT_LIBRARIES=1 \
    "$exe" --export "$video/$kind.json" > "$tmp/stdout" 2> "$tmp/stderr" || true
  if ! grep -q '"event":"done"' "$tmp/stdout"; then
    problems+="the $kind export failed: $(tail -n 3 "$tmp/stdout")"$'\n'
    problems+=$(grep -v '^dyld\[' "$tmp/stderr" | tail -n 10 || true)$'\n'
    continue
  fi
  frames=$("$bundled/ffprobe" -v error -select_streams v:0 -count_frames \
    -show_entries stream=nb_read_frames -of csv=p=0 "$video/export.$kind")
  if [[ $frames != 30 ]]; then
    problems+="the $kind export has $frames frames, not 30"$'\n'
  fi
  while IFS= read -r path; do
    if ! inside "$(normalize "$path")"; then
      problems+="loaded from outside: $path"$'\n'
    fi
  done < <(sed -nE 's/^dyld\[[0-9]+\]: <[^>]*> //p' "$tmp/stderr" | sort -u)
done
report 6 'turin-video exports an edit to MP4 and GIF with the bundled FFmpeg' "$problems"

if ((failed)); then
  echo "$failed of 6 checks failed for $app" >&2
  exit 1
fi
echo "All 6 checks passed for $app"
