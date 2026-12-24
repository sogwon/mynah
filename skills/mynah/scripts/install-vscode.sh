#!/bin/sh
# Install the Mynah extension for VS Code (macOS, Linux) for the current user.
# Usage: sh install-vscode.sh [extensions-folder]     default: ~/.vscode/extensions
# Restart VS Code afterwards.
set -e

here="$(cd "$(dirname "$0")" && pwd)"
source="$here/../vscode"
target_dir="${1:-$HOME/.vscode/extensions}"
version="$(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' "$source/package.json" | head -1)"
target="$target_dir/sogwon.mynah-$version"

if [ ! -f "$source/package.json" ]; then
  echo "Extension files not found: $source"
  exit 1
fi

mkdir -p "$target_dir"
# also the extension from before the rename to Mynah (sogwon.myna-*)
for old in "$target_dir"/sogwon.mynah-* "$target_dir"/sogwon.myna-*; do
  if [ -e "$old" ] || [ -L "$old" ]; then rm -rf "$old"; fi
done
cp -R "$source" "$target"

# VS Code keeps its own list of installed extensions. After an upgrade, its entry would
# still point to the folder removed above, so point it to the new one.
list="$target_dir/extensions.json"
if [ -f "$list" ]; then
  tmp="$(mktemp)"
  sed -e 's/\("id": *"sogwon\.mynah"[^}]*}, *"version": *"\)[^"]*"/\1'"$version"'"/g' \
      -e 's/sogwon\.mynah-[0-9][0-9A-Za-z.-]*/sogwon.mynah-'"$version"'/g' "$list" > "$tmp"
  cmp -s "$tmp" "$list" || cat "$tmp" > "$list"
  rm -f "$tmp"
fi

echo "Installed: $target"
echo "Restart VS Code to use it."
