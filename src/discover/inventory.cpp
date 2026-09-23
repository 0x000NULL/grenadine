#include "discover/inventory.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <utility>

namespace recomp {

namespace {

// ------------------------------------------------------------------------------------ writer

std::string hex32(u32 v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08x", static_cast<unsigned>(v));
    return buf;
}

void append_json_string(std::string& out, std::string_view s) {
    out += '"';
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                out += buf;
            } else {
                out += c;
            }
        }
    }
    out += '"';
}

void sort_unique(std::vector<u32>& v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

// Brings an Inventory into canonical order: functions by entry (unique), blocks sorted/unique
// and clamped to [entry, end) with `entry` always present, targets sorted/unique, VU programs
// by addr (unique).
void normalize(Inventory& inv) {
    std::stable_sort(inv.functions.begin(), inv.functions.end(),
                     [](const Function& a, const Function& b) { return a.entry < b.entry; });
    std::vector<Function> fns;
    for (Function& f : inv.functions) {
        if (!fns.empty() && fns.back().entry == f.entry) continue;  // first one wins
        f.blocks.push_back(f.entry);
        sort_unique(f.blocks);
        if (f.end > f.entry) {
            f.blocks.erase(std::remove_if(f.blocks.begin(), f.blocks.end(),
                                          [&](u32 b) { return b < f.entry || b >= f.end; }),
                           f.blocks.end());
        }
        fns.push_back(std::move(f));
    }
    inv.functions = std::move(fns);
    sort_unique(inv.indirect_targets);
    std::stable_sort(inv.vu_programs.begin(), inv.vu_programs.end(),
                     [](const VuProgram& a, const VuProgram& b) { return a.addr < b.addr; });
    inv.vu_programs.erase(std::unique(inv.vu_programs.begin(), inv.vu_programs.end(),
                                      [](const VuProgram& a, const VuProgram& b) { return a.addr == b.addr; }),
                          inv.vu_programs.end());
}

// ------------------------------------------------------------------------------------ reader
//
// A minimal JSON value tree and recursive-descent parser: enough for inventory.json (and any
// superset of it). No exceptions: every step reports failure through a bool and the parser
// refuses to nest deeper than kMaxDepth.

struct JsonValue {
    enum class Kind : u8 { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<JsonValue> arr;
    std::vector<std::string> keys;   // object: parallel to `vals`
    std::vector<JsonValue> vals;

    const JsonValue* get(std::string_view key) const {
        if (kind != Kind::Object) return nullptr;
        for (size_t i = 0; i < keys.size(); ++i) {
            if (keys[i] == key) return &vals[i];
        }
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view text) : s_(text) {}

    bool parse(JsonValue& out) {
        skip_ws();
        if (!parse_value(out, 0)) return false;
        skip_ws();
        return pos_ == s_.size();
    }

private:
    static constexpr int kMaxDepth = 64;

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) {
            ++pos_;
        }
    }
    bool peek(char c) const { return pos_ < s_.size() && s_[pos_] == c; }
    bool consume(char c) {
        if (!peek(c)) return false;
        ++pos_;
        return true;
    }
    bool consume_word(const char* w) {
        const size_t n = std::strlen(w);
        if (s_.substr(pos_, n) != w) return false;
        pos_ += n;
        return true;
    }

    static bool hex_digit(char c, u32& v) {
        if (c >= '0' && c <= '9') { v = static_cast<u32>(c - '0'); return true; }
        if (c >= 'a' && c <= 'f') { v = static_cast<u32>(c - 'a' + 10); return true; }
        if (c >= 'A' && c <= 'F') { v = static_cast<u32>(c - 'A' + 10); return true; }
        return false;
    }

    void put_utf8(std::string& out, u32 cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool parse_string(std::string& out) {
        if (!consume('"')) return false;
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= s_.size()) return false;
            const char e = s_[pos_++];
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                if (pos_ + 4 > s_.size()) return false;
                u32 cp = 0;
                for (int i = 0; i < 4; ++i) {
                    u32 d = 0;
                    if (!hex_digit(s_[pos_++], d)) return false;
                    cp = (cp << 4) | d;
                }
                put_utf8(out, cp);  // surrogate pairs are not needed by this format
                break;
            }
            default: return false;
            }
        }
        return false;
    }

    bool parse_number(double& out) {
        const size_t start = pos_;
        if (peek('-')) ++pos_;
        if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
        while (pos_ < s_.size() && ((s_[pos_] >= '0' && s_[pos_] <= '9') || s_[pos_] == '.' || s_[pos_] == 'e' ||
                                    s_[pos_] == 'E' || s_[pos_] == '+' || s_[pos_] == '-')) {
            ++pos_;
        }
        char buf[64];
        const size_t n = pos_ - start;
        if (n >= sizeof buf) return false;
        std::memcpy(buf, s_.data() + start, n);
        buf[n] = 0;
        char* endp = nullptr;
        out = std::strtod(buf, &endp);
        return endp == buf + n;
    }

    bool parse_value(JsonValue& v, int depth) {
        if (depth > kMaxDepth || pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{') {
            ++pos_;
            v.kind = JsonValue::Kind::Object;
            skip_ws();
            if (consume('}')) return true;
            for (;;) {
                skip_ws();
                std::string key;
                if (!parse_string(key)) return false;
                skip_ws();
                if (!consume(':')) return false;
                skip_ws();
                JsonValue child;
                if (!parse_value(child, depth + 1)) return false;
                v.keys.push_back(std::move(key));
                v.vals.push_back(std::move(child));
                skip_ws();
                if (consume(',')) continue;
                return consume('}');
            }
        }
        if (c == '[') {
            ++pos_;
            v.kind = JsonValue::Kind::Array;
            skip_ws();
            if (consume(']')) return true;
            for (;;) {
                skip_ws();
                JsonValue child;
                if (!parse_value(child, depth + 1)) return false;
                v.arr.push_back(std::move(child));
                skip_ws();
                if (consume(',')) continue;
                return consume(']');
            }
        }
        if (c == '"') {
            v.kind = JsonValue::Kind::String;
            return parse_string(v.str);
        }
        if (c == 't') {
            v.kind = JsonValue::Kind::Bool;
            v.b = true;
            return consume_word("true");
        }
        if (c == 'f') {
            v.kind = JsonValue::Kind::Bool;
            v.b = false;
            return consume_word("false");
        }
        if (c == 'n') {
            v.kind = JsonValue::Kind::Null;
            return consume_word("null");
        }
        v.kind = JsonValue::Kind::Number;
        return parse_number(v.num);
    }

    std::string_view s_;
    size_t pos_ = 0;
};

