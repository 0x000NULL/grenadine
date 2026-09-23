// Start states, the full-Ctx comparison and the text form of both (case files).
#include <cinttypes>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "fuzz.h"
#include "ps2/r5900_ops.h"

namespace recomp::fuzz {

using rt::Ctx;

// Every field appended to Ctx must be added to compare() and to the text form below; this fails
// to compile until it is (the last field is vu1_mem).
static_assert(sizeof(Ctx) == ((offsetof(Ctx, vu1_mem) + sizeof(Ctx::vu1_mem) + 15u) / 16u) * 16u,
              "rt::Ctx grew: add the new field to tools/fuzz/state.cpp (compare, state_to_text, state_from_text)");

namespace {

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    const int n = std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    if (n < 0) return {};
    return std::string(buf, static_cast<std::size_t>(n) < sizeof buf ? static_cast<std::size_t>(n) : sizeof buf - 1);
}

// ---------------------------------------------------------------------- biased operand values
const u32 kEdges32[] = {
    0x00000000u, 0x00000001u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u, 0x80000001u, 0x7FFFFFFEu, 0x00000002u,
    0xFFFFFFFEu, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x00800000u,
    0x80800000u, 0x007FFFFFu, 0x807FFFFFu, 0x7FC00000u, 0x7F800001u, 0x40000000u, 0x4B000000u, 0xCF000000u,
    0x4F000000u, 0x3F000000u, 0x0000FFFFu, 0xFFFF0000u, 0x00008000u, 0xFFFF8000u, 0x00007FFFu, 0x00000080u,
    0x0000007Fu, 0x000000FFu, 0x00000010u, 0x0000001Fu, 0x00000020u, 0x3F7FFFFFu, 0x00000003u, 0xC0000000u,
};

u32 val32(Rng& r) {
    const u32 k = r.below(100);
    if (k < 30) return kEdges32[r.below(sizeof kEdges32 / sizeof kEdges32[0])];
    if (k < 52) {  // float-looking: moderate exponents, occasionally the 0 / 0xFF extremes
        const u32 e = r.chance(8) ? (r.chance(50) ? 0u : 0xFFu) : 100u + r.below(56);
        return (r.below(2) << 31) | (e << 23) | (r.u32v() & 0x7FFFFFu);
    }
    if (k < 62) return static_cast<u32>(static_cast<s32>(r.below(33)) - 16);
    return r.u32v();
}
u64 val64(Rng& r) {
    const u32 k = r.below(100);
    if (k < 35) return ps2::ops::sext32(val32(r));
    if (k < 55) return (static_cast<u64>(val32(r)) << 32) | val32(r);
    if (k < 62) return r.chance(50) ? 0x8000000000000000ull : 0x7FFFFFFFFFFFFFFFull;
    return r.next();
}
u128 val128(Rng& r) {
    u128 v;
    if (r.chance(50)) {
        v.d[0] = val64(r);
        v.d[1] = r.chance(30) ? 0 : val64(r);
    } else {
        for (u32& w : v.w) w = val32(r);
    }
    return v;
}
void fill(Rng& r, u8* p, std::size_t n) {
    for (std::size_t i = 0; i + 4 <= n; i += 4) {
        const u32 v = val32(r);
        std::memcpy(p + i, &v, 4);
    }
}

// ------------------------------------------------------------------------------ comparison
struct Diff {
    std::string out;
    std::string first_class;
    int lines = 0;
    int max_lines;
    int count = 0;
    void add(const char* cls, const std::string& text) {
        if (count++ == 0) first_class = cls;
        if (lines < max_lines) {
            out += text;
            out += '\n';
            ++lines;
        }
    }
};

void cmp32(Diff& d, const char* name, int idx, u32 a, u32 b) {
    if (a == b) return;
    d.add(name, idx < 0 ? fmt("%s: translated %08x interp %08x", name, a, b)
                        : fmt("%s[%d]: translated %08x interp %08x", name, idx, a, b));
}
void cmp64(Diff& d, const char* name, int idx, u64 a, u64 b) {
    if (a == b) return;
    d.add(name, idx < 0 ? fmt("%s: translated %016" PRIx64 " interp %016" PRIx64, name, a, b)
                        : fmt("%s[%d]: translated %016" PRIx64 " interp %016" PRIx64, name, idx, a, b));
}
void cmp128(Diff& d, const char* name, int idx, const u128& a, const u128& b) {
    if (a.d[0] == b.d[0] && a.d[1] == b.d[1]) return;
    const std::string n = idx < 0 ? std::string(name) : fmt("%s[%d]", name, idx);
    d.add(name, fmt("%s: translated %016" PRIx64 "_%016" PRIx64 " interp %016" PRIx64 "_%016" PRIx64, n.c_str(), a.d[1],
                    a.d[0], b.d[1], b.d[0]));
}
void cmpbytes(Diff& d, const char* name, u32 base, const u8* a, const u8* b, std::size_t n) {
    if (std::memcmp(a, b, n) == 0) return;
    std::size_t i = 0;
    while (a[i] == b[i]) ++i;
    std::size_t last = n - 1;
    while (a[last] == b[last]) --last;
    const std::size_t row = i & ~static_cast<std::size_t>(15);
    std::string ta, tb;
    for (std::size_t k = row; k < row + 16 && k < n; ++k) {
        ta += fmt("%02x", a[k]);
        tb += fmt("%02x", b[k]);
    }
    d.add(name, fmt("%s: bytes differ at 0x%08x..0x%08x; row 0x%08x translated %s interp %s", name,
                    static_cast<u32>(base + i), static_cast<u32>(base + last), static_cast<u32>(base + row), ta.c_str(),
                    tb.c_str()));
}

// ------------------------------------------------------------------------------ text form
std::string hex_bytes(const u8* p, std::size_t n) {
    std::string s;
    for (std::size_t i = 0; i < n; ++i) s += fmt("%02x", p[i]);
    return s;
}
bool all_zero(const u8* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        if (p[i]) return false;
    }
    return true;
}
void mem_lines(std::string& out, const char* name, const u8* p, std::size_t n) {
    for (std::size_t off = 0; off < n; off += 16) {
        if (all_zero(p + off, 16)) continue;
        out += fmt("%s %04zx %s\n", name, off, hex_bytes(p + off, 16).c_str());
    }
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> t;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) ++i;
        std::size_t j = i;
        while (j < s.size() && s[j] != ' ' && s[j] != '\t' && s[j] != '\r') ++j;
        if (j > i) t.push_back(s.substr(i, j - i));
        i = j;
    }
    return t;
}
bool parse_hex(const std::string& s, u64& v) {
    if (s.empty() || s.size() > 16) return false;
    v = 0;
    for (char c : s) {
        v <<= 4;
        if (c >= '0' && c <= '9') v |= static_cast<u64>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<u64>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= static_cast<u64>(c - 'A' + 10);
        else return false;
    }
    return true;
}
bool parse_mem(const std::vector<std::string>& t, u8* p, std::size_t n) {
    u64 off = 0;
    if (t.size() != 3 || !parse_hex(t[1], off) || off + 16 > n || t[2].size() != 32) return false;
    for (std::size_t i = 0; i < 16; ++i) {
        u64 b = 0;
        if (!parse_hex(t[2].substr(2 * i, 2), b)) return false;
        p[off + i] = static_cast<u8>(b);
    }
    return true;
}

}  // namespace

