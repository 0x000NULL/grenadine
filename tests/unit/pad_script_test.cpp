// M4.1: the pad script (`--pad-script`, docs/pad-script.md, ps2/iop/pad.h): the parser on a valid
// file, hold semantics per port, every error case with its line number, and the file loader
// (installs the source; the bytes' SHA-256 enters the state hash).
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "common/sha256.h"
#include "ps2/iop/pad.h"
#include "ps2/kernel.h"
#include "recomp/ctx.h"
#include "recomp/state_hash.h"

using namespace recomp;
namespace pad = ps2::iop::pad;
namespace fs = std::filesystem;

namespace {

pad::Script parse_ok(const std::string& text) {
    pad::Script s;
    std::string error;
    const bool ok = pad::parse_script(text, s, error);
    CHECK_MESSAGE(ok, error);
    return s;
}

std::string parse_error(const std::string& text) {
    pad::Script s;
    s.port[0].push_back({});  // must stay untouched on failure
    std::string error;
    CHECK_FALSE(pad::parse_script(text, s, error));
    CHECK(s.port[0].size() == 1u);
    return error;
}

pad::PortState state(u16 buttons, u8 lx = 0x80, u8 ly = 0x80, u8 rx = 0x80, u8 ry = 0x80) {
    pad::PortState p;
    p.buttons = buttons;
    p.lx = lx;
    p.ly = ly;
    p.rx = rx;
    p.ry = ry;
    return p;
}

fs::path write_file(const char* name, const std::string& text) {
    const fs::path p = fs::temp_directory_path() / name;
    std::FILE* f = std::fopen(p.string().c_str(), "wb");
    REQUIRE(f != nullptr);
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
    return p;
}

}  // namespace

TEST_CASE("pad script: a valid file - names, masks, axes, comments, CRLF, both ports") {
    const pad::Script s = parse_ok(
        "# header comment\n"
        "\n"
        "0 0 none\n"
        "10 0 cross+start      # trailing comment\n"
        "  12\t1 0x0010\r\n"
        "20 0 UP+Square 0 255 0x40 0xc0\n"
        "30 0 select+l3+r3+start+up+right+down+left+l2+r2+l1+r1+triangle+circle+cross+square\n"
        "31 0 0xFFFF 128 128 128 128\n"
        "40 1 none");  // no final newline
    REQUIRE(s.port[0].size() == 5u);
    REQUIRE(s.port[1].size() == 2u);
    CHECK(s.port[0][0].frame == 0u);
    CHECK(s.port[0][0].state == state(0));
    CHECK(s.port[0][1].frame == 10u);
    CHECK(s.port[0][1].state == state(pad::kCross | pad::kStart));
    CHECK(s.port[0][2].state == state(pad::kUp | pad::kSquare, 0, 255, 0x40, 0xC0));
    CHECK(s.port[0][3].state.buttons == 0xFFFFu);
    CHECK(s.port[0][4].state == state(0xFFFF));
    CHECK(s.port[1][0].frame == 12u);
    CHECK(s.port[1][0].state == state(pad::kUp));
    CHECK(s.port[1][1].frame == 40u);

    // Empty and comment-only files are valid: no changes, neutral input.
    CHECK(parse_ok("").port[0].empty());
    CHECK(parse_ok("# nothing\n\n   \n").port[1].empty());
}

