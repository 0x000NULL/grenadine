// EE kernel HLE (ps2/kernel.h): syscall dispatch, heap, semaphores, the thread table and
// scheduler, interrupt-handler delivery, Exit/deadlock, and the interpreter's SYSCALL hook.
// Expectations come from ps2sdk's contracts (crt0 SetupThread/SetupHeap, ee_sema_t,
// ee_thread_t, THS_* values), written independently of the implementation.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include "ps2/interp.h"
#include "ps2/kernel.h"
#include "ps2/sif.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"
#include "support/asm.h"

using namespace recomp;
using namespace recomp::rt;

namespace {

constexpr u32 kThsRun = 0x01, kThsReady = 0x02, kThsWait = 0x04, kThsDormant = 0x10;
constexpr u32 kRoot = 0x00100F00u;  // SetupThread's "ExitThread" return address
constexpr u32 kCallPc = 0x00100000u;

struct Guest {
    Ctx* ctx = ctx_create();
    Guest() { ps2::kernel_reset(); }
    ~Guest() {
        ps2::kernel_reset();
        ctx_destroy(ctx);
    }
};

/// Issues syscall `num` from `pc` with the given arguments; returns what kernel_syscall did.
bool sys(Ctx* ctx, s32 num, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0, u32 t0 = 0, u32 pc = kCallPc) {
    ctx->pc = pc;
    ctx->gpr[3].d[0] = static_cast<u64>(static_cast<s64>(num));
    ctx->gpr[4].d[0] = a0;
    ctx->gpr[5].d[0] = a1;
    ctx->gpr[6].d[0] = a2;
    ctx->gpr[7].d[0] = a3;
    ctx->gpr[8].d[0] = t0;
    return ps2::kernel_syscall(ctx);
}

s32 v0(const Ctx* ctx) { return static_cast<s32>(ctx->gpr[2].w[0]); }

/// SetupThread with an explicit 64 KB stack at 0x01000000; returns the $sp it hands back.
u32 setup_main(Ctx* ctx) {
    REQUIRE(sys(ctx, 60, 0x00150000u, 0x01000000u, 0x10000u, 0, kRoot));
    ctx->gpr[29].d[0] = ctx->gpr[2].d[0];
    return ctx->gpr[2].w[0];
}

u32 create_sema(Ctx* ctx, s32 init, s32 max, u32 at = 0x00200000u) {
    mem_write32(ctx, at + 0, 0);
    mem_write32(ctx, at + 4, static_cast<u32>(max));
    mem_write32(ctx, at + 8, static_cast<u32>(init));
    mem_write32(ctx, at + 12, 0);
    mem_write32(ctx, at + 16, 0);
    mem_write32(ctx, at + 20, 0);
    REQUIRE(sys(ctx, 64, at));
    return static_cast<u32>(v0(ctx));
}

u32 create_thread(Ctx* ctx, u32 func, u32 stack, u32 size, s32 prio, u32 at = 0x00200100u) {
    mem_write32(ctx, at + 0x00, 0);
    mem_write32(ctx, at + 0x04, func);
    mem_write32(ctx, at + 0x08, stack);
    mem_write32(ctx, at + 0x0C, size);
    mem_write32(ctx, at + 0x10, 0x00150000u);
    mem_write32(ctx, at + 0x14, static_cast<u32>(prio));
    REQUIRE(sys(ctx, 32, at));
    return static_cast<u32>(v0(ctx));
}

}  // namespace

TEST_CASE("kernel: unknown syscall numbers are not handled and leave ctx untouched") {
    Guest g;
    g.ctx->gpr[2].d[0] = 0x1234;
    CHECK_FALSE(sys(g.ctx, 0x7D, 1, 2, 3));  // not modelled
    CHECK(g.ctx->pc == kCallPc);
    CHECK(g.ctx->gpr[2].d[0] == 0x1234u);
    CHECK_FALSE(g.ctx->exited);
}