std::unique_ptr<State> new_state() {
    auto s = std::make_unique<State>();
    std::memset(static_cast<void*>(s.get()), 0, sizeof(State));
    return s;
}

void make_state(Rng& r, State& s) {
    std::memset(static_cast<void*>(&s), 0, sizeof(State));
    Ctx& c = s.ctx;
    for (int i = 1; i < 32; ++i) c.gpr[i] = val128(r);
    c.hi = val128(r);
    c.lo = val128(r);
    c.sa = r.chance(50) ? ps2::ops::mtsa(r.u32v()) : ps2::ops::mtsah(r.u32v(), 0);
    // Status: mostly the kernel/user modes and interrupt bits a program runs with; sometimes junk.
    static const u32 kStatus[] = {0x00000000u, 0x00010001u, 0x70030C13u, 0x00000002u, 0x00000004u, 0x00000008u,
                                  0x00000010u, 0x00000018u, 0x00010011u};
    c.cop0_status = r.chance(80) ? kStatus[r.below(sizeof kStatus / sizeof kStatus[0])] : r.u32v();
    c.cop0_cause = r.chance(50) ? 0u : r.u32v();
    c.cop0_epc = r.u32v();
    c.cop0_count_bias = r.u32v();
    for (u32& f : c.fpr) f = val32(r);
    c.fcr31 = ps2::ops::ctc1(0, 31, r.chance(50) ? 0u : r.u32v());
    c.acc = val32(r);
    c.cycles = r.chance(10) ? 0u : (r.next() & 0xFFFFFFFFFFull);
    for (int i = 1; i < 32; ++i) {
        for (u32& w : c.vf[i].w) w = val32(r);
    }
    for (u32& w : c.vacc.w) w = val32(r);
    for (int i = 1; i < 16; ++i) c.vi[i] = r.chance(30) ? r.below(8) : r.below(0x10000);
    c.vi[ps2::ops::kViStatus] = r.below(0x1000);
    c.vi[ps2::ops::kViMac] = r.below(0x10000);
    c.vi[ps2::ops::kViClip] = r.below(0x1000000);
    c.vi[ps2::ops::kViR] = r.u32v() & ps2::ops::kVuRMask;
    c.vi[ps2::ops::kViI] = val32(r);
    c.vi[ps2::ops::kViQ] = val32(r);
    c.vi[ps2::ops::kViCmsar0] = r.below(0x10000);
    c.vi[ps2::ops::kViCmsar1] = r.below(0x10000);
    c.vi[ps2::ops::kViVpuStat] = r.chance(10) ? 1u : 0u;  // BC2x input; VU0 is idle at M1
    fill(r, c.vu0_mem, sizeof c.vu0_mem);
    fill(r, c.vu0_micro, sizeof c.vu0_micro);
    for (u32 reg : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 8u, 10u, 11u, 16u, 23u, 24u, 28u, 29u, 30u}) c.cop0_regs[reg] = r.u32v();
    // PCCR: often counting processor cycles (event 1) in some mode, so the lazy sync matters.
    if (r.chance(60)) {
        c.cop0_pccr = ps2::ops::kPccrCte | (1u << 5) | (1u << 15) | (r.below(16) << 1) | (r.below(16) << 11);
    } else {
        c.cop0_pccr = r.u32v() & ps2::ops::kPccrWritable;
    }
    c.cop0_pcr0 = r.u32v();
    c.cop0_pcr1 = r.u32v();
    c.cop0_perf_sync = c.cycles - (r.chance(50) ? 0u : r.below(1000));
    fill(r, s.win, sizeof s.win);
    fill(r, s.spr, sizeof s.spr);
}

