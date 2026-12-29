// Linux-port Win32 shim on SDL2: window/message translation for the game
// window, stub controls for the inspector panel, sync/thread/file/process
// handles, memory/clipboard, XInput over SDL_GameController, raw mouse,
// and miscellaneous Win32 calls the viewer uses. See port/linux/README
// notes in BUILD-NOTES for the deliberate gaps (file dialogs cancel,
// MessageBox goes to stderr, child controls are state stubs).

#include "winshim.h"
#include <d3d9.h> // [linux-port] declarations only (Direct3DCreate9 stub below)
#include <xinput.h> // [linux-port] XInput over SDL_GameController below
#ifndef ERROR_DEVICE_NOT_REPORTED
#define ERROR_DEVICE_NOT_REPORTED ERROR_DEVICE_NOT_CONNECTED
#endif
#include <commctrl.h> // [linux-port] INITCOMMONCONTROLSEX

#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <sys/sysinfo.h> // [linux-port] GlobalMemoryStatusEx
#include <psapi.h> // [linux-port] PROCESS_MEMORY_COUNTERS
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
// ---------- string conversion (wchar_t units are code points here) ----------
std::string to_utf8(const wchar_t* text) {
    std::string out;
    if (!text) return out;
    for (const wchar_t* p = text; *p; ++p) {
        std::uint32_t cp = static_cast<std::uint32_t>(*p);
        if (cp >= 0xD800 && cp <= 0xDBFF && p[1] >= 0xDC00 && p[1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (std::uint32_t{p[1]} - 0xDC00);
            ++p;
        }
        if (cp < 0x80) out += char(cp);
        else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
        else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 63)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
    }
    return out;
}
std::wstring to_wide(const std::string& text) {
    std::wstring out;
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        std::uint32_t cp = c;
        std::size_t n = 1;
        if (c >= 0xF0) { cp = c & 7; n = 4; }
        else if (c >= 0xE0) { cp = c & 15; n = 3; }
        else if (c >= 0xC0) { cp = c & 31; n = 2; }
        if (i + n > text.size()) break;
        for (std::size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 63);
        out += wchar_t(cp);
        i += n;
    }
    return out;
}
std::string lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}
std::string narrow(const wchar_t* text) { return to_utf8(text); }

// ---------- object registry ----------
struct WinObj;
struct RawObj { RAWINPUT input{}; };
struct WinObj {
    enum class Kind { Window, Control, Event, Thread, File, Process, Menu, Global, RawInput, Dc };
    Kind kind = Kind::Window;
    bool destroyed = false;
    // window / control
    SDL_Window* sdl = nullptr;
    WNDPROC proc = nullptr;
    WNDPROC subclass_proc = nullptr;
    std::string class_name;
    HWND parent = nullptr;
    std::vector<HWND> children;
    HWND menu = nullptr;
    std::wstring text;
    DWORD style = 0, ex_style = 0;
    int id = 0;
    int x = 0, y = 0, w = 0, h = 0;
    bool visible = false, minimized = false, maximized = false, destroying = false;
    LONG_PTR user_data = 0;
    std::map<int, LONG_PTR> longs;
    bool is_control_class = false;
    // control state
    std::vector<std::wstring> items;
    int sel = -1;
    int check = 0;
    HFONT font = nullptr;
    // event
    bool signaled = false, manual_reset = false;
    // thread / process
    std::thread th;
    std::atomic<bool> thread_done{false};
    DWORD thread_exit = 0;
    int pid = 0;
    bool process_done = false;
    int process_status = 0;
    // file
    int fd = -1;
    // global memory / clipboard payload
    std::vector<std::uint8_t> bytes;
    // raw input
    std::unique_ptr<RawObj> raw;
    // menu state
    std::map<UINT, bool> menu_checks, menu_enabled;
    std::map<int, HWND> submenus;
    // drop files
    std::vector<std::wstring> dropped;
};
std::mutex g_mutex;
std::vector<std::unique_ptr<WinObj>> g_objects;
std::unordered_map<std::string, WNDPROC> g_classes;
std::unordered_map<std::string, bool> g_class_is_control;
WinObj* make_obj(WinObj::Kind kind) {
    auto obj = std::make_unique<WinObj>();
    obj->kind = kind;
    WinObj* raw = obj.get();
    std::lock_guard<std::mutex> lock(g_mutex);
    g_objects.push_back(std::move(obj));
    return raw;
}
WinObj* as_obj(void* handle) {
    if (!handle || handle == INVALID_HANDLE_VALUE) return nullptr;
    // Handles we hand out are WinObj*; validate by scanning the registry.
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& o : g_objects) if (o.get() == handle) return o.get();
    return nullptr;
}
WinObj* as_window(HWND hwnd, bool controls_too = true) {
    WinObj* o = as_obj(hwnd);
    if (!o || o->destroyed) return nullptr;
    if (!controls_too && o->kind != WinObj::Kind::Window) return nullptr;
    return o;
}
thread_local DWORD g_last_error = 0;
void set_error(DWORD e) { g_last_error = e; }

// classes
const std::unordered_map<std::string, bool>& control_classes() {
    static const std::unordered_map<std::string, bool> table = {
        {"listbox", true}, {"button", true}, {"edit", true}, {"static", true},
        {"combobox", true}, {"syslistview32", true}, {"systabcontrol32", true},
        {"msctls_trackbar32", true}, {"scrollbar", true}};
    return table;
}
WNDPROC class_proc_of(WinObj* o) {
    if (o->subclass_proc) return o->subclass_proc;
    if (o->proc) return o->proc;
    auto it = g_classes.find(o->class_name);
    return it == g_classes.end() ? nullptr : it->second;
}
LRESULT call_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

// ---------- message queue ----------
std::deque<MSG> g_queue;
HWND g_capture = nullptr;
HWND g_raw_mouse = nullptr;
// Cursor grab state machine (Win32 ClipCursor/ShowCursor/raw-input mapped
// to SDL): g_cursor_grab is the window whose pointer is confined+hidden
// (relative mode). g_cursor_visible_count mirrors the Win32 ShowCursor
// display counter for the ungrabbed state. g_cursor_clipped tracks the
// last ClipCursor rect (kept across a grab release only while null).
HWND g_cursor_grab = nullptr;
int g_cursor_visible_count = 0;
bool g_cursor_clipped = false;
HFONT g_dummy_font = nullptr;
HDC g_dummy_dc = nullptr;
struct ClipState { HGLOBAL data = nullptr; UINT format = 0; } g_clip;
std::vector<std::string> g_argv;
std::wstring g_command_line;
struct ArgvBlock { wchar_t** argv = nullptr; wchar_t* buffer = nullptr; };
std::vector<std::unique_ptr<ArgvBlock>> g_argv_blocks;

