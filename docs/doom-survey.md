# Doom target: licence and port survey (M4.4, 2026-10-19)

Research only: nothing was fetched into the repo. Q10-Q12 were the open decisions (decided in DECISIONS #56).
The four criteria: (1) a clear GPL-2-compatible licence for every file we build; (2) builds with
the modern ps2dev image (ps2sdk + ee-gcc, newlib, gsKit); (3) the same game source builds natively
for Linux, for the demo-playback checksum; (4) plays Freedoom and a demo deterministically.

## Candidates

| Candidate | Commit | Licence | Verdict |
|---|---|---|---|
| lukaszdk/ps2doom | 65830d620e5827dda241f629b1cfc0b7971edc6f (2011-04-08) | no LICENSE; `DOOMLIC.TXT` (id's limited-use, "educational purposes only"); id files carry the "DOOM Source Code License" header (SDL Doom on linuxdoom-1.10, from before the 1999 GPL release) | rejected: (1). Also old toolchain (SDL 1.2 from svn.ps2dev.org, `-lmf`), a bundled savegame |
| Arawn-Davies/PS2Doom-sources | 7402b080ef5efa743ee8f3daa3b1de41fb5cb3f0 (2022-03-26) | repo LICENSE is GPL-2, but the content is `ps2doom_v1050.zip` (sha256 22402a208ceeb23d79376a3dafcb359a2b8552c69acbdd9efdb6c855410aceac; cosmito's 2010 v1.0.5.0 of the port above), whose sources still carry the DOOM Source Code License | rejected: (1). Also prebuilt 2007-2009 IRX modules of unknown origin, prebuilt ELF, needs rom0:XSIO2MAN/XMCMAN/XMCSERV/UDNL, VS2005 only |
| Arawn-Davies/ps2oom | e3942e0c47cb515cdc8044717838d81339809432 (2026-06-15) | GPL-2 (LICENSE; doomgeneric/Chocolate Doom headers; dbopl GPL-2+) | not the target: modified core (`__PS2__` hooks, raised limits, g_game/p_user changes); `ps2/title_image.raw` is "public-domain art" in the README but "id box art, personal use" in the Makefile; unattributed IRX blob `ps2/cdfs_irx.c` (unused); boot through a menu you drive with the pad, multi-ELF handoff, USB/cdfs; no native Linux build. Good GPL-2 reference: gsKit PSMT8 backend, audsrv sound (embeds ps2sdk audsrv.irx/libsd.irx) |
| Arawn-Davies/doomgeneric-ps2 | 80024dc98891f74ddd803fc76ba127a9c0598d9f (2022-12-01) | no LICENSE | rejected: (1); "barely works", bundles WADs |
| dirsors/dgps2 | b2c3045a740e7bf34d10df9bbb844b987bede23e (2023-01-06) | GPL-2 | rejected: Makefile.ps2 has broken object names; the PS2 backend is a copy of the SDL one |
| Dr1mS/PS2-Doom (6fbfe1bc, 2026-08-09), Wolf3s/glDoom-ps2 | - | DOOMLIC.TXT | rejected: (1) |
| Doom-modding-and-etc/ps2-russian-doom, 7dog123/ps2prboom | - | GPL-2 | not chosen: prebuilt .a/.o and WADs committed / SDL 1.2 + mikmod stack, builds unverified |
| **own layer on ozkl/doomgeneric** | e257a09527062bfb986b6e5e0780839b6cbd5b71 (2026-10-11) | GPL-2 (LICENSE); 177/192 .c/.h carry GPL headers, none the DOOM Source Code License; the 14 without a header fall under the repo LICENSE (`doomgeneric_linuxvt.c` has a copyright line and no licence statement: not built) | **recommended** |

ps2sdk-ports and the ps2dev / ps2homebrew organisations have no Doom.

## Recommended design (Q10)
- Pristine doomgeneric core from the pinned archive; our layer implements `DG_Init`,
  `DG_DrawFrame`, `DG_SleepMs`, `DG_GetTicksMs`, `DG_GetKey`, `DG_SetWindowTitle` and `main()`.
- PS2: gsKit video (CT32, or PSMT8+CLUT under `CMAP256`); a virtual clock advanced only by
  `DG_SleepMs`/frames, identical on both builds (`D_Display`'s wipe loop polls `I_GetTime`, so a
  real clock varies the number of wipe frames); libpad (M4.1) and audsrv (M4.2) later; WAD through
  newlib `fopen("host:freedoom2.wad")` and the existing fileio HLE; arguments built into `main()`
  (`-iwad host:freedoom2.wad -timedemo demo1 -statdump -`), since argv delivery is unverified.
- Linux reference: the same core plus a headless backend of ours.
- Checksum: upstream has none; the layer prints a per-frame hash of `DG_ScreenBuffer`. The
  `-timedemo` end line's realtics/fps part varies with the machine and is excluded; the gametic
  count is deterministic. Doom's simulation is fixed-point; floating point outside it is unverified.

## Freedoom
- v0.13.0 (2024-01-29), latest stable. https://github.com/freedoom/freedoom/releases/download/v0.13.0/freedoom-0.13.0.zip,
  sha256 3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59 (upstream
  `freedoom-0.13.0-CHECKSUM`, PGP-signed; signature not yet verified). No per-WAD hashes upstream.
- BSD-3-Clause (`COPYING.adoc`, (c) 2001-2024 Contributors to the Freedoom project).
- Demo lumps are format 109 (vanilla 1.9), doomgeneric's default. Phase 2 (freedoom2.wad) DEMO1:
  MAP03, single player, ~2664 tics (~76 s); its 0.13.0 replacement fixed a desync. Phase 1 DEMO1:
  E1M6, single, ~7117 tics. DEMO2/4 of phase 2 and DEMO2-4 of phase 1 are co-op (playback
  unverified in doomgeneric). Demos only stay in sync with the map data they were recorded on, so the WAD is pinned to 0.13.0.
  PS2 and native run the same engine, so their checksums can match even if a demo desyncs;
  statdump shows whether the level was finished.

## Risks
1. GPL-2 layer and GPL binary inside the all-rights-reserved repo (Q11).
2. WAD size (tens of MB) vs. the 8 MB tracked-file limit and offline `make check` (Q12).
3. Determinism of wipes/`TryRunTics` (virtual clock), the nondeterministic fps line.
4. argv on PS2 unverified (avoided by built-in arguments).
5. Unverified that the pristine core builds unpatched with ee-gcc 15 (inferred from ps2oom building
   the same tree in the ps2dev image): `strcasecmp`/`mkdir` glue, the 6 MiB zone, large `host:` reads.
6. Co-op demo playback, and whether phase 2 DEMO1 finishes MAP03, unverified.
7. Our own layer exercises less of the PS2 than a third-party port unless it uses audsrv + libpad.
