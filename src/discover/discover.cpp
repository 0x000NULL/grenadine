#include "discover/discover.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "lift/r5900/decode.h"

namespace recomp {

namespace {

using r5900::Decoded;
using r5900::Group;
using r5900::Op;

constexpr u32 kPfX = 0x1;
constexpr u8 kRa = 31;
constexpr u8 kSp = 29;
/// Upper bound on entries read from one jump table; real switch tables are far smaller and the
/// scan stops at the first non-code word anyway.
constexpr size_t kMaxTableEntries = 4096;

std::string auto_name(u32 entry) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "fn_%08x", static_cast<unsigned>(entry));
    return buf;
}

bool higher_priority(FnSource a, FnSource b) { return static_cast<u8>(a) < static_cast<u8>(b); }

bool is_link_branch(Op op) {
    return op == Op::BLTZAL || op == Op::BGEZAL || op == Op::BLTZALL || op == Op::BGEZALL;
}
bool is_call(Op op) { return op == Op::JAL || op == Op::JALR || is_link_branch(op); }

/// Non-linking branches gcc uses as unconditional jumps (`b` = `beq $0,$0`, `bgez $0`, ...): the
/// fall-through path after the delay slot is not a successor. Link branches (`bal`) are calls
/// and keep their fall-through regardless.
bool is_always_taken(const Decoded& d) {
    switch (d.op) {
    case Op::BEQ:
    case Op::BEQL:
        return d.rs == d.rt;
    case Op::BGEZ:
    case Op::BGEZL:
    case Op::BLEZ:
    case Op::BLEZL:
        return d.rs == 0;
    default:
        return false;
    }
}

/// `addiu $sp,$sp,-N` / `daddiu $sp,$sp,-N` with N a positive multiple of 8: the frame
/// allocation gcc emits first in every non-leaf function. The multiple-of-8 test cuts the
/// false positives a scan over data bytes would otherwise produce.
bool is_prologue(const Decoded& d) {
    if (d.op != Op::ADDIU && d.op != Op::DADDIU) return false;
    return d.rt == kSp && d.rs == kSp && d.imm < 0 && (d.imm % 8) == 0;
}

// ---------------------------------------------------------------------------- jump tables
//
// Heuristic for `jr <reg>` sites (documented limits):
//   A linear walk over the function's known blocks in address order, ignoring control flow,
//   tracks each GPR as one of: Unknown, Const(c) [lui/addiu/ori/const-add], Scaled [sll/dsll
//   by 2 of a non-constant], Addr(c) [Const + Scaled, i.e. c + 4*index, +/- addiu], Entry(c)
//   [lw from Addr(c)+off]. If the jr register is Entry(c), c is the jump table: consecutive
//   32-bit words are read from the loaded image while they are 4-aligned code addresses inside
//   the jr site's segment, and each becomes a block start of the function (and an indirect
//   target). Calls clobber the caller-saved registers; any other GPR write makes the register
//   Unknown.
// Limits: (1) the walk is path-insensitive, so a base register redefined on another path can be
//   mis-tracked (the result is still a code address, at worst a bogus block); (2) only the
//   `lui/addiu(ori)` + `sll 2` + `addu` + `lw` shape is recognized - PIC/relative tables (entries
//   added to a base) and `ld`/16-bit tables are not; (3) the bounds check (`sltiu`) is not
//   consulted, so a table directly followed by another table of code pointers is over-read
//   into the next one (extra blocks, harmless if they are real code of the same function,
//   dropped by range truncation otherwise); (4) tables must be file-backed; (5) `jalr` through
//   a function-pointer table is deliberately not resolved - those targets are functions, not
//   blocks, and the profile trace reports them.
struct Val {
    enum class Kind : u8 { Unknown, Const, Scaled, Addr, Entry };
    Kind kind = Kind::Unknown;
    u32 c = 0;
    static Val unknown() { return {}; }
    static Val make(Kind k, u32 c) {
        Val v;
        v.kind = k;
        v.c = c;
        return v;
    }
};

class ConstTracker {
public:
    ConstTracker() { regs_[0] = Val::make(Val::Kind::Const, 0); }

    Val get(u8 r) const { return regs_[r & 31]; }

