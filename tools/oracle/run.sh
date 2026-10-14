#!/bin/sh
# Play! oracle runner (M3.2). Runs inside the recomp-oracle container (compose service `oracle`):
#
#   tools/oracle/run.sh <elf> --frames N[,N2,...] --out <dir> [--host-dir <dir>] [--timeout S]
#                       [--keep-home] [--all-frames]
#
# For every requested frame F (ascending) it boots <elf> in a fresh Play! instance (libretro core,
# retroarch, xvfb, Mesa llvmpipe) and lets retroarch stop after F frames with a screenshot:
#   <out>/frame_FFFF.png   the core's output at retroarch frame F (native size, no scaling)
#   <out>/stdout.txt       the guest's stdout (Play!'s ps2_stdout.txt: EE printf through the IOP
#                          ioman/stdio HLE, SIF fileio writes to fd 1, and byte stores to the SIO
#                          TX register 0x1000F180) of the run with the LARGEST F
#   <out>/stdout_FFFF.txt  the same for every other run (for the frame-alignment check)
#   <out>/retroarch_FFFF.log  retroarch + core log of each run
#   <out>/meta.json        Play! commit, submodules digest, resolution, frames, runtime per run
#
# --all-frames (oracle v2, docs/oracle.md): ONE boot to the largest F. The patched core
# (docker/oracle/play-dump-frames.patch, PLAY_DUMP_DIR) dumps every presented frame, which become
# <out>/frame_0001.png .. frame_FFFF.png; frame F itself is retroarch's screenshot as in v1, and the
# run fails unless the core's dump of frame F has the same pixels. After a CRT size change (PAL
# 640x512, 480p 720x480) retroarch keeps its 640x448 window and nearest-scales the frame into it:
# then the screenshot must be exactly that scaling of the dump, the native-size dump becomes
# frame_FFFF.png (every frame keeps the size the core presented) and the screenshot is kept as
# frame_FFFF.retroarch.png. Smaller requested frames add nothing (all are written). Without the
# flag: v1, one boot per requested frame, unchanged.
#
# Frame semantics (docs/oracle.md "Frame alignment"): retroarch frame F is the F-th retro_run;
# Play!'s libretro core returns from retro_run after exactly one GS flip, and Play! flips at every
# VBLANK start (CGSHandler::SetVBlank). So frame F = the picture Play! presents at its F-th VBLANK
# start, the same instant recomp's `--frames F` stops at (DECISIONS #20). The measured offset is
# recorded in docs/oracle.md.
#
# No BIOS: Play! boots the ELF with its built-in HLE BIOS. Never add one.
set -eu

usage() {
    echo "usage: $0 <elf> --frames N[,N2,...] --out <dir> [--host-dir <dir>] [--timeout S] [--keep-home] [--all-frames]" >&2
    exit 2
}

CORE=${PLAY_CORE:-/opt/play/play_libretro.so}
ELF=""
FRAMES=""
OUT=""
HOSTDIR=""
TIMEOUT=300
KEEP=0
ALL=0
while [ $# -gt 0 ]; do
    case "$1" in
        --frames) FRAMES=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --host-dir) HOSTDIR=$2; shift 2 ;;
        --timeout) TIMEOUT=$2; shift 2 ;;
        --keep-home) KEEP=1; shift ;;
        --all-frames) ALL=1; shift ;;
        -*) usage ;;
        *) [ -z "$ELF" ] || usage; ELF=$1; shift ;;
    esac
done
[ -n "$ELF" ] && [ -n "$FRAMES" ] && [ -n "$OUT" ] || usage
[ -f "$ELF" ] || { echo "run.sh: no such ELF: $ELF" >&2; exit 2; }
[ -f "$CORE" ] || { echo "run.sh: Play! core not found at $CORE (run inside recomp-oracle)" >&2; exit 2; }
command -v retroarch >/dev/null || { echo "run.sh: retroarch missing (run inside recomp-oracle)" >&2; exit 2; }

ELF=$(realpath "$ELF")
mkdir -p "$OUT"
OUT=$(realpath "$OUT")
if [ -n "$HOSTDIR" ]; then
    [ -d "$HOSTDIR" ] || { echo "run.sh: --host-dir $HOSTDIR is not a directory" >&2; exit 2; }
    HOSTDIR=$(realpath "$HOSTDIR")
fi

# frames: comma list -> sorted unique positive integers
FLIST=$(echo "$FRAMES" | tr ',' '\n' | grep -E '^[0-9]+$' | awk '$1 > 0' | sort -n | uniq)
[ -n "$FLIST" ] || usage
LAST=$(echo "$FLIST" | tail -n 1)
[ "$ALL" = 0 ] || FLIST=$LAST

PLAY_COMMIT=$(cat /opt/play/PLAY_COMMIT 2>/dev/null || echo unknown)
SUBMOD_SHA=$(sha256sum /opt/play/PLAY_SUBMODULES 2>/dev/null | cut -d' ' -f1 || echo unknown)
ELF_SHA=$(sha256sum "$ELF" | cut -d' ' -f1)
RA_VERSION=$(retroarch --version 2>&1 | grep -o 'Version: *[0-9.]*' | head -n 1 | sed 's/Version: *//' || true)

