#!/usr/bin/env bash
# Builds, tests and packages Turin.app into dist/: a standalone arm64 bundle with Qt deployed,
# signed inside-out, proven by verify-bundle.sh, then a drag-to-Applications disk image, made and
# checked in scratch space and moved to dist/Turin-VERSION-arm64.dmg only once it passes.
# Usage: scripts/macos/package.sh [--no-build] [--no-test]
#   --no-build  package the app already in $BUILD_DIR (default build-macos/)
#   --no-test   build without running turin-mac-tests
# Signing: $OMACAP_CODESIGN_IDENTITY, else "OmaCap Local Signing" if a keychain has it, else ad
# hoc. $OMACAP_SIGN_KEYCHAIN names a keychain outside the search list to find the identity in.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
build=${BUILD_DIR:-$repo/build-macos}
dist=$repo/dist

build_step=1
tests=1
for arg in "$@"; do
  case $arg in
    --no-build) build_step=0 ;;
    --no-test) tests=0 ;;
    *)
      echo 'Usage: package.sh [--no-build] [--no-test]' >&2
      exit 2
      ;;
  esac
done

# Scratch space for the disk image, made further down. It holds the image's mount point, so it
# is removed only after a detach succeeds: rm -rf through a live mount would reach into it.
work=
attached=0
cleanup() {
  if ((attached)); then
    if hdiutil detach -quiet "$work/mount" || hdiutil detach -quiet -force "$work/mount"; then
      attached=0
    else
      echo "Left $work in place: $work/mount would not detach." >&2
      return
    fi
  fi
  if [[ -n $work ]]; then
    rm -rf -- "$work"
  fi
}
trap cleanup EXIT

