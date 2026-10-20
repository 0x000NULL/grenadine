// EE TIMER0-3, INTC and the VBLANK lines (ps2/timer.h). Behaviour from ps2tek ("Timers",
// "INTC"); ps2sdk ee/kernel/src/timer.c (the TIMER2 time base every libc clock uses) was read
// for what the guest expects of the registers. Nothing is copied.
#include "ps2/timer.h"

#include <cstdio>
#include <initializer_list>

#include "ps2/clock.h"
#include "ps2/gs.h"

namespace ps2::hw {

namespace {

constexpr u32 kTimerBase = 0x10000000u;
constexpr u32 kIStat = 0x1000F000u;
constexpr u32 kIMask = 0x1000F010u;
constexpr u32 kModeStored = 0x3FFu;  // bits 0-9 are plain storage, 10-11 are the flags

struct Timer {
    u32 mode = 0;
    u16 count = 0;
    u16 comp = 0;
    u16 hold = 0;
    u64 tick_sync = 0;  // clock-source tick index at which `count` was valid
};

struct Hw {
    Timer t[4];
    u32 istat = 0;
    u32 imask = 0;
    u64 sync_cycle = 0;
    u64 vblank_starts = 0;  // VBLANK starts already turned into I_STAT bit 2
    u64 vblank_ends = 0;
    bool gate_logged = false;
};

Hw& H() {
    static Hw h;
    return h;
}

/// Tick index of the clock source selected by `mode` at EE cycle `c`.
u64 ticks(u32 mode, u64 c) {
    switch (mode & kModeClks) {
    case 0: return c >> 1;  // BUSCLK = EE / 2
    case 1: return c >> 5;  // BUSCLK / 16
    case 2: return c >> 9;  // BUSCLK / 256
    default: return clock::hlines(c);
    }
}

/// First EE cycle at which the source has produced `t` ticks.
u64 tick_cycle(u32 mode, u64 t) {
    if (t == clock::kNever) return clock::kNever;
    unsigned shift = 0;
    switch (mode & kModeClks) {
    case 0: shift = 1; break;
    case 1: shift = 5; break;
    case 2: shift = 9; break;
    default: return clock::hline_cycle(t);
    }
    if (t > (clock::kNever >> shift)) return clock::kNever;
    return t << shift;
}

/// Brings timer `n` to cycle `now` (its mode unchanged since tick_sync).
void advance(int n, u64 now) {
    Hw& h = H();
    Timer& t = h.t[n];
    const u64 tk = ticks(t.mode, now);
    const u64 elapsed = tk > t.tick_sync ? tk - t.tick_sync : 0;
    t.tick_sync = tk;
    if (!(t.mode & kModeCue) || elapsed == 0) return;
    const CounterStep s = counter_advance(t.count, t.comp, (t.mode & kModeZret) != 0, elapsed);
    t.count = s.count;
    bool edge = false;
    if (s.compare && (t.mode & kModeCmpe) && !(t.mode & kModeEquf)) {
        t.mode |= kModeEquf;
        edge = true;
    }
    if (s.overflow && (t.mode & kModeOvfe) && !(t.mode & kModeOvff)) {
        t.mode |= kModeOvff;
        edge = true;
    }
    if (edge) h.istat |= 1u << (kIntcTimer0 + n);
}

/// Cycle of timer n's next flag edge, kNever if none can happen.
u64 timer_next_edge(int n) {
    const Timer& t = H().t[n];
    if (!(t.mode & kModeCue)) return clock::kNever;
    const bool zret = (t.mode & kModeZret) != 0;
    u64 d = clock::kNever;
    if ((t.mode & kModeCmpe) && !(t.mode & kModeEquf)) {
        const u64 x = counter_distance(t.count, t.comp, zret, false);
        if (x < d) d = x;
    }
    if ((t.mode & kModeOvfe) && !(t.mode & kModeOvff)) {
        const u64 x = counter_distance(t.count, t.comp, zret, true);
        if (x < d) d = x;
    }
    if (d == clock::kNever) return clock::kNever;
    return tick_cycle(t.mode, t.tick_sync + d);
}

void log_gate_once() {
    Hw& h = H();
    if (h.gate_logged) return;
    h.gate_logged = true;
    std::fprintf(stderr, "timer: gate (Tn_MODE bit 2) is not modelled; the timer counts ungated\n");
}

}  // namespace

// ------------------------------------------------------------------- pure counter model
u64 counter_distance(u16 count, u16 comp, bool zret, bool overflow) {
    const u64 c = count, k = comp;
    if (!zret) return overflow ? 0x10000u - c : ((k - c - 1u) & 0xFFFFu) + 1u;
    if (overflow) {
        if (c > k || k == 0xFFFFu) return 0x10000u - c;
        return clock::kNever;
    }
    if (c < k) return k - c;
    if (c == k) return k + 1u;
    return (0x10000u - c) + k;
}

CounterStep counter_advance(u16 count, u16 comp, bool zret, u64 ticks) {
    CounterStep s{count, false, false};
    if (!zret) {
        s.count = static_cast<u16>(count + ticks);
        s.compare = ticks >= counter_distance(count, comp, false, false);
        s.overflow = ticks >= counter_distance(count, comp, false, true);
        return s;
    }
    u64 c = count, n = ticks;
    const u64 k = comp;
    if (c > k) {  // runs up to 0xFFFF and wraps before it can reach COMP
        const u64 d = 0x10000u - c;
        if (n < d) {
            s.count = static_cast<u16>(c + n);
            return s;
        }
        s.overflow = true;
        n -= d;
        c = 0;
        if (k == 0) s.compare = true;  // the wrap itself made it equal to COMP
    }
    if (c == k && k != 0 && n >= 1) {  // it shows COMP: the next tick makes it 0 (M4.5, DECISIONS #61)
        if (k == 0xFFFFu) s.overflow = true;
        c = 0;
        n -= 1;
    }
    const u64 period = k + 1u;
    const u64 d = c < k ? k - c : period;
    if (n < d) {
        s.count = static_cast<u16>(c + n);
        return s;
    }
    s.compare = true;
    const u64 r = n - d;  // ticks after it became COMP
    s.count = static_cast<u16>(r == 0 ? k : (r - 1u) % period);
    if (k == 0xFFFFu && r >= 1) s.overflow = true;
    return s;
}

// -------------------------------------------------------------------------------- sync
void sync(u64 now) {
    Hw& h = H();
    if (now < h.sync_cycle) {  // the Ctx was reset: re-base, raise nothing
        h.sync_cycle = now;
        h.vblank_starts = clock::vblank_starts(now);
        h.vblank_ends = clock::vblank_ends(now);
        for (Timer& t : h.t) t.tick_sync = ticks(t.mode, now);
        return;
    }
    if (now == h.sync_cycle) return;
    h.sync_cycle = now;
    const u64 vs = clock::vblank_starts(now);
    if (vs > h.vblank_starts) {
        h.vblank_starts = vs;
        h.istat |= 1u << kIntcVblankStart;
    }
    const u64 ve = clock::vblank_ends(now);
    if (ve > h.vblank_ends) {
        h.vblank_ends = ve;
        h.istat |= 1u << kIntcVblankEnd;
    }
    gs::irq_sync(now);  // HSINT / VSINT edges unmasked in IMR raise INTC line 0
    for (int n = 0; n < 4; ++n) advance(n, now);
}

u64 next_line_event(int line) {
    const Hw& h = H();
    if (line == kIntcVblankStart) return clock::vblank_start_cycle(h.vblank_starts + 1);
    if (line == kIntcVblankEnd) return clock::vblank_end_cycle(h.vblank_ends + 1);
    if (line >= kIntcTimer0 && line <= kIntcTimer3) return timer_next_edge(line - kIntcTimer0);
    if (line == kIntcGs) return gs::irq_next_cycle();
    return clock::kNever;
}

u64 next_event() {
    u64 best = clock::kNever;
    for (int line : {kIntcGs, kIntcVblankStart, kIntcVblankEnd, 9, 10, 11, 12}) {
        const u64 c = next_line_event(line);
        if (c < best) best = c;
    }
    return best;
}

// ------------------------------------------------------------------------------ MMIO
u64 timer_read(Ctx* ctx, u32 phys, u32 width) {
    sync(ctx->cycles);
    const u32 off = phys - kTimerBase;
    const int n = static_cast<int>(off >> 11);
    const Timer& t = H().t[n];
    u64 v = 0;
    switch (off & 0x7F0u) {
    case 0x00: v = t.count; break;
    case 0x10: v = t.mode; break;
    case 0x20: v = t.comp; break;
    case 0x30: v = n < 2 ? t.hold : 0; break;
    default: v = 0; break;
    }
    const u32 byte = off & 0xFu;  // an access inside the 16-byte register slot
    if (byte >= 4) return 0;
    v >>= 8 * byte;
    return width >= 8 ? v : v & ((1ull << (8 * width)) - 1);
}

void timer_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    const u64 now = ctx->cycles;
    sync(now);
    const u32 off = phys - kTimerBase;
    if ((off & 0xFu) != 0) return;  // sub-word writes inside a slot: ignored
    (void)width;
    const int n = static_cast<int>(off >> 11);
    Timer& t = H().t[n];
    const u32 v = static_cast<u32>(value);
    switch (off & 0x7F0u) {
    case 0x00:
        t.count = static_cast<u16>(v);
        break;
    case 0x10:
        t.mode = (v & kModeStored) | (t.mode & (kModeEquf | kModeOvff) & ~v);
        t.tick_sync = ticks(t.mode, now);  // the clock source may have changed
        if (t.mode & kModeGate) log_gate_once();
        break;
    case 0x20:
        t.comp = static_cast<u16>(v);
        break;
    case 0x30:
        if (n < 2) t.hold = static_cast<u16>(v);
        break;
    default:
        break;
    }
    ctx->next_event = 0;  // reschedule at the next safe point
}

