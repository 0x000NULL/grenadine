// Case generator: valid R5900 encodings drawn from the decode table, structured so every case
// terminates (forward branches only, bounded loops, one terminator) and is liftable (no branch in
// a delay slot, no control flow outside the case). See fuzz.h and DECISIONS.md #17.
#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "fuzz.h"
#include "lift/r5900/decode.h"
#include "ps2/r5900_ops.h"

namespace recomp::fuzz {

using r5900::decode;
using r5900::Decoded;
using r5900::Form;
using r5900::Group;
using r5900::Op;

u64 stream_seed(u64 seed, u64 batch, u64 index, u64 purpose) {
    Rng r(seed ^ 0x5EED5EED5EED5EEDull);
    r.s ^= batch * 0x9E3779B97F4A7C15ull;
    r.next();
    r.s ^= index * 0xC2B2AE3D27D4EB4Full;
    r.next();
    r.s ^= purpose * 0x165667B19E3779F9ull;
    return r.next();
}

namespace {

constexpr std::size_t kOps = static_cast<std::size_t>(Op::Count);

// ------------------------------------------------------------------------------ field helpers
constexpr u32 put(u32 w, int lo, int bits, u32 v) {
    const u32 m = ((1u << bits) - 1u) << lo;
    return (w & ~m) | ((v << lo) & m);
}
constexpr u32 put_rs(u32 w, u32 v) { return put(w, 21, 5, v); }
constexpr u32 put_rt(u32 w, u32 v) { return put(w, 16, 5, v); }
constexpr u32 put_rd(u32 w, u32 v) { return put(w, 11, 5, v); }
constexpr u32 put_sa(u32 w, u32 v) { return put(w, 6, 5, v); }
constexpr u32 put_imm(u32 w, u32 v) { return put(w, 0, 16, v); }

// ---------------------------------------------------------------------------------- op pool
// One template word per Op, found by enumerating the decoder over the opcode fields (primary,
// rs, rt, sa, funct). Operand fields are then randomized per Form and the result re-decoded:
// only words that decode to the intended Op are ever emitted.
struct Pool {
    u32 tmpl[kOps] = {};
    bool found[kOps] = {};
    u32 found_count = 0;
    // Weighted plain-op table (cumulative).
    std::vector<Op> plain;
    std::vector<u32> plain_cum;

    void note(u32 w) {
        const Decoded d = decode(w);
        if (d.op == Op::Invalid || d.op == Op::Count) return;
        const std::size_t i = static_cast<std::size_t>(d.op);
        if (i >= kOps || found[i]) return;
        found[i] = true;
        tmpl[i] = w;
        ++found_count;
    }

    Pool() {
        for (u32 p = 0; p < 64; ++p) note(p << 26);
        for (u32 f = 0; f < 64; ++f) note(f);                                  // SPECIAL
        for (u32 rt = 0; rt < 32; ++rt) note((1u << 26) | (rt << 16));         // REGIMM
        for (u32 p : {16u, 17u, 18u}) {                                        // COP0/1/2
            for (u32 rs = 0; rs < 32; ++rs) {
                for (u32 rt = 0; rt < 32; ++rt) {
                    for (u32 f = 0; f < 64; ++f) {
                        const u32 w = (p << 26) | (rs << 21) | (rt << 16) | f;
                        if (p == 18 && f >= 0x3C) {
                            for (u32 sa = 0; sa < 32; ++sa) note(w | (sa << 6));
                        } else {
                            note(w);
                        }
                    }
                }
            }
        }
        for (u32 f = 0; f < 64; ++f) {                                         // MMI
            for (u32 sa = 0; sa < 32; ++sa) note((28u << 26) | (sa << 6) | f);
        }

        // Plain ops and their weights: each group gets a share, spread over its ops.
        struct Share {
            Group g;
            u32 weight;
        };
        const Share shares[] = {
            {Group::Alu, 1400},    {Group::Alu64, 500}, {Group::Shift, 800}, {Group::MulDiv, 700},
            {Group::MulDiv1, 500}, {Group::Mmi, 1800},  {Group::Cop1, 1400}, {Group::Cop2Macro, 1600},
            {Group::Cop0, 400},    {Group::Nop, 60},    {Group::Cache, 40},  {Group::Trap, 100},
        };
        for (const Share& s : shares) {
            std::vector<Op> ops;
            for (std::size_t i = 0; i < kOps; ++i) {
                const Op op = static_cast<Op>(i);
                if (!found[i] || r5900::group(op) != s.g) continue;
                if (!is_plain_op(op)) continue;
                ops.push_back(op);
            }
            if (ops.empty()) continue;
            const u32 each = std::max<u32>(1u, s.weight / static_cast<u32>(ops.size()));
            for (Op op : ops) {
                u32 w = each;
                // Hand-over forms: rare but present (they exercise the emitter's hand-over paths).
                if (op == Op::TLBR || op == Op::TLBWI || op == Op::TLBWR || op == Op::TLBP) w = std::max<u32>(1u, each / 4);
                plain.push_back(op);
                plain_cum.push_back((plain_cum.empty() ? 0u : plain_cum.back()) + w);
            }
        }
    }

