// Stage 3 for the R5900. See lift.h for the rules and ir.h for the IR contract.
#include "lift/r5900/lift.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

namespace recomp::r5900 {
namespace {

using ir::IrBlock;
using ir::IrFunction;
using ir::IrInst;
using ir::Term;

constexpr u32 kPfX = 1u;

// printf into a std::string (no iostreams, no exceptions).
std::string fmt(const char* f, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, f);
    const int n = std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    if (n < 0) return {};
    return std::string(buf, static_cast<std::size_t>(n) < sizeof buf ? static_cast<std::size_t>(n) : sizeof buf - 1);
}

// The executable segment holding every byte of [entry, end), or nullptr.
const Segment* find_exec_segment(const Image& image, u32 entry, u32 end) {
    for (const Segment& s : image.segments) {
        if ((s.flags & kPfX) == 0) continue;
        if (entry < s.vaddr) continue;
        const u64 seg_end = u64(s.vaddr) + s.memsz;
        if (u64(end) > seg_end) continue;
        return &s;
    }
    return nullptr;
}

// Little-endian word at `pc`; bytes past filesz are the implicit zero bss tail.
u32 read_word(const Segment& s, u32 pc) {
    const u32 off = pc - s.vaddr;
    u32 w = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u64 at = u64(off) + i;
        const u32 b = at < s.bytes.size() ? s.bytes[static_cast<std::size_t>(at)] : 0u;
        w |= b << (8 * i);
    }
    return w;
}

// How one instruction ends a block. Plain = it does not.
enum class Kind : u8 {
    Plain,
    Branch,
    BranchLikely,
    Jump,
    Call,
    Return,
    JumpIndirect,
    CallIndirect,
    Syscall,
    Trap,
    Unimplemented,
    Invalid,
};

Kind classify(const Decoded& d) {
    if (d.op == Op::Invalid) return Kind::Invalid;
    switch (d.group) {
    case Group::Branch:
        return Kind::Branch;
    case Group::BranchLikely:
        return Kind::BranchLikely;
    case Group::Jump:
        return d.op == Op::JAL ? Kind::Call : Kind::Jump;
    case Group::JumpIndirect:
        if (d.op == Op::JALR) return Kind::CallIndirect;
        return d.rs == 31 ? Kind::Return : Kind::JumpIndirect;
    case Group::Syscall:
        return Kind::Syscall;
    case Group::Trap:
        return Kind::Trap;
    case Group::Cop2Macro:
        // VU0 macro mode (M1.7) is translated; only the micro-program starts hand over (M5).
        return (d.op == Op::VCALLMS || d.op == Op::VCALLMSR) ? Kind::Unimplemented : Kind::Plain;
    // Group::Mmi (M1.4) and Group::Cop1 (M1.5) are plain instructions: the emitter translates
    // them. BC1x/BC2x are Group::Branch / BranchLikely like every other conditional branch.
    case Group::Cop0:
        // ERET has no delay slot and returns to EPC: the interpreter owns it.
        return d.op == Op::ERET ? Kind::Unimplemented : Kind::Plain;
    case Group::Invalid:
        return Kind::Invalid;
    default:
        return Kind::Plain;
    }
}

// Fills term/target/fallthrough for a block ending in `k` at terminator pc `tpc`.
void set_term(IrBlock& b, Kind k, u32 tpc, const Decoded& d) {
    switch (k) {
    case Kind::Branch:
        b.term = Term::Branch;
        b.target = branch_target(tpc, d);
        b.fallthrough = tpc + 8;
        break;
    case Kind::BranchLikely:
        b.term = Term::BranchLikely;
        b.target = branch_target(tpc, d);
        b.fallthrough = tpc + 8;
        break;
    case Kind::Jump:
        b.term = Term::Jump;
        b.target = branch_target(tpc, d);
        b.fallthrough = 0;
        break;
    case Kind::Call:
        b.term = Term::Call;
        b.target = branch_target(tpc, d);
        b.fallthrough = tpc + 8;
        break;
    case Kind::Return:
        b.term = Term::Return;
        b.target = 0;
        b.fallthrough = 0;
        break;
    case Kind::JumpIndirect:
        b.term = Term::JumpIndirect;
        b.target = 0;
        b.fallthrough = 0;
        break;
    case Kind::CallIndirect:
        b.term = Term::CallIndirect;
        b.target = 0;
        b.fallthrough = tpc + 8;
        break;
    case Kind::Syscall:
        b.term = Term::Syscall;
        b.target = 0;
        b.fallthrough = tpc + 4;
        break;
    case Kind::Trap:
        b.term = Term::Trap;
        b.target = tpc + 4;
        b.fallthrough = tpc + 4;
        break;
    case Kind::Unimplemented:
        b.term = Term::Unimplemented;
        b.target = tpc;
        b.fallthrough = 0;
        break;
    case Kind::Invalid:
        b.term = Term::Invalid;
        b.target = tpc;
        b.fallthrough = 0;
        break;
    case Kind::Plain:
        b.term = Term::Fallthrough;
        b.target = 0;
        b.fallthrough = tpc + 4;
        break;
    }
}

