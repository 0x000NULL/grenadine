#!/usr/bin/env python3
"""Generate own stand-in data files for the gsKit examples (docs/gskit-baseline.md "Assets").

The upstream files were not copied (photos, art of unknown origin, non-AFL fonts, the IJG test
image). This writes procedural test cards with the same names, formats and dimensions the example
code and gsKit's loaders expect, under tests/elf/bin/gskit/host/<example>/. Stdlib only and
deterministic: `docker compose run --rm build python3 tools/gskit-assets.py` regenerates every
file byte-for-byte (zlib from the build image). All content, including the 5x7 font, is own work.
"""
import heapq
import math
import os
import struct
import sys
import zlib
from operator import mul

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "elf", "bin", "gskit", "host")

# ---- own 5x7 font: 7 rows per glyph, 2 hex digits per row, bit 4 = leftmost column ----
_G = """
00000000000000 04040404040004 0A0A0000000000 0A0A1F0A1F0A0A 040F140E051E04 18190204081303
08141408151209 04040000000000 02040808080402 08040202020408 0004150E150400 0004041F040400
00000000060408 0000001F000000 00000000000C0C 00010204081000 0E11131519110E 040C040404040E
0E11010204081F 1F02040201110E 02060A121F0202 1F101E0101110E 0608101E11110E 1F010204080808
0E11110E11110E 0E11110F01020C 000C0C000C0C00 000C0C000C0408 02040810080402 00001F001F0000
08040201020408 0E110102040004 0E11171517100E 0E11111F111111 1E11111E11111E 0E11101010110E
1E11111111111E 1F10101E10101F 1F10101E101010 0E11101711110F 1111111F111111 0E04040404040E
0702020202120C 11121418141211 1010101010101F 111B1515111111 11111915131111 0E11111111110E
1E11111E101010 0E11111115120D 1E11111E141211 0F10100E01011E 1F040404040404 1111111111110E
11111111110A04 1111111515150A 11110A040A1111 1111110A040404 1F01020408101F 0E08080808080E
00100804020100 0E02020202020E 040A1100000000 0000000000001F 08040000000000 00000E010F110F
1010161911111E 00000E1010110E 01010D1311110F 00000E111F100E 0609081C080808 000F11110F010E
10101619111111 04000C0404040E 0200060202120C 10101214181412 0C04040404040E 00001A15151111
00001619111111 00000E1111110E 00001E111E1010 00000D130F0101 00001619101010 00000E100E011E
08081C08080906 0000111111130D 00001111110A04 0000111115150A 0000110A040A11 000011110F010E
00001F0204081F 02040408040402 04040404040404 08040402040408 00000815020000
""".split()
GLYPHS = {chr(32 + i): bytes.fromhex(g) for i, g in enumerate(_G)}
assert len(GLYPHS) == 95 and all(len(g) == 7 for g in GLYPHS.values())