TEST_CASE("kernel: SetupThread / SetupHeap / EndOfHeap follow the ps2sdk crt0 contract") {
    Guest g;
    // Explicit stack: top = stack + size, minus the 0x2A0-byte thread-context reservation.
    CHECK(setup_main(g.ctx) == 0x01000000u + 0x10000u - 0x2A0u);
    CHECK(g.ctx->pc == kCallPc + 4);
    CHECK(ps2::kernel_current_thread() == 1);
    CHECK(ps2::kernel_thread_status(1) == kThsRun);
    CHECK(ps2::kernel_thread_priority(1) == 0);
    // Heap: explicit size ends at base + size; -1 ends at the bottom of the main stack.
    REQUIRE(sys(g.ctx, 61, 0x00180000u, 0x1000u));
    CHECK(static_cast<u32>(v0(g.ctx)) == 0x00181000u);
    REQUIRE(sys(g.ctx, 62));
    CHECK(static_cast<u32>(v0(g.ctx)) == 0x00181000u);
    REQUIRE(sys(g.ctx, 61, 0x00180000u, 0xFFFFFFFFu));
    CHECK(static_cast<u32>(v0(g.ctx)) == 0x01000000u);
}

TEST_CASE("kernel: SetupThread with stack -1 puts the stack 4 KB below the top of RAM") {
    Guest g;
    REQUIRE(sys(g.ctx, 60, 0x00150000u, 0xFFFFFFFFu, 0x20000u, 0, kRoot));
    CHECK(g.ctx->gpr[2].w[0] == 0x02000000u - 0x1000u - 0x2A0u);
    REQUIRE(sys(g.ctx, 61, 0x00180000u, 0xFFFFFFFFu));
    CHECK(g.ctx->gpr[2].w[0] == 0x02000000u - 0x1000u - 0x20000u);
}

TEST_CASE("kernel: memory size, cache, OSD config params, kernel-patch calls") {
    Guest g;
    setup_main(g.ctx);
    REQUIRE(sys(g.ctx, 127));
    CHECK(static_cast<u32>(v0(g.ctx)) == 32u * 1024 * 1024);
    REQUIRE(sys(g.ctx, 100, 0));
    CHECK(v0(g.ctx) == 0);
    // Default ConfigParam: English, version 1, GMT, japLanguage 1.
    REQUIRE(sys(g.ctx, 75, 0x00200000u));
    const u32 cfg = mem_read32(g.ctx, 0x00200000u);
    CHECK(((cfg >> 16) & 0x1F) == 1u);   // language
    CHECK(((cfg >> 13) & 0x7) == 1u);    // version
    CHECK(((cfg >> 21) & 0x7FF) == 0u);  // timezone offset
    mem_write32(g.ctx, 0x00200010u, 0x00030000u);
    REQUIRE(sys(g.ctx, 74, 0x00200010u));
    REQUIRE(sys(g.ctx, 75, 0x00200020u));
    CHECK(mem_read32(g.ctx, 0x00200020u) == 0x00030000u);
    // Copy is a kernel-mode memcpy (KSEG0 destination).
    mem_write32(g.ctx, 0x00210000u, 0xCAFEF00Du);
    REQUIRE(sys(g.ctx, 90, 0x80076000u, 0x00210000u, 4));
    CHECK(mem_read32(g.ctx, 0x00076000u) == 0xCAFEF00Du);
    // SetSyscall is recorded and GetEntryAddress reads it back.
    REQUIRE(sys(g.ctx, 116, 0xFC, 0x80076100u));
    REQUIRE(sys(g.ctx, 91, 0xFC));
    CHECK(g.ctx->gpr[2].w[0] == 0x80076100u);
    REQUIRE(sys(g.ctx, 130));  // _InitTLB
    CHECK(v0(g.ctx) == 0);
}

