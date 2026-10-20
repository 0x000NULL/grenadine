/*
 * dg_common.h - the part of recomp's Doom platform layer that the PS2 build
 * (doomgeneric_ps2.c) and the native Linux reference (doomgeneric_headless.c)
 * share: the virtual clock, the per-frame hash lines, the built-in arguments
 * and the exit handlers.
 *
 * Copyright (C) 2026 Ethan Aldrich, for the recomp project (Grenadine).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your option)
 * any later version. See tests/elf/doom/LICENSE. This directory is an
 * explicit exception to the repository's own LICENSE (DECISIONS.md #56).
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * Written for recomp; nothing here is taken from another Doom port.
 *
 * DG_DEMO selects the deterministic demo variant (doomdemo.elf and the native
 * reference, DECISIONS.md #60):
 *   - the clock is virtual: DG_GetTicksMs() = 1 + (sum of every DG_SleepMs
 *     argument so far) + floor(frames * 1000 / 35), frames = DG_DrawFrame calls
 *     so far; nothing reads a host or PS2 clock. It starts at 1 because
 *     i_timer.c treats a first reading of 0 as "no base time yet".
 *   - no input (DG_GetKey always returns 0);
 *   - built-in arguments -iwad <IWAD> -timedemo demo1 -nogui plus config files
 *     that do not exist (so a default.cfg left by a playable run cannot change
 *     the demo);
 *   - every DG_DrawFrame prints
 *       DGFRAME <frame> gametic <gametic> crc <crc32 of DG_ScreenBuffer>
 *     (CRC-32/ISO-HDLC, the zlib one, over DOOMGENERIC_RESX * DOOMGENERIC_RESY
 *     32-bit pixels as stored, little-endian 0x00RRGGBB);
 *   - the end of the timedemo (I_Error "timed N gametics in R realtics (F fps)",
 *     printed by the engine on stderr) is caught by an I_AtExit handler that
 *     prints
 *       DGEND frames <n> gametic <g> map <m> state <gamestate> leveltime <t>
 *             kills <k> items <i> secrets <s> health <h>
 *     and exits with status 0. Any other I_Error prints DGERROR and keeps the
 *     engine's exit(-1).
 * Lines starting with "DG" are the comparison set; everything else the engine
 * prints (including the realtics/fps line) is not compared.
 */
#ifndef DG_COMMON_H
#define DG_COMMON_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "doomgeneric.h"
#include "doomkeys.h"
#include "doomstat.h"
#include "d_loop.h"
#include "i_system.h"
#include "i_video.h"

extern boolean timingdemo; /* g_game.c; not declared in a header */

#ifndef DG_IWAD
#error "define DG_IWAD (the -iwad argument)"
#endif

static uint32_t dg_frames;

#ifdef DG_DEMO
static uint32_t dg_sleep_ms;

/* I_VideoBuffer is a Z_Malloc'd block nothing has drawn into when the first
 * wipe captures it as its start screen, i.e. stale zone memory that includes
 * heap pointers (measured: 80 pixels of the first wipe frames differ between
 * two native runs under ASLR). The demo variant zeroes it once, at the first
 * clock reading after I_InitGraphics allocated it (D_StartGameLoop, before any
 * drawing), as if it had been calloc'd. DECISIONS.md #60. */
static int dg_video_cleared;

static uint32_t dg_virtual_ms(void)
{
    if (!dg_video_cleared && I_VideoBuffer != NULL) {
        memset(I_VideoBuffer, 0, SCREENWIDTH * SCREENHEIGHT);
        dg_video_cleared = 1;
    }
    return 1u + dg_sleep_ms + (uint32_t)(((uint64_t)dg_frames * 1000u) / 35u);
}

static uint32_t dg_crc_table[256];

static void dg_crc_init(void)
{
    uint32_t i, k, c;
    for (i = 0; i < 256; i++) {
        c = i;
        for (k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        dg_crc_table[i] = c;
    }
}

static uint32_t dg_crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--)
        c = dg_crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* Called once per DG_DrawFrame, before the frame counter advances. */
static void dg_frame_line(void)
{
    uint32_t crc = dg_crc32((const uint8_t *)DG_ScreenBuffer,
                            DOOMGENERIC_RESX * DOOMGENERIC_RESY * 4u);
    printf("DGFRAME %u gametic %d crc %08x\n", (unsigned)dg_frames, gametic, (unsigned)crc);
}

static void dg_on_error(void)
{
    if (!timingdemo && dg_frames > 0) {
        player_t *p = &players[consoleplayer];
        printf("DGEND frames %u gametic %d map %d state %d leveltime %d kills %d items %d "
               "secrets %d health %d\n",
               (unsigned)dg_frames, gametic, gamemap, (int)gamestate, leveltime,
               p->killcount, p->itemcount, p->secretcount, p->health);
        fflush(stdout);
        exit(0);
    }
    printf("DGERROR frames %u gametic %d\n", (unsigned)dg_frames, gametic);
    fflush(stdout);
}

static char *dg_argv[] = {
    "doom", "-iwad", DG_IWAD, "-timedemo", "demo1", "-nogui",
    "-config", "dgdemo-default.cfg", "-extraconfig", "dgdemo-extra.cfg", NULL
};
#else
static void dg_on_error(void)
{
    fflush(stdout);
}

static char *dg_argv[] = { "doom", "-iwad", DG_IWAD, "-nogui", NULL };
#endif

/* I_Quit runs the exit handlers but does not exit (doomgeneric builds without
 * ORIGCODE), so the quit handler ends the program. */
static void dg_on_quit(void)
{
    fflush(stdout);
    exit(0);
}

/* From DG_Init (before D_DoomMain): registered first, so these run after every
 * engine handler (the list is LIFO). dg_on_quit is not run on I_Error. */
static void dg_register_exit(void)
{
    I_AtExit(dg_on_error, true);
    I_AtExit(dg_on_quit, false);
#ifdef DG_DEMO
    dg_crc_init();
#endif
}

static int dg_main(void)
{
    int argc = (int)(sizeof(dg_argv) / sizeof(dg_argv[0])) - 1;
    doomgeneric_Create(argc, dg_argv);
    for (;;)
        doomgeneric_Tick();
    return 0;
}

#endif /* DG_COMMON_H */
