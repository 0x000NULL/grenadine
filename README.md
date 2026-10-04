# recomp (Grenadine)

> **PAUSED 2026-10-03** after M3.4. M0, M1 and M2 passed; M3.1-M3.4 are done, M3.5 and M3.6 are
> open. No feature work while paused. Resume point: **M3.5a** (primitive assembly + untextured
> raster), the first item of STATUS.md "Next 3".

ROM → native binary pipeline, PS2 first. `recomp build <rom|elf> --platform ps2 --target
x86_64-windows` produces a standalone binary of an open-source PS2 homebrew title: statically
translated R5900 code with an embedded fallback interpreter and a profile-guided re-translation loop.

Name: the tool and the repo are `recomp`; the brand is **Grenadine**, Fruit Basket No. 3
("pomegranate, pressed"). The brand kit lives in docs/branding/ (see its README.txt).

Private; all rights reserved (LICENSE). Third-party components keep their own licenses (LICENSES.md). See CONTRIBUTING.md for
the operating rules, PLAN.md for the full specification, STATUS.md for progress.

Build (host forwards into Docker): `gmake check` on the Windows host (GNU make is `gmake` there;
`make` is not on PATH). Inside the container, or on a host whose GNU make is `make`, `make check`.