TEST_CASE("pad script: hold semantics - a change holds until that port's next line") {
    const pad::Script s = parse_ok(
        "5 0 cross 10 20 30 40\n"
        "7 1 circle\n"
        "9 0 start\n"   // axes omitted: centred again
        "12 0 none\n");
    CHECK(pad::script_state(s, 0, 0) == state(0));  // neutral before the first line
    CHECK(pad::script_state(s, 0, 4) == state(0));
    CHECK(pad::script_state(s, 0, 5) == state(pad::kCross, 10, 20, 30, 40));
    CHECK(pad::script_state(s, 0, 8) == state(pad::kCross, 10, 20, 30, 40));  // port 1's line does not interrupt
    CHECK(pad::script_state(s, 0, 9) == state(pad::kStart));
    CHECK(pad::script_state(s, 0, 11) == state(pad::kStart));
    CHECK(pad::script_state(s, 0, 12) == state(0));
    CHECK(pad::script_state(s, 0, 1000000) == state(0));
    CHECK(pad::script_state(s, 1, 6) == state(0));
    CHECK(pad::script_state(s, 1, 7) == state(pad::kCircle));
    CHECK(pad::script_state(s, 1, 99) == state(pad::kCircle));
    CHECK(pad::script_state(s, 2, 7) == state(0));   // no such port
    CHECK(pad::script_state(s, -1, 7) == state(0));
}

TEST_CASE("pad script: every malformed line is rejected with its line number") {
    CHECK(parse_error("0 0\n") == "line 1: expected `<frame> <port> <buttons> [lx ly rx ry]`, got 2 fields");
    CHECK(parse_error("# c\n0 0 none 1 2 3\n").rfind("line 2: expected `<frame>", 0) == 0);  // 6 fields
    CHECK(parse_error("0 0 none 1 2 3 4 5\n").rfind("line 1: expected", 0) == 0);           // 8 fields
    CHECK(parse_error("x 0 none\n") == "line 1: bad frame 'x' (a number 0..1000000000000000)");
    CHECK(parse_error("-1 0 none\n").rfind("line 1: bad frame '-1'", 0) == 0);
    CHECK(parse_error("1000000000000001 0 none\n").rfind("line 1: bad frame", 0) == 0);
    CHECK(parse_error("99999999999999999999999 0 none\n").rfind("line 1: bad frame", 0) == 0);  // overflow
    CHECK(parse_error("0 2 none\n") == "line 1: bad port '2' (0 or 1)");
    CHECK(parse_error("0 p none\n") == "line 1: bad port 'p' (0 or 1)");
    CHECK(parse_error("0 0 jump\n").rfind("line 1: unknown button 'jump'", 0) == 0);
    CHECK(parse_error("0 0 cross+\n") == "line 1: empty button name in 'cross+'");
    CHECK(parse_error("0 0 +cross\n") == "line 1: empty button name in '+cross'");
    CHECK(parse_error("0 0 cross+cross\n") == "line 1: button 'cross' named twice");
    CHECK(parse_error("0 0 none+cross\n").rfind("line 1: unknown button 'none'", 0) == 0);
    CHECK(parse_error("0 0 0x10000\n") == "line 1: bad button mask '0x10000' (0x0000..0xFFFF)");
    CHECK(parse_error("0 0 0xG\n") == "line 1: bad button mask '0xG' (0x0000..0xFFFF)");
    CHECK(parse_error("0 0 16\n").rfind("line 1: unknown button '16'", 0) == 0);  // masks need 0x
    CHECK(parse_error("0 0 none 256 0 0 0\n") == "line 1: bad lx '256' (0..255 or 0x00..0xFF)");
    CHECK(parse_error("0 0 none 0 -1 0 0\n") == "line 1: bad ly '-1' (0..255 or 0x00..0xFF)");
    CHECK(parse_error("0 0 none 0 0 0x100 0\n") == "line 1: bad rx '0x100' (0..255 or 0x00..0xFF)");
    CHECK(parse_error("0 0 none 0 0 0 a\n") == "line 1: bad ry 'a' (0..255 or 0x00..0xFF)");
    CHECK(parse_error("5 0 none\n5 0 cross\n") ==
          "line 2: frame 5 for port 0 is not after that port's previous line (frame 5); frames must increase "
          "strictly per port");
    CHECK(parse_error("5 0 none\n6 1 none\n4 0 cross\n").rfind("line 3: frame 4 for port 0", 0) == 0);
}