RUNS_JSON=""
STATUS=0
for F in $FLIST; do
    TAG=$(printf '%04d' "$F")
    # Fresh home per run: Play! keeps config.xml, ps2_stdout.txt (append mode!) and memory cards
    # under $HOME/.local/share/Play Data Files; retroarch keeps its state next to our config.
    H=$(mktemp -d /tmp/oracle-home.XXXXXX)
    PDATA="$H/.local/share/Play Data Files"
    mkdir -p "$PDATA" "$H/ra/system" "$H/ra/saves" "$H/ra/states" "$H/ra/shots"
    DUMP=""
    if [ "$ALL" = 1 ]; then DUMP="$H/dump"; mkdir -p "$DUMP"; fi
    {
        echo '<?xml version="1.0" encoding="UTF-8"?>'
        echo '<Config>'
        # Open ps2_stdout.txt / ps2_stderr.txt for the guest's fd 1 / 2 (Iop_Ioman.cpp).
        echo '	<Preference Name="iop.fileio.stdlogging" Type="boolean" Value="true"/>'
        if [ -n "$HOSTDIR" ]; then
            echo "	<Preference Name=\"ps2.host.directory\" Type=\"path\" Value=\"$HOSTDIR\"/>"
            # this Play! commit reads the .v2 key (the old one is ignored and rewritten to the default)
            echo "	<Preference Name=\"ps2.host.directory.v2\" Type=\"path\" Value=\"$HOSTDIR\"/>"
        fi
        echo '</Config>'
    } > "$PDATA/config.xml"
    cat > "$H/ra/retroarch.cfg" <<EOF
config_save_on_exit = "false"
video_driver = "gl"
video_shared_context = "true"
video_vsync = "false"
video_gpu_screenshot = "false"
video_fullscreen = "false"
video_font_enable = "false"
video_windowed_fullscreen = "false"
video_window_save_positions = "false"
fps_show = "false"
video_scale = "1.0"
video_scale_integer = "false"
aspect_ratio_index = "21"
video_smooth = "false"
video_filter = ""
video_shader_enable = "false"
video_crop_overscan = "false"
video_rotation = "0"
audio_driver = "null"
audio_enable = "false"
audio_sync = "false"
input_joypad_driver = "null"
pause_nonactive = "false"
menu_driver = "rgui"
menu_show_start_screen = "false"
savestate_auto_load = "false"
savestate_auto_save = "false"
auto_screenshot_filename = "false"
screenshot_directory = "$H/ra/shots"
system_directory = "$H/ra/system"
savefile_directory = "$H/ra/saves"
savestate_directory = "$H/ra/states"
core_options_path = "$H/ra/core-options.cfg"
log_verbosity = "true"
libretro_log_level = "1"
EOF
    cat > "$H/ra/core-options.cfg" <<EOF
play_res_multi = "1x"
play_presentation_mode = "Original Size"
play_bilinear_filtering = "false"
EOF
    SHOT="$OUT/frame_$TAG.png"
    LOG="$OUT/retroarch_$TAG.log"
    rm -f "$SHOT"
    T0=$(date +%s.%N)
    RC=0
    # XDG_CONFIG_HOME must be unset: Play! puts its data there instead of $HOME/.local/share.
    env -u XDG_CONFIG_HOME HOME="$H" XDG_DATA_HOME="$H/.local/share" XDG_CACHE_HOME="$H/.cache" \
        ${DUMP:+PLAY_DUMP_DIR=$DUMP} timeout --kill-after=10 "$TIMEOUT" \
        xvfb-run -a -s "-screen 0 1280x1024x24 -nolisten tcp" \
        retroarch --config "$H/ra/retroarch.cfg" --verbose -L "$CORE" \
            --max-frames="$F" --max-frames-ss --max-frames-ss-path="$SHOT" \
            "$ELF" > "$LOG" 2>&1 || RC=$?
    T1=$(date +%s.%N)
    SECS=$(awk -v a="$T0" -v b="$T1" 'BEGIN { printf "%.2f", b - a }')
    SO="$PDATA/ps2_stdout.txt"
    if [ "$F" = "$LAST" ]; then DST="$OUT/stdout.txt"; else DST="$OUT/stdout_$TAG.txt"; fi
    if [ -f "$SO" ]; then cp "$SO" "$DST"; else : > "$DST"; fi
    if [ -s "$PDATA/ps2_stderr.txt" ]; then cp "$PDATA/ps2_stderr.txt" "$OUT/stderr_$TAG.txt"; fi
    SIZE="null"
    if [ -f "$SHOT" ]; then
        SIZE=$(python3 -c 'import struct,sys; d=open(sys.argv[1],"rb").read(24); print("[%d, %d]" % struct.unpack(">II", d[16:24]))' "$SHOT")
    else
        echo "run.sh: frame $F: no screenshot (retroarch exit $RC), see $LOG" >&2
        STATUS=1
    fi
    [ "$RC" = 0 ] || { echo "run.sh: frame $F: retroarch exit $RC" >&2; STATUS=1; }
    if [ -n "$DUMP" ] && [ -f "$SHOT" ]; then
        # v2: dumps 1..F-1 -> PNG; dump F must equal retroarch's own screenshot of frame F.
        python3 - "$(dirname "$0")" "$DUMP" "$OUT" "$F" <<'PYEOF' || STATUS=1