void ensure_sdl() {
    static bool initialized = false;
    if (initialized) return;
    initialized = true;
    SDL_SetHint(SDL_HINT_WINDOWS_DISABLE_THREAD_NAMING, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0)
        std::fprintf(stderr, "[linux-port] SDL_Init: %s\n", SDL_GetError());
}
// [linux-port] SDL_GetWindowSizeInPixels needs SDL >= 2.0.22 (22.04 ships
// 2.0.20); fall back to logical pixels there (no fractional-DPI scaling).
static void window_size_pixels(SDL_Window* win, int* w, int* h) {
#if SDL_VERSION_ATLEAST(2, 0, 22)
    SDL_GetWindowSizeInPixels(win, w, h);
#else
    SDL_GetWindowSize(win, w, h);
#endif
}
std::pair<int, int> window_pixels(SDL_Window* win) {
    int w = 0, h = 0;
    if (win) { window_size_pixels(win, &w, &h); if (!w || !h) SDL_GetWindowSize(win, &w, &h); }
    return {w, h};
}
std::pair<double, double> pixel_ratio(SDL_Window* win) {
    int lw = 1, lh = 1, pw = 1, ph = 1;
    if (win) {
        SDL_GetWindowSize(win, &lw, &lh);
        window_size_pixels(win, &pw, &ph); // [linux-port]
    }
    return {lw ? double(std::clamp(pw, 1, 1 << 20)) / lw : 1.0, lh ? double(std::max(ph, 1)) / lh : 1.0};
}
// VK mapping
const std::unordered_map<int, int>& scancode_to_vk() {
    static std::unordered_map<int, int> map;
    if (!map.empty()) return map;
    auto add = [&](int sc, int vk) { map[sc] = vk; };
    for (int i = 0; i < 26; ++i) add(SDL_SCANCODE_A + i, 'A' + i);
    for (int i = 0; i < 10; ++i) add(SDL_SCANCODE_1 + i, '1' + i);
    for (int i = 0; i < 12; ++i) add(SDL_SCANCODE_F1 + i, VK_F1 + i);
    for (int i = 0; i < 10; ++i) add(SDL_SCANCODE_KP_1 - 1 + i, i ? VK_NUMPAD1 + i - 1 : VK_NUMPAD0);
    add(SDL_SCANCODE_ESCAPE, VK_ESCAPE); add(SDL_SCANCODE_RETURN, VK_RETURN); add(SDL_SCANCODE_KP_ENTER, VK_RETURN);
    add(SDL_SCANCODE_SPACE, VK_SPACE); add(SDL_SCANCODE_TAB, VK_TAB); add(SDL_SCANCODE_BACKSPACE, VK_BACK);
    add(SDL_SCANCODE_LSHIFT, VK_LSHIFT); add(SDL_SCANCODE_RSHIFT, VK_RSHIFT);
    add(SDL_SCANCODE_LCTRL, VK_LCONTROL); add(SDL_SCANCODE_RCTRL, VK_RCONTROL);
    add(SDL_SCANCODE_LALT, VK_LMENU); add(SDL_SCANCODE_RALT, VK_RMENU);
    add(SDL_SCANCODE_CAPSLOCK, VK_CAPITAL); add(SDL_SCANCODE_NUMLOCKCLEAR, VK_NUMLOCK);
    add(SDL_SCANCODE_SCROLLLOCK, VK_SCROLL); add(SDL_SCANCODE_PRINTSCREEN, VK_SNAPSHOT);
    add(SDL_SCANCODE_PAUSE, VK_PAUSE); add(SDL_SCANCODE_INSERT, VK_INSERT); add(SDL_SCANCODE_DELETE, VK_DELETE);
    add(SDL_SCANCODE_HOME, VK_HOME); add(SDL_SCANCODE_END, VK_END);
    add(SDL_SCANCODE_PAGEUP, VK_PRIOR); add(SDL_SCANCODE_PAGEDOWN, VK_NEXT);
    add(SDL_SCANCODE_LEFT, VK_LEFT); add(SDL_SCANCODE_RIGHT, VK_RIGHT); add(SDL_SCANCODE_UP, VK_UP); add(SDL_SCANCODE_DOWN, VK_DOWN);
    add(SDL_SCANCODE_LGUI, VK_LWIN); add(SDL_SCANCODE_RGUI, VK_RWIN);
    add(SDL_SCANCODE_MENU, VK_APPS);
    add(SDL_SCANCODE_SEMICOLON, VK_OEM_1); add(SDL_SCANCODE_EQUALS, VK_OEM_PLUS);
    add(SDL_SCANCODE_COMMA, VK_OEM_COMMA); add(SDL_SCANCODE_MINUS, VK_OEM_MINUS);
    add(SDL_SCANCODE_PERIOD, VK_OEM_PERIOD); add(SDL_SCANCODE_SLASH, VK_OEM_2);
    add(SDL_SCANCODE_GRAVE, VK_OEM_3); add(SDL_SCANCODE_LEFTBRACKET, VK_OEM_4);
    add(SDL_SCANCODE_BACKSLASH, VK_OEM_5); add(SDL_SCANCODE_RIGHTBRACKET, VK_OEM_6);
    add(SDL_SCANCODE_APOSTROPHE, VK_OEM_7);
    add(SDL_SCANCODE_KP_MULTIPLY, VK_MULTIPLY); add(SDL_SCANCODE_KP_PLUS, VK_ADD);
    add(SDL_SCANCODE_KP_MINUS, VK_SUBTRACT); add(SDL_SCANCODE_KP_PERIOD, VK_DECIMAL);
    add(SDL_SCANCODE_KP_DIVIDE, VK_DIVIDE);
    return map;
}
bool is_extended_scancode(int sc) {
    switch (sc) {
        case SDL_SCANCODE_RALT: case SDL_SCANCODE_RCTRL: case SDL_SCANCODE_KP_ENTER:
        case SDL_SCANCODE_KP_DIVIDE: case SDL_SCANCODE_INSERT: case SDL_SCANCODE_DELETE:
        case SDL_SCANCODE_HOME: case SDL_SCANCODE_END: case SDL_SCANCODE_PAGEUP:
        case SDL_SCANCODE_PAGEDOWN: case SDL_SCANCODE_LEFT: case SDL_SCANCODE_RIGHT:
        case SDL_SCANCODE_UP: case SDL_SCANCODE_DOWN: case SDL_SCANCODE_PRINTSCREEN:
            return true;
        default: return false;
    }
}
int vk_for_scancode(int sc) {
    auto& m = scancode_to_vk();
    auto it = m.find(sc);
    return it == m.end() ? 0 : it->second;
}
int scancode_for_vk(int vk) {
    static std::unordered_map<int, int> rev;
    if (rev.empty()) for (auto& [sc, v] : scancode_to_vk()) rev.emplace(v, sc);
    auto it = rev.find(vk);
    return it == rev.end() ? 0 : it->second;
}
bool key_down_vk(int vk) {
    ensure_sdl();
    int num = 0;
    const Uint8* state = SDL_GetKeyboardState(&num);
    const int sc = scancode_for_vk(vk);
    return sc && sc < num && state[sc];
}
HWND main_window() {
    for (auto& o : g_objects) if (o->kind == WinObj::Kind::Window && !o->destroyed) return (HWND)o.get();
    return nullptr;
}
HWND window_from_id(Uint32 id) {
    for (auto& o : g_objects)
        if (o->kind == WinObj::Kind::Window && o->sdl && SDL_GetWindowID(o->sdl) == id) return (HWND)o.get();
    return nullptr;
}
void apply_cursor_state();
void track_cursor_grab();
void push_msg(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    MSG m{}; m.hwnd = hwnd; m.message = msg; m.wParam = wparam; m.lParam = lparam;
    m.time = GetTickCount();
    g_queue.push_back(m);
}
// Reconcile SDL with the tracked grab state. Grabbed: relative mode on
// (hides the pointer and confines it) + window grab. Released: relative
// mode off, window grab off, pointer visible per the ShowCursor counter
// (and re-warped into the window by the caller when it matters, since
// leaving relative mode drops the pointer at the window centre-ish
// position SDL last had). Safe to call every frame: cheap no-ops when
// the state already matches, and it self-heals if the WM dropped the
// grab under us (alt-tab, minimise).
void apply_cursor_state() {
    ensure_sdl();
    if (g_cursor_grab) {
        WinObj* o = as_window(g_cursor_grab, false);
        if (!o || !o->sdl || o->destroyed) {
            g_cursor_grab = nullptr;
        } else {
            if (!SDL_GetRelativeMouseMode()) SDL_SetRelativeMouseMode(SDL_TRUE);
            if (!SDL_GetWindowGrab(o->sdl)) SDL_SetWindowGrab(o->sdl, SDL_TRUE);
            return;
        }
    }
    if (SDL_GetRelativeMouseMode()) SDL_SetRelativeMouseMode(SDL_FALSE);
    for (auto& obj : g_objects) {
        if (obj->kind == WinObj::Kind::Window && obj->sdl && SDL_GetWindowGrab(obj->sdl))
            SDL_SetWindowGrab(obj->sdl, SDL_FALSE);
    }
}
// Called once per pumped frame by the message loop: if the WM took the
// grab away (focus loss, minimise, window hidden), release our tracked
// state and tell the app (WM_KILLFOCUS covers focus; a grab drop without
// a focus event is reported as WM_ACTIVATEAPP with wparam 0 so the app
// releases its own mouse_captured).
void track_cursor_grab() {
    if (!g_cursor_grab) return;
    WinObj* o = as_window(g_cursor_grab, false);
    if (!o || !o->sdl || o->destroyed || !o->visible || o->minimized ||
        !(SDL_GetWindowFlags(o->sdl) & SDL_WINDOW_MOUSE_FOCUS) || !SDL_GetRelativeMouseMode()) {
        HWND gone = g_cursor_grab;
        g_cursor_grab = nullptr;
        apply_cursor_state();
        push_msg(gone, WM_MOUSELEAVE, 0, 0);
    }
}
void pump_events() {
    ensure_sdl();
    track_cursor_grab();
    SDL_PumpEvents();
    SDL_Event ev;
    static std::unordered_map<int, bool> prev_keys;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_QUIT: push_msg(nullptr, WM_QUIT, 0, 0); break;
            case SDL_WINDOWEVENT: {
                HWND hwnd = window_from_id(ev.window.windowID);
                if (!hwnd) break;
                WinObj* o = as_window(hwnd);
                auto [pw, ph] = o && o->sdl ? window_pixels(o->sdl) : std::pair<int, int>{0, 0};
                const LPARAM size_param = MAKELPARAM(pw, ph);
                switch (ev.window.event) {
                    case SDL_WINDOWEVENT_CLOSE: push_msg(hwnd, WM_CLOSE, 0, 0); break;
                    case SDL_WINDOWEVENT_RESIZED: case SDL_WINDOWEVENT_SIZE_CHANGED:
                        if (o) { o->w = pw; o->h = ph; o->minimized = false; }
                        push_msg(hwnd, WM_SIZE, SIZE_RESTORED, size_param); break;
                    case SDL_WINDOWEVENT_MINIMIZED:
                        if (o) o->minimized = true;
                        push_msg(hwnd, WM_SIZE, SIZE_MINIMIZED, size_param); break;
                    case SDL_WINDOWEVENT_MAXIMIZED:
                        if (o) o->maximized = true;
                        push_msg(hwnd, WM_SIZE, SIZE_MAXIMIZED, size_param); break;
                    case SDL_WINDOWEVENT_RESTORED:
                        if (o) { o->minimized = false; o->maximized = false; }
                        push_msg(hwnd, WM_SIZE, SIZE_RESTORED, size_param); break;
                    case SDL_WINDOWEVENT_FOCUS_GAINED: push_msg(hwnd, WM_SETFOCUS, 0, 0); break;
                    case SDL_WINDOWEVENT_FOCUS_LOST:
                        // The pointer must not stay hidden+confined once
                        // focus leaves: release the grab here, then notify.
                        if (g_cursor_grab == hwnd) { g_cursor_grab = nullptr; apply_cursor_state(); }
                        push_msg(hwnd, WM_KILLFOCUS, 0, 0); break;
                    case SDL_WINDOWEVENT_ENTER: break;  // no WM_MOUSEENTER on Win32 without TrackMouseEvent
                    case SDL_WINDOWEVENT_LEAVE: push_msg(hwnd, WM_MOUSELEAVE, 0, 0); break;
                    default: break;
                }
                break;
            }
            case SDL_KEYDOWN: case SDL_KEYUP: {
                HWND hwnd = g_capture && as_window(g_capture, false) ? g_capture : main_window();
                if (!hwnd && ev.key.windowID) hwnd = window_from_id(ev.key.windowID);
                const int vk = vk_for_scancode(ev.key.keysym.scancode);
                if (!vk) break;
                const bool down = ev.type == SDL_KEYDOWN;
                LPARAM lp = 0;
                lp |= ev.key.repeat ? 1 : 0;
                lp |= LPARAM(ev.key.keysym.scancode & 0xFF) << 16;
                if (is_extended_scancode(ev.key.keysym.scancode)) lp |= LPARAM(1) << 24;
                const Uint8* ks = SDL_GetKeyboardState(nullptr);
                if (ks[SDL_SCANCODE_RALT] || ks[SDL_SCANCODE_LALT]) lp |= LPARAM(1) << 29;
                if (prev_keys[vk]) lp |= LPARAM(1) << 30;
                if (!down) lp |= LPARAM(1) << 31;
                prev_keys[vk] = down;
                const UINT msg = down ? (ev.key.keysym.mod & KMOD_ALT ? WM_SYSKEYDOWN : WM_KEYDOWN)
                                      : (ev.key.keysym.mod & KMOD_ALT ? WM_SYSKEYUP : WM_KEYUP);
                push_msg(hwnd, msg, WPARAM(vk), lp);
                break;
            }
            case SDL_TEXTINPUT: {
                HWND hwnd = g_capture && as_window(g_capture, false) ? g_capture : main_window();
                for (wchar_t wc : to_wide(ev.text.text)) push_msg(hwnd, WM_CHAR, WPARAM(wc), 1);
                break;
            }
            case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: {
                HWND hwnd = window_from_id(ev.button.windowID);
                if (!hwnd) break;
                WinObj* o = as_window(hwnd);
                auto [rx, ry] = o && o->sdl ? pixel_ratio(o->sdl) : std::pair<double, double>{1, 1};
                const int mx = int(ev.button.x * rx), my = int(ev.button.y * ry);
                WPARAM flags = 0;
                Uint8 btns = SDL_GetMouseState(nullptr, nullptr);
                if (btns & SDL_BUTTON_LMASK) flags |= MK_LBUTTON;
                if (btns & SDL_BUTTON_RMASK) flags |= MK_RBUTTON;
                if (btns & SDL_BUTTON_MMASK) flags |= MK_MBUTTON;
                if (key_down_vk(VK_SHIFT)) flags |= MK_SHIFT;
                if (key_down_vk(VK_CONTROL)) flags |= MK_CONTROL;
                const LPARAM lp = MAKELPARAM(mx, my);
                const bool down = ev.type == SDL_MOUSEBUTTONDOWN;
                UINT msg = 0;
                if (ev.button.button == SDL_BUTTON_LEFT) msg = down ? (ev.button.clicks > 1 ? WM_LBUTTONDBLCLK : WM_LBUTTONDOWN) : WM_LBUTTONUP;
                else if (ev.button.button == SDL_BUTTON_RIGHT) msg = down ? WM_RBUTTONDOWN : WM_RBUTTONUP;
                else if (ev.button.button == SDL_BUTTON_MIDDLE) msg = down ? WM_MBUTTONDOWN : WM_MBUTTONUP;
                if (msg) push_msg(hwnd, msg, flags, lp);
                if (g_raw_mouse && hwnd == g_raw_mouse) {
                    auto raw = std::make_unique<RawObj>();
                    raw->input.header.dwType = RIM_TYPEMOUSE;
                    raw->input.header.dwSize = sizeof(RAWINPUT);
                    raw->input.data.mouse.usButtonFlags = USHORT(ev.button.button == SDL_BUTTON_LEFT ? (down ? RI_MOUSE_LEFT_BUTTON_DOWN : RI_MOUSE_LEFT_BUTTON_UP) : ev.button.button == SDL_BUTTON_RIGHT ? (down ? RI_MOUSE_RIGHT_BUTTON_DOWN : RI_MOUSE_RIGHT_BUTTON_UP) : ev.button.button == SDL_BUTTON_MIDDLE ? (down ? RI_MOUSE_MIDDLE_BUTTON_DOWN : RI_MOUSE_MIDDLE_BUTTON_UP) : 0);
                    WinObj* ro = make_obj(WinObj::Kind::RawInput);
                    ro->raw = std::move(raw);
                    push_msg(hwnd, WM_INPUT, 0, reinterpret_cast<LPARAM>(ro));
                }
                break;
            }
            case SDL_MOUSEMOTION: {
                HWND hwnd = window_from_id(ev.motion.windowID);
                if (!hwnd) break;
                if (g_raw_mouse && hwnd == g_raw_mouse && (ev.motion.xrel || ev.motion.yrel)) {
                    auto raw = std::make_unique<RawObj>();
                    raw->input.header.dwType = RIM_TYPEMOUSE;
                    raw->input.header.dwSize = sizeof(RAWINPUT);
                    raw->input.data.mouse.lLastX = ev.motion.xrel;
                    raw->input.data.mouse.lLastY = ev.motion.yrel;
                    WinObj* ro = make_obj(WinObj::Kind::RawInput);
                    ro->raw = std::move(raw);
                    push_msg(hwnd, WM_INPUT, 0, reinterpret_cast<LPARAM>(ro));
                }
                WinObj* o = as_window(hwnd);
                auto [rx, ry] = o && o->sdl ? pixel_ratio(o->sdl) : std::pair<double, double>{1, 1};
                WPARAM flags = 0;
                Uint8 btns = SDL_GetMouseState(nullptr, nullptr);
                if (btns & SDL_BUTTON_LMASK) flags |= MK_LBUTTON;
                if (btns & SDL_BUTTON_RMASK) flags |= MK_RBUTTON;
                if (btns & SDL_BUTTON_MMASK) flags |= MK_MBUTTON;
                if (key_down_vk(VK_SHIFT)) flags |= MK_SHIFT;
                if (key_down_vk(VK_CONTROL)) flags |= MK_CONTROL;
                push_msg(hwnd, WM_MOUSEMOVE, flags, MAKELPARAM(int(ev.motion.x * rx), int(ev.motion.y * ry)));
                break;
            }
            case SDL_MOUSEWHEEL: {
                HWND hwnd = main_window();
                int mx = 0, my = 0;
                Uint8 btns = SDL_GetMouseState(&mx, &my);
                (void)btns;
                const short delta = short(ev.wheel.y * 120);
                push_msg(hwnd, WM_MOUSEWHEEL, MAKELONG(0, WPARAM(delta)), MAKELPARAM(mx, my));
                break;
            }
            case SDL_DROPFILE: {
                HWND hwnd = main_window();
                WinObj* o = make_obj(WinObj::Kind::Window);  // masquerades as HDROP carrier
                o->kind = WinObj::Kind::RawInput;
                o->dropped.push_back(to_wide(ev.drop.file));
                push_msg(hwnd, WM_DROPFILES, reinterpret_cast<WPARAM>(o), 0);
                SDL_free(ev.drop.file);
                break;
            }
            default: break;
        }
    }
}
LRESULT handle_control(WinObj* o, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_SETTEXT: o->text = lparam ? reinterpret_cast<const wchar_t*>(lparam) : L""; return TRUE;
        case WM_GETTEXT: {
            if (!lparam) return 0;
            wchar_t* buf = reinterpret_cast<wchar_t*>(lparam);
            const std::size_t n = std::min<std::size_t>(o->text.size(), wparam ? wparam - 1 : 0);
            std::memcpy(buf, o->text.data(), n * sizeof(wchar_t));
            buf[n] = 0;
            return LRESULT(n);
        }
        case WM_GETTEXTLENGTH: return LRESULT(o->text.size());
        case WM_SETFONT: o->font = reinterpret_cast<HFONT>(lparam); return 0;
        case WM_GETFONT: return reinterpret_cast<LRESULT>(o->font ? o->font : reinterpret_cast<HFONT>(1));
        case WM_SETREDRAW: return 0;
        case BM_GETCHECK: return o->check;
        case BM_SETCHECK: o->check = int(wparam); return 0;
        case LB_ADDSTRING: o->items.emplace_back(reinterpret_cast<const wchar_t*>(lparam)); return LRESULT(o->items.size() - 1);
        case LB_INSERTSTRING: {
            const int idx = int(wparam);
            auto at = idx < 0 || idx >= int(o->items.size()) ? o->items.end() : o->items.begin() + idx;
            o->items.insert(at, reinterpret_cast<const wchar_t*>(lparam));
            return LRESULT(idx < 0 ? o->items.size() - 1 : idx);
        }
        case LB_DELETESTRING: {
            const int idx = int(wparam);
            if (idx >= 0 && idx < int(o->items.size())) o->items.erase(o->items.begin() + idx);
            return LRESULT(o->items.size());
        }
        case LB_RESETCONTENT: o->items.clear(); o->sel = -1; return 0;
        case LB_GETCURSEL: return o->sel;
        case LB_SETCURSEL: o->sel = int(wparam); return 0;
        case LB_GETCOUNT: return LRESULT(o->items.size());
        case LB_GETTEXTLEN: {
            const int idx = int(wparam);
            return idx >= 0 && idx < int(o->items.size()) ? LRESULT(o->items[idx].size()) : LB_ERR;
        }
        case LB_GETTEXT: {
            const int idx = int(wparam);
            wchar_t* buf = reinterpret_cast<wchar_t*>(lparam);
            if (idx < 0 || idx >= int(o->items.size()) || !buf) return LB_ERR;
            const auto& s = o->items[idx];
            std::memcpy(buf, s.data(), s.size() * sizeof(wchar_t));
            buf[s.size()] = 0;
            return LRESULT(s.size());
        }
        case CB_ADDSTRING: o->items.emplace_back(reinterpret_cast<const wchar_t*>(lparam)); return LRESULT(o->items.size() - 1);
        case CB_INSERTSTRING: {
            const int idx = int(wparam);
            auto at = idx < 0 || idx >= int(o->items.size()) ? o->items.end() : o->items.begin() + idx;
            o->items.insert(at, reinterpret_cast<const wchar_t*>(lparam));
            return LRESULT(idx < 0 ? o->items.size() - 1 : idx);
        }
        case CB_DELETESTRING: {
            const int idx = int(wparam);
            if (idx >= 0 && idx < int(o->items.size())) o->items.erase(o->items.begin() + idx);
            return LRESULT(o->items.size());
        }
        case CB_RESETCONTENT: o->items.clear(); o->sel = -1; return 0;
        case CB_GETCURSEL: return o->sel;
        case CB_SETCURSEL: o->sel = int(wparam); return 0;
        case CB_GETCOUNT: return LRESULT(o->items.size());
        case CB_GETLBTEXTLEN: {
            const int idx = int(wparam);
            return idx >= 0 && idx < int(o->items.size()) ? LRESULT(o->items[idx].size()) : CB_ERR;
        }
        case CB_GETLBTEXT: {
            const int idx = int(wparam);
            wchar_t* buf = reinterpret_cast<wchar_t*>(lparam);
            if (idx < 0 || idx >= int(o->items.size()) || !buf) return CB_ERR;
            const auto& s = o->items[idx];
            std::memcpy(buf, s.data(), s.size() * sizeof(wchar_t));
            buf[s.size()] = 0;
            return LRESULT(s.size());
        }
        case CB_SELECTSTRING: return CB_ERR;
        case EM_REPLACESEL: case EM_SETSEL: case EM_GETSEL: return 0;
        default: break;
    }
    return 0;
}
LRESULT call_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    WinObj* o = as_window(hwnd);
    if (!o) return 0;
    if (o->kind == WinObj::Kind::Control) return handle_control(o, msg, wparam, lparam);
    WNDPROC proc = class_proc_of(o);
    if (!proc) return DefWindowProcW(hwnd, msg, wparam, lparam);
    return proc(hwnd, msg, wparam, lparam);
}
bool signaled(WinObj* o) {
    if (!o) return false;
    switch (o->kind) {
        case WinObj::Kind::Event: return o->signaled;
        case WinObj::Kind::Thread: return o->thread_done.load();
        case WinObj::Kind::Process: {
            if (o->process_done) return true;
            if (o->pid > 0) {
                int status = 0;
                const pid_t r = ::waitpid(o->pid, &status, WNOHANG);
                if (r == o->pid) { o->process_done = true; o->process_status = status; return true; }
            }
            return false;
        }
        default: return false;
    }
}
void consume_if_autoreset(WinObj* o) {
    if (o && o->kind == WinObj::Kind::Event && !o->manual_reset) o->signaled = false;
}
std::unordered_map<void*, std::unique_ptr<std::recursive_mutex>> g_critsec;
std::recursive_mutex& critsec_for(void* p) {
    auto it = g_critsec.find(p);
    if (it == g_critsec.end()) it = g_critsec.emplace(p, std::make_unique<std::recursive_mutex>()).first;
    return *it->second;
}
std::unordered_map<PSRWLOCK, std::unique_ptr<std::mutex>> g_srwlocks;
std::mutex& srwlock_for(PSRWLOCK p) {
    auto it = g_srwlocks.find(p);
    if (it == g_srwlocks.end()) it = g_srwlocks.emplace(p, std::make_unique<std::mutex>()).first;
    return *it->second;
}
std::unordered_set<void*> g_dlopen_handles;
}  // namespace

