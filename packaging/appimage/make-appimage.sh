#!/bin/sh
# [linux-port] AnyLinux AppImage via quick-sharun.
# Both renderers are bundled: Vulkan (loader + Mesa drivers + ICDs) and
# OpenGL (dispatch + Mesa drivers). Host drivers are not used (AnyLinux
# disables that path for SDL apps anyway). No path hook: pass --game.
set -eu

[ -f USMProject/CMakeLists.txt ] || {
	echo "ERROR: run from the repository root after ./packaging/appimage/get-dependencies.sh." >&2
	exit 1
}
[ -d packaging/appimage/AppDir ] || {
	echo "ERROR: packaging/appimage/AppDir missing — run from the repository root." >&2
	exit 1
}
[ -f pkg/usmproject-game ] || {
	echo "ERROR: pkg/usmproject-game missing — run ./packaging/appimage/get-dependencies.sh first." >&2
	exit 1
}
command -v quick-sharun >/dev/null || {
	echo "ERROR: quick-sharun not found." >&2
	exit 1
}

ARCH=$(uname -m)
if [ -n "${GITHUB_REF_NAME:-}" ] && [ "${GITHUB_REF_NAME}" != "master" ]; then
	VERSION=$GITHUB_REF_NAME
elif [ -n "${GITHUB_RUN_NUMBER:-}" ]; then
	VERSION="continuous-${GITHUB_RUN_NUMBER}"
else
	VERSION=$(git describe --tags --always 2>/dev/null || echo continuous)
fi
export VERSION=$(printf '%s' "$VERSION" | sed 's/^v//')
export ARCH
export OUTPATH=./dist
export MAIN_BIN=usmproject-game
export APPDIR=${PWD}/AppDir
export DEPLOY_SDL=1
export DEPLOY_OPENGL=1
export DEPLOY_VULKAN=1
export DEPLOY_PULSE=1
export ANYLINUX_LIB=1

cp -r packaging/appimage/AppDir "$APPDIR"

# checkout-tree PNGs are generated here, not committed (scripts/check_repo.py
# only allows binaries in a few upstream paths).
rsvg-convert -w 512 -h 512 "$APPDIR/share/icons/hicolor/scalable/apps/usmproject.svg" \
	-o "$APPDIR/usmproject.png"
mkdir -p "$APPDIR/share/icons/hicolor/512x512/apps"
cp "$APPDIR/usmproject.png" "$APPDIR/share/icons/hicolor/512x512/apps/usmproject.png"
cp "$APPDIR/usmproject.png" "$APPDIR/.DirIcon"

quick-sharun "$PWD/pkg/usmproject-game"

"$APPDIR"/sharun -g

quick-sharun --make-appimage

quick-sharun --simple-test ./dist/*.AppImage
