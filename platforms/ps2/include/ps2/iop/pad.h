// HLE padman: the controllers the guest sees (M3.3, DECISIONS.md). The RPC protocol and the pad
// areas are platforms/ps2/src/iop/padman.cpp; this header is the input side (M4.1).
//
// Port 0 has a DualShock 2 (mode table {digital 4, DualShock 7}, starts digital like the real
// pad, 2 actuators, pressure-sensitive buttons), port 1 has nothing (state DISCONN). No
// multitap: one slot per port. Once per VBLANK start padman writes the state of every open pad
// into its EE pad area; that state comes from the input source below, asked once per port per
// field with the field number (clock::vblank_starts), so a scripted source is a pure function of
// the virtual clock and the run stays deterministic.
//
// Where the state lands (libpad's struct padButtonStatus, the data[] padRead copies):
//   btns (bytes 2-3, active low) always; rjoy_h, rjoy_v, ljoy_h, ljoy_v (bytes 4-7) from the
//   source in DualShock / pressure mode, 0x80 (centred) in digital mode; the 12 pressure bytes
//   (8-19: right, left, up, down, triangle, circle, cross, square, l1, r1, l2, r2) in pressure
//   mode only, 0xFF for a pressed button and 0x00 for a released one (DECISIONS #54).
//
// Two sources exist (DECISIONS #54):
//   * the pad script (`--pad-script <file>`, docs/pad-script.md): parse_script / load_script_file;
//     its bytes' SHA-256 enters the state hash (ps2/state_hash.h item 7, input_digest());
//   * live host input (enable_live_input, Windows only: XInput pad 0 merged with the keyboard),
//     used only without a script and without --deterministic.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "common/types.h"

namespace ps2::iop::pad {

inline constexpr int kPorts = 2;

/// Buttons in libpad's `padButtonStatus.btns` bit layout, 1 = pressed (padman stores the
/// complement: the pad reports active-low).
enum Button : u16 {
    kSelect = 0x0001,
    kL3 = 0x0002,
    kR3 = 0x0004,
    kStart = 0x0008,
    kUp = 0x0010,
    kRight = 0x0020,
    kDown = 0x0040,
    kLeft = 0x0080,
    kL2 = 0x0100,
    kR2 = 0x0200,
    kL1 = 0x0400,
    kR1 = 0x0800,
    kTriangle = 0x1000,
    kCircle = 0x2000,
    kCross = 0x4000,
    kSquare = 0x8000,
};

inline constexpr u8 kAxisCentre = 0x80;

/// One controller's input for one field. Axes: 0x00 = left / up, 0x80 = centre, 0xFF = right /
/// down (DualShock convention).
struct PortState {
    u16 buttons = 0;  // pressed mask, Button bits
    u8 lx = kAxisCentre, ly = kAxisCentre, rx = kAxisCentre, ry = kAxisCentre;
    bool operator==(const PortState&) const = default;
};

/// Input of `port` for field `frame`. Called during the per-field update only.
using InputSource = PortState (*)(int port, u64 frame, void* user);

/// Installs the input source; nullptr (the default) means nothing pressed, sticks centred. The
/// source survives kernel_reset (it is configuration, like the SIO sink).
void set_input_source(InputSource source, void* user);

// ------------------------------------------------------------------------- pad script
/// A parsed pad script: per port, the changes in strictly increasing frame order. The state of
/// a port at frame f is that of its last change with frame <= f (neutral before the first).
struct Script {
    struct Change {
        u64 frame = 0;
        PortState state;
    };
    std::vector<Change> port[kPorts];
};

/// Parses the text format of docs/pad-script.md. False with a message naming the line on any
/// malformed line (`error` = "line N: ...").
bool parse_script(const std::string& text, Script& out, std::string& error);

/// The state of `port` at `frame` (pure function of the script).
PortState script_state(const Script& script, int port, u64 frame);

/// Reads and parses `path`, installs it as the input source and records the SHA-256 of its bytes
/// as input_digest(). False with `error` (file unreadable or a parse error); nothing changes then.
bool load_script_file(const std::string& path, std::string& error);

/// Removes an installed script: the source goes back to nullptr and the digest to zero.
void clear_script();

/// SHA-256 of the installed script's bytes; 32 zero bytes when no script is installed.
const u8* input_digest();

// --------------------------------------------------------------------------- live input
/// Windows (_WIN32): installs the live source for port 0 - XInput controller 0 (xinput1_4.dll,
/// else xinput1_3 / xinput9_1_0, loaded at run time; none present = keyboard only) merged with
/// the keyboard (GetAsyncKeyState; key map in docs/pad-script.md). Returns true when installed.
/// The keyboard is read only while this process has the keyboard focus (keyboard_has_focus);
/// otherwise the keys count as released. XInput is read whatever has focus: a controller is a
/// device of its own, not a global capture of what the user types elsewhere (DECISIONS #68).
/// Elsewhere: does nothing and returns false (there is no window or input device).
bool enable_live_input();

/// The foreground window as the live input sees it, as opaque handles (0 = none), so that the
/// focus rule is a pure function and unit-tested on every host.
struct FocusView {
    std::uintptr_t foreground = 0;       // GetForegroundWindow()
    std::uintptr_t foreground_root = 0;  // GetAncestor(foreground, GA_ROOTOWNER)
    std::uintptr_t console = 0;          // GetConsoleWindow(): conhost's window, or ConPTY's pseudo window
    std::uintptr_t console_root = 0;     // GetAncestor(console, GA_ROOTOWNER)
    bool foreground_is_this_process = false;  // GetWindowThreadProcessId(foreground) == our pid
};
/// True when the keyboard may be read: a foreground window exists and it is a window of this
/// process, or this process's console window (classic conhost), or it shares its root owner with
/// the console window (Windows Terminal: the ConPTY pseudo console window is owned by the
/// terminal's top-level window, so the terminal window having focus counts - any of its tabs).
/// A pseudo window without an owner (root == itself) never matches a foreground window, so the
/// keyboard stays off rather than reading keys typed into another program.
bool keyboard_has_focus(const FocusView& v);

}  // namespace ps2::iop::pad