extern "C" {

// ---------- misc ----------
DWORD GetLastError() { return g_last_error; }
void SetLastError(DWORD e) { g_last_error = e; }
DWORD GetTickCount() { return DWORD(GetTickCount64() & 0xFFFFFFFFu); }
ULONGLONG GetTickCount64() {
    using namespace std::chrono;
    return static_cast<ULONGLONG>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}
BOOL QueryPerformanceFrequency(LARGE_INTEGER* freq) { if (freq) freq->QuadPart = 1000000000LL; return TRUE; }
BOOL QueryPerformanceCounter(LARGE_INTEGER* counter) {
    using namespace std::chrono;
    if (counter) counter->QuadPart = static_cast<LONGLONG>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
    return TRUE;
}
void Sleep(DWORD ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
DWORD SleepEx(DWORD ms, BOOL) { Sleep(ms); return 0; }
DWORD GetCurrentProcessId() { return DWORD(::getpid()); }
DWORD GetCurrentThreadId() { return DWORD(std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xFFFFFFFFu); }
HANDLE GetCurrentProcess() { return reinterpret_cast<HANDLE>(-1); }
HANDLE GetCurrentThread() { return reinterpret_cast<HANDLE>(-2); }
BOOL IsDebuggerPresent() { return FALSE; }
void OutputDebugStringW(LPCWSTR text) { std::fprintf(stderr, "%s", to_utf8(text).c_str()); }
void OutputDebugStringA(LPCSTR text) { std::fprintf(stderr, "%s", text ? text : ""); }
UINT GetACP() { return 65001; }
UINT GetOEMCP() { return 437; }
BOOL SetProcessDPIAware() { return TRUE; }
UINT GetDpiForWindow(HWND) { return 96; }
UINT GetDpiForSystem() { return 96; }
HINSTANCE GetModuleHandleW(LPCWSTR) { return reinterpret_cast<HINSTANCE>(0x400000); }
HINSTANCE GetModuleHandleA(LPCSTR) { return reinterpret_cast<HINSTANCE>(0x400000); }
BOOL GetModuleHandleExW(DWORD, LPCWSTR, HMODULE* module) { if (module) *module = reinterpret_cast<HMODULE>(0x400000); return TRUE; }
DWORD GetModuleFileNameW(HMODULE, LPWSTR buffer, DWORD size) {
    char path[4096]{};
    const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n < 0 || !buffer || !size) return 0;
    const std::wstring wide_path = to_wide(std::string(path, std::size_t(n)));
    const std::size_t copy = std::min<std::size_t>(wide_path.size(), size - 1);
    std::memcpy(buffer, wide_path.data(), copy * sizeof(wchar_t));
    buffer[copy] = 0;
    return DWORD(copy);
}
DWORD GetModuleFileNameA(HMODULE, LPSTR buffer, DWORD size) {
    char path[4096]{};
    const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n < 0 || !buffer || !size) return 0;
    const std::size_t copy = std::min<std::size_t>(std::size_t(n), size - 1);
    std::memcpy(buffer, path, copy); buffer[copy] = 0;
    return DWORD(copy);
}
void usmp_winshim_set_argv(int argc, char** argv) { // [linux-port]
    g_argv.assign(argv, argv + argc);
    std::wstring line;
    for (int i = 0; i < argc; ++i) {
        if (i) line += L' ';
        const std::wstring arg = to_wide(g_argv[std::size_t(i)]);
        bool quote = arg.empty() || arg.find_first_of(L" \t\"") != std::wstring::npos;
        if (quote) line += L'"';
        for (wchar_t c : arg) { if (c == L'"') line += L'\\'; line += c; }
        if (quote) line += L'"';
    }
    g_command_line = line;
}
LPWSTR GetCommandLineW() { return g_command_line.data(); }
LPSTR GetCommandLineA() {
    static thread_local std::string line;
    line.clear();
    for (std::size_t i = 0; i < g_argv.size(); ++i) { if (i) line += ' '; line += g_argv[i]; }
    return line.data();
}
LPWSTR* CommandLineToArgvW(LPCWSTR command_line, int* num_args) {
    if (!command_line || !num_args) return nullptr;
    std::vector<std::wstring> args;
    const wchar_t* p = command_line;
    while (*p) {
        while (*p == L' ' || *p == L'\t') ++p;
        if (!*p) break;
        std::wstring arg;
        bool in_quotes = false;
        while (*p) {
            if (*p == L'"') { in_quotes = !in_quotes; ++p; continue; }
            if ((*p == L' ' || *p == L'\t') && !in_quotes) break;
            if (*p == L'\\' && (p[1] == L'"')) { arg += L'"'; p += 2; continue; }
            arg += *p++;
        }
        args.push_back(arg);
    }
    auto block = std::make_unique<ArgvBlock>();
    block->argv = static_cast<wchar_t**>(std::malloc(sizeof(wchar_t*) * (args.size() + 1)));
    std::size_t total = 1;
    for (auto& a : args) total += a.size() + 1;
    block->buffer = static_cast<wchar_t*>(std::malloc(sizeof(wchar_t) * total));
    wchar_t* cursor = block->buffer;
    for (std::size_t i = 0; i < args.size(); ++i) {
        block->argv[i] = cursor;
        std::memcpy(cursor, args[i].data(), args[i].size() * sizeof(wchar_t));
        cursor += args[i].size();
        *cursor++ = 0;
    }
    block->argv[args.size()] = nullptr;
    *num_args = int(args.size());
    wchar_t** result = block->argv;
    g_argv_blocks.push_back(std::move(block));
    return result;
}
LPSTR* CommandLineToArgvA(LPCSTR command_line, int* num_args) {
    if (!command_line || !num_args) return nullptr;
    // Used rarely (if at all) by the game; narrow split on whitespace.
    std::vector<std::string> args;
    const char* p = command_line;
    while (*p) { while (*p == ' ' || *p == '\t') ++p; if (!*p) break; const char* s = p; while (*p && *p != ' ' && *p != '\t') ++p; args.emplace_back(s, p); }
    char** argv = static_cast<char**>(std::malloc(sizeof(char*) * (args.size() + 1)));
    for (std::size_t i = 0; i < args.size(); ++i) argv[i] = ::strdup(args[i].c_str());
    argv[args.size()] = nullptr;
    *num_args = int(args.size());
    return argv;
}
HLOCAL LocalFree(HLOCAL mem) {
    if (!mem) return nullptr;
    for (std::size_t i = 0; i < g_argv_blocks.size(); ++i) {
        if (g_argv_blocks[i]->argv == mem) {
            std::free(g_argv_blocks[i]->argv);
            std::free(g_argv_blocks[i]->buffer);
            g_argv_blocks.erase(g_argv_blocks.begin() + long(i));
            return nullptr;
        }
    }
    std::free(mem);
    return nullptr;
}
HLOCAL LocalAlloc(UINT, SIZE_T bytes) { return static_cast<HLOCAL>(std::malloc(bytes ? bytes : 1)); }
int _wcsicmp(const wchar_t* a, const wchar_t* b) {
    if (!a || !b) return a == b ? 0 : (!a ? -1 : 1);
    while (*a && *b) {
        wchar_t ca = *a, cb = *b;
        if (ca >= L'A' && ca <= L'Z') ca += 32;
        if (cb >= L'A' && cb <= L'Z') cb += 32;
        if (ca != cb) return int(ca) - int(cb);
        ++a; ++b;
    }
    return int(*a) - int(*b);
}
int _wcsnicmp(const wchar_t* a, const wchar_t* b, size_t n) {
    if (!a || !b) return a == b ? 0 : (!a ? -1 : 1);
    while (n && *a && *b) {
        wchar_t ca = *a, cb = *b;
        if (ca >= L'A' && ca <= L'Z') ca += 32;
        if (cb >= L'A' && cb <= L'Z') cb += 32;
        if (ca != cb) return int(ca) - int(cb);
        ++a; ++b; --n;
    }
    return 0;
}
int _stricmp(const char* a, const char* b) { return strcasecmp(a ? a : "", b ? b : ""); }
int _strnicmp(const char* a, const char* b, size_t n) { return strncasecmp(a ? a : "", b ? b : "", n); }
HRESULT SHGetFolderPathW(HWND, int, HANDLE, DWORD, LPWSTR buffer) {
    static const wchar_t kDir[] = L"/usr/local";
    if (buffer) { std::memcpy(buffer, kDir, sizeof(kDir)); }
    return S_OK;
}
// [linux-port] Windows env vars that don't exist on Linux: synthesise the
// XDG equivalents so %LOCALAPPDATA% storage (profiles/mods.json)
// resolves instead of staying empty (write_profile bails on empty storage).
const char* synthetic_env(const std::string& name) {
    static thread_local std::string synthetic;
    auto home = []() -> std::string {
        const char* h = std::getenv("HOME");
        return h && *h ? std::string(h) : std::string("/tmp"); // [linux-port] last resort so storage is never empty
    };
    auto xdg = [](const char* var) -> std::string {
        const char* v = std::getenv(var);
        return v && v[0] == '/' ? std::string(v) : std::string{}; // XDG spec: ignore relative paths
    };
    if (name == "LOCALAPPDATA") {
        std::string base = xdg("XDG_DATA_HOME");
        synthetic = (base.empty() ? home() + "/.local/share" : base);
    } else if (name == "APPDATA") {
        std::string base = xdg("XDG_CONFIG_HOME");
        synthetic = (base.empty() ? home() + "/.config" : base);
    } else if (name == "USERPROFILE" || name == "HOMEPATH") {
        synthetic = home();
    } else if (name == "TEMP" || name == "TMP" || name == "TMPDIR") {
        const char* v = std::getenv("TMPDIR");
        synthetic = v && *v ? v : "/tmp";
    } else if (name == "HOMEDRIVE") {
        synthetic = "/";
    } else return nullptr;
    return synthetic.c_str();
}
const char* lookup_env(const std::string& name) {
    if (const char* v = std::getenv(name.c_str())) return v;
    return synthetic_env(name);
}
extern "C" wchar_t* _wgetenv(const wchar_t* name) {
    static thread_local std::wstring value;
    const char* v = name ? lookup_env(narrow(name)) : nullptr;
    value = to_wide(v ? v : "");
    return value.data();
}

