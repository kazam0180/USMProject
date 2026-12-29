#pragma once
// Linux-port Win32 shim interface (implemented in winshim.cpp on SDL2).
// The game code keeps its Win32 types; HWND/HANDLE values point to shim
// WinObj records. Only the helpers below are project-specific.
#include <windows.h>
#include <SDL.h>

#ifdef __cplusplus
extern "C" {
#endif
// SDL window behind a shim HWND (nullptr for control stubs / non-windows).
SDL_Window* usmp_sdl_window(HWND hwnd); // [linux-port]
// Record argv for GetCommandLineW/CommandLineToArgvW. Call once from main().
void usmp_winshim_set_argv(int argc, char** argv); // [linux-port]
#ifdef __cplusplus
}
#endif