TEST_CASE("kernel: SignalSema zeroes the 0x2A0 bytes below $sp and nothing else (DECISIONS #38)") {
    Guest g;
    setup_main(g.ctx);
    const u32 s = create_sema(g.ctx, 0, 1);
    const u32 sp = 0x00180000u;
    for (u32 a = sp - 0x2A4u; a < sp + 4u; a += 4) mem_write32(g.ctx, a, 0xA5A5A5A5u);
    g.ctx->gpr[29].w[0] = sp;
    REQUIRE(sys(g.ctx, 66, s));
    CHECK(mem_read32(g.ctx, sp - 0x2A4u) == 0xA5A5A5A5u);  // just below the reserve: kept
    CHECK(mem_read32(g.ctx, sp - 0x2A0u) == 0u);
    CHECK(mem_read32(g.ctx, sp - 4u) == 0u);
    CHECK(mem_read32(g.ctx, sp) == 0xA5A5A5A5u);  // at $sp and above: kept
    g.ctx->gpr[29].w[0] = 0x100u;  // $sp below the reserve: must not wrap to 0xFFFFFxxx
    mem_write32(g.ctx, 0x0u, 0xA5A5A5A5u);
    REQUIRE(sys(g.ctx, 66, s));
    CHECK(mem_read32(g.ctx, 0x0u) == 0xA5A5A5A5u);  // the guard skips the whole clear
}

TEST_CASE("kernel: semaphores create/poll/signal/wait/refer/delete") {
    Guest g;
    setup_main(g.ctx);
    const u32 s = create_sema(g.ctx, 0, 1);
    CHECK(s == 1u);  // ids start at 1 (ps2sdk fdman treats <= 0 as failure)
    REQUIRE(sys(g.ctx, 69, s));  // PollSema on 0
    CHECK(v0(g.ctx) < 0);
    REQUIRE(sys(g.ctx, 66, s));  // SignalSema
    CHECK(static_cast<u32>(v0(g.ctx)) == s);
    CHECK(ps2::kernel_sema_count(static_cast<int>(s)) == 1);
    REQUIRE(sys(g.ctx, 68, s));  // WaitSema: count 1 -> 0, no block
    CHECK(static_cast<u32>(v0(g.ctx)) == s);
    CHECK(ps2::kernel_sema_count(static_cast<int>(s)) == 0);
    CHECK(ps2::kernel_current_thread() == 1);
    REQUIRE(sys(g.ctx, -67, s));  // iSignalSema
    REQUIRE(sys(g.ctx, 71, s, 0x00200200u));  // ReferSemaStatus
    CHECK(mem_read32(g.ctx, 0x00200200u) == 1u);      // count
    CHECK(mem_read32(g.ctx, 0x00200204u) == 1u);      // max_count
    CHECK(mem_read32(g.ctx, 0x0020020Cu) == 0u);      // wait_threads
    CHECK(create_sema(g.ctx, 3, 5, 0x00200300u) == 2u);
    REQUIRE(sys(g.ctx, 65, s));  // DeleteSema
    CHECK(ps2::kernel_sema_count(static_cast<int>(s)) == -1);
    REQUIRE(sys(g.ctx, 66, s));  // signal a deleted semaphore
    CHECK(v0(g.ctx) < 0);
    CHECK(create_sema(g.ctx, 0, 1, 0x00200400u) == 1u);  // the freed id is reused
}

