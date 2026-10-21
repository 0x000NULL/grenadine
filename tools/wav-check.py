#!/usr/bin/env python3
"""Content checks of recomp's --audio-wav dumps (48000 Hz, 16-bit, stereo; M4.6d, DECISIONS #64).
Written from the audsrv behaviour, not from recomp's output:

  zoh <source> <dump.wav> --offset <bytes> --rate <hz> --channels <n> --max-lost <frames>
      The dump must be the zero-order-hold upsample to 48000 Hz of the 16-bit PCM frames the
      guest read from <source> starting at byte --offset (ps2sdk's playwav / playwav2 fseek to
      0x30 and fread to the end): after a silent lead-in, output frame k + i holds source frame
      floor((i * rate + phase) / 48000) for one start k and one phase, for every frame, with no
      mismatch. Mono is copied to both channels. The dump may end before the source does (audsrv_quit
      drops what is still queued), by at most --max-lost source frames.

  volume <dump.wav> --seconds <s> --num <n> --den <d>
      audtone (tests/elf/ee/audtone.c) plays its tone at full volume first and, at the end, the
      same tone from its start for --seconds after audsrv_set_volume(50). The last segment (after
      the last run of >= 2000 silent frames) must be the first segment scaled by num / den: every
      sample within 1 LSB of first * num / den, and the RMS ratio within 0.2 % of num / den.

Prints one summary line and exits 0, or prints why and exits 1 (2 for a usage / format error).

    python3 -I tools/wav-check.py zoh song_22k.wav audio.wav --offset 0x30 --rate 22050 --channels 2 --max-lost 2352
"""
import math
import struct
import sys

OUT_RATE = 48000


def read_wav(path):
    data = open(path, "rb").read()
    if len(data) < 44 or data[0:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError("%s: not a RIFF/WAVE file" % path)
    pos, fmt, pcm = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", data, pos + 8)
        elif cid == b"data":
            pcm = data[pos + 8:pos + 8 + size]
        pos += 8 + size + (size & 1)
    if fmt is None or pcm is None or fmt[0] != 1 or fmt[5] != 16:
        raise ValueError("%s: not 16-bit PCM" % path)
    return fmt[2], fmt[1], frames_of(pcm, fmt[1])


def frames_of(pcm, channels):
    n = len(pcm) // 2
    s = struct.unpack("<%dh" % n, pcm[:2 * n])
    n -= n % channels
    if channels == 1:
        return [(v, v) for v in s[:n]]
    return [tuple(s[i:i + 2]) for i in range(0, n, channels)]


def silent(f):
    return f[0] == 0 and f[1] == 0


def first_nonsilent(out, start=0):
    for i in range(start, len(out)):
        if not silent(out[i]):
            return i
    return -1


def zoh(source, dump, offset, rate, channels, max_lost):
    raw = open(source, "rb").read()[offset:]
    src = frames_of(raw, channels)
    orate, ochannels, out = read_wav(dump)
    if orate != OUT_RATE or ochannels != 2:
        raise ValueError("%s: %d Hz %d channels, expected 48000 Hz stereo" % (dump, orate, ochannels))
    if not src:
        return False, "source has no frames"
    k0 = first_nonsilent(out)
    if k0 < 0:
        return False, "dump is silent"
    lead = 0  # silent frames at the start of the source widen the search for the start
    while lead < len(src) and silent(src[lead]):
        lead += 1
    step = math.gcd(rate, OUT_RATE)  # phases closer than this map every frame alike
    span = (lead + 2) * (OUT_RATE // rate + 1)
    probe = min(4096, len(out) - k0)
    found = None
    for k in range(max(0, k0 - span), k0 + 1):
        for ph in range(0, OUT_RATE, step):
            ok = True
            for i in range(probe + (k0 - k)):
                j = (i * rate + ph) // OUT_RATE
                if j >= len(src) or out[k + i] != src[j]:
                    ok = False
                    break
            if ok:
                found = (k, ph)
                break
        if found:
            break
    if not found:
        return False, "no start/phase makes the first %d frames a zero-order hold of the source" % probe
    k, ph = found
    bad = 0
    last_j = -1
    for i in range(len(out) - k):
        j = (i * rate + ph) // OUT_RATE
        if j >= len(src):
            if not silent(out[k + i]):
                bad += 1
            continue
        last_j = j
        if out[k + i] != src[j]:
            bad += 1
    lost = len(src) - (last_j + 1)
    summary = "start frame %d, phase %d/%d, %d output frames hold source frames 0..%d of %d, %d mismatches, %d lost at quit" % (
        k, ph, OUT_RATE, len(out) - k, last_j, len(src), bad, lost)
    if bad:
        return False, summary
    if lost > max_lost:
        return False, summary + " (more than --max-lost %d)" % max_lost
    return True, summary


def rms(frames):
    if not frames:
        return 0.0
    t = sum(a * a + b * b for a, b in frames)
    return math.sqrt(t / (2 * len(frames)))


def volume(dump, seconds, num, den):
    orate, ochannels, out = read_wav(dump)
    if orate != OUT_RATE or ochannels != 2:
        raise ValueError("%s: %d Hz %d channels, expected 48000 Hz stereo" % (dump, orate, ochannels))
    s1 = first_nonsilent(out)
    if s1 < 0:
        return False, "dump is silent"
    # The start of the last segment: the first sound after the last run of >= 2000 silent frames.
    run, gap_end = 0, -1
    for i in range(s1, len(out)):
        if silent(out[i]):
            run += 1
        else:
            if run >= 2000:
                gap_end = i
            run = 0
    if gap_end < 0:
        return False, "no silent gap before a last segment"
    s3 = gap_end
    n = len(out) - s3
    want = seconds * OUT_RATE
    # audsrv_quit drops what is still queued: at most the 48000 Hz stereo ring (20480 bytes).
    if n < want - 5120 - OUT_RATE // 10:
        return False, "last segment has %d frames, expected about %d" % (n, want)
    worst = 0
    for i in range(n):
        a, b = out[s1 + i], out[s3 + i]
        for c in range(2):
            d = abs(b[c] - a[c] * num / den)
            if d > worst:
                worst = d
    r1, r3 = rms(out[s1:s1 + n]), rms(out[s3:s3 + n])
    ratio = r3 / r1 if r1 else 0.0
    summary = "segment at frame %d (%d frames) vs frame %d: rms %.1f / %.1f = %.5f (want %.5f), worst sample error %.2f LSB" % (
        s3, n, s1, r3, r1, ratio, num / den, worst)
    if r1 < 0.05 * 32768:
        return False, summary + " (first segment nearly silent)"
    if worst > 1.0 or abs(ratio - num / den) > 0.002 * num / den:
        return False, summary
    return True, summary


def main(argv):
    try:
        if len(argv) >= 3 and argv[0] == "zoh":
            opts = dict(zip(argv[3::2], argv[4::2]))
            ok, msg = zoh(argv[1], argv[2], int(opts["--offset"], 0), int(opts["--rate"]), int(opts["--channels"]),
                          int(opts["--max-lost"]))
        elif len(argv) >= 2 and argv[0] == "volume":
            opts = dict(zip(argv[2::2], argv[3::2]))
            ok, msg = volume(argv[1], int(opts["--seconds"]), int(opts["--num"], 0), int(opts["--den"], 0))
        else:
            print(__doc__, file=sys.stderr)
            return 2
    except (KeyError, ValueError, OSError) as e:
        print("wav-check: %s" % e, file=sys.stderr)
        return 2
    print("wav-check %s: %s: %s" % (argv[0], "OK" if ok else "FAIL", msg))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