// "0x%08x" string or a plain non-negative integer -> u32.
bool json_addr(const JsonValue& v, u32& out) {
    if (v.kind == JsonValue::Kind::Number) {
        if (v.num < 0 || v.num > 4294967295.0 || v.num != static_cast<double>(static_cast<u64>(v.num))) return false;
        out = static_cast<u32>(v.num);
        return true;
    }
    if (v.kind != JsonValue::Kind::String) return false;
    std::string_view s = v.str;
    if (s.size() < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X') || s.size() > 10) return false;
    u32 acc = 0;
    for (size_t i = 2; i < s.size(); ++i) {
        u32 d = 0;
        const char c = s[i];
        if (c >= '0' && c <= '9') d = static_cast<u32>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<u32>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = static_cast<u32>(c - 'A' + 10);
        else return false;
        acc = (acc << 4) | d;
    }
    out = acc;
    return true;
}

bool json_u32(const JsonValue& v, u32& out) { return json_addr(v, out); }

bool json_addr_list(const JsonValue* v, std::vector<u32>& out) {
    if (!v) return true;  // absent = empty
    if (v->kind != JsonValue::Kind::Array) return false;
    for (const JsonValue& e : v->arr) {
        u32 a = 0;
        if (!json_addr(e, a)) return false;
        out.push_back(a);
    }
    return true;
}

bool parse_source(const JsonValue* v, FnSource& out) {
    if (!v) {
        out = FnSource::Static;
        return true;
    }
    if (v->kind != JsonValue::Kind::String) return false;
    for (const FnSource s : {FnSource::Symtab, FnSource::Static, FnSource::Trace}) {
        if (v->str == fn_source_name(s)) {
            out = s;
            return true;
        }
    }
    return false;
}

bool parse_function(const JsonValue& v, Function& f) {
    if (v.kind != JsonValue::Kind::Object) return false;
    const JsonValue* entry = v.get("entry");
    if (!entry || !json_addr(*entry, f.entry)) return false;
    if (const JsonValue* end = v.get("end")) {
        if (!json_addr(*end, f.end)) return false;
    }
    if (const JsonValue* name = v.get("name")) {
        if (name->kind != JsonValue::Kind::String) return false;
        f.name = name->str;
    }
    if (!parse_source(v.get("source"), f.source)) return false;
    return json_addr_list(v.get("blocks"), f.blocks);
}

bool parse_vu(const JsonValue& v, VuProgram& p) {
    if (v.kind != JsonValue::Kind::Object) return false;
    const JsonValue* addr = v.get("addr");
    if (!addr || !json_addr(*addr, p.addr)) return false;
    if (const JsonValue* size = v.get("size")) {
        if (!json_u32(*size, p.size)) return false;
    }
    if (const JsonValue* sha = v.get("sha256")) {
        if (sha->kind != JsonValue::Kind::String) return false;
        p.sha256 = sha->str;
    }
    return true;
}

// ------------------------------------------------------------------------------------ merge/diff

// Higher priority = lower enum value.
bool higher_priority(FnSource a, FnSource b) { return static_cast<u8>(a) < static_cast<u8>(b); }

std::string describe(const Function& f) {
    std::string s = hex32(f.entry);
    if (!f.name.empty()) s += " " + f.name;
    s += " (";
    s += fn_source_name(f.source);
    s += ", end " + hex32(f.end) + ", " + std::to_string(f.blocks.size()) + " blocks)";
    return s;
}

}  // namespace

