# recomp (Grenadine)

Grenadine is a PlayStation 2 static recompiler that turns a PS2 program into a native Windows x86-64 binary, part of Fruit Basket: 15 console emulators and one launcher; development is paused and there is no release build.

[![Download the Fruit Basket launcher](https://img.shields.io/badge/download-Fruit%20Basket%20launcher-c0392b)](https://projects.ethanaldrich.net/fruit-basket/launcher/)

Grenadine itself has no download. Pomegranate, the PS2 emulator: https://projects.ethanaldrich.net/fruit-basket/pomegranate/

Formerly ps2recomp.

M0 to M4 have passed. The M4 gate was on 2026-10-21 with version 0.0.5-m4. That version has the IOP HLE with pad,
audio and memory card, and Doom running translated (docs/m4-results.md). Next is live play, and then M5.

It's a ROM to native binary pipeline, and PS2 is the first platform.
`recomp build <rom|elf> --platform ps2 --target x86_64-windows` produces a standalone binary of an open-source PS2
homebrew title. That's statically translated R5900 code with an embedded fallback interpreter. It also has a
profile-guided re-translation loop.

The tool and the repo are called `recomp`. The brand is Grenadine, Fruit Basket No. 3 ("pomegranate, pressed"). The
brand kit is in docs/branding/ (see its README.txt).

## How it's built

Most of this code is written by an AI coding agent. I set the rules it works under and the
documents it can use. I write some of the code myself and review the rest. I test the builds by
hand and decide what ships.

## Licence

MIT licensed (see `LICENSE`). Third-party components keep their own licences (`LICENSES.md`). The Doom test layer
in tests/elf/doom/ is GPL-2. The MIT License doesn't cover the Fruit Basket and Grenadine names, marks and artwork.
See `NOTICE`.

`CONTRIBUTING.md` has the rules, building and testing. `DECISIONS.md` has the design decisions, and `TARGETS.md`
has the targets.

To build, run `make check`. The host forwards it into Docker. On a host whose GNU make is `gmake`, use
`gmake check`.
