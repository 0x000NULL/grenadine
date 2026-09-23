/* M0 end-to-end program: freestanding, prints through the EE SIO TX register and exits through
 * the debug port. Exercises bss zeroing, 64-bit shifts, a loop, a call through a function pointer
 * (jalr -> indirect entry table) and a switch (jr through a jump table -> interpreter fallback
 * until the profile loop feeds the targets back). */
#include "ps2test.h"

static u32 bss_word[4];
static const char* const msg = "hello from EE\n";

/* volatile so -O2 cannot fold the loop, the pointer call or the switch. */
static volatile u32 ten = 10;
static volatile u32 pick = 0;

static u32 add_one(u32 x) { return x + 1; }
static u32 add_two(u32 x) { return x + 2; }

typedef u32 (*fn_t)(u32);
static fn_t fns[2] = {add_one, add_two};

/* Each case does something different so gcc cannot turn the switch into a lookup table; at
 * -O2 this becomes a real jump table (jr through .rodata), the indirect-jump case for stage 6. */
static void classify(u32 v) {
    switch (v) {
        case 0: sio_putc('z'); break;
        case 1: sio_puts("one"); break;
        case 2: sio_puthex(v, 1); break;
        case 3: sio_putdec(-3); break;
        case 4: sio_puts("IV"); break;
        case 5: sio_puthex64(0x55ull); break;
        case 6: sio_putc('6'); sio_putc('!'); break;
        default: sio_putc('?'); break;
    }
    sio_putc(',');
}

int main(void) {
    sio_puts(msg);
    sio_puts("bss=");
    sio_puthex(bss_word[0] | bss_word[1] | bss_word[2] | bss_word[3], 8);
    sio_putc('\n');

    u64 wide = 0x123456789ABCDEF0ull;
    sio_puts("dsll=");
    sio_puthex64(wide << 4);
    sio_putc('\n');

    sio_puts("dec=");
    sio_putdec(-1234567);
    sio_putc('\n');

    u32 sum = 0;
    for (u32 i = 1; i <= ten; ++i) sum += i;
    sio_puts("sum=");
    sio_puthex(sum, 8);
    sio_putc('\n');

    u32 r = fns[pick](40);
    r = fns[pick + 1](r);
    sio_puts(r == 43 ? "fp=ok\n" : "fp=bad\n");

    sio_puts("sw=");
    for (u32 i = 0; i < 7; ++i) classify(i + pick);
    classify(99);
    sio_putc('\n');

    test_exit(0);
    return 0;
}