const char* fn_source_name(FnSource s) {
    switch (s) {
    case FnSource::Symtab: return "symtab";
    case FnSource::Static: return "static";
    case FnSource::Trace: return "trace";
    }
    return "static";
}

std::string inventory_to_json(const Inventory& in) {
    Inventory inv = in;
    normalize(inv);
    std::string out;
    out += "{\n";
    out += "  \"version\": " + std::to_string(inv.version) + ",\n";
    out += "  \"image_sha256\": ";
    append_json_string(out, inv.image_sha256);
    out += ",\n  \"functions\": [";
    for (size_t i = 0; i < inv.functions.size(); ++i) {
        const Function& f = inv.functions[i];
        out += i == 0 ? "\n" : ",\n";
        out += "    {\"entry\": \"" + hex32(f.entry) + "\", \"end\": \"" + hex32(f.end) + "\", \"name\": ";
        append_json_string(out, f.name);
        out += ", \"source\": \"";
        out += fn_source_name(f.source);
        out += "\", \"blocks\": [";
        for (size_t j = 0; j < f.blocks.size(); ++j) {
            if (j) out += ", ";
            out += "\"" + hex32(f.blocks[j]) + "\"";
        }
        out += "]}";
    }
    out += inv.functions.empty() ? "],\n" : "\n  ],\n";
    out += "  \"indirect_targets\": [";
    for (size_t i = 0; i < inv.indirect_targets.size(); ++i) {
        if (i) out += ", ";
        out += "\"" + hex32(inv.indirect_targets[i]) + "\"";
    }
    out += "],\n";
    out += "  \"vu_programs\": [";
    for (size_t i = 0; i < inv.vu_programs.size(); ++i) {
        const VuProgram& p = inv.vu_programs[i];
        out += i == 0 ? "\n" : ",\n";
        out += "    {\"addr\": \"" + hex32(p.addr) + "\", \"size\": " + std::to_string(p.size) + ", \"sha256\": ";
        append_json_string(out, p.sha256);
        out += "}";
    }
    out += inv.vu_programs.empty() ? "]\n" : "\n  ]\n";
    out += "}\n";
    return out;
}