class Canvas:
    """Top-down pixel buffer; bpp 1 (palette index), 3 (RGB) or 4 (RGBA). Colours are bytes."""

    def __init__(self, w, h, bpp, fill):
        self.w, self.h, self.bpp = w, h, bpp
        self.px = bytearray(bytes(fill) * (w * h))

    def rect(self, x0, y0, x1, y1, c):
        x0, y0, x1, y1 = max(x0, 0), max(y0, 0), min(x1, self.w), min(y1, self.h)
        if x1 <= x0:
            return
        span = bytes(c) * (x1 - x0)
        b = self.bpp
        for y in range(y0, y1):
            o = (y * self.w + x0) * b
            self.px[o:o + len(span)] = span

    def frame(self, x0, y0, x1, y1, t, c):
        self.rect(x0, y0, x1, y0 + t, c); self.rect(x0, y1 - t, x1, y1, c)
        self.rect(x0, y0, x0 + t, y1, c); self.rect(x1 - t, y0, x1, y1, c)

    def disc(self, cx, cy, r, c, r_in=0):
        for y in range(max(cy - r, 0), min(cy + r + 1, self.h)):
            d = r * r - (y - cy) ** 2
            if d < 0:
                continue
            hw = int(math.sqrt(d))
            di = r_in * r_in - (y - cy) ** 2
            if di <= 0:
                self.rect(cx - hw, y, cx + hw + 1, y + 1, c)
            else:
                hi = int(math.sqrt(di))
                self.rect(cx - hw, y, cx - hi, y + 1, c)
                self.rect(cx + hi + 1, y, cx + hw + 1, y + 1, c)

    def line(self, x0, y0, x1, y1, t, c):
        n = int(max(abs(x1 - x0), abs(y1 - y0))) + 1
        for i in range(n + 1):
            x = round(x0 + (x1 - x0) * i / n); y = round(y0 + (y1 - y0) * i / n)
            self.rect(x - t // 2, y - t // 2, x - t // 2 + t, y - t // 2 + t, c)

    def checker(self, x0, y0, x1, y1, s, c0, c1):
        for y in range(y0, y1, s):
            for x in range(x0, x1, s):
                self.rect(x, y, min(x + s, x1), min(y + s, y1), c0 if ((x - x0) // s + (y - y0) // s) & 1 == 0 else c1)

    def text(self, x, y, s, scale, c, shadow=None):
        if shadow is not None:
            d = (scale + 3) // 4
            self.text(x + d, y + d, s, scale, shadow)
        for ch in s:
            for r, bits in enumerate(GLYPHS[ch]):
                for col in range(5):
                    if bits & (0x10 >> col):
                        self.rect(x + col * scale, y + r * scale, x + (col + 1) * scale, y + (r + 1) * scale, c)
            x += 6 * scale

    def gradient(self, f):
        """Fill every pixel with f(x, y) -> colour bytes, row by row."""
        b, w = self.bpp, self.w
        for y in range(self.h):
            self.px[y * w * b:(y + 1) * w * b] = b"".join(f(x, y) for x in range(w))


def text_w(s, scale):
    return len(s) * 6 * scale - scale


def hue(h, v=255):
    """h in [0,1) -> RGB bytes (simple HSV with s=1)."""
    h = (h % 1.0) * 6; i = int(h); f = h - i
    q, t = int(v * (1 - f)), int(v * f)
    return bytes([(v, q, 0, 0, t, v)[i], (t, v, v, q, 0, 0)[i], (0, 0, t, v, v, q)[i]])


WHITE, BLACK, GREY = b"\xff\xff\xff", b"\x00\x00\x00", b"\x80\x80\x80"
BARS = [b"\xc0\xc0\xc0", b"\xc0\xc0\x00", b"\x00\xc0\xc0", b"\x00\xc0\x00", b"\xc0\x00\xc0", b"\xc0\x00\x00", b"\x00\x00\xc0"]


def test_card(w, h, label, seed):
    """RGB test card: two-axis gradient, grid, colour bars, rings, checker and a label."""
    cv = Canvas(w, h, 3, BLACK)
    rows = [hue(seed * 0.13 + x / w * 0.5) for x in range(w)]
    for y in range(h):
        k = 64 + 160 * y // h
        cv.px[y * w * 3:(y + 1) * w * 3] = bytes(v * k >> 8 for px in rows for v in px)
    g = max(w // 16, 16)
    for x in range(0, w, g):
        cv.rect(x, 0, x + max(w // 640, 1), h, WHITE)
    for y in range(0, h, g):
        cv.rect(0, y, w, y + max(h // 480, 1), WHITE)
    bw = w // 2 // len(BARS)
    for i, c in enumerate(BARS):
        cv.rect(w // 4 + i * bw, h * 3 // 4, w // 4 + (i + 1) * bw, h * 7 // 8, c)
    for i in range(16):
        v = i * 17
        cv.rect(w // 4 + i * (w // 32), h * 7 // 8, w // 4 + (i + 1) * (w // 32), h * 15 // 16, bytes([v, v, v]))
    r = min(w, h) // 4
    for i in range(6):
        cv.disc(w // 2, h // 2 - h // 16, r - i * r // 6, WHITE if i & 1 == 0 else hue(seed * 0.29 + i / 6), r - i * r // 6 - r // 12)
    cv.line(w // 2 - r, h // 2 - h // 16, w // 2 + r, h // 2 - h // 16, max(w // 320, 1), BLACK)
    cv.line(w // 2, h // 2 - h // 16 - r, w // 2, h // 2 - h // 16 + r, max(w // 320, 1), BLACK)
    s = max(w // 160, 1)
    cv.checker(w // 16, h // 16, w // 16 + 8 * s * 4, h // 16 + 8 * s * 4, s * 4, WHITE, BLACK)
    cv.checker(w - w // 16 - 8 * s * 4, h // 16, w - w // 16, h // 16 + 8 * s * 4, s * 2, WHITE, BLACK)
    sc = max(w // 2 // text_w(label, 1), 1)
    sc = min(sc, max(h // 12 // 7, 1))
    cv.rect(0, h * 5 // 8 - 2 * sc, w, h * 5 // 8 + 9 * sc, b"\x10\x10\x30")
    cv.text((w - text_w(label, sc)) // 2, h * 5 // 8, label, sc, WHITE, shadow=BLACK)
    return cv


# ---- encoders ----
def bmp24(cv):
    assert cv.bpp == 3 and cv.w % 4 == 0  # gsKit's BMP loader ignores row padding
    rows = []
    for y in range(cv.h - 1, -1, -1):
        r = cv.px[y * cv.w * 3:(y + 1) * cv.w * 3]
        r[0::3], r[2::3] = r[2::3], r[0::3]
        rows.append(bytes(r))
    data = b"".join(rows)
    return (b"BM" + struct.pack("<IHHI", 54 + len(data), 0, 0, 54)
            + struct.pack("<IiiHHIIiiII", 40, cv.w, cv.h, 1, 24, 0, len(data), 2835, 2835, 0, 0) + data)


def bmp8(cv, pal):
    # gsKit reads the CLUT at offset 54 with ColorUsed entries, then pixels at the header offset
    assert cv.bpp == 1 and cv.w % 4 == 0 and len(pal) == 256
    data = b"".join(bytes(cv.px[y * cv.w:(y + 1) * cv.w]) for y in range(cv.h - 1, -1, -1))
    clut = b"".join(bytes([c[2], c[1], c[0], 0]) for c in pal)
    off = 54 + len(clut)
    return (b"BM" + struct.pack("<IHHI", off + len(data), 0, 0, off)
            + struct.pack("<IiiHHIIiiII", 40, cv.w, cv.h, 1, 8, 0, len(data), 2835, 2835, 256, 256) + clut + data)


def png_rgba(cv):
    assert cv.bpp == 4
    raw = b"".join(b"\x00" + bytes(cv.px[y * cv.w * 4:(y + 1) * cv.w * 4]) for y in range(cv.h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", cv.w, cv.h, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


# Baseline JPEG, 4:4:4 YCbCr, JPEG Annex K.1 quant tables at quality 90, optimal Huffman tables.
ZZ = sorted(range(64), key=lambda i: (i // 8 + i % 8, (i % 8) if (i // 8 + i % 8) & 1 == 0 else (i // 8)))
Q_LUM = [16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56,
         14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
         49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99]
Q_CHR = [99] * 64
for _i, _v in enumerate([17, 18, 24, 47, 18, 21, 26, 66, 24, 26, 56, 99, 47, 66, 99, 99]):
    Q_CHR[(_i // 4) * 8 + _i % 4] = _v
Q_LUM, Q_CHR = ([min(max((q * 20 + 50) // 100, 1), 255) for q in t] for t in (Q_LUM, Q_CHR))
DCT = [tuple((math.sqrt(0.125) if u == 0 else 0.5) * math.cos((2 * x + 1) * u * math.pi / 16) for x in range(8)) for u in range(8)]


def huff_lengths(freq):
    """Huffman code-length counts limited to 16 bits (JPEG Annex K.2 adjustment), with a dummy
    symbol holding the longest code so no code is all ones. Most frequent symbols come first."""
    heap = [(f, i, [s]) for i, (s, f) in enumerate(sorted(freq.items()) + [(256, 0)])]
    heapq.heapify(heap)
    depth = dict.fromkeys(list(freq) + [256], 0)
    n = len(heap)
    while len(heap) > 1:
        f1, _, a = heapq.heappop(heap); f2, _, b = heapq.heappop(heap)
        for s in a + b:
            depth[s] += 1
        heapq.heappush(heap, (f1 + f2, n, a + b)); n += 1
    bits = [0] * 33
    for d in depth.values():
        bits[d] += 1
    for i in range(32, 16, -1):
        while bits[i] > 0:
            j = i - 2
            while bits[j] == 0:
                j -= 1
            bits[i] -= 2; bits[i - 1] += 1; bits[j + 1] += 2; bits[j] -= 1
    i = 16
    while bits[i] == 0:
        i -= 1
    bits[i] -= 1  # the dummy's code
    syms = [s for s, _ in sorted(freq.items(), key=lambda kv: (-kv[1], kv[0]))]
    assert sum(bits[1:17]) == len(syms)
    return bits[1:17], syms


def huff_codes(bits, syms):
    codes, code, k = {}, 0, 0
    for n in range(1, 17):
        for _ in range(bits[n - 1]):
            codes[syms[k]] = (code, n); code += 1; k += 1
        code <<= 1
    return codes


def jpeg(cv):
    assert cv.bpp == 3 and cv.w % 8 == 0 and cv.h % 8 == 0
    w, h, px = cv.w, cv.h, cv.px
    planes = []
    for comp in range(3):
        a, b, c, off = ((0.299, 0.587, 0.114, -128), (-0.168736, -0.331264, 0.5, 0), (0.5, -0.418688, -0.081312, 0))[comp]
        planes.append([a * px[i] + b * px[i + 1] + c * px[i + 2] + off for i in range(0, len(px), 3)])
    cache, blocks = {}, []  # blocks: (comp, tuple of 64 zigzag-quantised coefficients)
    for by in range(0, h, 8):
        for bx in range(0, w, 8):
            for comp in range(3):
                p, q = planes[comp], (Q_LUM, Q_CHR, Q_CHR)[comp]
                rows = tuple(tuple(p[(by + y) * w + bx:(by + y) * w + bx + 8]) for y in range(8))
                key = (comp, rows)
                if key not in cache:
                    t = [[sum(map(mul, r, cu)) for cu in DCT] for r in rows]
                    cols = list(zip(*t))
                    co = [sum(map(mul, cols[u], cv_)) for cv_ in DCT for u in range(8)]  # row-major (v, u)
                    cache[key] = tuple(int(round(co[i] / q[i])) for i in ZZ)
                blocks.append((comp, cache[key]))
    cache = None
    # pass 1: symbols and frequencies (DC tables 0/1, AC tables 0/1)
    freq = [dict(), dict(), dict(), dict()]
    syms, pred = [], [0, 0, 0]
    for comp, z in blocks:
        t = 0 if comp == 0 else 1
        d = z[0] - pred[comp]; pred[comp] = z[0]
        out = [(t, abs(d).bit_length(), d)]
        run = 0
        last = max((i for i in range(1, 64) if z[i]), default=0)
        for i in range(1, last + 1):
            if z[i] == 0:
                run += 1
                continue
            while run > 15:
                out.append((2 + t, 0xF0, 0)); run -= 16
            out.append((2 + t, (run << 4) | abs(z[i]).bit_length(), z[i])); run = 0
        if last < 63:
            out.append((2 + t, 0x00, 0))
        for tab, s, _ in out:
            freq[tab][s] = freq[tab].get(s, 0) + 1
        syms.append(out)
    tables = [huff_lengths(f) for f in freq]
    codes = [huff_codes(*t) for t in tables]
    # pass 2: entropy-coded data
    data = bytearray(); acc = 0; nacc = 0
    for out in syms:
        for tab, s, v in out:
            code, n = codes[tab][s]
            size = s if tab < 2 else s & 15
            acc = (acc << n) | code; nacc += n
            if size:
                acc = (acc << size) | (v if v > 0 else v + (1 << size) - 1); nacc += size
            while nacc >= 8:
                nacc -= 8; byte = (acc >> nacc) & 0xFF
                data.append(byte)
                if byte == 0xFF:
                    data.append(0)
            acc &= (1 << nacc) - 1
    if nacc:
        byte = ((acc << (8 - nacc)) | ((1 << (8 - nacc)) - 1)) & 0xFF
        data.append(byte)
        if byte == 0xFF:
            data.append(0)

    def seg(m, d):
        return bytes([0xFF, m]) + struct.pack(">H", len(d) + 2) + d
    dqt = seg(0xDB, b"\x00" + bytes(Q_LUM[i] for i in ZZ) + b"\x01" + bytes(Q_CHR[i] for i in ZZ))
    sof = seg(0xC0, struct.pack(">BHHB", 8, h, w, 3) + b"\x01\x11\x00\x02\x11\x01\x03\x11\x01")
    dht = b"".join(seg(0xC4, bytes([(tab >= 2) << 4 | (tab & 1)]) + bytes(tables[tab][0]) + bytes(tables[tab][1]))
                   for tab in range(4))
    sos = seg(0xDA, b"\x03\x01\x00\x02\x11\x03\x11\x00\x3f\x00")
    app0 = seg(0xE0, b"JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00")
    return b"\xff\xd8" + app0 + dqt + sof + dht + sos + bytes(data) + b"\xff\xd9"


# ---- assets ----
def atlas():
    """runner_atlas.png: 320x320 RGBA, 8x8 frames of 40x40 (atlas.c RUNNER_*): a clock hand
    sweeping once around over 64 frames, the frame number, and a hue that cycles."""
    cv = Canvas(320, 320, 4, b"\x00\x00\x00\x00")
    for i in range(64):
        x0, y0 = (i % 8) * 40, (i // 8) * 40
        cv.rect(x0 + 1, y0 + 1, x0 + 39, y0 + 39, hue(i / 64) + b"\xff")
        cv.frame(x0 + 1, y0 + 1, x0 + 39, y0 + 39, 1, b"\x20\x20\x20\xff")
        cv.disc(x0 + 20, y0 + 22, 13, b"\xf0\xf0\xf0\xff")
        a = 2 * math.pi * i / 64
        cv.line(x0 + 20, y0 + 22, x0 + 20 + 11 * math.sin(a), y0 + 22 - 11 * math.cos(a), 3, b"\x10\x10\x10\xff")
        cv.text(x0 + 3, y0 + 3, "%02d" % i, 1, b"\x00\x00\x00\xff")
    return png_rgba(cv)


def cover(n):
    """covers/game<n>_512_512_08bit.bmp: 8-bit, 256-colour palette. 0..191 a gradient in the
    cover's hue, 192.. fixed colours. Concentric rings, a big numeral, checker strip, label."""
    base = hue((n - 1) / 5)
    pal = [bytes(int(c * (0.15 + 0.85 * i / 191)) for c in base) for i in range(192)]
    fixed = [WHITE, BLACK, GREY] + BARS
    pal += fixed + [BLACK] * (64 - len(fixed))
    W, K, G = bytes([192]), bytes([193]), bytes([194])
    cv = Canvas(512, 512, 1, b"\x00")
    for y in range(512):
        cv.px[y * 512:(y + 1) * 512] = bytes(min(191, (x + 2 * y) * 191 // 1535 + (16 if ((x >> 5) ^ (y >> 5)) & 1 else 0)) for x in range(512))
    for i in range(5):
        cv.disc(256, 220, 200 - i * 40, bytes([195 + (n + i) % 7]), 180 - i * 40)
    cv.text(256 - text_w(str(n), 36) // 2, 220 - 7 * 18, str(n), 36, W, shadow=K)
    cv.checker(8, 428, 504, 452, 12, W, K)
    lab = "COVER %d" % n
    cv.text(256 - text_w(lab, 4) // 2, 464, lab, 4, W, shadow=K)
    cv.frame(0, 0, 512, 512, 8, G)
    return bmp8(cv, pal)


def font():
    """dejavu.bmp + dejavu.dat (GSKIT_FTYPE_BMP_DAT): 256x256 24-bit, 16x16 cells of 16x16, the
    own 5x7 font at 2x (white on black), char c in cell (c % 16, c / 16). The .dat holds 256
    little-endian u16 advance widths."""
    cv = Canvas(256, 256, 3, BLACK)
    widths = []
    for c in range(256):
        ch = chr(c)
        if ch in GLYPHS:
            cv.text((c % 16) * 16 + 1, (c // 16) * 16 + 1, ch, 2, WHITE)
            widths.append(8 if ch == " " else 12)
        else:
            widths.append(12)
    return bmp24(cv), struct.pack("<256H", *widths)


def pixelperfect_card(size, border):
    """pixelperfect-rgba/<size>x<size>.png: RGBA stand-ins for the example's two cards (DECISIONS #47).
    Inside a `border`-px red frame (132x132: the example maps texels 2..130, so the frame must not
    show), a 128x128 card: 1-px vertical lines, a 1-px checker and 1-px horizontal lines in three
    panels, the size as text and a 1-px green line. Every pixel has PNG alpha 0: gsKit's PNG loader
    stores 128 - A * 128 / 255 as the texel alpha (gsToolkit.c gsKit_texture_png), so PNG alpha 0 is
    GS alpha 0x80, the opaque value the example's ALPHA(0,1,0,1,0) blend needs to show the card."""
    o = b"\x00"  # PNG alpha 0 (see above)
    white, black, red, green = WHITE + o, BLACK + o, b"\xff\x00\x00" + o, b"\x00\xc0\x00" + o
    cv = Canvas(size, size, 4, red)
    b = border
    cv.rect(b, b, b + 128, b + 128, white)
    for x in range(0, 42, 2):
        cv.rect(b + 1 + x, b + 1, b + 2 + x, b + 63, black)
    for y in range(62):
        for x in range(y & 1, 42, 2):
            cv.rect(b + 43 + x, b + 1 + y, b + 44 + x, b + 2 + y, black)
    for y in range(0, 62, 2):
        cv.rect(b + 86, b + 1 + y, b + 127, b + 2 + y, black)
    cv.frame(b, b, b + 128, b + 64, 1, black)
    label = "%dX%d" % (size, size)
    cv.text(b + (128 - text_w(label, 2)) // 2, b + 70, label, 2, black)
    cv.rect(b + 4, b + 100, b + 124, b + 101, green)
    cv.frame(b, b, b + 128, b + 128, 1, black)
    return png_rgba(cv)


def raw256():
    """bitmap.raw: 256x256 CT24, top-down packed RGB with no header (gsKit_texture_raw). gsKit
    reads gsKit_texture_size_ee(CT24) = w*h*4 bytes and warns on a short file; the GS consumes
    only w*h*3 of them, so the file is zero-padded to w*h*4."""
    cv = Canvas(256, 256, 3, BLACK)
    cv.gradient(lambda x, y: bytes([x, y, 255 - (x + y) // 2]))
    cv.checker(16, 16, 112, 112, 12, WHITE, BLACK)
    cv.disc(184, 64, 48, WHITE, 36); cv.disc(184, 64, 24, BLACK)
    for i in range(8):
        cv.line(16 + i * 30, 240, 128, 136, 2, WHITE)
    cv.text(148, 150, "RAW", 6, WHITE, shadow=BLACK)
    cv.text(148, 200, "256", 6, WHITE, shadow=BLACK)
    return bytes(cv.px) + bytes(256 * 256)


def main():
    out = {
        "atlas/runner_atlas.png": atlas(),
        "bigtex/bigtex.bmp": bmp24(test_card(640, 480, "BIGTEX 640X480", 1)),
        "fb/bsdgirl.bmp": bmp24(test_card(256, 384, "TEX 256X384", 2)),
        "textures/bitmap.raw": raw256(),
    }
    out["textures/bsdgirl.bmp"] = out["fb/bsdgirl.bmp"]
    for n in range(1, 6):
        out["coverflow/covers/game%d_512_512_08bit.bmp" % n] = cover(n)
    out["font/dejavu.bmp"], out["font/dejavu.dat"] = font()
    for n in range(1, 4):
        out["fhdbg/images/fhdbg_0%d.jpg" % n] = jpeg(test_card(1920, 1080, "FHD BACKGROUND %d" % n, 2 + n))
    out["pixelperfect-rgba/128x128.png"] = pixelperfect_card(128, 0)
    out["pixelperfect-rgba/132x132.png"] = pixelperfect_card(132, 2)
    out["hires/fhdbg.jpg"] = jpeg(test_card(1920, 1080, "HIRES 1920X1080", 7))
    # self-check: sizes the example code/loaders depend on
    assert len(out["textures/bitmap.raw"]) == 256 * 256 * 4
    assert len(out["font/dejavu.dat"]) == 512
    assert struct.unpack("<ii", out["bigtex/bigtex.bmp"][18:26]) == (640, 480)
    assert struct.unpack("<ii", out["fb/bsdgirl.bmp"][18:26]) == (256, 384)
    assert struct.unpack("<ii", out["font/dejavu.bmp"][18:26]) == (256, 256)
    for k, v in sorted(out.items()):
        p = os.path.join(ROOT, k)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        assert len(v) < 8 << 20, k
        with open(p, "wb") as f:
            f.write(v)
        print("%8d  host/%s" % (len(v), k))


if __name__ == "__main__":
    sys.exit(main())