void apply_state(const State& s, Ctx* ctx) {
    u8* ram = ctx->ram;
    u8* spr = ctx->spr;
    std::memcpy(static_cast<void*>(ctx), &s.ctx, sizeof(Ctx));
    ctx->ram = ram;
    ctx->spr = spr;
    ctx->trace = nullptr;
    std::memcpy(ram + kWinBase, s.win, sizeof s.win);
    std::memcpy(spr, s.spr, sizeof s.spr);
}

std::string compare(const Ctx* a, const Ctx* b, int max_lines, std::string* field_class) {
    Diff d;
    d.max_lines = max_lines;
    for (int i = 0; i < 32; ++i) cmp128(d, "gpr", i, a->gpr[i], b->gpr[i]);
    cmp128(d, "hi", -1, a->hi, b->hi);
    cmp128(d, "lo", -1, a->lo, b->lo);
    cmp32(d, "pc", -1, a->pc, b->pc);
    cmp32(d, "sa", -1, a->sa, b->sa);
    cmp32(d, "cop0_status", -1, a->cop0_status, b->cop0_status);
    cmp32(d, "cop0_cause", -1, a->cop0_cause, b->cop0_cause);
    cmp32(d, "cop0_epc", -1, a->cop0_epc, b->cop0_epc);
    cmp32(d, "cop0_count_bias", -1, a->cop0_count_bias, b->cop0_count_bias);
    for (int i = 0; i < 32; ++i) cmp32(d, "fpr", i, a->fpr[i], b->fpr[i]);
    cmp32(d, "fcr31", -1, a->fcr31, b->fcr31);
    cmp32(d, "acc", -1, a->acc, b->acc);
    cmp64(d, "cycles", -1, a->cycles, b->cycles);
    cmp32(d, "pending_irq", -1, a->pending_irq, b->pending_irq);
    cmp32(d, "exit_code", -1, static_cast<u32>(a->exit_code), static_cast<u32>(b->exit_code));
    cmp32(d, "exited", -1, a->exited, b->exited);
    for (int i = 0; i < 32; ++i) cmp128(d, "vf", i, a->vf[i], b->vf[i]);
    cmp128(d, "vacc", -1, a->vacc, b->vacc);
    for (int i = 0; i < 32; ++i) cmp32(d, "vi", i, a->vi[i], b->vi[i]);
    cmpbytes(d, "vu0_mem", 0x11004000u, a->vu0_mem, b->vu0_mem, sizeof a->vu0_mem);
    cmp32(d, "handover", -1, a->handover, b->handover);
    for (int i = 0; i < 32; ++i) cmp32(d, "cop0_regs", i, a->cop0_regs[i], b->cop0_regs[i]);
    cmp32(d, "cop0_pccr", -1, a->cop0_pccr, b->cop0_pccr);
    cmp32(d, "cop0_pcr0", -1, a->cop0_pcr0, b->cop0_pcr0);
    cmp32(d, "cop0_pcr1", -1, a->cop0_pcr1, b->cop0_pcr1);
    cmp64(d, "cop0_perf_sync", -1, a->cop0_perf_sync, b->cop0_perf_sync);
    cmpbytes(d, "vu0_micro", 0x11000000u, a->vu0_micro, b->vu0_micro, sizeof a->vu0_micro);
    cmpbytes(d, "vu1_micro", 0x11008000u, a->vu1_micro, b->vu1_micro, sizeof a->vu1_micro);
    cmpbytes(d, "vu1_mem", 0x1100C000u, a->vu1_mem, b->vu1_mem, sizeof a->vu1_mem);
    cmpbytes(d, "ram_window", kWinBase, a->ram + kWinBase, b->ram + kWinBase, kWinSize);
    cmpbytes(d, "spr", 0x70000000u, a->spr, b->spr, rt::kSprSize);
    if (field_class) *field_class = d.first_class;
    if (d.count > d.lines) d.out += fmt("(%d more differences)\n", d.count - d.lines);
    return d.out;
}

