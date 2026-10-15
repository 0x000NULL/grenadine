# recomp (Grenadine)

> M0, M1, M2 and M3 passed (M3: all 20 gsKit examples SSIM >= 0.97 vs Play!, interp and translated,
> docs/gskit-results.md). Stopped 2026-10-14 after the M3 gate; M4 (IOP HLE) has not started.

ROM → native binary pipeline, PS2 first. `recomp build <rom|elf> --platform ps2 --target
x86_64-windows` produces a standalone binary of an open-source PS2 homebrew title: statically
translated R5900 code with an embedded fallback interpreter and a profile-guided re-translation loop.

Name: the tool and the repo are `recomp`; the brand is **Grenadine**, Fruit Basket No. 3
("pomegranate, pressed"). The brand kit lives in docs/branding/ (see its README.txt).

Private; all rights reserved (LICENSE). Third-party components keep their own licenses (LICENSES.md). See CONTRIBUTING.md for
the operating rules, PLAN.md for the full specification, STATUS.md for progress.

Build (host forwards into Docker): `gmake check` on the Windows host (GNU make is `gmake` there;
`make` is not on PATH). Inside the container, or on a host whose GNU make is `make`, `make check`.
