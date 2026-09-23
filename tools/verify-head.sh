#!/bin/sh
# Commit gate: prove that the COMMITTED tree (HEAD, or the given ref) is green, independent
# of whatever uncommitted work sits in the working copy. Checks the ref out into a
# detached worktree under .verify/ (gitignored, bind-mounted into the container) and runs the
# full `make check` there with a build tree on the named volume. Run from the repo root on the host.
set -eu
ref=${1:-HEAD}
git worktree remove --force .verify/tree 2>/dev/null || true
mkdir -p .verify
git worktree add --detach .verify/tree "$ref" >/dev/null
docker compose run --rm -w /work/.verify/tree build make check BUILD_DIR=/work/build/verify 2>&1 | tail -25
git worktree remove --force .verify/tree
echo "VERIFY_HEAD_DONE $(git rev-parse --short "$ref")"
