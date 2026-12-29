// Linux entry point: records argv for the shim's GetCommandLineW and calls
// the viewer's WinMain (asset_viewer_win32.cpp, bottom of file).
#define SDL_MAIN_HANDLED 1 // [linux-port] we provide main(); SDL must not rename it
#include <windows.h>
#include <SDL.h>

#include <cstdio>

#include "winshim.h"

int WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command_line, int show);

int main(int argc, char** argv) {
    usmp_winshim_set_argv(argc, argv); // [linux-port]
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0)
        std::fprintf(stderr, "[linux-port] SDL_Init: %s\n", SDL_GetError());
    const int result = WinMain(reinterpret_cast<HINSTANCE>(0x400000), nullptr, nullptr, SW_SHOWDEFAULT);
    SDL_Quit();
    return result;
}
