# TARGETS ledger

Every target and reference ELF must have a row before it is used. `status` is one of
candidate / verified (license + commit + sha256 recorded) / building / passing.

| # | name | URL | commit | license | sha256 | status |
|---|---|---|---|---|---|---|
| 0 | hello.elf, hello_sym.elf (own, freestanding) | this repo, tests/elf | – | same as repo | hello.elf f59606a9eea990970be5baa0c504634c070ed43b122e336fa035693cceb63054; hello_sym.elf 4fea66791dda23dc9c784b809870fd8a37b79622878cd455b507eaa91618f8f4 | building |
| 1 | ps2autotests (all 24 EE cpu tests: ee, ee_cop0, ee_fpu, ee_simd, vu0_macro; 11 built from source, 13 that no longer build with the current toolchain taken as upstream's prebuilt ELFs, see tests/elf/autotests.mk and DECISIONS.md #11) | https://github.com/unknownbrackets/ps2autotests (submodule third_party/ps2autotests) | 97469ffbed8631277b94e28d01dabd702aa97ef3 (2019-11-16) | ISC | manifests (every ELF and every real-hardware .expected under tests/elf/bin/autotests/ is listed with its own sha256; `make elf` regenerates both byte for byte): SHA256SUMS (own builds, 11 ELFs + 11 .expected) 96f013089ac3e3023e25a2eebcca104cc8392a3e7a434dcd1b315202084fb1fa; SHA256SUMS.upstream (upstream prebuilt, 13 ELFs + 13 .expected) 3fad873bd9112ee4d30b28e008e3976f3cbd3a89f6f4f3b6c7ac4d6ee99b737d | building |
| 2 | ps2sdk samples | https://github.com/ps2dev/ps2sdk | – | AFL-2.0 | – | candidate |
| 2 | gsKit examples | https://github.com/ps2dev/gsKit | – | AFL-2.0 | – | candidate |
| 3 | Tyra demos | https://github.com/h4570/tyra | – | Apache-2.0 | – | candidate |
| 4 | Doom port | https://github.com/lukaszdk/ps2doom (no LICENSE file; id Doom is GPL-2) or https://github.com/Arawn-Davies/PS2Doom-sources (GPL-2), plus Freedoom (BSD-3) | – | GPL-2 (verify) | – | candidate |
| 5 | Quake port (optional) | needs research; LibreQuake https://github.com/lavenderdotpet/LibreQuake | – | GPL-2 / own | – | candidate |
| 5 | uLaunchELF (optional) | https://github.com/ps2homebrew/wLaunchELF | – | verify | – | candidate |
| oracle | Play! | https://github.com/jpd002/Play- | – | BSD-2-Clause | – | candidate |
