// The HLE memory card: mcman's file system on a host folder per port (ps2/iop/memcard.h, which
// documents the model; DECISIONS #58). Only std::filesystem / iostreams on the host side, with
// fileio's portable-name and link rules; built with -fno-exceptions, so every std::filesystem
// call uses its error_code overload.
#include "ps2/iop/memcard.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <system_error>

#include "common/sha256.h"
#include "iop_internal.h"
#include "ps2/iop/fileio.h"

namespace ps2::iop::mc {

namespace fs = std::filesystem;

namespace {

using Path = std::vector<std::string>;  // components below the card's folder

struct Meta {
    u16 mode = 0;
    u32 attr = 0;
    u8 ctime[8] = {};
    u8 mtime[8] = {};
    u32 alloc = 0;  // a file: clusters its chain holds beyond ceil(size / 1024) (a write hit a full card)
};

struct Card {
    bool touched = false;  // the guest probed this port at least once
    bool present = false;  // as of the last probe
    bool seen = false;     // probed since it was inserted (the next probe answers 0)
    bool formatted = true;
    Path cwd;
};

struct Handle {
    bool used = false;
    int port = 0;
    Path path;
    bool dir = false;
    bool rd = false;
    bool wr = false;
    bool written = false;  // written since opened (mcman's unknown2: the CLOSED bit is off)
    u32 pos = 0;
    std::unique_ptr<std::fstream> file;
    std::vector<std::pair<std::string, Stat>> entries;  // directory snapshot for dread
    std::size_t next = 0;
};

struct Child {
    std::string name;
    bool dir = false;
    u32 size = 0;
};

struct Listing {
    bool valid = false;
    std::vector<TblEntry> entries;
    std::size_t next = 0;
};

struct State {
    fs::path root;
    bool device = false;
    Card cards[kPorts];
    Handle handles[kMaxHandles];
    std::map<std::string, Meta> meta;  // "<port>:<a/b/c>" -> the run's mcSetFileInfo / open state
    // "<port>:<dir>" -> the directory's entry slots after "." and "..", in mcman's order, for the
    // directories the guest created entries in or deleted / renamed entries of during this run;
    // "" is a slot whose entry was deleted (mcman only clears its EXISTS bit). Other directories
    // are their host listing, sorted by name, without free slots (memcard.h "Entries").
    std::map<std::string, std::vector<std::string>> slots;
    Listing listing;                   // mcman's getdir continuation state (one for all ports)
    bool dirty[kPorts] = {true, true};
    u8 digest[kPorts][32] = {};
};

State& S() {
    static State s;
    return s;
}

// ---------------------------------------------------------------------------- helpers
fs::path from_utf8(std::string_view s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string to_utf8(const fs::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

void put16(u8* p, u16 v) {
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
}
void put32(u8* p, u32 v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (8 * i));
}
u16 get16(const u8* p) { return static_cast<u16>(p[0] | (p[1] << 8)); }
u32 get32(const u8* p) { return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) | (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24); }

fs::path card_dir(int port) { return S().root / ("mc" + std::to_string(port)); }

fs::path host_path(int port, const Path& p) {
    fs::path h = card_dir(port);
    for (const std::string& c : p) h /= from_utf8(c);
    return h;
}

std::string join(const Path& p) {
    std::string s;
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (i) s += '/';
        s += p[i];
    }
    return s;
}

std::string meta_key(int port, const Path& p) { return std::to_string(port) + ":" + join(p); }

void mark_dirty(int port) { S().dirty[port] = true; }

bool valid_port(int port, int slot) { return port >= 0 && port < kPorts && slot == 0; }

/// A name the card can hold: 1..31 bytes and a portable host name.
bool card_name(std::string_view c) { return !c.empty() && c.size() <= kNameMax && fileio::portable_name(c); }

std::string lower_ascii(std::string s) {
    for (char& ch : s)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return s;
}

/// The entries of a card directory the guest can see: card names, no links, regular files and
/// directories; sorted by name bytes.
std::vector<Child> list_children(int port, const Path& dir) {
    std::vector<Child> out;
    std::error_code ec;
    const fs::path h = host_path(port, dir);
    fs::directory_iterator it(h, ec);
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const fs::path child = it->path();
        Child c;
        c.name = to_utf8(child.filename());
        if (!card_name(c.name)) continue;
        bool exists = false;
        if (fileio::is_link(child, &exists) || !exists) continue;
        std::error_code e2;
        const fs::file_status st = fs::status(child, e2);
        if (e2) continue;
        if (st.type() == fs::file_type::directory) {
            c.dir = true;
        } else if (st.type() == fs::file_type::regular) {
            const std::uintmax_t size = fs::file_size(child, e2);
            if (e2) continue;
            c.size = size > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<u32>(size);
        } else {
            continue;
        }
        out.push_back(std::move(c));
    }
    std::sort(out.begin(), out.end(), [](const Child& a, const Child& b) { return a.name < b.name; });
    return out;
}

enum class Kind { None, File, Dir };

/// What `p` names on the card (exact byte match of every component).
Kind lookup(int port, const Path& p, u32* size = nullptr) {
    if (p.empty()) return Kind::Dir;
    Path parent;
    Kind k = Kind::Dir;
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (k != Kind::Dir) return Kind::None;
        const std::vector<Child> cs = list_children(port, parent);
        k = Kind::None;
        for (const Child& c : cs) {
            if (c.name != p[i]) continue;
            k = c.dir ? Kind::Dir : Kind::File;
            if (size) *size = c.size;
            break;
        }
        if (k == Kind::None) return Kind::None;
        parent.push_back(p[i]);
    }
    return k;
}

/// An entry of `dir` whose name equals `name` in ASCII case but not byte for byte.
bool case_collision(int port, const Path& dir, const std::string& name) {
    const std::string l = lower_ascii(name);
    for (const Child& c : list_children(port, dir))
        if (c.name != name && lower_ascii(c.name) == l) return true;
    return false;
}

