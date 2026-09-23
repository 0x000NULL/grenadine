#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "ingest/elf.h"
#include "ingest/ingest.h"
#include "support/elf_builder.h"
#include "support/paths.h"

using namespace recomp;
using ps2::test::build_elf32;
using ps2::test::ElfBuilderSegment;

namespace {

std::filesystem::path elf_bin(const char* name) { return RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / name; }

const Symbol* find_sym(const Image& img, const std::string& name) {
    auto it = std::find_if(img.symtab.begin(), img.symtab.end(), [&](const Symbol& s) { return s.name == name; });
    return it == img.symtab.end() ? nullptr : &*it;
}

ElfBuilderSegment text_segment() {
    ElfBuilderSegment seg;
    seg.vaddr = 0x00100000u;
    seg.flags = ps2::kPfR | ps2::kPfX;
    seg.bytes = {0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0xE0, 0x03};  // nop; jr $ra
    seg.memsz = 8;
    seg.section_name = ".text0";
    return seg;
}

}  // namespace

TEST_CASE("ingest hello.elf: one RWE segment, entry, no symtab, sha256") {
    const auto path = elf_bin("hello.elf");
    REQUIRE_MESSAGE(std::filesystem::exists(path), path.string());
    const IngestResult r = ingest(path);
    REQUIRE_MESSAGE(r.ok, r.error);
    const Image& img = r.image;
    CHECK(img.platform == "ps2");
    CHECK(img.title == "hello");
    CHECK(img.entry == 0x00100000u);
    CHECK(img.source_path == path.string());
    CHECK(img.source_sha256 == "f59606a9eea990970be5baa0c504634c070ed43b122e336fa035693cceb63054");
    REQUIRE(img.segments.size() == 1);
    const Segment& s = img.segments[0];
    CHECK(s.vaddr == 0x00100000u);
    CHECK(s.filesz == 0x574u);
    CHECK(s.memsz == 0x4584u);
    CHECK(s.flags == (ps2::kPfR | ps2::kPfW | ps2::kPfX));
    CHECK(s.bytes.size() == s.filesz);
    CHECK(img.symtab.empty());
}

TEST_CASE("ingest hello_sym.elf: symtab carries the program's functions, sha256") {
    const auto path = elf_bin("hello_sym.elf");
    REQUIRE_MESSAGE(std::filesystem::exists(path), path.string());
    const IngestResult r = ingest(path);
    REQUIRE_MESSAGE(r.ok, r.error);
    const Image& img = r.image;
    CHECK(img.title == "hello_sym");
    CHECK(img.entry == 0x00100000u);
    CHECK(img.source_sha256 == "4fea66791dda23dc9c784b809870fd8a37b79622878cd455b507eaa91618f8f4");
    REQUIRE(img.segments.size() == 1);
    CHECK(img.segments[0].vaddr == 0x00100000u);

    struct Expect {
        const char* name;
        u32 addr;
        u32 size;
    };
    for (const Expect e : {Expect{"_start", 0x00100000u, 84}, Expect{"add_one", 0x00100058u, 8},
                           Expect{"add_two", 0x00100060u, 8}, Expect{"main", 0x00100068u, 1172}}) {
        const Symbol* s = find_sym(img, e.name);
        REQUIRE_MESSAGE(s != nullptr, e.name);
        CHECK(s->addr == e.addr);
        CHECK(s->size == e.size);
        CHECK(s->func);
    }
    // No SECTION / FILE / undefined entries leak through.
    CHECK(find_sym(img, ".text") == nullptr);
    CHECK(find_sym(img, "hello.c") == nullptr);
    // Sorted by address, then name.
    CHECK(std::is_sorted(img.symtab.begin(), img.symtab.end(), [](const Symbol& a, const Symbol& b) {
        return a.addr != b.addr ? a.addr < b.addr : a.name < b.name;
    }));
}

