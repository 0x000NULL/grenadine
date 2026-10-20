/*
 * doomgeneric_headless.c - native (Linux) reference backend of recomp's Doom
 * target: the same pristine doomgeneric core and the same demo variant as
 * doomdemo.elf (dg_common.h), with no window, no input and no sound. Its
 * DGFRAME/DGEND lines are the checksum doomdemo.elf must reproduce.
 * Built by tools/doom-native.sh, always with -DDG_DEMO.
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
 */
#ifndef DG_DEMO
#error "the headless reference is the demo variant only (-DDG_DEMO)"
#endif

#include "dg_common.h"

void DG_Init(void)
{
    dg_register_exit();
}

void DG_DrawFrame(void)
{
    dg_frame_line();
    dg_frames++;
}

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

void DG_SetWindowTitle(const char *title)
{
    (void)title;
}

int main(void)
{
    return dg_main();
}
