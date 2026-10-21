/* M4.5 own test (TARGETS.md #2, DECISIONS.md #61): the EE clock as a guest sees it must be the
 * same in the interpreter and in translated code. Built by tests/elf/samples.mk against the
 * image's ps2sdk; run in both modes by tests/e2e/clock_modes.cmake, which requires equal stdout
 * and equal hash.json (every per-field record and the final state).
 *
 * Phase 1, timer reads inside a basic block: T0 counts BUSCLK (one tick per 2 EE cycles) and
 * COP0 Count counts EE cycles. sample() is one straight-line block: 16 nops, Count, a T0_COUNT
 * load, Count. The load must see the clock between the two Count reads, so 2 * T0 must lie
 * between their distances from the T0 reset (2 ticks of slack each way for the reset store and
 * the prescaler phase). Translated code that let the load see its block's start cycle reads T0
 * about 8 ticks early and fails the check.
 *
 * Phase 2, interrupt position: a TIMER1 compare interrupt every 2002 cycles while main runs a
 * loop whose body is 32 increments of g_progress with no branch. The handler records g_progress.
 * The interrupt must be taken at the instruction at which it is due, as in the interpreter, not
 * at the loop's back-edge; the recorded values are not printed (they come from the cycle model)
 * but they are in the state hash the e2e test compares across modes.
 *
 * Phase 3, an event scheduled mid-block (M4.6d, review S1, DECISIONS #68): dma_kick() is one
 * straight-line block: Count, the toSPR (channel 9) CHCR store that starts a QWC-qword transfer,
 * 256 nops, Count. The DMAC model completes the transfer 16 + 2 * QWC cycles after the store
 * (ps2/dmac.h transfer_cycles), so the completion interrupt falls due inside the rest of the
 * block, and the handler, which reads Count on entry, must run before the block's nops are done:
 * at most 160 cycles after the kick (the transfer plus the kernel's interrupt entry), and not
 * before the transfer's own 16 + 2 * QWC. Translated code that ran the rest of the block first
 * takes the interrupt at least 256 cycles after the kick and fails the check.
 *
 * Expected output (bin/samples/clockmodes.expected) is DERIVED FROM THE TIMER/COP0/DMAC MODEL
 * SEMANTICS, NOT CAPTURED ON HARDWARE: every read inside its window, exactly 16 interrupts, every
 * DMA completion inside its kicking block, done. */
#include <kernel.h>
#include <stdio.h>

#define T0_COUNT ((volatile u32 *)0x10000000)
#define T0_MODE  ((volatile u32 *)0x10000010)
#define T1_COUNT ((volatile u32 *)0x10000800)
#define T1_MODE  ((volatile u32 *)0x10000810)
#define T1_COMP  ((volatile u32 *)0x10000820)

#define MODE_ZRET (1u << 6)
#define MODE_CUE  (1u << 7)
#define MODE_CMPE (1u << 8)
#define MODE_EQUF (1u << 10)
#define MODE_OVFF (1u << 11)

#define SAMPLES 32
#define INTERRUPTS 16

static u32 g_cw[SAMPLES], g_c0[SAMPLES], g_t[SAMPLES], g_c1[SAMPLES];
static volatile u32 g_progress;
static volatile u32 g_nint;
static u32 g_seen[INTERRUPTS];

/* T0 = 0, then Count. */
static __attribute__((noinline)) u32 reset_t0(void)
{
    u32 cw;
    __asm__ __volatile__(".set push\n.set noreorder\n"
                         "sw $zero, 0(%1)\n"
                         "mfc0 %0, $9\n"
                         ".set pop\n"
                         : "=&r"(cw)
                         : "r"(T0_COUNT)
                         : "memory");
    return cw;
}

/* One basic block: 16 nops, Count, T0_COUNT, Count. */
static __attribute__((noinline)) void sample(u32 *c0, u32 *t, u32 *c1)
{
    u32 a, b, v;
    __asm__ __volatile__(".set push\n.set noreorder\n"
                         "nop\nnop\nnop\nnop\nnop\nnop\nnop\nnop\n"
                         "nop\nnop\nnop\nnop\nnop\nnop\nnop\nnop\n"
                         "mfc0 %0, $9\n"
                         "lw %2, 0(%3)\n"
                         "mfc0 %1, $9\n"
                         ".set pop\n"
                         : "=&r"(a), "=&r"(b), "=&r"(v)
                         : "r"(T0_COUNT)
                         : "memory");
    *c0 = a;
    *t = v;
    *c1 = b;
}

static s32 t1_handler(s32 cause)
{
    (void)cause;
    *T1_MODE = MODE_CUE | MODE_CMPE | MODE_ZRET | MODE_EQUF; /* clear EQUF, keep counting */
    if (g_nint < INTERRUPTS) g_seen[g_nint] = g_progress;
    g_nint = g_nint + 1;
    ExitHandler();
    return 0;
}

