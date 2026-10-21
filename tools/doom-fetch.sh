#!/bin/sh
# Doom target inputs (TARGETS.md #5, DECISIONS #56/#60): fetch the pinned doomgeneric archive and
# Freedoom 0.13.0 into the ignored cache cache/doom/, verify every sha256, unpack.
#
#   tools/doom-fetch.sh [--pgp]
#
# Layout (all under cache/doom/, never committed; the WAD alone is 28 MB):
#   dl/doomgeneric-<commit>.tar.gz   pinned GitHub archive (tests/elf/doom.mk and
#                                    tools/doom-native.sh build from it; doom.mk fetches it itself
#                                    when this script has not run)
#   dl/freedoom-0.13.0.zip           upstream release zip
#   host/freedoom2.wad               the IWAD; host/ is the directory to pass as --host-dir
#   host/COPYING.txt, host/CREDITS.txt  Freedoom's licence (BSD-3-Clause) and credits, kept with it
#
# A file already in the cache is re-verified, not re-downloaded; a cached file with a wrong hash
# is an error (delete it by hand). The doomgeneric archive is checked by tools/doom-archive-check.sh:
# its recorded sha256, or else the sha256 of its extracted tree (a GitHub re-archive of the same
# commit is accepted on tree identity and named; DECISIONS #68). --pgp also checks upstream's signed freedoom-0.13.0-CHECKSUM
# against the release key, fetched from keys.openpgp.org into a throwaway GNUPGHOME (the
# pinned sha256 above is the gate either way). Needs curl, sha256sum, unzip (and gpg for --pgp).
# Prints DOOM_FETCH_OK at the end. `make check` never needs any of this.
set -eu
cd "$(dirname "$0")/.."

DG_COMMIT=e257a09527062bfb986b6e5e0780839b6cbd5b71
DG_URL=https://github.com/ozkl/doomgeneric/archive/$DG_COMMIT.tar.gz
FD_VER=0.13.0
FD_BASE=https://github.com/freedoom/freedoom/releases/download/v$FD_VER
FD_SHA256=3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59
WAD_SHA256=a8772e088847032510d97ba2312406a6998f21cbab44d4ff10696faa9c0ecd4b
COPYING_SHA256=7c62f2c520769c798774f416637eec4921e5f0aafdac1245ae7c8a8cf65fe102
CREDITS_SHA256=72364333d295c598d75ef9553d3b3661ad0b60e27271c87b7637c74b2f46918a
# Steven Elliott, who published the v0.13.0 release on GitHub and signed its CHECKSUM file.
FD_PGP_FPR=90BB5F797B0ED14D310F90BE39B3786A18C93DAD

PGP=0
[ "${1:-}" = "--pgp" ] && PGP=1
CACHE=cache/doom
mkdir -p "$CACHE/dl" "$CACHE/host"

die() { echo "doom-fetch: $*" >&2; exit 1; }

check() { # check <sha256> <file>
    echo "$1  $2" | sha256sum -c --quiet - >/dev/null 2>&1 || \
        die "sha256 mismatch: $2 is $(sha256sum "$2" | cut -d' ' -f1), expected $1"
}

fetch() { # fetch <url> <file> <sha256>
    if [ ! -f "$2" ]; then
        echo "doom-fetch: downloading $1"
        curl -fsSL --retry 3 -o "$2.part" "$1" || { rm -f "$2.part"; die "cannot download $1"; }
        check "$3" "$2.part"
        mv "$2.part" "$2"
    fi
    check "$3" "$2"
    echo "doom-fetch: ok $2"
}

DG_TAR=$CACHE/dl/doomgeneric-$DG_COMMIT.tar.gz
FD_ZIP=$CACHE/dl/freedoom-$FD_VER.zip
# doomgeneric: identity = the archive's recorded sha256, or else its extracted tree's
# (tools/doom-archive-check.sh: GitHub may re-archive a commit with different bytes; DECISIONS #68).
if [ ! -f "$DG_TAR" ]; then
    echo "doom-fetch: downloading $DG_URL"
    curl -fsSL --retry 3 -o "$DG_TAR.part" "$DG_URL" || { rm -f "$DG_TAR.part"; die "cannot download $DG_URL"; }
    sh tools/doom-archive-check.sh "$DG_TAR.part" || { mv "$DG_TAR.part" "$DG_TAR.rejected"; die "$DG_URL is not the pinned doomgeneric tree (kept as $DG_TAR.rejected)"; }
    mv "$DG_TAR.part" "$DG_TAR"
fi
sh tools/doom-archive-check.sh "$DG_TAR" || die "$DG_TAR is not the pinned doomgeneric tree (delete it by hand)"
echo "doom-fetch: ok $DG_TAR"
fetch "$FD_BASE/freedoom-$FD_VER.zip" "$FD_ZIP" "$FD_SHA256"

if [ $PGP = 1 ]; then
    command -v gpg >/dev/null || die "--pgp needs gpg"
    g=$(mktemp -d)
    trap 'rm -rf "$g"' EXIT
    curl -fsSL -o "$g/CHECKSUM" "$FD_BASE/freedoom-$FD_VER-CHECKSUM" || die "cannot download the CHECKSUM file"
    curl -fsSL -o "$g/key.asc" "https://keys.openpgp.org/vks/v1/by-fingerprint/$FD_PGP_FPR" || die "cannot fetch key $FD_PGP_FPR"
    GNUPGHOME="$g" gpg --batch --quiet --import "$g/key.asc" 2>/dev/null
    GNUPGHOME="$g" gpg --batch --status-fd 1 --verify "$g/CHECKSUM" 2>/dev/null \
        | grep -q "^\[GNUPG:\] VALIDSIG $FD_PGP_FPR " || die "PGP signature of freedoom-$FD_VER-CHECKSUM does not verify with $FD_PGP_FPR"
    grep -qx "SHA256 (freedoom-$FD_VER.zip) = $FD_SHA256" "$g/CHECKSUM" || die "signed CHECKSUM does not list $FD_SHA256"
    echo "doom-fetch: ok PGP signature of freedoom-$FD_VER-CHECKSUM by $FD_PGP_FPR, lists the pinned zip sha256"
fi

# Unpack the three files we use (unzip -o: the cache copy is always the zip's).
for f in freedoom2.wad:$WAD_SHA256 COPYING.txt:$COPYING_SHA256 CREDITS.txt:$CREDITS_SHA256; do
    n=${f%%:*}; h=${f#*:}
    if [ ! -f "$CACHE/host/$n" ] || ! echo "$h  $CACHE/host/$n" | sha256sum -c --quiet - >/dev/null 2>&1; then
        unzip -q -o -j "$FD_ZIP" "freedoom-$FD_VER/$n" -d "$CACHE/host"
    fi
    check "$h" "$CACHE/host/$n"
done
echo "doom-fetch: ok $CACHE/host/freedoom2.wad (+ COPYING.txt, CREDITS.txt)"
echo DOOM_FETCH_OK
