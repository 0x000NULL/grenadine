# LICENSES ledger

Every dependency, borrowed file, and toolchain image. Add the row before the code lands.

| component | path in repo | upstream URL | commit/tag | license | sha256 | notes |
|---|---|---|---|---|---|---|
| ps2emu pieces | platforms/ps2, src/ingest, src/common, tests | ../ps2emu (local, no remote) | 1928ff1 (+ untracked ee_decode.h) | own code (Ethan Aldrich), no upstream LICENSE | – | relicensed under this repo's LICENSE once chosen; one-way flow (DECISIONS #4) |
| ps2dev/ps2dev image | docker/ps2dev.Dockerfile | https://hub.docker.com/r/ps2dev/ps2dev | sha256:79c24d3762f5cfeee0beabeacc94480fe580d379d3e48a0bfbac681a8895daf6 | GPL/AFL mix (toolchain only; not linked into outputs) | – | ee-gcc 15.2.0 |
| doctest | third_party/doctest/doctest.h | https://github.com/doctest/doctest | 2.4.x (copied from ../ps2emu) | MIT | – | single header, tests only |
| PS2Recomp (reference only, nothing copied) | – (clone lives in the `recomp-build` volume, `/work/build/eval-ps2recomp`) | https://github.com/ran-j/PS2Recomp | 75d729ce40d7eed9649fd4bb05628dee520f3d0c | GPL-3.0 | – | day-1 evaluation via tools/eval_ps2recomp.sh; DECISIONS #5; fork decision pending QUESTIONS Q1 |
| libchdr | third_party/libchdr | https://github.com/rtissera/libchdr | 8e7b8bd32bc676b7e5c6b42fe7d2daca986c4a0d | BSD-3-Clause | – | built only with -DRECOMP_DISC=ON; bundles lzma 26.02 (public domain), miniz 3.1.2 (MIT), zstd 1.5.7 (BSD), dr_flac (public domain / MIT); copied via ../ps2emu |