// ---------- classes / windows ----------
ATOM RegisterClassExW(const WNDCLASSEXW* klass) {
    if (!klass || !klass->lpszClassName) { set_error(ERROR_INVALID_PARAMETER); return 0; }
    const std::string name = lower_ascii(narrow(klass->lpszClassName));
    g_classes[name] = klass->lpfnWndProc;
    g_class_is_control[name] = control_classes().count(name) > 0;
    set_error(0);
    return ATOM(0xC000 + (klass->lpszClassName[0] & 0x3FFF));
}
ATOM RegisterClassW(const WNDCLASSW* klass) {
    if (!klass || !klass->lpszClassName) return 0;
    const std::string name = lower_ascii(narrow(klass->lpszClassName));
    g_classes[name] = klass->lpfnWndProc;
    g_class_is_control[name] = control_classes().count(name) > 0;
    set_error(0);
    return ATOM(0xC000);
}
BOOL UnregisterClassW(LPCWSTR name, HINSTANCE) {
    if (!name) return FALSE;
    g_classes.erase(lower_ascii(narrow(name)));
    return TRUE;
}
BOOL GetClassInfoExW(HINSTANCE, LPCWSTR name, LPWNDCLASSEXW klass) {
    if (!name || !klass) return FALSE;
    auto it = g_classes.find(lower_ascii(narrow(name)));
    if (it == g_classes.end()) return FALSE;
    klass->lpfnWndProc = it->second;
    klass->lpszClassName = name;
    return TRUE;
}
HWND CreateWindowExW(DWORD ex_style, LPCWSTR class_name, LPCWSTR window_name, DWORD style,
                     int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE, LPVOID param) {
    ensure_sdl();
    const std::string name = class_name ? lower_ascii(narrow(class_name)) : "";
    const bool control_class = control_classes().count(name) > 0 || g_class_is_control[name];
    WinObj* o = make_obj(parent && control_class ? WinObj::Kind::Control : WinObj::Kind::Window);
    o->class_name = name;
    o->parent = parent;
    o->menu = reinterpret_cast<HWND>(menu);
    o->style = DWORD(style);
    o->ex_style = ex_style;
    o->text = window_name ? window_name : L"";
    o->id = menu ? int(reinterpret_cast<INT_PTR>(menu) & 0xFFFF) : 0;
    if (parent) {
        if (WinObj* p = as_window(parent)) p->children.push_back(reinterpret_cast<HWND>(o));
    }
    o->x = x; o->y = y;
    o->w = width > 0 ? width : 960;
    o->h = height > 0 ? height : 720;
    if (o->kind == WinObj::Kind::Window) {
        Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE;
        if (style & WS_POPUP) flags |= SDL_WINDOW_BORDERLESS;
        if (!(style & WS_VISIBLE)) flags |= SDL_WINDOW_HIDDEN;
        const int sx = x >= 0 ? x : SDL_WINDOWPOS_CENTERED;
        const int sy = y >= 0 ? y : SDL_WINDOWPOS_CENTERED;
        o->sdl = SDL_CreateWindow(to_utf8(window_name ? window_name : L"").c_str(), sx, sy, o->w, o->h, flags);
        if (!o->sdl) {
            std::fprintf(stderr, "[linux-port] SDL_CreateWindow failed: %s\n", SDL_GetError());
            set_error(ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        const auto [pw, ph] = window_pixels(o->sdl);
        o->w = pw; o->h = ph;
    }
    o->visible = (style & WS_VISIBLE) != 0;
    // Synchronous create notifications, as on Windows.
    CREATESTRUCTW cs{};
    cs.lpCreateParams = param;
    cs.hInstance = reinterpret_cast<HINSTANCE>(0x400000);
    cs.hMenu = menu;
    cs.hwndParent = parent;
    cs.cy = o->h; cs.cx = o->w; cs.y = y; cs.x = x;
    cs.style = LONG(style);
    cs.lpszName = const_cast<LPWSTR>(window_name);
    cs.lpszClass = const_cast<LPWSTR>(class_name);
    cs.dwExStyle = ex_style;
    HWND hwnd = reinterpret_cast<HWND>(o);
    call_proc(hwnd, WM_NCCREATE, 0, reinterpret_cast<LPARAM>(&cs));
    call_proc(hwnd, WM_CREATE, 0, reinterpret_cast<LPARAM>(&cs));
    if (!o->destroyed && o->kind == WinObj::Kind::Window && (style & WS_VISIBLE)) {
        push_msg(hwnd, WM_SHOWWINDOW, TRUE, 0);
    }
    return hwnd;
}
HWND CreateWindowExA(DWORD ex_style, LPCSTR class_name, LPCSTR window_name, DWORD style,
                     int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    return CreateWindowExW(ex_style, to_wide(class_name ? class_name : "").c_str(), to_wide(window_name ? window_name : "").c_str(), style, x, y, width, height, parent, menu, inst, param);
}
BOOL DestroyWindow(HWND hwnd) {
    WinObj* o = as_window(hwnd);
    if (!o || o->destroyed) return FALSE;
    if (o->destroying) return TRUE;
    // Children first (backwards: destroying a child may mutate the list).
    for (std::size_t i = o->children.size(); i-- > 0;) DestroyWindow(o->children[i]);
    o->children.clear();
    o->destroying = true;
    call_proc(hwnd, WM_DESTROY, 0, 0);
    o->destroyed = true;
    if (o->sdl) { SDL_DestroyWindow(o->sdl); o->sdl = nullptr; }
    if (g_capture == hwnd) g_capture = nullptr;
    if (g_raw_mouse == hwnd) g_raw_mouse = nullptr;
    if (g_cursor_grab == hwnd) { g_cursor_grab = nullptr; apply_cursor_state(); }
    return TRUE;
}
BOOL IsWindow(HWND hwnd) { return as_window(hwnd) != nullptr; }
BOOL ShowWindow(HWND hwnd, int command) {
    WinObj* o = as_window(hwnd);
    if (!o) return FALSE;
    const bool was = o->visible;
    switch (command) {
        case SW_HIDE: o->visible = false; if (o->sdl) SDL_HideWindow(o->sdl); break;
        case SW_SHOW: case SW_SHOWNA: case SW_RESTORE: case SW_SHOWDEFAULT:
        case SW_MAXIMIZE: case SW_SHOWNORMAL:
            o->visible = true;
            if (o->sdl) {
                if (command == SW_MAXIMIZE || command == SW_SHOWMAXIMIZED) { SDL_MaximizeWindow(o->sdl); o->maximized = true; }
                SDL_ShowWindow(o->sdl);
                if (command == SW_SHOW || command == SW_SHOWNORMAL || command == SW_SHOWMAXIMIZED) SDL_RaiseWindow(o->sdl);
            }
            break;
        case SW_MINIMIZE: if (o->sdl) SDL_MinimizeWindow(o->sdl); o->minimized = true; break;
        case SW_SHOWNOACTIVATE: o->visible = true; if (o->sdl) SDL_ShowWindow(o->sdl); break;
        default: o->visible = true; if (o->sdl) SDL_ShowWindow(o->sdl); break;
    }
    if (!was && o->visible) push_msg(hwnd, WM_SHOWWINDOW, TRUE, 0);
    return was ? TRUE : FALSE;
}
BOOL ShowWindowAsync(HWND hwnd, int command) { return ShowWindow(hwnd, command); }
BOOL IsZoomed(HWND hwnd) { WinObj* o = as_window(hwnd); return o && o->maximized ? TRUE : FALSE; }
BOOL IsIconic(HWND hwnd) { WinObj* o = as_window(hwnd); return o && o->minimized ? TRUE : FALSE; }
BOOL GetClientRect(HWND hwnd, LPRECT rect) {
    WinObj* o = as_window(hwnd);
    if (!o || !rect) return FALSE;
    if (o->sdl) { const auto [pw, ph] = window_pixels(o->sdl); o->w = pw; o->h = ph; }
    rect->left = 0; rect->top = 0; rect->right = o->w; rect->bottom = o->h;
    return TRUE;
}
BOOL GetWindowRect(HWND hwnd, LPRECT rect) {
    WinObj* o = as_window(hwnd);
    if (!o || !rect) return FALSE;
    int wx = o->x, wy = o->y;
    if (o->sdl) SDL_GetWindowPosition(o->sdl, &wx, &wy);
    rect->left = wx; rect->top = wy; rect->right = wx + o->w; rect->bottom = wy + o->h;
    return TRUE;
}
BOOL ClientToScreen(HWND hwnd, LPPOINT pt) {
    WinObj* o = as_window(hwnd);
    if (!o || !pt) return FALSE;
    int wx = 0, wy = 0;
    if (o->sdl) SDL_GetWindowPosition(o->sdl, &wx, &wy);
    pt->x += wx; pt->y += wy;
    return TRUE;
}
BOOL ScreenToClient(HWND hwnd, LPPOINT pt) {
    WinObj* o = as_window(hwnd);
    if (!o || !pt) return FALSE;
    int wx = 0, wy = 0;
    if (o->sdl) SDL_GetWindowPosition(o->sdl, &wx, &wy);
    pt->x -= wx; pt->y -= wy;
    return TRUE;
}
BOOL MoveWindow(HWND hwnd, int x, int y, int width, int height, BOOL repaint) {
    (void)repaint;
    WinObj* o = as_window(hwnd);
    if (!o) return FALSE;
    o->x = x; o->y = y; o->w = width; o->h = height;
    if (o->sdl) { SDL_SetWindowPosition(o->sdl, x, y); SDL_SetWindowSize(o->sdl, width, height); }
    push_msg(hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(width, height));
    return TRUE;
}
BOOL SetWindowPos(HWND hwnd, HWND, int x, int y, int width, int height, UINT flags) {
    WinObj* o = as_window(hwnd);
    if (!o) return FALSE;
    if (!(flags & SWP_NOMOVE)) o->x = x;
    if (!(flags & SWP_NOMOVE)) o->y = y;
    if (!(flags & SWP_NOSIZE)) { o->w = width; o->h = height; }
    if (o->sdl) {
        if (!(flags & SWP_NOMOVE)) SDL_SetWindowPosition(o->sdl, o->x, o->y);
        if (!(flags & SWP_NOSIZE)) SDL_SetWindowSize(o->sdl, o->w, o->h);
    }
    if (!(flags & SWP_NOREDRAW)) push_msg(hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(o->w, o->h));
    return TRUE;
}
BOOL SetWindowTextW(HWND hwnd, LPCWSTR text) {
    WinObj* o = as_window(hwnd);
    if (!o) return FALSE;
    o->text = text ? text : L"";
    if (o->sdl) SDL_SetWindowTitle(o->sdl, to_utf8(o->text.c_str()).c_str());
    return TRUE;
}
int GetWindowTextW(HWND hwnd, LPWSTR buffer, int max_count) {
    WinObj* o = as_window(hwnd);
    if (!o || !buffer || max_count <= 0) return 0;
    const std::size_t n = std::min<std::size_t>(o->text.size(), std::size_t(max_count - 1));
    std::memcpy(buffer, o->text.data(), n * sizeof(wchar_t));
    buffer[n] = 0;
    return int(n);
}
int GetWindowTextLengthW(HWND hwnd) { WinObj* o = as_window(hwnd); return o ? int(o->text.size()) : 0; }
HWND GetParent(HWND hwnd) { WinObj* o = as_window(hwnd); return o ? o->parent : nullptr; }
HWND SetParent(HWND hwnd, HWND parent) {
    WinObj* o = as_window(hwnd);
    if (!o) return nullptr;
    HWND old = o->parent;
    o->parent = parent;
    if (parent) if (WinObj* p = as_window(parent)) p->children.push_back(hwnd);
    return old;
}
HWND GetWindow(HWND hwnd, UINT cmd) {
    WinObj* o = as_window(hwnd);
    if (!o) return nullptr;
    switch (cmd) {
        case GW_CHILD: return o->children.empty() ? nullptr : o->children.front();
        case GW_HWNDNEXT: {
            if (!o->parent) return nullptr;
            WinObj* p = as_window(o->parent);
            if (!p) return nullptr;
            for (std::size_t i = 0; i + 1 < p->children.size(); ++i) if (p->children[i] == hwnd) return p->children[i + 1];
            return nullptr;
        }
        case GW_HWNDPREV: {
            if (!o->parent) return nullptr;
            WinObj* p = as_window(o->parent);
            if (!p) return nullptr;
            for (std::size_t i = 1; i < p->children.size(); ++i) if (p->children[i] == hwnd) return p->children[i - 1];
            return nullptr;
        }
        case GW_OWNER: return o->parent ? o->parent : main_window();
        case GW_ENABLEDPOPUP: return hwnd;
        default: return nullptr;
    }
}
HMENU GetMenu(HWND hwnd) { WinObj* o = as_window(hwnd); return o ? reinterpret_cast<HMENU>(o->menu) : nullptr; }
BOOL SetMenu(HWND hwnd, HMENU menu) { WinObj* o = as_window(hwnd); if (!o) return FALSE; o->menu = reinterpret_cast<HWND>(menu); return TRUE; }
LONG_PTR GetWindowLongPtrW(HWND hwnd, int index) {
    WinObj* o = as_window(hwnd);
    if (!o) return 0;
    if (index == GWLP_USERDATA) return o->user_data;
    if (index == GWLP_WNDPROC) return reinterpret_cast<LONG_PTR>(class_proc_of(o));
    if (index == GWL_STYLE) return o->style;
    if (index == GWL_EXSTYLE) return LONG_PTR(o->ex_style);
    if (index == GWLP_HINSTANCE) return LONG_PTR(0x400000);
    if (index == GWLP_ID) return o->id;
    auto it = o->longs.find(index);
    return it == o->longs.end() ? 0 : it->second;
}
LONG_PTR SetWindowLongPtrW(HWND hwnd, int index, LONG_PTR value) {
    WinObj* o = as_window(hwnd);
    if (!o) return 0;
    const LONG_PTR old = GetWindowLongPtrW(hwnd, index);
    if (index == GWLP_USERDATA) o->user_data = value;
    else if (index == GWLP_WNDPROC) o->subclass_proc = reinterpret_cast<WNDPROC>(value);
    else if (index == GWL_STYLE) o->style = DWORD(value);
    else if (index == GWL_EXSTYLE) o->ex_style = DWORD(value);
    else if (index == GWLP_ID) o->id = int(value);
    else o->longs[index] = value;
    return old;
}
LRESULT CallWindowProcW(WNDPROC proc, HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (!proc) return 0;
    return proc(hwnd, msg, wparam, lparam);
}
BOOL SetForegroundWindow(HWND hwnd) { WinObj* o = as_window(hwnd); if (!o || !o->sdl) return FALSE; SDL_RaiseWindow(o->sdl); return TRUE; }
HWND GetForegroundWindow() { return main_window(); }
BOOL BringWindowToTop(HWND hwnd) { return SetForegroundWindow(hwnd); }
BOOL UpdateWindow(HWND hwnd) { return call_proc(hwnd, WM_PAINT, 0, 0), TRUE; }
BOOL InvalidateRect(HWND, const RECT*, BOOL) { return TRUE; }
BOOL ValidateRect(HWND, const RECT*) { return TRUE; }
BOOL RedrawWindow(HWND, const RECT*, HRGN, UINT) { return TRUE; }
BOOL AdjustWindowRect(LPRECT rect, DWORD, BOOL) { return rect ? TRUE : FALSE; }
BOOL AdjustWindowRectEx(LPRECT rect, DWORD, BOOL, DWORD) { return rect ? TRUE : FALSE; }
BOOL AdjustWindowRectExForDpi(LPRECT rect, DWORD, BOOL, DWORD, UINT) { return rect ? TRUE : FALSE; }
int GetSystemMetrics(int index) {
    ensure_sdl();
    int w = 1920, h = 1080;
    SDL_DisplayMode mode{};
    if (SDL_GetCurrentDisplayMode(0, &mode) == 0 && mode.w > 0) { w = mode.w; h = mode.h; }
    switch (index) {
        case SM_CXSCREEN: return w;
        case SM_CYSCREEN: return h;
        case SM_CXICON: case SM_CYICON: return 32;
        case SM_CXSMICON: case SM_CYSMICON: return 16;
        case SM_CXFRAME: case SM_CYFRAME: return 4;
        case SM_CXBORDER: case SM_CYBORDER: return 1;
        case SM_CXDLGFRAME: case SM_CYDLGFRAME: return 3;
        case SM_CYCAPTION: return 19;
        case SM_CYMENU: return 19;
        case SM_CXEDGE: case SM_CYEDGE: return 2;
        case SM_CXSIZE: case SM_CYSIZE: return 31;
        case SM_CXMINTRACK: return 120;
        case SM_CYMINTRACK: return 40;
        case SM_NETWORK: return 0;
        case SM_REMOTESESSION: return 0;
        case SM_MOUSEPRESENT: return 1;
        case SM_MOUSEWHEELPRESENT: return 1;
        case SM_CMONITORS: return SDL_GetNumVideoDisplays() > 0 ? SDL_GetNumVideoDisplays() : 1;
        default: return 0;
    }
}
HMONITOR MonitorFromWindow(HWND, DWORD) { return reinterpret_cast<HMONITOR>(1); }
HMONITOR MonitorFromRect(const RECT*, DWORD) { return reinterpret_cast<HMONITOR>(1); }
HMONITOR MonitorFromPoint(POINT, DWORD) { return reinterpret_cast<HMONITOR>(1); }
BOOL GetMonitorInfoW(HMONITOR, LPMONITORINFO info) {
    if (!info || info->cbSize < sizeof(MONITORINFO)) return FALSE;
    ensure_sdl();
    int w = 1920, h = 1080;
    SDL_DisplayMode mode{};
    if (SDL_GetCurrentDisplayMode(0, &mode) == 0 && mode.w > 0) { w = mode.w; h = mode.h; }
    info->rcMonitor = {0, 0, w, h};
    info->rcWork = info->rcMonitor;
    info->dwFlags = MONITORINFOF_PRIMARY;
    return TRUE;
}
BOOL SystemParametersInfoW(UINT action, UINT param, PVOID data, UINT flags) {
    (void)param; (void)flags;
    if (action == SPI_GETWORKAREA && data) {
        auto* rect = static_cast<RECT*>(data);
        *rect = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        return TRUE;
    }
    return FALSE;
}
HDWP BeginDeferWindowPos(int) { return reinterpret_cast<HDWP>(1); }
HDWP DeferWindowPos(HDWP hdwp, HWND hwnd, HWND, int x, int y, int width, int height, UINT flags) {
    SetWindowPos(hwnd, nullptr, x, y, width, height, flags);
    return hdwp ? hdwp : reinterpret_cast<HDWP>(1);
}
BOOL EndDeferWindowPos(HDWP) { return TRUE; }

// ---------- messages ----------
BOOL PeekMessageW(LPMSG msg, HWND hwnd_filter, UINT min, UINT max, UINT remove) {
    (void)hwnd_filter; (void)min; (void)max;
    pump_events();
    if (g_queue.empty()) return FALSE;
    if (!msg) return TRUE;
    if (remove & PM_NOREMOVE) { *msg = g_queue.front(); return TRUE; }
    *msg = g_queue.front();
    g_queue.pop_front();
    return TRUE;
}
BOOL PeekMessageA(LPMSG msg, HWND hwnd_filter, UINT min, UINT max, UINT remove) { return PeekMessageW(msg, hwnd_filter, min, max, remove); }
int GetMessageW(LPMSG msg, HWND hwnd_filter, UINT min, UINT max) {
    (void)hwnd_filter; (void)min; (void)max;
    for (;;) {
        pump_events();
        if (!g_queue.empty()) {
            *msg = g_queue.front();
            g_queue.pop_front();
            if (msg->message == WM_QUIT) return 0;
            return 1;
        }
        SDL_Event ev;
        if (SDL_WaitEventTimeout(&ev, 100)) { SDL_PushEvent(&ev); }
    }
}
int GetMessageA(LPMSG msg, HWND hwnd_filter, UINT min, UINT max) { return GetMessageW(msg, hwnd_filter, min, max); }
LRESULT DispatchMessageW(const MSG* msg) {
    if (!msg) return FALSE;
    if (msg->hwnd) call_proc(msg->hwnd, msg->message, msg->wParam, msg->lParam);
    return TRUE;
}
LRESULT DispatchMessageA(const MSG* msg) { return DispatchMessageW(msg); }
BOOL TranslateMessage(const MSG*) { return TRUE; }
BOOL PostMessageW(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    push_msg(hwnd, msg, wparam, lparam);
    return TRUE;
}
BOOL PostMessageA(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) { return PostMessageW(hwnd, msg, wparam, lparam); }
void PostQuitMessage(int code) { push_msg(nullptr, WM_QUIT, WPARAM(code), 0); }
LRESULT SendMessageW(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (!hwnd) return 0;
    WinObj* o = as_window(hwnd);
    if (!o) return DefWindowProcW(hwnd, msg, wparam, lparam);
    if (o->kind == WinObj::Kind::Control) return handle_control(o, msg, wparam, lparam);
    switch (msg) {
        case WM_GETTEXTLENGTH: return GetWindowTextLengthW(hwnd);
        default: break;
    }
    return call_proc(hwnd, msg, wparam, lparam);
}
LRESULT SendMessageA(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) { return SendMessageW(hwnd, msg, wparam, lparam); }
LRESULT DefWindowProcW(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_CLOSE: DestroyWindow(hwnd); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_DESTROY: return 0;
        default: (void)wparam; (void)lparam; return 0;
    }
}
LRESULT DefWindowProcA(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) { return DefWindowProcW(hwnd, msg, wparam, lparam); }
BOOL IsDialogMessageW(HWND, LPMSG) { return FALSE; }
BOOL IsDialogMessageA(HWND, LPMSG) { return FALSE; }
SHORT GetAsyncKeyState(int vk) {
    ensure_sdl();
    SDL_PumpEvents();
    if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON) {
        const Uint8 b = SDL_GetMouseState(nullptr, nullptr);
        const bool down = (vk == VK_LBUTTON && (b & SDL_BUTTON_LMASK)) || (vk == VK_RBUTTON && (b & SDL_BUTTON_RMASK)) || (vk == VK_MBUTTON && (b & SDL_BUTTON_MMASK));
        return down ? SHORT(-32768) : SHORT(0);
    }
    return key_down_vk(vk) ? SHORT(-32768) : SHORT(0);
}
SHORT GetKeyState(int vk) { return GetAsyncKeyState(vk); }
UINT MapVirtualKeyW(UINT code, UINT map_type) {
    switch (map_type) {
        case MAPVK_VK_TO_VSC: return UINT(scancode_for_vk(int(code)));
        case MAPVK_VSC_TO_VK: return UINT(vk_for_scancode(int(code)));
        default: return 0;
    }
}
HWND SetFocus(HWND hwnd) { WinObj* o = as_window(hwnd); if (!o || !o->sdl) return nullptr; SDL_RaiseWindow(o->sdl); push_msg(hwnd, WM_SETFOCUS, 0, 0); return hwnd; }
HWND GetFocus() { return main_window(); }
BOOL GetCursorPos(LPPOINT pt) {
    ensure_sdl();
    int x = 0, y = 0;
    SDL_GetMouseState(&x, &y);
    if (pt) { pt->x = x; pt->y = y; }
    return TRUE;
}
BOOL SetCursorPos(int x, int y) { ensure_sdl(); return SDL_WarpMouseGlobal(x, y) == 0 ? TRUE : FALSE; }
HCURSOR SetCursor(HCURSOR) { ensure_sdl(); SDL_SetCursor(nullptr); return nullptr; }
HCURSOR LoadCursorW(HINSTANCE, LPCWSTR) { return reinterpret_cast<HCURSOR>(1); }
HCURSOR LoadCursorA(HINSTANCE, LPCSTR) { return reinterpret_cast<HCURSOR>(1); }
int ShowCursor(BOOL show) {
    ensure_sdl();
    g_cursor_visible_count += show ? 1 : -1;
    // While grabbed the pointer is hidden by relative mode regardless;
    // the counter only decides the shape once released. Apply it when
    // not grabbed so a menu cursor never inherits a stale hidden state.
    if (!g_cursor_grab) SDL_ShowCursor(g_cursor_visible_count >= 0 ? SDL_ENABLE : SDL_DISABLE);
    return g_cursor_visible_count;
}
WINBOOL WINAPI TrackMouseEvent(LPTRACKMOUSEEVENT track) {
    // Leave notifications come from SDL_WINDOWEVENT_LEAVE in pump_events;
    // acceptance is all the caller needs to arm its WM_MOUSELEAVE handler.
    return track && track->cbSize >= sizeof(TRACKMOUSEEVENT) ? TRUE : FALSE;
}
BOOL ClipCursor(const RECT* rect) {
    ensure_sdl();
    g_cursor_clipped = rect != nullptr;
    if (g_cursor_grab) return TRUE; // relative mode already confines
    if (rect) {
        // Confined but visible (menus that clip): grab the window; the
        // pointer still shows (no relative mode) but cannot leave.
        HWND hwnd = main_window();
        WinObj* o = hwnd ? as_window(hwnd, false) : nullptr;
        if (o && o->sdl) SDL_SetWindowGrab(o->sdl, SDL_TRUE);
    } else if (HWND hwnd = main_window()) {
        if (WinObj* o = as_window(hwnd, false); o && o->sdl && !g_cursor_grab)
            SDL_SetWindowGrab(o->sdl, SDL_FALSE);
    }
    return TRUE;
}
BOOL GetClipCursor(LPRECT rect) { if (rect) *rect = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)}; return TRUE; }
HWND SetCapture(HWND hwnd) {
    HWND old = g_capture;
    g_capture = hwnd;
    return old;
}
BOOL ReleaseCapture() {
    g_capture = nullptr;
    // Mouse capture and the raw-input pointer grab are independent
    // on Win32: releasing capture must not drop relative mode. The
    // grab ends only via RegisterRawInputDevices(RIDEV_REMOVE),
    // focus loss (track_cursor_grab), or window destruction.
    // Dropping it here left the app believing mouse_captured while
    // SDL fell back to a visible window-grabbed pointer pinned at
    // the edges after every left click (menu toggle re-armed it).
    return TRUE;
}
HWND GetCapture() { return g_capture; }
BOOL RegisterRawInputDevices(const RAWINPUTDEVICE* devices, UINT count, UINT) {
    for (UINT i = 0; i < count; ++i) {
        if (!(devices[i].usUsagePage == 1 && devices[i].usUsage == 2)) continue;
        if (devices[i].dwFlags & RIDEV_REMOVE) {
            if (g_raw_mouse == reinterpret_cast<HWND>(devices[i].hwndTarget)) g_raw_mouse = nullptr;
            if (g_cursor_grab == reinterpret_cast<HWND>(devices[i].hwndTarget)) {
                g_cursor_grab = nullptr;
                apply_cursor_state();
            }
            continue;
        }
        g_raw_mouse = reinterpret_cast<HWND>(devices[i].hwndTarget);
        // Raw input = pointer grab: confine+hide via the state machine.
        if (g_raw_mouse) {
            g_cursor_grab = g_raw_mouse;
            apply_cursor_state();
        }
    }
    return TRUE;
}
UINT GetRawInputData(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT) {
    WinObj* o = as_obj(handle);
    if (!o || o->kind != WinObj::Kind::RawInput || !o->raw) { set_error(ERROR_INVALID_PARAMETER); return UINT(-1); }
    if (command == RID_HEADER) {
        if (data && size && *size >= sizeof(RAWINPUTHEADER)) std::memcpy(data, &o->raw->input.header, sizeof(RAWINPUTHEADER));
        if (size) *size = sizeof(RAWINPUTHEADER);
        return sizeof(RAWINPUTHEADER);
    }
    if (!data) { if (size) *size = sizeof(RAWINPUT); return UINT(-1); }
    if (size && *size < sizeof(RAWINPUT)) { *size = sizeof(RAWINPUT); set_error(ERROR_INSUFFICIENT_BUFFER); return UINT(-1); }
    std::memcpy(data, &o->raw->input, sizeof(RAWINPUT));
    if (size) *size = sizeof(RAWINPUT);
    return sizeof(RAWINPUT);
}
UINT GetRawInputDeviceList(PRAWINPUTDEVICELIST, PUINT count, UINT) { if (count) *count = 0; return 0; }
HDC GetDC(HWND) {
    if (!g_dummy_dc) g_dummy_dc = reinterpret_cast<HDC>(make_obj(WinObj::Kind::Dc));
    return g_dummy_dc;
}
int ReleaseDC(HWND, HDC) { return 1; }
HDC BeginPaint(HWND hwnd, LPPAINTSTRUCT paint) {
    if (paint) { std::memset(paint, 0, sizeof(*paint)); GetClientRect(hwnd, &paint->rcPaint); paint->hdc = GetDC(hwnd); }
    return GetDC(hwnd);
}
BOOL EndPaint(HWND, const PAINTSTRUCT*) { return TRUE; }
HGDIOBJ GetStockObject(int) { return reinterpret_cast<HGDIOBJ>(1); }
HGDIOBJ SelectObject(HDC, HGDIOBJ object) { return object ? object : reinterpret_cast<HGDIOBJ>(1); }
BOOL DeleteObject(HGDIOBJ) { return TRUE; }
BOOL BitBlt(HDC, int, int, int, int, HDC, int, int, DWORD) { return TRUE; }
BOOL StretchBlt(HDC, int, int, int, int, HDC, int, int, int, int, DWORD) { return TRUE; }
COLORREF SetTextColor(HDC, COLORREF color) { return color; }
COLORREF SetBkColor(HDC, COLORREF color) { return color; }
int SetBkMode(HDC, int) { return 0; }
HFONT CreateFontW(int, int, int, int, int, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, LPCWSTR) { return reinterpret_cast<HFONT>(1); }
HFONT CreateFontIndirectW(const LOGFONTW*) { return reinterpret_cast<HFONT>(1); }
BOOL ExtTextOutW(HDC, int, int, UINT, const RECT*, LPCWSTR, UINT, const INT*) { return TRUE; }
BOOL TextOutW(HDC, int, int, LPCWSTR, int) { return TRUE; }
int DrawTextW(HDC, LPCWSTR, int, LPRECT, UINT) { return 0; }
BOOL GetTextExtentPoint32W(HDC, LPCWSTR text, int count, LPSIZE size) {
    if (size) { size->cx = count > 0 ? count * 8 : text ? int(std::wcslen(text)) * 8 : 0; size->cy = 16; }
    return TRUE;
}
HICON LoadIconW(HINSTANCE, LPCWSTR) { return nullptr; }
HICON LoadIconA(HINSTANCE, LPCSTR) { return nullptr; }
HANDLE LoadImageW(HINSTANCE, LPCWSTR, UINT, int, int, UINT) { return nullptr; }
HANDLE LoadImageA(HINSTANCE, LPCSTR, UINT, int, int, UINT) { return nullptr; }
HBITMAP CreateCompatibleBitmap(HDC, int, int) { return reinterpret_cast<HBITMAP>(make_obj(WinObj::Kind::Dc)); }
HBITMAP CreateBitmap(int, int, UINT, UINT, const VOID*) { return reinterpret_cast<HBITMAP>(make_obj(WinObj::Kind::Dc)); }
HDC CreateCompatibleDC(HDC) { return GetDC(nullptr); }
BOOL DeleteDC(HDC) { return TRUE; }

