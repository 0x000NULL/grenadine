# recomp

ROM → native binary pipeline, PS2 first. `recomp build <rom|elf> --platform ps2 --target
x86_64-windows` produces a standalone binary of an open-source PS2 homebrew title: statically
translated R5900 code with an embedded fallback interpreter and a profile-guided re-translation loop.

Private; all rights reserved (LICENSE). Third-party components keep their own licenses (LICENSES.md). See CONTRIBUTING.md for
the operating rules, PLAN.md for the full specification, STATUS.md for progress.

Build (host forwards into Docker): `make check`.