    /// Ops a Plain item may hold: everything except control flow, memory (Mem items), SYSCALL/
    /// BREAK (the terminator only), ERET (control flow) and the VU0 micro starts (stoppers).
    static bool is_plain_op(Op op) {
        switch (r5900::group(op)) {
        case Group::Branch:
        case Group::BranchLikely:
        case Group::Jump:
        case Group::JumpIndirect:
        case Group::Syscall:
        case Group::Load:
        case Group::Store:
        case Group::Invalid:
            return false;
        default:
            break;
        }
        switch (op) {
        case Op::LWC1:
        case Op::SWC1:
        case Op::LQC2:
        case Op::SQC2:
        case Op::ERET:
        case Op::VCALLMS:
        case Op::VCALLMSR:
            return false;
        default:
            return true;
        }
    }
};

const Pool& pool() {
    static const Pool p;
    return p;
}

u32 tmpl(Op op) {
    const Pool& p = pool();
    const std::size_t i = static_cast<std::size_t>(op);
    if (!p.found[i]) {
        std::fprintf(stderr, "recomp_fuzz: no encoding found for %s\n", r5900::mnemonic(op));
        std::abort();
    }
    return p.tmpl[i];
}

// ------------------------------------------------------------------------------ the generator
struct Gen {
    Rng& r;
    u32 reserved = 1u;  // GPRs no instruction may write (bit n = $n); $zero always
    u8 hot_gpr[6];
    u8 hot_fpr[5];
    u8 hot_vf[5];
    u8 hot_vi[4];
    u64 index;

    Gen(Rng& rng, u64 idx) : r(rng), index(idx) {
        for (u8& g : hot_gpr) g = static_cast<u8>(1 + r.below(31));
        for (u8& f : hot_fpr) f = static_cast<u8>(r.below(32));
        for (u8& v : hot_vf) v = static_cast<u8>(r.below(32));
        for (u8& v : hot_vi) v = static_cast<u8>(r.below(16));
    }

    bool is_reserved(u32 n) const { return (reserved >> (n & 31u)) & 1u; }

