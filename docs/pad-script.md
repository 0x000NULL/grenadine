# Pad input: `--pad-script` and live input (M4.1)

The guest's controllers are padman HLE (platforms/ps2/src/iop/padman.cpp; the device model is in
platforms/ps2/include/ps2/iop/pad.h): port 0 has a DualShock 2, port 1 is empty. Once per field
padman writes the pad's state into the EE pad area libpad reads. That state comes from one input
source, chosen when the binary starts:

| run | input |
|---|---|
| `--pad-script <file>` | the script, a pure function of the field number |
| `--deterministic` (or `--hash-out`, `--dump-frames`) without a script | none: nothing pressed, sticks centred |
| neither, Windows binary | live: XInput controller 0 merged with the keyboard (below) |
| neither, Linux binary | none (no window, no input device) |

Design decisions: DECISIONS.md #54.

## Script format

A text file, one line per change:

    <frame> <port> <buttons> [lx ly rx ry]

- `frame`: the field number, counted like the runtime's virtual clock (`clock::vblank_starts`):
  the number of VBLANK starts since the binary started, 0 before the first. It is the same
  number `--frames N` stops at and the state hash's frame records carry. Decimal, at most 10^15.
- `port`: 0 or 1. Port 1 has no controller, so its lines are accepted and have no effect.
- `buttons`: `none`, button names joined by `+` (`cross+start`, case-insensitive, each name at
  most once), or a 16-bit mask with a `0x` prefix in libpad's `PAD_*` bits (1 = pressed;
  `0x4008` = cross+start). Names: `select l3 r3 start up right down left l2 r2 l1 r1 triangle
  circle cross square`.
- `lx ly rx ry`: the four stick axes, all four or none, each 0..255 decimal or `0x00`..`0xFF`;
  0 = left / up, 128 (0x80) = centre, 255 = right / down. Omitted = all centred.
- `#` starts a comment; blank lines and comment-only lines are ignored; spaces and tabs separate
  fields; CRLF line ends are accepted.

**Semantics.** Each line is the complete state of its port from that frame on: it holds until
the next line for the same port. Before a port's first line it is neutral (nothing pressed,
sticks centred). Frames must increase strictly per port (lines of the two ports may interleave
in any order). A pressed button reads 0xFF in pressure mode and a released one 0x00; pressure is
not scriptable separately (DECISIONS #54).

What the guest sees follows the pad's mode, as on the real pad: the buttons always; the stick
axes only in DualShock mode (digital mode reports them centred); the pressure bytes only in
pressure mode (after libpad's `padEnterPressMode`). A script line for frame F is in the pad
area the guest reads during field F (padman writes at the first safe point after the VBLANK
start, before the guest's VBLANK interrupt handlers run): tests/elf/ee/padscript.c, which counts
VBLANK interrupts from the start of main, prints "field F" for a line at frame F.

**Errors.** Any malformed line makes the binary print `recomp: --pad-script: <file>: line N:
<reason>` on stderr and exit 2 before the guest starts: a wrong field count, a bad frame, port,
button name, mask or axis, a button named twice, or a frame that is not after the port's
previous line. An unreadable file is the same error without a line number.

**Determinism.** The source is asked once per port per field with the field number, so a run
with a script is as reproducible as one without. The SHA-256 of the script's bytes is part of
the hashed state (ps2/state_hash.h item 7) from the first frame record on, so two runs with
different scripts (even ones differing only in a comment) never share a hash.

Example (tests/elf/bin/samples/padscript.pad):

    60  0 cross
    62  0 cross+start                 # hold cross, add start
    70  0 none 0 255 0x40 0xc0       # left stick down-left, right stick
    120 0 0x8001                     # square + select as a mask
    180 0 none

Sample specs (`<name>.run`, src/verify/samples.h) take `pad = <file>`, which `recomp verify
--samples` passes as `--pad-script` to every run, profile runs included.

## Live input (Windows binary)

Only port 0, only when there is no `--pad-script` and the run is not deterministic. Each field
padman asks for the state once:

- **XInput controller 0**, through `XInputGetState` loaded at run time from System32
  (xinput1_4.dll, else xinput1_3.dll, else xinput9_1_0.dll; none present = keyboard only). While
  no controller is connected it is polled about once a second (every 60 fields).
  A = cross, B = circle, X = square, Y = triangle, LB = L1, RB = R1, LT = L2, RT = R2 (past
  XInput's trigger threshold), Back = select, Start = start, stick clicks = L3 / R3, D-pad = D-pad.
  Sticks map -32768..32767 to 0..255 (Y inverted: up = 0), centred inside XInput's recommended
  dead zones (7849 left, 8689 right).
- **Keyboard** (GetAsyncKeyState), merged in: its buttons are OR-ed with the controller's, and a
  held stick key overrides that axis with full deflection.

| key | pad |
|---|---|
| arrow keys | D-pad |
| Z / X / A / S | cross / circle / square / triangle |
| Q / W | L1 / R1 |
| E / R | L2 / R2 |
| C / V | L3 / R3 |
| Enter / Backspace | start / select |
| I J K L | left stick up / left / down / right |
| numpad 8 4 2 6 | right stick up / left / down / right |

The binary has no window yet, so the keyboard is read whether or not its console has the focus.
Live input has not been run on Windows by the M4.1 work (no Windows machine on framework); it is
cross-compiled with `-Werror` in the win-release preset by every `make check`.
