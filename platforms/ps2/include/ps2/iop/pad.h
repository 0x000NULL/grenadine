// HLE padman: the controllers the guest sees (M3.3, DECISIONS.md). The RPC protocol and the pad
// areas are platforms/ps2/src/iop/padman.cpp; this header is the input side.
//
// Port 0 has a DualShock 2 (mode table {digital 4, DualShock 7}, starts digital like the real
// pad, 2 actuators, pressure-sensitive buttons), port 1 has nothing (state DISCONN). No
// multitap: one slot per port. Once per VBLANK start padman writes the state of every open pad
// into its EE pad area; the buttons of that write come from the button source below, asked
// once per port per field with the field number (clock::vblank_starts), so a scripted source
// (M4) is a pure function of the virtual clock and the run stays deterministic.
#pragma once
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

/// Pressed-button mask of `port` for field `frame`. Called during the per-field update only.
using ButtonSource = u16 (*)(int port, u64 frame, void* user);

/// Installs the button source; nullptr (the default) means nothing is ever pressed. Sticks and
/// pressure values stay centred / released until M4 extends this.
void set_button_source(ButtonSource source, void* user);

}  // namespace ps2::iop::pad