TEST_CASE("kernel: threads start, preempt by priority, block on semaphores and switch back") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    const u32 main_sp = c->gpr[29].w[0];
    c->gpr[16].d[0] = 0x5151;  // a callee-saved register of the main thread
    const u32 s = create_sema(c, 0, 1);
    const u32 t = create_thread(c, 0x00300000u, 0x00400000u, 0x1000u, 0);
    CHECK(t == 2u);
    CHECK(ps2::kernel_thread_status(2) == kThsDormant);

    // Equal priority (0): StartThread does not preempt the caller.
    REQUIRE(sys(c, 34, t, 0xABCD));
    CHECK(ps2::kernel_current_thread() == 1);
    CHECK(ps2::kernel_thread_status(2) == kThsReady);
    CHECK(c->pc == kCallPc + 4);

    // ChangeThreadPriority(TH_SELF, 1): thread 2 now outranks main and runs at its entry.
    REQUIRE(sys(c, 41, 0, 1, 0, 0, 0, 0x00100100u));
    CHECK(ps2::kernel_current_thread() == 2);
    CHECK(ps2::kernel_thread_status(1) == kThsReady);
    CHECK(c->pc == 0x00300000u);
    CHECK(c->gpr[4].w[0] == 0xABCDu);                          // StartThread's argument
    CHECK(c->gpr[29].w[0] == 0x00400000u + 0x1000u - 0x2A0u);  // stack top - context reserve
    CHECK(c->gpr[31].w[0] == kRoot);                           // returns into ExitThread
    CHECK(c->gpr[16].d[0] == 0);                               // fresh register set

    // Thread 2 waits on the empty semaphore: main resumes after its ChangeThreadPriority,
    // with that call's return value (old priority 0) and its own registers.
    REQUIRE(sys(c, 68, s, 0, 0, 0, 0, 0x00300010u));
    CHECK(ps2::kernel_current_thread() == 1);
    CHECK(ps2::kernel_thread_status(2) == kThsWait);
    CHECK(c->pc == 0x00100104u);
    CHECK(v0(c) == 0);
    CHECK(c->gpr[16].d[0] == 0x5151u);
    CHECK(c->gpr[29].w[0] == main_sp);

    // Main signals: thread 2 (priority 0 < 1) preempts and returns from WaitSema with the id.
    REQUIRE(sys(c, 66, s, 0, 0, 0, 0, 0x00100200u));
    CHECK(ps2::kernel_current_thread() == 2);
    CHECK(c->pc == 0x00300014u);
    CHECK(static_cast<u32>(v0(c)) == s);
    CHECK(ps2::kernel_sema_count(static_cast<int>(s)) == 0);  // handed over, not counted

    // GetThreadId, ReferThreadStatus.
    REQUIRE(sys(c, 47, 0, 0, 0, 0, 0, 0x00300020u));
    CHECK(v0(c) == 2);
    REQUIRE(sys(c, 48, 1, 0x00200500u, 0, 0, 0, 0x00300024u));
    CHECK(mem_read32(c, 0x00200500u) == kThsReady);
    CHECK(mem_read32(c, 0x00200518u) == 1u);  // current priority of main

    // Thread 2 exits: main runs again, right after its SignalSema.
    REQUIRE(sys(c, 35, 0, 0, 0, 0, 0, 0x00300028u));
    CHECK(ps2::kernel_current_thread() == 1);
    CHECK(ps2::kernel_thread_status(2) == kThsDormant);
    CHECK(c->pc == 0x00100204u);
    CHECK(static_cast<u32>(v0(c)) == s);
    // A dormant thread can be deleted and its id reused.
    REQUIRE(sys(c, 33, t));
    CHECK(ps2::kernel_thread_status(2) == 0u);
    CHECK(create_thread(c, 0x00300000u, 0x00400000u, 0x1000u, 10, 0x00200600u) == 2u);
}

TEST_CASE("kernel: RotateThreadReadyQueue yields to the next thread of the same priority") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    const u32 t = create_thread(c, 0x00300000u, 0x00400000u, 0x1000u, 0);
    REQUIRE(sys(c, 34, t, 0));
    CHECK(ps2::kernel_current_thread() == 1);
    REQUIRE(sys(c, 43, 0, 0, 0, 0, 0, 0x00100300u));
    CHECK(ps2::kernel_current_thread() == 2);
    CHECK(c->pc == 0x00300000u);
    REQUIRE(sys(c, 43, 0, 0, 0, 0, 0, 0x00300040u));
    CHECK(ps2::kernel_current_thread() == 1);
    CHECK(c->pc == 0x00100304u);
}

