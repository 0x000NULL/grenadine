#!/usr/bin/env python3
"""SSIM between two PNG images, plain Python 3 (stdlib only: zlib, struct).

usage: ssim.py a.png b.png [--channels luma|rgb] [--min T] [--crop WxH]

Prints the SSIM as a decimal with 6 digits. With --min T the exit status is 1 when SSIM < T.
Exit status 2: unreadable input or different image sizes (after --crop).

Definition (fixed; docs/oracle.md "SSIM"):
  * SSIM of Wang, Bovik, Sheikh, Simoncelli (IEEE TIP 2004), eq. 13, computed on an
    8x8 UNIFORM (box) window slid with stride 1 over every position where it fits entirely
    ("valid" windows, no padding); the result is the plain mean over those windows (MSSIM).
  * Window statistics are population statistics (divide by N = 64, not N - 1).
  * Constants: L = 255, K1 = 0.01, K2 = 0.03, C1 = (K1*L)^2, C2 = (K2*L)^2.
  * Colour: --channels luma (default) compares BT.601 luma Y = 0.299 R + 0.587 G + 0.114 B,
    computed exactly as the integer 299 R + 587 G + 114 B with L scaled to 255000;
    --channels rgb computes SSIM on R, G and B separately and prints their mean. Alpha is
    ignored (PNG alpha is dropped, not composited). Greyscale PNGs have R = G = B.
  * All window sums are exact integers (integral images); only the final per-window formula
    uses floats, so the value is reproducible bit for bit across hosts.
  * Images smaller than 8x8 in either dimension are an error.
  * --crop WxH first cuts both images to their top-left WxH (for comparing a frame against one
    with extra border rows, e.g. a different display height).

The module also exposes read_png(), write_png() and ssim() for tools/oracle/ssim_test.py.
"""
import struct
import sys
import zlib

WIN = 8
K1 = 0.01
K2 = 0.03

_PNG_SIG = b"\x89PNG\r\n\x1a\n"


class PngError(Exception):
    pass