/// Splits `name` (relative to the port's current directory unless it starts with '/') into card
/// components; "." and ".." are resolved lexically (".." of the root is the root). kNoEntry for a
/// component the card cannot hold. `last_dot` reports whether the last component was "." or "..".
s32 split(int port, std::string_view name, Path* out, bool* last_dot = nullptr) {
    Path p;
    if (name.empty() || name[0] != '/') p = S().cards[port].cwd;
    bool dot = false;
    while (!name.empty()) {
        const std::size_t sep = name.find('/');
        const std::string_view c = name.substr(0, sep);
        name = sep == std::string_view::npos ? std::string_view{} : name.substr(sep + 1);
        if (c.empty()) continue;
        dot = false;
        if (c == ".") {
            dot = true;
            continue;
        }
        if (c == "..") {
            dot = true;
            if (!p.empty()) p.pop_back();
            continue;
        }
        if (!card_name(c)) {
            u32 key = 2166136261u;
            for (const char ch : c) key = (key ^ static_cast<u8>(ch)) * 16777619u;
            log_once("memory card: name the card cannot hold (> 31 bytes or not a portable host name), -4", key,
                     std::string(c).c_str());
            return kNoEntry;
        }
        p.emplace_back(c);
    }
    if (last_dot) *last_dot = dot;
    *out = std::move(p);
    return kSucceed;
}

Meta default_meta(bool dir) {
    Meta m;
    m.mode = dir ? kModeDir : kModeFile;
    std::memcpy(m.ctime, kRtcTime, 8);
    std::memcpy(m.mtime, kRtcTime, 8);
    return m;
}

Meta meta_of(int port, const Path& p, bool dir) {
    const auto it = S().meta.find(meta_key(port, p));
    return it != S().meta.end() ? it->second : default_meta(dir);
}

void set_meta(int port, const Path& p, bool dir, const Meta& m) {
    const Meta d = default_meta(dir);
    const std::string key = meta_key(port, p);
    if (m.mode == d.mode && m.attr == d.attr && std::memcmp(m.ctime, d.ctime, 8) == 0 &&
        std::memcmp(m.mtime, d.mtime, 8) == 0 && m.alloc == 0) {
        S().meta.erase(key);
    } else {
        S().meta[key] = m;
    }
}

