#ifdef RECOMP_DISC
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "ingest/disc/block_device.h"
#include "ingest/disc/iso9660.h"
#include "ingest/disc/system_cnf.h"
#include "support/iso_builder.h"
#ifdef RECOMP_DISC
#include "ingest/disc/image_chd.h"
#endif

using namespace ps2;
using namespace ps2::disc;
using namespace ps2::disc::testsupport;

namespace {

const u8 kSync[12] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};

bool write_file(const std::filesystem::path& p, const std::vector<u8>& bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

/// Wraps each 2048-byte logical sector of `iso` in a synthetic raw MODE1
/// (2352-byte) CD frame: sync + address + mode=1 + data, ECC left zero
/// (never read by this layer).
std::vector<u8> make_bare_bin(const std::vector<u8>& iso) {
    const size_t sectors = iso.size() / 2048;
    std::vector<u8> bin(sectors * 2352, 0);
    for (size_t s = 0; s < sectors; ++s) {
        u8* frame = bin.data() + s * 2352;
        std::memcpy(frame, kSync, 12);
        frame[15] = 1;  // MODE1
        std::memcpy(frame + 16, iso.data() + s * 2048, 2048);
    }
    return bin;
}

}  // namespace

TEST_CASE("open_image opens a plain .iso written to disk") {
    std::vector<u8> iso_bytes = build_test_iso();
    auto path = std::filesystem::temp_directory_path() / "ps2emu_test.iso";
    REQUIRE(write_file(path, iso_bytes));

    std::string err;
    auto dev = open_image(path.string(), &err);
    REQUIRE(dev != nullptr);
    CHECK(std::string(dev->format_name()) == "iso");
    CHECK(dev->sector_count() == iso_bytes.size() / 2048);
    CHECK(dev->raw_size() == iso_bytes.size());

    MemoryBlockDevice mem(iso_bytes);
    REQUIRE(dev->sector_count() == mem.sector_count());
    u8 a[2048], b[2048];
    for (u32 lba : {0u, 16u, 17u, dev->sector_count() - 1u}) {
        REQUIRE(dev->read_sector(lba, a));
        REQUIRE(mem.read_sector(lba, b));
        CHECK(std::memcmp(a, b, 2048) == 0);
    }

    // Filesystem layer works through the opened device too.
    Iso9660 fs;
    REQUIRE(fs.open(*dev, &err));
    CHECK(fs.volume_id() == "PS2EMUTEST");
    CHECK(fs.find(kSystemCnfPath) != nullptr);

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST_CASE("open_image opens a bare .bin (no .cue) of synthetic MODE1 frames") {
    std::vector<u8> iso_bytes = build_test_iso();
    std::vector<u8> bin_bytes = make_bare_bin(iso_bytes);
    auto path = std::filesystem::temp_directory_path() / "ps2emu_test.bin";
    REQUIRE(write_file(path, bin_bytes));

    std::string err;
    auto dev = open_image(path.string(), &err);
    REQUIRE(dev != nullptr);
    CHECK(std::string(dev->format_name()) == "bin/cue");
    CHECK(dev->sector_count() == iso_bytes.size() / 2048);

    u8 got[2048];
    for (u32 lba : {0u, 16u, 17u, dev->sector_count() - 1u}) {
        REQUIRE(dev->read_sector(lba, got));
        CHECK(std::memcmp(got, iso_bytes.data() + static_cast<size_t>(lba) * 2048, 2048) == 0);
    }

    Iso9660 fs;
    REQUIRE(fs.open(*dev, &err));
    CHECK(fs.volume_id() == "PS2EMUTEST");
    const DirEntry* cnf = fs.find(kSystemCnfPath);
    REQUIRE(cnf != nullptr);
    std::vector<u8> cnf_bytes;
    REQUIRE(fs.read_file(*cnf, cnf_bytes));
    CHECK(std::equal(cnf_bytes.begin(), cnf_bytes.end(), kSystemCnfContents.begin()));

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST_CASE("open_image reports an error for an unknown/unopenable path") {
    std::string err;
    auto dev = open_image("this/path/does/not/exist.iso", &err);
    CHECK(dev == nullptr);
    CHECK_FALSE(err.empty());
}

#endif  // RECOMP_DISC
