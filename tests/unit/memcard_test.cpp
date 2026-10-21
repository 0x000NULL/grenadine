// The HLE memory card (ps2/iop/memcard.h, STATUS.md M4.3, DECISIONS #58): mcman's file system on a
// temporary host folder: detection and presence, name and path rules, listings (order, "." / "..",
// wildcards, attributes, the 64-byte sceMcTblGetDir layout), free-space accounting of an 8 MB
// card, the sceMcRes* answers libmc callers expect, format / unformat, set-file-info and rename,
// the mc0: ioman device behind fileio (errno mapping) and the state-hash item.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "ps2/iop/fileio.h"
#include "ps2/iop/memcard.h"
#include "ps2/kernel.h"

using namespace recomp;
namespace mc = ps2::iop::mc;
namespace fio = ps2::iop::fileio;
namespace fs = std::filesystem;

namespace {

/// A fresh card root in the temp directory (removed on destruction) and a reset HLE.
struct Cards {
    fs::path dir;
    explicit Cards(const char* name) {
        std::error_code ec;
        dir = fs::temp_directory_path(ec) / (std::string("recomp_memcard_test_") + name);
        fs::remove_all(dir, ec);
        ps2::kernel_reset();
        mc::set_root(dir);
    }
    ~Cards() {
        ps2::kernel_reset();
        mc::set_root({});
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    fs::path card(int port) const { return dir / ("mc" + std::to_string(port)); }
};

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void touch(const fs::path& p, std::size_t size) {
    std::ofstream f(p, std::ios::binary);
    for (std::size_t i = 0; i < size; ++i) f.put(static_cast<char>(i));
}

/// Probes port 0 once (the first probe answers -1) so later calls answer normally.
void ready(int port = 0) { REQUIRE(mc::detect(port, 0) == mc::kChangedCard); }

std::vector<mc::TblEntry> dir_of(const char* name, int port = 0) {
    std::vector<mc::TblEntry> v;
    const s32 r = mc::get_dir(port, 0, name, 0, 64, &v);
    REQUIRE(r == static_cast<s32>(v.size()));
    return v;
}

s32 write_file(const char* name, const std::string& bytes) {
    const s32 fd = mc::open(0, 0, name, mc::kCreateFile | mc::kAttrWriteable);
    if (fd < 0) return fd;
    const s32 w = mc::write(fd, reinterpret_cast<const u8*>(bytes.data()), static_cast<u32>(bytes.size()));
    const s32 c = mc::close(fd);
    return w < 0 ? w : c;
}

}  // namespace

TEST_CASE("memcard: detection - port 0 is created on demand, -1 then 0; port 1 needs its folder") {
    Cards c("detect");
    CHECK_FALSE(fs::exists(c.dir));  // nothing is created before the guest touches a card
    CHECK(mc::card_type(0, 0) == mc::kTypeNone);
    CHECK(mc::detect(0, 0) == mc::kChangedCard);
    CHECK(fs::is_directory(c.card(0)));
    CHECK(mc::detect(0, 0) == mc::kSucceed);
    CHECK(mc::card_type(0, 0) == mc::kTypePs2);
    CHECK(mc::formatted(0, 0));
    CHECK(mc::detect(1, 0) == mc::kNoCard);
    CHECK(mc::card_type(1, 0) == mc::kTypeNone);
    CHECK(mc::free_clusters(1, 0) == 0);
    CHECK(mc::detect(0, 1) == mc::kNoCard);  // no multitap
    CHECK(mc::detect(2, 0) == mc::kNoCard);
    // Inserting a card in port 1 = creating its folder; it is new, so -1 first.
    fs::create_directories(c.card(1));
    CHECK(mc::detect(1, 0) == mc::kChangedCard);
    CHECK(mc::detect(1, 0) == mc::kSucceed);
    // An operation on a card nobody probed answers the probe and does nothing.
    ps2::kernel_reset();
    CHECK(mc::open(0, 0, "/x", mc::kCreateFile) == mc::kChangedCard);
    CHECK_FALSE(fs::exists(c.card(0) / "x"));
    CHECK(mc::open(0, 0, "/x", mc::kCreateFile) >= 0);
}

TEST_CASE("memcard: free space - 8000 clusters on an empty card, files and directory entries use clusters") {
    Cards c("free");
    ready();
    CHECK(mc::free_clusters(0, 0) == 8000);  // 8001 allocatable, the root's first cluster used
    // "." and ".." fill the root's first cluster: the first entry needs a second one.
    REQUIRE(mc::open(0, 0, "/SAVE", mc::kCreateDir) == 0);
    CHECK(mc::free_clusters(0, 0) == 8000 - 1 - 1);  // root cluster 2 + SAVE's own cluster
    REQUIRE(write_file("/SAVE/a", std::string(1024, 'a')) == 0);  // entry 3 of SAVE: a new cluster + 1 data
    CHECK(mc::free_clusters(0, 0) == 8000 - 2 - 2);
    REQUIRE(write_file("/SAVE/b", std::string(1025, 'b')) == 0);  // entry 4 fits, 2 data clusters
    CHECK(mc::free_clusters(0, 0) == 8000 - 4 - 2);
    REQUIRE(write_file("/SAVE/c", "") == 0);  // an empty file has no data cluster; entry 5: a cluster
    CHECK(mc::free_clusters(0, 0) == 8000 - 6 - 1);
    // The host tree is the truth: a file dropped in from outside counts too.
    touch(c.card(0) / "SAVE" / "d", 4096);
    CHECK(mc::free_clusters(0, 0) == 8000 - 7 - 4);
    REQUIRE(mc::remove(0, 0, "/SAVE/d", 0) == 0);
    REQUIRE(mc::remove(0, 0, "/SAVE/b", 0) == 0);
    // Root 2 + SAVE 3 + a 1 + c 0: b's and d's data are free again, but SAVE keeps its length 6
    // (mcman's delete only clears EXISTS; mcman_getentspace counts the freed slots).
    CHECK(mc::free_clusters(0, 0) == 8001 - 6);
    CHECK(mc::get_ent_space(0, 0, "/SAVE") == 2);
}

TEST_CASE("memcard: directory slots - a deleted entry keeps its slot, new entries take the first free one") {
    Cards c("slots");
    ready();
    REQUIRE(mc::open(0, 0, "/S", mc::kCreateDir) == 0);
    for (const char* n : {"z1", "a2", "m3"}) REQUIRE(write_file((std::string("/S/") + n).c_str(), "x") == 0);
    auto names = [](const std::vector<mc::TblEntry>& v) {
        std::string s;
        for (const mc::TblEntry& e : v) s += e.name + " ";
        return s;
    };
    CHECK(names(dir_of("/S/*")) == ". .. z1 a2 m3 ");  // mcman_getdir2 walks the slots in order
    CHECK(mc::get_ent_space(0, 0, "/S") == 1);          // length 5: half a cluster free
    const s32 used = 8001 - mc::free_clusters(0, 0);    // root 2 + S 3 + 3 files
    CHECK(used == 8);
    REQUIRE(mc::remove(0, 0, "/S/z1", 0) == 0);
    CHECK(names(dir_of("/S/*")) == ". .. a2 m3 ");
    CHECK(mc::get_ent_space(0, 0, "/S") == 2);
    CHECK(8001 - mc::free_clusters(0, 0) == used - 1);  // z1's data cluster only
    // A new entry takes z1's slot (mcman_getdirinfo's maxent: the first slot without EXISTS) and
    // needs no directory cluster.
    REQUIRE(mc::open(0, 0, "/S/sub", mc::kCreateDir) == 0);
    CHECK(names(dir_of("/S/*")) == ". .. sub a2 m3 ");
    CHECK(8001 - mc::free_clusters(0, 0) == used);  // sub's own cluster
    // O_CREAT on an existing file frees its slot and takes the first free one.
    REQUIRE(mc::remove(0, 0, "/S/a2", 0) == 0);
    REQUIRE(mc::remove(0, 0, "/S/sub", 0) == 0);
    REQUIRE(write_file("/S/m3", "y") == 0);
    CHECK(names(dir_of("/S/*")) == ". .. m3 ");
    REQUIRE(write_file("/S/n4", "y") == 0);
    CHECK(names(dir_of("/S/*")) == ". .. m3 n4 ");  // the second free slot
    CHECK(mc::get_ent_space(0, 0, "/S") == 2);      // length 5 stays: one free slot + half a cluster
    // A rename keeps the slot.
    mc::TblEntry t;
    t.name = "a0";
    REQUIRE(mc::set_file_info(0, 0, "/S/m3", t, mc::kAttrFile) == 0);
    CHECK(names(dir_of("/S/*")) == ". .. a0 n4 ");
    // An entry that appears in the folder from outside is appended; one that vanishes frees its slot.
    touch(c.card(0) / "S" / "b5", 1);
    std::error_code ec;
    fs::remove(c.card(0) / "S" / "a0", ec);
    CHECK(names(dir_of("/S/*")) == ". .. n4 b5 ");
    // The next run sees the folder: sorted, no free slots (a folder keeps no deleted entries).
    mc::reset();
    ready();
    CHECK(names(dir_of("/S/*")) == ". .. b5 n4 ");
    CHECK(mc::get_ent_space(0, 0, "/S") == 0);
}

TEST_CASE("memcard: a write past the free space answers -3, keeps the size, fills the card, closes the handle") {
    Cards c("full");
    ready();
    // Fill the card from the host side with one big file, leaving 3 clusters.
    touch(c.card(0) / "big", static_cast<std::size_t>(8000 - 1 - 3) * 1024);  // root cluster 2 for the entry
    CHECK(mc::free_clusters(0, 0) == 3);
    const s32 fd = mc::open(0, 0, "/f", mc::kCreateFile | mc::kAttrWriteable);  // fits in the root's cluster 2
    REQUIRE(fd >= 0);
    const std::string data(5000, 'x');
    CHECK(mc::write(fd, reinterpret_cast<const u8*>(data.data()), 100) == 100);
    CHECK(mc::free_clusters(0, 0) == 2);
    // mcman_write2 allocates until mcman_fatWseek finds no cluster, then answers -3 before the
    // mcman_close2 that would store the length: the entry keeps 100 bytes, the chain all 3 clusters.
    CHECK(mc::write(fd, reinterpret_cast<const u8*>(data.data()), 5000) == mc::kFullDevice);
    CHECK(fs::file_size(c.card(0) / "f") == 100);
    CHECK(mc::close(fd) == mc::kDeniedPermit);  // already closed by the error
    CHECK(mc::free_clusters(0, 0) == 0);
    const std::vector<mc::TblEntry> v = dir_of("/f");
    REQUIRE(v.size() == 1);
    CHECK(v[0].size == 100);
    CHECK(v[0].attr == mc::kModeNewFile);  // written, never closed: no CLOSED bit
    CHECK(mc::open(0, 0, "/dir", mc::kCreateDir) == mc::kFullDevice);
    // The clusters it holds are written into first: 3072 bytes fit without a new cluster.
    const s32 fd2 = mc::open(0, 0, "/f", mc::kAttrWriteable);
    REQUIRE(fd2 >= 0);
    CHECK(mc::seek(fd2, 0, 2) == 100);
    CHECK(mc::write(fd2, reinterpret_cast<const u8*>(data.data()), 3072 - 100) == 3072 - 100);
    CHECK(mc::close(fd2) == 0);
    CHECK(fs::file_size(c.card(0) / "f") == 3072);
    CHECK(mc::free_clusters(0, 0) == 0);
    // Deleting it frees the whole chain.
    REQUIRE(mc::remove(0, 0, "/f", 0) == 0);
    CHECK(mc::free_clusters(0, 0) == 3);
}

TEST_CASE("memcard: names and paths - '/' and the current directory, '.' and '..', 31 bytes, portable names") {
    Cards c("names");
    ready();
    REQUIRE(mc::open(0, 0, "/A", mc::kCreateDir) == 0);
    REQUIRE(mc::open(0, 0, "A/B", mc::kCreateDir) == 0);  // relative to the root (the current dir)
    CHECK(fs::is_directory(c.card(0) / "A" / "B"));
    std::string cwd;
    REQUIRE(mc::chdir(0, 0, "/A/B", &cwd) == 0);
    CHECK(cwd == "/A/B");
    CHECK(mc::current_dir(0) == "/A/B");
    REQUIRE(write_file("f.dat", "hello") == 0);
    CHECK(slurp(c.card(0) / "A" / "B" / "f.dat") == "hello");
    REQUIRE(mc::chdir(0, 0, "..", &cwd) == 0);
    CHECK(cwd == "/A");
    REQUIRE(mc::chdir(0, 0, "../..", &cwd) == 0);  // ".." of the root is the root
    CHECK(cwd == "/");
    CHECK(mc::chdir(0, 0, "/A/B/f.dat", &cwd) == mc::kNoEntry);  // not a directory
    CHECK(mc::chdir(0, 0, "/nope", &cwd) == mc::kNoEntry);
    CHECK(mc::current_dir(0) == "/");
    // 31 bytes is the longest name; longer and non-portable names do not exist.
    const std::string n31(31, 'n'), n32(32, 'n');
    CHECK(write_file(("/" + n31).c_str(), "x") == 0);
    CHECK(mc::open(0, 0, ("/" + n32).c_str(), mc::kCreateFile) == mc::kNoEntry);
    CHECK(mc::open(0, 0, "/a:b", mc::kCreateFile) == mc::kNoEntry);
    CHECK(mc::open(0, 0, "/con", mc::kCreateFile) == mc::kNoEntry);
    CHECK(mc::open(0, 0, "/trail.", mc::kCreateFile) == mc::kNoEntry);
    CHECK(mc::open(0, 0, "", 0) == mc::kNoEntry);
    // A missing directory on the way.
    CHECK(mc::open(0, 0, "/nope/f", mc::kCreateFile) == mc::kNoEntry);
    // Names compare byte for byte; a name that differs only in ASCII case cannot be created.
    CHECK(mc::open(0, 0, "/a/b", 0) == mc::kNoEntry);
    CHECK(mc::open(0, 0, "/a", mc::kCreateDir) == mc::kDeniedPermit);
    // Host entries the card cannot hold are invisible.
    touch(c.card(0) / (n32 + "x"), 1);
    CHECK(dir_of("/*").size() == 2);  // A and the 31-byte name
}

TEST_CASE("memcard: open semantics and error codes libmc callers expect") {
    Cards c("open");
    ready();
    CHECK(mc::open(0, 0, "/missing", mc::kAttrReadable) == mc::kNoEntry);  // -4
    REQUIRE(mc::open(0, 0, "/D", mc::kCreateDir) == 0);
    CHECK(mc::open(0, 0, "/D", mc::kCreateDir) == mc::kNoEntry);  // mkdir of an existing name: -4
    REQUIRE(write_file("/D/f", "0123456789") == 0);
    CHECK(mc::open(0, 0, "/D/f", mc::kCreateDir) == mc::kNoEntry);
    CHECK(mc::remove(0, 0, "/D", 0) == mc::kNotEmpty);  // -6
    CHECK(mc::remove(0, 0, "/D/none", 0) == mc::kNoEntry);
    CHECK(mc::remove(0, 0, "/", 0) == mc::kNoEntry);
    CHECK(mc::remove(0, 0, "/D/.", 0) == mc::kNoEntry);
    CHECK(mc::close(0) == mc::kDeniedPermit);  // -5: not open
    CHECK(mc::close(-1) == mc::kDeniedPermit);
    CHECK(mc::flush(7) == mc::kDeniedPermit);
    // Three handles at most.
    const s32 a = mc::open(0, 0, "/D/f", mc::kAttrReadable);
    const s32 b = mc::open(0, 0, "/D/f", mc::kAttrReadable);
    const s32 d = mc::open(0, 0, "/D", 0);  // a directory handle counts too
    CHECK(a == 0);
    CHECK(b == 1);
    CHECK(d == 2);
    CHECK(mc::open(0, 0, "/D/f", mc::kAttrReadable) == mc::kUpLimitHandle);  // -7
    CHECK(mc::open(0, 0, "/E", mc::kCreateDir) == mc::kUpLimitHandle);       // mcman looks for a handle first
    CHECK(mc::remove(0, 0, "/D/f", 0) == mc::kDeniedPermit);                 // open: refused on both hosts
    // Read handle: no writes; read, seek.
    CHECK(mc::write(a, reinterpret_cast<const u8*>("x"), 1) == mc::kDeniedPermit);
    std::vector<u8> got;
    CHECK(mc::seek(a, 4, 0) == 4);
    CHECK(mc::read(a, 3, &got) == 3);
    CHECK(std::string(got.begin(), got.end()) == "456");
    CHECK(mc::seek(a, -2, 2) == 8);   // from the end
    CHECK(mc::seek(a, -100, 1) == 0); // a negative position becomes 0
    CHECK(mc::seek(a, 5, 1) == 5);
    CHECK(mc::read(a, 100, &got) == 5);
    CHECK(mc::read(a, 100, &got) == 0);  // at the end
    CHECK(mc::read(d, 4, &got) == mc::kDeniedPermit);  // a directory is not readable as a file
    CHECK(mc::close(a) == 0);
    CHECK(mc::close(b) == 0);
    CHECK(mc::close(d) == 0);
    // One writer per file.
    const s32 w1 = mc::open(0, 0, "/D/f", mc::kAttrWriteable);
    REQUIRE(w1 >= 0);
    CHECK(mc::open(0, 0, "/D/f", mc::kAttrWriteable) == mc::kDeniedPermit);
    CHECK(mc::open(0, 0, "/D/f", mc::kAttrReadable) >= 0);
    CHECK(mc::write(w1, reinterpret_cast<const u8*>("AB"), 2) == 2);  // in place, no truncation
    CHECK(mc::flush(w1) == 0);
    CHECK(slurp(c.card(0) / "D" / "f") == "AB23456789");
    // O_CREAT on an existing file starts it empty (mcman frees the old entry).
    mc::reset();
    ready();
    REQUIRE(write_file("/D/f", "new") == 0);
    CHECK(slurp(c.card(0) / "D" / "f") == "new");
    REQUIRE(mc::remove(0, 0, "/D/f", 0) == 0);
    REQUIRE(mc::remove(0, 0, "/D", 0) == 0);
    CHECK(fs::is_empty(c.card(0)));
}

TEST_CASE("memcard: listings - slot order, '.' and '..' below the root only, wildcards, attributes, times, layout") {
    Cards c("getdir");
    ready();
    REQUIRE(mc::open(0, 0, "/SAVE", mc::kCreateDir) == 0);
    REQUIRE(write_file("/SAVE/icon.sys", std::string(964, 'i')) == 0);
    REQUIRE(write_file("/SAVE/DATA.BIN", std::string(5000, 'd')) == 0);
    const s32 open_fd = mc::open(0, 0, "/SAVE/new.tmp", mc::kCreateFile | mc::kAttrWriteable);  // created, not closed
    REQUIRE(open_fd >= 0);

    const std::vector<mc::TblEntry> root = dir_of("/*");
    REQUIRE(root.size() == 1);
    CHECK(root[0].name == "SAVE");
    CHECK(root[0].attr == mc::kModeDir);  // 0x8427
    CHECK(root[0].size == 0);

    const std::vector<mc::TblEntry> save = dir_of("/SAVE/*");
    REQUIRE(save.size() == 5);
    CHECK(save[0].name == ".");
    CHECK(save[1].name == "..");
    CHECK(save[0].attr == mc::kModeDir);
    CHECK(save[2].name == "icon.sys");  // creation order: the slots mcman_getdir2 walks
    CHECK(save[3].name == "DATA.BIN");
    CHECK(save[3].size == 5000);
    CHECK(save[3].attr == mc::kModeFile);  // 0x8497: written and closed
    CHECK(save[4].name == "new.tmp");
    CHECK(save[4].attr == mc::kModeNewFile);  // 0x8417: not closed yet
    CHECK(save[4].size == 0);
    for (const mc::TblEntry& e : save) {
        CHECK(std::memcmp(e.create, mc::kRtcTime, 8) == 0);
        CHECK(std::memcmp(e.modify, mc::kRtcTime, 8) == 0);
    }
    REQUIRE(mc::close(open_fd) == 0);

    // Wildcards, a pattern without a directory (the current one), maxent and continuation.
    CHECK(dir_of("/SAVE/*.sys").size() == 1);
    CHECK(dir_of("/SAVE/?ATA.BIN").size() == 1);
    // mcman_checkdirpath: a name that ends at a '?' matches ("icon.sy??" takes "icon.sys"), a '?'
    // right after '*' is swallowed by it.
    CHECK(dir_of("/SAVE/icon.sy??").size() == 1);
    CHECK(dir_of("/SAVE/icon.sys?").size() == 1);
    CHECK(dir_of("/SAVE/icon.sy?x").empty());  // the name ends before the literal x
    CHECK(dir_of("/SAVE/icon.s?x").empty());
    CHECK(dir_of("/SAVE/*?.BIN").size() == 1);
    CHECK(dir_of("/SAVE/*.?").size() == 2);  // only "." (ends at the '?') and ".." ('?' takes the second '.')
    CHECK(dir_of("SAVE").size() == 1);
    CHECK(dir_of("/SAVE/none").empty());
    std::vector<mc::TblEntry> part;
    CHECK(mc::get_dir(0, 0, "/SAVE/*", 0, 2, &part) == 2);
    CHECK(mc::get_dir(0, 0, "", 1, 64, &part) == 3);  // flags != 0 continues the listing
    REQUIRE(part.size() == 5);
    CHECK(part[4].name == "new.tmp");
    CHECK(mc::get_dir(0, 0, "", 1, 64, &part) == 0);
    std::vector<mc::TblEntry> none;
    CHECK(mc::get_dir(0, 0, "/NOPE/*", 0, 8, &none) == mc::kNoEntry);
    CHECK(mc::get_dir(0, 0, "", 1, 8, &none) == mc::kNoEntry);  // nothing to continue

    // The 64-byte sceMcTblGetDir layout.
    u8 b[mc::kTblEntrySize];
    mc::tbl_to_bytes(save[3], b);
    CHECK(b[16] == 0x88);  // 5000 = 0x1388
    CHECK(b[17] == 0x13);
    CHECK(b[20] == 0x97);  // AttrFile 0x8497
    CHECK(b[21] == 0x84);
    CHECK(b[6] == 0xD0);   // year 2000
    CHECK(b[7] == 0x07);
    CHECK(std::string(reinterpret_cast<const char*>(b + 32)) == "DATA.BIN");
    const mc::TblEntry back = mc::tbl_from_bytes(b);
    CHECK(back.name == "DATA.BIN");
    CHECK(back.size == 5000);
    CHECK(back.attr == 0x8497);
    CHECK(mc::get_ent_space(0, 0, "/SAVE") == 1);  // ".", "..", 3 files = 5 entries: one free slot
    // A directory the run did not change lists in name byte order (a folder has no slot order).
    mc::reset();
    ready();
    const std::vector<mc::TblEntry> again = dir_of("/SAVE/*");
    REQUIRE(again.size() == 5);
    CHECK(again[2].name == "DATA.BIN");  // uppercase first
    CHECK(again[3].name == "icon.sys");
    CHECK(again[4].name == "new.tmp");
}

TEST_CASE("memcard: set file info - modes, attr, times for the run; rename on the host") {
    Cards c("setinfo");
    ready();
    REQUIRE(mc::open(0, 0, "/S", mc::kCreateDir) == 0);
    REQUIRE(write_file("/S/a", "abc") == 0);
    mc::TblEntry t;
    t.attr = mc::kAttrReadable | mc::kAttrDupProhibit;  // no W, no X
    const u8 when[8] = {0, 5, 4, 3, 2, 1, 0xDA, 0x07};  // 2010-01-02 03:04:05
    std::memcpy(t.create, when, 8);
    std::memcpy(t.modify, when, 8);
    t.reserve2 = 0x1234;
    REQUIRE(mc::set_file_info(0, 0, "/S/a", t, mc::kAttrExecutable | mc::kAttrReadable | mc::kAttrWriteable | mc::kAttrDupProhibit) == 0);
    std::vector<mc::TblEntry> v = dir_of("/S/a");
    REQUIRE(v.size() == 1);
    CHECK(v[0].attr == (0x8000 | mc::kAttrFile | mc::kAttrReadable | mc::kAttrDupProhibit));
    CHECK(std::memcmp(v[0].create, when, 8) == 0);
    CHECK(std::memcmp(v[0].modify, when, 8) == 0);
    CHECK(mc::open(0, 0, "/S/a", mc::kAttrWriteable) == mc::kDeniedPermit);  // write-protected now
    mc::Stat st;
    CHECK(mc::io_getstat(0, "/S/a", &st) == 0);
    CHECK(st.mode == (0x01 | 0x08 | 0x10));  // SCE_STM_R | C | F
    CHECK(st.attr == 0x1234);
    CHECK(st.size == 3);
    // Rename (flag 0x10): real on the host; a taken name is -4, a case-only clash -5.
    REQUIRE(write_file("/S/b", "b") == 0);
    t.name = "b";
    CHECK(mc::set_file_info(0, 0, "/S/a", t, mc::kAttrFile) == mc::kNoEntry);
    t.name = "B";
    CHECK(mc::set_file_info(0, 0, "/S/a", t, mc::kAttrFile) == mc::kDeniedPermit);
    t.name = "..";
    CHECK(mc::set_file_info(0, 0, "/S/a", t, mc::kAttrFile) == mc::kNoEntry);
    t.name = "renamed";
    REQUIRE(mc::set_file_info(0, 0, "/S/a", t, mc::kAttrFile) == 0);
    CHECK_FALSE(fs::exists(c.card(0) / "S" / "a"));
    CHECK(slurp(c.card(0) / "S" / "renamed") == "abc");
    v = dir_of("/S/renamed");
    REQUIRE(v.size() == 1);
    CHECK(std::memcmp(v[0].create, when, 8) == 0);  // the run's info moved with it
    t.name = "renamed";  // to its own name: mcman_setinfo2 finds it among the entries, -4
    CHECK(mc::set_file_info(0, 0, "/S/renamed", t, mc::kAttrFile) == mc::kNoEntry);
    t.name = "Renamed";  // a case-only rename
    REQUIRE(mc::set_file_info(0, 0, "/S/renamed", t, mc::kAttrFile) == 0);
    CHECK(dir_of("/S/Renamed").size() == 1);
    CHECK(mc::set_file_info(0, 0, "/S/none", t, mc::kAttrReadable) == mc::kNoEntry);
    // Deleting a write-protected entry works: mcman_delete2 checks W only while PS1CardFlag is 0.
    t.attr = mc::kAttrReadable;
    REQUIRE(mc::set_file_info(0, 0, "/S/b", t, mc::kAttrExecutable) == 0);
    CHECK(mc::open(0, 0, "/S/b", mc::kAttrWriteable) == mc::kDeniedPermit);
    CHECK(mc::remove(0, 0, "/S/b", 0) == 0);
    // The run's changes are not kept in the folder: the next run sees the defaults.
    mc::reset();
    ready();
    v = dir_of("/S/Renamed");
    REQUIRE(v.size() == 1);
    CHECK(v[0].attr == mc::kModeFile);
}

TEST_CASE("memcard: format and unformat empty the card folder; an unformatted card answers -2") {
    Cards c("format");
    ready();
    REQUIRE(mc::open(0, 0, "/S", mc::kCreateDir) == 0);
    REQUIRE(write_file("/S/a", "abc") == 0);
    const s32 fd = mc::open(0, 0, "/S/a", mc::kAttrReadable);
    REQUIRE(fd >= 0);
    CHECK(mc::unformat(0, 0) == 0);
    CHECK(fs::is_directory(c.card(0)));
    CHECK(fs::is_empty(c.card(0)));
    CHECK(mc::close(fd) == mc::kDeniedPermit);  // handles of the card are gone
    // McUnformat sets cardform 0: the next probe re-reads the card, -2 once, then 0.
    CHECK(mc::detect(0, 0) == mc::kNoFormat);
    CHECK(mc::detect(0, 0) == mc::kSucceed);
    CHECK_FALSE(mc::formatted(0, 0));
    CHECK(mc::free_clusters(0, 0) == 0);
    std::vector<mc::TblEntry> v;
    CHECK(mc::get_dir(0, 0, "/*", 0, 8, &v) == mc::kNoFormat);
    CHECK(mc::open(0, 0, "/x", mc::kCreateFile) == mc::kNoFormat);
    CHECK(mc::io_open(0, "x", 0x0201) == -47);  // -EFORMAT through the ioman device
    CHECK(mc::format(0, 0) == 0);
    CHECK(mc::formatted(0, 0));
    CHECK(mc::free_clusters(0, 0) == 8000);
    // A new run: the folder is a formatted card again; its first probe answers -1.
    REQUIRE(mc::unformat(0, 0) == 0);
    mc::reset();
    CHECK(mc::detect(0, 0) == mc::kChangedCard);
    CHECK(mc::formatted(0, 0));
    CHECK(mc::format(1, 0) == mc::kNoCard);
}

TEST_CASE("memcard: the mc0: ioman device behind fileio - mcman's errno mapping, '.'/'..' in dread") {
    Cards c("ioman");
    CHECK(mc::io_errno(5) == 5);
    CHECK(mc::io_errno(mc::kNoEntry) == -2);       // ENOENT
    CHECK(mc::io_errno(mc::kDeniedPermit) == -13);  // EACCES
    CHECK(mc::io_errno(mc::kNotEmpty) == -17);      // EEXIST
    CHECK(mc::io_errno(mc::kUpLimitHandle) == -24); // EMFILE
    CHECK(mc::io_errno(mc::kFullDevice) == -28);    // ENOSPC
    CHECK(mc::io_errno(mc::kNoFormat) == -47);      // EFORMAT
    CHECK(mc::io_errno(mc::kChangedCard) == -6);    // ENXIO
    CHECK(mc::io_errno(mc::kNoCard) == -6);
    CHECK(mc::io_port("mc0") == 0);
    CHECK(mc::io_port("MC1") == 1);
    CHECK(mc::io_port("mc2") == -1);
    CHECK(mc::io_port("host") == -1);

    // Without an mcman module there is no mc device.
    CHECK(fio::open("mc0:x", fio::kORdonly) == -fio::kENODEV);
    mc::set_device_loaded(true);
    // The first access absorbs the card-changed probe, as mcman's mc_open does.
    CHECK(fio::mkdir("mc0:SAVE") == 0);
    CHECK(fio::mkdir("mc0:SAVE") == -2);  // -4 -> ENOENT, as mcman answers an existing mkdir
    const s32 fd = fio::open("mc0:SAVE/f.bin", fio::kOWronly | fio::kOCreat);
    REQUIRE(fd >= fio::kFirstFd);
    CHECK(fio::write(fd, reinterpret_cast<const u8*>("hello"), 5) == 5);
    CHECK(fio::close(fd) == 0);
    CHECK(slurp(c.card(0) / "SAVE" / "f.bin") == "hello");
    const s32 rd = fio::open("mc0:/SAVE/f.bin", fio::kORdonly);
    REQUIRE(rd >= fio::kFirstFd);
    std::vector<u8> got;
    CHECK(fio::lseek(rd, 1, 0) == 1);
    CHECK(fio::read(rd, 10, &got) == 4);
    CHECK(fio::write(rd, reinterpret_cast<const u8*>("x"), 1) == -13);  // not open for writing: EACCES
    CHECK(fio::close(rd) == 0);
    fio::IoStat st;
    CHECK(fio::getstat("mc0:SAVE/f.bin", &st) == 0);
    CHECK(st.mode == 0x17);  // SCE_STM_R|W|X|F, what libcglue sees through the old ioman
    CHECK(st.size == 5);
    CHECK(fio::getstat("mc0:SAVE/none", &st) == -2);
    const s32 d = fio::dopen("mc0:SAVE");
    REQUIRE(d >= fio::kFirstFd);
    std::vector<std::string> names;
    std::string name;
    while (fio::dread(d, &st, &name) > 0) names.push_back(name);
    CHECK(fio::dclose(d) == 0);
    REQUIRE(names.size() == 3);
    CHECK(names[0] == ".");
    CHECK(names[1] == "..");
    CHECK(names[2] == "f.bin");
    CHECK(fio::rmdir("mc0:SAVE") == -17);  // not empty: -6 -> EEXIST
    CHECK(fio::remove("mc0:SAVE/f.bin") == 0);
    CHECK(fio::rmdir("mc0:SAVE") == 0);
    CHECK(fio::open("mc1:x", fio::kORdonly) == -6);  // no card in port 1: ENXIO
}

TEST_CASE("memcard: state-hash item - zeros until touched, then follows the card content") {
    Cards c("hash");
    u8 a[72], b[72], z[72] = {};
    mc::state_bytes(a);
    CHECK(std::memcmp(a, z, sizeof a) == 0);  // nobody touched a card
    ready();
    mc::state_bytes(a);
    CHECK(a[0] == 3);   // port 0 formatted
    CHECK(a[36] == 0);  // port 1 untouched
    REQUIRE(write_file("/f", "one") == 0);
    mc::state_bytes(b);
    CHECK(std::memcmp(a, b, sizeof a) != 0);
    mc::state_bytes(a);
    CHECK(std::memcmp(a, b, sizeof a) == 0);  // stable while nothing changes
    REQUIRE(write_file("/f", "two") == 0);
    mc::state_bytes(b);
    CHECK(std::memcmp(a + 4, b + 4, 32) != 0);  // same size, other bytes
    // The same tree hashes the same in another run.
    mc::reset();
    ready();
    mc::state_bytes(a);
    CHECK(std::memcmp(a, b, sizeof a) == 0);
    CHECK(mc::detect(1, 0) == mc::kNoCard);
    mc::state_bytes(a);
    CHECK(a[36] == 1);
}
