// ioman layer of the HLE IOP: console ttys + the `host:` directory (ps2/iop/fileio.h, which
// documents the path rules and the deterministic stat values; DECISIONS.md #22). Only
// std::filesystem / iostreams on the host side, plus GetFileAttributesW on Windows to see reparse
// points (libstdc++'s symlink_status does not report them there). Built with -fno-exceptions, so
// every std::filesystem call uses its error_code overload.
#include "ps2/iop/fileio.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>
#include <system_error>

#include "iop_internal.h"
#include "ps2/iop/memcard.h"
#include "ps2/mmio.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ps2::iop::fileio {

namespace fs = std::filesystem;

namespace {

struct Entry {
    std::string name;
    IoStat st;
};

struct Handle {
    enum class Kind { Free, Tty, File, Dir, Mc };  // Mc: an mcman handle (mc_fd) of mc0:/mc1:
    Kind kind = Kind::Free;
    u32 flags = 0;
    fs::path path;
    std::unique_ptr<std::fstream> file;
    recomp::u64 pos = 0;
    std::vector<Entry> entries;  // Dir: sorted snapshot taken at dopen
    std::size_t next = 0;
    s32 mc_fd = -1;
};

struct State {
    fs::path root;
    Handle handles[kMaxHandles];
};

State& S() {
    static State s;
    return s;
}

// ------------------------------------------------------------------------- helpers
void put32(u8* p, u32 v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (8 * i));
}

