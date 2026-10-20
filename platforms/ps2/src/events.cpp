// Virtual-clock events and safe-point delivery (ps2/events.h).
#include "ps2/events.h"

#include <cstdio>

#include "ps2/clock.h"
#include "ps2/dmac.h"
#include "ps2/gs/display.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "ps2/sif.h"
#include "ps2/timer.h"
#include "recomp/trace.h"

namespace ps2 {

namespace {

using recomp::rt::Ctx;

u64 g_frame_limit = 0;
FrameHook g_frame_hook = nullptr;
void* g_frame_hook_user = nullptr;
FrameHook g_display_hook = nullptr;
void* g_display_hook_user = nullptr;
u64 g_frames_observed = 0;  // VBLANK starts already reported to the frame hook

/// Reports the VBLANK starts since the last report to the frame hook (M2.5).
void observe_frames(Ctx* ctx) {
    if (!g_frame_hook && !g_display_hook) return;
    const u64 k = clock::vblank_starts(ctx->cycles);
    if (k < g_frames_observed) g_frames_observed = k;  // the Ctx was reset (tests)
    if (k == g_frames_observed) return;
    gs::latch_flush(clock::vblank_start_cycle(k));  // publish the field that just ended (gs/display.h rule 4)
    const u64 first = g_frames_observed + 1;
    g_frames_observed = k;
    if (g_frame_hook) g_frame_hook(ctx, first, k, g_frame_hook_user);
    if (g_display_hook) g_display_hook(ctx, first, k, g_display_hook_user);
}

u64 frame_stop_cycle() {
    return g_frame_limit ? clock::vblank_start_cycle(g_frame_limit) : clock::kNever;
}

/// Stops the guest once the N-th VBLANK start has happened. True if it stopped.
bool check_frames(Ctx* ctx) {
    if (!g_frame_limit || ctx->exited) return ctx->exited;
    if (clock::vblank_starts(ctx->cycles) < g_frame_limit) return false;
    std::fprintf(stderr, "recomp: --frames %llu reached (VBLANK start at cycle %llu); stopping with exit code 0\n",
                 static_cast<unsigned long long>(g_frame_limit),
                 static_cast<unsigned long long>(frame_stop_cycle()));
    ctx->exit_code = 0;
    ctx->exited = true;
    mmio_flush(ctx);
    return true;
}

u64 min_u64(u64 a, u64 b) { return a < b ? a : b; }

}  // namespace

void events_service(Ctx* ctx) {
    hw::sync(ctx->cycles);
    dmac::sync(ctx->cycles);  // DMA completions (CIS, STR, GS events) due by now
    sif::iop_sync(ctx);       // padman's per-field pad-area DMA (M3.3), audsrv's periods (M4.2)
    observe_frames(ctx);
    if (check_frames(ctx)) return;
    kernel_deliver_interrupt(ctx);
    // A due alarm (or a pending INTC/DMAC line) that could not be delivered now waits for the
    // guest to make it deliverable: EI, MTC0 Status, I_MASK writes, the handler return and every
    // syscall re-examine it (next_event = 0 or the kernel's own post-syscall check). Scheduling
    // it again here would make every safe point call back while interrupts stay disabled.
    u64 alarm = kernel_next_alarm_cycle();
    if (alarm <= ctx->cycles) alarm = clock::kNever;
    u64 next = min_u64(hw::next_event(), alarm);
    next = min_u64(next, dmac::next_event());
    next = min_u64(next, frame_stop_cycle());
    next = min_u64(next, sif::iop_next_event());  // audsrv drains its ring once per period
    ctx->next_event = next;
}

u64 events_next_wake(const Ctx* ctx) {
    (void)ctx;
    u64 t = min_u64(frame_stop_cycle(), kernel_next_alarm_cycle());
    t = min_u64(t, dmac::next_event());  // a DMA completion may raise a DMAC handler
    t = min_u64(t, sif::iop_next_wake());  // audsrv answering a blocked wait / its callback
    const u32 mask = hw::intc_mask();
    for (int line = 0; line < 15; ++line) {
        if (!(mask & (1u << line)) || !kernel_intc_has_handler(line)) continue;
        t = min_u64(t, hw::next_line_event(line));
    }
    return t;
}

void events_idle_advance(Ctx* ctx, u64 cycle) {
    if (cycle > ctx->cycles) {
        if (ctx->trace) ctx->trace->cycles_idle += cycle - ctx->cycles;
        ctx->cycles = cycle;
    }
    hw::sync(ctx->cycles);
    dmac::sync(ctx->cycles);
    sif::iop_sync(ctx);
    observe_frames(ctx);
    check_frames(ctx);
    ctx->next_event = 0;
}

void events_set_frame_limit(u64 frames) { g_frame_limit = frames; }
u64 events_frame_limit() { return g_frame_limit; }
void events_set_frame_hook(FrameHook hook, void* user) {
    g_frame_hook = hook;
    g_frame_hook_user = user;
    g_frames_observed = 0;
}
void events_set_display_hook(FrameHook hook, void* user) {
    g_display_hook = hook;
    g_display_hook_user = user;
}
void events_reset() {
    g_frame_limit = 0;
    g_frames_observed = 0;
}

}  // namespace ps2
