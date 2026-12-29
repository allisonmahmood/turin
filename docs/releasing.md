# Releasing Turin

[Prepare release](../.github/workflows/release.yml) builds from one commit on `main`. Two machines sign the draft locally. Publishing it triggers [Update feeds](../.github/workflows/updates.yml). Users stay on the previous feeds until the new Pages deployment succeeds.

## Once, before the first release

- Set the repository's Pages source to **GitHub Actions**. Allow the `github-pages` environment to deploy from release tags (`v*`) and `main` for retries. Keep the public project URL `https://allisonmahmood.github.io/turin/` stable.
- On the signing Mac, [build once](verifying.md#on-a-mac) to fetch Sparkle. Run `build-macos/sparkle/bin/generate_keys --account turin` once. Back up the key securely. Use the same Keychain account for every update. Keep the existing persistent code signing certificate and bundle identifier so macOS can recognize Turin. No Developer ID or notarization is used.
- On the Omarchy desktop, install `base-devel`, `gnupg`, `python-cryptography` and GitHub CLI. Choose a dedicated GPG signing key. Keep the private keys and their backups off GitHub. Track the expiry of both the primary key and any signing subkey. Before either expires, renew it, publish the refreshed public key with a release, and have each machine rerun the installer. Expired keys can block system updates.
- Configure these **public** Actions repository variables. Confirm the fingerprints on the signing machines. Changing keys without a migration can strand every existing installation.

| Variable | Value |
| --- | --- |
| `TURIN_SIGNING_KEY` | Full 40-digit uppercase primary fingerprint from `gpg --fingerprint` |
| `TURIN_MAC_IDENTITY` | Only the 40-digit uppercase hash next to OmaCap Local Signing. Run `security find-identity -p codesigning` with the keychain path as an argument if needed. |
| `TURIN_SPARKLE_PUBLIC_KEY` | Base64 public key from `build-macos/sparkle/bin/generate_keys --account turin -p` |

## Prepare and publish

1. Increase `VERSION`, add `releases/<version>.md`, and merge after CI passes. Keep published versions and tags intact. Always release both platforms. The last OmaCap release is v0.2.2.
2. Run [Prepare release](https://github.com/allisonmahmood/turin/actions/workflows/release.yml) on `main`. It tests macOS, current Arch and Omarchy stable, then drafts the stable package, source, standalone PKGBUILD, build details and Linux checksums. The stable mirror lags Arch. Never substitute the rolling binary.
3. On the Mac, use a clean checkout of the exact commit from the workflow summary. Unlock the signing keychain and set `OMACAP_SIGN_KEYCHAIN` if it is outside the search list. Run `./scripts/macos/stage-release.sh`. This builds and verifies the signed bundle, signs the final DMG and appcast with Sparkle, then uploads both, `MACOS.txt` and the source of the bundled FFmpeg to the draft. The ad hoc macOS CI artifact is for development only.
4. Do the [live Mac checks](verifying.md#on-a-mac) with that image. Confirm the menu can check for updates. On Omarchy, check the picker, editing, copy and recording with the record key, microphone and camera by hand.
5. On the Omarchy desktop, use the same clean commit. Run `./scripts/verify-release.sh --publish "$(cat VERSION)"`. It checks both Mac signatures and version, verifies the downloaded Linux package on the [nested desktop](verifying.md), signs the package and repository, attaches the evidence and rechecks the draft's file digests before publishing. Without `--publish` it stops after verification. Never publish from the GitHub UI.
6. Confirm **Update feeds** succeeds. GitHub Releases keeps the versioned downloads. Pages serves the signed appcast, installer, public GPG key, signed pacman databases and the current and two preceding packages. This gives clients that just fetched the old database time to finish. A nightly run checks the public files against the pinned keys.

To keep desktop tests off the signing machine, run `./scripts/verify-release.sh --publish --desktop-container NAME "$(cat VERSION)"`. Use a trusted disposable Arch container with its own running Hyprland, Xwayland, PipeWire and portal. The container's `tester` user needs the clean release commit in `~/turin` and a `~/desktop.env` that exports that desktop's session variables. Docker can target a worker over SSH via `DOCKER_HOST`. The verifier checks the package digest and commit again in the container. Signing stays local. The report covers only the encoders available there.

Before sharing the first release, exercise a second real release on a pilot Mac and Omarchy desktop. Check that the existing installation upgrades, retains settings and shortcuts, and still captures. The release script compares the Mac designated requirement with the previous release to catch certificate changes. On a Mac, check for an App Management prompt and verify Screen Recording still works without a fresh grant. Never use an active user's session for an automated test.

## Recovery

- If staging fails, fix the problem and retry against the same unpublished draft. If the commit must change, discard only the unpublished draft and prepare a fresh one.
- If deployment fails, the previous Pages site stays live. Fix the tooling on `main` and run **Update feeds** from `main` to retry. It uses the latest release's assets and installer template, even when `VERSION` has moved on. A broken installer or build needs a higher version. Never replace published downloads.
- A missing or invalid repository can stop all pacman upgrades. Run `bash install.sh --disable` using the saved installer, then `omarchy update`. This removes Turin's configuration and refresh hook, leaving the app, user files and signing key intact. Re-run the installer once the feed works.
- [Build locally](../README.md#build-from-source) with `./scripts/package.sh` for committed source. For work in progress, use `./scripts/build.sh`.
