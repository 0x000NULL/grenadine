// Rasterizer entry point (ps2/gs/draw.cpp: M3.5a untextured, M3.5b textures via ps2/gs/texture.h).
//
// gs::gp_write calls draw_kick after storing every vertex register write - XYZ2/XYZF2 (vertex
// kick that may also be a drawing kick) and XYZ3/XYZF3 (vertex kick, never a drawing kick;
// ps2tek "GS Vertex Attributes") - with the register address and the value just stored. The
// rest of the drawing state (PRIM, RGBAQ, ST/UV, FRAME, ZBUF, TEST, ...) is read with
// gs::gp_read; pixels are written with ps2/gs/local_memory.h. The vertex queue and the primitive
// assembly belong to the rasterizer. A PRIM write is passed in too (reg = PRIM): it restarts
// assembly. Drawing is synchronous.
#pragma once
#include "common/types.h"

namespace ps2::gs {

void draw_kick(u32 reg, u64 value);

/// Forgets rasterizer state (gs::reset()).
void draw_reset();

/// Cumulative fragments rasterised inside the scissor (gs.cpp turns the delta of a kick into
/// GS busy time, M3.5c).
u64 draw_pixels();

}  // namespace ps2::gs