version=$(cat "$repo/VERSION")
if [[ ! $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo 'VERSION must contain a version such as 0.1.0.' >&2
  exit 1
fi
if ((build_step)); then
  if ((tests)); then "$here/build.sh"; else "$here/build.sh" --no-test; fi
fi

built=$build/macos/Turin.app
built_version=$(plutil -extract CFBundleShortVersionString raw -o - "$built/Contents/Info.plist")
if [[ $built_version != "$version" ]]; then
  echo "$built is $built_version, VERSION is $version: rebuild without --no-build." >&2
  exit 1
fi
# Deploy from the Qt the app was built against.
qt=$(cd -- "$(sed -n 's/^Qt6_DIR:PATH=//p' "$build/CMakeCache.txt")/../../.." && pwd)

app=$dist/Turin.app
dmg=$dist/Turin-$version-arm64.dmg
mkdir -p "$dist"
rm -rf -- "$app" "$dmg" "$dmg.sha256"
ditto "$built" "$app"

# Qt's frameworks and plugins. The offscreen platform plugin goes in first, as an extra
# executable, so macdeployqt points it at the bundled frameworks the way it does libqcocoa:
# it is what --self-check and verify-bundle.sh render with.
echo '==> Deploying Qt'
mkdir -p "$app/Contents/PlugIns/platforms"
cp "$qt/plugins/platforms/libqoffscreen.dylib" "$app/Contents/PlugIns/platforms/"
"$qt/bin/macdeployqt" "$app" -no-codesign -qmldir="$repo/qml" \
  -executable="$app/Contents/MacOS/turin-video" \
  -executable="$app/Contents/PlugIns/platforms/libqoffscreen.dylib"
# Sparkle uses Apple's networking stack. Qt needs none of these plugins.
rm -rf -- "$app/Contents/PlugIns/"{tls,networkinformation,sqldrivers}
# The editor plays through FFmpeg and wears the Basic style alone (src/video-app.cpp), but
# macdeployqt brings all that its imports could ever mean. Whatever something left still needs,
# verify-bundle.sh misses.
rm -f -- "$app/Contents/PlugIns/multimedia/libdarwinmediaplugin.dylib"
for style in Fusion FluentWinUI3 Imagine Material Universal iOS macOS; do
  rm -rf -- "$app/Contents/Resources/qml/QtQuick/Controls/$style"
done
rm -rf -- "$app/Contents/Resources/qml/QtQuick/"{NativeStyle,Dialogs,Particles,VectorImage,LocalStorage,Timeline}
find "$app/Contents/PlugIns" -type l ! -exec test -e {} \; -delete
# A plugin of a module that has just gone has nothing left to point at it.
while IFS= read -r -d '' plugin; do
  if ! find -L "$app/Contents/Resources/qml" -samefile "$plugin" 2> /dev/null | grep -q .; then
    rm -f -- "$plugin"
  fi
done < <(find "$app/Contents/PlugIns/quick" -type f -name '*.dylib' -print0 2> /dev/null)
echo '==> Adding FFmpeg'
"$here/ffmpeg.sh" "$build/ffmpeg"
cp "$build/ffmpeg/"{ffmpeg,ffprobe} "$app/Contents/MacOS/"
cp "$build/ffmpeg/FFmpeg-LICENSE" "$app/Contents/Resources/"
echo "    plugins: $(cd "$app/Contents/PlugIns" && find . -name '*.dylib' | sed 's|^\./||' | sort | tr '\n' ' ')"
# Qt opens the Cocoa plugin by name at launch: without it the app opens no window anywhere.
if [[ ! -f $app/Contents/PlugIns/platforms/libqcocoa.dylib ]]; then
  echo "macdeployqt deployed no platforms/libqcocoa.dylib from $qt." >&2
  exit 1
fi

# macdeployqt only copies part of a non-Qt framework. Keep Sparkle's installer
# and progress app intact. This app isn't sandboxed and uses neither XPC service.
sparkle=$app/Contents/Frameworks/Sparkle.framework
install_name_tool -delete_rpath "$(sed -n 's/^CMAKE_CACHEFILE_DIR:INTERNAL=//p' "$build/CMakeCache.txt")/sparkle" \
  "$app/Contents/MacOS/Turin"
rm -rf -- "$sparkle"
ditto "$build/sparkle/Sparkle.framework" "$sparkle"
rm -rf -- "$sparkle/"{Headers,PrivateHeaders,Modules,XPCServices} \
  "$sparkle/Versions/Current/"{Headers,PrivateHeaders,Modules,XPCServices}
cp "$build/sparkle/LICENSE" "$app/Contents/Resources/Sparkle-LICENSE"
if [[ -n ${TURIN_SPARKLE_PUBLIC_KEY:-} ]]; then
  plutil -insert SUPublicEDKey -string "$TURIN_SPARKLE_PUBLIC_KEY" "$app/Contents/Info.plist"
fi

# Official Qt is universal; the app is arm64 only, so its copy of Qt need not carry x86_64.
echo '==> Thinning to arm64'
while IFS= read -r -d '' file; do
  if [[ $(file -b "$file") == Mach-O* && $(lipo -archs "$file") != arm64 ]]; then
    lipo -thin arm64 "$file" -output "$file.arm64"
    mv -- "$file.arm64" "$file"
  fi
done < <(find "$app" -type f -print0)

# Frameworks nothing loads any more, until none is left to go. Each names itself once.
while :; do
  loaded=$(find "$app/Contents" -type f \( -perm -111 -o -name '*.dylib' \) -exec otool -L {} + 2> /dev/null |
    sed -nE 's|^.*/(Qt[A-Za-z0-9]+)\.framework/[^:]* \(.*|\1|p' | sort | uniq -c | awk '$1 > 1 { print $2 }')
  gone=0
  for framework in "$app"/Contents/Frameworks/Qt*.framework; do
    if ! grep -qx "$(basename "$framework" .framework)" <<< "$loaded"; then
      rm -rf -- "$framework"
      gone=1
    fi
  done
  ((gone)) || break
done
# Some of Qt's QML plugins still look for libraries where they were built. The program that loads
# them says where those are.
while IFS= read -r -d '' plugin; do
  while IFS= read -r stray; do
    install_name_tool -delete_rpath "$stray" "$plugin" 2> /dev/null
  done < <(otool -l "$plugin" | awk '$1 == "path" { print $2 }' | grep '/lib$' || true)
done < <(find "$app/Contents/PlugIns/quick" -type f -name '*.dylib' -print0)

identity=${OMACAP_CODESIGN_IDENTITY:-}
keychain=${OMACAP_SIGN_KEYCHAIN:-}
if [[ -z $identity ]]; then
  # Self-signed, so `find-identity -v`, which lists trusted identities only, never shows it.
  identity=$(security find-identity -p codesigning ${keychain:+"$keychain"} 2> /dev/null |
    awk '/"OmaCap Local Signing"/ && !found { print $2; found = 1 }' || true)
fi
if [[ -z $identity ]]; then
  identity=-
  cat >&2 << 'EOF'

WARNING: no "OmaCap Local Signing" identity found, so Turin.app is signed ad hoc.
macOS ties Screen Recording permission to the signature: an ad-hoc app loses it on every
rebuild. Set OMACAP_CODESIGN_IDENTITY (and OMACAP_SIGN_KEYCHAIN for a keychain outside the
search list) to keep it. See docs/verifying.md.

EOF
fi
# No hardened runtime: that is for notarized Developer ID builds, and a self-signed one keeps a
# stable designated requirement without it.
sign=(codesign --force --timestamp=none --sign "$identity")
if [[ -n $keychain && $identity != - ]]; then
  sign+=(--keychain "$keychain")
fi
echo "==> Signing inside-out as $identity"
while IFS= read -r -d '' library; do
  "${sign[@]}" "$library"
done < <(find "$app/Contents/PlugIns" "$app/Contents/Frameworks" -type f \( -name '*.dylib' -o -name '*.so' \) -print0)
"${sign[@]}" "$sparkle/Versions/Current/Autoupdate"
"${sign[@]}" "$sparkle/Versions/Current/Updater.app"
for framework in "$app"/Contents/Frameworks/*.framework; do
  "${sign[@]}" "$framework"
done
for program in ffmpeg ffprobe turin-video; do
  "${sign[@]}" "$app/Contents/MacOS/$program"
done
"${sign[@]}" "$app"

echo '==> Verifying the bundle'
"$here/verify-bundle.sh" "$app"

echo '==> Making the disk image'
work=$(mktemp -d)
image=$(basename "$dmg")
mkdir "$work/root" "$work/mount"
ditto "$app" "$work/root/Turin.app"
ln -s /Applications "$work/root/Applications"
hdiutil create -quiet -volname Turin -srcfolder "$work/root" -format UDZO "$work/$image"
# What ships is the image: its copy must keep the signature and the Applications link.
hdiutil attach -quiet -readonly -nobrowse -noautoopen -mountpoint "$work/mount" "$work/$image"
attached=1
codesign --verify --deep --strict "$work/mount/Turin.app"
if [[ ! -L $work/mount/Applications ]]; then
  echo "$image has no Applications link." >&2
  exit 1
fi
hdiutil detach -quiet "$work/mount"
attached=0
(cd "$work" && shasum -a 256 "$image" > "$image.sha256")
mv -- "$work/$image" "$work/$image.sha256" "$dist/"

app_bytes=$(find "$app" -type f -exec stat -f %z {} + | awk '{ total += $1 } END { print total }')
dmg_bytes=$(stat -f %z "$dmg")
echo
printf '%s  %s (%s bytes)\n' "$(du -sh "$app" | cut -f1)" "$app" "$app_bytes"
printf '%s  %s (%s bytes)\n' "$(du -sh "$dmg" | cut -f1)" "$dmg" "$dmg_bytes"
echo "SHA-256 $(cut -d' ' -f1 "$dmg.sha256")"
