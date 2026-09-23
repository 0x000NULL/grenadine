// Rasterizer entry point (ps2/gs/draw.h). M3.4: a no-op that M3.5 replaces.
#include "ps2/gs/draw.h"

namespace ps2::gs {

void draw_kick(u32 reg, u64 value) {
    (void)reg;
    (void)value;
}

void draw_reset() {}

}  // namespace ps2::gs
