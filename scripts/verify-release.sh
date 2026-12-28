#!/usr/bin/env bash
# Verifies a draft release on a Hyprland desktop, and publishes it with --publish.
#
#   scripts/verify-release.sh [--publish] [--desktop-container NAME] VERSION
#
# Downloads the draft's files, checks them, and runs scripts/verify-desktop.sh on the package
# the release will ship. Run it from a clean checkout of the release's commit, so the tests are
# the ones that commit has. With --publish, the evidence is attached and the release goes
# public. What is published is the release that was verified: a tag can come to name another
# draft while the checks run, so the draft is held by its id and its files by their checksums.
# A failed upload can leave staged files in the unpublished draft. Retry to replace them.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$repo"
publish=false
[[ ${1:-} == --publish ]] && { publish=true; shift; }
desktop=''
if [[ ${1:-} == --desktop-container ]]; then
  desktop=${2:?Pass a running desktop container}
  [[ $desktop =~ ^[[:alnum:]][[:alnum:]_.-]*$ ]] || exit 1
  shift 2
fi
version=${1:?the version to verify, e.g. 0.2.1}
[[ $version == "$(cat VERSION)" && $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]
tag=v$version
commit=$(git rev-parse HEAD)
evidence=VERIFICATION.txt

release=$(gh release view "$tag" --json databaseId,isDraft --jq 'select(.isDraft) | .databaseId')
[[ -n $release ]] || { echo "$tag is not a draft; published releases are never changed." >&2; exit 1; }
api="repos/{owner}/{repo}/releases/$release"
# The draft's files as GitHub holds them, one "checksum  name" a line as sha256sum prints
# them, without the evidence. Stop if the draft is published or retargeted.
held() {
  gh api "$api" --jq "select(.draft and (.prerelease | not) and .tag_name == \"$tag\"
    and .target_commitish == \"$commit\") | .assets[] | select(.name != \"$evidence\")
    | \"\\(.digest | ltrimstr(\"sha256:\"))  \\(.name)\"" | sort
}

assets=$(mktemp -d)
trap 'rm -rf -- "$assets"' EXIT
gh release download "$tag" --dir "$assets"
rm -f -- "$assets/$evidence"
expected_commit=$(sed -n 's/^Commit: //p' "$assets/BUILD-INFO.txt")
[[ $expected_commit == "$commit" ]] || {
  echo "Check out the release's commit first: git switch --detach $expected_commit" >&2; exit 1;
}
verified=$(cd "$assets" && sha256sum -- * | sort)
# Whether the draft still holds exactly the verified files. A failed request is a no.
unchanged() { now=$(held) && [[ $now == "$verified" ]]; }
unchanged || { echo "The files downloaded for $tag are not the ones draft $release holds." >&2; exit 1; }
(cd "$assets" && sha256sum --check SHA256SUMS)
# Edited tests or scripts would verify something the commit doesn't.
changes=$(git status --porcelain)
[[ -z $changes ]] || { echo "This checkout has changes; verify from a clean checkout of $commit." >&2; exit 1; }

export TURIN_SPARKLE_PUBLIC_KEY TURIN_SIGNING_KEY
TURIN_SPARKLE_PUBLIC_KEY=$(gh variable get TURIN_SPARKLE_PUBLIC_KEY)
TURIN_SIGNING_KEY=$(gh variable get TURIN_SIGNING_KEY)
grep -Fxq "Commit: $commit" "$assets/MACOS.txt"
requirement=$(grep '^Designated requirement: identifier ' "$assets/MACOS.txt")
(cd "$assets" && sha256sum "Turin-$version-arm64.dmg" appcast.xml | cmp - <(tail -n +3 MACOS.txt))
scripts/updates/verify-appcast.py "$assets" "$version"
# The Mac app carries FFmpeg, whose licence asks for its source where the app is.
compgen -G "$assets/ffmpeg-*.tar.xz" > /dev/null || { echo "The draft lacks FFmpeg's source." >&2; exit 1; }
latest=$(gh release view --json tagName --jq .tagName)
[[ $(vercmp "$version" "${latest#v}") -gt 0 ]] || { echo "Version must increase" >&2; exit 1; }
# v0.2.2 was Linux-only. Once Macs are enrolled, preserve the identity
# macOS uses for Screen Recording, even if a repository variable changes.
if [[ $latest != v0.2.2 ]]; then
  previous=$(gh release download "$latest" --pattern MACOS.txt --output - | grep '^Designated requirement: identifier ')
  [[ $requirement == "$previous" ]] || {
    echo "Mac signing identity changed since $latest. Check the signing certificate." >&2; exit 1;
  }
fi

package=$assets/turin-$version-1-x86_64.pkg.tar.zst
if [[ -n $desktop ]]; then
  # Only the package crosses to the test desktop. Check its digest and the
  # test checkout there, and require a fresh report from the same verifier.
  digest=$(sha256sum "$package" | cut -d' ' -f1)
  docker exec -i --user tester "$desktop" bash -ec '
    source "$HOME/desktop.env" </dev/null >&2
    cd "$HOME/turin"
    test "$(git rev-parse HEAD)" = "$1"
    changes=$(git status --porcelain)
    test -z "$changes"
    work=$(mktemp -d)
    trap "rm -rf -- \"$work\"" EXIT
    cat > "$work/$2"
    echo "$3  $work/$2" | sha256sum --check >&2
    rm -f VERIFICATION.txt
    ./scripts/verify-desktop.sh "$work/$2" >&2
    cat VERIFICATION.txt
  ' bash "$commit" "${package##*/}" "$digest" < "$package" > "$evidence"
  echo "Verified on an isolated Hyprland desktop in a container." >> "$evidence"
else
  "$repo/scripts/verify-desktop.sh" "$package"
fi
grep -q "^Turin $version " "$evidence"
grep -Fxq "Source: $commit" "$evidence"
grep -Fxq "PASS: this build records and exports on this desktop." "$evidence"

if ! $publish; then
  echo "Verified, not published. Run again with --publish."
  exit 0
fi
unchanged || { echo "$tag changed while it was being verified; nothing was published." >&2; exit 1; }
[[ $(gh api 'repos/{owner}/{repo}/pages' --jq '.build_type') == workflow ]] || {
  echo "Configure GitHub Pages to deploy from Actions before publishing." >&2; exit 1;
}
scripts/updates/sign-repo.sh "$package" "$assets"
scripts/updates/verify-repo.sh "$assets" "$version"
unchanged || { echo "$tag changed while signing; nothing was published." >&2; exit 1; }
verified=$(cd "$assets" && sha256sum -- * | sort)
gh release upload "$tag" "$evidence" "$package.sig" "$assets"/turin.{db,files}{,.sig} \
  "$assets/turin.gpg" "$assets/install.sh" --clobber
# The upload went by tag: check it reached this draft, and that nothing else moved meanwhile.
attached=$(gh api "$api" --jq ".assets[] | select(.name == \"$evidence\") | .digest")
local_digest=$(sha256sum "$evidence" | cut -d' ' -f1)
if [[ $attached != "sha256:$local_digest" || $(gh release view --json tagName --jq .tagName) != "$latest" ]] || ! unchanged; then
  echo "$tag changed while it was being verified; nothing was published." >&2
  exit 1
fi
gh api --method PATCH "$api" -F draft=false -f make_latest=true --jq '"Published \(.html_url)"'