TEST_CASE("kernel: sleep / wakeup counts") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    const u32 t = create_thread(c, 0x00300000u, 0x00400000u, 0x1000u, 1);
    REQUIRE(sys(c, 34, t, 0));
    REQUIRE(sys(c, 51, t));  // WakeupThread on a ready thread: counted
    REQUIRE(sys(c, 41, 0, 2, 0, 0, 0, 0x00100400u));  // main drops below thread 2
    CHECK(ps2::kernel_current_thread() == 2);
    REQUIRE(sys(c, 50, 0, 0, 0, 0, 0, 0x00300050u));  // SleepThread consumes the wakeup
    CHECK(ps2::kernel_current_thread() == 2);
    REQUIRE(sys(c, 50, 0, 0, 0, 0, 0, 0x00300054u));  // now it really sleeps
    CHECK(ps2::kernel_current_thread() == 1);
    CHECK(ps2::kernel_thread_status(2) == kThsWait);
    REQUIRE(sys(c, 51, t, 0, 0, 0, 0, 0x00100500u));  // wake it: it outranks main
    CHECK(ps2::kernel_current_thread() == 2);
    CHECK(c->pc == 0x00300058u);
}

TEST_CASE("kernel: Exit stops the guest with its status") {
    Guest g;
    setup_main(g.ctx);
    REQUIRE(sys(g.ctx, 4, 42));
    CHECK(g.ctx->exited);
    CHECK(g.ctx->exit_code == 42);
}

TEST_CASE("kernel: waiting on a semaphore nothing can signal is a guest deadlock (exit 249)") {
    Guest g;
    setup_main(g.ctx);
    const u32 s = create_sema(g.ctx, 0, 1);
    REQUIRE(sys(g.ctx, 68, s));
    CHECK(g.ctx->exited);
    CHECK(g.ctx->exit_code == ps2::kExitDeadlock);
}

TEST_CASE("kernel: when every thread has exited the guest ends with exit code 0") {
    Guest g;
    setup_main(g.ctx);
    REQUIRE(sys(g.ctx, 36));  // ExitDeleteThread on the only thread
    CHECK(g.ctx->exited);
    CHECK(g.ctx->exit_code == 0);
}