    /// A GPR operand: mostly one of the case's hot registers, sometimes any, sometimes $zero.
    u8 gpr() {
        const u32 k = r.below(100);
        if (k < 70) return hot_gpr[r.below(6)];
        if (k < 94) return static_cast<u8>(1 + r.below(31));
        return 0;
    }
    /// A GPR the instruction may write (not reserved, may be $zero rarely).
    u8 dst_gpr() {
        for (int i = 0; i < 64; ++i) {
            const u8 g = gpr();
            if (!is_reserved(g)) return g;
        }
        return 0;
    }
    /// A non-zero, non-reserved GPR (base / jump registers).
    u8 scratch_gpr(u32 also_avoid = 0) {
        for (;;) {
            const u8 g = static_cast<u8>(1 + r.below(30));  // never $ra: links write it
            if (!is_reserved(g) && !((also_avoid >> g) & 1u)) return g;
        }
    }
    u8 fpr() { return r.chance(75) ? hot_fpr[r.below(5)] : static_cast<u8>(r.below(32)); }
    u8 vfr() { return r.chance(75) ? hot_vf[r.below(5)] : static_cast<u8>(r.below(32)); }
    u8 vir() {
        if (r.chance(70)) return hot_vi[r.below(4)];
        return static_cast<u8>(r.chance(85) ? r.below(16) : r.below(32));  // 16..31 alias 0..15
    }
    u32 dest() { return r.chance(40) ? 15u : r.below(16); }
    u32 imm16() {
        static const u32 kImm[] = {0, 1, 2, 0xFFFF, 0x8000, 0x7FFF, 0x0010, 0xFFF0, 31, 32, 63, 0x00FF, 0xFF00};
        const u32 k = r.below(100);
        if (k < 35) return kImm[r.below(sizeof kImm / sizeof kImm[0])];
        if (k < 55) return r.below(64);
        return r.below(0x10000);
    }
    u32 cop0_reg(u32 w) {
        static const u32 kRegs[] = {9, 9, 12, 12, 13, 14, 11, 25, 25, 25, 8, 16, 0, 10, 30, 23, 24, 28};
        const u32 reg = r.chance(88) ? kRegs[r.below(sizeof kRegs / sizeof kRegs[0])] : r.below(32);
        w = put_rd(w, reg);
        if (reg == 25) {
            // bit 0: counter (MFPC/MTPC) or control (MFPS/MTPS); bits 5..1: index (mostly 0/1).
            const u32 idx = r.chance(70) ? r.below(2) : r.below(32);
            w = put(w, 0, 6, (idx << 1) | r.below(2));
        } else if (r.chance(10)) {
            w = put(w, 0, 11, r.below(2048));
        }
        return w;
    }

    /// Randomizes the operand fields of `op`'s template (per Form) until the word decodes to
    /// `op` and writes no reserved GPR. Falls back to the plain template (all operands zero).
    u32 randomize(Op op) {
        const u32 base = tmpl(op);
        const Form f = r5900::form(op);
        for (int attempt = 0; attempt < 40; ++attempt) {
            u32 w = base;
            switch (f) {
            case Form::None:
                break;
            case Form::RdRsRt:
            case Form::RdRtRs:
                w = put_rd(put_rt(put_rs(w, gpr()), gpr()), dst_gpr());
                break;
            case Form::RdRtSa:
                w = put_sa(put_rd(put_rt(w, gpr()), dst_gpr()), r.chance(30) ? (r.chance(50) ? 0u : 31u) : r.below(32));
                break;
            case Form::RdRs:
                w = put_rd(put_rs(w, gpr()), dst_gpr());
                break;
            case Form::RdRt:
                w = put_rd(put_rt(w, gpr()), dst_gpr());
                break;
            case Form::Rd:
                w = put_rd(w, dst_gpr());
                break;
            case Form::Rs:
                w = put_rs(w, gpr());
                break;
            case Form::RsRt:
                w = put_rt(put_rs(w, gpr()), gpr());
                break;
            case Form::RtRsImm:
            case Form::RtRsUImm:
                w = put_imm(put_rt(put_rs(w, gpr()), dst_gpr()), imm16());
                break;
            case Form::RtImm:
                w = put_imm(put_rt(w, dst_gpr()), imm16());
                break;
            case Form::RsRtCode:
                w = put(put_rt(put_rs(w, gpr()), r.chance(30) ? 0u : gpr()), 6, 10, r.below(1024));
                break;
            case Form::RsImm:
                w = put_imm(put_rs(w, gpr()), imm16());
                break;
            case Form::RtCop:
                w = cop0_reg(put_rt(w, op == Op::MFC0 ? dst_gpr() : gpr()));
                break;
            case Form::RtFs: {
                u32 fs = fpr();
                if (op == Op::CTC1 || op == Op::CFC1) fs = r.chance(70) ? 31u : (r.chance(50) ? 0u : r.below(32));
                w = put_rd(put_rt(w, (op == Op::MFC1 || op == Op::CFC1) ? dst_gpr() : gpr()), fs);
                break;
            }
            case Form::FdFsFt:
            case Form::FdFs:
            case Form::FdFt:
            case Form::FsFt:
                w = put_sa(put_rd(put_rt(w, fpr()), fpr()), fpr());
                break;
            case Form::RtVf: {
                u32 reg = vfr();
                if (op == Op::CFC2 || op == Op::CTC2) {
                    static const u32 kCtl[] = {16, 17, 18, 20, 21, 22, 27, 29, 31, 28, 19, 24, 26};
                    reg = r.chance(55) ? kCtl[r.below(sizeof kCtl / sizeof kCtl[0])] : r.below(32);
                }
                w = put(put_rd(put_rt(w, (op == Op::QMFC2 || op == Op::CFC2) ? dst_gpr() : gpr()), reg), 0, 1, r.below(2));
                break;
            }
            case Form::VFdFsFt:
            case Form::VFdFsFtBc:
            case Form::VFdFs:
            case Form::VFsFt:
            case Form::VFsFtBc:
            case Form::VFs:
            case Form::VFtFs:
            case Form::VFt:
            case Form::VFtIs:
            case Form::VFsIt:
            case Form::VItIs:
                // dest = bits 24..21 (VRINIT/VRXOR read their fsf from bits 22..21 of it).
                w = put(w, 21, 4, dest());
                if (f == Form::VFtIs) {         // ft = VF (rt field), is = VI (rd field)
                    w = put_rd(put_rt(w, vfr()), vir());
                } else if (f == Form::VFsIt) {  // fs = VF (rd), it = VI (rt)
                    w = put_rd(put_rt(w, vir()), vfr());
                } else if (f == Form::VItIs) {  // it = VI (rt), is = VI (rd)
                    w = put_rd(put_rt(w, vir()), vir());
                } else {                        // ft = rt, fs = rd, fd = sa
                    w = put_rd(put_rt(w, vfr()), vfr());
                    if (f == Form::VFdFsFt || f == Form::VFdFsFtBc || f == Form::VFdFs) w = put_sa(w, vfr());
                    if (f == Form::VFdFsFtBc || f == Form::VFsFtBc) w = put(w, 0, 2, r.below(4));
                }
                break;
            case Form::VDivQ:
                w = put(put(put_rd(put_rt(w, vfr()), vfr()), 21, 2, r.below(4)), 23, 2, r.below(4));
                break;
            case Form::VIdIsIt:
                w = put_sa(put_rd(put_rt(w, vir()), vir()), vir());
                break;
            case Form::VItIsImm5:
                w = put_sa(put_rd(put_rt(w, vir()), vir()), r.below(32));
                break;
            case Form::VItFs:
                w = put(put_rd(put_rt(w, vir()), vfr()), 21, 2, r.below(4));
                break;
            case Form::HintBaseOff:
                w = put_imm(put_rs(put_rt(w, r.below(32)), gpr()), imm16());
                break;
            default:
                break;
            }
            const Decoded d = decode(w);
            if (d.op != op) continue;
            if (d.writes_gpr && is_reserved(d.gpr_written)) continue;
            return w;
        }
        return base;
    }

