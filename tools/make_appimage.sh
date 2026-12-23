#!/bin/bash
# =============================================================================
# make_appimage.sh -- a Linux release's .tar.gz as one double-click file
# =============================================================================
#   tools/make_appimage.sh <MindOverRecomp-<version>-linux-x86_64.tar.gz>
# writes the .AppImage next to it. Same content (made by make_release.sh with
# --kit): the .tar.gz is what installed copies update from, the AppImage is
# how people get in (tools/release/AppRun has the how and why).
#
# An AppImage is a small starter program (the "runtime", from the AppImage
# project, pinned) followed by a squashfs file system. Needs mksquashfs
# (squashfs-tools) with zstd.
# =============================================================================
set -euo pipefail
cd "$(dirname "$0")/.."
archive=$1
out=${archive%.tar.gz}.AppImage
version=$(basename "$archive" -linux-x86_64.tar.gz); version=${version#MindOverRecomp-}

RUNTIME=20251108
work=$(mktemp -d "$(dirname "$archive")/appimage.XXXXXX")
trap 'rm -rf "$work"' EXIT
curl -fsSL --retry 5 -o "$work/runtime" \
  "https://github.com/AppImage/type2-runtime/releases/download/$RUNTIME/runtime-x86_64"
echo "$(cat tools/release/appimage-runtime.sha256)  $work/runtime" | sha256sum -c - > /dev/null

app=$work/AppDir
mkdir -p "$app/payload"
tar -xzf "$archive" -C "$app/payload" --strip-components=1
[ -f "$app/payload/source/buildtools/kit.txt" ] || { echo "$archive has no build kit (make_release.sh --kit)"; exit 1; }
install -m 755 tools/release/AppRun "$app/AppRun"
case "$version" in
  *-exp-*) folder="Crash Mind over Mutant (Experimental)"; title="Mind over Recomp (Experimental)" ;;
  *) folder="Crash Mind over Mutant"; title="Mind over Recomp" ;;
esac
printf '%s' "$folder" > "$app/folder-name"
cat > "$app/mind-over-recomp.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=$title
Comment=An unofficial PC port of Crash: Mind over Mutant
Exec=AppRun
Icon=mind-over-recomp
Categories=Game;
X-AppImage-Version=$version
EOF
# (The port has no logo of its own: a plain drawn tile. The game's own icon is
# made from the player's disc later.)
cp tools/release/appimage-icon.svg "$app/mind-over-recomp.svg"
ln -s mind-over-recomp.svg "$app/.DirIcon"
mksquashfs "$app" "$work/files" -root-owned -noappend -comp zstd -Xcompression-level 19 -b 1M -no-progress > /dev/null
cat "$work/runtime" "$work/files" > "$out"
chmod +x "$out"
ls -la "$out"
