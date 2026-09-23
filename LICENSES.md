# LICENSES ledger

Every dependency, borrowed file, and toolchain image. Add the row before the code lands.

| component | path in repo | upstream URL | commit/tag | license | sha256 | notes |
|---|---|---|---|---|---|---|
| ps2emu pieces | platforms/ps2, src/ingest, src/common, tests | ../ps2emu (local, no remote) | 1928ff1 (+ untracked ee_decode.h) | own code (Ethan Aldrich), no upstream LICENSE | – | relicensed under this repo's LICENSE once chosen; one-way flow (DECISIONS #4) |
| ps2dev/ps2dev image | docker/ps2dev.Dockerfile | https://hub.docker.com/r/ps2dev/ps2dev | (digest filled by task 2) | GPL/AFL mix (toolchain only; not linked into outputs) | – | ee-gcc 15.2.0 |
