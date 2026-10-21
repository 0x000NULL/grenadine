// Live host input for pad port 0 (M4.1, DECISIONS #54; key map: docs/pad-script.md). Windows only:
// XInput controller 0 merged with the keyboard. Installed by the runtime only when there is no
// --pad-script and no --deterministic, because it reads the host and so breaks reproducibility.
// The keyboard is read only while this process has the focus (keyboard_has_focus, ps2/iop/pad.h;
// DECISIONS #68): GetAsyncKeyState is global, and reading it unconditionally captured whatever the
// user typed into other windows. XInput is per device and stays as it is.
// Elsewhere enable_live_input() is a no-op: the Linux binary has no window and no input device.
#include "ps2/iop/pad.h"

#ifdef _WIN32
#include <cstdio>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>
#endif

namespace ps2::iop::pad {

#ifdef _WIN32
namespace {

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

struct Live {
    XInputGetStateFn get_state = nullptr;
    u64 retry_at = 0;  // field of the next XInput poll after "not connected" (polling a missing pad is slow)
};
Live g_live;

/// Loads XInputGetState from the newest XInput DLL present in System32; none = keyboard only.
void load_xinput() {
    static const wchar_t* const kDlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
    for (const wchar_t* name : kDlls) {
        HMODULE dll = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) continue;
        const FARPROC proc = GetProcAddress(dll, "XInputGetState");
        if (proc) {
            std::memcpy(&g_live.get_state, &proc, sizeof g_live.get_state);
            return;
        }
        FreeLibrary(dll);
    }
}

bool g_keys_on = false;  // keyboard_has_focus for the current field (live_source)

bool key(int vk) { return g_keys_on && (GetAsyncKeyState(vk) & 0x8000) != 0; }

std::uintptr_t handle(HWND h) { return reinterpret_cast<std::uintptr_t>(h); }

/// The foreground window and this process's console window, once per field.
FocusView focus_view() {
    FocusView v;
    const HWND fg = GetForegroundWindow();
    const HWND con = GetConsoleWindow();
    v.foreground = handle(fg);
    v.console = handle(con);
    if (fg) {
        v.foreground_root = handle(GetAncestor(fg, GA_ROOTOWNER));
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        v.foreground_is_this_process = pid == GetCurrentProcessId();
    }
    if (con) v.console_root = handle(GetAncestor(con, GA_ROOTOWNER));
    return v;
}

/// XInput thumb value (-32768..32767, +y = up) -> DualShock axis (0 = left/up, 0x80 centre).
u8 axis(SHORT v, bool invert) {
    int a = (static_cast<int>(v) + 32768) >> 8;  // 0..255
    if (invert) a = 255 - a;
    return static_cast<u8>(a);
}

void thumb(SHORT x, SHORT y, int deadzone, u8& ox, u8& oy) {
    const long long m2 = static_cast<long long>(x) * x + static_cast<long long>(y) * y;
    if (m2 < static_cast<long long>(deadzone) * deadzone) return;  // stays centred
    ox = axis(x, false);
    oy = axis(y, true);
}

/// A stick from four keys: full deflection while held, else unchanged.
void key_stick(int left, int right, int up, int down, u8& ox, u8& oy) {
    if (key(left) != key(right)) ox = key(left) ? 0x00 : 0xFF;
    if (key(up) != key(down)) oy = key(up) ? 0x00 : 0xFF;
}

PortState live_source(int port, u64 frame, void*) {
    PortState s;
    if (port != 0) return s;
    // XInput controller 0.
    if (g_live.get_state && frame >= g_live.retry_at) {
        XINPUT_STATE xs;
        std::memset(&xs, 0, sizeof xs);
        if (g_live.get_state(0, &xs) == ERROR_SUCCESS) {
            const XINPUT_GAMEPAD& g = xs.Gamepad;
            static constexpr struct {
                WORD x;
                u16 ps2;
            } kMap[] = {
                {XINPUT_GAMEPAD_DPAD_UP, kUp},       {XINPUT_GAMEPAD_DPAD_DOWN, kDown},
                {XINPUT_GAMEPAD_DPAD_LEFT, kLeft},   {XINPUT_GAMEPAD_DPAD_RIGHT, kRight},
                {XINPUT_GAMEPAD_START, kStart},      {XINPUT_GAMEPAD_BACK, kSelect},
                {XINPUT_GAMEPAD_LEFT_THUMB, kL3},    {XINPUT_GAMEPAD_RIGHT_THUMB, kR3},
                {XINPUT_GAMEPAD_LEFT_SHOULDER, kL1}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, kR1},
                {XINPUT_GAMEPAD_A, kCross},          {XINPUT_GAMEPAD_B, kCircle},
                {XINPUT_GAMEPAD_X, kSquare},         {XINPUT_GAMEPAD_Y, kTriangle},
            };
            for (const auto& m : kMap)
                if (g.wButtons & m.x) s.buttons = static_cast<u16>(s.buttons | m.ps2);
            if (g.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD) s.buttons = static_cast<u16>(s.buttons | kL2);
            if (g.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD) s.buttons = static_cast<u16>(s.buttons | kR2);
            thumb(g.sThumbLX, g.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, s.lx, s.ly);
            thumb(g.sThumbRX, g.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE, s.rx, s.ry);
        } else {
            g_live.retry_at = frame + 60;  // about once a second while no controller is connected
        }
    }
    // The keyboard, merged in (buttons OR-ed; a held stick key overrides that axis), only while
    // this process has the focus.
    g_keys_on = keyboard_has_focus(focus_view());
    static constexpr struct {
        int vk;
        u16 ps2;
    } kKeys[] = {
        {VK_UP, kUp},      {VK_DOWN, kDown},   {VK_LEFT, kLeft},       {VK_RIGHT, kRight},
        {VK_RETURN, kStart}, {VK_BACK, kSelect}, {'Z', kCross},        {'X', kCircle},
        {'A', kSquare},    {'S', kTriangle},   {'Q', kL1},             {'W', kR1},
        {'E', kL2},        {'R', kR2},         {'C', kL3},             {'V', kR3},
    };
    for (const auto& k : kKeys)
        if (key(k.vk)) s.buttons = static_cast<u16>(s.buttons | k.ps2);
    key_stick('J', 'L', 'I', 'K', s.lx, s.ly);
    key_stick(VK_NUMPAD4, VK_NUMPAD6, VK_NUMPAD8, VK_NUMPAD2, s.rx, s.ry);
    return s;
}

}  // namespace

