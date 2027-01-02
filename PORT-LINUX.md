# USMProject Linux port — source notes

Based on UltimateSpidermanProject/USMProject `main` @ 7061a7d (v1.10.2), rebased onto each upstream release.
Upstream tree is unmodified except for the `[linux-port]`-marked patch
sites below; everything platform-specific lives in `port/linux/`.

## Build

```sh
sudo apt install cmake ninja-build g++ glslang-tools libsdl2-dev libcairo2-dev zlib1g-dev
cmake -S USMProject -B build/linux-game -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DOPENUSM_BUILD_TOOLS=ON -DOPENUSM_BUILD_TESTS=ON -DOPENUSM_LINUX_GAME=ON
cmake --build build/linux-game --target usmproject-game -j$(nproc)
./build/linux-game/usmproject-game --game /path/to/UltimateSpider-Man-PC/Data/packs/pc --renderer vulkan
```

FFmpeg (Bink movies) is bundled statically: `port/linux/ffmpeg-static/`
contains a minimal FFmpeg 8.1.1 LGPL build (bink demuxer +
binkvideo/binkaudio decoders only, `--disable-gpl --disable-x86asm`,
see `ffmpeg-static/COPYING.LGPLv2.1`). CMake prefers it when present and
falls back to system `libavcodec`/`libavformat`/`libswscale`/
`libswresample`/`libavutil` via pkg-config. To rebuild it:

```sh
curl -LO https://ffmpeg.org/releases/ffmpeg-8.1.1.tar.xz
tar xf ffmpeg-8.1.1.tar.xz && cd ffmpeg-8.1.1
./configure --prefix=$PWD/../ffmpeg-static --enable-pic --disable-gpl \
  --disable-debug --disable-programs --disable-doc --disable-avdevice \
  --disable-avfilter --disable-network --disable-encoders --disable-muxers \
  --disable-decoders --enable-decoder=binkvideo,binkaudio_rdf,binkaudio_dct \
  --enable-demuxer=bink --enable-protocol=file --disable-swscale-alpha \
  --disable-x86asm --extra-cflags=-O2
make -j$(nproc) && make install
```

## `port/linux/` contents

| File | Purpose |
|---|---|
| `winshim.cpp/.h` | Win32-on-SDL2 shim: windows/messages, controls (state stubs), handles, XInput over SDL_GameController, raw mouse, env synthesis (`LOCALAPPDATA`→XDG), `SetEnvironmentVariableW` |
| `main_linux.cpp` | `main()` → upstream `WinMain` |
| `game_audio_linux.cpp` | Upstream `game_audio_win32.cpp` with SDL2 queued audio replacing waveOut |
| `movie_linux.cpp` | Upstream `movie_win32.cpp` (FFmpeg Bink) with SDL2 audio replacing waveOut |
| `controller_linux.cpp` | Upstream `WindowsControllers` over shim XInput only (no DirectInput fallback) |
| `png_codec.cpp/.h` | zlib PNG codec replacing WIC (HUD/mod images) |
| `gdi_stub.cpp` | GDI+ layer over Cairo (`GraphicsState` DWORD-id registry) |
| `gdi_raster.cpp/.h` | Raster helpers (flattening, TTF metrics for AddString/measurement fallbacks) |
| `shim_prefix.h` | Forced-include prefix (glibc/libstdc++ before `_WIN32`, MSVC aliases) |
| `mingw-include/` | Copied MinGW-W64 declarations only (no CRT headers; winsock removed, `intrin.h` reduced to immintrin) |
| `third_party/stb_truetype.h` | Glyph metrics/outlines for text measurement |
| `ffmpeg-static/` | Static FFmpeg 8.1.1 as above |

## Upstream files patched (`[linux-port]` markers)

- `USMProject/tools/asset_viewer_win32.cpp` — Vulkan default on Linux,
  narrow↔wide path fixes, PNG-via-codec `load_png`, explicit `std::max<LONG>`
- `USMProject/tools/vulkan_viewport.cpp` — SDL surface creation,
  full-screen-exclusive guards (trimmed headers), trilinear main sampler,
  retail mip-chain generation (upstream only did mod replacements)
- `USMProject/tools/mods_runtime.cpp` — PNG codec in place of WIC decode/encode
- `USMProject/tools/mods_assets.inl`, `mods_menu.inl` — narrow/wide path fixes
- `USMProject/tools/collector_session.cpp`, `collector_video.cpp` — narrow/wide helpers
- `USMProject/CMakeLists.txt` — `OPENUSM_LINUX_GAME` target

## Known gaps vs Windows