    Op pick_plain() {
        const Pool& p = pool();
        const u32 x = r.below(p.plain_cum.back());
        const auto it = std::upper_bound(p.plain_cum.begin(), p.plain_cum.end(), x);
        return p.plain[static_cast<std::size_t>(it - p.plain_cum.begin())];
    }
    u32 plain_word() {
        for (;;) {
            const Op op = pick_plain();
            const u32 w = randomize(op);
            const Decoded d = decode(w);
            if (d.op == op && !(d.writes_gpr && is_reserved(d.gpr_written))) return w;
        }
    }

    // -------------------------------------------------------------------------- memory ops
    struct MemOp {
        Op op;
        u32 size;
        bool load;
        char file;  // 'g' GPR, 'f' FPR, 'v' VF
    };
    MemOp pick_mem() {
        static const MemOp kMem[] = {
            {Op::LB, 1, true, 'g'},   {Op::LBU, 1, true, 'g'},  {Op::LH, 2, true, 'g'},   {Op::LHU, 2, true, 'g'},
            {Op::LW, 4, true, 'g'},   {Op::LWU, 4, true, 'g'},  {Op::LD, 8, true, 'g'},   {Op::LQ, 16, true, 'g'},
            {Op::LWL, 4, true, 'g'},  {Op::LWR, 4, true, 'g'},  {Op::LDL, 8, true, 'g'},  {Op::LDR, 8, true, 'g'},
            {Op::SB, 1, false, 'g'},  {Op::SH, 2, false, 'g'},  {Op::SW, 4, false, 'g'},  {Op::SD, 8, false, 'g'},
            {Op::SQ, 16, false, 'g'}, {Op::SWL, 4, false, 'g'}, {Op::SWR, 4, false, 'g'}, {Op::SDL, 8, false, 'g'},
            {Op::SDR, 8, false, 'g'}, {Op::LWC1, 4, true, 'f'}, {Op::SWC1, 4, false, 'f'}, {Op::LQC2, 16, true, 'v'},
            {Op::SQC2, 16, false, 'v'},
        };
        return kMem[r.below(sizeof kMem / sizeof kMem[0])];
    }
    /// A load/store with its base setup: `pre` receives the words that build the base register.
    u32 mem_word(std::vector<u32>& pre, u32 avoid_base = 0) {
        const MemOp m = pick_mem();
        const u8 base = scratch_gpr(avoid_base);
        const bool unaligned = (m.op == Op::LWL || m.op == Op::LWR || m.op == Op::LDL || m.op == Op::LDR ||
                                m.op == Op::SWL || m.op == Op::SWR || m.op == Op::SDL || m.op == Op::SDR) ||
                               r.chance(8);
        const u32 align = unaligned ? 1u : m.size;
        auto off_in = [&](u32 lo, u32 hi_excl) {  // aligned offset in [lo, hi_excl - size]
            const u32 span = (hi_excl - m.size - lo) / align + 1u;
            return lo + r.below(span) * align;
        };
        const u32 lui = tmpl(Op::LUI);
        u32 imm = 0;
        const u32 region = r.below(100);
        if (region < 40) {  // RAM window, KUSEG
            pre.push_back(put_imm(put_rt(lui, base), kWinBase >> 16));
            imm = off_in(0, kWinSize);
        } else if (region < 50) {  // KSEG0 / KSEG1 aliases of the window
            pre.push_back(put_imm(put_rt(lui, base), (r.chance(60) ? 0x8000u : 0xA000u) | (kWinBase >> 16)));
            imm = off_in(0, kWinSize);
        } else if (region < 60) {  // negative offsets from the window's end
            pre.push_back(put_imm(put_rt(lui, base), kWinBase >> 16));
            pre.push_back(put_imm(put_rs(put_rt(tmpl(Op::ORI), base), base), kWinSize));
            imm = static_cast<u32>(-static_cast<s32>(off_in(0, kWinSize) + m.size)) & 0xFFFFu;
            if (!unaligned) imm &= ~(m.size - 1u) & 0xFFFFu;
        } else if (region < 82) {  // scratchpad
            pre.push_back(put_imm(put_rt(lui, base), 0x7000u));
            imm = off_in(0, 0x4000u);
        } else if (region < 94) {  // VU0 data memory through the MMIO table (and its mirrors)
            pre.push_back(put_imm(put_rt(lui, base), 0x1100u));
            imm = off_in(0x4000u, r.chance(70) ? 0x5000u : 0x8000u);
        } else {  // VU0 micro memory
            pre.push_back(put_imm(put_rt(lui, base), 0x1100u));
            imm = off_in(0, 0x4000u);
        }
        u32 w = put_imm(put_rs(tmpl(m.op), base), imm);
        for (;;) {
            u32 reg = 0;
            if (m.file == 'g') reg = m.load ? dst_gpr() : gpr();
            else if (m.file == 'f') reg = fpr();
            else reg = vfr();
            const u32 c = put_rt(w, reg);
            const Decoded d = decode(c);
            if (d.op == m.op && !(d.writes_gpr && is_reserved(d.gpr_written))) return c;
        }
    }