TEST_CASE("kernel: a SIF0 completion runs the DMAC handler after the syscall and returns via the trampoline") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    // Handler: `jr $ra ; nop` at 0x00300000.
    mem_write32(c, 0x00300000u, test::mk_rtype(0, 31, 0, 0, 0, 0x08));
    mem_write32(c, 0x00300004u, 0);
    c->gpr[28].d[0] = 0x00150000u;
    REQUIRE(sys(c, 18, 5, 0x00300000u, 0, 0x77));  // AddDmacHandler(5, h, 0, arg 0x77)
    const s32 hid = v0(c);
    CHECK(hid > 0);
    REQUIRE(sys(c, 22, 5));  // _EnableDmac(5)

    // Publish an EE command buffer (INIT_CMD opt 0) and arm SIF0.
    const u32 pktbuf = 0x00220000u, pkt = 0x00221000u, list = 0x00222000u;
    auto send = [&](u32 cid, u32 opt, u32 word4) {
        for (u32 i = 0; i < 32; i += 4) mem_write32(c, pkt + i, 0);
        mem_write32(c, pkt + 0, 32);  // psize
        mem_write32(c, pkt + 8, cid);
        mem_write32(c, pkt + 12, opt);
        mem_write32(c, pkt + 16, word4);
        mem_write32(c, list + 0, pkt);
        mem_write32(c, list + 4, ps2::sif::kIopCmdBuffer);
        mem_write32(c, list + 8, 32);
        mem_write32(c, list + 12, ps2::sif::kDmaErt | ps2::sif::kDmaIntO);
    };
    send(ps2::sif::kCmdInitCmd, 0, pktbuf);
    REQUIRE(sys(c, 119, list, 1));
    CHECK(c->pc == kCallPc + 4);  // nothing to deliver yet
    REQUIRE(sys(c, 120));          // SifSetDChain
    // RPC init: the IOP answers SET_SREG; the handler runs right after SifSetDma returns.
    c->gpr[16].d[0] = 0x1616;
    send(ps2::sif::kCmdInitCmd, 1, 0);
    REQUIRE(sys(c, 119, list, 1, 0, 0, 0, 0x00100600u));
    CHECK(ps2::kernel_handlers_run() == 1);
    CHECK(c->pc == 0x00300000u);
    CHECK(c->gpr[4].w[0] == 5u);     // channel
    CHECK(c->gpr[5].w[0] == 0x77u);  // handler argument
    CHECK(c->gpr[28].w[0] == 0x00150000u);
    CHECK(c->gpr[29].w[0] == ps2::kKernelIrqStackTop);
    CHECK(c->gpr[31].w[0] == ps2::kKernelTrampolineAddr);
    CHECK((c->cop0_status & (1u << 16)) == 0);  // entered with interrupts disabled
    // The SET_SREG packet is in the EE buffer.
    CHECK(mem_read32(c, pktbuf + 8) == ps2::sif::kCmdSetSreg);
    CHECK(mem_read32(c, pktbuf + 16) == 0u);
    CHECK(mem_read32(c, pktbuf + 20) == 1u);
    // Run the handler in the interpreter: jr $ra -> trampoline -> back to the interrupted pc.
    ps2::interp_step(c);  // jr ra + slot
    CHECK(c->pc == ps2::kKernelTrampolineAddr);
    ps2::interp_step(c);  // addiu v1
    ps2::interp_step(c);  // syscall kHleHandlerReturn
    CHECK(c->pc == 0x00100604u);
    CHECK(c->gpr[16].d[0] == 0x1616u);
    CHECK((c->cop0_status & (1u << 16)) != 0);
    CHECK(ps2::kernel_current_thread() == 1);
    CHECK_FALSE(c->exited);
    // Removing the handler: a later completion is dropped instead of delivered.
    REQUIRE(sys(c, 19, 5, static_cast<u32>(hid)));
    CHECK(v0(c) == 0);
}

TEST_CASE("kernel: the interpreter's SYSCALL goes through the HLE and continues at pc + 4") {
    Guest g;
    Ctx* c = g.ctx;
    using test::mk_itype;
    using test::mk_rtype;
    const u32 base = 0x00100000u;
    const u32 prog[] = {
        mk_itype(0x09, 0, 3, 0x7F),  // addiu v1, zero, GetMemorySize
        mk_rtype(0, 0, 0, 0, 0, 0x0C),  // syscall
        mk_rtype(0, 2, 0, 16, 0, 0x25),  // or s0, v0, zero
        mk_itype(0x09, 0, 3, 4),      // addiu v1, zero, KExit
        mk_itype(0x09, 0, 4, 42),     // addiu a0, zero, 42
        mk_rtype(0, 0, 0, 0, 0, 0x0C),  // syscall
        mk_rtype(0, 0, 0, 0, 0, 0x0D),  // break (never reached)
    };
    for (u32 i = 0; i < sizeof prog / sizeof prog[0]; ++i) mem_write32(c, base + i * 4, prog[i]);
    c->pc = base;
    ps2::interp_run(c, 100);
    CHECK(c->exited);
    CHECK(c->exit_code == 42);
    CHECK(c->gpr[16].w[0] == 32u * 1024 * 1024);
}

TEST_CASE("kernel: an unmodelled syscall still stops the interpreter with exit 250") {
    Guest g;
    Ctx* c = g.ctx;
    const u32 base = 0x00100000u;
    mem_write32(c, base, test::mk_itype(0x09, 0, 3, 0x7D));  // addiu v1, zero, 0x7D
    mem_write32(c, base + 4, test::mk_rtype(0, 0, 0, 0, 0, 0x0C));
    c->pc = base;
    ps2::interp_run(c, 10);
    CHECK(c->exited);
    CHECK(c->exit_code == 250);
}
