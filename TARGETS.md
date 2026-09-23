# TARGETS ledger

Every target and reference ELF must have a row before it is used. `status` is one of
candidate / verified (license + commit + sha256 recorded) / building / passing.

| # | name | URL | commit | license | sha256 | status |
|---|---|---|---|---|---|---|
| 0 | hello.elf, hello_sym.elf (own, freestanding) | this repo, tests/elf | – | same as repo | hello.elf f59606a9eea990970be5baa0c504634c070ed43b122e336fa035693cceb63054; hello_sym.elf 4fea66791dda23dc9c784b809870fd8a37b79622878cd455b507eaa91618f8f4 | building |
| 1 | ps2autotests (all 24 EE cpu tests: ee, ee_cop0, ee_fpu, ee_simd, vu0_macro). Conformance set = upstream's prebuilt ELF for all 24, in tests/elf/bin/autotests/; the 11 tests that still build with today's toolchain are also built from source as reproducibility artifacts in tests/elf/bin/autotests-own/ (not conformance inputs); see tests/elf/autotests.mk and DECISIONS.md #11 | https://github.com/unknownbrackets/ps2autotests (submodule third_party/ps2autotests) | 97469ffbed8631277b94e28d01dabd702aa97ef3 (2019-11-16) | ISC | manifests (every ELF and every real-hardware .expected is listed with its own sha256; `make elf` regenerates both byte for byte): tests/elf/bin/autotests/SHA256SUMS.upstream (upstream prebuilt, 24 ELFs + 24 .expected) 51558677671bb009a749cb2661f6f790fbdd67862da5d78591f66df997e06e55; tests/elf/bin/autotests-own/SHA256SUMS (own builds, 11 ELFs + 11 .expected) 96f013089ac3e3023e25a2eebcca104cc8392a3e7a434dcd1b315202084fb1fa | building |
| 2 | ps2sdk samples | https://github.com/ps2dev/ps2sdk | – | AFL-2.0 | – | candidate |
| 2 | gsKit examples | https://github.com/ps2dev/gsKit | – | AFL-2.0 | – | candidate |
| 3 | Tyra demos | https://github.com/h4570/tyra | – | Apache-2.0 | – | candidate |
| 4 | Doom port | https://github.com/lukaszdk/ps2doom (no LICENSE file; id Doom is GPL-2) or https://github.com/Arawn-Davies/PS2Doom-sources (GPL-2), plus Freedoom (BSD-3) | – | GPL-2 (verify) | – | candidate |
| 5 | Quake port (optional) | needs research; LibreQuake https://github.com/lavenderdotpet/LibreQuake | – | GPL-2 / own | – | candidate |
| 5 | uLaunchELF (optional) | https://github.com/ps2homebrew/wLaunchELF | – | verify | – | candidate |
| oracle | Play! | https://github.com/jpd002/Play- | – | BSD-2-Clause | – | candidate |