    // ------------------------------------------------------------------------- delay slots
    /// A delay slot: mostly a plain op, sometimes a nop or a load/store (whose base setup goes
    /// into `pre`, before the branch). `link` is the GPR the transfer writes before the slot runs
    /// (0 = none): the slot's base register must differ.
    u32 slot_word(std::vector<u32>& pre, u32 link_mask) {
        const u32 k = r.below(1000);
        if (k < 100) return 0;
        if (k < 240) return mem_word(pre, link_mask);
        if (k < 243) return tmpl(Op::VCALLMSR);  // untranslated slot: the pair hands over at the branch
        return plain_word();
    }

    int next_ord = 0;

    Item plain_item() {
        Item it;
        it.kind = ItemKind::Plain;
        it.ord = next_ord++;
        it.word = plain_word();
        return it;
    }

    Item branch_item() {
        Item it;
        it.kind = ItemKind::Branch;
        it.ord = next_ord++;
        it.target = it.ord + 1 + static_cast<int>(r.below(6));
        static const Op kBr[] = {Op::BEQ,    Op::BNE,    Op::BEQL,   Op::BNEL,    Op::BLEZ,    Op::BGTZ,   Op::BLEZL,
                                 Op::BGTZL,  Op::BLTZ,   Op::BGEZ,   Op::BLTZL,   Op::BGEZL,   Op::BEQ,    Op::BNE,
                                 Op::BLTZAL, Op::BGEZAL, Op::BLTZALL, Op::BGEZALL, Op::BC1F,   Op::BC1T,   Op::BC1FL,
                                 Op::BC1TL,  Op::BC1F,   Op::BC1T,   Op::BC2F,    Op::BC2T,    Op::BC2FL,  Op::BC2TL,
                                 Op::J,      Op::J,      Op::JAL,    Op::JAL};
        Op op = kBr[r.below(sizeof kBr / sizeof kBr[0])];
        if (r.chance(1)) {
            static const Op kBc0[] = {Op::BC0F, Op::BC0T, Op::BC0FL, Op::BC0TL};
            op = kBc0[r.below(4)];  // stops the guest in both modes (no CPCOND0 yet)
        }
        u32 w = tmpl(op);
        const Form f = r5900::form(op);
        if (f == Form::RsRtOff) {
            const u8 rs = gpr();
            const u32 k = r.below(100);
            const u8 rt = k < 25 ? rs : (k < 50 ? 0 : gpr());
            w = put_rt(put_rs(w, rs), rt);
        } else if (f == Form::RsOff) {
            w = put_rs(w, gpr());
        }
        it.word = w;
        const Decoded d = decode(w);
        const u32 link = d.writes_gpr ? (1u << d.gpr_written) : 0u;
        it.slot = slot_word(it.pre, link);
        return it;
    }