TEST_CASE("ingest_elf_bytes keeps two PT_LOADs in file order with their bytes") {
    ElfBuilderSegment text = text_segment();
    ElfBuilderSegment data;
    data.vaddr = 0x00100010u;
    data.flags = ps2::kPfR | ps2::kPfW;
    data.bytes = {1, 2, 3, 4};
    data.memsz = 16;
    data.section_name = ".data0";

    const auto file = build_elf32(0x00100004u, {text, data});
    const IngestResult r = ingest_elf_bytes(file, "two_segs.elf");
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.image.title == "two_segs");
    CHECK(r.image.entry == 0x00100004u);
    REQUIRE(r.image.segments.size() == 2);
    CHECK(r.image.segments[0].vaddr == 0x00100000u);
    CHECK(r.image.segments[0].filesz == 8);
    CHECK(r.image.segments[0].memsz == 8);
    CHECK(r.image.segments[0].flags == (ps2::kPfR | ps2::kPfX));
    CHECK(r.image.segments[0].bytes == text.bytes);
    CHECK(r.image.segments[1].vaddr == 0x00100010u);
    CHECK(r.image.segments[1].filesz == 4);
    CHECK(r.image.segments[1].memsz == 16);
    CHECK(r.image.segments[1].bytes == data.bytes);
    CHECK(r.image.symtab.empty());
    CHECK(r.image.source_sha256.size() == 64);
}

TEST_CASE("ingest rejects a non-ELF buffer with an error") {
    const std::vector<u8> junk(64, 0x41);
    const IngestResult r = ingest_elf_bytes(junk, "junk.bin");
    CHECK_FALSE(r.ok);
    CHECK_FALSE(r.error.empty());
    CHECK(r.error.find("junk.bin") != std::string::npos);
}

TEST_CASE("ingest rejects 64-bit, big-endian, non-MIPS and PT_LOAD-less ELFs") {
    const auto good = build_elf32(0x00100000u, {text_segment()});
    REQUIRE(ingest_elf_bytes(good, "good.elf").ok);

    auto elf64 = good;
    elf64[4] = 2;  // EI_CLASS = ELFCLASS64
    const IngestResult r64 = ingest_elf_bytes(elf64, "elf64.elf");
    CHECK_FALSE(r64.ok);
    CHECK_FALSE(r64.error.empty());

    auto big = good;
    big[5] = 2;  // EI_DATA = ELFDATA2MSB
    const IngestResult rbe = ingest_elf_bytes(big, "big.elf");
    CHECK_FALSE(rbe.ok);
    CHECK_FALSE(rbe.error.empty());

    auto x86 = good;
    x86[18] = 3;  // e_machine = EM_386
    x86[19] = 0;
    const IngestResult rx = ingest_elf_bytes(x86, "x86.elf");
    CHECK_FALSE(rx.ok);
    CHECK(rx.error.find("EM_MIPS") != std::string::npos);

    const auto no_load = build_elf32(0x00100000u, {});
    const IngestResult rnl = ingest_elf_bytes(no_load, "empty.elf");
    CHECK_FALSE(rnl.ok);
    CHECK(rnl.error.find("PT_LOAD") != std::string::npos);
}

TEST_CASE("ingest of a missing path fails instead of producing an image") {
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "does_not_exist.elf");
    CHECK_FALSE(r.ok);
    CHECK_FALSE(r.error.empty());
}

TEST_CASE("image_to_json is deterministic and lists segments and symbols") {
    const auto path = elf_bin("hello_sym.elf");
    const IngestResult r = ingest(path);
    REQUIRE_MESSAGE(r.ok, r.error);
    const std::string a = image_to_json(r.image);
    const std::string b = image_to_json(r.image);
    CHECK(a == b);
    CHECK(a.find("\"title\": \"hello_sym\"") != std::string::npos);
    CHECK(a.find("\"entry\": \"0x00100000\"") != std::string::npos);
    CHECK(a.find("\"sha256\": \"4fea66791dda23dc9c784b809870fd8a37b79622878cd455b507eaa91618f8f4\"") !=
          std::string::npos);
    CHECK(a.find("\"vaddr\": \"0x00100000\"") != std::string::npos);
    CHECK(a.find("{\"name\": \"main\", \"addr\": \"0x00100068\", \"size\": 1172, \"func\": true}") !=
          std::string::npos);
    // Segment bytes never appear, and neither does the host path.
    CHECK(a.find("bytes") == std::string::npos);
    CHECK(a.find(path.string()) == std::string::npos);
    // Same image from a second ingest renders identically too.
    const IngestResult r2 = ingest(path);
    REQUIRE(r2.ok);
    CHECK(image_to_json(r2.image) == a);
}
