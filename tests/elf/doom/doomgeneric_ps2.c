/*
 * doomgeneric_ps2.c - PS2 backend of recomp's Doom target (TARGETS.md #5):
 * the DG_* functions of doomgeneric on ps2sdk + gsKit + libpad.
 *
 * Copyright (C) 2026 Ethan Aldrich, for the recomp project (Grenadine).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your option)
 * any later version. See tests/elf/doom/LICENSE (DECISIONS.md #56).
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * Written for recomp from the doomgeneric interface and the ps2sdk / gsKit
 * headers and examples (gsKit examples/fb for the per-frame texture upload,
 * ps2sdk samples/rpc/pad for the pad start-up); nothing is taken from another
 * Doom port.
 *
 * Two builds (tests/elf/doom.mk, DECISIONS.md #60):
 *   doom.elf      real clock (EE timer, GetTimerSystemTime), sleeps through
 *                 libcglue's usleep, pad input on port 0, attract mode then play.
 *   doomdemo.elf  -DDG_DEMO: the virtual clock, built-in timedemo of DEMO1 and
 *                 the DGFRAME/DGEND lines of dg_common.h, no pad. Its lines must
 *                 equal the native reference (tests/elf/doom/doomdemo.expected).
 * Both draw every frame: DG_ScreenBuffer (320x200, 0x00RRGGBB) -> a CT32 texture
 * (R and B swapped into the GS byte order, alpha 0x80) uploaded each frame and
 * stretched over the 640x448 NTSC screen by one sprite; then vsync + flip.
 * The IWAD is host:/freedoom2.wad (the '/' lets d_iwad.c find the base name);
 * run with --host-dir pointing at the directory that holds it.
 */
#include <kernel.h>
#include <malloc.h>
#include <timer.h>
#include <unistd.h>

#include <dmaKit.h>
#include <gsKit.h>

#ifndef DG_DEMO
#include <loadfile.h>
#include <sifrpc.h>
#include <libpad.h>
#endif

#include "dg_common.h"

static GSGLOBAL *gs;
static GSTEXTURE tex;

static void video_init(void)
{
    dmaKit_init(D_CTRL_RELE_OFF, D_CTRL_MFD_OFF, D_CTRL_STS_UNSPEC, D_CTRL_STD_OFF,
                D_CTRL_RCYC_8, 1 << DMA_CHANNEL_GIF);
    dmaKit_chan_init(DMA_CHANNEL_GIF);

    gs = gsKit_init_global();
    gs->PSM = GS_PSM_CT24;
    gs->ZBuffering = GS_SETTING_OFF;
    gsKit_init_screen(gs);
    gsKit_mode_switch(gs, GS_PERSISTENT);

    tex.Width = DOOMGENERIC_RESX;
    tex.Height = DOOMGENERIC_RESY;
    tex.PSM = GS_PSM_CT32;
    tex.Mem = memalign(128, gsKit_texture_size_ee(tex.Width, tex.Height, tex.PSM));
    tex.Vram = gsKit_vram_alloc(gs, gsKit_texture_size(tex.Width, tex.Height, tex.PSM),
                                GSKIT_ALLOC_USERBUFFER);
    tex.Filter = GS_FILTER_NEAREST;
    gsKit_setup_tbw(&tex);

    gsKit_clear(gs, GS_SETREG_RGBAQ(0x00, 0x00, 0x00, 0x00, 0x00));
    gsKit_prim_sprite_texture(gs, &tex, 0.0f, 0.0f, 0.0f, 0.0f, gs->Width, gs->Height,
                              tex.Width, tex.Height, 1,
                              GS_SETREG_RGBAQ(0x80, 0x80, 0x80, 0x80, 0x00));
}

static void video_frame(void)
{
    const uint32_t *in = (const uint32_t *)DG_ScreenBuffer;
    uint32_t *out = (uint32_t *)tex.Mem;
    uint32_t i, p;

    for (i = 0; i < (uint32_t)(DOOMGENERIC_RESX * DOOMGENERIC_RESY); i++) {
        p = in[i];
        out[i] = 0x80000000u | ((p & 0xFFu) << 16) | (p & 0xFF00u) | ((p >> 16) & 0xFFu);
    }
    gsKit_texture_upload(gs, &tex);
    gsKit_queue_exec(gs);
    gsKit_sync_flip(gs);
}

