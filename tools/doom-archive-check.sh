#!/bin/sh
# Identity of the pinned doomgeneric archive (TARGETS.md #5, LICENSES.md; DECISIONS #68, review N6).
# Used by tools/doom-fetch.sh, tests/elf/doom.mk and tools/doom-native.sh.
#
#   tools/doom-archive-check.sh <doomgeneric-<commit>.tar.gz>
#
# GitHub builds commit archives on demand and has changed their bytes before (compression), so the
# archive sha256 recorded at the first fetch may stop matching a fresh download of the same commit.
# The identity is therefore the extracted tree: DG_TREE_SHA256 = sha256 of the lines
# `sha256sum` prints for every regular file under doomgeneric-<commit>/, paths "./<relative path>",
# sorted bytewise (LC_ALL=C sort -z), i.e.
#   (cd doomgeneric-<commit> && find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum) | sha256sum
# (212 files; the archive holds only regular files and directories). The archive passes if its own
# sha256 is the recorded one, or else if its tree is: a re-archived download is accepted on tree
# identity and named on stdout, so the new archive sha256 can be recorded. Exit 0 = the pinned
# source, 1 = anything else. Prints DOOM_ARCHIVE_OK <how>.
set -eu
DG_COMMIT=e257a09527062bfb986b6e5e0780839b6cbd5b71
DG_SHA256=26f8f60daa6c6e4d3c01e5eac9fb700d592dede803d13ac848154ff356b2a2e7
DG_TREE_SHA256=6d7835a27e8764a3a8280e76e9e75897070d813e63952ce7abfecac6ff3dde77

[ $# -ge 1 ] && [ -f "$1" ] || { echo "doom-archive-check: usage: $0 <doomgeneric tarball> (file missing?)" >&2; exit 1; }
tar=$1
have=$(sha256sum "$tar" | cut -d' ' -f1)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT INT TERM
tar -xzf "$tar" -C "$t" || { echo "doom-archive-check: $tar does not unpack" >&2; exit 1; }
[ -d "$t/doomgeneric-$DG_COMMIT" ] || { echo "doom-archive-check: $tar has no doomgeneric-$DG_COMMIT/" >&2; exit 1; }
tree=$( (cd "$t/doomgeneric-$DG_COMMIT" && find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum) \
        | sha256sum | cut -d' ' -f1)
if [ "$tree" != "$DG_TREE_SHA256" ]; then
    echo "doom-archive-check: $tar: tree sha256 $tree, expected $DG_TREE_SHA256 (archive sha256 $have)" >&2
    exit 1
fi
if [ "$have" = "$DG_SHA256" ]; then
    echo "DOOM_ARCHIVE_OK archive sha256 $have, tree sha256 $tree"
else
    echo "doom-archive-check: NOTE $tar is a different archive of the same tree (sha256 $have, recorded $DG_SHA256):" \
         "GitHub re-archived it; accepted on tree identity"
    echo "DOOM_ARCHIVE_OK tree sha256 $tree (archive sha256 $have)"
fi