u64 intc_read(Ctx* ctx, u32 phys, u32 width) {
    sync(ctx->cycles);
    const Hw& h = H();
    if ((phys & ~3u) == kIStat) return phys == kIStat ? h.istat : 0;
    if ((phys & ~3u) == kIMask) return phys == kIMask ? h.imask : 0;
    (void)width;
    return 0;
}

void intc_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    (void)width;
    sync(ctx->cycles);
    Hw& h = H();
    const u32 v = static_cast<u32>(value) & kIntcLinesMask;
    if (phys == kIStat) h.istat &= ~v;
    if (phys == kIMask) {
        h.imask ^= v;
        ctx->next_event = 0;  // a pending line may have become deliverable
    }
}

u32 intc_stat() { return H().istat; }
u32 intc_mask() { return H().imask; }
void intc_raise(int line) { H().istat |= (1u << line) & kIntcLinesMask; }
void intc_ack(int line) { H().istat &= ~(1u << line); }

bool intc_set_mask(int line, bool enabled) {
    Hw& h = H();
    const u32 bit = (1u << line) & kIntcLinesMask;
    const bool was = (h.imask & bit) != 0;
    if (enabled)
        h.imask |= bit;
    else
        h.imask &= ~bit;
    return was;
}

void reset() {
    H() = Hw{};
    clock::reset();  // video mode back to NTSC
}

}  // namespace ps2::hw