IrFunction fail(IrFunction fn, std::string reason) {
    fn.liftable = false;
    fn.reason = std::move(reason);
    fn.blocks.clear();
    fn.cycle_estimate = 0;
    return fn;
}

// ---------------------------------------------------------------------------- text rendering

const char* term_name(Term t) {
    switch (t) {
    case Term::Fallthrough:
        return "Fallthrough";
    case Term::Branch:
        return "Branch";
    case Term::BranchLikely:
        return "BranchLikely";
    case Term::Jump:
        return "Jump";
    case Term::JumpIndirect:
        return "JumpIndirect";
    case Term::Call:
        return "Call";
    case Term::CallIndirect:
        return "CallIndirect";
    case Term::Return:
        return "Return";
    case Term::Syscall:
        return "Syscall";
    case Term::Trap:
        return "Trap";
    case Term::Unimplemented:
        return "Unimplemented";
    case Term::Invalid:
        return "Invalid";
    }
    return "?";
}

const char* const kGprNames[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",
                                   "t3",   "t4", "t5", "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5",
                                   "s6",   "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};

std::string gpr(u8 n) { return fmt("$%s", kGprNames[n & 31]); }
std::string fpr(u8 n) { return fmt("$f%u", unsigned(n)); }
std::string vf(u8 n) { return fmt("$vf%u", unsigned(n)); }
std::string vi(u8 n) { return fmt("$vi%u", unsigned(n)); }

std::string dest_mask(u8 dest) {
    std::string s = ".";
    if (dest & 8) s += 'x';
    if (dest & 4) s += 'y';
    if (dest & 2) s += 'z';
    if (dest & 1) s += 'w';
    return s.size() == 1 ? std::string() : s;
}

char comp_name(u8 c) { return "xyzw"[c & 3]; }

std::string operands(u32 pc, const Decoded& d) {
    switch (d.form) {
    case Form::None:
        return {};
    case Form::RdRsRt:
        return gpr(d.rd) + ", " + gpr(d.rs) + ", " + gpr(d.rt);
    case Form::RdRtRs:
        return gpr(d.rd) + ", " + gpr(d.rt) + ", " + gpr(d.rs);
    case Form::RdRtSa:
        return gpr(d.rd) + ", " + gpr(d.rt) + fmt(", %u", unsigned(d.sa));
    case Form::RdRs:
        return gpr(d.rd) + ", " + gpr(d.rs);
    case Form::RdRt:
        return gpr(d.rd) + ", " + gpr(d.rt);
    case Form::Rd:
        return gpr(d.rd);
    case Form::Rs:
        return gpr(d.rs);
    case Form::RsRt:
        return gpr(d.rs) + ", " + gpr(d.rt);
    case Form::RtRsImm:
        return gpr(d.rt) + ", " + gpr(d.rs) + fmt(", %d", int(d.imm));
    case Form::RtRsUImm:
        return gpr(d.rt) + ", " + gpr(d.rs) + fmt(", 0x%x", unsigned(d.imm) & 0xFFFFu);
    case Form::RtImm:
        return gpr(d.rt) + fmt(", 0x%x", unsigned(d.imm) & 0xFFFFu);
    case Form::RsRtOff:
        return gpr(d.rs) + ", " + gpr(d.rt) + fmt(", 0x%08x", unsigned(branch_target(pc, d)));
    case Form::RsOff:
        return gpr(d.rs) + fmt(", 0x%08x", unsigned(branch_target(pc, d)));
    case Form::Off:
        return fmt("0x%08x", unsigned(branch_target(pc, d)));
    case Form::Target26:
        return fmt("0x%08x", unsigned(branch_target(pc, d)));
    case Form::RtBaseOff:
        return gpr(d.rt) + fmt(", %d(", int(d.imm)) + gpr(d.rs) + ")";
    case Form::FtBaseOff:
        return fpr(d.ft) + fmt(", %d(", int(d.imm)) + gpr(d.rs) + ")";
    case Form::HintBaseOff:
        return fmt("0x%x, %d(", unsigned(d.rt), int(d.imm)) + gpr(d.rs) + ")";
    case Form::RsRtCode:
        return gpr(d.rs) + ", " + gpr(d.rt) + fmt(", 0x%x", unsigned(d.code));
    case Form::RsImm:
        return gpr(d.rs) + fmt(", %d", int(d.imm));
    case Form::Code20:
        return fmt("0x%x", unsigned(d.code));
    case Form::RtCop:
        return gpr(d.rt) + fmt(", $%u", unsigned(d.rd));
    case Form::RtFs:
        return gpr(d.rt) + ", " + fpr(d.fs);
    case Form::FdFsFt:
        return fpr(d.fd) + ", " + fpr(d.fs) + ", " + fpr(d.ft);
    case Form::FdFs:
        return fpr(d.fd) + ", " + fpr(d.fs);
    case Form::FdFt:
        return fpr(d.fd) + ", " + fpr(d.ft);
    case Form::FsFt:
        return fpr(d.fs) + ", " + fpr(d.ft);
    case Form::RtVf: {
        const bool ctl = d.op == Op::CFC2 || d.op == Op::CTC2;
        return gpr(d.rt) + ", " + (ctl ? vi(d.rd) : vf(d.rd)) + (d.interlock ? ".I" : "");
    }
    case Form::VFdFsFt:
        return vf(d.fd) + dest_mask(d.dest) + ", " + vf(d.fs) + ", " + vf(d.ft);
    case Form::VFdFsFtBc:
        return vf(d.fd) + dest_mask(d.dest) + ", " + vf(d.fs) + ", " + vf(d.ft) + "." + comp_name(d.bc);
    case Form::VFdFs:
        return vf(d.fd) + dest_mask(d.dest) + ", " + vf(d.fs);
    case Form::VFsFt:
        return "ACC" + dest_mask(d.dest) + ", " + vf(d.fs) + ", " + vf(d.ft);
    case Form::VFsFtBc:
        return "ACC" + dest_mask(d.dest) + ", " + vf(d.fs) + ", " + vf(d.ft) + "." + comp_name(d.bc);
    case Form::VFs:
        return "ACC" + dest_mask(d.dest) + ", " + vf(d.fs) + "." + comp_name(d.fsf);
    case Form::VFtFs:
        return vf(d.ft) + dest_mask(d.dest) + ", " + vf(d.fs);
    case Form::VFt:
        return vf(d.ft) + dest_mask(d.dest);
    case Form::VDivQ:
        return std::string("Q, ") + vf(d.fs) + "." + comp_name(d.fsf) + ", " + vf(d.ft) + "." + comp_name(d.ftf);
    case Form::VIdIsIt:
        return vi(d.sa) + ", " + vi(d.rd) + ", " + vi(d.rt);
    case Form::VItIsImm5:
        return vi(d.rt) + ", " + vi(d.rd) + fmt(", %d", int(d.imm));
    case Form::VFtIs:
        return vf(d.ft) + dest_mask(d.dest) + ", (" + vi(d.rd) + ")";
    case Form::VFsIt:
        return vf(d.fs) + dest_mask(d.dest) + ", (" + vi(d.rt) + ")";
    case Form::VItIs:
        return vi(d.rt) + ", (" + vi(d.rd) + ")";
    case Form::VItFs:
        return vi(d.rt) + ", " + vf(d.fs) + "." + comp_name(d.fsf);
    case Form::VImm15:
        return fmt("0x%x", unsigned(d.imm));
    case Form::Count:
        break;
    }
    return {};
}

}  // namespace