#ifndef DG_DEMO
/* ---------------------------------------------------------------- pad input */
static char pad_buf[256] __attribute__((aligned(64)));
static int pad_ok;
static uint16_t pad_prev; /* pressed bits (active high) */

/* PS2 button -> Doom key. Cross is fire and menu enter, Square use, Circle run,
 * L1/R1 strafe, Start the menu, Select the automap, Triangle 'y' (confirms). */
static const struct { uint16_t bit; unsigned char key; } pad_map[] = {
    { PAD_UP, KEY_UPARROW }, { PAD_DOWN, KEY_DOWNARROW },
    { PAD_LEFT, KEY_LEFTARROW }, { PAD_RIGHT, KEY_RIGHTARROW },
    { PAD_CROSS, KEY_FIRE }, { PAD_CROSS, KEY_ENTER },
    { PAD_SQUARE, KEY_USE }, { PAD_CIRCLE, KEY_RSHIFT },
    { PAD_L1, KEY_STRAFE_L }, { PAD_R1, KEY_STRAFE_R },
    { PAD_START, KEY_ESCAPE }, { PAD_SELECT, KEY_TAB }, { PAD_TRIANGLE, 'y' },
};
#define PAD_MAP_N ((int)(sizeof(pad_map) / sizeof(pad_map[0])))

static struct { unsigned char pressed, key; } keyq[64];
static unsigned keyq_head, keyq_tail;

static void keyq_push(int pressed, unsigned char key)
{
    if (keyq_tail - keyq_head < 64) {
        keyq[keyq_tail % 64].pressed = (unsigned char)pressed;
        keyq[keyq_tail % 64].key = key;
        keyq_tail++;
    }
}

static void pad_init(void)
{
    int ret;

    SifInitRpc(0);
    ret = SifLoadModule("rom0:SIO2MAN", 0, NULL);
    if (ret >= 0)
        ret = SifLoadModule("rom0:PADMAN", 0, NULL);
    if (ret < 0) {
        printf("doom: pad modules not loaded (%d), no input\n", ret);
        return;
    }
    padInit(0);
    if (padPortOpen(0, 0, pad_buf) == 0) {
        printf("doom: padPortOpen failed, no input\n");
        return;
    }
    pad_ok = 1;
}

/* Once per drawn frame: queue a key event for every mapped button that changed. */
static void pad_poll(void)
{
    struct padButtonStatus st;
    uint16_t now, changed;
    int i, state;

    if (!pad_ok)
        return;
    state = padGetState(0, 0);
    if (state != PAD_STATE_STABLE && state != PAD_STATE_FINDCTP1)
        return;
    if (padRead(0, 0, &st) == 0)
        return;
    now = (uint16_t)(0xFFFF ^ st.btns);
    changed = now ^ pad_prev;
    pad_prev = now;
    for (i = 0; i < PAD_MAP_N; i++)
        if (changed & pad_map[i].bit)
            keyq_push((now & pad_map[i].bit) != 0, pad_map[i].key);
}
#endif

/* ------------------------------------------------------------ doomgeneric */
void DG_Init(void)
{
    dg_register_exit();
    video_init();
#ifndef DG_DEMO
    pad_init();
#endif
}

void DG_DrawFrame(void)
{
#ifdef DG_DEMO
    dg_frame_line();
#endif
    video_frame();
    dg_frames++;
#ifndef DG_DEMO
    pad_poll();
#endif
}

#ifdef DG_DEMO
void DG_SleepMs(uint32_t ms)
{
    dg_sleep_ms += ms;
}

uint32_t DG_GetTicksMs(void)
{
    return dg_virtual_ms();
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    (void)pressed;
    (void)key;
    return 0;
}
#else
void DG_SleepMs(uint32_t ms)
{
    usleep(ms * 1000u);
}

/* BUSCLK ticks of the EE timer (libkernel's timer alarm base) in ms; starts > 0. */
uint32_t DG_GetTicksMs(void)
{
    return (uint32_t)(GetTimerSystemTime() / (kBUSCLK / 1000)) + 1u;
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    if (keyq_head == keyq_tail)
        return 0;
    *pressed = keyq[keyq_head % 64].pressed;
    *key = keyq[keyq_head % 64].key;
    keyq_head++;
    return 1;
}
#endif

void DG_SetWindowTitle(const char *title)
{
    (void)title;
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    return dg_main();
}
