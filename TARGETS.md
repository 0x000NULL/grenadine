# TARGETS ledger

Every target and reference ELF must have a row before it is used. `status` is one of
candidate / verified (license + commit + sha256 recorded) / building / passing.

| # | name | URL | commit | license | sha256 | status |
|---|---|---|---|---|---|---|
| 0 | hello.elf, hello_sym.elf (own, freestanding) | this repo, tests/elf | – | same as repo | hello.elf f59606a9eea990970be5baa0c504634c070ed43b122e336fa035693cceb63054; hello_sym.elf 4fea66791dda23dc9c784b809870fd8a37b79622878cd455b507eaa91618f8f4 | building |
| 1 | ps2autotests | https://github.com/unknownbrackets/ps2autotests | – | ISC | – | candidate |
| 2 | ps2sdk samples | https://github.com/ps2dev/ps2sdk | – | AFL-2.0 | – | candidate |
| 2 | gsKit examples | https://github.com/ps2dev/gsKit | – | AFL-2.0 | – | candidate |
| 3 | Tyra demos | https://github.com/h4570/tyra | – | Apache-2.0 | – | candidate |
| 4 | Doom port | https://github.com/lukaszdk/ps2doom (no LICENSE file; id Doom is GPL-2) or https://github.com/Arawn-Davies/PS2Doom-sources (GPL-2), plus Freedoom (BSD-3) | – | GPL-2 (verify) | – | candidate |
| 5 | Quake port (optional) | needs research; LibreQuake https://github.com/lavenderdotpet/LibreQuake | – | GPL-2 / own | – | candidate |
| 5 | uLaunchELF (optional) | https://github.com/ps2homebrew/wLaunchELF | – | verify | – | candidate |
| oracle | Play! | https://github.com/jpd002/Play- | – | BSD-2-Clause | – | candidate |
