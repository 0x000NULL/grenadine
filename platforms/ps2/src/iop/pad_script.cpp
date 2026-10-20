// The pad script (`--pad-script`, M4.1; format: docs/pad-script.md, DECISIONS #54): parser and the
// scripted input source behind ps2/iop/pad.h.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "common/sha256.h"
#include "ps2/iop/pad.h"

namespace ps2::iop::pad {

namespace {

struct NamedButton {
    const char* name;
    u16 bit;
};

constexpr NamedButton kNames[] = {
    {"select", kSelect}, {"l3", kL3},       {"r3", kR3},         {"start", kStart},
    {"up", kUp},         {"right", kRight}, {"down", kDown},     {"left", kLeft},
    {"l2", kL2},         {"r2", kR2},       {"l1", kL1},         {"r1", kR1},
    {"triangle", kTriangle}, {"circle", kCircle}, {"cross", kCross}, {"square", kSquare},
};

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

std::vector<std::string> split_ws(const std::string& line) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && is_space(line[i])) ++i;
        std::size_t j = i;
        while (j < line.size() && !is_space(line[j])) ++j;
        if (j > i) out.push_back(line.substr(i, j - i));
        i = j;
    }
    return out;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = lower(c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/// Decimal, or hex with a 0x prefix; no sign, no other characters, value <= max.
bool parse_number(const std::string& s, u64 max, u64& out) {
    if (s.empty()) return false;
    u64 v = 0;
    if (s.size() > 2 && s[0] == '0' && lower(s[1]) == 'x') {
        for (std::size_t i = 2; i < s.size(); ++i) {
            const int d = hex_digit(s[i]);
            if (d < 0 || v > (max >> 4)) return false;
            v = (v << 4) | static_cast<u64>(d);
        }
    } else {
        for (const char c : s) {
            if (c < '0' || c > '9') return false;
            const u64 d = static_cast<u64>(c - '0');
            if (v > (max - d) / 10) return false;
            v = v * 10 + d;
        }
    }
    if (v > max) return false;
    out = v;
    return true;
}

/// "none", "cross+start", or a hex mask "0x4008".
bool parse_buttons(const std::string& s, u16& out, std::string& why) {
    if (s.size() > 2 && s[0] == '0' && lower(s[1]) == 'x') {
        u64 v = 0;
        if (!parse_number(s, 0xFFFF, v)) {
            why = "bad button mask '" + s + "' (0x0000..0xFFFF)";
            return false;
        }
        out = static_cast<u16>(v);
        return true;
    }
    std::string low;
    for (const char c : s) low += lower(c);
    if (low == "none") {
        out = 0;
        return true;
    }
    u16 mask = 0;
    std::size_t i = 0;
    while (true) {
        const std::size_t plus = low.find('+', i);
        const std::string name = low.substr(i, plus == std::string::npos ? std::string::npos : plus - i);
        const NamedButton* hit = nullptr;
        for (const NamedButton& b : kNames)
            if (name == b.name) hit = &b;
        if (!hit) {
            why = name.empty() ? "empty button name in '" + s + "'"
                               : "unknown button '" + name + "' (select l3 r3 start up right down left l2 r2 l1 r1 "
                                                         "triangle circle cross square, none, or a 0x mask)";
            return false;
        }
        if (mask & hit->bit) {
            why = "button '" + name + "' named twice";
            return false;
        }
        mask = static_cast<u16>(mask | hit->bit);
        if (plus == std::string::npos) break;
        i = plus + 1;
    }
    out = mask;
    return true;
}

// The installed script (process-wide configuration, like the source itself).
Script g_script;
u8 g_digest[32] = {};

PortState script_source(int port, u64 frame, void*) { return script_state(g_script, port, frame); }

}  // namespace

// Frames go up to 10^15 (about 528 000 years of NTSC fields): anything larger is a typo.
constexpr u64 kMaxFrame = 1000000000000000ull;

bool parse_script(const std::string& text, Script& out, std::string& error) {
    Script s;
    std::size_t begin = 0;
    int line_no = 0;
    while (begin < text.size()) {
        std::size_t end = text.find('\n', begin);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(begin, end - begin);
        begin = end + 1;
        ++line_no;
        const std::size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        const std::vector<std::string> tok = split_ws(line);
        if (tok.empty()) continue;
        const std::string at = "line " + std::to_string(line_no) + ": ";
        if (tok.size() != 3 && tok.size() != 7) {
            error = at + "expected `<frame> <port> <buttons> [lx ly rx ry]`, got " + std::to_string(tok.size()) +
                    " fields";
            return false;
        }
        u64 frame = 0, port = 0;
        if (!parse_number(tok[0], kMaxFrame, frame)) {
            error = at + "bad frame '" + tok[0] + "' (a number 0.." + std::to_string(kMaxFrame) + ")";
            return false;
        }
        if (!parse_number(tok[1], kPorts - 1, port)) {
            error = at + "bad port '" + tok[1] + "' (0 or 1)";
            return false;
        }
        Script::Change c;
        c.frame = frame;
        std::string why;
        if (!parse_buttons(tok[2], c.state.buttons, why)) {
            error = at + why;
            return false;
        }
        if (tok.size() == 7) {
            u8* axes[4] = {&c.state.lx, &c.state.ly, &c.state.rx, &c.state.ry};
            static constexpr const char* kAxis[4] = {"lx", "ly", "rx", "ry"};
            for (int a = 0; a < 4; ++a) {
                u64 v = 0;
                if (!parse_number(tok[3 + static_cast<std::size_t>(a)], 0xFF, v)) {
                    error = at + "bad " + kAxis[a] + " '" + tok[3 + static_cast<std::size_t>(a)] + "' (0..255 or 0x00..0xFF)";
                    return false;
                }
                *axes[a] = static_cast<u8>(v);
            }
        }
        std::vector<Script::Change>& list = s.port[port];
        if (!list.empty() && frame <= list.back().frame) {
            error = at + "frame " + std::to_string(frame) + " for port " + std::to_string(port) +
                    " is not after that port's previous line (frame " + std::to_string(list.back().frame) +
                    "); frames must increase strictly per port";
            return false;
        }
        list.push_back(c);
    }
    out = std::move(s);
    return true;
}

PortState script_state(const Script& script, int port, u64 frame) {
    if (port < 0 || port >= kPorts) return PortState{};
    const std::vector<Script::Change>& list = script.port[port];
    // The last change with frame <= `frame`.
    const auto it = std::upper_bound(list.begin(), list.end(), frame,
                                     [](u64 f, const Script::Change& c) { return f < c.frame; });
    return it == list.begin() ? PortState{} : std::prev(it)->state;
}

bool load_script_file(const std::string& path, std::string& error) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        error = "cannot open " + path;
        return false;
    }
    std::string text;
    char buf[4096];
    std::size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    const bool read_error = std::ferror(f) != 0;
    std::fclose(f);
    if (read_error) {
        error = "cannot read " + path;
        return false;
    }
    Script s;
    std::string why;
    if (!parse_script(text, s, why)) {
        error = path + ": " + why;
        return false;
    }
    g_script = std::move(s);
    Sha256::hash(text.data(), text.size(), g_digest);
    set_input_source(script_source, nullptr);
    return true;
}

void clear_script() {
    g_script = Script{};
    std::memset(g_digest, 0, sizeof g_digest);
    set_input_source(nullptr, nullptr);
}

const u8* input_digest() { return g_digest; }

}  // namespace ps2::iop::pad