    Item jumpreg_item() {
        Item it;
        it.kind = ItemKind::JumpReg;
        it.ord = next_ord++;
        it.target = it.ord + 1 + static_cast<int>(r.below(6));
        it.reg = scratch_gpr();
        const bool jalr = r.chance(50);
        u32 w = put_rs(tmpl(jalr ? Op::JALR : Op::JR), it.reg);
        u32 link = 0;
        if (jalr) {
            // rd may equal rs (the emitter reads the target first); never a reserved register.
            u8 rd = r.chance(25) ? it.reg : scratch_gpr();
            w = put_rd(w, rd);
            link = 1u << rd;
        }
        it.word = w;
        it.slot = slot_word(it.pre, link | (1u << it.reg));
        return it;
    }

    Item mem_item() {
        Item it;
        it.kind = ItemKind::Mem;
        it.ord = next_ord++;
        it.word = mem_word(it.pre);
        return it;
    }

    Item exit_item(bool terminator) {
        Item it;
        it.kind = ItemKind::ExitStore;
        it.ord = terminator ? kEnd - 1 : next_ord++;
        const u8 base = scratch_gpr();
        it.pre.push_back(put_imm(put_rt(tmpl(Op::LUI), base), 0x1001u));
        // sw to 0x1000FFF0 stops the guest; a narrower/wider store there is ignored (width != 4).
        Op op = Op::SW;
        if (!terminator && r.chance(30)) {
            static const Op kOther[] = {Op::SB, Op::SH, Op::SD};
            op = kOther[r.below(3)];
        }
        it.word = put_imm(put_rt(put_rs(tmpl(op), base), gpr()), 0xFFF0u);
        return it;
    }

    Item stopper_item() {
        Item it;
        it.kind = ItemKind::Plain;
        it.ord = next_ord++;
        it.word = r.chance(50) ? put(tmpl(Op::VCALLMS), 6, 15, r.below(0x8000)) : tmpl(Op::VCALLMSR);
        return it;
    }