TEST_CASE("pad script: load_script_file installs the source and its digest; the digest is in the state hash") {
    ps2::kernel_reset();
    pad::clear_script();
    static const u8 kZero[32] = {};
    CHECK(std::memcmp(pad::input_digest(), kZero, 32) == 0);
    rt::Ctx* c = rt::ctx_create();
    REQUIRE(c != nullptr);
    const u64 h_none = rt::state_hash64(c);

    std::string error;
    CHECK_FALSE(pad::load_script_file((fs::temp_directory_path() / "recomp-no-such.pad").string(), error));
    CHECK(error.rfind("cannot open ", 0) == 0);

    const std::string bad = "0 0 cross\nbogus\n";
    const fs::path pbad = write_file("recomp-pad-bad.pad", bad);
    CHECK_FALSE(pad::load_script_file(pbad.string(), error));
    CHECK(error == pbad.string() + ": line 2: expected `<frame> <port> <buttons> [lx ly rx ry]`, got 1 fields");
    CHECK(std::memcmp(pad::input_digest(), kZero, 32) == 0);  // nothing installed

    const std::string a = "3 0 cross\n";
    const fs::path pa = write_file("recomp-pad-a.pad", a);
    REQUIRE(pad::load_script_file(pa.string(), error));
    u8 want[32];
    ps2::Sha256::hash(a.data(), a.size(), want);
    CHECK(std::memcmp(pad::input_digest(), want, 32) == 0);
    const u64 h_a = rt::state_hash64(c);
    CHECK(h_a != h_none);

    // Same input, different bytes (a comment): a different hash, by design.
    const fs::path pb = write_file("recomp-pad-b.pad", "3 0 cross  # same input\n");
    REQUIRE(pad::load_script_file(pb.string(), error));
    CHECK(rt::state_hash64(c) != h_a);

    pad::clear_script();
    CHECK(std::memcmp(pad::input_digest(), kZero, 32) == 0);
    CHECK(rt::state_hash64(c) == h_none);
    rt::ctx_destroy(c);
    std::error_code ec;
    fs::remove(pbad, ec);
    fs::remove(pa, ec);
    fs::remove(pb, ec);
}

TEST_CASE("pad: the live keyboard is read only while this process has the focus (DECISIONS #68)") {
    using ps2::iop::pad::FocusView;
    using ps2::iop::pad::keyboard_has_focus;
    // Classic conhost: the console window itself is foreground.
    CHECK(keyboard_has_focus(FocusView{0x100, 0x100, 0x100, 0x100, false}));
    // Another program's window is foreground.
    CHECK_FALSE(keyboard_has_focus(FocusView{0x200, 0x200, 0x100, 0x100, false}));
    // No foreground window at all (a lock screen, a desktop switch).
    CHECK_FALSE(keyboard_has_focus(FocusView{0, 0, 0x100, 0x100, false}));
    // A window of this process (a future GS window) is foreground, with or without a console.
    CHECK(keyboard_has_focus(FocusView{0x300, 0x300, 0x100, 0x100, true}));
    CHECK(keyboard_has_focus(FocusView{0x300, 0x300, 0, 0, true}));
    // No console and someone else's window: never.
    CHECK_FALSE(keyboard_has_focus(FocusView{0x200, 0x200, 0, 0, false}));
    // Windows Terminal: the pseudo console window 0x101 is owned by the terminal window 0x400.
    CHECK(keyboard_has_focus(FocusView{0x400, 0x400, 0x101, 0x400, false}));
    CHECK_FALSE(keyboard_has_focus(FocusView{0x200, 0x200, 0x101, 0x400, false}));
    // A pseudo window without an owner is its own root: no foreground window matches it.
    CHECK_FALSE(keyboard_has_focus(FocusView{0x400, 0x400, 0x101, 0x101, false}));
    CHECK_FALSE(keyboard_has_focus(FocusView{0x400, 0x400, 0x101, 0, false}));
    // A dialog owned by the terminal window counts as the terminal (same root owner).
    CHECK(keyboard_has_focus(FocusView{0x500, 0x400, 0x101, 0x400, false}));
}