std::string state_to_text(const State& s) {
    const Ctx& c = s.ctx;
    std::string o;
    auto w128 = [&](const char* name, int idx, const u128& v) {
        if (!v.d[0] && !v.d[1]) return;
        if (idx < 0) o += fmt("%s %016" PRIx64 " %016" PRIx64 "\n", name, v.d[0], v.d[1]);
        else o += fmt("%s %d %016" PRIx64 " %016" PRIx64 "\n", name, idx, v.d[0], v.d[1]);
    };
    auto w64 = [&](const char* name, int idx, u64 v) {
        if (!v) return;
        if (idx < 0) o += fmt("%s %" PRIx64 "\n", name, v);
        else o += fmt("%s %d %" PRIx64 "\n", name, idx, v);
    };
    for (int i = 1; i < 32; ++i) w128("gpr", i, c.gpr[i]);
    w128("hi", -1, c.hi);
    w128("lo", -1, c.lo);
    w64("sa", -1, c.sa);
    w64("cop0_status", -1, c.cop0_status);
    w64("cop0_cause", -1, c.cop0_cause);
    w64("cop0_epc", -1, c.cop0_epc);
    w64("cop0_count_bias", -1, c.cop0_count_bias);
    for (int i = 0; i < 32; ++i) w64("fpr", i, c.fpr[i]);
    w64("fcr31", -1, c.fcr31);
    w64("acc", -1, c.acc);
    w64("cycles", -1, c.cycles);
    for (int i = 1; i < 32; ++i) w128("vf", i, c.vf[i]);
    w128("vacc", -1, c.vacc);
    for (int i = 0; i < 32; ++i) w64("vi", i, c.vi[i]);
    for (int i = 0; i < 32; ++i) w64("cop0_regs", i, c.cop0_regs[i]);
    w64("cop0_pccr", -1, c.cop0_pccr);
    w64("cop0_pcr0", -1, c.cop0_pcr0);
    w64("cop0_pcr1", -1, c.cop0_pcr1);
    w64("cop0_perf_sync", -1, c.cop0_perf_sync);
    mem_lines(o, "vu0_mem", c.vu0_mem, sizeof c.vu0_mem);
    mem_lines(o, "vu0_micro", c.vu0_micro, sizeof c.vu0_micro);
    mem_lines(o, "vu1_micro", c.vu1_micro, sizeof c.vu1_micro);
    mem_lines(o, "vu1_mem", c.vu1_mem, sizeof c.vu1_mem);
    mem_lines(o, "win", s.win, sizeof s.win);
    mem_lines(o, "spr", s.spr, sizeof s.spr);
    return o;
}

