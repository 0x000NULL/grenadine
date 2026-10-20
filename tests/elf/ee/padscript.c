/* M4.1 own test (TARGETS.md #2, docs/pad-script.md): what a guest reads from a scripted pad.
 * Built by tests/elf/samples.mk against the image's ps2sdk, linked with libpad (rom0:PADMAN).
 *
 * An INTC VBLANK-start handler counts fields from the start of main, so g_field is the number of
 * VBLANK starts so far: the field number a --pad-script line names (recomp's
 * clock::vblank_starts; the first VBLANK start comes long after main is entered). The program
 * opens port 0, waits until the pad is STABLE, switches it to DualShock mode (padSetMainMode,
 * locked) and pressure mode (padEnterPressMode), then once per field until field END_FIELD reads
 * the pad with padRead and prints the field number, the pressed buttons, the four axes and the
 * twelve pressure bytes whenever any of them changed. The first line ("start") is the state
 * after the setup and carries no field number, so the output does not depend on how many fields
 * the setup took.
 *
 * bin/samples/padscript.expected (from ee/padscript.expected) is DERIVED FROM THE SCRIPT
 * bin/samples/padscript.pad AND THE PAD MODEL OF ps2/iop/pad.h, NOT CAPTURED ON HARDWARE: a
 * script line for frame F shows as "field F". */
#include <kernel.h>
#include <loadfile.h>
#include <sifrpc.h>
#include <stdio.h>
#include <string.h>

#include <libpad.h>

#define END_FIELD 240

static char g_pad_buf[256] __attribute__((aligned(64)));
static volatile u32 g_field;
static int g_vsync;

static s32 vblank_handler(s32 cause)
{
    (void)cause;
    g_field++;
    iSignalSema(g_vsync);
    ExitHandler();
    return 0;
}

/* Blocks until the next VBLANK start; returns the new field number. */
static u32 next_field(void)
{
    u32 f = g_field;
    while (g_field == f) WaitSema(g_vsync);
    return g_field;
}

static void wait_ready(void)
{
    while (padGetState(0, 0) != PAD_STATE_STABLE || padGetReqState(0, 0) != PAD_RSTAT_COMPLETE)
        next_field();
}

static void print_state(const char *tag, const struct padButtonStatus *b)
{
    const unsigned char *p = &b->right_p;
    char press[25];
    int i;
    for (i = 0; i < 12; i++) sprintf(press + 2 * i, "%02x", p[i]);
    printf("%s: mode %02x btns %04x lx %02x ly %02x rx %02x ry %02x p %s\n", tag, b->mode,
           0xffff ^ b->btns, b->ljoy_h, b->ljoy_v, b->rjoy_h, b->rjoy_v, press);
}

int main(void)
{
    ee_sema_t s;
    struct padButtonStatus b, last;
    char tag[24];
    int i, n, h;
    u32 f;

    memset(&s, 0, sizeof(s));
    s.init_count = 0;
    s.max_count = 1;
    g_vsync = CreateSema(&s);
    h = AddIntcHandler(INTC_VBLANK_S, vblank_handler, 0);
    EnableIntc(INTC_VBLANK_S);

    SifInitRpc(0);
    if (SifLoadModule("rom0:SIO2MAN", 0, NULL) < 0 || SifLoadModule("rom0:PADMAN", 0, NULL) < 0) {
        printf("padscript: module load failed\n");
        return 1;
    }
    padInit(0);
    if (padPortOpen(0, 0, g_pad_buf) == 0) {
        printf("padscript: padPortOpen failed\n");
        return 1;
    }
    wait_ready();
    n = padInfoMode(0, 0, PAD_MODETABLE, -1);
    printf("padscript: %d modes (", n);
    for (i = 0; i < n; i++) printf(i ? " %d" : "%d", padInfoMode(0, 0, PAD_MODETABLE, i));
    printf("), current %d\n", padInfoMode(0, 0, PAD_MODECUREXID, 0));

    padSetMainMode(0, 0, PAD_MMODE_DUALSHOCK, PAD_MMODE_LOCK);
    wait_ready();
    printf("padscript: DualShock, current %d, press mode %d\n", padInfoMode(0, 0, PAD_MODECUREXID, 0),
           padInfoPressMode(0, 0));
    padEnterPressMode(0, 0);
    wait_ready();

    memset(&last, 0xff, sizeof(last));
    for (f = next_field(); f < END_FIELD; f = next_field()) {
        memset(&b, 0, sizeof(b));
        if (padRead(0, 0, &b) == 0) continue;
        if (memcmp(&b, &last, 20) == 0) continue; /* ok .. r2_p: everything the pad reports */
        if (last.mode == 0xff)
            strcpy(tag, "start");
        else
            sprintf(tag, "field %u", (unsigned)f);
        print_state(tag, &b);
        last = b;
    }

    DisableIntc(INTC_VBLANK_S);
    RemoveIntcHandler(INTC_VBLANK_S, h);
    DeleteSema(g_vsync);
    printf("padscript: done\n");
    return 0;
}