IrFunction lift(const Image& image, const ir::LiftInput& in, const ir::LiftOptions& /*opts*/) {
    IrFunction fn;
    fn.entry = in.entry;
    fn.end = in.end;
    fn.name = in.name;

    if (in.end <= in.entry) return fail(fn, fmt("empty function range 0x%08x..0x%08x", in.entry, in.end));
    if (((in.entry | in.end) & 3u) != 0) {
        return fail(fn, fmt("unaligned function range 0x%08x..0x%08x", in.entry, in.end));
    }
    const Segment* seg = find_exec_segment(image, in.entry, in.end);
    if (seg == nullptr) {
        return fail(fn, fmt("function 0x%08x..0x%08x is not inside an executable segment", in.entry, in.end));
    }

    const u32 count = (in.end - in.entry) / 4u;
    std::vector<Decoded> dec(count);
    for (u32 i = 0; i < count; ++i) dec[i] = decode(read_word(*seg, in.entry + i * 4u));
    auto at = [&](u32 pc) -> const Decoded& { return dec[(pc - in.entry) / 4u]; };

    // Block starts: entry, the inventory's blocks, every in-range static target. Splits after
    // terminators fall out of the walk below.
    std::vector<u32> starts;
    starts.push_back(in.entry);
    for (const u32 b : in.blocks) {
        if (b < in.entry || b >= in.end) return fail(fn, fmt("block 0x%08x lies outside the function", b));
        if ((b & 3u) != 0) return fail(fn, fmt("block 0x%08x is not word aligned", b));
        starts.push_back(b);
    }
    for (u32 i = 0; i < count; ++i) {
        const Decoded& d = dec[i];
        if (d.group != Group::Branch && d.group != Group::BranchLikely && d.group != Group::Jump) continue;
        const u32 t = branch_target(in.entry + i * 4u, d);
        if (t >= in.entry && t < in.end) starts.push_back(t);
    }
    std::sort(starts.begin(), starts.end());
    starts.erase(std::unique(starts.begin(), starts.end()), starts.end());

    std::size_t si = 0;
    u32 pc = in.entry;
    while (pc < in.end) {
        IrBlock b;
        b.start = pc;
        while (si < starts.size() && starts[si] <= pc) ++si;
        const u32 limit = si < starts.size() ? starts[si] : in.end;

        bool terminated = false;
        while (pc < limit && !terminated) {
            const Decoded& d = at(pc);
            const u32 tpc = pc;
            b.insts.push_back(IrInst{pc, d.word, d, false});
            pc += 4;
            Kind k = classify(d);
            if (k == Kind::Plain) continue;
            terminated = true;

            if (d.has_delay_slot) {
                if (pc >= in.end) {
                    return fail(fn, fmt("delay slot of 0x%08x at 0x%08x is beyond the function end", tpc, pc));
                }
                const Decoded& s = at(pc);
                if (is_control_flow(s.op) || s.has_delay_slot) {
                    return fail(fn, fmt("branch in delay slot at 0x%08x (slot of 0x%08x)", pc, tpc));
                }
                b.insts.push_back(IrInst{pc, s.word, s, true});
                b.has_delay_slot = true;
                pc += 4;
                // An untranslated instruction in the slot: the interpreter runs the pair from
                // the branch, so the block hands over at the branch pc.
                const Kind sk = classify(s);
                if (sk == Kind::Invalid) {
                    k = Kind::Invalid;
                } else if (sk != Kind::Plain) {
                    k = Kind::Unimplemented;
                }
            }
            set_term(b, k, tpc, d);
        }
        if (!terminated) {
            b.term = Term::Fallthrough;
            b.target = 0;
            b.fallthrough = pc;
        }
        b.end = pc;
        fn.blocks.push_back(std::move(b));
    }

    u32 cycles_total = 0;
    for (const IrBlock& b : fn.blocks) {
        for (const IrInst& i : b.insts) cycles_total += i.d.cycles;
    }
    fn.cycle_estimate = cycles_total;
    fn.liftable = true;
    return fn;
}

std::string ir_to_text(const IrFunction& fn) {
    std::string out;
    out += fmt("function %s entry=0x%08x end=0x%08x blocks=%u cycles=%u liftable=%s", fn.name.c_str(), fn.entry, fn.end,
               unsigned(fn.blocks.size()), fn.cycle_estimate, fn.liftable ? "yes" : "no");
    if (!fn.reason.empty()) out += " reason=" + fn.reason;
    out += '\n';
    for (const IrBlock& b : fn.blocks) {
        out += fmt("block 0x%08x..0x%08x term=%s target=0x%08x fallthrough=0x%08x delay_slot=%s\n", b.start, b.end,
                   term_name(b.term), b.target, b.fallthrough, b.has_delay_slot ? "yes" : "no");
        for (const IrInst& i : b.insts) {
            std::string line = fmt("  0x%08x: %08x  ", i.pc, i.word);
            if (is_nop(i.word)) {
                line += "nop";
            } else {
                line += mnemonic(i.d.op);
                const std::string ops = operands(i.pc, i.d);
                if (!ops.empty()) line += " " + ops;
            }
            if (i.in_delay_slot) line += "  ; delay slot";
            out += line + '\n';
        }
    }
    return out;
}

}  // namespace recomp::r5900