    void apply(const Decoded& d) {
        const u32 imm = static_cast<u32>(d.imm);
        switch (d.op) {
        case Op::LUI:
            set(d.rt, Val::make(Val::Kind::Const, imm << 16));
            return;
        case Op::ADDIU:
        case Op::DADDIU: {
            const Val s = get(d.rs);
            if (s.kind == Val::Kind::Const) set(d.rt, Val::make(Val::Kind::Const, s.c + imm));
            else if (s.kind == Val::Kind::Addr) set(d.rt, Val::make(Val::Kind::Addr, s.c + imm));
            else set(d.rt, Val::unknown());
            return;
        }
        case Op::ORI: {
            const Val s = get(d.rs);
            set(d.rt, s.kind == Val::Kind::Const ? Val::make(Val::Kind::Const, s.c | imm) : Val::unknown());
            return;
        }
        case Op::SLL:
        case Op::DSLL: {
            const Val s = get(d.rt);
            if (s.kind == Val::Kind::Const) set(d.rd, Val::make(Val::Kind::Const, s.c << d.sa));
            else if (d.sa == 2) set(d.rd, Val::make(Val::Kind::Scaled, 0));
            else set(d.rd, Val::unknown());
            return;
        }
        case Op::ADDU:
        case Op::ADD:
        case Op::DADDU:
        case Op::DADD: {
            const Val a = get(d.rs);
            const Val b = get(d.rt);
            if (a.kind == Val::Kind::Const && b.kind == Val::Kind::Const) {
                set(d.rd, Val::make(Val::Kind::Const, a.c + b.c));
            } else if (a.kind == Val::Kind::Const && b.kind == Val::Kind::Scaled) {
                set(d.rd, Val::make(Val::Kind::Addr, a.c));
            } else if (a.kind == Val::Kind::Scaled && b.kind == Val::Kind::Const) {
                set(d.rd, Val::make(Val::Kind::Addr, b.c));
            } else {
                set(d.rd, Val::unknown());
            }
            return;
        }
        case Op::LW: {
            const Val b = get(d.rs);
            set(d.rt, b.kind == Val::Kind::Addr ? Val::make(Val::Kind::Entry, b.c + imm) : Val::unknown());
            return;
        }
        default:
            break;
        }
        if (is_call(d.op)) {
            // n32 caller-saved: $at, $v0-$v1, $a0-$a7, $t0-$t3, $t8-$t9, $k0-$k1, $ra.
            for (int r = 1; r <= 15; ++r) regs_[static_cast<size_t>(r)] = Val::unknown();
            for (const int r : {24, 25, 26, 27, 31}) regs_[static_cast<size_t>(r)] = Val::unknown();
        }
        if (d.writes_gpr) set(d.gpr_written, Val::unknown());
    }

private:
    void set(u8 r, Val v) {
        if ((r & 31) != 0) regs_[r & 31] = v;
    }
    std::array<Val, 32> regs_{};
};

// ---------------------------------------------------------------------------- discoverer

struct RootInfo {
    std::string name;
    FnSource source = FnSource::Static;
    std::vector<u32> seed_blocks;  // block starts a prior inventory or the trace vouches for
};

struct FnState {
    std::map<u32, u32> blocks;     // start -> end (exclusive); end == start while pending
    std::set<u32> pending;         // block starts not decoded yet
    std::vector<u32> jr_sites;     // pcs of `jr <reg != $ra>`, discovery order
    std::set<u32> resolved_sites;  // jr sites whose table was read
};

class Discoverer {
public:
    explicit Discoverer(const Image& img) : img_(img) {
        for (const Segment& s : img.segments) {
            if ((s.flags & kPfX) == 0 || s.bytes.size() < 4) continue;
            xsegs_.push_back(&s);
            covered_.emplace_back(s.bytes.size() / 4, false);
        }
    }