bool inventory_from_json(std::string_view text, Inventory& out) {
    JsonValue root;
    JsonParser parser(text);
    if (!parser.parse(root)) return false;
    if (root.kind != JsonValue::Kind::Object) return false;

    Inventory inv;
    if (const JsonValue* v = root.get("version")) {
        if (v->kind != JsonValue::Kind::Number || v->num < 1 || v->num > 1000000 || v->num != static_cast<double>(static_cast<int>(v->num))) {
            return false;
        }
        inv.version = static_cast<int>(v->num);
    }
    if (const JsonValue* v = root.get("image_sha256")) {
        if (v->kind != JsonValue::Kind::String) return false;
        inv.image_sha256 = v->str;
    }
    if (const JsonValue* v = root.get("functions")) {
        if (v->kind != JsonValue::Kind::Array) return false;
        for (const JsonValue& e : v->arr) {
            Function f;
            if (!parse_function(e, f)) return false;
            inv.functions.push_back(std::move(f));
        }
    }
    if (!json_addr_list(root.get("indirect_targets"), inv.indirect_targets)) return false;
    if (const JsonValue* v = root.get("vu_programs")) {
        if (v->kind != JsonValue::Kind::Array) return false;
        for (const JsonValue& e : v->arr) {
            VuProgram p;
            if (!parse_vu(e, p)) return false;
            inv.vu_programs.push_back(std::move(p));
        }
    }
    normalize(inv);
    out = std::move(inv);
    return true;
}

