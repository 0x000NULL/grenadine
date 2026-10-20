#!/usr/bin/env python3
"""Writes song_22k.wav: the host: input of ps2sdk's audsrv samples playwav/playwav2 (recomp M4.2).

ps2sdk ships the samples without their song_22k.wav; this one is generated (our own work, same
licence as the repo): 4 s of 22050 Hz 16-bit stereo PCM, eight notes of 0.5 s (C major scale up,
left; a third above, right), each with a short linear fade in/out, half full scale. Integer
arithmetic only (Bhaskara I's sine approximation), so the bytes do not depend on the host's libm.
The samples skip the first 0x30 bytes of the file (fseek(wav, 0x30)), i.e. the 44-byte header
plus the first frame; the rest is played as is.

    python3 -I tests/elf/audio/gen_song_22k.py tests/elf/audio/song_22k.wav
"""
import struct
import sys

RATE = 22050
NOTE = RATE // 2
# Frequencies x 16 (C4 D4 E4 F4 G4 A4 B4 C5, rounded) and their thirds.
LEFT = [4186, 4699, 5274, 5588, 6272, 7040, 7902, 8372]
RIGHT = [5274, 5588, 6272, 7040, 7902, 8372, 9397, 10548]
HALF = 512  # samples per half period of the table


def sine_table():
    t = []
    for i in range(HALF):
        p = i * (HALF - i)
        v = 16 * p * 16384 // (5 * HALF * HALF - 4 * p)
        t.append(v)
    return t + [-v for v in t]


def main(path):
    table = sine_table()
    frames = bytearray()
    for n, (fl, fr) in enumerate(zip(LEFT, RIGHT)):
        pl = pr = 0
        for i in range(NOTE):
            env = min(i, NOTE - 1 - i, 441)  # 20 ms fades
            pl = (pl + (fl << 28) // RATE) & 0xFFFFFFFF
            pr = (pr + (fr << 28) // RATE) & 0xFFFFFFFF
            l = table[pl >> 22] * env // 441
            r = table[pr >> 22] * env // 441
            frames += struct.pack("<hh", l, r)
    header = b"RIFF" + struct.pack("<I", 36 + len(frames)) + b"WAVEfmt " + struct.pack(
        "<IHHIIHH", 16, 1, 2, RATE, RATE * 4, 4, 16) + b"data" + struct.pack("<I", len(frames))
    with open(path, "wb") as f:
        f.write(header + bytes(frames))


if __name__ == "__main__":
    main(sys.argv[1])
