// recomp_fuzz: translator-vs-interpreter differential fuzzer (STATUS.md M1.8, PLAN.md stage 7b,
// DECISIONS.md #17).
//
// A case is a short guest function built from valid R5900 encodings (the decode table,
// src/lift/r5900/r5900_table.inc) plus the machine state it starts from. A batch of cases is
// lifted (stage 3) and emitted (stage 4) exactly as `recomp build` does, the emitted TUs are
// compiled with cmake/game.cmake's code-generation flags into one shared object, and every case
// then runs twice from identical state: through rt::run with the batch's dispatch table
// (translated code + dispatcher + hand-overs) and through rt::run with translation off (the
// interpreter alone). The full architectural Ctx and every byte of memory a case can reach are
// compared. Mismatches are minimized and written as replayable case files.
//
// Linux only (dlopen); it runs in the build container. Nothing here is linked into a game.
#pragma once
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "recomp/ctx.h"

namespace recomp::fuzz {

// ------------------------------------------------------------------------------ guest layout
/// Case i's code starts at kCodeBase + i * kSlotBytes (RAM, never written by a case).
inline constexpr u32 kCodeBase = 0x00100000u;
inline constexpr u32 kSlotBytes = 0x1000u;
inline constexpr u32 kMaxWords = kSlotBytes / 4u;
/// At most this many cases fit in one batch (code region inside 32 MB RAM).
inline constexpr u32 kMaxBatch = (rt::kRamSize - kCodeBase) / kSlotBytes;
/// The RAM data window loads and stores address (KUSEG/KSEG0/KSEG1 aliases all map here).
inline constexpr u32 kWinBase = 0x00080000u;
inline constexpr u32 kWinSize = 0x2000u;

// ------------------------------------------------------------------------------------ rng
/// splitmix64: deterministic, seedable, identical on every host.
struct Rng {
    u64 s;
    explicit Rng(u64 seed) : s(seed) {}
    u64 next() {
        u64 z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    u32 u32v() { return static_cast<u32>(next() >> 32); }
    /// Uniform in [0, n); n > 0.
    u32 below(u32 n) { return static_cast<u32>((next() >> 32) % n); }
    bool chance(u32 percent) { return below(100) < percent; }
};
/// Stream seed for (seed, batch, index, purpose): the code and the state of a case come from
/// independent streams so the minimizer can drop code without changing the state.
u64 stream_seed(u64 seed, u64 batch, u64 index, u64 purpose);

// ---------------------------------------------------------------------------------- state
/// Everything a case starts from. `ctx` is a full Ctx image (its ram/spr/trace pointers are
/// ignored); `win` is RAM [kWinBase, kWinBase + kWinSize) and `spr` the whole scratchpad. The rest
/// of RAM holds the batch's code (identical in both runs, never written by a case).
struct State {
    rt::Ctx ctx;
    u8 win[kWinSize];
    u8 spr[rt::kSprSize];
};
std::unique_ptr<State> new_state();
/// Random, architecturally reachable start state with operand biasing (edge values).
void make_state(Rng& r, State& s);
/// Loads `s` into `ctx` (keeps ctx's ram/spr buffers; trace off).
void apply_state(const State& s, rt::Ctx* ctx);
/// Every architectural Ctx field plus the data window and the scratchpad. Empty when equal, else
/// one line per difference (at most `max_lines`), the first being the first differing field in
/// Ctx order. `field_class` receives the first field's name without its index ("gpr", "cycles").
std::string compare(const rt::Ctx* a, const rt::Ctx* b, int max_lines, std::string* field_class);
/// Text form (the case file's state section): only non-zero fields are written.
std::string state_to_text(const State& s);
/// Parses state_to_text's lines (zeroes everything else first). False + error on bad input.
bool state_from_text(const std::vector<std::string>& lines, State& s, std::string& error);

// ---------------------------------------------------------------------------------- cases
/// One structural element of a case. Branch/jump targets name another item of the same
/// container by `ord` (or the container's end), so dropping items keeps every target valid.
enum class ItemKind : u8 {
    Plain,      // one word
    Mem,        // pre (base setup) + load/store
    Branch,     // pre (slot's base setup) + conditional branch / J / JAL + slot
    JumpReg,    // pre + lui/ori rX, target + JR/JALR + slot
    Loop,       // addiu rC, $0, n; body; addiu rC, rC, -1; bne/bnel/bgtz/bgtzl rC, top; slot
    ExitStore,  // lui rX, 0x1001; store to the debug exit port 0x1000FFF0
};
inline constexpr int kEnd = 1 << 30;  // target = the container's end

struct Item {
    ItemKind kind = ItemKind::Plain;
    int ord = 0;
    std::vector<u32> pre;
    u32 word = 0;       // Plain/Mem/ExitStore: the instruction; Branch/JumpReg: the transfer
    u32 slot = 0;       // Branch/JumpReg/Loop: the delay slot word
    int target = kEnd;  // Branch/JumpReg: ord of the target item in the same container
    u8 reg = 0;         // JumpReg: register holding the target; Loop: the counter
    u8 iters = 1;       // Loop: iteration count
    u32 close = 0;      // Loop: the closing branch (offset patched at layout)
    std::vector<Item> body;
};

struct Case {
    std::vector<Item> items;  // the last item is the terminator (break or exit store)
    std::vector<u32> words;   // laid-out code (layout(); or read from a case file)
    u64 state_seed = 0;       // state = make_state(Rng(state_seed)) unless `fixed` is set
    u32 split_salt = 0;       // non-zero: lift with extra inventory block starts (layout())
    std::shared_ptr<State> fixed;
    std::string origin;       // "seed S batch B index I" or the case file name
    std::string note;         // case files: the free-form comment (why the case exists)
};

/// Generates case (seed, batch, index): items, words and state seed.
Case generate(u64 seed, u64 batch, u64 index);
/// Lays `items` out at `base` into words (branch offsets, J targets, lui/ori pairs resolved).
/// With a non-zero `split_salt`, `blocks` receives the extra inventory block starts to lift with.
std::vector<u32> layout(const std::vector<Item>& items, u32 base, u32 split_salt = 0,
                        std::vector<u32>* blocks = nullptr);
/// Number of distinct Ops the generator can emit, and a histogram of what `c` uses.
u32 pool_op_count();
void count_ops(const std::vector<u32>& words, std::vector<u64>& histogram);

// -------------------------------------------------------------------------------- harness
struct Options {
    std::filesystem::path root;  // recomp checkout (cmake/game.cmake, runtime/, platforms/)
    std::filesystem::path out;   // work dir: batches, logs, minimized cases
    int jobs = 3;                // parallel compiler processes (build VM is shared)
    bool keep = false;           // keep batch sources/objects
    bool verbose = false;
    std::FILE* report = stderr;  // where diagnostics go (stderr itself is a per-batch log)
};

/// Outcome of running one case both ways.
struct Outcome {
    bool equal = true;
    std::string diff;         // compare() text
    std::string field_class;  // first differing field class
    int exit_translated = 0;
    int exit_interp = 0;
    u64 cycles_translated = 0;  // translated-run cycles spent in translated code
    u64 cycles_total = 0;
};

/// A compiled batch: cases laid out at consecutive slots, their shared object loaded.
class Batch {
public:
    Batch(const Options& opts, std::string name);
    ~Batch();
    Batch(const Batch&) = delete;
    Batch& operator=(const Batch&) = delete;
    /// Lays out, lifts, emits, compiles and loads `cases` (their `words` are (re)computed from
    /// items when items are present). False + error() on any failure (generator bug, lift refusal,
    /// compiler error).
    bool build(std::vector<Case>& cases);
    /// Runs case `i` translated and interpreted from its state and compares.
    Outcome run(std::size_t i, const State& state);
    /// Full-RAM comparison of the two contexts (catches a write outside the compared windows).
    std::string ram_check();
    const std::string& error() const { return error_; }
    std::string disasm(std::size_t i) const;
    double compile_seconds() const { return compile_s_; }
    /// Compiler warnings in the generated code (each is an emitter bug: game.cmake builds it with
    /// -Wall -Wextra); a run with any fails.
    int warnings() const { return warnings_; }

private:
    const Options& opts_;
    std::string name_;
    std::filesystem::path dir_;
    std::vector<Case>* cases_ = nullptr;
    std::vector<std::string> ir_text_;
    std::filesystem::path so_path_;
    void* so_ = nullptr;
    const void* table_ = nullptr;
    rt::Ctx* a_ = nullptr;  // translated
    rt::Ctx* b_ = nullptr;  // interpreter
    std::string error_;
    double compile_s_ = 0;
    int warnings_ = 0;
};

/// The state a case starts from (fixed state, or regenerated from its seed).
void case_state(const Case& c, State& s);

/// Case files (tests/unit/fuzz_regress/*.case): header comments, `code` words, state lines.
std::string case_to_text(const Case& c, const State& s, const std::string& comment, const std::string& disasm);
bool case_from_text(const std::string& text, Case& c, std::string& error);

}  // namespace recomp::fuzz