bool inventory_save(const Inventory& inv, const std::filesystem::path& path) {
    const std::string text = inventory_to_json(inv);
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

bool inventory_load(const std::filesystem::path& path, Inventory& out) {
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return false;
    std::string text;
    char buf[4096];
    for (;;) {
        const size_t n = std::fread(buf, 1, sizeof buf, f);
        text.append(buf, n);
        if (n < sizeof buf) break;
    }
    const bool read_ok = std::ferror(f) == 0;
    std::fclose(f);
    return read_ok && inventory_from_json(text, out);
}

Inventory inventory_merge(const Inventory& prior_in, const Inventory& fresh_in) {
    Inventory prior = prior_in;
    Inventory fresh = fresh_in;
    normalize(prior);
    normalize(fresh);

    Inventory out;
    out.version = std::max(prior.version, fresh.version);
    out.image_sha256 = fresh.image_sha256.empty() ? prior.image_sha256 : fresh.image_sha256;

    std::map<u32, Function> fns;
    for (const Function& f : prior.functions) fns.emplace(f.entry, f);
    for (const Function& f : fresh.functions) {
        auto it = fns.find(f.entry);
        if (it == fns.end()) {
            fns.emplace(f.entry, f);
            continue;
        }
        Function& m = it->second;
        if (higher_priority(f.source, m.source) || (m.name.empty() && !f.name.empty())) {
            m.name = f.name.empty() ? m.name : f.name;
        }
        if (higher_priority(f.source, m.source)) m.source = f.source;
        m.end = std::max(m.end, f.end);
        m.blocks.insert(m.blocks.end(), f.blocks.begin(), f.blocks.end());
        sort_unique(m.blocks);
    }
    for (auto& [entry, f] : fns) out.functions.push_back(std::move(f));

    out.indirect_targets = prior.indirect_targets;
    out.indirect_targets.insert(out.indirect_targets.end(), fresh.indirect_targets.begin(), fresh.indirect_targets.end());

    std::map<u32, VuProgram> vus;
    for (const VuProgram& p : prior.vu_programs) vus.emplace(p.addr, p);
    for (const VuProgram& p : fresh.vu_programs) vus.emplace(p.addr, p);  // prior wins
    for (auto& [addr, p] : vus) out.vu_programs.push_back(std::move(p));

    normalize(out);
    return out;
}

std::string inventory_diff(const Inventory& a_in, const Inventory& b_in) {
    Inventory a = a_in;
    Inventory b = b_in;
    normalize(a);
    normalize(b);
    std::string out;

    if (a.version != b.version) {
        out += "~ version " + std::to_string(a.version) + " -> " + std::to_string(b.version) + "\n";
    }
    if (a.image_sha256 != b.image_sha256) out += "~ image_sha256 " + a.image_sha256 + " -> " + b.image_sha256 + "\n";

    size_t i = 0, j = 0;
    while (i < a.functions.size() || j < b.functions.size()) {
        if (j == b.functions.size() || (i < a.functions.size() && a.functions[i].entry < b.functions[j].entry)) {
            out += "- function " + describe(a.functions[i]) + "\n";
            ++i;
            continue;
        }
        if (i == a.functions.size() || b.functions[j].entry < a.functions[i].entry) {
            out += "+ function " + describe(b.functions[j]) + "\n";
            ++j;
            continue;
        }
        const Function& fa = a.functions[i];
        const Function& fb = b.functions[j];
        if (fa.name != fb.name) out += "~ function " + hex32(fa.entry) + " name " + fa.name + " -> " + fb.name + "\n";
        if (fa.source != fb.source) {
            out += "~ function " + hex32(fa.entry) + " source ";
            out += fn_source_name(fa.source);
            out += " -> ";
            out += fn_source_name(fb.source);
            out += "\n";
        }
        if (fa.end != fb.end) out += "~ function " + hex32(fa.entry) + " end " + hex32(fa.end) + " -> " + hex32(fb.end) + "\n";
        std::vector<u32> removed, added;
        std::set_difference(fa.blocks.begin(), fa.blocks.end(), fb.blocks.begin(), fb.blocks.end(), std::back_inserter(removed));
        std::set_difference(fb.blocks.begin(), fb.blocks.end(), fa.blocks.begin(), fa.blocks.end(), std::back_inserter(added));
        for (const u32 blk : removed) out += "- block " + hex32(blk) + " in " + hex32(fa.entry) + "\n";
        for (const u32 blk : added) out += "+ block " + hex32(blk) + " in " + hex32(fa.entry) + "\n";
        ++i;
        ++j;
    }

    std::vector<u32> removed, added;
    std::set_difference(a.indirect_targets.begin(), a.indirect_targets.end(), b.indirect_targets.begin(),
                        b.indirect_targets.end(), std::back_inserter(removed));
    std::set_difference(b.indirect_targets.begin(), b.indirect_targets.end(), a.indirect_targets.begin(),
                        a.indirect_targets.end(), std::back_inserter(added));
    for (const u32 t : removed) out += "- indirect_target " + hex32(t) + "\n";
    for (const u32 t : added) out += "+ indirect_target " + hex32(t) + "\n";

    i = 0;
    j = 0;
    while (i < a.vu_programs.size() || j < b.vu_programs.size()) {
        if (j == b.vu_programs.size() || (i < a.vu_programs.size() && a.vu_programs[i].addr < b.vu_programs[j].addr)) {
            out += "- vu_program " + hex32(a.vu_programs[i].addr) + "\n";
            ++i;
            continue;
        }
        if (i == a.vu_programs.size() || b.vu_programs[j].addr < a.vu_programs[i].addr) {
            out += "+ vu_program " + hex32(b.vu_programs[j].addr) + "\n";
            ++j;
            continue;
        }
        if (a.vu_programs[i].size != b.vu_programs[j].size || a.vu_programs[i].sha256 != b.vu_programs[j].sha256) {
            out += "~ vu_program " + hex32(a.vu_programs[i].addr) + " changed\n";
        }
        ++i;
        ++j;
    }
    return out;
}

}  // namespace recomp
