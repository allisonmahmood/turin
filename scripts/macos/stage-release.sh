#!/bin/bash
# Add the signed Mac build to the existing, still-private draft from this commit.
set -euo pipefail
cd "$(dirname "$0")/../.."
version=$(cat VERSION)
tag=v$version
commit=$(git rev-parse HEAD)
draft=$(gh release view "$tag" --json isDraft,targetCommitish,databaseId \
  --jq 'select(.isDraft) | [.targetCommitish,.databaseId] | @tsv')
[[ "${draft%%$'\t'*}" == "$commit" && -z $(git status --porcelain) ]] || {
  echo "Use a clean checkout of the draft commit." >&2; exit 1;
}
tools=${BUILD_DIR:-$PWD/build-macos}/sparkle/bin
./scripts/macos/build.sh
export TURIN_SPARKLE_PUBLIC_KEY OMACAP_CODESIGN_IDENTITY
OMACAP_CODESIGN_IDENTITY=$(gh variable get TURIN_MAC_IDENTITY)
[[ $OMACAP_CODESIGN_IDENTITY =~ ^[0-9A-F]{40}$ ]] || {
  echo "TURIN_MAC_IDENTITY must be the 40-digit uppercase certificate hash." >&2; exit 1;
}
TURIN_SPARKLE_PUBLIC_KEY=$(gh variable get TURIN_SPARKLE_PUBLIC_KEY)
[[ -n $TURIN_SPARKLE_PUBLIC_KEY && $("$tools/generate_keys" --account turin -p) == "$TURIN_SPARKLE_PUBLIC_KEY" ]] || {
  echo "The turin Keychain key must match TURIN_SPARKLE_PUBLIC_KEY." >&2; exit 1;
}
./scripts/macos/package.sh --no-build
requirement=$(codesign -d -r- dist/Turin.app 2>&1 | sed -nE 's/^(# )?designated => //p')
[[ -n $requirement && $requirement != cdhash* ]] || {
  echo "Release builds need the persistent Mac signing identity." >&2; exit 1;
}
./scripts/macos/appcast.sh
{
  echo "Commit: $commit"
  echo "Designated requirement: $requirement"
  (cd dist && shasum -a 256 "Turin-$version-arm64.dmg" appcast.xml)
} > dist/MACOS.txt
[[ $(gh release view "$tag" --json isDraft,databaseId --jq 'select(.isDraft) | .databaseId') == "${draft#*$'\t'}" ]] || {
  echo "The draft changed during packaging. Nothing was uploaded." >&2; exit 1;
}
# FFmpeg's source goes where the programs built from it do, as its licence asks.
gh release upload "$tag" "dist/Turin-$version-arm64.dmg" dist/appcast.xml dist/MACOS.txt \
  "${BUILD_DIR:-$PWD/build-macos}/ffmpeg/"ffmpeg-*.tar.xz --clobber