    Item any_item(bool in_loop) {
        const u32 k = r.below(1000);
        if (k < 600) return plain_item();
        if (k < 780) return mem_item();
        if (k < 920) return branch_item();
        if (k < 960) return jumpreg_item();
        if (k < 966) return exit_item(false);
        if (k < 969) return stopper_item();
        (void)in_loop;
        return plain_item();
    }

    Item loop_item() {
        Item it;
        it.kind = ItemKind::Loop;
        it.ord = next_ord++;
        it.reg = scratch_gpr();
        it.iters = static_cast<u8>(1 + r.below(4));
        static const Op kClose[] = {Op::BNE, Op::BNEL, Op::BGTZ, Op::BGTZL};
        const Op close = kClose[r.below(4)];
        u32 w = put_rs(tmpl(close), it.reg);
        if (close == Op::BNE || close == Op::BNEL) w = put_rt(w, 0);
        it.close = w;
        const u32 saved = reserved;
        reserved |= 1u << it.reg;
        const int n = static_cast<int>(1 + r.below(6));
        for (int i = 0; i < n; ++i) it.body.push_back(any_item(true));
        it.slot = r.chance(15) ? 0u : plain_word();
        reserved = saved;
        return it;
    }

    std::vector<Item> top() {
        std::vector<Item> items;
        const u32 k = r.below(100);
        const int n = static_cast<int>(k < 40 ? 3 + r.below(8) : (k < 85 ? 8 + r.below(14) : 20 + r.below(20)));
        int loops = 0;
        for (int i = 0; i < n; ++i) {
            if (loops < 2 && r.chance(7)) {
                items.push_back(loop_item());
                ++loops;
            } else {
                items.push_back(any_item(false));
            }
        }
        // Terminator: BREAK (the kernel-HLE-free stop; code = case index) or the exit port.
        if (r.chance(75)) {
            Item t;
            t.kind = ItemKind::Plain;
            t.ord = kEnd - 1;
            t.word = put(tmpl(Op::BREAK), 6, 20, static_cast<u32>(index & 0xFFFFFu));
            items.push_back(t);
        } else {
            items.push_back(exit_item(true));
        }
        return items;
    }
};

// ---------------------------------------------------------------------------------- layout
u32 item_words(const Item& it) {
    switch (it.kind) {
    case ItemKind::Plain:
        return 1;
    case ItemKind::Mem:
    case ItemKind::ExitStore:
        return static_cast<u32>(it.pre.size()) + 1u;
    case ItemKind::Branch:
        return static_cast<u32>(it.pre.size()) + 2u;
    case ItemKind::JumpReg:
        return static_cast<u32>(it.pre.size()) + 4u;
    case ItemKind::Loop: {
        u32 n = 4;
        for (const Item& b : it.body) n += item_words(b);
        return n;
    }
    }
    return 0;
}

u32 patch_branch(u32 w, u32 pc, u32 target) {
    const Decoded d = decode(w);
    if (d.group == Group::Jump) return put(w, 0, 26, (target >> 2) & 0x3FFFFFFu);
    return put_imm(w, ((target - (pc + 4u)) >> 2) & 0xFFFFu);
}

/// Inventory block starts a case is lifted with (Case::split_salt): what the profile loop would
/// feed stage 3 after a round, i.e. indirect-jump targets and interpreter entries, which split
/// blocks mid-sequence and add mid-function dispatch entries. A pure function of (ord, salt), so
/// a case file reproduces the same splits.
struct Splits {
    u32 salt = 0;
    std::vector<u32>* out = nullptr;
    static u32 mix(u32 x) {
        x ^= x >> 16;
        x *= 0x7FEB352Du;
        x ^= x >> 15;
        x *= 0x846CA68Bu;
        x ^= x >> 16;
        return x;
    }
    bool pick(int ord, u32 kind, u32 one_in) const {
        return salt != 0 && out && mix((static_cast<u32>(ord) * 2654435761u) ^ salt ^ (kind * 0x9E3779B9u)) % one_in == 0;
    }
    void add(u32 addr) const {
        if (out) out->push_back(addr);
    }
};

/// `end` is where a target past the container's last item lands.
void lay(const std::vector<Item>& items, u32 base, u32 end, std::vector<u32>& out, const Splits& sp) {
    std::vector<u32> starts(items.size());
    u32 pc = base;
    for (std::size_t k = 0; k < items.size(); ++k) {
        starts[k] = pc;
        pc += 4u * item_words(items[k]);
    }
    auto resolve = [&](int ord) {
        for (std::size_t k = 0; k < items.size(); ++k) {
            if (items[k].ord >= ord) return starts[k];
        }
        return end;
    };
    for (std::size_t k = 0; k < items.size(); ++k) {
        const Item& it = items[k];
        u32 at = starts[k];
        if (sp.pick(it.ord, 1, 5)) sp.add(at);  // an item start
        if (!it.pre.empty() && sp.pick(it.ord, 2, 6)) sp.add(at + 4u * static_cast<u32>(it.pre.size()));  // after its setup
        for (u32 p : it.pre) {
            out.push_back(p);
            at += 4;
        }
        switch (it.kind) {
        case ItemKind::Plain:
        case ItemKind::Mem:
        case ItemKind::ExitStore:
            out.push_back(it.word);
            break;
        case ItemKind::Branch:
            out.push_back(patch_branch(it.word, at, resolve(it.target)));
            out.push_back(it.slot);
            break;
        case ItemKind::JumpReg: {
            const u32 t = resolve(it.target);
            if (sp.pick(it.ord, 3, 2)) sp.add(t);  // a recorded indirect-jump target
            out.push_back(put_imm(put_rt(tmpl(Op::LUI), it.reg), t >> 16));
            out.push_back(put_imm(put_rs(put_rt(tmpl(Op::ORI), it.reg), it.reg), t & 0xFFFFu));
            out.push_back(it.word);
            out.push_back(it.slot);
            break;
        }
        case ItemKind::Loop: {
            out.push_back(put_imm(put_rt(tmpl(Op::ADDIU), it.reg), it.iters));  // addiu rC, $zero, n
            const u32 top = at + 4;
            u32 body_words = 0;
            for (const Item& b : it.body) body_words += item_words(b);
            const u32 dec = top + 4u * body_words;
            lay(it.body, top, dec, out, sp);
            if (sp.pick(it.ord, 4, 4)) sp.add(dec);
            out.push_back(put_imm(put_rs(put_rt(tmpl(Op::ADDIU), it.reg), it.reg), 0xFFFFu));  // rC -= 1
            out.push_back(patch_branch(it.close, dec + 4, top));
            out.push_back(it.slot);
            break;
        }
        }
    }
}

}  // namespace

std::vector<u32> layout(const std::vector<Item>& items, u32 base, u32 split_salt, std::vector<u32>* blocks) {
    std::vector<u32> out;
    if (blocks) blocks->clear();
    if (items.empty()) return out;
    // Top level: a target past the last ordinary item lands on the terminator (the last item).
    u32 term = base;
    for (std::size_t k = 0; k + 1 < items.size(); ++k) term += 4u * item_words(items[k]);
    Splits sp;
    sp.salt = split_salt;
    sp.out = blocks;
    lay(items, base, term, out, sp);
    if (blocks) {
        std::sort(blocks->begin(), blocks->end());
        blocks->erase(std::unique(blocks->begin(), blocks->end()), blocks->end());
    }
    return out;
}

Case generate(u64 seed, u64 batch, u64 index) {
    Rng r(stream_seed(seed, batch, index, 1));
    Gen g(r, index);
    Case c;
    c.items = g.top();
    c.state_seed = stream_seed(seed, batch, index, 2);
    c.split_salt = r.chance(50) ? 0u : (r.u32v() | 1u);
    char buf[96];
    std::snprintf(buf, sizeof buf, "seed %llu batch %llu index %llu", static_cast<unsigned long long>(seed),
                  static_cast<unsigned long long>(batch), static_cast<unsigned long long>(index));
    c.origin = buf;
    return c;
}

u32 pool_op_count() {
    const Pool& p = pool();
    return p.found_count;
}

void count_ops(const std::vector<u32>& words, std::vector<u64>& histogram) {
    if (histogram.size() < kOps) histogram.assign(kOps, 0);
    for (u32 w : words) {
        const Decoded d = decode(w);
        const std::size_t i = static_cast<std::size_t>(d.op);
        if (i < kOps) ++histogram[i];
    }
}

}  // namespace recomp::fuzz