// ---------- GDI+ is implemented in gdi_stub.cpp ----------

// ---------- sync / thread ----------
void InitializeCriticalSection(LPCRITICAL_SECTION section) { (void)critsec_for(section); }
void DeleteCriticalSection(LPCRITICAL_SECTION section) { g_critsec.erase(section); }
void EnterCriticalSection(LPCRITICAL_SECTION section) { critsec_for(section).lock(); }
void LeaveCriticalSection(LPCRITICAL_SECTION section) { critsec_for(section).unlock(); }
BOOL TryEnterCriticalSection(LPCRITICAL_SECTION section) { return critsec_for(section).try_lock() ? TRUE : FALSE; }
void AcquireSRWLockExclusive(PSRWLOCK lock) { srwlock_for(lock).lock(); }
void ReleaseSRWLockExclusive(PSRWLOCK lock) { srwlock_for(lock).unlock(); }
void AcquireSRWLockShared(PSRWLOCK lock) { srwlock_for(lock).lock(); }
void ReleaseSRWLockShared(PSRWLOCK lock) { srwlock_for(lock).unlock(); }
BOOLEAN TryAcquireSRWLockExclusive(PSRWLOCK lock) { return srwlock_for(lock).try_lock() ? TRUE : FALSE; }
HANDLE CreateEventW(LPSECURITY_ATTRIBUTES, BOOL manual_reset, BOOL initial_state, LPCWSTR) {
    WinObj* o = make_obj(WinObj::Kind::Event);
    o->manual_reset = manual_reset != FALSE;
    o->signaled = initial_state != FALSE;
    return reinterpret_cast<HANDLE>(o);
}
HANDLE CreateEventA(LPSECURITY_ATTRIBUTES attrs, BOOL manual_reset, BOOL initial_state, LPCSTR name) {
    return CreateEventW(attrs, manual_reset, initial_state, to_wide(name ? name : "").c_str());
}
BOOL SetEvent(HANDLE handle) { WinObj* o = as_obj(handle); if (!o || o->kind != WinObj::Kind::Event) return FALSE; o->signaled = true; return TRUE; }
BOOL ResetEvent(HANDLE handle) { WinObj* o = as_obj(handle); if (!o || o->kind != WinObj::Kind::Event) return FALSE; o->signaled = false; return TRUE; }
BOOL PulseEvent(HANDLE handle) { WinObj* o = as_obj(handle); if (!o) return FALSE; o->signaled = true; return TRUE; }
DWORD WaitForSingleObject(HANDLE handle, DWORD timeout) {
    WinObj* o = as_obj(handle);
    if (!o) return WAIT_FAILED;
    const auto deadline = timeout == INFINITE ? std::chrono::steady_clock::time_point::max() : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
    while (std::chrono::steady_clock::now() < deadline) {
        if (signaled(o)) { consume_if_autoreset(o); return WAIT_OBJECT_0; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return signaled(o) ? (consume_if_autoreset(o), WAIT_OBJECT_0) : WAIT_TIMEOUT;
}
DWORD WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL wait_all, DWORD timeout) {
    std::vector<WinObj*> objs;
    for (DWORD i = 0; i < count; ++i) objs.push_back(as_obj(const_cast<void*>(handles[i])));
    const auto deadline = timeout == INFINITE ? std::chrono::steady_clock::time_point::max() : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
    auto all_signaled = [&] { for (WinObj* o : objs) if (!signaled(o)) return false; return true; };
    while (std::chrono::steady_clock::now() < deadline) {
        if (wait_all) { if (all_signaled()) { for (WinObj* o : objs) consume_if_autoreset(o); return WAIT_OBJECT_0; } }
        else for (DWORD i = 0; i < count; ++i) if (signaled(objs[i])) { consume_if_autoreset(objs[i]); return WAIT_OBJECT_0 + i; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (wait_all && all_signaled()) return WAIT_OBJECT_0;
    if (!wait_all) for (DWORD i = 0; i < count; ++i) if (signaled(objs[i])) return WAIT_OBJECT_0 + i;
    return WAIT_TIMEOUT;
}
DWORD WaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, BOOL wait_all, DWORD timeout, BOOL) {
    return WaitForMultipleObjects(count, handles, wait_all, timeout);
}
HANDLE CreateThread(LPSECURITY_ATTRIBUTES, SIZE_T stack_size, LPTHREAD_START_ROUTINE start, LPVOID param, DWORD, LPDWORD thread_id) {
    (void)stack_size;
    WinObj* o = make_obj(WinObj::Kind::Thread);
    o->th = std::thread([o, start, param] {
        DWORD result = start ? start(param) : 0;
        o->thread_exit = result;
        o->thread_done = true;
    });
    if (thread_id) *thread_id = DWORD(std::hash<std::thread::id>{}(o->th.get_id()) & 0xFFFFFFFFu);
    return reinterpret_cast<HANDLE>(o);
}
BOOL CloseHandle(HANDLE handle) {
    if (!handle || handle == INVALID_HANDLE_VALUE || handle == reinterpret_cast<HANDLE>(-1) || handle == reinterpret_cast<HANDLE>(-2)) return FALSE;
    WinObj* o = as_obj(handle);
    if (!o) return FALSE;
    switch (o->kind) {
        case WinObj::Kind::Thread:
            if (o->th.joinable()) { if (o->thread_done.load()) o->th.join(); else o->th.detach(); }
            break;
        case WinObj::Kind::File:
            if (o->fd >= 0) { ::close(o->fd); o->fd = -1; }
            break;
        case WinObj::Kind::Window: case WinObj::Kind::Control:
            return DestroyWindow(reinterpret_cast<HWND>(o)) ? TRUE : FALSE;
        default: break;
    }
    o->destroyed = true;
    return TRUE;
}
BOOL GetExitCodeThread(HANDLE handle, LPDWORD exit_code) {
    WinObj* o = as_obj(handle);
    if (!o) return FALSE;
    if (exit_code) *exit_code = o->thread_done.load() ? o->thread_exit : STILL_ACTIVE;
    return TRUE;
}
BOOL TerminateThread(HANDLE handle, DWORD) {
    WinObj* o = as_obj(handle);
    if (!o || o->kind != WinObj::Kind::Thread) return FALSE;
    if (o->th.joinable()) o->th.detach();
    o->thread_done = true;
    return TRUE;
}
// ---------- files ----------
HANDLE CreateFileW(LPCWSTR file_name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES, DWORD disposition, DWORD flags, HANDLE) {
    (void)share; (void)flags;
    const std::string path = narrow(file_name);
    int mode = 0;
    const bool want_read = (access & GENERIC_READ) != 0;
    const bool want_write = (access & GENERIC_WRITE) != 0;
    if (want_read && want_write) mode = O_RDWR;
    else if (want_write) mode = O_WRONLY;
    else mode = O_RDONLY;
    switch (disposition) {
        case CREATE_NEW: mode |= O_CREAT | O_EXCL; break;
        case CREATE_ALWAYS: mode |= O_CREAT | O_TRUNC; break;
        case OPEN_EXISTING: break;
        case OPEN_ALWAYS: mode |= O_CREAT; break;
        case TRUNCATE_EXISTING: mode |= O_TRUNC; break;
        default: break;
    }
    const int fd = ::open(path.c_str(), mode, 0644);
    if (fd < 0) { set_error(errno == ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
    WinObj* o = make_obj(WinObj::Kind::File);
    o->fd = fd;
    return reinterpret_cast<HANDLE>(o);
}
HANDLE CreateFileA(LPCSTR file_name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES attrs, DWORD disposition, DWORD flags, HANDLE templ) {
    return CreateFileW(to_wide(file_name ? file_name : "").c_str(), access, share, attrs, disposition, flags, templ);
}
BOOL ReadFile(HANDLE handle, LPVOID buffer, DWORD to_read, LPDWORD read_count, LPOVERLAPPED) {
    WinObj* o = as_obj(handle);
    if (!o || o->fd < 0) return FALSE;
    const ssize_t n = ::read(o->fd, buffer, to_read);
    if (read_count) *read_count = n > 0 ? DWORD(n) : 0;
    return n >= 0 ? TRUE : FALSE;
}
BOOL WriteFile(HANDLE handle, LPCVOID buffer, DWORD to_write, LPDWORD written, LPOVERLAPPED) {
    WinObj* o = as_obj(handle);
    if (!o || o->fd < 0) return FALSE;
    DWORD total = 0;
    while (total < to_write) {
        const ssize_t n = ::write(o->fd, static_cast<const char*>(buffer) + total, to_write - total);
        if (n <= 0) break;
        total += DWORD(n);
    }
    if (written) *written = total;
    return total == to_write ? TRUE : FALSE;
}
BOOL SetFilePointerEx(HANDLE handle, LARGE_INTEGER distance, PLARGE_INTEGER new_pointer, DWORD move_method) {
    WinObj* o = as_obj(handle);
    if (!o || o->fd < 0) return FALSE;
    const int whence = move_method == FILE_BEGIN ? SEEK_SET : move_method == FILE_CURRENT ? SEEK_CUR : SEEK_END;
    const off_t result = ::lseek(o->fd, off_t(distance.QuadPart), whence);
    if (result < 0) return FALSE;
    if (new_pointer) new_pointer->QuadPart = result;
    return TRUE;
}
DWORD SetFilePointer(HANDLE handle, LONG distance, LONG* high, DWORD move_method) {
    LARGE_INTEGER dist{}; dist.QuadPart = distance;
    LARGE_INTEGER out{};
    if (!SetFilePointerEx(handle, dist, &out, move_method)) return INVALID_SET_FILE_POINTER;
    if (high) *high = LONG(out.QuadPart >> 32);
    return DWORD(out.QuadPart);
}
BOOL GetFileSizeEx(HANDLE handle, PLARGE_INTEGER size) {
    WinObj* o = as_obj(handle);
    if (!o || o->fd < 0 || !size) return FALSE;
    struct stat st {};
    if (::fstat(o->fd, &st) != 0) return FALSE;
    size->QuadPart = st.st_size;
    return TRUE;
}
DWORD GetFileSize(HANDLE handle, LPDWORD high) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size)) return INVALID_FILE_SIZE;
    if (high) *high = DWORD(size.QuadPart >> 32);
    return DWORD(size.QuadPart);
}
BOOL DeleteFileW(LPCWSTR file_name) { return ::unlink(narrow(file_name).c_str()) == 0 ? TRUE : FALSE; }
BOOL DeleteFileA(LPCSTR file_name) { return DeleteFileW(to_wide(file_name ? file_name : "").c_str()); }
BOOL MoveFileExW(LPCWSTR existing, LPCWSTR replacement, DWORD flags) {
    const std::string from = narrow(existing), to = narrow(replacement);
    struct stat st {};
    if (::stat(to.c_str(), &st) == 0 && !(flags & MOVEFILE_REPLACE_EXISTING)) { set_error(ERROR_ALREADY_EXISTS); return FALSE; }
    if (::rename(from.c_str(), to.c_str()) != 0) { set_error(ERROR_ACCESS_DENIED); return FALSE; }
    return TRUE;
}
BOOL MoveFileExA(LPCSTR existing, LPCSTR replacement, DWORD flags) {
    return MoveFileExW(to_wide(existing ? existing : "").c_str(), to_wide(replacement ? replacement : "").c_str(), flags);
}
BOOL CopyFileW(LPCWSTR existing, LPCWSTR replacement, BOOL fail_if_exists) {
    std::ifstream in(narrow(existing), std::ios::binary);
    if (!in) return FALSE;
    struct stat st {};
    if (fail_if_exists && ::stat(narrow(replacement).c_str(), &st) == 0) return FALSE;
    std::ofstream out(narrow(replacement), std::ios::binary | std::ios::trunc);
    out << in.rdbuf();
    return out.good() ? TRUE : FALSE;
}
DWORD GetFileAttributesW(LPCWSTR file_name) {
    struct stat st {};
    if (::stat(narrow(file_name).c_str(), &st) != 0) { set_error(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES; }
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
}
extern "C" int mkstemps(char* pattern, int suffix_length); // [linux-port] glibc; mkstemp requires XXXXXX at end
UINT GetTempFileNameW(LPCWSTR path_name, LPCWSTR prefix, UINT unique, LPWSTR buffer) {
    (void)unique;
    const std::string folder = path_name && *path_name ? narrow(path_name) : std::string("/tmp");
    const std::string stem = prefix && *prefix ? narrow(prefix) : std::string("tmp");
    for (int attempt = 0; attempt < 1000; ++attempt) {
        char pattern[4096];
        std::snprintf(pattern, sizeof(pattern), "%s/%sXXXXXX.tmp", folder.c_str(), stem.c_str());
        const int fd = ::mkstemps(pattern, 4); // [linux-port] was mkstemp: ".tmp" suffix made it always fail (EINVAL)
        if (fd < 0) return 0;
        ::close(fd);
        const std::wstring result = to_wide(pattern);
        if (buffer) {
            if (result.size() > 1024) { ::unlink(pattern); return 0; } // [linux-port] caller buffer has no size param; refuse overflow
            std::memcpy(buffer, result.data(), result.size() * sizeof(wchar_t)); buffer[result.size()] = 0;
        }
        return 1;
    }
    return 0;
}
DWORD GetTempPathW(DWORD size, LPWSTR buffer) {
    const char* env_tmp = std::getenv("TMPDIR");
    const std::wstring tmp = to_wide(env_tmp && *env_tmp ? std::string(env_tmp) : std::string("/tmp")) + L"/";
    if (buffer && size) { const std::size_t n = std::min<std::size_t>(tmp.size(), size - 1); std::memcpy(buffer, tmp.data(), n * sizeof(wchar_t)); buffer[n] = 0; }
    return DWORD(tmp.size());
}
BOOL FlushFileBuffers(HANDLE) { return TRUE; }
BOOL SetEndOfFile(HANDLE handle) {
    WinObj* o = as_obj(handle);
    if (!o || o->fd < 0) return FALSE;
    return ::ftruncate(o->fd, ::lseek(o->fd, 0, SEEK_CUR)) == 0 ? TRUE : FALSE;
}
// ---------- process / library ----------
BOOL CreateProcessW(LPCWSTR application_name, LPWSTR command_line, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES,
                    BOOL inherit_handles, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION info) {
    (void)inherit_handles;
    std::string exe = application_name ? narrow(application_name) : std::string{};
    if (exe.empty()) {
        int argc = 0;
        auto** argv = CommandLineToArgvW(command_line, &argc);
        if (!argv || argc < 1) return FALSE;
        exe = narrow(argv[0]);
    }
    int argc = 0;
    auto** argv = CommandLineToArgvW(command_line, &argc);
    std::vector<std::string> args;
    for (int i = 1; argv && i < argc; ++i) args.push_back(narrow(argv[i]));
    if (argv) LocalFree(argv);
    const pid_t pid = ::fork();
    if (pid < 0) return FALSE;
    if (pid == 0) {
        std::vector<char*> cargs;
        cargs.push_back(const_cast<char*>(exe.c_str()));
        for (auto& a : args) cargs.push_back(a.data());
        cargs.push_back(nullptr);
        ::execv(exe.c_str(), cargs.data());
        ::_exit(127);
    }
    WinObj* proc = make_obj(WinObj::Kind::Process);
    proc->pid = int(pid);
    WinObj* thrd = make_obj(WinObj::Kind::Thread);
    thrd->thread_done = true;
    if (info) {
        info->hProcess = reinterpret_cast<HANDLE>(proc);
        info->hThread = reinterpret_cast<HANDLE>(thrd);
        info->dwProcessId = DWORD(pid);
        info->dwThreadId = DWORD(pid);
    }
    return TRUE;
}
BOOL CreateProcessA(LPCSTR app, LPSTR cmd, LPSECURITY_ATTRIBUTES proc_attrs, LPSECURITY_ATTRIBUTES thread_attrs,
                    BOOL inherit, DWORD flags, LPVOID env, LPCSTR dir, LPSTARTUPINFOA startup, LPPROCESS_INFORMATION info) {
    STARTUPINFOW wide_startup{};
    std::wstring wide_cmd = to_wide(cmd ? cmd : "");
    return CreateProcessW(to_wide(app ? app : "").c_str(), wide_cmd.data(), proc_attrs, thread_attrs, inherit, flags, env, to_wide(dir ? dir : "").c_str(), &wide_startup, info); // [linux-port] mutable command line
}
BOOL TerminateProcess(HANDLE handle, UINT exit_code) {
    WinObj* o = as_obj(handle);
    if (!o || o->kind != WinObj::Kind::Process || o->pid <= 0) return FALSE;
    (void)exit_code;
    return ::kill(o->pid, SIGKILL) == 0 ? TRUE : FALSE;
}
BOOL GetExitCodeProcess(HANDLE handle, LPDWORD exit_code) {
    WinObj* o = as_obj(handle);
    if (!o) return FALSE;
    if (signaled(o) && exit_code) *exit_code = o->kind == WinObj::Kind::Process && WIFEXITED(o->process_status) ? DWORD(WEXITSTATUS(o->process_status)) : 0;
    else if (exit_code) *exit_code = STILL_ACTIVE;
    return TRUE;
}
HANDLE OpenProcess(DWORD, BOOL, DWORD pid) {
    WinObj* o = make_obj(WinObj::Kind::Process);
    o->pid = int(pid);
    return reinterpret_cast<HANDLE>(o);
}
HINSTANCE ShellExecuteW(HWND, LPCWSTR verb, LPCWSTR file, LPCWSTR params, LPCWSTR directory, int show) {
    (void)verb; (void)params; (void)directory; (void)show;
    if (!file) return reinterpret_cast<HINSTANCE>(0);
    const pid_t pid = ::fork();
    if (pid == 0) {
        const std::string target = narrow(file);
        ::execlp("xdg-open", "xdg-open", target.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    return pid > 0 ? reinterpret_cast<HINSTANCE>(33) : reinterpret_cast<HINSTANCE>(0);
}
HINSTANCE ShellExecuteA(HWND hwnd, LPCSTR verb, LPCSTR file, LPCSTR params, LPCSTR directory, int show) {
    return ShellExecuteW(hwnd, to_wide(verb ? verb : "").c_str(), to_wide(file ? file : "").c_str(), to_wide(params ? params : "").c_str(), to_wide(directory ? directory : "").c_str(), show);
}
BOOL AllowSetForegroundWindow(DWORD) { return TRUE; }
HMODULE LoadLibraryExW(LPCWSTR lib_name, HANDLE, DWORD) {
    if (!lib_name) return reinterpret_cast<HMODULE>(0x400000);
    const std::string name = narrow(lib_name);
    if (name.find("d3dcompiler") != std::string::npos || name.find("binkw32") != std::string::npos) {
        set_error(ERROR_MOD_NOT_FOUND);
        return nullptr;
    }
    const char* candidates[3] = {name.c_str(), "libvlc.so.5", nullptr};
    const int count = name.find("libvlc") != std::string::npos ? 2 : 1;
    for (int i = 0; i < count; ++i) {
        void* handle = ::dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (handle) { g_dlopen_handles.insert(handle); return reinterpret_cast<HMODULE>(handle); }
    }
    set_error(ERROR_MOD_NOT_FOUND);
    return nullptr;
}
HMODULE LoadLibraryW(LPCWSTR lib_name) { return LoadLibraryExW(lib_name, nullptr, 0); }
HMODULE LoadLibraryA(LPCSTR lib_name) { return LoadLibraryExW(to_wide(lib_name ? lib_name : "").c_str(), nullptr, 0); }
FARPROC GetProcAddress(HMODULE module, LPCSTR name) {
    if (!module || !name) return nullptr;
    return reinterpret_cast<FARPROC>(::dlsym(module, name));
}
BOOL FreeLibrary(HMODULE module) {
    if (!module) return FALSE;
    if (g_dlopen_handles.erase(module)) return ::dlclose(module) == 0 ? TRUE : FALSE;
    return TRUE;
}
void FreeLibraryAndExitThread(HMODULE module, DWORD) { FreeLibrary(module); ::_exit(0); }
// ---------- memory / clipboard ----------
HGLOBAL GlobalAlloc(UINT flags, SIZE_T bytes) {
    (void)flags;
    WinObj* o = make_obj(WinObj::Kind::Global);
    o->bytes.assign(bytes, 0);
    return reinterpret_cast<HGLOBAL>(o);
}
HGLOBAL GlobalReAlloc(HGLOBAL mem, SIZE_T bytes, UINT) {
    WinObj* o = as_obj(mem);
    if (!o) return nullptr;
    o->bytes.resize(bytes);
    return mem;
}
LPVOID GlobalLock(HGLOBAL mem) {
    WinObj* o = as_obj(mem);
    if (!o) return nullptr;
    static std::uint8_t dummy = 0;
    return o->bytes.empty() ? &dummy : o->bytes.data();
}
BOOL GlobalUnlock(HGLOBAL) { return TRUE; }
HGLOBAL GlobalFree(HGLOBAL mem) { WinObj* o = as_obj(mem); if (o) o->bytes.clear(); return nullptr; }
SIZE_T GlobalSize(HGLOBAL mem) { WinObj* o = as_obj(mem); return o ? o->bytes.size() : 0; }
BOOL OpenClipboard(HWND) { return TRUE; }
BOOL CloseClipboard() { return TRUE; }
BOOL EmptyClipboard() {
    if (g_clip.data) GlobalFree(g_clip.data);
    g_clip = {};
    SDL_SetClipboardText("");
    return TRUE;
}
HANDLE SetClipboardData(UINT format, HANDLE data) {
    if (g_clip.data) GlobalFree(g_clip.data);
    g_clip.data = reinterpret_cast<HGLOBAL>(data);
    g_clip.format = format;
    if (format == CF_UNICODETEXT && data) {
        if (const wchar_t* text = static_cast<const wchar_t*>(GlobalLock(reinterpret_cast<HGLOBAL>(data))))
            SDL_SetClipboardText(to_utf8(text).c_str());
        GlobalUnlock(reinterpret_cast<HGLOBAL>(data));
    }
    return data;
}
HANDLE GetClipboardData(UINT format) {
    if (g_clip.data && g_clip.format == format) return reinterpret_cast<HANDLE>(g_clip.data);
    if (format == CF_UNICODETEXT) {
        const char* text = SDL_GetClipboardText();
        if (text && *text) {
            const std::wstring wide_text = to_wide(text);
            HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (wide_text.size() + 1) * sizeof(wchar_t));
            if (mem) {
                auto* dst = static_cast<wchar_t*>(GlobalLock(mem));
                std::memcpy(dst, wide_text.data(), (wide_text.size() + 1) * sizeof(wchar_t));
                GlobalUnlock(mem);
                SDL_free(const_cast<char*>(text));
                return reinterpret_cast<HANDLE>(mem);
            }
        }
        if (text) SDL_free(const_cast<char*>(text));
    }
    return nullptr;
}
BOOL IsClipboardFormatAvailable(UINT format) { return GetClipboardData(format) ? TRUE : FALSE; }
UINT RegisterClipboardFormatW(LPCWSTR) { return 0xC000; }
UINT GetClipboardSequenceNumber() { return 0; }
UINT DragQueryFileW(HDROP drop, UINT index, LPWSTR buffer, UINT size) {
    WinObj* o = as_obj(reinterpret_cast<void*>(drop));
    if (!o || (o->kind != WinObj::Kind::RawInput && o->kind != WinObj::Kind::Window)) return 0;
    if (index == 0xFFFFFFFF) return int(o->dropped.size());
    if (index >= o->dropped.size()) return 0;
    const std::wstring& path = o->dropped[index];
    if (buffer && size) {
        const std::size_t n = std::min<std::size_t>(path.size(), size - 1);
        std::memcpy(buffer, path.data(), n * sizeof(wchar_t));
        buffer[n] = 0;
        return int(n);
    }
    return int(path.size());
}
UINT DragQueryFileA(HDROP drop, UINT index, LPSTR buffer, UINT size) {
    wchar_t tmp[4096]{};
    const int n = DragQueryFileW(drop, index, tmp, 4096);
    if (buffer && size) {
        const std::string utf8_path = to_utf8(tmp);
        const std::size_t copy = std::min<std::size_t>(utf8_path.size(), size - 1);
        std::memcpy(buffer, utf8_path.data(), copy);
        buffer[copy] = 0;
    }
    return UINT(n);
}
void DragAcceptFiles(HWND, BOOL) {}
void DragFinish(HDROP) {}
// ---------- dialogs / menus ----------
int MessageBoxW(HWND, LPCWSTR text, LPCWSTR caption, UINT) {
    std::fprintf(stderr, "[USMProject] %s: %s\n", to_utf8(caption ? caption : L"").c_str(), to_utf8(text ? text : L"").c_str());
    std::fflush(stderr);
    return IDOK;
}
int MessageBoxA(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type) {
    return MessageBoxW(hwnd, to_wide(text ? text : "").c_str(), to_wide(caption ? caption : "").c_str(), type);
}
BOOL GetOpenFileNameW(LPOPENFILENAMEW) {
    std::fprintf(stderr, "[linux-port] file-open dialog unavailable (cancelled)\n");
    set_error(ERROR_CANCELLED);
    return FALSE;
}
BOOL GetSaveFileNameW(LPOPENFILENAMEW) {
    std::fprintf(stderr, "[linux-port] file-save dialog unavailable (cancelled)\n");
    set_error(ERROR_CANCELLED);
    return FALSE;
}
BOOL GetOpenFileNameA(LPOPENFILENAMEA) { std::fprintf(stderr, "[linux-port] file-open dialog unavailable (cancelled)\n"); return FALSE; }
BOOL GetSaveFileNameA(LPOPENFILENAMEA) { std::fprintf(stderr, "[linux-port] file-save dialog unavailable (cancelled)\n"); return FALSE; }
BOOL ChooseFontW(LPCHOOSEFONTW) { return FALSE; }
INT_PTR DialogBoxParamW(HINSTANCE, LPCWSTR, HWND, DLGPROC, LPARAM) { return -1; }
HWND CreateDialogParamW(HINSTANCE, LPCWSTR, HWND, DLGPROC, LPARAM) { return nullptr; }
BOOL EndDialog(HWND, INT_PTR) { return TRUE; }
BOOL InitCommonControlsEx(const INITCOMMONCONTROLSEX*) { return TRUE; }
void InitCommonControls() {} // [linux-port] header declares void
HMENU CreateMenu() { WinObj* o = make_obj(WinObj::Kind::Menu); return reinterpret_cast<HMENU>(o); }
HMENU CreatePopupMenu() { return CreateMenu(); }
BOOL DestroyMenu(HMENU menu) { WinObj* o = as_obj(menu); if (o) o->destroyed = true; return TRUE; }
BOOL AppendMenuW(HMENU, UINT, UINT_PTR, LPCWSTR) { return TRUE; }
BOOL InsertMenuW(HMENU, UINT, UINT, UINT_PTR, LPCWSTR) { return TRUE; }
UINT CheckMenuItem(HMENU menu, UINT item, UINT flags) {
    WinObj* o = as_obj(menu);
    if (!o) return 0;
    const bool was = o->menu_checks[item];
    o->menu_checks[item] = (flags & MF_CHECKED) != 0;
    return was ? MF_CHECKED : MF_UNCHECKED;
}
BOOL EnableMenuItem(HMENU menu, UINT item, UINT flags) { // [linux-port] header declares WINBOOL
    WinObj* o = as_obj(menu);
    if (!o) return 0;
    const bool was = o->menu_enabled[item];
    o->menu_enabled[item] = (flags & MF_GRAYED) == 0;
    return was ? MF_ENABLED : (MF_GRAYED | MF_DISABLED);
}
HMENU GetSubMenu(HMENU menu, int pos) {
    WinObj* o = as_obj(menu);
    if (!o) return nullptr;
    auto it = o->submenus.find(pos);
    if (it == o->submenus.end()) it = o->submenus.emplace(pos, reinterpret_cast<HWND>(CreateMenu())).first; // [linux-port] HMENU stored as HWND in WinObj
    return reinterpret_cast<HMENU>(it->second);
}
BOOL TrackMenuPopup(HMENU, UINT, int, int, int, HWND, const RECT*) { return FALSE; }
BOOL SetMenuItemInfoW(HMENU, UINT, BOOL, const MENUITEMINFOW*) { return TRUE; }
BOOL GetMenuItemInfoW(HMENU, UINT, BOOL, LPMENUITEMINFOW) { return FALSE; }
BOOL DrawMenuBar(HWND) { return TRUE; }
// ---------- time / misc ----------
void GetLocalTime(LPSYSTEMTIME systime) {
    if (!systime) return;
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    systime->wYear = WORD(tm.tm_year + 1900);
    systime->wMonth = WORD(tm.tm_mon + 1);
    systime->wDayOfWeek = WORD(tm.tm_wday);
    systime->wDay = WORD(tm.tm_mday);
    systime->wHour = WORD(tm.tm_hour);
    systime->wMinute = WORD(tm.tm_min);
    systime->wSecond = WORD(tm.tm_sec);
    systime->wMilliseconds = 0;
}
void GetSystemTime(LPSYSTEMTIME systime) { GetLocalTime(systime); }

// [linux-port] Diagnostics APIs upstream session_report.h now uses. The
// exception filter is stored but never invoked (Linux faults go to the
// signal handler); the rest report real machine values best-effort.
LPTOP_LEVEL_EXCEPTION_FILTER SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter) {
    static LPTOP_LEVEL_EXCEPTION_FILTER previous = nullptr;
    const auto old = previous;
    previous = filter;
    return old;
}
SIZE_T VirtualQuery(LPCVOID, PMEMORY_BASIC_INFORMATION buffer, SIZE_T length) {
    if (!buffer || length < sizeof(MEMORY_BASIC_INFORMATION)) return 0;
    std::memset(buffer,0,sizeof(MEMORY_BASIC_INFORMATION)); // Type 0: fault() reports only the code
    return sizeof(MEMORY_BASIC_INFORMATION);
}
extern "C" WINBOOL K32GetProcessMemoryInfo(HANDLE, PPROCESS_MEMORY_COUNTERS counters, DWORD cb) { // [linux-port] // [linux-port] psapi shim for performance_hud.h
    if (!counters || cb < sizeof(PROCESS_MEMORY_COUNTERS)) return FALSE;
    std::memset(counters,0,sizeof(PROCESS_MEMORY_COUNTERS));
    counters->cb = sizeof(PROCESS_MEMORY_COUNTERS);
    if (FILE* f = std::fopen("/proc/self/status","r")) {
        char line[256];
        while (std::fgets(line,sizeof(line),f)) {
            unsigned long kb = 0;
            if (std::sscanf(line,"VmRSS: %lu kB",&kb) == 1) counters->WorkingSetSize = SIZE_T{kb}<<10;
            else if (std::sscanf(line,"VmHWM: %lu kB",&kb) == 1) counters->PeakWorkingSetSize = SIZE_T{kb}<<10;
        }
        std::fclose(f);
    }
    if (!counters->WorkingSetSize) {
        struct sysinfo info{};
        if (::sysinfo(&info) == 0) counters->WorkingSetSize = SIZE_T{info.freeram} * info.mem_unit;
    }
    return TRUE;
}
WINBOOL GlobalMemoryStatusEx(LPMEMORYSTATUSEX memory) {
    if (!memory || memory->dwLength < sizeof(MEMORYSTATUSEX)) return FALSE;
    struct sysinfo info{};
    if (::sysinfo(&info) != 0) return FALSE;
    const auto bytes = [](unsigned long v) { return DWORDLONG{v}; };
    memory->dwMemoryLoad = 0;
    memory->ullTotalPhys = bytes(info.totalram) * info.mem_unit;
    memory->ullAvailPhys = bytes(info.freeram) * info.mem_unit;
    memory->ullTotalPageFile = memory->ullTotalPhys + bytes(info.totalswap) * info.mem_unit;
    memory->ullAvailPageFile = memory->ullAvailPhys + bytes(info.freeswap) * info.mem_unit;
    memory->ullTotalVirtual = memory->ullTotalPhys;
    memory->ullAvailVirtual = memory->ullAvailPhys;
    memory->ullAvailExtendedVirtual = 0;
    return TRUE;
}
void GetSystemInfo(LPSYSTEM_INFO info) {
    if (!info) return;
    std::memset(info,0,sizeof(*info));
    info->wProcessorArchitecture = 9; // PROCESSOR_ARCHITECTURE_AMD64
    info->dwPageSize = 4096;
    info->dwAllocationGranularity = 65536;
    const long processors = ::sysconf(_SC_NPROCESSORS_ONLN);
    info->dwNumberOfProcessors = static_cast<DWORD>(processors > 0 ? processors : 1);
}
void GetNativeSystemInfo(LPSYSTEM_INFO info) { GetSystemInfo(info); }

DWORD GetActiveProcessorCount(WORD) { // [linux-port] ALL_PROCESSOR_GROUPS collapses to online CPUs
    const long processors = ::sysconf(_SC_NPROCESSORS_ONLN);
    return static_cast<DWORD>(processors > 0 ? processors : 1);
}
DWORD timeGetTime() { return DWORD(GetTickCount64() & 0xFFFFFFFFu); }
MMRESULT timeKillEvent(UINT) { return TIMERR_NOERROR; }
BOOL GetComputerNameW(LPWSTR buffer, LPDWORD size) {
    const std::wstring name = L"linux";
    if (buffer && size && *size > name.size()) { std::memcpy(buffer, name.data(), (name.size() + 1) * sizeof(wchar_t)); }
    if (size) *size = DWORD(name.size() + 1);
    return TRUE;
}
BOOL GetUserNameW(LPWSTR buffer, LPDWORD size) {
    const char* user = std::getenv("USER");
    const std::wstring name = to_wide(user ? user : "user");
    if (buffer && size && *size > name.size()) std::memcpy(buffer, name.data(), (name.size() + 1) * sizeof(wchar_t));
    if (size) *size = DWORD(name.size() + 1);
    return TRUE;
}
UINT GetWindowsDirectoryW(LPWSTR buffer, UINT size) {
    const std::wstring path = L"/usr/lib/usmproject-windows";
    if (buffer && size) { const std::size_t n = std::min<std::size_t>(path.size(), size - 1); std::memcpy(buffer, path.data(), n * sizeof(wchar_t)); buffer[n] = 0; return UINT(n); }
    return UINT(path.size());
}
UINT GetSystemDirectoryW(LPWSTR buffer, UINT size) { return GetWindowsDirectoryW(buffer, size); }
BOOL GetDiskFreeSpaceExW(LPCWSTR, PULARGE_INTEGER total, PULARGE_INTEGER free_bytes, PULARGE_INTEGER total_free) {
    auto fill = [](PULARGE_INTEGER p) { if (p) p->QuadPart = 0; };
    fill(total); fill(free_bytes); fill(total_free);
    return TRUE;
}
LRESULT SendDlgItemMessageW(HWND dialog, int id, UINT msg, WPARAM wparam, LPARAM lparam) {
    WinObj* o = as_window(dialog);
    if (o) for (HWND child : o->children) { WinObj* c = as_window(child); if (c && c->id == id) return SendMessageW(child, msg, wparam, lparam); }
    return 0;
}
BOOL SetDlgItemTextW(HWND dialog, int id, LPCWSTR text) { return SendDlgItemMessageW(dialog, id, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text)) ? TRUE : FALSE; }
UINT GetDlgItemTextW(HWND dialog, int id, LPWSTR buffer, int count) { return UINT(SendDlgItemMessageW(dialog, id, WM_GETTEXT, WPARAM(count), reinterpret_cast<LPARAM>(buffer))); }
HWND GetDlgItem(HWND dialog, int id) {
    WinObj* o = as_window(dialog);
    if (o) for (HWND child : o->children) { WinObj* c = as_window(child); if (c && c->id == id) return child; }
    return nullptr;
}
BOOL CheckDlgButton(HWND dialog, int id, UINT check) { return SendDlgItemMessageW(dialog, id, BM_SETCHECK, check, 0), TRUE; }
UINT IsDlgButtonChecked(HWND dialog, int id) { return UINT(SendDlgItemMessageW(dialog, id, BM_GETCHECK, 0, 0)); }
// ---------- COM stubs ----------
HRESULT CoInitializeEx(LPVOID, DWORD) { return S_OK; }
HRESULT CoInitialize(LPVOID) { return S_OK; }
void CoUninitialize() {}
HRESULT OleInitialize(LPVOID) { return S_OK; }
void OleUninitialize() {}
HRESULT CoCreateInstance(const CLSID&, LPUNKNOWN, DWORD, const IID&, LPVOID* out) {
    if (out) *out = nullptr;
    set_error(ERROR_INVALID_DATA);
    return E_NOINTERFACE;
}
IDirect3D9* Direct3DCreate9(UINT) { return nullptr; }
// ---------- XInput over SDL_GameController ----------
DWORD XInputGetState(DWORD index, XINPUT_STATE* state) {
    ensure_sdl();
    SDL_PumpEvents();
    if (!state || index >= 4) return ERROR_DEVICE_NOT_REPORTED;
    static SDL_GameController* controllers[4] = {nullptr, nullptr, nullptr, nullptr};
    if (!controllers[index]) {
        if (index >= DWORD(SDL_NumJoysticks())) return ERROR_DEVICE_NOT_REPORTED;
        controllers[index] = SDL_GameControllerOpen(int(index));
    }
    SDL_GameController* pad = controllers[index];
    if (!pad) return ERROR_DEVICE_NOT_REPORTED;
    auto axis = [&](SDL_GameControllerAxis axis_) {
        int v = SDL_GameControllerGetAxis(pad, axis_);
        v = std::max(-32768, std::min(32767, v));
        return short(v);
    };
    WORD buttons = 0;
    auto pressed = [&](SDL_GameControllerButton b) { return SDL_GameControllerGetButton(pad, b) != 0; };
    if (pressed(SDL_CONTROLLER_BUTTON_DPAD_UP)) buttons |= XINPUT_GAMEPAD_DPAD_UP;
    if (pressed(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) buttons |= XINPUT_GAMEPAD_DPAD_DOWN;
    if (pressed(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) buttons |= XINPUT_GAMEPAD_DPAD_LEFT;
    if (pressed(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) buttons |= XINPUT_GAMEPAD_DPAD_RIGHT;
    if (pressed(SDL_CONTROLLER_BUTTON_START)) buttons |= XINPUT_GAMEPAD_START;
    if (pressed(SDL_CONTROLLER_BUTTON_BACK)) buttons |= XINPUT_GAMEPAD_BACK;
    if (pressed(SDL_CONTROLLER_BUTTON_LEFTSTICK)) buttons |= XINPUT_GAMEPAD_LEFT_THUMB;
    if (pressed(SDL_CONTROLLER_BUTTON_RIGHTSTICK)) buttons |= XINPUT_GAMEPAD_RIGHT_THUMB;
    if (pressed(SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) buttons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
    if (pressed(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) buttons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
    if (pressed(SDL_CONTROLLER_BUTTON_A)) buttons |= XINPUT_GAMEPAD_A;
    if (pressed(SDL_CONTROLLER_BUTTON_B)) buttons |= XINPUT_GAMEPAD_B;
    if (pressed(SDL_CONTROLLER_BUTTON_X)) buttons |= XINPUT_GAMEPAD_X;
    if (pressed(SDL_CONTROLLER_BUTTON_Y)) buttons |= XINPUT_GAMEPAD_Y;
    static DWORD packets[4] = {0, 0, 0, 0};
    static WORD last_buttons[4] = {0, 0, 0, 0};
    const short lx = axis(SDL_CONTROLLER_AXIS_LEFTX), ly = short(-axis(SDL_CONTROLLER_AXIS_LEFTY));
    const short rx = axis(SDL_CONTROLLER_AXIS_RIGHTX), ry = short(-axis(SDL_CONTROLLER_AXIS_RIGHTY));
    if (buttons != last_buttons[index]) { last_buttons[index] = buttons; ++packets[index]; }
    state->dwPacketNumber = packets[index];
    state->Gamepad.wButtons = buttons;
    state->Gamepad.bLeftTrigger = BYTE(std::max(0, int(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT))) / 257);
    state->Gamepad.bRightTrigger = BYTE(std::max(0, int(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT))) / 257);
    state->Gamepad.sThumbLX = lx;
    state->Gamepad.sThumbLY = ly;
    state->Gamepad.sThumbRX = rx;
    state->Gamepad.sThumbRY = ry;
    return ERROR_SUCCESS;
}
DWORD XInputSetState(DWORD index, XINPUT_VIBRATION* vibration) {
    ensure_sdl();
    SDL_PumpEvents();
    if (index >= 4 || index >= DWORD(SDL_NumJoysticks())) return ERROR_DEVICE_NOT_REPORTED;
    static SDL_GameController* controllers[4] = {nullptr, nullptr, nullptr, nullptr};
    if (!controllers[index]) controllers[index] = SDL_GameControllerOpen(int(index));
    if (!controllers[index]) return ERROR_DEVICE_NOT_REPORTED;
    const Uint16 large = vibration ? Uint16(vibration->wLeftMotorSpeed / 257) * 255 : 0;
    const Uint16 small = vibration ? Uint16(vibration->wRightMotorSpeed / 257) * 255 : 0;
    return SDL_GameControllerRumble(controllers[index], large, small, 0) == 0 ? ERROR_SUCCESS : ERROR_DEVICE_NOT_REPORTED;
}
DWORD XInputGetCapabilities(DWORD index, DWORD flags, XINPUT_CAPABILITIES* caps) {
    (void)flags;
    if (!caps) return ERROR_DEVICE_NOT_REPORTED;
    XINPUT_STATE state{};
    const DWORD result = XInputGetState(index, &state);
    if (result != ERROR_SUCCESS) return result;
    std::memset(caps, 0, sizeof(*caps));
    caps->Type = XINPUT_DEVTYPE_GAMEPAD;
    caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->Gamepad.wButtons = 0xFFFF;
    caps->Gamepad.bLeftTrigger = 255;
    caps->Gamepad.bRightTrigger = 255;
    caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = 0;
    caps->Vibration.wLeftMotorSpeed = caps->Vibration.wRightMotorSpeed = 0xFFFF;
    return ERROR_SUCCESS;
}
void XInputEnable(BOOL) {}
DWORD XInputGetBatteryInformation(DWORD, BYTE, XINPUT_BATTERY_INFORMATION* info) {
    if (!info) return ERROR_DEVICE_NOT_REPORTED;
    info->BatteryType = BATTERY_TYPE_DISCONNECTED;
    info->BatteryLevel = 0;
    return ERROR_SUCCESS;
}
DWORD XInputGetAudioDeviceIds(DWORD, LPWSTR, UINT*, LPWSTR, UINT*) { return ERROR_DEVICE_NOT_REPORTED; }

}  // extern "C"

SDL_Window* usmp_sdl_window(HWND hwnd) { // [linux-port]
    WinObj* o = as_obj(hwnd);
    return o && o->kind == WinObj::Kind::Window ? o->sdl : nullptr;
}

// ---------- [linux-port] link-gap fillers (second pass) ----------
extern "C" {
BOOL EnableWindow(HWND hwnd, BOOL enable) {
    WinObj* o = as_window(hwnd);
    if (!o) return FALSE;
    const bool was_enabled = o->visible;  // shim has no separate enabled bit; visible is the closest state
    (void)enable;
    return was_enabled ? TRUE : FALSE;
}
BOOL IsWindowVisible(HWND hwnd) { WinObj* o = as_window(hwnd); return o && o->visible ? TRUE : FALSE; }
LONG GetWindowLongW(HWND hwnd, int index) { return LONG(GetWindowLongPtrW(hwnd, index)); }
LONG SetWindowLongW(HWND hwnd, int index, LONG value) { return LONG(SetWindowLongPtrW(hwnd, index, value)); }
int MapWindowPoints(HWND from, HWND to, LPPOINT points, UINT count) {
    (void)to;
    WinObj* o = from ? as_window(from) : nullptr;
    int ox = 0, oy = 0;
    if (o && o->sdl) SDL_GetWindowPosition(o->sdl, &ox, &oy);
    for (UINT i = 0; i < count; ++i) { points[i].x += ox; points[i].y += oy; }
    return 0;
}
BOOL MapDialogRect(HWND, LPRECT) { return TRUE; }
BOOL SetEnvironmentVariableW(LPCWSTR name, LPCWSTR value) {
    if (!name || !*name) return FALSE;
    const std::string key = narrow(name);
    if (!value) return ::unsetenv(key.c_str()) == 0 ? TRUE : FALSE; // [linux-port] null deletes (Win32 semantics)
    return ::setenv(key.c_str(), narrow(value).c_str(), 1) == 0 ? TRUE : FALSE;
}
BOOL SetEnvironmentVariableA(LPCSTR name, LPCSTR value) {
    if (!name || !*name) return FALSE;
    if (!value) return ::unsetenv(name) == 0 ? TRUE : FALSE;
    return ::setenv(name, value, 1) == 0 ? TRUE : FALSE;
}
DWORD GetEnvironmentVariableW(LPCWSTR name, LPWSTR buffer, DWORD size) {
    const char* value = name ? lookup_env(narrow(name)) : nullptr; // [linux-port] LOCALAPPDATA etc. synthesised
    if (!value) { set_error(ERROR_ENVVAR_NOT_FOUND); return 0; }
    const std::wstring wide_value = to_wide(value);
    if (buffer && size) {
        const std::size_t n = std::min<std::size_t>(wide_value.size(), size - 1);
        std::memcpy(buffer, wide_value.data(), n * sizeof(wchar_t));
        buffer[n] = 0;
        return DWORD(n);
    }
    return DWORD(wide_value.size());
}
BOOL EnumDisplaySettingsW(LPCWSTR, DWORD mode_num, LPDEVMODEW devmode) {
    if (!devmode || mode_num != 0) return FALSE;
    ensure_sdl();
    devmode->dmSize = sizeof(DEVMODEW);
    devmode->dmDriverExtra = 0;
    SDL_DisplayMode mode{};
    if (SDL_GetCurrentDisplayMode(0, &mode) == 0) {
        devmode->dmPelsWidth = DWORD(mode.w);
        devmode->dmPelsHeight = DWORD(mode.h);
        devmode->dmDisplayFrequency = DWORD(mode.refresh_rate);
        devmode->dmBitsPerPel = DWORD(SDL_BITSPERPIXEL(mode.format));
    }
    return TRUE;
}
DWORD GetFinalPathNameByHandleW(HANDLE handle, LPWSTR buffer, DWORD size, DWORD) {
    // [linux-port] Was: /proc/self/exe regardless of handle, which made every
    // directory resolve into the repository and broke --capture entirely.
    WinObj* o = as_obj(handle);
    if (!o || o->fd < 0) return 0;
    char link[64];
    std::snprintf(link,sizeof(link),"/proc/self/fd/%d",o->fd);
    char path[4096]{};
    const ssize_t n = ::readlink(link, path, sizeof(path) - 1);
    if (n < 0) return 0;
    std::string real(path, std::size_t(n));
    const std::string deleted = " (deleted)";
    if (real.size() > deleted.size() && real.compare(real.size()-deleted.size(),deleted.size(),deleted) == 0)
        real.resize(real.size()-deleted.size());
    std::wstring wide_path = to_wide(real);
    if (buffer && size) {
        const std::size_t copy = std::min<std::size_t>(wide_path.size(), size - 1);
        std::memcpy(buffer, wide_path.data(), copy * sizeof(wchar_t));
        buffer[copy] = 0;
    }
    return DWORD(wide_path.size());
}
BOOL GetProcessHandleCount(HANDLE, PDWORD count) { if (count) *count = 0; return TRUE; }
BOOL GetThreadTimes(HANDLE, LPFILETIME creation, LPFILETIME exit_time, LPFILETIME kernel, LPFILETIME user) {
    auto zero = [](LPFILETIME ft) { if (ft) { ft->dwLowDateTime = 0; ft->dwHighDateTime = 0; } };
    zero(creation); zero(exit_time); zero(kernel); zero(user);
    return TRUE;
}
BOOL GetProcessTimes(HANDLE, LPFILETIME creation, LPFILETIME exit_time, LPFILETIME kernel, LPFILETIME user) {
    return GetThreadTimes(nullptr, creation, exit_time, kernel, user);
}
int GetThreadPriority(HANDLE) { return THREAD_PRIORITY_NORMAL; }
BOOL SetThreadPriority(HANDLE, int) { return TRUE; }
BOOL QueryThreadCycleTime(HANDLE, PULONG64 cycles) { if (cycles) *cycles = 0; return TRUE; }
MMRESULT timeBeginPeriod(UINT) { return TIMERR_NOERROR; }
MMRESULT timeEndPeriod(UINT) { return TIMERR_NOERROR; }
// [linux-port] Real threadpool work (round 14): one thread per submitted
// item. The stub returning nullptr forced every background job (city
// districts, scenery shells, actor packs) synchronous on the render
// thread: 40-230 ms decodes inside frames. Callbacks are CPU decode
// jobs by design (they already ran on workers on Windows); none may
// call GL. TrySubmitThreadpoolCallback stays FALSE below on purpose:
// its callers dispose GL-owning objects and fall back to inline
// deletion on the render thread, which is the only thread that may
// delete GL names.
namespace {
struct TpWorkImpl {
    PTP_WORK_CALLBACK callback = nullptr;
    PVOID context = nullptr;
    std::thread thread;
    std::mutex mutex;
    bool submitted = false;
};
} // namespace

PTP_WORK CreateThreadpoolWork(PTP_WORK_CALLBACK function, PVOID context, PTP_CALLBACK_ENVIRON) {
    try {
        auto* impl = new TpWorkImpl();
        impl->callback = function;
        impl->context = context;
        return reinterpret_cast<PTP_WORK>(impl);
    } catch (...) {
        return nullptr; // callers fall back to a synchronous run
    }
}
VOID SubmitThreadpoolWork(PTP_WORK work_) {
    if (!work_) return;
    auto* impl = reinterpret_cast<TpWorkImpl*>(work_);
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (impl->submitted) return;
        impl->submitted = true;
    }
    try {
        impl->thread = std::thread([impl, work_] { impl->callback(nullptr, impl->context, work_); });
    } catch (...) {
        impl->callback(nullptr, impl->context, work_); // run inline rather than never
    }
}
VOID WaitForThreadpoolWorkCallbacks(PTP_WORK work_, BOOL) {
    if (!work_) return;
    auto* impl = reinterpret_cast<TpWorkImpl*>(work_);
    if (impl->thread.joinable()) impl->thread.join();
}
VOID CloseThreadpoolWork(PTP_WORK work_) {
    if (!work_) return;
    auto* impl = reinterpret_cast<TpWorkImpl*>(work_);
    if (impl->thread.joinable()) impl->thread.join();
    delete impl;
}
BOOL TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON) { return FALSE; } // [linux-port] no-op stub
BOOL UnmapViewOfFile(LPCVOID) { return TRUE; }
int MultiByteToWideChar(UINT code_page, DWORD flags, LPCCH multi_byte, int multi_byte_count, LPWSTR wide_char, int wide_char_count) {
    (void)code_page; (void)flags;
    if (!multi_byte) return 0;
    const int input = multi_byte_count < 0 ? int(std::strlen(multi_byte)) : multi_byte_count;
    const std::size_t available = static_cast<std::size_t>(input);
    if (!wide_char || wide_char_count == 0) {
        std::size_t total = 0;
        for (std::size_t i = 0, next = 0; i < available;) {
            const auto c = static_cast<unsigned char>(multi_byte[i]);
            std::size_t n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            next = i + n;
            if (next > available) break;
            ++total; i = next;
        }
        return int(total);
    }
    std::wstring converted;
    for (std::size_t i = 0; i < available;) {
        const auto c = static_cast<unsigned char>(multi_byte[i]);
        std::uint32_t cp = c;
        std::size_t n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        if (i + n > available) break;
        for (std::size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(multi_byte[i + k]) & 63);
        converted += wchar_t(cp);
        i += n;
    }
    const std::size_t copy = std::min<std::size_t>(converted.size(), std::size_t(wide_char_count));
    std::memcpy(wide_char, converted.data(), copy * sizeof(wchar_t));
    return int(copy);
}
int WideCharToMultiByte(UINT, DWORD, LPCWCH wide, int wide_count, LPSTR multi_byte, int multi_byte_count, LPCCH, BOOL*) {
    if (!wide) return 0;
    const int input = wide_count < 0 ? int(std::wcslen(wide)) : wide_count;
    std::string utf8_text;
    for (int i = 0; i < input; ++i) {
        std::uint32_t cp = static_cast<std::uint32_t>(wide[i]);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < input && wide[i + 1] >= 0xDC00 && wide[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (std::uint32_t{wide[i + 1]} - 0xDC00);
            ++i;
        }
        if (cp < 0x80) utf8_text += char(cp);
        else if (cp < 0x800) { utf8_text += char(0xC0 | (cp >> 6)); utf8_text += char(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { utf8_text += char(0xE0 | (cp >> 12)); utf8_text += char(0x80 | ((cp >> 6) & 63)); utf8_text += char(0x80 | (cp & 63)); }
        else { utf8_text += char(0xF0 | (cp >> 18)); utf8_text += char(0x80 | ((cp >> 12) & 63)); utf8_text += char(0x80 | ((cp >> 6) & 63)); utf8_text += char(0x80 | (cp & 63)); }
    }
    if (!multi_byte || multi_byte_count == 0) return int(utf8_text.size());
    const std::size_t copy = std::min<std::size_t>(utf8_text.size(), std::size_t(multi_byte_count));
    std::memcpy(multi_byte, utf8_text.data(), copy);
    return int(copy);
}
BOOL TrackPopupMenu(HMENU, UINT, int, int, int, HWND, const RECT*) { return FALSE; }
BOOL TrackPopupMenuEx(HMENU, UINT, int, int, HWND, LPTPMPARAMS) { return FALSE; } // [linux-port] no popup menus
BOOL CheckMenuRadioItem(HMENU, UINT, UINT, UINT, UINT) { return FALSE; }
INT_PTR DialogBoxIndirectParamW(HINSTANCE, LPCDLGTEMPLATEW, HWND, DLGPROC, LPARAM) { return -1; }
}  // extern "C"