    /// Registers `entry` as a function root (queued for analysis once). Priority merging:
    /// a higher-priority source replaces source and name; an equal-priority real name replaces
    /// an automatic one. Entries outside executable file-backed code are ignored.
    void add_root(u32 entry, FnSource src, const std::string& name) {
        if (!is_code(entry)) return;
        auto it = roots_.find(entry);
        if (it == roots_.end()) {
            RootInfo r;
            r.name = name.empty() ? auto_name(entry) : name;
            r.source = src;
            roots_.emplace(entry, std::move(r));
            queue_.push_back(entry);
            ranges_dirty_ = true;
            return;
        }
        RootInfo& r = it->second;
        if (higher_priority(src, r.source)) {
            r.source = src;
            if (!name.empty()) r.name = name;
        } else if (src == r.source && !name.empty() && r.name == auto_name(entry)) {
            r.name = name;
        }
    }

    void add_seed_block(u32 entry, u32 block) {
        auto it = roots_.find(entry);
        if (it != roots_.end()) it->second.seed_blocks.push_back(block);
    }

    /// Analyzes every queued root, including the ones analysis itself adds (call targets).
    void drain_queue() {
        while (qhead_ < queue_.size()) analyze(queue_[qhead_++]);
    }

    /// Prologue heuristic over executable words no function covers yet. Each hit is analyzed at
    /// once so a later word already reached from it is skipped.
    void prologue_pass() {
        for (size_t i = 0; i < xsegs_.size(); ++i) {
            const Segment& s = *xsegs_[i];
            for (size_t w = 0; w < covered_[i].size(); ++w) {
                if (covered_[i][w]) continue;
                const u32 addr = s.vaddr + static_cast<u32>(w) * 4u;
                u32 word = 0;
                if (!read_u32(addr, word)) continue;
                if (!is_prologue(r5900::decode(word))) continue;
                add_root(addr, FnSource::Static, "");
                drain_queue();
            }
        }
    }

    /// Every recorded pc: inside a known function -> block of that function; otherwise a new
    /// function with source Trace. Indirect misses are, by definition, indirect-jump targets.
    void trace_pass(const rt::Trace& trace) {
        std::vector<u32> pcs = trace.interp_entries;
        pcs.insert(pcs.end(), trace.indirect_misses.begin(), trace.indirect_misses.end());
        std::sort(pcs.begin(), pcs.end());
        pcs.erase(std::unique(pcs.begin(), pcs.end()), pcs.end());
        for (const u32 pc : trace.indirect_misses) {
            if (is_code(pc)) indirect_targets_.insert(pc);
        }
        for (const u32 pc : pcs) {
            if (!is_code(pc)) continue;
            const std::map<u32, u32>& ranges = current_ranges();
            auto it = ranges.upper_bound(pc);
            if (it != ranges.begin()) {
                --it;
                if (pc >= it->first && pc < it->second) {
                    if (pc != it->first) {
                        FnState& f = fns_[it->first];
                        add_block(f, pc);
                        analyze(it->first);
                    }
                    continue;
                }
            }
            add_root(pc, FnSource::Trace, "");
            drain_queue();
        }
    }

    Inventory finish() {
        Inventory inv;
        inv.image_sha256 = img_.source_sha256;
        const std::map<u32, u32>& ranges = current_ranges();
        for (const auto& [entry, root] : roots_) {
            const auto rit = ranges.find(entry);
            if (rit == ranges.end() || rit->second <= entry) continue;
            Function f;
            f.entry = entry;
            f.end = rit->second;
            f.name = root.name;
            f.source = root.source;
            const FnState& st = fns_[entry];
            for (const auto& [start, end] : st.blocks) {
                if (start >= f.entry && start < f.end && end > start) f.blocks.push_back(start);
            }
            if (f.blocks.empty() || f.blocks.front() != entry) f.blocks.insert(f.blocks.begin(), entry);
            inv.functions.push_back(std::move(f));
        }
        inv.indirect_targets.assign(indirect_targets_.begin(), indirect_targets_.end());
        return inv;
    }

private:
    /// The executable, file-backed segment holding a 4-aligned instruction at `addr`.
    const Segment* code_segment(u32 addr) const {
        if (addr & 3u) return nullptr;
        for (const Segment* s : xsegs_) {
            if (addr >= s->vaddr && addr - s->vaddr + 4 <= s->bytes.size()) return s;
        }
        return nullptr;
    }
    bool is_code(u32 addr) const { return code_segment(addr) != nullptr; }

