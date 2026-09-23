// EE kernel syscall HLE (ps2/kernel.h, DECISIONS.md #12).
//
// Behaviour references, read only (LICENSES.md): ps2sdk ee/startup/src/crt0.c and the 2017
// crt0.s (SetupThread/SetupHeap contract, the ExitThread "root" return address),
// ee/kernel/src/{thread,alarm,libosd,tlbfunc,initsys,osd_config,sifcmd,sifrpc}.c (what libkernel
// asks of each call), ee/kernel/include/kernel.h (ee_thread_t, ee_sema_t, ee_thread_status_t,
// THS_*), Play! Source/ee/PS2OS.cpp (SetupThread stack placement incl. the 0x2A0-byte context
// reservation, SetupHeap/EndOfHeap, semaphore release rules). Nothing is copied.
#include "ps2/kernel.h"

#include <cstdio>
#include <deque>
#include <set>
#include <vector>

#include "ps2/kernel/syscall_table.h"
#include "ps2/mmio.h"
#include "ps2/r5900_ops.h"
#include "ps2/sif.h"
#include "recomp/mem.h"

namespace ps2 {

namespace {

using recomp::rt::Ctx;
using recomp::rt::mem_read32;
using recomp::rt::mem_read8;
using recomp::rt::mem_write32;
using recomp::rt::mem_write8;

// ------------------------------------------------------------------------ constants
constexpr int kMaxThreads = 256;  // ids 1..255 (0 = TH_SELF)
constexpr int kMaxSemas = 256;    // ids 1..255
constexpr int kMaxPriority = 127;
constexpr int kLines = 16;

constexpr u32 kThsRun = 0x01, kThsReady = 0x02, kThsWait = 0x04, kThsSuspend = 0x08, kThsDormant = 0x10;
constexpr u32 kWaitNone = 0, kWaitSleep = 1, kWaitSema = 2;

constexpr u32 kStatusIe = 1u << 0;
constexpr u32 kStatusEie = 1u << 16;

/// Bytes the kernel reserves below a thread's stack top for its saved context (Play!'s
/// STACKRES; the returned/initial $sp sits this far below the top).
constexpr u32 kStackReserve = 0x2A0u;
/// SetupThread with stack == -1: the stack ends 4 KB below the top of RAM (Play! notes the EE
/// kernel keeps that much for itself).
constexpr u32 kDefaultStackTop = recomp::rt::kRamSize - 0x1000u;
constexpr u32 kMemorySize = recomp::rt::kRamSize;  // 32 MB retail EE

/// GetOsdConfigParam default: ConfigParam bitfield {spdifMode 0, screenType 0 (4:3),
/// videoOutput 0 (RGB), japLanguage 1, ps1drvConfig 0, version 1, language 1 (English),
/// timezoneOffset 0 (GMT)}. version != 0 keeps libcglue off the "early Japanese" path that
/// forces a +540 minute timezone (ps2sdk osd_config.c).
constexpr u32 kDefaultOsdConfig = (1u << 4) | (1u << 13) | (1u << 16);

// ------------------------------------------------------------------------- state
struct GuestRegs {
    u128 gpr[32];
    u128 hi, lo;
    u32 pc, sa;
    u32 fpr[32];
    u32 fcr31, acc;
};

void save_regs(const Ctx* ctx, GuestRegs& r) {
    for (int i = 0; i < 32; ++i) r.gpr[i] = ctx->gpr[i];
    r.hi = ctx->hi;
    r.lo = ctx->lo;
    r.pc = ctx->pc;
    r.sa = ctx->sa;
    for (int i = 0; i < 32; ++i) r.fpr[i] = ctx->fpr[i];
    r.fcr31 = ctx->fcr31;
    r.acc = ctx->acc;
}

void load_regs(Ctx* ctx, const GuestRegs& r) {
    for (int i = 0; i < 32; ++i) ctx->gpr[i] = r.gpr[i];
    ctx->gpr[0].d[0] = ctx->gpr[0].d[1] = 0;
    ctx->hi = r.hi;
    ctx->lo = r.lo;
    ctx->pc = r.pc;
    ctx->sa = r.sa;
    for (int i = 0; i < 32; ++i) ctx->fpr[i] = r.fpr[i];
    ctx->fcr31 = r.fcr31;
    ctx->acc = r.acc;
}

struct Thread {
    bool used = false;
    u32 status = 0;
    u32 func = 0, stack = 0, stack_size = 0, gp = 0, attr = 0, option = 0;
    int init_priority = 0;
    int priority = 0;
    u32 wait_type = kWaitNone;
    u32 wait_id = 0;
    u32 wakeup_count = 0;
    u64 seq = 0;  // FIFO position inside a priority (smaller runs first)
    GuestRegs regs{};
};

struct Sema {
    bool used = false;
    s32 count = 0, max_count = 0, init_count = 0;
    u32 attr = 0, option = 0;
    std::deque<int> waiters;
};

struct Handler {
    int id = 0;
    u32 func = 0, arg = 0, gp = 0;
};

enum class IrqKind { Dmac, Intc };

struct IrqFrame {
    bool active = false;
    bool from_idle = false;  // no thread was running; nothing to restore
    GuestRegs saved{};
    u32 saved_status = 0;
    int line = 0;
    std::vector<Handler> chain;
    std::size_t next = 0;
};

struct Kernel {
    std::vector<Thread> threads = std::vector<Thread>(kMaxThreads);
    std::vector<Sema> semas = std::vector<Sema>(kMaxSemas);
    int current = 0;  // running (or, when idle, last running) thread; 0 before SetupThread
    u64 seq = 0;
    u32 root = 0;  // SetupThread's 5th argument: where a thread function returns to
    u32 heap_end = 0;
    u32 osd_config = kDefaultOsdConfig;
    u8 osd_config2[64] = {};
    std::vector<Handler> dmac[kLines];
    std::vector<Handler> intc[kLines];
    u32 intc_mask = 0;
    int next_handler_id = 1;
    std::vector<std::pair<u32, u32>> syscall_vectors;  // SetSyscall(num, addr) record
    IrqFrame irq;
    u64 handlers_run = 0;
    std::set<s32> logged;
};

Kernel& K() {
    static Kernel k;
    return k;
}

// ----------------------------------------------------------------------- helpers
u32 arg(const Ctx* ctx, int i) { return ctx->gpr[4 + i].w[0]; }  // $a0..$a3, $t0 (i = 4)
void ret(Ctx* ctx, s32 v) { ctx->gpr[2].d[0] = static_cast<u64>(static_cast<s64>(v)); }
void ret_u(Ctx* ctx, u32 v) { ret(ctx, static_cast<s32>(v)); }

const char* name_of(s32 num) {
    const char* n = ee_syscall_name(static_cast<u32>(num < 0 ? -num : num), num < 0);
    return n ? n : "?";
}

/// One stderr line per syscall number for the calls whose HLE is a documented stub.
void note_stub(s32 num, const char* what) {
    if (!K().logged.insert(num).second) return;
    std::fprintf(stderr, "kernel: %s (%d) HLE: %s\n", name_of(num), num, what);
}

void fault(Ctx* ctx, const char* what) {
    std::fprintf(stderr, "kernel: fault: %s\n", what);
    ctx->exit_code = kExitKernelFault;
    ctx->exited = true;
}

Thread* thread_at(int id) {
    if (id <= 0 || id >= kMaxThreads) return nullptr;
    Thread& t = K().threads[id];
    return t.used ? &t : nullptr;
}

/// TH_SELF (0) means the calling thread.
int resolve_tid(u32 raw) { return raw == 0 ? K().current : static_cast<int>(static_cast<s32>(raw)); }

Sema* sema_at(u32 raw) {
    const s32 id = static_cast<s32>(raw);
    if (id <= 0 || id >= kMaxSemas) return nullptr;
    Sema& s = K().semas[id];
    return s.used ? &s : nullptr;
}

void make_ready(Thread& t) {
    t.status = kThsReady;
    t.wait_type = kWaitNone;
    t.wait_id = 0;
    t.seq = ++K().seq;
}

/// Highest priority (lowest number) ready thread, FIFO inside a priority. 0 if none.
int pick_ready() {
    Kernel& k = K();
    int best = 0;
    for (int id = 1; id < kMaxThreads; ++id) {
        const Thread& t = k.threads[id];
        if (!t.used || t.status != kThsReady) continue;
        if (best == 0 || t.priority < k.threads[best].priority ||
            (t.priority == k.threads[best].priority && t.seq < k.threads[best].seq))
            best = id;
    }
    return best;
}

bool running(const Kernel& k) {
    return k.current > 0 && k.threads[k.current].used && k.threads[k.current].status == kThsRun;
}

void switch_to(Ctx* ctx, int id) {
    Kernel& k = K();
    Thread& t = k.threads[id];
    t.status = kThsRun;
    k.current = id;
    load_regs(ctx, t.regs);
}

/// The running thread stops running (blocks, sleeps, exits): its registers as they are now
/// (return value and resume pc already set) become its saved context.
void park_current(Ctx* ctx, u32 status) {
    Kernel& k = K();
    Thread& t = k.threads[k.current];
    save_regs(ctx, t.regs);
    t.status = status;
}

// ---------------------------------------------------------------------- interrupts
/// A DMAC line that is pending, unmasked and has at least one handler. Pending lines with no
/// handler are acknowledged and dropped (the real dispatcher has nothing to call either).
int deliverable_line() {
    Kernel& k = K();
    u32 pending = sif::dmac_pending();
    for (int c = 0; c < kLines && pending; ++c) {
        if (!(pending & (1u << c))) continue;
        if (!k.dmac[c].empty()) return c;
        sif::dmac_ack(c);
        pending &= ~(1u << c);
    }
    return -1;
}

void write_trampoline(Ctx* ctx) {
    // addiu $v1, $zero, kHleHandlerReturn ; syscall
    mem_write32(ctx, kKernelTrampolineAddr, 0x24030000u | (static_cast<u32>(kHleHandlerReturn) & 0xFFFFu));
    mem_write32(ctx, kKernelTrampolineAddr + 4, 0x0000000Cu);
}

void run_next_handler(Ctx* ctx) {
    Kernel& k = K();
    const Handler h = k.irq.chain[k.irq.next++];
    write_trampoline(ctx);
    ctx->gpr[4].d[0] = static_cast<u64>(k.irq.line);  // channel / cause
    ctx->gpr[5].d[0] = h.arg;                          // AddDmacHandler2 / AddIntcHandler2 arg
    ctx->gpr[6].d[0] = 0;                              // addr: the interrupted pc is not exposed
    ctx->gpr[28].d[0] = static_cast<u64>(static_cast<s64>(static_cast<s32>(h.gp)));
    ctx->gpr[29].d[0] = kKernelIrqStackTop;
    ctx->gpr[31].d[0] = kKernelTrampolineAddr;
    ctx->pc = h.func;
    ctx->cop0_status &= ~kStatusEie;  // handlers start with interrupts disabled (they EI())
    ++k.handlers_run;
}

void enter_irq(Ctx* ctx, int line, bool from_idle) {
    Kernel& k = K();
    sif::dmac_ack(line);  // acknowledged before the handlers run, so a re-raise is kept
    k.irq = IrqFrame{};
    k.irq.active = true;
    k.irq.from_idle = from_idle;
    k.irq.line = line;
    k.irq.chain = k.dmac[line];
    if (!from_idle) {
        save_regs(ctx, k.irq.saved);
        k.irq.saved_status = ctx->cop0_status;
    } else {
        k.irq.saved_status = ctx->cop0_status | kStatusEie;
    }
    run_next_handler(ctx);
}

/// Nothing can run and no interrupt is pending. If every thread has ended (dormant or
/// deleted), the program is over: ps2sdk's 2015-era crt0 ends main's thread with ExitThread and
/// the boot thread with ExitDeleteThread without ever calling Exit, and the real kernel then
/// idles forever. That is a normal end (exit 0). If a thread still waits (semaphore, sleep,
/// suspend), nothing can ever wake it: a guest deadlock (exit 249).
void deadlock(Ctx* ctx) {
    Kernel& k = K();
    bool waiting = false;
    for (int id = 1; id < kMaxThreads; ++id) {
        const Thread& t = k.threads[id];
        if (t.used && t.status != kThsDormant) waiting = true;
    }
    if (!waiting) {
        std::fprintf(stderr, "kernel: every guest thread has exited; stopping with exit code 0\n");
        ctx->exit_code = 0;
        ctx->exited = true;
        return;
    }
    std::fprintf(stderr, "kernel: deadlock: no runnable thread and no pending interrupt\n");
    for (int id = 1; id < kMaxThreads; ++id) {
        const Thread& t = k.threads[id];
        if (!t.used) continue;
        if (t.wait_type == kWaitSema) {
            const Sema& s = k.semas[t.wait_id];
            std::fprintf(stderr, "kernel:   thread %d (priority %d) waits on semaphore %u (count %d)\n", id,
                         t.priority, t.wait_id, s.count);
        } else {
            std::fprintf(stderr, "kernel:   thread %d (priority %d) status 0x%x wait %u\n", id, t.priority,
                         t.status, t.wait_type);
        }
    }
    ctx->exit_code = kExitDeadlock;
    ctx->exited = true;
}

/// Decides what runs next after a syscall (never inside an interrupt handler): a pending
/// interrupt if the running thread has them enabled (or nothing runs), else the best ready
/// thread if it outranks the running one, else the running thread continues.
void schedule(Ctx* ctx) {
    Kernel& k = K();
    if (k.irq.active || ctx->exited) return;
    if (k.current == 0) return;  // before SetupThread there is no thread table to schedule
    const bool run = running(k);
    const int line = deliverable_line();
    if (line >= 0 && (!run || (ctx->cop0_status & kStatusEie))) {
        enter_irq(ctx, line, !run);
        return;
    }
    const int best = pick_ready();
    if (run) {
        Thread& cur = k.threads[k.current];
        if (best && k.threads[best].priority < cur.priority) {
            save_regs(ctx, cur.regs);
            cur.status = kThsReady;  // preempted: keeps its place at the head of its priority
            switch_to(ctx, best);
        }
        return;
    }
    if (best) {
        switch_to(ctx, best);
        return;
    }
    deadlock(ctx);
}

void handler_return(Ctx* ctx) {
    Kernel& k = K();
    if (!k.irq.active) {
        fault(ctx, "interrupt-handler return trampoline reached outside a handler");
        return;
    }
    if (k.irq.next < k.irq.chain.size()) {
        run_next_handler(ctx);
        return;
    }
    const bool from_idle = k.irq.from_idle;
    const GuestRegs saved = k.irq.saved;
    const u32 status = k.irq.saved_status;
    k.irq = IrqFrame{};
    if (!from_idle) load_regs(ctx, saved);
    ctx->cop0_status = status;
    // schedule() runs next (kernel_syscall): wakeups done by the handler take effect now.
}

// ------------------------------------------------------------------------ threads
void sys_setup_thread(Ctx* ctx) {
    Kernel& k = K();
    const u32 gp = arg(ctx, 0), stack = arg(ctx, 1), stack_size = arg(ctx, 2), args = arg(ctx, 3);
    k.root = arg(ctx, 4);
    const u32 top = stack == 0xFFFFFFFFu ? kDefaultStackTop : stack + stack_size;
    // No command line: argc = 0, argv[0] = NULL (crt0 then keeps its own empty args).
    if (args != 0) {
        mem_write32(ctx, args, 0);
        mem_write32(ctx, args + 4, 0);
    }
    const int id = k.current > 0 ? k.current : 1;  // re-used by a second SetupThread
    Thread& t = k.threads[id];
    t = Thread{};
    t.used = true;
    t.status = kThsRun;
    t.func = ctx->pc - 4;
    t.stack = top - stack_size;
    t.stack_size = stack_size;
    t.gp = gp;
    t.init_priority = t.priority = 0;  // the main thread starts at priority 0 (Play!)
    t.seq = ++k.seq;
    k.current = id;
    ctx->cop0_status |= kStatusIe | kStatusEie;  // user threads run with interrupts enabled
    ret_u(ctx, top - kStackReserve);
}

void sys_create_thread(Ctx* ctx) {
    Kernel& k = K();
    const u32 p = arg(ctx, 0);
    const s32 prio = static_cast<s32>(mem_read32(ctx, p + 0x14));
    if (prio < 0 || prio > kMaxPriority) return ret(ctx, -1);
    int id = 0;
    for (int i = 1; i < kMaxThreads; ++i)
        if (!k.threads[i].used) {
            id = i;
            break;
        }
    if (id == 0) return ret(ctx, -1);
    Thread& t = k.threads[id];
    t = Thread{};
    t.used = true;
    t.status = kThsDormant;
    t.func = mem_read32(ctx, p + 0x04);
    t.stack = mem_read32(ctx, p + 0x08);
    t.stack_size = mem_read32(ctx, p + 0x0C);
    t.gp = mem_read32(ctx, p + 0x10);
    t.init_priority = t.priority = prio;
    t.attr = mem_read32(ctx, p + 0x1C);
    t.option = mem_read32(ctx, p + 0x20);
    ret(ctx, id);
}

void sys_start_thread(Ctx* ctx) {
    const int id = static_cast<int>(static_cast<s32>(arg(ctx, 0)));
    Thread* t = thread_at(id);
    if (!t || t->status != kThsDormant) return ret(ctx, -1);
    t->regs = GuestRegs{};
    t->regs.pc = t->func;
    t->regs.gpr[4].d[0] = arg(ctx, 1);
    t->regs.gpr[28].d[0] = static_cast<u64>(static_cast<s64>(static_cast<s32>(t->gp)));
    t->regs.gpr[29].d[0] = t->stack + t->stack_size - kStackReserve;
    t->regs.gpr[31].d[0] = K().root;
    t->priority = t->init_priority;
    make_ready(*t);
    ret(ctx, id);
}

void remove_from_waits(int id) {
    for (Sema& s : K().semas) {
        for (auto it = s.waiters.begin(); it != s.waiters.end();) {
            if (*it == id)
                it = s.waiters.erase(it);
            else
                ++it;
        }
    }
}

void sys_exit_thread(Ctx* ctx, bool del) {
    Kernel& k = K();
    if (!running(k)) return fault(ctx, "ExitThread without a running thread");
    Thread& t = k.threads[k.current];
    park_current(ctx, kThsDormant);
    t.priority = t.init_priority;
    if (del) t.used = false;
}

void sys_change_priority(Ctx* ctx) {
    const int id = resolve_tid(arg(ctx, 0));
    const s32 prio = static_cast<s32>(arg(ctx, 1));
    Thread* t = thread_at(id);
    if (!t || prio < 0 || prio > kMaxPriority) return ret(ctx, -1);
    const int old = t->priority;
    t->priority = prio;
    if (t->status == kThsReady) t->seq = ++K().seq;  // goes to the end of its new priority
    ret(ctx, old);
}

void sys_rotate(Ctx* ctx) {
    Kernel& k = K();
    const s32 prio = static_cast<s32>(arg(ctx, 0));
    if (prio < 0 || prio > kMaxPriority) return ret(ctx, -1);
    ret(ctx, prio);
    if (running(k) && k.threads[k.current].priority == prio && !k.irq.active) {
        // The caller yields to the next thread of its own priority (if any).
        Thread& cur = k.threads[k.current];
        park_current(ctx, kThsReady);
        cur.seq = ++k.seq;
        k.current = pick_ready();  // never 0: the caller itself is ready
        switch_to(ctx, k.current);
        return;
    }
    int first = 0;
    for (int id = 1; id < kMaxThreads; ++id) {
        const Thread& t = k.threads[id];
        if (t.used && t.status == kThsReady && t.priority == prio && (first == 0 || t.seq < k.threads[first].seq))
            first = id;
    }
    if (first) k.threads[first].seq = ++k.seq;
}

void sys_refer_thread(Ctx* ctx) {
    const int id = resolve_tid(arg(ctx, 0));
    const u32 p = arg(ctx, 1);
    const Thread* t = thread_at(id);
    if (!t) return ret(ctx, -1);
    if (p) {
        const u32 words[12] = {t->status,
                               t->func,
                               t->stack,
                               t->stack_size,
                               t->gp,
                               static_cast<u32>(t->init_priority),
                               static_cast<u32>(t->priority),
                               t->attr,
                               t->option,
                               t->wait_type,
                               t->wait_id,
                               t->wakeup_count};
        for (u32 i = 0; i < 12; ++i) mem_write32(ctx, p + i * 4, words[i]);
    }
    ret_u(ctx, t->status);
}

void sys_sleep(Ctx* ctx) {
    Kernel& k = K();
    if (!running(k)) return fault(ctx, "SleepThread without a running thread");
    Thread& t = k.threads[k.current];
    ret(ctx, k.current);
    if (t.wakeup_count > 0) {
        --t.wakeup_count;
        return;
    }
    t.wait_type = kWaitSleep;
    park_current(ctx, kThsWait);
}

void sys_wakeup(Ctx* ctx) {
    const int id = static_cast<int>(static_cast<s32>(arg(ctx, 0)));
    Thread* t = thread_at(id);
    if (!t || id == K().current) return ret(ctx, -1);
    if ((t->status & kThsWait) && t->wait_type == kWaitSleep) {
        if (t->status & kThsSuspend) {
            t->status = kThsSuspend;
            t->wait_type = kWaitNone;
        } else {
            make_ready(*t);
        }
    } else {
        ++t->wakeup_count;
    }
    ret(ctx, id);
}

void sys_release_wait(Ctx* ctx) {
    const int id = static_cast<int>(static_cast<s32>(arg(ctx, 0)));
    Thread* t = thread_at(id);
    if (!t || !(t->status & kThsWait)) return ret(ctx, -1);
    remove_from_waits(id);
    t->regs.gpr[2].d[0] = static_cast<u64>(-1);  // the released wait returns an error
    if (t->status & kThsSuspend) {
        t->status = kThsSuspend;
        t->wait_type = kWaitNone;
    } else {
        make_ready(*t);
    }
    ret(ctx, id);
}

void sys_suspend(Ctx* ctx) {
    const int id = static_cast<int>(static_cast<s32>(arg(ctx, 0)));
    Thread* t = thread_at(id);
    if (!t || id == K().current || t->status == kThsDormant) return ret(ctx, -1);
    t->status = (t->status & kThsWait) ? (kThsWait | kThsSuspend) : kThsSuspend;
    ret(ctx, id);
}

void sys_resume(Ctx* ctx) {
    const int id = static_cast<int>(static_cast<s32>(arg(ctx, 0)));
    Thread* t = thread_at(id);
    if (!t || !(t->status & kThsSuspend)) return ret(ctx, -1);
    if (t->status & kThsWait)
        t->status = kThsWait;
    else
        make_ready(*t);
    ret(ctx, id);
}

void sys_terminate(Ctx* ctx) {
    const int id = static_cast<int>(static_cast<s32>(arg(ctx, 0)));
    Thread* t = thread_at(id);
    if (!t || id == K().current || t->status == kThsDormant) return ret(ctx, -1);
    remove_from_waits(id);
    t->status = kThsDormant;
    t->wait_type = kWaitNone;
    t->priority = t->init_priority;
    ret(ctx, id);
}

void sys_delete_thread(Ctx* ctx) {
    const int id = static_cast<int>(static_cast<s32>(arg(ctx, 0)));
    Thread* t = thread_at(id);
    if (!t || id == K().current || t->status != kThsDormant) return ret(ctx, -1);
    t->used = false;
    ret(ctx, id);
}

// --------------------------------------------------------------------- semaphores
void sys_create_sema(Ctx* ctx) {
    Kernel& k = K();
    const u32 p = arg(ctx, 0);
    int id = 0;
    for (int i = 1; i < kMaxSemas; ++i)
        if (!k.semas[i].used) {
            id = i;
            break;
        }
    if (id == 0) return ret(ctx, -1);
    Sema& s = k.semas[id];
    s = Sema{};
    s.used = true;
    s.max_count = static_cast<s32>(mem_read32(ctx, p + 4));
    s.init_count = static_cast<s32>(mem_read32(ctx, p + 8));
    s.count = s.init_count;
    s.attr = mem_read32(ctx, p + 16);
    s.option = mem_read32(ctx, p + 20);
    ret(ctx, id);
}

void sys_delete_sema(Ctx* ctx) {
    Kernel& k = K();
    Sema* s = sema_at(arg(ctx, 0));
    if (!s) return ret(ctx, -1);
    for (const int id : s->waiters) {  // waiters are released with an error
        Thread& t = k.threads[id];
        t.regs.gpr[2].d[0] = static_cast<u64>(-1);
        if (t.status & kThsSuspend) {
            t.status = kThsSuspend;
            t.wait_type = kWaitNone;
        } else {
            make_ready(t);
        }
    }
    *s = Sema{};
    ret_u(ctx, arg(ctx, 0));
}

void sys_signal_sema(Ctx* ctx) {
    Kernel& k = K();
    Sema* s = sema_at(arg(ctx, 0));
    if (!s) return ret(ctx, -1);
    ret_u(ctx, arg(ctx, 0));
    if (!s->waiters.empty()) {
        const int id = s->waiters.front();
        s->waiters.pop_front();
        Thread& t = k.threads[id];  // its saved $v0 already holds the semaphore id
        if (t.status & kThsSuspend) {
            t.status = kThsSuspend;
            t.wait_type = kWaitNone;
        } else {
            make_ready(t);
        }
        return;
    }
    ++s->count;  // no max_count check (Play! does not model one either)
}

void sys_wait_sema(Ctx* ctx) {
    Kernel& k = K();
    const u32 sid = arg(ctx, 0);
    Sema* s = sema_at(sid);
    if (!s) return ret(ctx, -1);
    ret_u(ctx, sid);
    if (s->count > 0) {
        --s->count;
        return;
    }
    if (k.irq.active) return fault(ctx, "WaitSema would block inside an interrupt handler");
    if (!running(k)) return fault(ctx, "WaitSema without a running thread");
    Thread& t = k.threads[k.current];
    t.wait_type = kWaitSema;
    t.wait_id = sid;
    s->waiters.push_back(k.current);
    park_current(ctx, kThsWait);
}

void sys_poll_sema(Ctx* ctx) {
    Sema* s = sema_at(arg(ctx, 0));
    if (!s || s->count <= 0) return ret(ctx, -1);
    --s->count;
    ret_u(ctx, arg(ctx, 0));
}

void sys_refer_sema(Ctx* ctx) {
    Sema* s = sema_at(arg(ctx, 0));
    const u32 p = arg(ctx, 1);
    if (!s) return ret(ctx, -1);
    if (p) {
        mem_write32(ctx, p + 0, static_cast<u32>(s->count));
        mem_write32(ctx, p + 4, static_cast<u32>(s->max_count));
        mem_write32(ctx, p + 8, static_cast<u32>(s->init_count));
        mem_write32(ctx, p + 12, static_cast<u32>(s->waiters.size()));
        mem_write32(ctx, p + 16, s->attr);
        mem_write32(ctx, p + 20, s->option);
    }
    ret_u(ctx, arg(ctx, 0));
}

// ---------------------------------------------------------------------- handlers
void sys_add_handler(Ctx* ctx, std::vector<Handler>* table, bool dmac) {
    Kernel& k = K();
    const u32 line = arg(ctx, 0);
    if (line >= static_cast<u32>(kLines)) return ret(ctx, -1);
    Handler h;
    h.id = k.next_handler_id++;
    h.func = arg(ctx, 1);
    h.arg = arg(ctx, 3);
    h.gp = ctx->gpr[28].w[0];
    // `next` (a2) orders several handlers on one line; appended in call order here.
    table[line].push_back(h);
    (void)dmac;
    ret(ctx, h.id);
}

void sys_remove_handler(Ctx* ctx, std::vector<Handler>* table) {
    const u32 line = arg(ctx, 0);
    const s32 id = static_cast<s32>(arg(ctx, 1));
    if (line >= static_cast<u32>(kLines)) return ret(ctx, -1);
    std::vector<Handler>& v = table[line];
    for (auto it = v.begin(); it != v.end(); ++it) {
        if (it->id == id) {
            v.erase(it);
            return ret(ctx, 0);
        }
    }
    ret(ctx, -1);
}

// ------------------------------------------------------------------- misc helpers
void guest_copy(Ctx* ctx, u32 dest, u32 src, u32 size) {
    for (u32 i = 0; i < size; ++i) mem_write8(ctx, dest + i, mem_read8(ctx, src + i));
}

u32 syscall_vector(u32 num) {
    for (const auto& [n, a] : K().syscall_vectors)
        if (n == num) return a;
    return 0;
}

// ---------------------------------------------------------------------- dispatch
/// Executes syscall `num`. Returns false for numbers the HLE does not model (ctx untouched).
bool dispatch(Ctx* ctx, s32 num) {
    Kernel& k = K();
    switch (num) {
    // ------------------------------------------------------------ exit / kernel patches
    case 0x04:  // KExit (ps2sdk Exit)
        ctx->exit_code = static_cast<int>(static_cast<s32>(arg(ctx, 0)));
        ctx->exited = true;
        mmio_flush(ctx);
        return true;
    case 0x74:  // SetSyscall(num, addr)
        note_stub(num, "records the vector; the HLE keeps serving its own implementation");
        k.syscall_vectors.push_back({arg(ctx, 0), arg(ctx, 1)});
        ret(ctx, 0);
        return true;
    case 0x5A:  // Copy(dest, src, size): kernel-mode memcpy (ps2sdk copies its kernel patches)
        guest_copy(ctx, arg(ctx, 0), arg(ctx, 1), arg(ctx, 2));
        ret(ctx, 0);
        return true;
    case 0x5B:  // GetEntryAddress(num)
        note_stub(num, "returns the SetSyscall-recorded vector, else 0 (no BIOS syscall table)");
        ret_u(ctx, syscall_vector(arg(ctx, 0)));
        return true;
    case 0x82:  // _InitTLB
        note_stub(num, "no-op, returns 0 (no TLB model: RAM is identity-mapped)");
        ret(ctx, 0);
        return true;
    case 0x56:  // _SetTLBEntry
        note_stub(num, "no-op, returns 0 (no TLB model: RAM is identity-mapped)");
        ret(ctx, 0);
        return true;
    case 0x64:   // FlushCache
    case -0x68:  // iFlushCache
        ret(ctx, 0);  // no cache model
        return true;
    case 0x7F:  // GetMemorySize
        ret_u(ctx, kMemorySize);
        return true;
    case 0x63:   // GetCop0(reg)
    case -0x67:  // iGetCop0
        switch (arg(ctx, 0)) {
        case 9:
            ret_u(ctx, ps2::ops::cop0_count(ctx, ctx->cycles));  // Count ticks (M1.6)
            break;
        case 12:
            ret_u(ctx, ctx->cop0_status);
            break;
        case 13:
            ret_u(ctx, ctx->cop0_cause);
            break;
        case 14:
            ret_u(ctx, ctx->cop0_epc);
            break;
        default:
            ret(ctx, 0);
            break;
        }
        return true;

    // --------------------------------------------------------------------- OSD config
    case 0x4B:  // GetOsdConfigParam(ConfigParam *)
        mem_write32(ctx, arg(ctx, 0), k.osd_config);
        ret(ctx, 0);
        return true;
    case 0x4A:  // SetOsdConfigParam(ConfigParam *)
        k.osd_config = mem_read32(ctx, arg(ctx, 0));
        ret(ctx, 0);
        return true;
    case 0x6F:    // GetOsdConfigParam2(void *buf, int size, int offset)
    case 0x6E: {  // SetOsdConfigParam2(void *buf, int size, int offset)
        const u32 p = arg(ctx, 0), size = arg(ctx, 1), off = arg(ctx, 2);
        for (u32 i = 0; i < size && off + i < sizeof k.osd_config2; ++i) {
            if (num == 0x6F)
                mem_write8(ctx, p + i, k.osd_config2[off + i]);
            else
                k.osd_config2[off + i] = mem_read8(ctx, p + i);
        }
        ret(ctx, 0);
        return true;
    }

    // ------------------------------------------------------------------ heap / threads
    case 0x3C:
        sys_setup_thread(ctx);
        return true;
    case 0x3D: {  // SetupHeap(base, size)
        const u32 base = arg(ctx, 0), size = arg(ctx, 1);
        const Thread* t = thread_at(k.current);
        k.heap_end = size == 0xFFFFFFFFu ? (t ? t->stack : kDefaultStackTop) : base + size;
        ret_u(ctx, k.heap_end);
        return true;
    }
    case 0x3E:  // EndOfHeap
        ret_u(ctx, k.heap_end);
        return true;
    case 0x20:
        sys_create_thread(ctx);
        return true;
    case 0x21:
        sys_delete_thread(ctx);
        return true;
    case 0x22:
        sys_start_thread(ctx);
        return true;
    case 0x23:
        sys_exit_thread(ctx, false);
        return true;
    case 0x24:
        sys_exit_thread(ctx, true);
        return true;
    case 0x25:   // TerminateThread
    case -0x26:  // iTerminateThread
        sys_terminate(ctx);
        return true;
    case 0x29:   // ChangeThreadPriority
    case -0x2A:  // iChangeThreadPriority
        sys_change_priority(ctx);
        return true;
    case 0x2B:   // RotateThreadReadyQueue
    case -0x2C:  // iRotateThreadReadyQueue
        sys_rotate(ctx);
        return true;
    case 0x2D:   // ReleaseWaitThread
    case -0x2E:  // iReleaseWaitThread
        sys_release_wait(ctx);
        return true;
    case 0x2F:   // GetThreadId
    case -0x2F:  // _iGetThreadId
        ret(ctx, k.current);
        return true;
    case 0x30:   // ReferThreadStatus
    case -0x31:  // iReferThreadStatus
        sys_refer_thread(ctx);
        return true;
    case 0x32:
        sys_sleep(ctx);
        return true;
    case 0x33:   // WakeupThread
    case -0x34:  // _iWakeupThread
        sys_wakeup(ctx);
        return true;
    case 0x35:    // CancelWakeupThread
    case -0x36: {  // iCancelWakeupThread
        Thread* t = thread_at(resolve_tid(arg(ctx, 0)));
        if (!t) {
            ret(ctx, -1);
            return true;
        }
        ret_u(ctx, t->wakeup_count);
        t->wakeup_count = 0;
        return true;
    }
    case 0x37:   // SuspendThread
    case -0x38:  // _iSuspendThread
        sys_suspend(ctx);
        return true;
    case 0x39:   // ResumeThread
    case -0x3A:  // iResumeThread
        sys_resume(ctx);
        return true;

    // -------------------------------------------------------------------- semaphores
    case 0x40:
        sys_create_sema(ctx);
        return true;
    case 0x41:   // DeleteSema
    case -0x49:  // iDeleteSema
        sys_delete_sema(ctx);
        return true;
    case 0x42:   // SignalSema
    case -0x43:  // iSignalSema
        sys_signal_sema(ctx);
        return true;
    case 0x44:
        sys_wait_sema(ctx);
        return true;
    case 0x45:   // PollSema
    case -0x46:  // iPollSema
        sys_poll_sema(ctx);
        return true;
    case 0x47:   // ReferSemaStatus
    case -0x48:  // iReferSemaStatus
        sys_refer_sema(ctx);
        return true;

    // ------------------------------------------------------------ interrupt handlers
    case 0x10:  // AddIntcHandler(cause, func, next, arg)
        note_stub(num, "recorded; no INTC interrupt is raised at M1");
        sys_add_handler(ctx, k.intc, false);
        return true;
    case 0x11:  // RemoveIntcHandler(cause, id)
        sys_remove_handler(ctx, k.intc);
        return true;
    case 0x12:  // AddDmacHandler(channel, func, next, arg)
        sys_add_handler(ctx, k.dmac, true);
        return true;
    case 0x13:  // RemoveDmacHandler(channel, id)
        sys_remove_handler(ctx, k.dmac);
        return true;
    case 0x14:    // _EnableIntc
    case -0x1A:   // _iEnableIntc
    case 0x15:    // _DisableIntc
    case -0x1B: {  // _iDisableIntc
        const u32 line = arg(ctx, 0);
        if (line >= static_cast<u32>(kLines)) {
            ret(ctx, 0);
            return true;
        }
        const bool enable = num == 0x14 || num == -0x1A;
        const bool was = (k.intc_mask >> line) & 1u;
        if (enable)
            k.intc_mask |= 1u << line;
        else
            k.intc_mask &= ~(1u << line);
        ret(ctx, was != enable ? 1 : 0);
        return true;
    }
    case 0x16:    // _EnableDmac
    case -0x1C:   // _iEnableDmac
    case 0x17:    // _DisableDmac
    case -0x1D: {  // _iDisableDmac
        const u32 line = arg(ctx, 0);
        if (line >= static_cast<u32>(kLines)) {
            ret(ctx, 0);
            return true;
        }
        const bool enable = num == 0x16 || num == -0x1C;
        const bool was = sif::dmac_set_mask(static_cast<int>(line), enable);
        ret(ctx, was != enable ? 1 : 0);
        return true;
    }
    case kHleHandlerReturn:
        handler_return(ctx);
        return true;

    // --------------------------------------------------------------------------- SIF
    case 0x77:   // SifSetDma(transfers, count)
    case -0x77:  // iSifSetDma
        ret_u(ctx, sif::set_dma(ctx, arg(ctx, 0), static_cast<s32>(arg(ctx, 1))));
        return true;
    case 0x78:   // SifSetDChain
    case -0x78:  // iSifSetDChain
        sif::set_dchain(ctx);
        ret(ctx, 0);
        return true;
    case 0x76:   // SifDmaStat(id): every HLE transfer completes inside SifSetDma
    case -0x76:  // iSifDmaStat
        ret(ctx, -1);
        return true;
    case 0x79:  // SifSetReg(reg, value)
        sif::set_reg(arg(ctx, 0), arg(ctx, 1));
        ret(ctx, 0);
        return true;
    case 0x7A:  // SifGetReg(reg)
        ret_u(ctx, sif::get_reg(arg(ctx, 0)));
        return true;

    default:
        return false;
    }
}

}  // namespace

bool kernel_syscall(Ctx* ctx) {
    const u32 pc = ctx->pc;
    const s32 num = static_cast<s32>(ctx->gpr[3].w[0]);
    const u64 v0 = ctx->gpr[2].d[0];
    ctx->pc = pc + 4u;
    if (!dispatch(ctx, num)) {
        ctx->pc = pc;
        ctx->gpr[2].d[0] = v0;
        std::fprintf(stderr, "kernel: syscall %d (%s) is not modelled\n", num, name_of(num));
        return false;
    }
    schedule(ctx);
    return true;
}

void kernel_reset() {
    K() = Kernel{};
    sif::reset();
}

int kernel_current_thread() { return K().current; }

u32 kernel_thread_status(int id) {
    const Thread* t = thread_at(id);
    return t ? t->status : 0;
}

int kernel_thread_priority(int id) {
    const Thread* t = thread_at(id);
    return t ? t->priority : -1;
}

int kernel_sema_count(int id) {
    const Sema* s = sema_at(static_cast<u32>(id));
    return s ? s->count : -1;
}

u64 kernel_handlers_run() { return K().handlers_run; }

}  // namespace ps2
