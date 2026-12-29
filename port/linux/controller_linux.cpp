// [linux-port] WindowsControllers over the shim's XInput (SDL_GameController).
// Upstream controller_win32.cpp also polls DirectInput pads; on Linux SDL
// maps virtually all pads through the XInput-shaped shim, so the DirectInput
// fallback is dropped (see directinput_win32.h upstream). Selection/history
// logic is upstream controller_state.h, unchanged.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "controller_win32.h"
#include <xinput.h>

namespace openusm::pad {

struct WindowsControllers::Devices {
    std::array<History, XUSER_MAX_COUNT> histories{};
    std::array<ULONGLONG, XUSER_MAX_COUNT> retry{};
};

WindowsControllers::WindowsControllers() = default;
WindowsControllers::~WindowsControllers() = default;

const Selection& WindowsControllers::poll(HWND, ULONGLONG now) {
    if (!devices) devices = std::make_unique<Devices>();
    selection.begin();
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        auto& history = devices->histories[i];
        if (now < devices->retry[i]) continue;
        XINPUT_STATE reading{};
        if (XInputGetState(i, &reading) != ERROR_SUCCESS) {
            history = {};
            devices->retry[i] = now + 500;
            continue;
        }
        const auto& pad = reading.Gamepad;
        selection.offer(i, history, {pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger,
                                     pad.sThumbLX, pad.sThumbLY, pad.sThumbRX, pad.sThumbRY});
    }
    selection.finish();
    return selection;
}

void WindowsControllers::rescan() {
    if (!devices) return;
    devices->retry.fill(0);
}

void WindowsControllers::reset() {
    selection = {};
    if (!devices) return;
    devices->histories = {};
    rescan();
}

std::optional<DWORD> WindowsControllers::rumble_slot() const {
    if (selection.active && *selection.active < XUSER_MAX_COUNT) return *selection.active;
    return std::nullopt;
}
}  // namespace openusm::pad
