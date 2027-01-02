#!/bin/sh
# [linux-port] Build the game and stage the AppImage binary.
# Mirrors coduomp's flow: system toolchain + debloated Mesa (no LLVM,
# hence the smaller driver bundle) + AUR SDL2, then a CMake build.
set -eu

[ -f USMProject/CMakeLists.txt ] || {
	echo "ERROR: run from the repository root." >&2
	exit 1
}

echo "Installing package dependencies..."
echo "---------------------------------------------------------------"
pacman -Syu --noconfirm \
	base-devel \
	cmake \
	ninja \
	gcc \
	glslang \
	cairo \
	zlib \
		librsvg

echo "Installing debloated packages (Mesa without LLVM)..."
echo "---------------------------------------------------------------"
get-debloated-pkgs --add-mesa --prefer-nano libdecor-mini
make-aur-package sdl2

build_dir=build/linux-game

echo "Configuring the CMake build..."
echo "---------------------------------------------------------------"
cmake -S USMProject -B "$build_dir" -G Ninja -DCMAKE_BUILD_TYPE=Release \
	-DOPENUSM_BUILD_TOOLS=ON -DOPENUSM_BUILD_TESTS=ON -DOPENUSM_LINUX_GAME=ON

echo "Building the game and tests..."
echo "---------------------------------------------------------------"
cmake --build "$build_dir" -j"$(nproc)" --target usmproject-game USMProject_tests

echo "Running unit tests..."
echo "---------------------------------------------------------------"
"$build_dir/USMProject_tests"

echo "Staging AppImage inputs..."
echo "---------------------------------------------------------------"
rm -rf pkg
mkdir -p pkg
cp "$build_dir/usmproject-game" pkg/usmproject-game
chmod +x pkg/usmproject-game