fs::path from_utf8(std::string_view s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string to_utf8(const fs::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

bool valid_utf8(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const u8 c = static_cast<u8>(s[i]);
        std::size_t n = 0;
        u32 cp = 0;
        if (c < 0x80) {
            ++i;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            n = 1;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            n = 2;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            n = 3;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + n >= s.size()) return false;  // truncated sequence
        for (std::size_t k = 1; k <= n; ++k) {
            const u8 cc = static_cast<u8>(s[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        // Overlong forms, surrogates and values past U+10FFFF do not convert on Windows.
        if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000)) return false;
        if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return false;
        i += n + 1;
    }
    return true;
}

}  // namespace

/// A file name that means the same file on Linux and Windows (ps2/iop/fileio.h).
bool portable_name(std::string_view c) {
    if (c.empty() || c == "." || c == "..") return false;
    for (const char ch : c) {
        const u8 b = static_cast<u8>(ch);
        if (b < 0x20 || b == 0x7F) return false;
        if (std::strchr("<>:\"|?*\\/", ch) != nullptr) return false;
    }
    if (c.back() == '.' || c.back() == ' ') return false;
    // Windows device names, with or without an extension ("nul.txt" is NUL too).
    std::string base(c.substr(0, c.find('.')));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    for (char& ch : base)
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL") return false;
    if (base.size() == 4 && (base.compare(0, 3, "COM") == 0 || base.compare(0, 3, "LPT") == 0) && base[3] >= '0' &&
        base[3] <= '9')
        return false;
    return valid_utf8(c);
}

/// True when `p` exists and is a symbolic link (Windows: any reparse point). `exists` reports
/// whether anything is there at all.
bool is_link(const fs::path& p, bool* exists) {
#ifdef _WIN32
    const DWORD a = GetFileAttributesW(p.c_str());
    *exists = a != INVALID_FILE_ATTRIBUTES;
    return *exists && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    std::error_code ec;
    const fs::file_status s = fs::symlink_status(p, ec);
    *exists = !ec && s.type() != fs::file_type::not_found && s.type() != fs::file_type::none;
    return *exists && s.type() == fs::file_type::symlink;
#endif
}

namespace {

s32 reject(std::string_view guest, const char* why) {
    const std::string line = std::string(guest) + " (" + why + ")";
    u32 key = 2166136261u;  // FNV-1a: one log line per distinct rejected path
    for (const char ch : line) key = (key ^ static_cast<u8>(ch)) * 16777619u;
    log_once("fileio: host: path rejected, -EACCES", key, line.c_str());
    return -kEACCES;
}

s32 alloc_handle() {
    State& s = S();
    for (s32 i = 0; i < kMaxHandles; ++i)
        if (s.handles[i].kind == Handle::Kind::Free) return i;
    return -1;
}

Handle* handle(s32 fd, Handle::Kind kind) {
    if (fd < kFirstFd || fd >= kFirstFd + kMaxHandles) return nullptr;
    Handle& h = S().handles[fd - kFirstFd];
    return h.kind == kind ? &h : nullptr;
}

bool fixed_stat(const fs::path& p, IoStat* st) {
    std::error_code ec;
    const fs::file_status s = fs::status(p, ec);
    if (ec) return false;
    *st = IoStat{};
    std::memcpy(st->ctime, kFixedTime, 8);
    std::memcpy(st->atime, kFixedTime, 8);
    std::memcpy(st->mtime, kFixedTime, 8);
    if (s.type() == fs::file_type::directory) {
        st->mode = kModeDir;
        return true;
    }
    if (s.type() != fs::file_type::regular) return false;
    const std::uintmax_t size = fs::file_size(p, ec);
    if (ec) return false;
    st->mode = kModeFile;
    st->size = static_cast<u32>(size);
    st->hisize = static_cast<u32>(static_cast<recomp::u64>(size) >> 32);
    return true;
}

bool is_console_fd(s32 fd) { return fd == 1 || fd == 2; }

/// `mc0:`/`mc1:` names: the port (the rest of the name in `rest`), -1 for other devices.
/// Without a loaded mcman module the device does not exist (-ENODEV in `err`).
int mc_name(std::string_view name, std::string_view* rest, s32* err) {
    const std::size_t colon = name.find(':');
    if (colon == std::string_view::npos) return -1;
    const int port = mc::io_port(name.substr(0, colon));
    if (port < 0) return -1;
    *rest = name.substr(colon + 1);
    *err = mc::device_loaded() ? 0 : -kENODEV;
    if (*err) log_once("fileio: mc0:/mc1: but no mcman module is loaded", 0, "returns -ENODEV");
    return port;
}

void to_iostat(const mc::Stat& m, IoStat* st) {
    *st = IoStat{};
    st->mode = m.mode;
    st->attr = m.attr;
    st->size = m.size;
    std::memcpy(st->ctime, m.ctime, 8);
    std::memcpy(st->mtime, m.mtime, 8);
}

}  // namespace

// --------------------------------------------------------------------------- layouts
void stat_to_bytes(const IoStat& st, u8 out[kIoStatSize]) {
    put32(out + 0, st.mode);
    put32(out + 4, st.attr);
    put32(out + 8, st.size);
    std::memcpy(out + 12, st.ctime, 8);
    std::memcpy(out + 20, st.atime, 8);
    std::memcpy(out + 28, st.mtime, 8);
    put32(out + 36, st.hisize);
}

void dirent_to_bytes(const IoStat& st, std::string_view name, u8 out[kIoDirentSize]) {
    std::memset(out, 0, kIoDirentSize);
    stat_to_bytes(st, out);
    const std::size_t n = std::min(name.size(), kNameMax - 1);
    std::memcpy(out + kIoStatSize, name.data(), n);
    // privdata (offset 296) stays 0.
}

// ------------------------------------------------------------------------ host root
bool set_host_root(const fs::path& dir, std::string* error) {
    if (dir.empty()) {
        S().root.clear();
        return true;
    }
    std::error_code ec;
    const fs::path canon = fs::canonical(dir, ec);
    if (ec || !fs::is_directory(canon, ec)) {
        if (error) *error = "host directory '" + to_utf8(dir) + "' does not exist or is not a directory";
        return false;
    }
    S().root = canon;
    return true;
}

const fs::path& host_root() { return S().root; }

s32 map_path(std::string_view guest, fs::path* out) {
    const std::size_t colon = guest.find(':');
    if (colon == std::string_view::npos) return -kENODEV;
    const std::string_view device = guest.substr(0, colon);
    // The ROM device exists on every PS2 (romdrv), but there is no BIOS image and never will be:
    // it is an empty device, so every rom0:/rom: name is a missing file (-ENOENT), which is how
    // ps2sdk callers expect an absent ROM file to fail (gsKit's rom0:FONTM, M3.3).
    if (device == "rom0" || device == "rom") {
        log_once("fileio: rom0: has no files (no BIOS)", 0, "returns -ENOENT");
        return -kENOENT;
    }
    if (device != "host" && device != "host0") return -kENODEV;
    const fs::path& root = S().root;
    if (root.empty()) {
        log_once("fileio: host: access but no host directory is set", 0, "returns -ENODEV");
        return -kENODEV;
    }
    std::vector<std::string_view> parts;
    std::string_view rest = guest.substr(colon + 1);
    while (!rest.empty()) {
        const std::size_t sep = rest.find_first_of("/\\");
        const std::string_view c = rest.substr(0, sep);
        rest = sep == std::string_view::npos ? std::string_view{} : rest.substr(sep + 1);
        if (c.empty() || c == ".") continue;
        if (c == "..") {
            if (parts.empty()) return reject(guest, "'..' above the host root");
            parts.pop_back();
            continue;
        }
        if (!portable_name(c)) return reject(guest, "not a portable file name");
        parts.push_back(c);
    }
    fs::path p = root;
    bool exists = true;
    for (const std::string_view c : parts) {
        p /= from_utf8(c);
        if (exists && is_link(p, &exists)) return reject(guest, "symbolic link / reparse point");
    }
    *out = p;
    return 0;
}

// ------------------------------------------------------------------------ operations
s32 open(std::string_view name, u32 flags) {
    const s32 slot = alloc_handle();
    if (name.rfind("tty", 0) == 0) {
        if (slot < 0) return -kEMFILE;
        Handle& h = S().handles[slot];
        h = Handle{};
        h.kind = Handle::Kind::Tty;
        h.flags = flags;
        return kFirstFd + slot;
    }
    std::string_view rest;
    s32 err = 0;
    if (const int port = mc_name(name, &rest, &err); port >= 0) {
        if (err) return err;
        if (slot < 0) return -kEMFILE;
        const s32 r = mc::io_open(port, rest, flags);
        if (r < 0) return r;
        Handle& h = S().handles[slot];
        h = Handle{};
        h.kind = Handle::Kind::Mc;
        h.flags = flags;
        h.mc_fd = r;
        return kFirstFd + slot;
    }
    fs::path p;
    if (const s32 e = map_path(name, &p); e < 0) return e;
    if (slot < 0) return -kEMFILE;
    std::error_code ec;
    const fs::file_status s = fs::status(p, ec);
    const bool exists = !ec && fs::exists(s);
    if (exists && s.type() == fs::file_type::directory) return -kEISDIR;
    if (exists && s.type() != fs::file_type::regular) return -kEACCES;
    const u32 access = flags & 3u;
    const bool writable = access == kOWronly || access == kORdwr;
    if (!exists) {
        if (!(flags & kOCreat)) return -kENOENT;
        if (!fs::is_directory(p.parent_path(), ec)) return -kENOENT;
        std::ofstream create(p, std::ios::binary);
        if (!create.is_open()) return -kEACCES;
    } else {
        if ((flags & kOCreat) && (flags & kOExcl)) return -kEEXIST;
        if ((flags & kOTrunc) && writable) {
            fs::resize_file(p, 0, ec);
            if (ec) return -kEACCES;
        }
    }
    auto f = std::make_unique<std::fstream>();
    std::ios::openmode mode = std::ios::binary | std::ios::in;
    if (writable) mode |= std::ios::out;
    f->open(p, mode);
    if (!f->is_open()) return -kEACCES;
    Handle& h = S().handles[slot];
    h = Handle{};
    h.kind = Handle::Kind::File;
    h.flags = flags;
    h.path = p;
    h.file = std::move(f);
    return kFirstFd + slot;
}

s32 close(s32 fd) {
    if (fd >= 0 && fd < kFirstFd) return 0;
    if (Handle* m = handle(fd, Handle::Kind::Mc)) {
        const s32 r = mc::io_errno(mc::close(m->mc_fd));
        *m = Handle{};
        return r;
    }
    Handle* h = handle(fd, Handle::Kind::File);
    if (!h) h = handle(fd, Handle::Kind::Tty);
    if (!h) return -kEBADF;
    *h = Handle{};
    return 0;
}

s32 read(s32 fd, u32 size, std::vector<u8>* out) {
    out->clear();
    if (fd == 0 || handle(fd, Handle::Kind::Tty)) {
        log_once("fileio: read from the console", 0, "returns 0 (end of file): there is no console input");
        return 0;
    }
    if (Handle* m = handle(fd, Handle::Kind::Mc)) return mc::io_errno(mc::read(m->mc_fd, size, out));
    Handle* h = handle(fd, Handle::Kind::File);
    if (!h) return -kEBADF;
    if ((h->flags & 3u) == kOWronly) return -kEBADF;
    if (size > 0x7FFFFFFFu) return -kEINVAL;
    out->resize(size);
    std::fstream& f = *h->file;
    f.clear();
    f.seekg(static_cast<std::streamoff>(h->pos));
    if (size) f.read(reinterpret_cast<char*>(out->data()), static_cast<std::streamsize>(size));
    const std::streamsize n = f.gcount();
    f.clear();
    out->resize(static_cast<std::size_t>(n));
    h->pos += static_cast<recomp::u64>(n);
    return static_cast<s32>(n);
}

s32 write(s32 fd, const u8* data, u32 size) {
    if (is_console_fd(fd) || handle(fd, Handle::Kind::Tty)) {
        ps2::mmio_console_write(reinterpret_cast<const char*>(data), size);
        return static_cast<s32>(size);
    }
    if (Handle* m = handle(fd, Handle::Kind::Mc)) return mc::io_errno(mc::write(m->mc_fd, data, size));
    Handle* h = handle(fd, Handle::Kind::File);
    if (!h) return -kEBADF;
    const u32 access = h->flags & 3u;
    if (access != kOWronly && access != kORdwr) return -kEBADF;
    if (size > 0x7FFFFFFFu) return -kEINVAL;
    std::fstream& f = *h->file;
    f.clear();
    if (h->flags & kOAppend) {
        f.seekp(0, std::ios::end);
    } else {
        f.seekp(static_cast<std::streamoff>(h->pos));
    }
    const std::streamoff at = f.tellp();
    if (size) f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    f.flush();
    if (!f.good() || at < 0) {
        f.clear();
        return -kEIO;
    }
    h->pos = static_cast<recomp::u64>(at) + size;
    return static_cast<s32>(size);
}

s32 lseek(s32 fd, s32 offset, s32 whence) {
    if ((fd >= 0 && fd < kFirstFd) || handle(fd, Handle::Kind::Tty)) return 0;
    if (Handle* m = handle(fd, Handle::Kind::Mc)) return mc::io_errno(mc::seek(m->mc_fd, offset, whence));
    Handle* h = handle(fd, Handle::Kind::File);
    if (!h) return -kEBADF;
    recomp::s64 base = 0;
    switch (whence) {
    case 0:
        base = 0;
        break;
    case 1:
        base = static_cast<recomp::s64>(h->pos);
        break;
    case 2: {
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(h->path, ec);
        if (ec) return -kEIO;
        base = static_cast<recomp::s64>(size);
        break;
    }
    default:
        return -kEINVAL;
    }
    const recomp::s64 pos = base + offset;
    if (pos < 0 || pos > 0x7FFFFFFF) return -kEINVAL;
    h->pos = static_cast<recomp::u64>(pos);
    return static_cast<s32>(pos);
}

s32 remove(std::string_view name) {
    std::string_view rest;
    s32 err = 0;
    if (const int port = mc_name(name, &rest, &err); port >= 0) return err ? err : mc::io_remove(port, rest);
    fs::path p;
    if (const s32 e = map_path(name, &p); e < 0) return e;
    std::error_code ec;
    const fs::file_status s = fs::status(p, ec);
    if (ec || !fs::exists(s)) return -kENOENT;
    if (s.type() == fs::file_type::directory) return -kEISDIR;
    // Linux would unlink an open file, Windows refuses: refuse on both so the guest sees one answer.
    for (const Handle& h : S().handles) {
        if (h.kind == Handle::Kind::File && fs::equivalent(h.path, p, ec)) return -kEBUSY;
    }
    if (!fs::remove(p, ec) || ec) return -kEACCES;
    return 0;
}

s32 mkdir(std::string_view name) {
    std::string_view rest;
    s32 err = 0;
    if (const int port = mc_name(name, &rest, &err); port >= 0) return err ? err : mc::io_mkdir(port, rest);
    fs::path p;
    if (const s32 e = map_path(name, &p); e < 0) return e;
    std::error_code ec;
    if (fs::exists(fs::status(p, ec))) return -kEEXIST;
    if (!fs::is_directory(p.parent_path(), ec)) return -kENOENT;
    if (!fs::create_directory(p, ec) || ec) return -kEACCES;
    return 0;
}

s32 rmdir(std::string_view name) {
    std::string_view rest;
    s32 err = 0;
    if (const int port = mc_name(name, &rest, &err); port >= 0) return err ? err : mc::io_remove(port, rest);
    fs::path p;
    if (const s32 e = map_path(name, &p); e < 0) return e;
    if (p == S().root) return reject(name, "rmdir of the host root");
    std::error_code ec;
    const fs::file_status s = fs::status(p, ec);
    if (ec || !fs::exists(s)) return -kENOENT;
    if (s.type() != fs::file_type::directory) return -kENOTDIR;
    const fs::directory_iterator it(p, ec);
    if (ec) return -kEACCES;
    if (it != fs::directory_iterator()) return -kENOTEMPTY;
    if (!fs::remove(p, ec) || ec) return -kEACCES;
    return 0;
}

s32 dopen(std::string_view name) {
    std::string_view rest;
    s32 err = 0;
    if (const int port = mc_name(name, &rest, &err); port >= 0) {
        if (err) return err;
        const s32 slot = alloc_handle();
        if (slot < 0) return -kEMFILE;
        const s32 r = mc::io_dopen(port, rest);
        if (r < 0) return r;
        Handle& h = S().handles[slot];
        h = Handle{};
        h.kind = Handle::Kind::Mc;
        h.mc_fd = r;
        return kFirstFd + slot;
    }
    fs::path p;
    if (const s32 e = map_path(name, &p); e < 0) return e;
    const s32 slot = alloc_handle();
    if (slot < 0) return -kEMFILE;
    std::error_code ec;
    const fs::file_status s = fs::status(p, ec);
    if (ec || !fs::exists(s)) return -kENOENT;
    if (s.type() != fs::file_type::directory) return -kENOTDIR;
    std::vector<Entry> entries;
    fs::directory_iterator it(p, ec);
    if (ec) return -kEACCES;
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const fs::path child = it->path();
        Entry e;
        e.name = to_utf8(child.filename());
        if (e.name.size() >= kNameMax || !portable_name(e.name)) continue;
        bool exists = false;
        if (is_link(child, &exists) || !exists) continue;
        if (!fixed_stat(child, &e.st)) continue;  // sockets, fifos, devices: not listed
        entries.push_back(std::move(e));
    }
    if (ec) return -kEIO;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
    Handle& h = S().handles[slot];
    h = Handle{};
    h.kind = Handle::Kind::Dir;
    h.path = p;
    h.entries = std::move(entries);
    return kFirstFd + slot;
}