import sys
sys.dont_write_bytecode = True
sys.path.insert(0, sys.argv[1])
import ssim as S
dump, out, last = sys.argv[2], sys.argv[3], int(sys.argv[4])

def pam(n):
    d = open("%s/frame_%04d.pam" % (dump, n), "rb").read()
    end = d.index(b"ENDHDR\n") + 7
    hdr = dict(l.split(b" ", 1) for l in d[:end].split(b"\n")[1:-2])
    w, h = int(hdr[b"WIDTH"]), int(hdr[b"HEIGHT"])
    assert hdr[b"DEPTH"] == b"4" and len(d) - end == w * h * 4, "bad dump frame %d" % n
    rows = []
    for y in range(h):
        px = d[end + y * w * 4:end + (y + 1) * w * 4]
        r = bytearray(w * 3)
        r[0::3], r[1::3], r[2::3] = px[0::4], px[1::4], px[2::4]
        rows.append(r)
    return w, h, rows

for n in range(1, last):
    S.write_png("%s/frame_%04d.png" % (out, n), *pam(n))
shot_path = "%s/frame_%04d.png" % (out, last)
dimg, shot = pam(last), S.read_png(shot_path)
if dimg == shot:
    print("run.sh: --all-frames: wrote frames 1..%d; dump of frame %d == retroarch screenshot" % (last, last))
    sys.exit(0)

# The core never tells retroarch about a CRT size change (PAL 640x512, 480p 720x480), so retroarch
# keeps its 640x448 window and scales the core's frame into it (nearest, video_smooth off). Then the
# check is: the screenshot is exactly that scaling of the dump. The native-size dump becomes frame F,
# like every other frame; retroarch's picture is kept next to it.
def near(n, m, k):
    return min(n - 1, ((2 * k + 1) * n) // (2 * m))

def scaled(img, w, h):
    sw, sh, rows = img
    xs = [near(sw, w, x) for x in range(w)]
    res = []
    for y in range(h):
        r = rows[near(sh, h, y)]
        o = bytearray(3 * w)
        for x, sx in enumerate(xs):
            o[3 * x:3 * x + 3] = r[3 * sx:3 * sx + 3]
        res.append(o)
    return w, h, res

if dimg[:2] == shot[:2] or scaled(dimg, shot[0], shot[1]) != shot:
    sys.exit("run.sh: --all-frames: core dump of frame %d (%dx%d) != retroarch screenshot (%dx%d)" %
             (last, dimg[0], dimg[1], shot[0], shot[1]))
S.write_png("%s/frame_%04d.retroarch.png" % (out, last), *shot)
S.write_png(shot_path, *dimg)
print("run.sh: --all-frames: wrote frames 1..%d; dump of frame %d (%dx%d) == retroarch screenshot "
      "(%dx%d, nearest-scaled by the frontend), kept as frame_%04d.retroarch.png" %
      (last, last, dimg[0], dimg[1], shot[0], shot[1], last))
PYEOF
    fi
    # frame F may have been replaced by the native-size dump
    [ ! -f "$SHOT" ] || SIZE=$(python3 -c 'import struct,sys; d=open(sys.argv[1],"rb").read(24); print("[%d, %d]" % struct.unpack(">II", d[16:24]))' "$SHOT")
    [ -n "$RUNS_JSON" ] && RUNS_JSON="$RUNS_JSON,"
    RUNS_JSON="$RUNS_JSON
    {\"frame\": $F, \"png\": \"frame_$TAG.png\", \"size\": $SIZE, \"exit\": $RC, \"seconds\": $SECS}"
    if [ "$KEEP" = 1 ]; then echo "run.sh: kept home $H" >&2; else rm -rf "$H"; fi
done

cat > "$OUT/meta.json" <<EOF
{
  "oracle": "Play! libretro core + retroarch (xvfb, Mesa llvmpipe)",
  "play_commit": "$PLAY_COMMIT",
  "play_submodules_sha256": "$SUBMOD_SHA",
  "retroarch_version": "$RA_VERSION",
  "elf": "$(basename "$ELF")",
  "elf_sha256": "$ELF_SHA",
  "host_dir": $( [ -n "$HOSTDIR" ] && echo "\"$HOSTDIR\"" || echo null ),
  "mode": "$( [ "$ALL" = 1 ] && echo "all-frames (v2, one boot)" || echo "per-frame boots (v1)" )",
  "frame_semantics": "frame F = picture presented at Play!'s F-th VBLANK start (one GS flip per retro_run); see docs/oracle.md",
  "res_multiplier": 1,
  "stdout": "stdout.txt (run of frame $LAST)",
  "runs": [$RUNS_JSON
  ]
}
EOF
exit $STATUS
