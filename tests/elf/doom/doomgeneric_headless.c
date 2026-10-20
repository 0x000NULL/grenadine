/*
 * doomgeneric_headless.c - native (Linux) reference backend of recomp's Doom
 * target: the same pristine doomgeneric core and the same demo variant as
 * doomdemo.elf (dg_common.h), with no window, no input and no sound. Its
 * DGFRAME/DGEND lines are the checksum doomdemo.elf must reproduce.
 * Built by tools/doom-native.sh, always with -DDG_DEMO.
 *
 * Frame dumps (M4.5, pixel-level evidence; off unless both are set):
 *   DG_DUMP_DIR=<dir> DG_DUMP_FRAMES=<n>,<n>,... writes <dir>/dg_NNNN.raw for
 *   each listed DGFRAME n: the 320x200 32-bit DG_ScreenBuffer exactly as
 *   hashed (CRC-32 of the file == the DGFRAME crc). Written with open/write
 *   from a static path buffer, so the engine's heap and zone see no
 *   allocation (the DG lines of a dumping run must equal a plain run's).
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

#include <fcntl.h>
#include <unistd.h>

#define DG_DUMP_MAX 1024
static uint32_t dg_dump_list[DG_DUMP_MAX];
static int dg_dump_n;
static const char *dg_dump_dir;

static void dg_dump_init(void)
{
    const char *d = getenv("DG_DUMP_DIR"), *f = getenv("DG_DUMP_FRAMES");
    char *end;
    if (d == NULL || f == NULL)
        return;
    dg_dump_dir = d;
    while (*f != '\0' && dg_dump_n < DG_DUMP_MAX) {
        unsigned long v = strtoul(f, &end, 10);
        if (end == f)
            break;
        dg_dump_list[dg_dump_n++] = (uint32_t)v;
        f = (*end == ',') ? end + 1 : end;
    }
}

static void dg_dump_frame(void)
{
    static char path[4096];
    const char *buf = (const char *)DG_ScreenBuffer;
    size_t left = DOOMGENERIC_RESX * DOOMGENERIC_RESY * 4u;
    int i, fd;
    for (i = 0; i < dg_dump_n; i++)
        if (dg_dump_list[i] == dg_frames)
            break;
    if (dg_dump_dir == NULL || i == dg_dump_n)
        return;
    snprintf(path, sizeof(path), "%s/dg_%04u.raw", dg_dump_dir, (unsigned)dg_frames);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    while (left > 0) {
        ssize_t w = write(fd, buf, left);
        if (w <= 0)
            break;
        buf += w;
        left -= (size_t)w;
    }
    close(fd);
}

void DG_Init(void)
{
    dg_register_exit();
    dg_dump_init();
}

void DG_DrawFrame(void)
{
    dg_frame_line();
    dg_dump_frame();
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
