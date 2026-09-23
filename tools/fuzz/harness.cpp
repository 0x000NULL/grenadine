// Batch harness: lay out -> lift (stage 3) -> emit (stage 4) -> compile with game.cmake's flags
// into a shared object -> dlopen -> run every case translated (rt::run, translate on) and
// interpreted (rt::run, translate off) from the same state -> compare.
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#include "emit/emit.h"
#include "fuzz.h"
#include "ingest/ingest.h"
#include "lift/r5900/decode.h"
#include "lift/r5900/lift.h"
#include "recomp/abi.h"
#include "recomp/dispatch.h"
#include "recomp/trace.h"

namespace recomp::fuzz {

namespace fs = std::filesystem;
using rt::Ctx;

namespace {

// The code-generation flags of cmake/game.cmake's recomp_game() (a Release build: CMake's
// -DNDEBUG, then the target's -O2 which wins over -O3), plus -fPIC -fno-gnu-unique for the
// shared object.
// check_game_flags() refuses to run if game.cmake stops carrying any of the game-specific ones.
const char* const kGameFlags[] = {
    "-O2", "-fno-strict-aliasing", "-ffp-contract=off", "-frounding-math", "-fno-fast-math", "-Wall", "-Wextra",
    "-Wno-unused-parameter", "-Wno-unused-variable", "-Wno-unused-label", "-fno-exceptions", "-fno-rtti", "-msse4.1",
};

bool check_game_flags(const fs::path& root, std::string& error) {
    std::ifstream f(root / "cmake" / "game.cmake", std::ios::binary);
    if (!f) {
        error = "cannot read " + (root / "cmake" / "game.cmake").string();
        return false;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    for (const char* flag : kGameFlags) {
        if (text.find(flag) == std::string::npos) {
            error = std::string("cmake/game.cmake no longer passes ") + flag +
                    ": update kGameFlags in tools/fuzz/harness.cpp to the game's flags";
            return false;
        }
    }
    if (text.find("CMAKE_CXX_STANDARD 20") == std::string::npos) {
        error = "cmake/game.cmake no longer sets CMAKE_CXX_STANDARD 20: update tools/fuzz/harness.cpp";
        return false;
    }
    return true;
}

/// Emitted functions per unity bundle: large enough to amortize the header, small enough that
/// the compiler stays linear and the `jobs` processes stay busy.
constexpr std::size_t kBundleFns = 100;

struct Job {
    std::vector<std::string> argv;
    fs::path log;
};

/// Runs `jobs` with at most `parallel` children at a time; stdout+stderr of each go to its log.
bool run_jobs(const std::vector<Job>& jobs, int parallel, std::string& error) {
    std::size_t next = 0;
    int running = 0;
    bool ok = true;
    std::vector<std::pair<pid_t, std::size_t>> kids;
    while (next < jobs.size() || running > 0) {
        while (ok && running < parallel && next < jobs.size()) {
            const Job& j = jobs[next];
            const pid_t pid = fork();
            if (pid < 0) {
                error = "fork failed";
                ok = false;
                break;
            }
            if (pid == 0) {
                const int fd = open(j.log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (fd >= 0) {
                    dup2(fd, 1);
                    dup2(fd, 2);
                    close(fd);
                }
                std::vector<char*> argv;
                for (const std::string& a : j.argv) argv.push_back(const_cast<char*>(a.c_str()));
                argv.push_back(nullptr);
                execvp(argv[0], argv.data());
                _exit(127);
            }
            kids.emplace_back(pid, next);
            ++next;
            ++running;
        }
        if (running == 0) break;
        int status = 0;
        const pid_t done = waitpid(-1, &status, 0);
        if (done < 0) {
            error = "waitpid failed";
            return false;
        }
        --running;
        for (const auto& k : kids) {
            if (k.first != done) continue;
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                std::ifstream lf(jobs[k.second].log, std::ios::binary);
                std::stringstream ss;
                ss << lf.rdbuf();
                std::string log = ss.str();
                if (log.size() > 4000) log = log.substr(0, 4000) + "\n...";
                if (ok) error = "command failed: " + jobs[k.second].argv[0] + " ... (" + jobs[k.second].log.string() + ")\n" + log;
                ok = false;
            }
        }
    }
    return ok;
}

// Hang guard: a case that never stops (a translated/interpreted control-flow divergence) is
// reported with its origin and the process exits 3.
const char* g_current_case = nullptr;
int g_report_fd = 2;
void on_alarm(int) {
    const char msg[] = "recomp_fuzz: HANG (no exit within 20 s) in case: ";
    ssize_t w = write(g_report_fd, msg, sizeof msg - 1);
    if (g_current_case) w = write(g_report_fd, g_current_case, std::strlen(g_current_case));
    w = write(g_report_fd, "\n", 1);
    (void)w;
    _exit(3);
}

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

}  // namespace

Batch::Batch(const Options& opts, std::string name) : opts_(opts), name_(std::move(name)) {}

Batch::~Batch() {
    if (so_) {
        dlclose(so_);
        // A library that cannot be unloaded (e.g. an STB_GNU_UNIQUE symbol) would pin every batch
        // in memory; with unique file names it could never run stale code, but fail loudly anyway.
        if (void* still = dlopen(so_path_.c_str(), RTLD_NOW | RTLD_NOLOAD)) {
            dlclose(still);
            std::fprintf(opts_.report, "recomp_fuzz: %s stayed loaded after dlclose\n", so_path_.c_str());
            std::abort();
        }
    }
    rt::ctx_destroy(a_);
    rt::ctx_destroy(b_);
    if (!opts_.keep && !dir_.empty()) {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
}

bool Batch::build(std::vector<Case>& cases) {
    cases_ = &cases;
    const auto t0 = std::chrono::steady_clock::now();
    if (!check_game_flags(opts_.root, error_)) return false;
    if (cases.empty() || cases.size() > kMaxBatch) {
        error_ = fmt("batch of %zu cases (1..%u allowed)", cases.size(), kMaxBatch);
        return false;
    }
    dir_ = opts_.out / name_;
    std::error_code ec;
    fs::remove_all(dir_, ec);
    fs::create_directories(dir_, ec);
    if (ec) {
        error_ = "cannot create " + dir_.string();
        return false;
    }

    // One executable segment holding every case at its slot.
    Image img;
    img.title = name_;
    img.entry = kCodeBase;
    Segment seg;
    seg.vaddr = kCodeBase;
    seg.flags = 5;  // R|X
    seg.memsz = seg.filesz = static_cast<u32>(cases.size()) * kSlotBytes;
    seg.bytes.assign(seg.memsz, 0);
    std::vector<std::vector<u32>> blocks(cases.size());
    for (std::size_t i = 0; i < cases.size(); ++i) {
        Case& c = cases[i];
        const u32 base = kCodeBase + static_cast<u32>(i) * kSlotBytes;
        c.words = layout(c.items, base, c.split_salt, &blocks[i]);
        if (c.words.empty() || c.words.size() > kMaxWords) {
            error_ = fmt("case %zu (%s) lays out to %zu words (1..%u allowed)", i, c.origin.c_str(), c.words.size(), kMaxWords);
            return false;
        }
        std::memcpy(seg.bytes.data() + i * kSlotBytes, c.words.data(), c.words.size() * 4);
    }
    img.segments.push_back(seg);

    // Stage 3: every case must lift (the generator never produces what the lifter refuses).
    std::vector<ir::IrFunction> fns;
    ir_text_.assign(cases.size(), std::string());
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const u32 base = kCodeBase + static_cast<u32>(i) * kSlotBytes;
        ir::LiftInput in;
        in.entry = base;
        in.end = base + static_cast<u32>(cases[i].words.size()) * 4u;
        in.name = fmt("case_%zu", i);
        for (u32 blk : blocks[i]) {
            if (blk > in.entry && blk < in.end) in.blocks.push_back(blk);
        }
        ir::IrFunction fn = r5900::lift(img, in, ir::LiftOptions{});
        ir_text_[i] = r5900::ir_to_text(fn);
        if (!fn.liftable) {
            error_ = "case " + cases[i].origin + " is not liftable (" + fn.reason + "): generator bug\n" + ir_text_[i];
            return false;
        }
        fns.push_back(std::move(fn));
    }

    // Stage 4, exactly as `recomp build` runs it. The image passed here only feeds image.cpp,
    // which the harness does not compile (it loads the code itself), so it stays empty.
    Image empty;
    empty.title = name_;
    emit::EmitOptions eo;
    eo.out_dir = dir_;
    eo.title = name_;
    const emit::EmitResult er = emit::emit(empty, fns, eo);
    if (!er.ok) {
        error_ = "emit failed: " + er.error;
        return false;
    }

    // Unity bundles of the emitted TUs (each TU is self-contained; repeated namespace aliases and
    // using-declarations are legal), so a batch costs `jobs` compiler processes, not one per case.
    const std::size_t nbundles = std::min<std::size_t>(
        cases.size(), std::max<std::size_t>(static_cast<std::size_t>(opts_.jobs), (cases.size() + kBundleFns - 1) / kBundleFns));
    std::vector<std::string> bundles(nbundles);
    for (std::size_t i = 0; i < fns.size(); ++i) {
        bundles[i % nbundles] += "#include \"gen/" + emit::function_symbol(fns[i].entry) + ".cpp\"\n";
    }
    // Headers: the snapshot taken when this binary was linked (tools/fuzz/CMakeLists.txt), so a
    // tree edited during a run cannot change what the batch is compiled against.
    fs::path inc = opts_.root;
#ifdef RECOMP_FUZZ_SNAPSHOT
    if (fs::is_directory(fs::path(RECOMP_FUZZ_SNAPSHOT) / "runtime" / "include")) inc = RECOMP_FUZZ_SNAPSHOT;
#endif
    std::vector<Job> jobs;
    std::vector<std::string> objs;
    auto compile = [&](const fs::path& src, const std::string& stem) {
        Job j;
        j.argv = {"g++", "-std=c++20", "-DNDEBUG"};
        for (const char* f : kGameFlags) j.argv.push_back(f);
        j.argv.push_back("-fPIC");
        // Inline variables / static locals would otherwise be STB_GNU_UNIQUE, which makes the
        // object impossible to dlclose (symbol binding only; the generated code is unchanged).
        j.argv.push_back("-fno-gnu-unique");
        j.argv.push_back("-I" + (inc / "runtime" / "include").string());
        j.argv.push_back("-I" + (inc / "platforms" / "ps2" / "include").string());
        j.argv.push_back("-I" + (inc / "src").string());
        j.argv.push_back("-I" + dir_.string());
        j.argv.push_back("-c");
        j.argv.push_back(src.string());
        j.argv.push_back("-o");
        j.argv.push_back((dir_ / (stem + ".o")).string());
        j.log = dir_ / (stem + ".log");
        objs.push_back((dir_ / (stem + ".o")).string());
        jobs.push_back(std::move(j));
    };
    for (std::size_t k = 0; k < nbundles; ++k) {
        const fs::path src = dir_ / fmt("bundle_%zu.cpp", k);
        std::ofstream(src, std::ios::binary) << bundles[k];
        compile(src, fmt("bundle_%zu", k));
    }
    compile(dir_ / "gen" / "dispatch_table.cpp", "dispatch_table");
    {
        // ABI guard: the batch reports the Ctx layout and ABI version it was compiled against.
        const fs::path src = dir_ / "abi_check.cpp";
        std::ofstream(src, std::ios::binary)
            << "#include \"recomp/abi.h\"\n#include \"recomp/ctx.h\"\n"
               "extern \"C\" const unsigned long recomp_fuzz_ctx_size = sizeof(recomp::rt::Ctx);\n"
               "extern \"C\" const unsigned recomp_fuzz_abi = recomp::rt::kAbiVersion;\n";
        compile(src, "abi_check");
    }
    if (!run_jobs(jobs, opts_.jobs, error_)) return false;
    Job ld;
    static unsigned serial = 0;  // a fresh path per batch: dlopen never hands back an old library
    so_path_ = dir_ / fmt("batch_%u.so", serial++);
    ld.argv = {"g++", "-shared", "-Wl,-Bsymbolic", "-o", so_path_.string()};
    for (const std::string& o : objs) ld.argv.push_back(o);
    ld.log = dir_ / "link.log";
    if (!run_jobs({ld}, 1, error_)) return false;
    // A compiler warning in generated code is an emitter bug report (game.cmake); surface it.
    for (const Job& j : jobs) {
        std::ifstream lf(j.log, std::ios::binary);
        std::stringstream ss;
        ss << lf.rdbuf();
        const std::string log = ss.str();
        if (log.find("warning:") != std::string::npos) {
            ++warnings_;
            std::fprintf(opts_.report, "recomp_fuzz: compiler warning in generated code (%s):\n%.2000s\n",
                         j.log.string().c_str(), log.c_str());
        }
    }

    so_ = dlopen(so_path_.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!so_) {
        error_ = std::string("dlopen: ") + dlerror();
        return false;
    }
    {
        const auto* size = static_cast<const unsigned long*>(dlsym(so_, "recomp_fuzz_ctx_size"));
        const auto* abi = static_cast<const unsigned*>(dlsym(so_, "recomp_fuzz_abi"));
        if (!size || !abi || *size != sizeof(Ctx) || *abi != rt::kAbiVersion) {
            error_ = fmt("batch compiled against a different runtime ABI (sizeof(Ctx) %lu, ABI %u; this fuzzer: %zu, %u): "
                         "rebuild recomp_fuzz", size ? *size : 0ul, abi ? *abi : 0u, sizeof(Ctx), rt::kAbiVersion);
            return false;
        }
    }
    table_ = dlsym(so_, "g_recomp_entries");
    if (!table_) {
        error_ = std::string("dlsym g_recomp_entries: ") + dlerror();
        return false;
    }

    a_ = rt::ctx_create();
    b_ = rt::ctx_create();
    if (!a_ || !b_) {
        error_ = "out of memory";
        return false;
    }
    std::memcpy(a_->ram + kCodeBase, seg.bytes.data(), seg.bytes.size());
    std::memcpy(b_->ram + kCodeBase, seg.bytes.data(), seg.bytes.size());
    signal(SIGALRM, on_alarm);
    g_report_fd = fileno(opts_.report);
    compile_s_ = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return true;
}

Outcome Batch::run(std::size_t i, const State& state) {
    const Case& c = (*cases_)[i];
    const u32 entry = kCodeBase + static_cast<u32>(i) * kSlotBytes;
    const auto& table = *static_cast<const rt::EntryTable*>(table_);
    Outcome o;
    rt::Trace trace;
    g_current_case = c.origin.c_str();
    alarm(20);
    apply_state(state, a_);
    a_->pc = entry;
    a_->trace = &trace;
    o.exit_translated = rt::run(a_, table, true);
    a_->trace = nullptr;
    apply_state(state, b_);
    b_->pc = entry;
    o.exit_interp = rt::run(b_, table, false);
    alarm(0);
    g_current_case = nullptr;
    o.cycles_translated = trace.cycles_translated;
    o.cycles_total = trace.cycles_total - state.ctx.cycles;  // the start state's clock is random
    o.diff = compare(a_, b_, 12, &o.field_class);
    o.equal = o.diff.empty();
    return o;
}

std::string Batch::ram_check() {
    if (!a_ || !b_) return {};
    if (std::memcmp(a_->ram, b_->ram, rt::kRamSize) == 0) return {};
    u32 i = 0;
    while (a_->ram[i] == b_->ram[i]) ++i;
    return fmt("RAM differs at 0x%08x (translated %02x, interp %02x): a case wrote outside its compared windows", i,
               a_->ram[i], b_->ram[i]);
}

std::string Batch::disasm(std::size_t i) const { return i < ir_text_.size() ? ir_text_[i] : std::string(); }

void case_state(const Case& c, State& s) {
    if (c.fixed) {
        std::memcpy(static_cast<void*>(&s), c.fixed.get(), sizeof(State));
        return;
    }
    Rng r(c.state_seed);
    make_state(r, s);
}

// ------------------------------------------------------------------------------- case files
namespace {

void items_to_text(const std::vector<Item>& items, std::string& o) {
    for (const Item& it : items) {
        auto pre = [&]() {
            std::string s;
            for (u32 p : it.pre) s += fmt(" %08x", p);
            return s;
        };
        const std::string tgt = it.target >= kEnd - 1 ? std::string("end") : fmt("%d", it.target);
        const std::string ord = it.ord >= kEnd - 1 ? std::string("end") : fmt("%d", it.ord);
        switch (it.kind) {
        case ItemKind::Plain:
            o += fmt("P %s %08x\n", ord.c_str(), it.word);
            break;
        case ItemKind::Mem:
            o += fmt("M %s %08x", ord.c_str(), it.word) + pre() + "\n";
            break;
        case ItemKind::ExitStore:
            o += fmt("X %s %08x", ord.c_str(), it.word) + pre() + "\n";
            break;
        case ItemKind::Branch:
            o += fmt("B %s %s %08x %08x", ord.c_str(), tgt.c_str(), it.word, it.slot) + pre() + "\n";
            break;
        case ItemKind::JumpReg:
            o += fmt("R %s %s %u %08x %08x", ord.c_str(), tgt.c_str(), unsigned(it.reg), it.word, it.slot) + pre() + "\n";
            break;
        case ItemKind::Loop:
            o += fmt("L %s %u %u %08x %08x %zu\n", ord.c_str(), unsigned(it.reg), unsigned(it.iters), it.close, it.slot,
                     it.body.size());
            items_to_text(it.body, o);
            break;
        }
    }
}

bool parse_u32(const std::string& s, u32& v) {
    if (s.empty() || s.size() > 8) return false;
    char* end = nullptr;
    const unsigned long x = std::strtoul(s.c_str(), &end, 16);
    if (*end) return false;
    v = static_cast<u32>(x);
    return true;
}
int parse_ord(const std::string& s) { return s == "end" ? kEnd - 1 : std::atoi(s.c_str()); }

bool items_from_lines(const std::vector<std::vector<std::string>>& lines, std::size_t& at, std::size_t count,
                      std::vector<Item>& out, std::string& error) {
    while (at < lines.size() && out.size() < count) {
        const std::vector<std::string>& t = lines[at++];
        Item it;
        auto bad = [&]() {
            std::string l;
            for (const std::string& s : t) l += s + " ";
            error = "bad code line: " + l;
            return false;
        };
        if (t.size() < 3) return bad();
        const std::string& k = t[0];
        it.ord = parse_ord(t[1]);
        std::size_t p = 2;
        if (k == "P" || k == "M" || k == "X") {
            it.kind = k == "P" ? ItemKind::Plain : k == "M" ? ItemKind::Mem : ItemKind::ExitStore;
            if (!parse_u32(t[p++], it.word)) return bad();
        } else if (k == "B" || k == "R") {
            it.kind = k == "B" ? ItemKind::Branch : ItemKind::JumpReg;
            if (t.size() < (k == "B" ? 5u : 6u)) return bad();
            it.target = t[p] == "end" ? kEnd : std::atoi(t[p].c_str());
            ++p;
            if (k == "R") it.reg = static_cast<u8>(std::atoi(t[p++].c_str()));
            if (!parse_u32(t[p++], it.word) || !parse_u32(t[p++], it.slot)) return bad();
        } else if (k == "L") {
            it.kind = ItemKind::Loop;
            if (t.size() != 7) return bad();
            it.reg = static_cast<u8>(std::atoi(t[2].c_str()));
            it.iters = static_cast<u8>(std::atoi(t[3].c_str()));
            if (!parse_u32(t[4], it.close) || !parse_u32(t[5], it.slot)) return bad();
            const std::size_t n = static_cast<std::size_t>(std::atoi(t[6].c_str()));
            if (!items_from_lines(lines, at, n, it.body, error)) return false;
            if (it.body.size() != n) return bad();
            p = t.size();
        } else {
            return bad();
        }
        for (; p < t.size(); ++p) {
            u32 w = 0;
            if (!parse_u32(t[p], w)) return bad();
            it.pre.push_back(w);
        }
        out.push_back(std::move(it));
    }
    return true;
}

std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> t;
    std::istringstream is(s);
    std::string w;
    while (is >> w) t.push_back(w);
    return t;
}

}  // namespace

std::string case_to_text(const Case& c, const State& s, const std::string& comment, const std::string& disasm) {
    std::string o;
    o += "# recomp_fuzz case (tools/fuzz, DECISIONS.md #17). Replayed by the fuzz_regress ctest:\n";
    o += "#   recomp_fuzz --replay tests/unit/fuzz_regress --out <dir>\n";
    o += "# origin: " + c.origin + "\n";
    // Everything between the origin line and the disassembly is the case's note (case_from_text
    // reads it back into Case::note, so `--replay --rewrite` keeps it).
    std::istringstream cs(comment);
    for (std::string l; std::getline(cs, l);) o += "# " + l + "\n";
    o += "#\n# lifted at 0x00100000:\n";
    std::istringstream ds(disasm);
    for (std::string l; std::getline(ds, l);) o += "#   " + l + "\n";
    o += "code\n";
    if (c.split_salt) o += fmt("S %08x\n", c.split_salt);  // extra inventory block starts
    items_to_text(c.items, o);
    o += "state\n";
    o += state_to_text(s);
    o += "end\n";
    return o;
}

bool case_from_text(const std::string& text, Case& c, std::string& error) {
    std::istringstream is(text);
    std::vector<std::vector<std::string>> code;
    std::vector<std::string> state;
    int section = 0;  // 0 header, 1 code, 2 state, 3 done
    int note = 0;     // 0 before "# origin:", 1 in the note, 2 after it
    c.note.clear();
    for (std::string l; std::getline(is, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (section == 0 && l.rfind("# origin: ", 0) == 0) {
            c.origin = l.substr(10);
            note = 1;
            continue;
        }
        if (section == 0 && note == 1 && l.rfind("#", 0) == 0) {
            if (l == "#" || l.rfind("# lifted at", 0) == 0) {
                note = 2;
            } else {
                c.note += (l.size() > 2 ? l.substr(2) : std::string()) + "\n";
            }
            continue;
        }
        if (l.empty() || l[0] == '#') continue;
        if (l == "code") {
            section = 1;
        } else if (l == "state") {
            section = 2;
        } else if (l == "end") {
            section = 3;
        } else if (section == 1 && l.rfind("S ", 0) == 0) {
            u32 salt = 0;
            if (!parse_u32(l.substr(2), salt)) {
                error = "bad split line: " + l;
                return false;
            }
            c.split_salt = salt;
        } else if (section == 1) {
            code.push_back(split_ws(l));
        } else if (section == 2) {
            state.push_back(l);
        } else {
            error = "unexpected line: " + l;
            return false;
        }
    }
    if (section != 3) {
        error = "missing 'end'";
        return false;
    }
    std::size_t at = 0;
    c.items.clear();
    if (!items_from_lines(code, at, static_cast<std::size_t>(-1), c.items, error)) return false;
    if (c.items.empty()) {
        error = "no code";
        return false;
    }
    auto st = std::shared_ptr<State>(new_state().release());
    if (!state_from_text(state, *st, error)) return false;
    c.fixed = st;
    return true;
}

}  // namespace recomp::fuzz
