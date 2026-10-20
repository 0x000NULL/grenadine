#!/usr/bin/env python3
"""Prints facts about a 16-bit PCM WAV file, one `key value` per line (recomp M4.2 audio tests):

    frames <n>          sample frames in the data chunk
    rate <hz>           channels <n>
    seconds <s>         frames / rate
    rms <r>             root mean square over every sample of every channel, full scale = 32768
    peak <p>            largest |sample|
    nonsilent_from <s>  time of the first non-zero sample (-1 if the file is silent)
    sha256 <hex>        of the whole file

    python3 -I tools/wav-stats.py <file.wav>

Only what recomp's --audio-wav writes is supported (RIFF/WAVE, PCM, 16-bit); anything else exits 2.
"""
import hashlib
import math
import struct
import sys


def main(path):
    data = open(path, "rb").read()
    if len(data) < 44 or data[0:4] != b"RIFF" or data[8:12] != b"WAVE":
        print("wav-stats: %s: not a RIFF/WAVE file" % path, file=sys.stderr)
        return 2
    pos = 12
    fmt = None
    pcm = None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", body)
        elif cid == b"data":
            pcm = body
        pos += 8 + size + (size & 1)
    if fmt is None or pcm is None or fmt[0] != 1 or fmt[5] != 16:
        print("wav-stats: %s: not 16-bit PCM" % path, file=sys.stderr)
        return 2
    channels, rate = fmt[1], fmt[2]
    n = len(pcm) // 2
    samples = struct.unpack("<%dh" % n, pcm[:2 * n])
    total = 0
    peak = 0
    first = -1
    for i, v in enumerate(samples):
        total += v * v
        a = -v if v < 0 else v
        if a > peak:
            peak = a
        if first < 0 and v != 0:
            first = i
    frames = n // channels if channels else 0
    rms = math.sqrt(total / n) / 32768.0 if n else 0.0
    print("frames %d" % frames)
    print("rate %d" % rate)
    print("channels %d" % channels)
    print("seconds %.3f" % (frames / rate if rate else 0.0))
    print("rms %.6f" % rms)
    print("peak %d" % peak)
    print("nonsilent_from %.3f" % ((first // channels) / rate if first >= 0 else -1))
    print("sha256 %s" % hashlib.sha256(data).hexdigest())
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    sys.exit(main(sys.argv[1]))