/* ---- phase 3 ---- */
#define D9_CHCR ((volatile u32 *)0x1000D400)
#define D9_MADR ((volatile u32 *)0x1000D410)
#define D9_QWC  ((volatile u32 *)0x1000D420)
#define D9_SADR ((volatile u32 *)0x1000D480)

#define KICKS 4
static const u32 k_qwc[KICKS] = {1, 4, 16, 32};
static u32 g_dsrc[32 * 4] __attribute__((aligned(64)));
static u32 g_kick_at[KICKS], g_kick_end[KICKS], g_dma_at[KICKS];
static volatile u32 g_ndma;

static s32 dma_handler(s32 channel)
{
    u32 c;
    __asm__ __volatile__("mfc0 %0, $9\n" : "=r"(c));
    if (channel == DMAC_TO_SPR && g_ndma < KICKS) g_dma_at[g_ndma] = c;
    g_ndma = g_ndma + 1;
    ExitHandler();
    return 0;
}

#define NOP8 "nop\nnop\nnop\nnop\nnop\nnop\nnop\nnop\n"
#define NOP64 NOP8 NOP8 NOP8 NOP8 NOP8 NOP8 NOP8 NOP8

/* One basic block: Count, CHCR = STR (normal mode), 256 nops, Count. */
static __attribute__((noinline)) void dma_kick(u32 *c0, u32 *c1)
{
    u32 a, b;
    __asm__ __volatile__(".set push\n.set noreorder\n"
                         "mfc0 %0, $9\n"
                         "sw %3, 0(%2)\n"
                         NOP64 NOP64 NOP64 NOP64
                         "mfc0 %1, $9\n"
                         ".set pop\n"
                         : "=&r"(a), "=&r"(b)
                         : "r"(D9_CHCR), "r"(0x100u)
                         : "memory");
    *c0 = a;
    *c1 = b;
}

#define INC4 g_progress++; g_progress++; g_progress++; g_progress++;

int main(void)
{
    int i, ok = 0, h;

    /* phase 1 */
    *T0_MODE = MODE_CUE | MODE_EQUF | MODE_OVFF; /* BUSCLK, counting, flags cleared */
    for (i = 0; i < SAMPLES; i++) {
        g_cw[i] = reset_t0();
        sample(&g_c0[i], &g_t[i], &g_c1[i]);
    }
    for (i = 0; i < SAMPLES; i++) {
        const u32 lo = g_c0[i] - g_cw[i], hi = g_c1[i] - g_cw[i], twice = 2u * (g_t[i] & 0xFFFFu);
        if (twice + 4u >= lo && twice <= hi + 4u) ok++;
    }
    printf("clockmodes: timer reads inside their Count window %d/%d\n", ok, SAMPLES);

    /* phase 2 */
    h = AddIntcHandler(INTC_TIM1, t1_handler, 0);
    *T1_COMP = 1000;
    *T1_COUNT = 0;
    *T1_MODE = MODE_CUE | MODE_CMPE | MODE_ZRET | MODE_EQUF | MODE_OVFF;
    EnableIntc(INTC_TIM1);
    while (g_nint < INTERRUPTS) {
        INC4 INC4 INC4 INC4 INC4 INC4 INC4 INC4
    }
    DisableIntc(INTC_TIM1);
    *T1_MODE = MODE_EQUF | MODE_OVFF; /* stopped */
    RemoveIntcHandler(INTC_TIM1, h);
    printf("clockmodes: timer interrupts %d\n", g_nint >= INTERRUPTS ? INTERRUPTS : -1);

    /* phase 3 */
    for (i = 0; i < 32 * 4; i++) g_dsrc[i] = 0xC0DE0000u | (u32)i;
    FlushCache(0);
    h = AddDmacHandler(DMAC_TO_SPR, dma_handler, 0);
    EnableDmac(DMAC_TO_SPR);
    ok = 0;
    for (i = 0; i < KICKS; i++) {
        u32 d;
        *D9_SADR = 0x200;
        *D9_MADR = (u32)g_dsrc & 0x0FFFFFFF;
        *D9_QWC = k_qwc[i];
        dma_kick(&g_kick_at[i], &g_kick_end[i]);
        while (g_ndma < (u32)i + 1u) {
        }
        d = g_dma_at[i] - g_kick_at[i];
        if (d >= 16u + 2u * k_qwc[i] && d <= 160u) ok++;
    }
    DisableDmac(DMAC_TO_SPR);
    RemoveDmacHandler(DMAC_TO_SPR, h);
    printf("clockmodes: dma completions inside their kicking block %d/%d\n", ok, KICKS);
    printf("clockmodes: done\n");
    return 0;
}