/// Drops the meta of `p` and everything below it; with `to`, moves it there instead.
void move_meta(int port, const Path& p, const Path* to) {
    const std::string key = meta_key(port, p);
    std::map<std::string, Meta> moved;
    for (auto it = S().meta.begin(); it != S().meta.end();) {
        const std::string& k = it->first;
        if (k == key || (k.size() > key.size() && k.compare(0, key.size(), key) == 0 && k[key.size()] == '/')) {
            if (to) moved[meta_key(port, *to) + k.substr(key.size())] = it->second;
            it = S().meta.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& [k, m] : moved) S().meta[k] = m;
}

TblEntry tbl_of(const std::string& name, const Meta& m, bool dir, u32 size) {
    TblEntry e;
    std::memcpy(e.create, m.ctime, 8);
    std::memcpy(e.modify, m.mtime, 8);
    e.size = dir ? 0 : size;
    e.attr = m.mode;
    e.reserve2 = 0;  // mcman's getdir leaves Reserve2 (the attr word) zero
    e.name = name;
    return e;
}

Stat stat_of(const Meta& m, bool dir, u32 size) {
    Stat s;
    if (m.mode & kAttrReadable) s.mode |= 0x01;
    if (m.mode & kAttrWriteable) s.mode |= 0x02;
    if (m.mode & kAttrExecutable) s.mode |= 0x04;
    s.mode |= m.mode & (kAttrPs1 | kAttrPdaExec | kAttrDupProhibit);
    s.mode |= (m.mode & kAttrSubdir) ? 0x20 : 0x10;
    s.attr = m.attr;
    s.size = size;
    (void)dir;
    std::memcpy(s.ctime, m.ctime, 8);
    std::memcpy(s.mtime, m.mtime, 8);
    return s;
}

u32 clusters(u64 bytes) { return static_cast<u32>((bytes + kClusterSize - 1) / kClusterSize); }

/// Is `key` (a meta_key) `dir_key` itself or below it?
bool key_under(const std::string& key, const std::string& dir_key) {
    return key == dir_key || (key.size() > dir_key.size() && key.compare(0, dir_key.size(), dir_key) == 0 &&
                              (dir_key.back() == ':' || key[dir_key.size()] == '/'));
}

/// The entry slots of `dir` after "." and ".." (mcman's fsindex 2, 3, ...; "" = deleted), given
/// its host children `cs`. A directory with a slot table is reconciled with the folder first (an
/// entry that vanished from outside frees its slot, one that appeared is appended, by name).
std::vector<std::string> dir_slots(int port, const Path& dir, const std::vector<Child>& cs) {
    std::vector<std::string> names;
    names.reserve(cs.size());
    for (const Child& c : cs) names.push_back(c.name);
    const auto it = S().slots.find(meta_key(port, dir));
    if (it == S().slots.end()) return names;
    std::vector<std::string>& t = it->second;
    for (std::string& n : t)
        if (!n.empty() && !std::binary_search(names.begin(), names.end(), n)) n.clear();
    for (const std::string& n : names)
        if (std::find(t.begin(), t.end(), n) == t.end()) t.push_back(n);
    return t;
}

std::vector<std::string> dir_slots(int port, const Path& dir) { return dir_slots(port, dir, list_children(port, dir)); }

/// mcman's directory length: "." and ".." plus every slot, freed ones included.
u32 dir_length(int port, const Path& dir) { return static_cast<u32>(2 + dir_slots(port, dir).size()); }

/// The slot table of `dir`, made from its current order if it has none yet. Taken before the
/// host change it records (the reference stays valid: std::map nodes do not move), so the
/// reconciliation with the folder never sees the guest's own change as one from outside.
std::vector<std::string>& slot_table(int port, const Path& dir) {
    const std::vector<std::string> cur = dir_slots(port, dir);
    auto [it, made] = S().slots.try_emplace(meta_key(port, dir), cur);
    if (!made) it->second = cur;
    return it->second;
}

/// mcman_open2: a new entry takes the first free slot of its directory, else one appended.
void slot_add(std::vector<std::string>& t, const std::string& name) {
    const auto free_slot = std::find(t.begin(), t.end(), std::string());
    if (free_slot != t.end())
        *free_slot = name;
    else
        t.push_back(name);
}

/// McSetDirEntryState(.., 0): the entry's slot stays, without EXISTS.
void slot_free(std::vector<std::string>& t, const std::string& name) {
    const auto at = std::find(t.begin(), t.end(), name);
    if (at != t.end()) at->clear();
}

/// The children of `dir` in mcman's slot order (getdir, dread).
std::vector<Child> ordered_children(int port, const Path& dir) {
    const std::vector<Child> cs = list_children(port, dir);
    std::vector<Child> out;
    for (const std::string& n : dir_slots(port, dir, cs)) {
        if (n.empty()) continue;
        for (const Child& c : cs)
            if (c.name == n) {
                out.push_back(c);
                break;
            }
    }
    return out;
}

/// Clusters a file's chain holds: its size's, or more after a write that hit a full card.
u32 file_clusters(int port, const Path& p, u32 size) {
    const auto it = S().meta.find(meta_key(port, p));
    const u32 alloc = it != S().meta.end() ? it->second.alloc : 0;
    return std::max(clusters(size), alloc);
}

u64 used_clusters(int port, const Path& dir) {
    const std::vector<Child> cs = list_children(port, dir);
    u64 used = (dir_slots(port, dir, cs).size() + 2 + 1) / 2;
    for (const Child& c : cs) {
        Path sub = dir;
        sub.push_back(c.name);
        if (c.dir)
            used += used_clusters(port, sub);
        else
            used += file_clusters(port, sub, c.size);
    }
    return used;
}

s32 free_of(int port) {
    const u64 used = used_clusters(port, {});
    return used >= kAllocatableClusters ? 0 : static_cast<s32>(kAllocatableClusters - used);
}

/// Clusters a new entry in `dir` costs the directory itself: none for a free slot, else one when
/// the length is even (mcman_open2: a new cluster when length % 2 == 0, two entries per cluster).
u32 entry_cost(int port, const Path& dir) {
    const std::vector<std::string> t = dir_slots(port, dir);
    if (std::find(t.begin(), t.end(), std::string()) != t.end()) return 0;
    return (2 + t.size()) % 2 == 0 ? 1u : 0u;
}

void close_port_handles(int port) {
    for (Handle& h : S().handles)
        if (h.used && h.port == port) h = Handle{};
}

/// Is `p` (or, for a directory, anything below it) open?
bool is_open(int port, const Path& p) {
    for (const Handle& h : S().handles) {
        if (!h.used || h.port != port || h.path.size() < p.size()) continue;
        if (std::equal(p.begin(), p.end(), h.path.begin())) return true;
    }
    return false;
}

/// Empties the card's folder (format / unformat). Only below `<root>/mc<port>`.
void wipe(int port) {
    std::error_code ec;
    const fs::path dir = card_dir(port);
    std::vector<fs::path> children;
    for (fs::directory_iterator it(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        children.push_back(it->path());
    for (const fs::path& c : children) {
        std::error_code e2;
        fs::remove_all(c, e2);  // a link is removed itself, never followed
    }
    const std::string prefix = std::to_string(port) + ":";
    for (auto it = S().meta.begin(); it != S().meta.end();) {
        if (it->first.compare(0, prefix.size(), prefix) == 0)
            it = S().meta.erase(it);
        else
            ++it;
    }
    for (auto it = S().slots.begin(); it != S().slots.end();) {
        if (it->first.compare(0, prefix.size(), prefix) == 0)
            it = S().slots.erase(it);
        else
            ++it;
    }
    S().listing = Listing{};
    mark_dirty(port);
}

/// Every operation probes the card first, as mcman's do (McDetectCard != 0 -> that answer).
s32 begin(int port, int slot) {
    const s32 r = detect(port, slot);
    if (r != kSucceed) return r;
    if (!S().cards[port].formatted) return kNoFormat;
    return kSucceed;
}

/// mcman_checkdirpath's matching (main.c): literal parts compare exactly; a '?' takes any one
/// byte, and a name that ends at a '?' matches whatever follows in the pattern ("AB??" matches
/// "AB"); '?'s right after a '*' are swallowed by it; a '*' tries every later occurrence of the
/// next pattern byte.
bool glob(const char* p, const char* s) {
    for (;;) {
        const std::size_t pos = std::strcspn(p, "?*");
        if (p[pos] == 0) return std::strcmp(p, s) == 0;
        if (std::strncmp(p, s, pos) != 0) return false;
        p += pos;
        s += pos;
        while (*p == '?') {
            if (!*s) return true;
            ++p;
            ++s;
        }
        if (*p == '*') break;
    }
    while (*p == '*' || *p == '?') ++p;
    if (!*p) return true;
    for (const char* at = std::strchr(s, *p); at; at = std::strchr(at + 1, *p))
        if (glob(p, at)) return true;
    return false;
}

Handle* handle(s32 fd) {
    if (fd < 0 || fd >= kMaxHandles) return nullptr;
    Handle& h = S().handles[fd];
    return h.used ? &h : nullptr;
}

/// A handle whose card went away is closed (mcman's invhandles); the probe answers the caller.
s32 probe_handle(Handle* h) {
    const s32 r = detect(h->port, 0);
    if (r != kSucceed) return r;
    return kSucceed;
}

}  // namespace

// ------------------------------------------------------------------------- layouts
void tbl_to_bytes(const TblEntry& e, u8 out[kTblEntrySize]) {
    std::memset(out, 0, kTblEntrySize);
    std::memcpy(out + 0, e.create, 8);
    std::memcpy(out + 8, e.modify, 8);
    put32(out + 16, e.size);
    put16(out + 20, e.attr);
    put16(out + 22, e.reserve1);
    put32(out + 24, e.reserve2);
    put32(out + 28, e.pda);
    std::memcpy(out + 32, e.name.data(), std::min<std::size_t>(e.name.size(), 31));
}

TblEntry tbl_from_bytes(const u8 in[kTblEntrySize]) {
    TblEntry e;
    std::memcpy(e.create, in + 0, 8);
    std::memcpy(e.modify, in + 8, 8);
    e.size = get32(in + 16);
    e.attr = get16(in + 20);
    e.reserve1 = get16(in + 22);
    e.reserve2 = get32(in + 24);
    e.pda = get32(in + 28);
    std::size_t n = 0;
    while (n < 32 && in[32 + n] != 0) ++n;
    e.name.assign(reinterpret_cast<const char*>(in + 32), n);
    return e;
}

// ------------------------------------------------------------------- configuration
void set_root(const fs::path& dir) {
    S().root = dir;
    for (int p = 0; p < kPorts; ++p) S().dirty[p] = true;
}

const fs::path& root() { return S().root; }

void set_device_loaded(bool loaded) { S().device = loaded; }
bool device_loaded() { return S().device; }

// ------------------------------------------------------------------------ detection
s32 detect(int port, int slot) {
    if (!valid_port(port, slot)) return kNoCard;
    State& s = S();
    Card& c = s.cards[port];
    if (!c.touched) {
        c.touched = true;
        mark_dirty(port);
    }
    std::error_code ec;
    bool present = false;
    if (!s.root.empty()) {
        const fs::path dir = card_dir(port);
        bool exists = false;
        const bool link = fileio::is_link(dir, &exists);
        if (!link && port == 0 && !exists) {
            fs::create_directories(dir, ec);
            if (ec) log_once("memory card: cannot create the port 0 folder; the port is empty", 0, to_utf8(dir).c_str());
        }
        present = !link && fs::is_directory(dir, ec);
    } else {
        log_once("memory card: no card directory is set", 0, "every port is empty");
    }
    if (!present) {
        if (c.present) {
            close_port_handles(port);
            mark_dirty(port);
        }
        c.present = false;
        c.seen = false;
        c.formatted = true;
        c.cwd.clear();
        return kNoCard;
    }
    if (!c.present) {
        c.present = true;
        c.seen = false;
        mark_dirty(port);
    }
    if (!c.seen) {
        c.seen = true;
        return c.formatted ? kChangedCard : kNoFormat;
    }
    return kSucceed;
}

s32 card_type(int port, int slot) {
    if (!valid_port(port, slot)) return kTypeNone;
    return S().cards[port].present ? kTypePs2 : kTypeNone;
}

bool formatted(int port, int slot) {
    return valid_port(port, slot) && S().cards[port].present && S().cards[port].formatted;
}

s32 free_clusters(int port, int slot) {
    if (!formatted(port, slot)) return 0;
    return free_of(port);
}

// ------------------------------------------------------------------------ files
s32 open(int port, int slot, std::string_view name, u32 flags) {
    if (const s32 r = begin(port, slot); r != kSucceed) return r;
    if (flags & kCreateFile) flags |= kAttrWriteable;
    if (name.empty()) return kNoEntry;
    State& s = S();
    int fd = 0;
    while (fd < kMaxHandles && s.handles[fd].used) ++fd;
    if (fd == kMaxHandles) return kUpLimitHandle;
    Path p;
    if (const s32 r = split(port, name, &p); r != kSucceed) return r;
    Path parent = p;
    if (!parent.empty()) parent.pop_back();
    u32 size = 0;
    const Kind k = lookup(port, p, &size);
    if (k == Kind::None && lookup(port, parent) != Kind::Dir) return kNoEntry;  // a missing directory on the way
    const bool create = (flags & (kCreateFile | kCreateDir)) != 0;
    if (k != Kind::None && (flags & kCreateDir)) return kNoEntry;  // mkdir of an existing name
    if (k == Kind::None && !create) return kNoEntry;
    std::error_code ec;
    Handle h;
    h.used = true;
    h.port = port;
    h.path = p;
    if (k == Kind::Dir) {
        // A directory opens for dread whatever the flags (mcman's drdflag handle).
        const Meta m = meta_of(port, p, true);
        if ((flags & kAttrWriteable) && !(m.mode & kAttrWriteable)) return kDeniedPermit;
        if (!(m.mode & kAttrReadable)) return kDeniedPermit;
        h.dir = true;
        const std::vector<Child> cs = ordered_children(port, p);
        Path up = p;
        if (!up.empty()) up.pop_back();
        h.entries.emplace_back(".", stat_of(meta_of(port, p, true), true, 0));
        h.entries.emplace_back("..", stat_of(meta_of(port, up, true), true, 0));
        for (const Child& c : cs) {
            Path cp = p;
            cp.push_back(c.name);
            u32 csize = c.size;
            if (c.dir) csize = dir_length(port, cp);  // a directory's length: its entries, freed ones too
            h.entries.emplace_back(c.name, stat_of(meta_of(port, cp, c.dir), c.dir, csize));
        }
        s.handles[fd] = std::move(h);
        return fd;
    }
    if (k == Kind::File) {
        const Meta m = meta_of(port, p, false);
        if ((flags & kAttrWriteable) && !(m.mode & kAttrWriteable)) return kDeniedPermit;
        if ((flags & kAttrWriteable)) {
            for (const Handle& o : s.handles)
                if (o.used && o.port == port && o.path == p && o.wr) return kDeniedPermit;
        }
        if (!(flags & kCreateFile)) {
            h.rd = (flags & kAttrReadable) && (m.mode & kAttrReadable);
            h.wr = (flags & kAttrWriteable) && (m.mode & kAttrWriteable);
            auto f = std::make_unique<std::fstream>();
            f->open(host_path(port, p), std::ios::binary | std::ios::in | (h.wr ? std::ios::out : std::ios::in));
            if (!f->is_open()) return kDeniedPermit;
            h.file = std::move(f);
            s.handles[fd] = std::move(h);
            return fd;
        }
        // O_CREAT on an existing file: mcman frees the old entry (and its clusters) and creates a
        // new, empty one in the first free slot of the directory (its own, or an earlier one).
        fs::resize_file(host_path(port, p), 0, ec);
        if (ec) return kDeniedPermit;
        std::vector<std::string>& t = slot_table(port, parent);
        slot_free(t, p.back());
        slot_add(t, p.back());
        Meta m2 = default_meta(false);
        m2.mode = static_cast<u16>(kModeNewFile | (flags & (kAttrHidden | kAttrPs1 | kAttrPdaExec)));
        set_meta(port, p, false, m2);
        mark_dirty(port);
    } else {
        // Create a new entry in `parent`.
        if (case_collision(port, parent, p.back())) {
            log_once("memory card: a name that differs only in case from an existing entry, -5", 0, join(p).c_str());
            return kDeniedPermit;
        }
        const Meta pm = meta_of(port, parent, true);
        if (!(pm.mode & kAttrWriteable)) return kDeniedPermit;
        const u32 need = entry_cost(port, parent) + ((flags & kCreateDir) ? 1u : 0u);
        if (static_cast<u32>(free_of(port)) < need) return kFullDevice;
        const fs::path hp = host_path(port, p);
        std::vector<std::string>& t = slot_table(port, parent);
        if (flags & kCreateDir) {
            if (!fs::create_directory(hp, ec) || ec) return kDeniedPermit;
            slot_add(t, p.back());
            Meta dm = default_meta(true);
            dm.mode = static_cast<u16>(kModeDir | (flags & (kAttrHidden | kAttrPs1 | kAttrPdaExec)));
            set_meta(port, p, true, dm);
            mark_dirty(port);
            return kSucceed;
        }
        {
            std::ofstream made(hp, std::ios::binary);
            if (!made.is_open()) return kDeniedPermit;
        }
        slot_add(t, p.back());
        Meta fm = default_meta(false);
        fm.mode = static_cast<u16>(kModeNewFile | (flags & (kAttrHidden | kAttrPs1 | kAttrPdaExec)));
        set_meta(port, p, false, fm);
        mark_dirty(port);
    }
    // A freshly created (or re-created) file.
    h.rd = (flags & kAttrReadable) != 0;
    h.wr = (flags & kAttrWriteable) != 0;
    auto f = std::make_unique<std::fstream>();
    f->open(host_path(port, p), std::ios::binary | std::ios::in | std::ios::out);
    if (!f->is_open()) return kDeniedPermit;
    h.file = std::move(f);
    s.handles[fd] = std::move(h);
    return fd;
}

s32 close(s32 fd) {
    Handle* h = handle(fd);
    if (!h) return kDeniedPermit;
    const int port = h->port;
    const Path p = h->path;
    const bool written = h->written;
    *h = Handle{};
    if (const s32 r = detect(port, 0); r != kSucceed) return r;
    if (written) {
        Meta m = meta_of(port, p, false);
        m.mode = static_cast<u16>(m.mode | kAttrClosed);
        set_meta(port, p, false, m);
        mark_dirty(port);
    }
    return kSucceed;
}

s32 flush(s32 fd) {
    Handle* h = handle(fd);
    if (!h) return kDeniedPermit;
    if (const s32 r = probe_handle(h); r != kSucceed) return r;
    if (h->file) h->file->flush();
    return kSucceed;
}

s32 seek(s32 fd, s32 offset, s32 origin) {
    Handle* h = handle(fd);
    if (!h) return kDeniedPermit;
    if (const s32 r = probe_handle(h); r != kSucceed) return r;
    recomp::s64 pos = 0;
    if (origin == 0) {
        pos = offset;
    } else if (origin == 2) {
        u32 size = 0;
        if (!h->dir) lookup(h->port, h->path, &size);
        pos = static_cast<recomp::s64>(size) + offset;
    } else {
        pos = static_cast<recomp::s64>(h->pos) + offset;
    }
    if (pos < 0) pos = 0;
    if (pos > 0x7FFFFFFF) pos = 0x7FFFFFFF;
    h->pos = static_cast<u32>(pos);
    return static_cast<s32>(pos);
}

s32 read(s32 fd, u32 size, std::vector<u8>* out) {
    out->clear();
    Handle* h = handle(fd);
    if (!h || !h->rd) return kDeniedPermit;
    if (const s32 r = probe_handle(h); r != kSucceed) return r;
    if (!h->file) return kDeniedPermit;
    if (size > 0x7FFFFFFFu) size = 0x7FFFFFFFu;
    out->resize(size);
    std::fstream& f = *h->file;
    f.clear();
    f.seekg(static_cast<std::streamoff>(h->pos));
    if (size) f.read(reinterpret_cast<char*>(out->data()), static_cast<std::streamsize>(size));
    const std::streamsize n = f.gcount();
    f.clear();
    out->resize(static_cast<std::size_t>(n));
    h->pos += static_cast<u32>(n);
    return static_cast<s32>(n);
}

s32 write(s32 fd, const u8* data, u32 size) {
    Handle* h = handle(fd);
    if (!h || !h->wr) return kDeniedPermit;
    if (const s32 r = probe_handle(h); r != kSucceed) return r;
    if (!h->file) return kDeniedPermit;
    const int port = h->port;
    if (size == 0) return 0;
    // Space: the file's clusters after the write against what its chain has plus what is free.
    u32 cur = 0;
    lookup(port, h->path, &cur);
    const u64 have = static_cast<u64>(file_clusters(port, h->path, cur)) + static_cast<u64>(free_of(port));
    const u64 end = static_cast<u64>(h->pos) + size;
    const u32 n = size;
    if (clusters(std::max<u64>(end, cur)) > have) {
        // mcman_write2: the first write of a handle clears CLOSED (mcman_close2 with unknown2 set);
        // then clusters are allocated and filled until mcman_fatWseek finds none, and the write
        // answers -3 before the mcman_close2 that would store the new length. So the entry keeps
        // the size it had before this call (the bytes are not visible), the chain keeps every
        // cluster it got (the card is full), and McWrite's error closes the handle.
        Meta m = meta_of(port, h->path, false);
        m.alloc = static_cast<u32>(have);
        if (!h->written) m.mode = static_cast<u16>(m.mode & ~kAttrClosed);
        set_meta(port, h->path, false, m);
        mark_dirty(port);
        *h = Handle{};
        return kFullDevice;
    }
    std::fstream& f = *h->file;
    if (n) {
        f.clear();
        f.seekp(static_cast<std::streamoff>(h->pos));
        f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
        f.flush();
        if (!f.good()) {
            f.clear();
            *h = Handle{};
            return kDeniedPermit;
        }
        h->pos += n;
        if (!h->written) {
            h->written = true;
            Meta m = meta_of(port, h->path, false);
            m.mode = static_cast<u16>(m.mode & ~kAttrClosed);
            set_meta(port, h->path, false, m);
        }
        mark_dirty(port);
    }
    return static_cast<s32>(n);
}

// ---------------------------------------------------------------------- directories
s32 get_dir(int port, int slot, std::string_view name, u32 flags, s32 maxent, std::vector<TblEntry>* out) {
    if (const s32 r = begin(port, slot); r != kSucceed) return r;
    State& s = S();
    flags &= 0xFFFF;
    if (flags == 0) {
        s.listing = Listing{};
        const std::size_t slash = name.rfind('/');
        std::string_view dirpart, pattern;
        if (slash == std::string_view::npos) {
            dirpart = std::string_view{};
            pattern = name;
        } else {
            dirpart = slash == 0 ? name.substr(0, 1) : name.substr(0, slash);
            pattern = name.substr(slash + 1);
        }
        Path dir;
        if (split(port, dirpart, &dir) != kSucceed || lookup(port, dir) != Kind::Dir) return kNoEntry;
        const std::string pat(pattern);
        std::vector<TblEntry> all;
        if (!dir.empty()) {
            Path up = dir;
            up.pop_back();
            all.push_back(tbl_of(".", meta_of(port, dir, true), true, 0));
            all.push_back(tbl_of("..", meta_of(port, up, true), true, 0));
        }
        for (const Child& c : ordered_children(port, dir)) {  // mcman_getdir2 walks the slots in order
            Path cp = dir;
            cp.push_back(c.name);
            all.push_back(tbl_of(c.name, meta_of(port, cp, c.dir), c.dir, c.size));
        }
        for (TblEntry& e : all)
            if (glob(pat.c_str(), e.name.c_str())) s.listing.entries.push_back(std::move(e));
        s.listing.valid = true;
    } else if (!s.listing.valid) {
        return kNoEntry;
    }
    s32 n = 0;
    while (n < maxent && s.listing.next < s.listing.entries.size()) {
        out->push_back(s.listing.entries[s.listing.next++]);
        ++n;
    }
    return n;
}

s32 chdir(int port, int slot, std::string_view name, std::string* cwd) {
    if (const s32 r = begin(port, slot); r != kSucceed) return r;
    Path p;
    if (split(port, name, &p) != kSucceed || lookup(port, p) != Kind::Dir) return kNoEntry;
    S().cards[port].cwd = p;
    *cwd = current_dir(port);
    return kSucceed;
}

std::string current_dir(int port) {
    if (port < 0 || port >= kPorts) return "/";
    return "/" + join(S().cards[port].cwd);
}

s32 set_file_info(int port, int slot, std::string_view name, const TblEntry& info, u32 flags) {
    if (const s32 r = begin(port, slot); r != kSucceed) return r;
    Path p;
    bool last_dot = false;
    if (split(port, name, &p, &last_dot) != kSucceed) return kNoEntry;
    const Kind k = lookup(port, p);
    if (k == Kind::None) return kNoEntry;
    const bool dir = k == Kind::Dir;
    if (flags & kAttrFile) {
        // Rename: mcman keeps 31 bytes of the new name.
        std::string nn = info.name.substr(0, std::min<std::size_t>(info.name.size(), kNameMax));
        if (nn.empty() || nn == "." || nn == ".." || nn.find('/') != std::string::npos) return kNoEntry;
        if (p.empty() || last_dot) return kNoEntry;  // the root, "." or ".."
        if (!card_name(nn)) return kNoEntry;
        Path to = p;
        to.back() = nn;
        // mcman_setinfo2 looks the new name up among the existing entries first: any match,
        // the entry itself included, is -4.
        if (nn == p.back() || lookup(port, to) != Kind::None) return kNoEntry;
        {
            Path parent = p;
            parent.pop_back();
            if (lower_ascii(nn) != lower_ascii(p.back()) && case_collision(port, parent, nn)) return kDeniedPermit;
            if (is_open(port, p)) return kDeniedPermit;
        }
    }
    Meta m = meta_of(port, p, dir);
    if (flags == 0xFEED) {
        // ps2sdk mcman's extension for file managers: the mode as listed, then created/modified.
        m.mode = info.attr;
        flags = kAttrReadable | kAttrWriteable;
    }
    if (flags & kAttrDupProhibit) m.attr = info.reserve2;
    if (flags & kAttrExecutable) {
        const u16 mask = 0x7FCF;  // 0xffff7fcf in mcman (PS1CardFlag set): every bit but EXISTS/FILE/SUBDIR
        m.mode = static_cast<u16>((m.mode & ~mask) | (info.attr & mask));
    }
    if (flags & kCreateFile) {
        const u16 mask = 0x380F;
        m.mode = static_cast<u16>((m.mode & ~mask) | (info.attr & mask));
    }
    if (flags & kAttrReadable) std::memcpy(m.ctime, info.create, 8);
    if (flags & kAttrWriteable) std::memcpy(m.mtime, info.modify, 8);
    if ((flags & kAttrFile) && info.name.substr(0, kNameMax) != p.back()) {
        std::string nn = info.name.substr(0, kNameMax);
        Path to = p;
        to.back() = nn;
        Path parent = p;
        parent.pop_back();
        std::vector<std::string>& t = slot_table(port, parent);  // before the host rename
        std::error_code ec;
        const fs::path from = host_path(port, p);
        const fs::path dest = host_path(port, to);
        if (lower_ascii(nn) == lower_ascii(p.back())) {
            // A case-only rename: through a temporary name, which Windows needs.
            const fs::path tmp = host_path(port, Path(p.begin(), p.end() - 1)) / from_utf8(".recomp-rename-tmp");
            fs::rename(from, tmp, ec);
            if (!ec) fs::rename(tmp, dest, ec);
        } else {
            fs::rename(from, dest, ec);
        }
        if (ec) return kDeniedPermit;
        move_meta(port, p, &to);
        {
            // The entry keeps its slot; a renamed directory's slot tables (and its children's)
            // move with it.
            const auto at = std::find(t.begin(), t.end(), p.back());
            if (at != t.end()) *at = nn;
            const std::string from_key = meta_key(port, p), to_key = meta_key(port, to);
            std::map<std::string, std::vector<std::string>> moved;
            for (auto it = S().slots.begin(); it != S().slots.end();) {
                if (key_under(it->first, from_key)) {
                    moved[to_key + it->first.substr(from_key.size())] = std::move(it->second);
                    it = S().slots.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto& [moved_key, moved_slots] : moved) S().slots[moved_key] = std::move(moved_slots);
        }
        p = to;
        S().listing = Listing{};
    }
    set_meta(port, p, dir, m);
    mark_dirty(port);
    return kSucceed;
}

s32 remove(int port, int slot, std::string_view name, u32 flags) {
    if (const s32 r = begin(port, slot); r != kSucceed) return r;
    if (flags != 0) {
        log_once("memory card: McDelete with flags != 0 (undelete) is not modelled", flags, "answers -4");
        return kNoEntry;
    }
    Path p;
    bool last_dot = false;
    if (split(port, name, &p, &last_dot) != kSucceed) return kNoEntry;
    if (p.empty() || last_dot) return kNoEntry;
    const Kind k = lookup(port, p);
    if (k == Kind::None) return kNoEntry;
    // No W-permission check: mcman_delete2 makes it only while PS1CardFlag is 0, and it is 1
    // unless McSetPS1CardFlag clears it.
    if (k == Kind::Dir && !list_children(port, p).empty()) return kNotEmpty;
    if (is_open(port, p)) return kDeniedPermit;
    Path parent = p;
    parent.pop_back();
    std::vector<std::string>& t = slot_table(port, parent);  // before the host change
    std::error_code ec;
    if (!fs::remove(host_path(port, p), ec) || ec) return kDeniedPermit;
    move_meta(port, p, nullptr);
    // McSetDirEntryState: the slot stays in the directory (its length does not shrink); the
    // entry's own clusters are freed, a directory's slot table with them.
    slot_free(t, p.back());
    const std::string key = meta_key(port, p);
    for (auto it = S().slots.begin(); it != S().slots.end();)
        it = key_under(it->first, key) ? S().slots.erase(it) : std::next(it);
    mark_dirty(port);
    return kSucceed;
}

s32 format(int port, int slot) {
    if (!valid_port(port, slot)) return kNoCard;
    close_port_handles(port);
    const s32 r = detect(port, slot);
    if (r < kNoFormat) return r;
    wipe(port);
    S().cards[port].formatted = true;
    S().cards[port].cwd.clear();
    return kSucceed;
}

s32 unformat(int port, int slot) {
    if (!valid_port(port, slot)) return kNoCard;
    close_port_handles(port);
    const s32 r = detect(port, slot);
    if (r < kNoFormat) return r;
    wipe(port);
    S().cards[port].formatted = false;
    // McUnformat sets cardform = 0, so the next probe re-reads the card (mcman_setdevinfos) and
    // answers -2 (sceMcResNoFormat) once; later probes answer 0 (cardform -1).
    S().cards[port].seen = false;
    S().cards[port].cwd.clear();
    return kSucceed;
}

s32 get_ent_space(int port, int slot, std::string_view name) {
    if (const s32 r = begin(port, slot); r != kSucceed) return r;
    Path p;
    if (split(port, name, &p) != kSucceed || lookup(port, p) != Kind::Dir) return kNoEntry;
    // mcman_getentspace: length & 1 (the free half of the last cluster) plus every slot without
    // EXISTS.
    const std::vector<std::string> t = dir_slots(port, p);
    const u32 freed = static_cast<u32>(std::count(t.begin(), t.end(), std::string()));
    return static_cast<s32>(((2 + t.size()) & 1u) + freed);
}

// ----------------------------------------------------------------- ioman device
s32 io_errno(s32 r) {
    if (r >= 0) return r;
    switch (r) {
    case -8: return -5;    // EIO
    case -7: return -24;   // EMFILE
    case -6: return -17;   // EEXIST
    case -5: return -13;   // EACCES
    case -4: return -2;    // ENOENT
    case -3: return -28;   // ENOSPC
    case -2: return -47;   // EFORMAT
    default: return -6;    // ENXIO
    }
}

int io_port(std::string_view device) {
    if (device.size() < 3 || (device[0] | 0x20) != 'm' || (device[1] | 0x20) != 'c') return -1;
    const std::string_view unit = device.substr(2);
    if (unit == "0") return 0;
    if (unit == "1") return 1;
    return -1;
}

s32 io_open(int port, std::string_view name, u32 flags) {
    const s32 r = detect(port, 0);
    if (r < kChangedCard) return io_errno(r);
    return io_errno(open(port, 0, name, flags));
}

s32 io_mkdir(int port, std::string_view name) {
    const s32 r = detect(port, 0);
    if (r < kChangedCard) return io_errno(r);
    return io_errno(open(port, 0, name, kCreateDir));
}

s32 io_remove(int port, std::string_view name) {
    const s32 r = detect(port, 0);
    if (r < kChangedCard) return io_errno(r);
    return io_errno(remove(port, 0, name, 0));
}

s32 io_dopen(int port, std::string_view name) {
    const s32 r = detect(port, 0);
    if (r < kChangedCard) return io_errno(r);
    return io_errno(open(port, 0, name, 0));
}

s32 io_getstat(int port, std::string_view name, Stat* st) {
    s32 r = detect(port, 0);
    if (r < kChangedCard) return io_errno(r);
    if ((r = begin(port, 0)) != kSucceed) return io_errno(r);
    Path p;
    u32 size = 0;
    if (split(port, name, &p) != kSucceed) return io_errno(kNoEntry);
    const Kind k = lookup(port, p, &size);
    if (k == Kind::None) return io_errno(kNoEntry);
    *st = stat_of(meta_of(port, p, k == Kind::Dir), k == Kind::Dir, k == Kind::Dir ? 0 : size);
    return 0;
}

s32 io_chstat(int port, std::string_view name, const Stat& st, u32 statmask) {
    const s32 r = detect(port, 0);
    if (r < kChangedCard) return io_errno(r);
    TblEntry t;
    u32 flags = 0;
    if (statmask & 0x02) {  // FIO_CST_ATTR
        flags |= kAttrDupProhibit;
        t.reserve2 = st.attr;
    }
    if (statmask & 0x01) {  // FIO_CST_MODE
        flags |= kCreateFile;
        u32 a = 0;
        if (st.mode & 0x01) a |= kAttrReadable;
        if (st.mode & 0x02) a |= kAttrWriteable;
        if (st.mode & 0x04) a |= kAttrExecutable;
        a |= st.mode & (kAttrDupProhibit | kAttrPs1 | kAttrPdaExec);
        t.attr = static_cast<u16>(a);
    }
    if (statmask & 0x08) {  // FIO_CST_CT
        flags |= kAttrReadable;
        std::memcpy(t.create, st.ctime, 8);
    }
    if (statmask & 0x20) {  // FIO_CST_MT
        flags |= kAttrWriteable;
        std::memcpy(t.modify, st.mtime, 8);
    }
    return io_errno(set_file_info(port, 0, name, t, flags));
}

s32 io_dread(s32 fd, Stat* st, std::string* name) {
    Handle* h = handle(fd);
    if (!h || !h->dir) return io_errno(kDeniedPermit);
    if (const s32 r = probe_handle(h); r != kSucceed) return io_errno(r);
    if (h->next >= h->entries.size()) return 0;
    *name = h->entries[h->next].first;
    *st = h->entries[h->next].second;
    ++h->next;
    return 1;
}

// ------------------------------------------------------------------------- reset
void reset() {
    State& s = S();
    for (Handle& h : s.handles) h = Handle{};
    for (Card& c : s.cards) c = Card{};
    s.meta.clear();
    s.slots.clear();
    s.listing = Listing{};
    for (int p = 0; p < kPorts; ++p) s.dirty[p] = true;
    s.device = false;
}

// -------------------------------------------------------------------- state hash
namespace {

void hash_tree(int port, const Path& dir, Sha256& h) {
    for (const Child& c : list_children(port, dir)) {
        Path cp = dir;
        cp.push_back(c.name);
        const std::string rel = join(cp);
        h.update(rel.data(), rel.size());
        const Meta m = meta_of(port, cp, c.dir);
        u8 rec[1 + 2 + 4 + 8 + 8 + 4];
        rec[0] = c.dir ? 'D' : 'F';
        put16(rec + 1, m.mode);
        put32(rec + 3, m.attr);
        std::memcpy(rec + 7, m.ctime, 8);
        std::memcpy(rec + 15, m.mtime, 8);
        put32(rec + 23, c.dir ? 0u : c.size);
        h.update("\0", 1);
        h.update(rec, sizeof rec);
        if (c.dir) {
            hash_tree(port, cp, h);
            h.update("/", 1);  // end of the directory
            continue;
        }
        std::ifstream f(host_path(port, cp), std::ios::binary);
        char buf[8192];
        u32 left = c.size;
        while (left && f) {
            f.read(buf, std::min<std::streamsize>(sizeof buf, left));
            const std::streamsize n = f.gcount();
            if (n <= 0) break;
            h.update(buf, static_cast<std::size_t>(n));
            left -= static_cast<u32>(n);
        }
    }
}

}  // namespace

void state_bytes(u8 out[72]) {
    State& s = S();
    for (int port = 0; port < kPorts; ++port) {
        const Card& c = s.cards[port];
        const u32 state = !c.touched ? 0u : !c.present ? 1u : !c.formatted ? 2u : 3u;
        put32(out + port * 36, state);
        if (state != 3u) {
            std::memset(s.digest[port], 0, 32);
        } else if (s.dirty[port]) {
            Sha256 h;
            hash_tree(port, {}, h);
            h.finish(s.digest[port]);
        }
        s.dirty[port] = state != 3u;
        std::memcpy(out + port * 36 + 4, s.digest[port], 32);
    }
}

}  // namespace ps2::iop::mc
