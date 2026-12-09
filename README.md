# recomp (Grenadine)

> M0-M4 passed (M4 gate 2026-10-21, version 0.0.5-m4: the IOP HLE with pad, audio and memory
> card, and Doom running translated; docs/m4-results.md). Next: live play, then M5.

ROM → native binary pipeline, PS2 first. `recomp build <rom|elf> --platform ps2 --target
x86_64-windows` produces a standalone binary of an open-source PS2 homebrew title: statically
translated R5900 code with an embedded fallback interpreter and a profile-guided re-translation loop.

Name: the tool and the repo are `recomp`; the brand is **Grenadine**, Fruit Basket No. 3
("pomegranate, pressed"). The brand kit lives in docs/branding/ (see its README.txt).

MIT licensed (see `LICENSE`). Third-party components keep their own licences (`LICENSES.md`); the
Doom test layer in tests/elf/doom/ is GPL-2. The Fruit Basket and Grenadine names, marks and
artwork are not covered by the MIT License; see `NOTICE`. See `CONTRIBUTING.md` for the rules,
building and testing, `DECISIONS.md` for the design decisions and `TARGETS.md` for the targets.

Build (host forwards into Docker): `make check` (on a host whose GNU make is `gmake`, `gmake check`).