s32 dclose(s32 fd) {
    if (Handle* m = handle(fd, Handle::Kind::Mc)) {
        const s32 r = mc::io_errno(mc::close(m->mc_fd));
        *m = Handle{};
        return r;
    }
    Handle* h = handle(fd, Handle::Kind::Dir);
    if (!h) return -kEBADF;
    *h = Handle{};
    return 0;
}

s32 dread(s32 fd, IoStat* st, std::string* name) {
    if (Handle* m = handle(fd, Handle::Kind::Mc)) {
        mc::Stat ms;
        const s32 r = mc::io_dread(m->mc_fd, &ms, name);
        if (r > 0) to_iostat(ms, st);
        return r;
    }
    Handle* h = handle(fd, Handle::Kind::Dir);
    if (!h) return -kEBADF;
    if (h->next >= h->entries.size()) return 0;
    const Entry& e = h->entries[h->next++];
    *st = e.st;
    *name = e.name;
    return static_cast<s32>(e.name.size());
}

s32 getstat(std::string_view name, IoStat* st) {
    std::string_view rest;
    s32 err = 0;
    if (const int port = mc_name(name, &rest, &err); port >= 0) {
        if (err) return err;
        mc::Stat ms;
        const s32 r = mc::io_getstat(port, rest, &ms);
        if (r >= 0) to_iostat(ms, st);
        return r;
    }
    fs::path p;
    if (const s32 e = map_path(name, &p); e < 0) return e;
    std::error_code ec;
    if (!fs::exists(fs::status(p, ec))) return -kENOENT;
    if (!fixed_stat(p, st)) return -kEACCES;
    return 0;
}

s32 chstat(std::string_view name, u32 cbit, const IoStat& st) {
    std::string_view rest;
    s32 err = 0;
    if (const int port = mc_name(name, &rest, &err); port >= 0) {
        if (err) return err;
        mc::Stat ms;
        ms.mode = st.mode;
        ms.attr = st.attr;
        std::memcpy(ms.ctime, st.ctime, 8);
        std::memcpy(ms.mtime, st.mtime, 8);
        return mc::io_chstat(port, rest, ms, cbit);
    }
    IoStat tmp;
    return getstat(name, &tmp);
}

void reset() {
    for (Handle& h : S().handles) h = Handle{};
}

}  // namespace ps2::iop::fileio
