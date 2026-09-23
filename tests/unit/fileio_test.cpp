// The HLE IOP's ioman layer behind FILEIO (ps2/iop/fileio.h, STATUS.md M2.4): host: path mapping
// and the escape rules (a security boundary), open/read/write/lseek/close on a temporary host
// directory, sorted dopen/dread, the io_stat_t / io_dirent_t layouts, the errno values, the FILEIO
// RPC marshalling over SIF (what lands in EE memory), and the two ps2sdk samples that use host:
// (regress, rewinddir) run in the interpreter against a copy of tests/elf/bin/samples/host.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "ingest/ingest.h"
#include "ps2/events.h"
#include "ps2/interp.h"
#include "ps2/iop/fileio.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "ps2/sif.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"
#include "support/paths.h"

using namespace recomp;
using namespace recomp::rt;
namespace fio = ps2::iop::fileio;
namespace fs = std::filesystem;
namespace sif = ps2::sif;

namespace {

std::string g_out;
void capture(const char* bytes, std::size_t len) { g_out.append(bytes, len); }

/// A fresh temporary host root (removed again on destruction) plus a reset HLE.
struct HostDir {
    fs::path dir;
    explicit HostDir(const char* name) {
        std::error_code ec;
        dir = fs::temp_directory_path(ec) / (std::string("recomp_fileio_test_") + name);
        fs::remove_all(dir, ec);
        fs::create_directories(dir / "root", ec);
        REQUIRE(!ec);
        ps2::kernel_reset();
        g_out.clear();
        ps2::mmio_set_sio_sink(capture);
        std::string err;
        REQUIRE(fio::set_host_root(dir / "root", &err));
    }
    ~HostDir() {
        ps2::kernel_reset();
        ps2::mmio_set_sio_sink(nullptr);
        fio::set_host_root({}, nullptr);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    fs::path root() const { return fio::host_root(); }
};

void write_file(const fs::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary);
    f << text;
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

u32 le32(const u8* p) { return u32(p[0]) | (u32(p[1]) << 8) | (u32(p[2]) << 16) | (u32(p[3]) << 24); }

}  // namespace

// ------------------------------------------------------------------------ path mapping
TEST_CASE("fileio: host: and host0: map into the root; normalisation stays inside it") {
    HostDir h("map");
    const fs::path r = h.root();
    fs::path p;
    CHECK(fio::map_path("host:foo", &p) == 0);
    CHECK(p == r / "foo");
    CHECK(fio::map_path("host0:foo", &p) == 0);
    CHECK(p == r / "foo");
    CHECK(fio::map_path("host:/foo", &p) == 0);
    CHECK(p == r / "foo");
    CHECK(fio::map_path("host:\\dir\\foo", &p) == 0);
    CHECK(p == r / "dir" / "foo");
    CHECK(fio::map_path("host:a/./b//c/", &p) == 0);
    CHECK(p == r / "a" / "b" / "c");
    CHECK(fio::map_path("host:a/../b", &p) == 0);
    CHECK(p == r / "b");
    CHECK(fio::map_path("host:", &p) == 0);
    CHECK(p == r);
    CHECK(fio::map_path("host:/", &p) == 0);
    CHECK(p == r);
    // An absolute host path is just a path under the root.
    CHECK(fio::map_path("host:/etc/passwd", &p) == 0);
    CHECK(p == r / "etc" / "passwd");
}

TEST_CASE("fileio: paths that would leave the root, or are not portable names, are rejected") {
    HostDir h("escape");
    fs::path p = "untouched";
    for (const char* bad : {"host:..", "host:/..", "host:../x", "host:a/../../x", "host:\\..\\..\\x", "host0:/a/b/../../..",
                            "host:C:\\Windows", "host:c:", "host:a:b", "host:nul", "host:NUL.txt", "host:con", "host:Com1",
                            "host:lpt9.log", "host:aux", "host:prn", "host:a<b", "host:a>b", "host:a|b", "host:a?b",
                            "host:a*b", "host:a\"b", "host:dot.", "host:space ", "host:ctl\x01", "host:\xff\xfe",
                            "host:\xc0\xaf"}) {
        CAPTURE(bad);
        CHECK(fio::map_path(bad, &p) == -fio::kEACCES);
        CHECK(fio::open(bad, fio::kORdwr | fio::kOCreat) < 0);
    }
    CHECK(p == fs::path("untouched"));
    // Other devices are not the host: device.
    CHECK(fio::map_path("cdrom0:\\SYSTEM.CNF;1", &p) == -fio::kENODEV);
    CHECK(fio::map_path("mc0:/save", &p) == -fio::kENODEV);
    CHECK(fio::map_path("hostx:foo", &p) == -fio::kENODEV);
    CHECK(fio::map_path("foo", &p) == -fio::kENODEV);
    // rom0: exists but is empty (no BIOS): a missing file, as ps2sdk callers expect (M3.3).
    CHECK(fio::open("rom0:ROMVER", fio::kORdonly) == -fio::kENOENT);
    CHECK(fio::open("rom0:FONTM", fio::kORdonly) == -fio::kENOENT);
    CHECK(fio::map_path("rom:FONTM", &p) == -fio::kENOENT);
    CHECK(fio::dopen("rom0:") == -fio::kENOENT);
    // Nothing was created anywhere.
    std::error_code ec;
    CHECK(fs::is_empty(h.root(), ec));
    CHECK(std::distance(fs::directory_iterator(h.dir, ec), fs::directory_iterator()) == 1);
    // Without a root every host: access is -ENODEV.
    fio::set_host_root({}, nullptr);
    CHECK(fio::map_path("host:foo", &p) == -fio::kENODEV);
    std::string err;
    CHECK_FALSE(fio::set_host_root(h.dir / "does-not-exist", &err));
    CHECK(!err.empty());
}

#ifndef _WIN32
TEST_CASE("fileio: symbolic links below the root are rejected, in or out, dangling or not") {
    HostDir h("links");
    const fs::path r = h.root();
    std::error_code ec;
    fs::create_directories(h.dir / "outside", ec);
    write_file(h.dir / "outside" / "secret", "secret");
    write_file(r / "inside", "inside");
    fs::create_directory_symlink(h.dir / "outside", r / "out", ec);
    REQUIRE(!ec);
    fs::create_symlink(r / "inside", r / "in", ec);
    REQUIRE(!ec);
    fs::create_symlink(h.dir / "outside" / "new", r / "dangling", ec);
    REQUIRE(!ec);
    fs::path p;
    CHECK(fio::map_path("host:out/secret", &p) == -fio::kEACCES);
    CHECK(fio::map_path("host:out", &p) == -fio::kEACCES);
    CHECK(fio::map_path("host:in", &p) == -fio::kEACCES);
    CHECK(fio::open("host:out/secret", fio::kORdonly) == -fio::kEACCES);
    CHECK(fio::open("host:dangling", fio::kOWronly | fio::kOCreat) == -fio::kEACCES);
    CHECK(fio::mkdir("host:out/newdir") == -fio::kEACCES);
    CHECK(fio::remove("host:in") == -fio::kEACCES);
    fio::IoStat st;
    CHECK(fio::getstat("host:out", &st) == -fio::kEACCES);
    CHECK(fio::dopen("host:out") == -fio::kEACCES);
    CHECK_FALSE(fs::exists(h.dir / "outside" / "new"));
    CHECK_FALSE(fs::exists(h.dir / "outside" / "newdir"));
    CHECK(read_file(h.dir / "outside" / "secret") == "secret");
    // dread lists only what can be opened: the three links are left out.
    const s32 d = fio::dopen("host:");
    REQUIRE(d >= fio::kFirstFd);
    std::string name;
    CHECK(fio::dread(d, &st, &name) == 6);
    CHECK(name == "inside");
    CHECK(fio::dread(d, &st, &name) == 0);
    CHECK(fio::dclose(d) == 0);
    // The root itself may be reached through a link: it is canonicalised once.
    fs::create_directory_symlink(r, h.dir / "rootlink", ec);
    REQUIRE(!ec);
    std::string err;
    REQUIRE(fio::set_host_root(h.dir / "rootlink", &err));
    CHECK(fio::host_root() == fs::canonical(r, ec));
    CHECK(fio::getstat("host:inside", &st) == 0);
}
#endif

// ------------------------------------------------------------------------ file I/O
TEST_CASE("fileio: open/write/lseek/read/close on the host directory") {
    HostDir h("rw");
    const s32 fd = fio::open("host:/f.txt", fio::kORdwr | fio::kOCreat | fio::kOTrunc);
    REQUIRE(fd >= fio::kFirstFd);
    const std::string text = "hello world\n";
    CHECK(fio::write(fd, reinterpret_cast<const u8*>(text.data()), 12) == 12);
    CHECK(fio::lseek(fd, 0, 1) == 12);
    CHECK(fio::lseek(fd, 0, 0) == 0);
    std::vector<u8> buf;
    CHECK(fio::read(fd, 5, &buf) == 5);
    CHECK(std::string(buf.begin(), buf.end()) == "hello");
    CHECK(fio::lseek(fd, 2, 1) == 7);
    CHECK(fio::read(fd, 100, &buf) == 5);
    CHECK(std::string(buf.begin(), buf.end()) == "orld\n");
    CHECK(fio::read(fd, 100, &buf) == 0);  // end of file
    CHECK(fio::lseek(fd, -2, 2) == 10);
    CHECK(fio::lseek(fd, -20, 1) == -fio::kEINVAL);
    CHECK(fio::lseek(fd, 0, 3) == -fio::kEINVAL);
    CHECK(fio::lseek(fd, 0, 2) == 12);
    CHECK(fio::close(fd) == 0);
    CHECK(fio::close(fd) == -fio::kEBADF);
    CHECK(read_file(h.root() / "f.txt") == text);

    // O_TRUNC empties, O_APPEND always writes at the end, access modes are enforced.
    const s32 ro = fio::open("host:f.txt", fio::kORdonly);
    REQUIRE(ro >= fio::kFirstFd);
    CHECK(fio::write(ro, reinterpret_cast<const u8*>("x"), 1) == -fio::kEBADF);
    const s32 ap = fio::open("host:f.txt", fio::kOWronly | fio::kOAppend);
    REQUIRE(ap >= fio::kFirstFd);
    CHECK(ap != ro);
    CHECK(fio::read(ap, 1, &buf) == -fio::kEBADF);
    CHECK(fio::lseek(ap, 0, 0) == 0);
    CHECK(fio::write(ap, reinterpret_cast<const u8*>("!!"), 2) == 2);
    CHECK(read_file(h.root() / "f.txt") == text + "!!");
    CHECK(fio::close(ap) == 0);
    CHECK(fio::close(ro) == 0);
    const s32 tr = fio::open("host0:f.txt", fio::kOWronly | fio::kOTrunc);
    REQUIRE(tr >= fio::kFirstFd);
    CHECK(fio::close(tr) == 0);
    CHECK(read_file(h.root() / "f.txt").empty());

    // Error codes.
    CHECK(fio::open("host:missing", fio::kORdonly) == -fio::kENOENT);
    CHECK(fio::open("host:nodir/new", fio::kOWronly | fio::kOCreat) == -fio::kENOENT);
    CHECK(fio::open("host:f.txt", fio::kOWronly | fio::kOCreat | fio::kOExcl) == -fio::kEEXIST);
    CHECK(fio::open("host:", fio::kORdonly) == -fio::kEISDIR);
    CHECK(fio::read(77, 4, &buf) == -fio::kEBADF);
    CHECK(fio::write(77, reinterpret_cast<const u8*>("x"), 1) == -fio::kEBADF);
    CHECK(fio::lseek(77, 0, 0) == -fio::kEBADF);
}

TEST_CASE("fileio: console fds, tty opens, fd reuse and the handle limit") {
    HostDir h("fds");
    CHECK(fio::write(1, reinterpret_cast<const u8*>("out\n"), 4) == 4);
    const s32 tty = fio::open("tty0:", fio::kORdwr);
    CHECK(tty == fio::kFirstFd);
    CHECK(fio::write(tty, reinterpret_cast<const u8*>("tty\n"), 4) == 4);
    CHECK(g_out == "out\ntty\n");
    std::vector<u8> buf;
    CHECK(fio::read(0, 4, &buf) == 0);
    CHECK(fio::read(tty, 4, &buf) == 0);
    CHECK(fio::lseek(tty, 5, 0) == 0);
    CHECK(fio::write(0, reinterpret_cast<const u8*>("x"), 1) == -fio::kEBADF);
    CHECK(fio::close(tty) == 0);
    // Lowest free fd first.
    write_file(h.root() / "a", "a");
    std::vector<s32> fds;
    for (s32 i = 0; i < fio::kMaxHandles; ++i) {
        const s32 fd = fio::open("host:a", fio::kORdonly);
        REQUIRE(fd == fio::kFirstFd + i);
        fds.push_back(fd);
    }
    CHECK(fio::open("host:a", fio::kORdonly) == -fio::kEMFILE);
    CHECK(fio::dopen("host:") == -fio::kEMFILE);
    CHECK(fio::close(fds[5]) == 0);
    CHECK(fio::open("host:a", fio::kORdonly) == fds[5]);
    // reset() closes everything (sif::reset / kernel_reset).
    fio::reset();
    CHECK(fio::open("host:a", fio::kORdonly) == fio::kFirstFd);
}

TEST_CASE("fileio: remove / mkdir / rmdir and their error codes") {
    HostDir h("dirs");
    CHECK(fio::mkdir("host:d") == 0);
    CHECK(fs::is_directory(h.root() / "d"));
    CHECK(fio::mkdir("host:d") == -fio::kEEXIST);
    CHECK(fio::mkdir("host:") == -fio::kEEXIST);
    CHECK(fio::mkdir("host:x/y") == -fio::kENOENT);
    write_file(h.root() / "d" / "f", "f");
    CHECK(fio::rmdir("host:d") == -fio::kENOTEMPTY);
    CHECK(fio::rmdir("host:d/f") == -fio::kENOTDIR);
    CHECK(fio::rmdir("host:nothere") == -fio::kENOENT);
    CHECK(fio::rmdir("host:/") == -fio::kEACCES);
    CHECK(fio::remove("host:d") == -fio::kEISDIR);
    CHECK(fio::remove("host:nothere") == -fio::kENOENT);
    const s32 fd = fio::open("host:d/f", fio::kORdonly);
    REQUIRE(fd >= fio::kFirstFd);
    CHECK(fio::remove("host:d/f") == -fio::kEBUSY);  // same answer on Linux and Windows
    CHECK(fio::close(fd) == 0);
    CHECK(fio::remove("host:d/f") == 0);
    CHECK_FALSE(fs::exists(h.root() / "d" / "f"));
    CHECK(fio::rmdir("host:d/") == 0);
    CHECK_FALSE(fs::exists(h.root() / "d"));
    CHECK(fs::is_directory(h.root()));
}

// ------------------------------------------------------------------ directories + stat
TEST_CASE("fileio: dread returns the entries sorted by name with fixed stat values") {
    HostDir h("dread");
    const fs::path r = h.root();
    write_file(r / "b", "bb");
    write_file(r / "a", "a");
    write_file(r / "C", "ccc");
    std::error_code ec;
    fs::create_directory(r / "d", ec);
    write_file(r / "d" / "inner", "");
    const s32 fd = fio::dopen("host:/");
    REQUIRE(fd >= fio::kFirstFd);
    struct Want {
        const char* name;
        u32 mode;
        u32 size;
    };
    const Want want[] = {{"C", fio::kModeFile, 3}, {"a", fio::kModeFile, 1}, {"b", fio::kModeFile, 2}, {"d", fio::kModeDir, 0}};
    for (const Want& w : want) {
        fio::IoStat st;
        std::string name;
        CHECK(fio::dread(fd, &st, &name) == static_cast<s32>(std::strlen(w.name)));
        CHECK(name == w.name);
        CHECK(st.mode == w.mode);
        CHECK(st.size == w.size);
        CHECK(st.hisize == 0);
        CHECK(std::memcmp(st.mtime, fio::kFixedTime, 8) == 0);
    }
    fio::IoStat st;
    std::string name;
    CHECK(fio::dread(fd, &st, &name) == 0);
    CHECK(fio::dread(fd, &st, &name) == 0);
    CHECK(fio::dclose(fd) == 0);
    CHECK(fio::dclose(fd) == -fio::kEBADF);
    CHECK(fio::dread(fd, &st, &name) == -fio::kEBADF);
    CHECK(fio::dopen("host:a") == -fio::kENOTDIR);
    CHECK(fio::dopen("host:zz") == -fio::kENOENT);
    const s32 sub = fio::dopen("host0:d");
    REQUIRE(sub >= fio::kFirstFd);
    CHECK(fio::dread(sub, &st, &name) == 5);
    CHECK(name == "inner");
    CHECK(fio::dclose(sub) == 0);
}

TEST_CASE("fileio: getstat and the io_stat_t / io_dirent_t byte layouts") {
    HostDir h("stat");
    write_file(h.root() / "dummy", "hello world\n");
    fio::IoStat st;
    CHECK(fio::getstat("host:dummy", &st) == 0);
    CHECK(st.mode == 0x16u);  // FIO_SO_IFREG | IROTH | IWOTH
    CHECK(st.size == 12u);
    CHECK(fio::getstat("host:", &st) == 0);
    CHECK(st.mode == 0x27u);  // FIO_SO_IFDIR | IROTH | IWOTH | IXOTH
    CHECK(st.size == 0u);
    CHECK(fio::getstat("host:nope", &st) == -fio::kENOENT);
    CHECK(fio::chstat("host:dummy") == 0);
    CHECK(fio::chstat("host:nope") == -fio::kENOENT);

    fio::IoStat s;
    s.mode = 0x16;
    s.attr = 0x11223344;
    s.size = 0x01020304;
    s.hisize = 0x0A0B0C0D;
    std::memcpy(s.ctime, fio::kFixedTime, 8);
    std::memcpy(s.atime, fio::kFixedTime, 8);
    std::memcpy(s.mtime, fio::kFixedTime, 8);
    u8 b[fio::kIoStatSize];
    fio::stat_to_bytes(s, b);
    CHECK(le32(b + 0) == 0x16u);
    CHECK(le32(b + 4) == 0x11223344u);
    CHECK(le32(b + 8) == 0x01020304u);
    const u8 t[8] = {0, 0, 0, 0, 1, 1, 0xD0, 0x07};  // 00:00:00, day 1, month 1, year 2000
    CHECK(std::memcmp(b + 12, t, 8) == 0);
    CHECK(std::memcmp(b + 20, t, 8) == 0);
    CHECK(std::memcmp(b + 28, t, 8) == 0);
    CHECK(le32(b + 36) == 0x0A0B0C0Du);

    u8 d[fio::kIoDirentSize];
    std::memset(d, 0xEE, sizeof d);
    fio::dirent_to_bytes(s, "testfiles", d);
    CHECK(std::memcmp(d, b, fio::kIoStatSize) == 0);
    CHECK(std::string(reinterpret_cast<const char*>(d + 40)) == "testfiles");
    for (std::size_t i = 40 + 9; i < fio::kIoDirentSize; ++i) {
        CAPTURE(i);
        CHECK(d[i] == 0);  // NUL-padded name, privdata (offset 296) = 0
    }
}

// ------------------------------------------------------------------ FILEIO over SIF RPC
namespace {

constexpr u32 kPktBuf = 0x00220000u;  // EE command receive buffer
constexpr u32 kPkt = 0x00221000u;     // outgoing packet
constexpr u32 kList = 0x00222000u;    // SifDmaTransfer_t list
constexpr u32 kCd = 0x00223000u;      // SifRpcClientData_t
constexpr u32 kRecv = 0x00224000u;    // RPC receive buffer
constexpr u32 kArg = 0x00225000u;     // RPC send buffer

/// _SifSendCmd as ps2sdk lays it out: optional extra block, then the packet (sif_test.cpp).
u32 send(Ctx* c, u32 cid, u32 psize, u32 extra_src = 0, u32 extra_dest = 0, u32 extra_size = 0) {
    mem_write32(c, kPkt + 0, psize | (extra_size << 8));
    mem_write32(c, kPkt + 4, extra_size ? extra_dest : 0);
    mem_write32(c, kPkt + 8, cid);
    u32 n = 0;
    if (extra_size) {
        mem_write32(c, kList + 0, extra_src);
        mem_write32(c, kList + 4, extra_dest);
        mem_write32(c, kList + 8, extra_size);
        mem_write32(c, kList + 12, 0);
        n = 1;
    }
    mem_write32(c, kList + n * 16 + 0, kPkt);
    mem_write32(c, kList + n * 16 + 4, sif::kIopCmdBuffer);
    mem_write32(c, kList + n * 16 + 8, psize);
    mem_write32(c, kList + n * 16 + 12, sif::kDmaErt | sif::kDmaIntO);
    return sif::set_dma(c, kList, static_cast<s32>(n + 1));
}

void clear(Ctx* c, u32 addr, u32 size) {
    for (u32 i = 0; i < size; i += 4) mem_write32(c, addr + i, 0);
}

struct Rpc {
    Ctx* c;
    u32 sd = 0;
    u32 server_buf = 0;
    explicit Rpc(Ctx* ctx) : c(ctx) {
        sif::dmac_set_mask(5, true);
        sif::set_dchain(c);
        clear(c, kPkt, 64);
        mem_write32(c, kPkt + 16, kPktBuf);
        REQUIRE(send(c, sif::kCmdInitCmd, 20) != 0);
        clear(c, kPkt, 64);
        mem_write32(c, kPkt + 12, 1);
        REQUIRE(send(c, sif::kCmdInitCmd, 16) != 0);
        ack();
        clear(c, kPkt, 64);
        mem_write32(c, kPkt + 20, kPkt);
        mem_write32(c, kPkt + 28, kCd);
        mem_write32(c, kPkt + 32, sif::kServerFileio);
        REQUIRE(send(c, sif::kCmdRpcBind, 64) != 0);
        sd = mem_read32(c, kPktBuf + 36);
        server_buf = mem_read32(c, kPktBuf + 40);
        REQUIRE(sd != 0);
        ack();
    }
    void ack() {
        mem_write32(c, 0x1000E010u, 1u << 5);
        mem_write32(c, kPktBuf, 0);
        sif::set_dchain(c);
    }
    /// sceSifCallRpc(fno) with `size` bytes at kArg; returns the 4-byte result.
    s32 call(u32 fno, u32 size) {
        clear(c, kPkt, 64);
        mem_write32(c, kPkt + 20, kPkt);
        mem_write32(c, kPkt + 28, kCd);
        mem_write32(c, kPkt + 32, fno);
        mem_write32(c, kPkt + 36, size);
        mem_write32(c, kPkt + 40, kRecv);
        mem_write32(c, kPkt + 44, 4);
        mem_write32(c, kPkt + 48, 1);
        mem_write32(c, kPkt + 52, sd);
        mem_write32(c, kRecv, 0xDEADBEEFu);
        REQUIRE(send(c, sif::kCmdRpcCall, 64, kArg, server_buf, size) != 0);
        ack();
        return static_cast<s32>(mem_read32(c, kRecv));
    }
    void put_string(u32 addr, const char* s) {
        for (u32 i = 0; i <= std::strlen(s); ++i) mem_write8(c, addr + i, static_cast<u8>(s[i]));
    }
};

}  // namespace

TEST_CASE("fileio RPC: open/read/getstat/dopen/dread put the ps2sdk layouts into EE memory") {
    HostDir h("rpc");
    write_file(h.root() / "dummy", "hello world\n");
    Ctx* c = ctx_create();
    {
        Rpc rpc(c);
        // FIO_F_OPEN {mode, name[256]}
        clear(c, kArg, 272);
        mem_write32(c, kArg, fio::kORdonly);
        rpc.put_string(kArg + 4, "host:/dummy");
        const s32 fd = rpc.call(0, 272);
        CHECK(fd == fio::kFirstFd);
        // FIO_F_READ {fd, ptr, size, read_data}: 12 bytes land at an unaligned ptr, and the
        // _fio_read_data block says there is no head/tail left for the EE end function to copy.
        const u32 ptr = 0x00230003u, read_data = 0x00231000u;
        for (u32 i = 0; i < 48; i += 4) mem_write32(c, read_data + i, 0xFFFFFFFFu);
        clear(c, kArg, 16);
        mem_write32(c, kArg + 0, static_cast<u32>(fd));
        mem_write32(c, kArg + 4, ptr);
        mem_write32(c, kArg + 8, 100);
        mem_write32(c, kArg + 12, read_data);
        CHECK(rpc.call(2, 16) == 12);
        std::string got;
        for (u32 i = 0; i < 12; ++i) got.push_back(static_cast<char>(mem_read8(c, ptr + i)));
        CHECK(got == "hello world\n");
        CHECK(mem_read32(c, read_data + 0) == 0u);  // size1
        CHECK(mem_read32(c, read_data + 4) == 0u);  // size2
        // FIO_F_CLOSE {fd}
        mem_write32(c, kArg, static_cast<u32>(fd));
        CHECK(rpc.call(1, 4) == 0);
        // FIO_F_GETSTAT {io_stat_t *buf, name[256]}: 40 bytes at buf.
        const u32 stat_buf = 0x00232000u;
        clear(c, kArg, 272);
        mem_write32(c, kArg, stat_buf);
        rpc.put_string(kArg + 4, "host:dummy");
        CHECK(rpc.call(12, 272) == 0);
        CHECK(mem_read32(c, stat_buf + 0) == fio::kModeFile);
        CHECK(mem_read32(c, stat_buf + 8) == 12u);
        CHECK(mem_read8(c, stat_buf + 28 + 4) == 1u);   // mtime day
        CHECK(mem_read8(c, stat_buf + 28 + 6) == 0xD0u);  // mtime year 2000, low byte
        // FIO_F_DOPEN {name[256]}, FIO_F_DREAD {fd, io_dirent_t *buf}, FIO_F_DCLOSE {fd}
        clear(c, kArg, 256);
        rpc.put_string(kArg, "host:");
        const s32 dfd = rpc.call(9, 256);
        CHECK(dfd >= fio::kFirstFd);
        const u32 dirent = 0x00233000u;
        mem_write32(c, kArg + 0, static_cast<u32>(dfd));
        mem_write32(c, kArg + 4, dirent);
        CHECK(rpc.call(11, 8) == 5);
        CHECK(mem_read32(c, dirent + 0) == fio::kModeFile);
        CHECK(mem_read32(c, dirent + 8) == 12u);
        std::string n;
        for (u32 i = 0; mem_read8(c, dirent + 40 + i) != 0; ++i) n.push_back(static_cast<char>(mem_read8(c, dirent + 40 + i)));
        CHECK(n == "dummy");
        CHECK(rpc.call(11, 8) == 0);
        mem_write32(c, kArg, static_cast<u32>(dfd));
        CHECK(rpc.call(10, 4) == 0);
        // FIO_F_MKDIR / FIO_F_RMDIR / FIO_F_REMOVE {path[256]}
        clear(c, kArg, 256);
        rpc.put_string(kArg, "host:newdir");
        CHECK(rpc.call(7, 256) == 0);
        CHECK(fs::is_directory(h.root() / "newdir"));
        CHECK(rpc.call(8, 256) == 0);
        rpc.put_string(kArg, "host:../escape");
        CHECK(rpc.call(7, 256) == -fio::kEACCES);
        rpc.put_string(kArg, "host:dummy");
        CHECK(rpc.call(6, 256) == 0);
        CHECK_FALSE(fs::exists(h.root() / "dummy"));
        // FIO_F_WRITE to a host file: head in the argument, the rest from EE memory.
        clear(c, kArg, 272);
        mem_write32(c, kArg, fio::kOWronly | fio::kOCreat);
        rpc.put_string(kArg + 4, "host:out.txt");
        const s32 wfd = rpc.call(0, 272);
        REQUIRE(wfd >= fio::kFirstFd);
        const u32 src = 0x0023400Du;
        const char* text = "written over SIF\n";
        rpc.put_string(src, text);
        const u32 mis = 16 - (src & 15);
        clear(c, kArg, 32);
        mem_write32(c, kArg + 0, static_cast<u32>(wfd));
        mem_write32(c, kArg + 4, src);
        mem_write32(c, kArg + 8, 17);
        mem_write32(c, kArg + 12, mis);
        for (u32 i = 0; i < mis; ++i) mem_write8(c, kArg + 16 + i, static_cast<u8>(text[i]));
        CHECK(rpc.call(3, 32) == 17);
        mem_write32(c, kArg, static_cast<u32>(wfd));
        CHECK(rpc.call(1, 4) == 0);
        CHECK(read_file(h.root() / "out.txt") == text);
    }
    ctx_destroy(c);
}

// ------------------------------------------------------------- the host: samples, in-process
namespace {

/// Loads a sample ELF, runs it in the interpreter until the `frames`-th VBLANK and returns its
/// console output. The host root must already be set.
std::string run_sample(const char* name, u64 frames) {
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "samples" / name);
    REQUIRE_MESSAGE(r.ok, r.error);
    Ctx* c = ctx_create();
    for (const Segment& seg : r.image.segments) {
        const u32 phys = seg.vaddr & kPhysMask;
        REQUIRE(phys + seg.memsz <= kRamSize);
        if (seg.filesz) std::memcpy(c->ram + phys, seg.bytes.data(), seg.filesz);
    }
    c->pc = r.image.entry;
    c->gpr[29].d[0] = 0x02000000u - 16;  // main_stub's initial $sp
    ps2::events_set_frame_limit(frames);
    ps2::interp_run(c, 2000000000);
    CHECK(c->exited);
    CHECK(c->exit_code == 0);  // stopped by the frame limit
    ps2::mmio_flush(c);
    ctx_destroy(c);
    return g_out;
}

void copy_sample_host(const fs::path& to) {
    std::error_code ec;
    fs::copy(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "samples" / "host", to,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    REQUIRE(!ec);
}

}  // namespace

TEST_CASE("regress.elf: all 14 libcglue stdio tests pass against the sample's host directory") {
    HostDir h("regress");
    copy_sample_host(h.root());
    const std::string out = run_sample("regress.elf", 60);  // 1 s: the tests run before sleep(10)
    CAPTURE(out);
    CHECK(out.find("Running 14 tests") != std::string::npos);
    CHECK(out.find("FAILURE") == std::string::npos);
    CHECK(out.find("\nSUCCESS: all tests passed!\n") != std::string::npos);
    CHECK(out.find("fn testfiles/dummy mode 100666, size 12\n time Sat Jan  1 00:00:00 2000\n") !=
          std::string::npos);
    CHECK(out.find("fn testfiles/ mode 40777, size 0\n time Sat Jan  1 00:00:00 2000\n") != std::string::npos);
    CHECK(out.find("entry[0] = dummy\nentry[1] = dummy2\nentry[0] = dummy\nentry[1] = dummy2\n") !=
          std::string::npos);
    // What the tests leave behind: fwrite's file stays, create/remove's and mkdir/rmdir's do not.
    CHECK(read_file(h.root() / "testfiles" / "dummy") == "hello world\n");
    CHECK(read_file(h.root() / "testfiles" / "dummy2") == "hehello world");
    CHECK_FALSE(fs::exists(h.root() / "dummydir"));
}

TEST_CASE("rewinddir.elf: lists host:/ twice, sorted, with directory types") {
    HostDir h("rewinddir");
    copy_sample_host(h.root());
    write_file(h.root() / "b.txt", "b");
    std::error_code ec;
    fs::create_directory(h.root() / "a_dir", ec);
    const std::string out = run_sample("rewinddir.elf", 300);  // init_scr + sleep(3) first
    const std::string listing = "a_dir -> Directory\nb.txt -> File\ntestfiles -> Directory\n";
    CHECK(out == "\n\nStarting rewinddir TESTS...\n" + listing + "\n\nExecuting rewinddir function...\n" + listing +
                     "\n\nTest finished!\n");
}