    /// Little-endian word from any file-backed segment (code or data).
    bool read_u32(u32 addr, u32& out) const {
        for (const Segment& s : img_.segments) {
            if (addr < s.vaddr || addr - s.vaddr + 4 > s.bytes.size()) continue;
            const u8* p = s.bytes.data() + (addr - s.vaddr);
            out = static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) | (static_cast<u32>(p[2]) << 16) |
                  (static_cast<u32>(p[3]) << 24);
            return true;
        }
        return false;
    }

    void mark_covered(u32 start, u32 end) {
        for (size_t i = 0; i < xsegs_.size(); ++i) {
            const Segment& s = *xsegs_[i];
            if (start < s.vaddr || start >= s.vaddr + s.bytes.size()) continue;
            for (u32 a = start; a < end && a - s.vaddr + 4 <= s.bytes.size(); a += 4) {
                covered_[i][(a - s.vaddr) / 4] = true;
            }
            return;
        }
    }

    /// Function ranges (entry -> exclusive end): the largest block end, truncated at the next
    /// root's entry. Recomputed only after the root set changed or a function grew.
    const std::map<u32, u32>& current_ranges() {
        if (!ranges_dirty_) return ranges_;
        ranges_.clear();
        for (auto it = roots_.begin(); it != roots_.end(); ++it) {
            const u32 entry = it->first;
            u32 end = entry;
            const auto fit = fns_.find(entry);
            if (fit != fns_.end()) {
                for (const auto& [start, bend] : fit->second.blocks) {
                    if (start >= entry) end = std::max(end, bend);
                }
            }
            auto next = std::next(it);
            if (next != roots_.end()) end = std::min(end, next->first);
            ranges_[entry] = end;
        }
        ranges_dirty_ = false;
        return ranges_;
    }

    /// Queues `start` as a block of `f`. Splits an already-decoded block that contains it.
    void add_block(FnState& f, u32 start) {
        if (!is_code(start) || f.blocks.count(start)) return;
        auto it = f.blocks.upper_bound(start);
        if (it != f.blocks.begin()) {
            auto prev = std::prev(it);
            if (prev->second > start) {
                f.blocks[start] = prev->second;
                prev->second = start;
                return;
            }
        }
        f.blocks[start] = start;
        f.pending.insert(start);
        ranges_dirty_ = true;
    }

    /// If `target` is another function's entry this is a tail jump, not a block.
    void add_block_or_tail(FnState& f, u32 entry, u32 target) {
        if (target != entry && roots_.count(target)) return;
        add_block(f, target);
    }

    void analyze(u32 entry) {
        FnState& f = fns_[entry];
        add_block(f, entry);
        for (const u32 b : roots_[entry].seed_blocks) add_block(f, b);
        roots_[entry].seed_blocks.clear();
        do {
            while (!f.pending.empty()) {
                const u32 start = *f.pending.begin();
                f.pending.erase(f.pending.begin());
                decode_block(entry, f, start);
            }
        } while (resolve_tables(entry, f));
    }

    /// Linear sweep from `start` until a control-flow instruction (+ delay slot), an invalid
    /// word, the end of the segment or the start of another block / function.
    void decode_block(u32 entry, FnState& f, u32 start) {
        u32 pc = start;
        u32 end = start;
        for (;;) {
            if (!is_code(pc)) {
                end = pc;
                break;
            }
            if (pc != start && (f.blocks.count(pc) || roots_.count(pc))) {
                end = pc;
                break;
            }
            u32 word = 0;
            read_u32(pc, word);
            const Decoded d = r5900::decode(word);
            if (d.op == Op::Invalid) {
                end = pc + 4;
                break;
            }
            if (!r5900::is_control_flow(d.op)) {
                pc += 4;
                continue;
            }
            if (d.op == Op::ERET) {
                end = pc + 4;
                break;
            }
            end = is_code(pc + 4) ? pc + 8 : pc + 4;
            const u32 target = r5900::branch_target(pc, d);
            switch (d.group) {
            case Group::Branch:
            case Group::BranchLikely:
                if (is_link_branch(d.op)) {
                    add_root(target, FnSource::Static, "");
                    add_block(f, end);  // the callee returns here
                } else {
                    add_block_or_tail(f, entry, target);
                    if (!is_always_taken(d)) add_block(f, end);
                }
                break;
            case Group::Jump:
                if (d.op == Op::JAL) {
                    add_root(target, FnSource::Static, "");
                    add_block(f, end);
                } else {
                    add_block_or_tail(f, entry, target);
                }
                break;
            case Group::JumpIndirect:
                if (d.op == Op::JR) {
                    if (d.rs != kRa) f.jr_sites.push_back(pc);
                } else {
                    add_block(f, end);  // jalr: returns to the delay slot's successor
                }
                break;
            default:
                break;
            }
            break;
        }
        if (end <= start) {
            f.blocks.erase(start);
            return;
        }
        f.blocks[start] = end;
        mark_covered(start, end);
        ranges_dirty_ = true;
    }

    /// Runs the jump-table heuristic on every unresolved `jr` site. Returns true when it queued
    /// new blocks (the caller then decodes them and tries again).
    bool resolve_tables(u32 entry, FnState& f) {
        bool progress = false;
        for (const u32 site : f.jr_sites) {
            if (f.resolved_sites.count(site)) continue;
            u32 table = 0;
            if (!find_table(f, site, table)) continue;
            f.resolved_sites.insert(site);
            const Segment* site_seg = code_segment(site);
            for (size_t i = 0; i < kMaxTableEntries; ++i) {
                u32 v = 0;
                if (!read_u32(table + static_cast<u32>(i) * 4u, v)) break;
                if (!is_code(v) || code_segment(v) != site_seg) break;
                indirect_targets_.insert(v);
                if (v != entry && roots_.count(v)) continue;
                add_block(f, v);
            }
            progress = progress || !f.pending.empty();
        }
        return progress;
    }

    bool find_table(const FnState& f, u32 site, u32& table) const {
        ConstTracker t;
        for (const auto& [start, end] : f.blocks) {
            for (u32 pc = start; pc < end; pc += 4) {
                u32 word = 0;
                if (!read_u32(pc, word)) return false;
                const Decoded d = r5900::decode(word);
                if (pc == site) {
                    const Val v = t.get(d.rs);
                    if (v.kind != Val::Kind::Entry) return false;
                    table = v.c;
                    return true;
                }
                t.apply(d);
            }
        }
        return false;
    }

    const Image& img_;
    std::vector<const Segment*> xsegs_;
    std::vector<std::vector<bool>> covered_;  // parallel to xsegs_: one flag per word
    std::map<u32, RootInfo> roots_;
    std::map<u32, FnState> fns_;
    std::vector<u32> queue_;
    size_t qhead_ = 0;
    std::set<u32> indirect_targets_;
    std::map<u32, u32> ranges_;
    bool ranges_dirty_ = true;
};

}  // namespace