def _paeth(a, b, c):
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def read_png(path):
    """Decode a non-interlaced PNG to (width, height, rows) with rows = list of bytearrays of
    RGB triples (8 bits per channel). Supports colour types 0, 2, 3, 4, 6 at bit depth 8 and
    16 (16-bit samples keep their high byte) and palette/grey at depths 1, 2, 4."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != _PNG_SIG:
        raise PngError("%s: not a PNG" % path)
    pos = 8
    ihdr = None
    plte = None
    idat = []
    while pos + 8 <= len(data):
        (length,) = struct.unpack(">I", data[pos:pos + 4])
        ctype = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", body)
        elif ctype == b"PLTE":
            plte = body
        elif ctype == b"IDAT":
            idat.append(body)
        elif ctype == b"IEND":
            break
    if ihdr is None:
        raise PngError("%s: no IHDR" % path)
    width, height, depth, colour, _comp, _filt, interlace = ihdr
    if interlace != 0:
        raise PngError("%s: interlaced PNG not supported" % path)
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}.get(colour)
    if channels is None:
        raise PngError("%s: colour type %d not supported" % (path, colour))
    if depth not in (1, 2, 4, 8, 16) or (depth < 8 and colour not in (0, 3)):
        raise PngError("%s: bit depth %d not supported for colour type %d" % (path, depth, colour))
    if colour == 3 and plte is None:
        raise PngError("%s: palette image without PLTE" % path)
    raw = zlib.decompress(b"".join(idat))
    bits_pp = channels * depth
    bpp = max(1, bits_pp // 8)  # filter byte distance
    stride = (width * bits_pp + 7) // 8
    rows = []
    prev = bytearray(stride)
    p = 0
    for _y in range(height):
        ftype = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        if ftype == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                upleft = prev[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + _paeth(left, prev[i], upleft)) & 0xFF
        elif ftype != 0:
            raise PngError("%s: bad filter type %d" % (path, ftype))
        prev = line
        # unpack samples to 8-bit
        if depth == 16:
            samples = line[0::2]
        elif depth == 8:
            samples = line
        else:
            per = 8 // depth
            mask = (1 << depth) - 1
            samples = bytearray(width)
            for x in range(width):
                byte = line[x // per]
                shift = 8 - depth * (x % per + 1)
                samples[x] = (byte >> shift) & mask
            if colour == 0:  # scale grey to 0..255
                scale = 255 // mask
                samples = bytearray(s * scale for s in samples)
        rgb = bytearray(width * 3)
        if colour == 2:
            rgb[:] = samples[:width * 3]
        elif colour == 6:
            rgb[0::3] = samples[0::4][:width]
            rgb[1::3] = samples[1::4][:width]
            rgb[2::3] = samples[2::4][:width]
        elif colour == 0:
            s = samples[:width]
            rgb[0::3] = s
            rgb[1::3] = s
            rgb[2::3] = s
        elif colour == 4:
            s = samples[0::2][:width]
            rgb[0::3] = s
            rgb[1::3] = s
            rgb[2::3] = s
        else:  # palette
            for x in range(width):
                i = samples[x] * 3
                rgb[x * 3:x * 3 + 3] = plte[i:i + 3]
        rows.append(rgb)
    return width, height, rows


def write_png(path, width, height, rows):
    """Write 8-bit RGB rows (bytearrays of width*3) as a PNG (filter 0, zlib level 6)."""
    raw = b"".join(b"\x00" + bytes(r) for r in rows)

    def chunk(t, body):
        return struct.pack(">I", len(body)) + t + body + struct.pack(">I", zlib.crc32(t + body) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(_PNG_SIG)
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 6)))
        f.write(chunk(b"IEND", b""))


def _plane(width, height, rows, channel):
    """Integer plane: channel 'luma' -> 299R+587G+114B, 0/1/2 -> R/G/B."""
    out = []
    if channel == "luma":
        for r in rows:
            rr = r[0::3]
            gg = r[1::3]
            bb = r[2::3]
            out.append([299 * rr[x] + 587 * gg[x] + 114 * bb[x] for x in range(width)])
    else:
        for r in rows:
            out.append(list(r[channel::3][:width]))
    return out


def _ssim_plane(a, b, width, height, peak):
    """Mean SSIM over all valid 8x8 windows of integer planes a, b (lists of rows)."""
    n = WIN * WIN
    c1 = (K1 * peak) ** 2
    c2 = (K2 * peak) ** 2
    # Vertical window sums per column, updated row by row (exact integers).
    cols = width
    sa = [0] * cols
    sb = [0] * cols
    saa = [0] * cols
    sbb = [0] * cols
    sab = [0] * cols
    total = 0.0
    count = 0
    for y in range(height):
        ra = a[y]
        rb = b[y]
        for x in range(cols):
            va = ra[x]
            vb = rb[x]
            sa[x] += va
            sb[x] += vb
            saa[x] += va * va
            sbb[x] += vb * vb
            sab[x] += va * vb
        if y >= WIN:
            oa = a[y - WIN]
            ob = b[y - WIN]
            for x in range(cols):
                va = oa[x]
                vb = ob[x]
                sa[x] -= va
                sb[x] -= vb
                saa[x] -= va * va
                sbb[x] -= vb * vb
                sab[x] -= va * vb
        if y < WIN - 1:
            continue
        # Horizontal running sums over the column sums.
        ha = sum(sa[0:WIN])
        hb = sum(sb[0:WIN])
        haa = sum(saa[0:WIN])
        hbb = sum(sbb[0:WIN])
        hab = sum(sab[0:WIN])
        x = WIN - 1
        while True:
            # population statistics of this window
            mu_a = ha / n
            mu_b = hb / n
            var_a = (haa * n - ha * ha) / (n * n)  # exact integer numerator
            var_b = (hbb * n - hb * hb) / (n * n)
            cov = (hab * n - ha * hb) / (n * n)
            total += ((2 * mu_a * mu_b + c1) * (2 * cov + c2)) / (
                (mu_a * mu_a + mu_b * mu_b + c1) * (var_a + var_b + c2))
            count += 1
            x += 1
            if x >= cols:
                break
            o = x - WIN
            ha += sa[x] - sa[o]
            hb += sb[x] - sb[o]
            haa += saa[x] - saa[o]
            hbb += sbb[x] - sbb[o]
            hab += sab[x] - sab[o]
    return total / count


def ssim(img_a, img_b, channels="luma"):
    """img = (width, height, rows). Returns the SSIM defined in the module docstring."""
    wa, ha, ra = img_a
    wb, hb, rb = img_b
    if (wa, ha) != (wb, hb):
        raise ValueError("size mismatch: %dx%d vs %dx%d" % (wa, ha, wb, hb))
    if wa < WIN or ha < WIN:
        raise ValueError("image smaller than the %dx%d window" % (WIN, WIN))
    if channels == "luma":
        return _ssim_plane(_plane(wa, ha, ra, "luma"), _plane(wb, hb, rb, "luma"), wa, ha, 255 * 1000)
    if channels == "rgb":
        vals = [_ssim_plane(_plane(wa, ha, ra, c), _plane(wb, hb, rb, c), wa, ha, 255) for c in (0, 1, 2)]
        return sum(vals) / 3.0
    raise ValueError("channels must be luma or rgb")


def crop(img, w, h):
    width, height, rows = img
    if w > width or h > height:
        raise ValueError("crop %dx%d larger than image %dx%d" % (w, h, width, height))
    return w, h, [r[:w * 3] for r in rows[:h]]


def main(argv):
    args = list(argv[1:])
    channels = "luma"
    minimum = None
    crop_to = None
    files = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--channels" and i + 1 < len(args):
            channels = args[i + 1]
            i += 2
        elif a == "--min" and i + 1 < len(args):
            minimum = float(args[i + 1])
            i += 2
        elif a == "--crop" and i + 1 < len(args):
            w, h = args[i + 1].lower().split("x")
            crop_to = (int(w), int(h))
            i += 2
        elif a.startswith("--"):
            sys.stderr.write(__doc__)
            return 2
        else:
            files.append(a)
            i += 1
    if len(files) != 2:
        sys.stderr.write(__doc__)
        return 2
    try:
        a = read_png(files[0])
        b = read_png(files[1])
        if crop_to:
            a = crop(a, *crop_to)
            b = crop(b, *crop_to)
        value = ssim(a, b, channels)
    except (OSError, PngError, ValueError, zlib.error) as e:
        sys.stderr.write("ssim.py: %s\n" % e)
        return 2
    print("%.6f" % value)
    if minimum is not None and value < minimum:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