- Movies: FFmpeg Bink on Linux (new upstream player); untested against
  real `.dat` files in the build sandbox.
- Remaster vector overlay/mod-font baking: Cairo rasterizer (real pixels),
  font metrics via Cairo toy fonts + stb_truetype outlines; not pixel-identical
  to GDI+.
- Inspector panel child controls are state stubs (no pixels).
- File dialogs cancel; `MessageBox` goes to stderr and returns IDOK.
- D3D9 diagnostic renderer compiled against stubs, never entered on Linux
  (Vulkan default). DirectInput-only gamepads unsupported.
- No launcher/mod-manager (WinForms); run the game directly with `--game`.

Game data is never included: supply your own PC copy.

## GCC 16 ICE workaround (Arch)

GCC 16's frontend crashes (`internal compiler error: in tsubst_expr` /
`fold_non_dependent_init`) on `return PcanimTentacleFrame{};` inside the
generic `sample_tubes` lambda in `asset_viewer_win32.cpp`. Replaced with
parenthesised value-initialisation `PcanimTentacleFrame()` (semantically
identical) at both sites. If your GCC still ICEs elsewhere, build with
Clang (`-DCMAKE_CXX_COMPILER=clang++`) or an older GCC as a fallback and
send the ICE line.

## OpenGL backend (`--renderer opengl`, 2026-12-29)

`USMProject/tools/opengl_viewport.{h,cpp}` is a second `render::Viewport`
implementation (shared interface in `USMProject/tools/viewport.h`; the Vulkan
viewport derives from it too) rendering the same `Frame` through Mesa
`r600g`. Shaders are GLSL 430 twins of `viewport.{vert,frag}` in
`tools/shaders/gl/` (embedded at build time by `port/linux/gen_gl_header.cmake`):
descriptor sets become texture units, `FrameData` stays a UBO, per-draw
`Material` is plain uniforms, and the vertex shader's Vulkan Y-flip is dropped
(GL NDC is y-up; the shadow-map sample V is flipped to match).

Usage:

```sh
./build/linux-game/usmproject-game --game <packs-pc> --renderer opengl [--picture 0]
```

The SDL window must be created with `SDL_WINDOW_OPENGL` instead of
`SDL_WINDOW_VULKAN` (SDL refuses both); `arguments()` sets
`OPENUSM_RENDERER=opengl` in the shim environment before window creation and
`winshim.cpp` picks the flag from it.

Not ported (same limits as Terakan/Vulkan 1.1): the Remaster enhanced picture
is unavailable (`enhanced_available()==false`, `Frame::enhanced` ignored) and
stencil passes are off (`stencil()==false`): building shadow volumes and
DecalMark/DecalHole effects are skipped, actor outlines draw directly.
Scenery (distant districts), comic regions/insets/pages, frozen pause
backdrop, cards/stamps/wipe and `--capture` readback are implemented.

Measured on Q8400 + HD 7450 (Caicos, 625MHz), 1280x720, `--picture 0`,
240-frame `--frontend-benchmark --hidden` gameplay section:

| backend | p50 frame | FPS | assemble | submit |
|---|---|---|---|---|
| Vulkan/Terakan | 79.5 ms | 12.6 | 71.9 ms (incl. ~57 ms fence wait) | 4.8 ms |
| OpenGL/r600g | 47.7 ms | 20.9 | 8.8 ms | 35.8 ms (GPU execution) |

Also fixed in passing: `winshim.cpp` `GetFinalPathNameByHandleW` returned the
exe path for every handle, which made `--capture` always fail with "Capture
inside a repository is forbidden" on Linux; it now resolves `/proc/self/fd`.

## AppImage (AnyLinux)

`packaging/appimage/` builds an AnyLinux AppImage with quick-sharun:
both renderers are bundled (Vulkan loader + Mesa drivers, OpenGL dispatch +
Mesa drivers) from debloated Mesa packages, so no host GPU drivers are
needed. There is no path hook — the game still needs its data:

```sh
./USMProject-*.AppImage --game <packs-pc> [--renderer vulkan|opengl]
```

Releases attach it after the verified Windows publish (see
`.github/workflows/release.yml`); upstream's `scripts/release.py` asset set
is unchanged. To build one locally in the Arch container used by CI:

```sh
podman run --rm -it -v "$PWD:/src" -w /src ghcr.io/pkgforge-dev/archlinux:latest
# inside: install the AnyLinux tools (pkgforge-dev/anylinux-setup-action),
# then ./packaging/appimage/get-dependencies.sh && ./packaging/appimage/make-appimage.sh
```
