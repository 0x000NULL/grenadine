#!/usr/bin/env bash
# Commit gate: prove that the COMMITTED tree (HEAD, or the given ref) is green, independent
# of whatever uncommitted work sits in the working copy. Checks the ref out into a
# detached worktree under .verify/ (gitignored, bind-mounted into the container) and runs the
# full `make check` there with a build tree on the named volume. Run from the repo root on the
# host (Git Bash). Prints VERIFY_HEAD_OK only if every step passed.
set -euo pipefail
ref=${1:-HEAD}
git worktree remove --force .verify/tree 2>/dev/null || true
mkdir -p .verify
git worktree add --detach .verify/tree "$ref" >/dev/null
# MSYS_NO_PATHCONV stops Git Bash from rewriting /work/... into a Windows path.
rc=0
MSYS_NO_PATHCONV=1 docker compose run --rm -w /work/.verify/tree build \
  make check BUILD_DIR=/work/build/verify > .verify/check.log 2>&1 || rc=$?
tail -12 .verify/check.log
git worktree remove --force .verify/tree
# Inside the container the worktree's .git pointer is a Windows path, so the legal scan there sees
# an empty file list; run it on the host against the index as well.
sh tools/legal-scan.sh || rc=1
if [ "$rc" -eq 0 ] && grep -q RECOMP_CHECK_OK .verify/check.log; then
  echo "VERIFY_HEAD_OK $(git rev-parse --short "$ref")"
else
  echo "VERIFY_HEAD_FAIL $(git rev-parse --short "$ref") rc=$rc"; exit 1
fi
