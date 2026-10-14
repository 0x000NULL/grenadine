// Texture sampling for the rasterizer (ps2/gs/texture.cpp, M3.5b): TEX0/TEX1/CLAMP/TEXA decoding,
// the CLUT buffer (loaded at TEX0/TEX2 write time per CLD), texel fetch for every colour and
// indexed PSM, point/bilinear filtering, wrap modes and the TFX combine with the vertex colour.
//
// Texel coordinates are in texel units (u = s/q * width, or the 12.4 UV / 16). Point sampling
// takes floor(u). Bilinear follows the GL renderer of Play! (the oracle): direct-colour textures
// use the hardware texel-centre convention (taps at floor(u - 0.5) and +1), indexed textures its
// shader's corner convention (taps at floor(u) and +1, weight fract(u)).
#pragma once
#include "common/types.h"

namespace ps2::gs {

struct Texture {
    u32 tbp = 0, tbw = 0, psm = 0, tw = 0, th = 0;  // tbp in blocks, tbw in 64-pixel units, sizes are log2
    bool tcc = false;
    u32 tfx = 0;
    u32 cbp = 0, cpsm = 0, csa = 0;
    bool linear_mag = false, linear_min = false;
    u32 wms = 0, wmt = 0, minu = 0, maxu = 0, minv = 0, maxv = 0;
    u32 ta0 = 0, ta1 = 0;
    bool aem = false;
    u32 width() const { return 1u << tw; }
    u32 height() const { return 1u << th; }
};

/// Decodes TEX0/TEX1/CLAMP/TEXA of drawing context `ctx` (0 or 1) from the GS register file.
Texture texture_load(u32 ctx);

/// Combines the texture colour at (u, v) texels with the fragment colour `col` (RGBA 0..255,
/// alpha 0x80 = 1.0) by TFX/TCC, in place. `mag` selects MMAG over MMIN.
void texture_shade(const Texture& t, double u, double v, bool mag, int col[4]);

/// A write to TEX0_1/2 (or TEX2_1/2 after merging into TEX0): loads the CLUT buffer per CLD.
void texture_tex0_written(u64 tex0);

/// Forgets the CLUT buffer and CBP0/CBP1 (gs::reset()).
void texture_reset();

}  // namespace ps2::gs