bool enable_live_input() {
    load_xinput();
    const FocusView v = focus_view();
    if (!v.console && !v.foreground_is_this_process)
        std::fprintf(stderr, "recomp: pad: no console window; the keyboard is read only while a window of this process has focus\n");
    else if (v.console && (v.console_root == 0 || v.console_root == v.console) && !IsWindowVisible(GetConsoleWindow()))
        std::fprintf(stderr, "recomp: pad: the console is a pseudo console without an owner window (an older Windows Terminal?): "
                             "the keyboard is never read, XInput only\n");
    set_input_source(live_source, nullptr);
    return true;
}
#else
bool enable_live_input() { return false; }
#endif

bool keyboard_has_focus(const FocusView& v) {
    if (v.foreground == 0) return false;
    if (v.foreground_is_this_process) return true;
    if (v.console == 0) return false;
    if (v.foreground == v.console) return true;  // classic conhost window
    // Windows Terminal (ConPTY): the console window is a hidden pseudo window owned by the
    // terminal's top-level window. An unowned pseudo window is its own root and never foreground.
    const std::uintptr_t fg_root = v.foreground_root ? v.foreground_root : v.foreground;
    return v.console_root != 0 && v.console_root != v.console && v.console_root == fg_root;
}

}  // namespace ps2::iop::pad
