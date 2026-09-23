/* M2 own test (TARGETS.md #2, docs/samples-baseline.md): EE kernel interrupt paths through ps2sdk
 * libkernel: an INTC VBLANK-start handler that wakes a thread with iWakeupThread, kernel alarms
 * (SetAlarm / ReleaseAlarm, iSetAlarm and iSignalSema from an alarm callback) and a DMAC handler
 * on the toSPR channel (9). Built by tests/elf/samples.mk against the image's ps2sdk.
 *
 * No ps2sdk sample covers these (the samples' alarms are libkernel's TIMER2-based
 * SetTimerAlarm; their vsync waits poll GS CSR), so this program does. Its
 * bin/samples/kintr.expected is DERIVED FROM THE EE KERNEL SEMANTICS, NOT CAPTURED ON HARDWARE;
 * every line is justified in docs/samples-baseline.md.
 *
 * The output never depends on how long anything takes: handlers append to an in-memory log,
 * the order they append in is fixed by the alarm times (H-sync ticks) or by a single waiter, and
 * everything is printed at the end after every handler is removed and every alarm has fired or
 * been released (printf blocks in the SIF fileio RPC). */
#include <kernel.h>
#include <stdio.h>
#include <string.h>

static char g_log[256];
static volatile int g_len;

static void put(const char *s)
{
    size_t n = strlen(s);
    if (g_len + n + 1 < sizeof(g_log)) {
        memcpy(g_log + g_len, s, n);
        g_len += n;
        g_log[g_len++] = ' ';
    }
}

extern void *_gp;
static int g_done;           /* semaphore main waits on, signalled once per phase */
static int g_waiter;         /* thread woken by the VBLANK handler */
static volatile int g_vblanks;
static u8 g_stack[0x1000] __attribute__((aligned(16)));

/* ---- phase 1: INTC VBLANK start -> iWakeupThread ------------------------------------------ */
static s32 vblank_handler(s32 cause)
{
    (void)cause;
    if (++g_vblanks == 3) iWakeupThread(g_waiter); /* exactly once, on the third VBLANK */
    ExitHandler();
    return 0;
}

static void waiter(void *arg)
{
    (void)arg;
    SleepThread();       /* until the handler's iWakeupThread */
    put("w");
    SignalSema(g_done);
    ExitThread();
}

/* ---- phase 2: kernel alarms (H-sync ticks) ------------------------------------------------- */
static void alarm_cb(s32 id, u16 time, void *common)
{
    const char *tag = (const char *)common;
    (void)id;
    (void)time;
    put(tag);
    if (tag[0] == 'B') iSetAlarm(300, alarm_cb, (void *)"D"); /* fires ~400 ticks in, after A */
    if (tag[0] == 'D') iSignalSema(g_done);
    ExitHandler();
}

/* ---- phase 3: DMAC toSPR (channel 9) completion ---------------------------------------------- */
#define D9_CHCR ((volatile u32 *)0x1000D400)
#define D9_MADR ((volatile u32 *)0x1000D410)
#define D9_QWC  ((volatile u32 *)0x1000D420)
#define D9_SADR ((volatile u32 *)0x1000D480)
#define SPR_BASE ((volatile u32 *)0x70000000)

static u32 g_src[16] __attribute__((aligned(64)));

static s32 dmac_handler(s32 channel)
{
    if (channel == DMAC_TO_SPR) iSignalSema(g_done);
    ExitHandler();
    return 0;
}

int main(void)
{
    ee_sema_t s;
    ee_thread_t t;
    int h, i, ok, c;

    memset(&s, 0, sizeof(s));
    s.init_count = 0;
    s.max_count = 1;
    g_done = CreateSema(&s);

    /* phase 1: main is priority 1 after ps2sdk's InitThread. The waiter (2) starts below main,
     * then main drops to 3, so the waiter runs at once and sleeps; only then is the handler
     * installed and main blocks. */
    memset(&t, 0, sizeof(t));
    t.func = (void *)waiter;
    t.stack = g_stack;
    t.stack_size = sizeof(g_stack);
    t.gp_reg = &_gp;
    t.initial_priority = 2;
    g_waiter = CreateThread(&t);
    StartThread(g_waiter, NULL);        /* lower priority than main: only ready */
    ChangeThreadPriority(GetThreadId(), 3); /* main below the waiter: it runs and sleeps */
    put("v0");
    h = AddIntcHandler(INTC_VBLANK_S, vblank_handler, 0);
    EnableIntc(INTC_VBLANK_S);
    WaitSema(g_done);                   /* the waiter signals after its wakeup */
    DisableIntc(INTC_VBLANK_S);
    RemoveIntcHandler(INTC_VBLANK_S, h);
    put(g_vblanks >= 3 ? "v3" : "v?");

    /* phase 2: C is released before it can fire; B (100) fires before A (200); B's iSetAlarm
     * schedules D 300 ticks after B, i.e. after A; D wakes main. */
    c = SetAlarm(50, alarm_cb, (void *)"C");
    put(ReleaseAlarm(c) >= 0 ? "rc" : "rc!");
    SetAlarm(200, alarm_cb, (void *)"A");
    SetAlarm(100, alarm_cb, (void *)"B");
    WaitSema(g_done);

    /* phase 3: 4 qwords RAM -> scratchpad offset 0x100 by toSPR normal mode. */
    for (i = 0; i < 16; i++) g_src[i] = 0x5A000000u | (u32)(i * 0x01010101u);
    FlushCache(0);                      /* write the source back to RAM before the DMA reads it */
    h = AddDmacHandler(DMAC_TO_SPR, dmac_handler, 0);
    EnableDmac(DMAC_TO_SPR);
    *D9_SADR = 0x100;
    *D9_MADR = (u32)g_src & 0x0FFFFFFF;
    *D9_QWC = 4;
    *D9_CHCR = 0x100;                   /* STR, normal mode */
    WaitSema(g_done);
    DisableDmac(DMAC_TO_SPR);
    RemoveDmacHandler(DMAC_TO_SPR, h);
    ok = 1;
    for (i = 0; i < 16; i++)
        if (SPR_BASE[0x100 / 4 + i] != g_src[i]) ok = 0;
    put(ok ? "d" : "d!");

    DeleteSema(g_done);
    g_log[g_len ? g_len - 1 : 0] = 0;
    printf("kintr: %s\n", g_log);
    printf("kintr: done\n");
    return 0;
}