bool state_from_text(const std::vector<std::string>& lines, State& s, std::string& error) {
    std::memset(static_cast<void*>(&s), 0, sizeof(State));
    Ctx& c = s.ctx;
    for (const std::string& line : lines) {
        const std::vector<std::string> t = split(line);
        if (t.empty()) continue;
        const std::string& k = t[0];
        u64 a = 0, b = 0, x = 0;
        auto bad = [&]() {
            error = "bad state line: " + line;
            return false;
        };
        auto idx = [&](int n) -> int {
            if (t.size() < 2) return -1;
            const int i = std::atoi(t[1].c_str());
            return i >= 0 && i < n ? i : -1;
        };
        if (k == "gpr" || k == "vf") {
            const int i = idx(32);
            if (i < 0 || t.size() != 4 || !parse_hex(t[2], a) || !parse_hex(t[3], b)) return bad();
            u128& v = k == "gpr" ? c.gpr[i] : c.vf[i];
            v.d[0] = a;
            v.d[1] = b;
        } else if (k == "hi" || k == "lo" || k == "vacc") {
            if (t.size() != 3 || !parse_hex(t[1], a) || !parse_hex(t[2], b)) return bad();
            u128& v = k == "hi" ? c.hi : k == "lo" ? c.lo : c.vacc;
            v.d[0] = a;
            v.d[1] = b;
        } else if (k == "fpr" || k == "vi" || k == "cop0_regs") {
            const int i = idx(32);
            if (i < 0 || t.size() != 3 || !parse_hex(t[2], x)) return bad();
            (k == "fpr" ? c.fpr : k == "vi" ? c.vi : c.cop0_regs)[i] = static_cast<u32>(x);
        } else if (k == "vu0_mem" || k == "vu0_micro" || k == "vu1_micro" || k == "vu1_mem" || k == "win" || k == "spr") {
            u8* p = k == "vu0_mem" ? c.vu0_mem : k == "vu0_micro" ? c.vu0_micro : k == "vu1_micro" ? c.vu1_micro
                  : k == "vu1_mem" ? c.vu1_mem : k == "win" ? s.win : s.spr;
            const std::size_t n = k == "vu0_mem" ? sizeof c.vu0_mem : k == "vu0_micro" ? sizeof c.vu0_micro
                                : k == "vu1_micro" ? sizeof c.vu1_micro : k == "vu1_mem" ? sizeof c.vu1_mem
                                : k == "win" ? sizeof s.win : sizeof s.spr;
            if (!parse_mem(t, p, n)) return bad();
        } else {
            if (t.size() != 2 || !parse_hex(t[1], x)) return bad();
            const u32 v = static_cast<u32>(x);
            if (k == "sa") c.sa = v;
            else if (k == "cop0_status") c.cop0_status = v;
            else if (k == "cop0_cause") c.cop0_cause = v;
            else if (k == "cop0_epc") c.cop0_epc = v;
            else if (k == "cop0_count_bias") c.cop0_count_bias = v;
            else if (k == "fcr31") c.fcr31 = v;
            else if (k == "acc") c.acc = v;
            else if (k == "cycles") c.cycles = x;
            else if (k == "cop0_pccr") c.cop0_pccr = v;
            else if (k == "cop0_pcr0") c.cop0_pcr0 = v;
            else if (k == "cop0_pcr1") c.cop0_pcr1 = v;
            else if (k == "cop0_perf_sync") c.cop0_perf_sync = x;
            else return bad();
        }
    }
    return true;
}

}  // namespace recomp::fuzz
