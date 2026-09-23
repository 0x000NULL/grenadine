/* M2 own test (TARGETS.md #2, docs/samples-baseline.md): EE kernel threads and semaphores through
 * ps2sdk libkernel. Built by tests/elf/samples.mk against the image's ps2sdk (crt0 + libkernel).
 *
 * No ps2sdk sample exercises thread scheduling or semaphores directly, so this program does.
 * Its bin/samples/kthread.expected is DERIVED FROM THE EE KERNEL SEMANTICS, NOT CAPTURED ON
 * HARDWARE; every line is justified in docs/samples-baseline.md.
 *
 * Every event is appended to a log in memory and printed only at the very end, when every other
 * thread has exited: printf goes through the SIF fileio RPC and blocks the caller in WaitSema
 * while the IOP answers, which on hardware would let lower-priority threads run for an
 * IOP-latency-dependent time. Printing only at the end keeps the order timing-independent.
 *
 * Priorities (lower number = higher priority): ps2sdk InitThread runs a priority-0 "top" thread
 * (blocked on its own semaphore unless an i-variant request arrives; none does here) and sets
 * main to 1. main moves itself to 10; A runs at 5 (above main), B starts at 20 (below main). */
#include <kernel.h>
#include <stdio.h>
#include <string.h>

static char g_log[512];
static int g_len;

static void put(const char *s)
{
    size_t n = strlen(s);
    if (g_len + n + 1 < sizeof(g_log)) {
        memcpy(g_log + g_len, s, n);
        g_len += n;
        g_log[g_len++] = ' ';
    }
}

static void put_hex(const char *tag, int v)
{
    static const char hex[] = "0123456789abcdef";
    char buf[32];
    int i = 0;
    while (*tag) buf[i++] = *tag++;
    buf[i++] = '=';
    buf[i++] = hex[(v >> 4) & 15];
    buf[i++] = hex[v & 15];
    buf[i] = 0;
    put(buf);
}

static int g_sema;
static int g_main_id;
static u8 g_stack_a[0x1000] __attribute__((aligned(16)));
static u8 g_stack_b[0x1000] __attribute__((aligned(16)));
extern void *_gp;

static void thread_a(void *arg)
{
    (void)arg;
    put("a1");
    WaitSema(g_sema); /* count 0: blocks, main runs */
    put("a2");        /* main's SignalSema woke A, which outranks main */
    SleepThread();    /* wakeup count 0: blocks until main's WakeupThread */
    put("a3");
    ExitThread();
}

static void thread_b(void *arg)
{
    (void)arg;
    put("b1");                      /* reached through main's RotateThreadReadyQueue(10) */
    RotateThreadReadyQueue(10);     /* back to main, B goes to the tail of priority 10 */
    put("b2");                      /* main slept */
    WakeupThread(g_main_id);        /* main becomes ready at B's own priority: no switch */
    put("b3");
    ExitThread();                   /* main is the only ready thread left */
}

static int status_of(int id)
{
    ee_thread_status_t st;
    if (ReferThreadStatus(id, &st) < 0) return 0xff;
    return st.status;
}

static int new_thread(void (*fn)(void *), u8 *stack, int prio)
{
    ee_thread_t t;
    memset(&t, 0, sizeof(t));
    t.func = (void *)fn;
    t.stack = stack;
    t.stack_size = 0x1000;
    t.gp_reg = &_gp;
    t.initial_priority = prio;
    return CreateThread(&t);
}

int main(void)
{
    ee_sema_t s;
    ee_sema_t ref;
    int a, b;

    g_main_id = GetThreadId();
    ChangeThreadPriority(g_main_id, 10);

    memset(&s, 0, sizeof(s));
    s.init_count = 0;
    s.max_count = 1;
    g_sema = CreateSema(&s);

    a = new_thread(thread_a, g_stack_a, 5);
    b = new_thread(thread_b, g_stack_b, 20);
    put("m1");
    put_hex("A", status_of(a)); /* created, not started: THS_DORMANT 0x10 */

    StartThread(b, NULL);       /* priority 20 < main's 10: B only becomes ready */
    put("m2");
    StartThread(a, NULL);       /* priority 5 outranks main: A runs at once ("a1") */
    put("m3");                  /* A blocked in WaitSema */
    put_hex("A", status_of(a)); /* THS_WAIT 0x04 */
    SignalSema(g_sema);         /* wakes A, which outranks main: "a2", then A sleeps */
    put("m4");
    put_hex("A", status_of(a)); /* THS_WAIT 0x04 (sleeping) */
    put_hex("B", status_of(b)); /* THS_READY 0x02 */
    WakeupThread(a);            /* A runs at once: "a3", ExitThread */
    put("m5");
    put_hex("A", status_of(a)); /* THS_DORMANT 0x10 */

    ChangeThreadPriority(b, 10); /* equal to main: B queued behind main, no switch */
    put("m6");
    RotateThreadReadyQueue(10);  /* main to the tail of priority 10: B runs ("b1"), rotates back */
    put("m7");
    SuspendThread(b);            /* B was ready: THS_SUSPEND */
    put_hex("B", status_of(b));  /* 0x08 */
    RotateThreadReadyQueue(10);  /* nothing else ready at 10: main keeps running */
    put("m8");
    ResumeThread(b);             /* B ready again at 10, not above main: no switch */
    put_hex("B", status_of(b));  /* 0x02 */
    SleepThread();               /* main waits; B runs "b2", wakes main, "b3", exits */
    put("m9");
    put_hex("B", status_of(b));  /* THS_DORMANT 0x10 */

    put(PollSema(g_sema) < 0 ? "p-" : "p+"); /* count 0: fails */
    SignalSema(g_sema);                      /* nobody waits: count 1 */
    memset(&ref, 0, sizeof(ref));
    ReferSemaStatus(g_sema, &ref);
    put_hex("c", ref.count);                 /* 1 */
    put(PollSema(g_sema) < 0 ? "p-" : "p+"); /* count 1 -> 0: succeeds */
    memset(&ref, 0, sizeof(ref));
    ReferSemaStatus(g_sema, &ref);
    put_hex("c", ref.count);                 /* 0 */

    put(DeleteThread(a) >= 0 ? "da" : "da!");
    put(DeleteThread(b) >= 0 ? "db" : "db!");
    put(DeleteSema(g_sema) >= 0 ? "ds" : "ds!");

    g_log[g_len ? g_len - 1 : 0] = 0;
    printf("kthread: %s\n", g_log);
    printf("kthread: done\n");
    return 0;
}