Inventory discover(const Image& image, const Inventory* prior, const rt::Trace* trace) {
    Discoverer d(image);
    d.add_root(image.entry, FnSource::Static, "");
    for (const Symbol& s : image.symtab) {
        if (s.func) d.add_root(s.addr, FnSource::Symtab, s.name);
    }
    if (prior) {
        for (const Function& f : prior->functions) {
            d.add_root(f.entry, f.source, f.name);
            for (const u32 b : f.blocks) d.add_seed_block(f.entry, b);
        }
    }
    d.drain_queue();
    d.prologue_pass();
    if (trace) d.trace_pass(*trace);
    Inventory fresh = d.finish();
    return prior ? inventory_merge(*prior, fresh) : fresh;
}

std::string discover_summary(const Inventory& inv) {
    size_t by_source[3] = {0, 0, 0};
    size_t blocks = 0;
    for (const Function& f : inv.functions) {
        ++by_source[static_cast<u8>(f.source) % 3];
        blocks += f.blocks.size();
    }
    char buf[192];
    std::snprintf(buf, sizeof buf,
                  "functions=%zu (symtab=%zu static=%zu trace=%zu) blocks=%zu indirect_targets=%zu vu_programs=%zu",
                  inv.functions.size(), by_source[0], by_source[1], by_source[2], blocks, inv.indirect_targets.size(),
                  inv.vu_programs.size());
    return buf;
}

}  // namespace recomp
