#!/usr/bin/env bash
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
"$repo/scripts/build.sh" --target turin turin-video
install -Dm755 "$repo/build/turin" "$HOME/.local/bin/turin"
# turin looks for it here: ../lib/turin from its own directory.
install -Dm755 "$repo/build/turin-video" "$HOME/.local/lib/turin/turin-video"
data=${XDG_DATA_HOME:-$HOME/.local/share}
install -Dm644 "$repo/packaging/turin.svg" "$data/icons/hicolor/scalable/apps/turin.svg"
mkdir -p "$data/applications"
# Every Exec= line (the app's and each action's) runs this binary, keeping its arguments.
sed "s|^Exec=turin\b|Exec=\"$HOME/.local/bin/turin\"|" "$repo/packaging/turin.desktop" > "$data/applications/turin.desktop"
# Replace the previous local install's launcher and keep its keybindings working.
if grep -Fqx "Exec=\"$HOME/.local/bin/omacap\" %f" "$data/applications/omacap.desktop" 2>/dev/null; then
  ln -sfnT turin "$HOME/.local/bin/omacap"
  rm -f -- "$data/applications/omacap.desktop" "$data/icons/hicolor/scalable/apps/omacap.svg"
fi
if command -v update-desktop-database >/dev/null; then
  update-desktop-database "$data/applications"
fi
echo "Installed Turin $("$HOME/.local/bin/turin" --version) to $HOME/.local/bin/turin"
