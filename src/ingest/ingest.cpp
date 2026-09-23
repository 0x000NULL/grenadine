#include "ingest/ingest.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>

#include "common/sha256.h"
#include "ingest/elf.h"

namespace recomp {

namespace {

IngestResult fail(std::string_view name, std::string_view why) {
    IngestResult r;
    r.ok = false;
    r.error.reserve(name.size() + why.size() + 2);
    r.error.append(name).append(": ").append(why);
    return r;
}

std::string title_from(std::string_view name) {
    std::string stem = std::filesystem::path(name).stem().string();
    return stem.empty() ? std::string(name) : stem;
}

std::string hex32(u32 v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08x", static_cast<unsigned>(v));
    return buf;
}

void append_json_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (const char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (uc < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", uc);
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
}

}  // namespace

IngestResult ingest_elf_bytes(std::span<const u8> bytes, std::string_view name_for_title) {
    ps2::ElfFile elf;
    std::string err;
    if (!elf.parse(bytes, &err)) return fail(name_for_title, err);
    if (elf.type() != ps2::kEtExec) return fail(name_for_title, "not an EE boot executable (e_type is not ET_EXEC)");

    IngestResult r;
    Image& img = r.image;
    img.title = title_from(name_for_title);
    img.entry = elf.entry();
    img.source_path = std::string(name_for_title);

    for (const auto& seg : elf.segments()) {
        if (seg.type != ps2::kPtLoad) continue;
        if (seg.memsz < seg.filesz) return fail(name_for_title, "PT_LOAD at " + hex32(seg.vaddr) + " has memsz < filesz");
        const auto data = elf.segment_data(seg);
        if (data.size() != seg.filesz) return fail(name_for_title, "PT_LOAD at " + hex32(seg.vaddr) + " is truncated");
        Segment s;
        s.vaddr = seg.vaddr;
        s.memsz = seg.memsz;
        s.filesz = seg.filesz;
        s.flags = seg.flags;
        s.bytes.assign(data.begin(), data.end());
        img.segments.push_back(std::move(s));
    }
    if (img.segments.empty()) return fail(name_for_title, "no PT_LOAD segment");

    for (const auto& sym : elf.symbols()) {
        if (sym.name.empty() || sym.shndx == 0) continue;
        if (sym.type != ps2::kSttNotype && sym.type != ps2::kSttObject && sym.type != ps2::kSttFunc) continue;
        img.symtab.push_back(Symbol{sym.name, sym.value, sym.size, sym.type == ps2::kSttFunc});
    }
    std::sort(img.symtab.begin(), img.symtab.end(), [](const Symbol& a, const Symbol& b) {
        return a.addr != b.addr ? a.addr < b.addr : a.name < b.name;
    });

    u8 digest[32];
    ps2::Sha256::hash(bytes.data(), bytes.size(), digest);
    img.source_sha256 = ps2::sha256_hex(digest);

    r.ok = true;
    return r;
}

IngestResult ingest(const std::filesystem::path& path) {
    const std::string name = path.string();
    std::ifstream in(path, std::ios::binary);
    if (!in) return fail(name, "cannot open file");
    std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) return fail(name, "read error");
    if (bytes.empty()) return fail(name, "empty file");

    // The full path names the input in errors and source_path; title_from() reduces it to the stem.
    return ingest_elf_bytes(bytes, name);
}

std::string image_to_json(const Image& image) {
    std::string out;
    out += "{\n";
    out += "  \"platform\": ";
    append_json_string(out, image.platform);
    out += ",\n  \"title\": ";
    append_json_string(out, image.title);
    out += ",\n  \"sha256\": ";
    append_json_string(out, image.source_sha256);
    out += ",\n  \"entry\": \"" + hex32(image.entry) + "\",\n";
    out += "  \"segments\": [";
    for (size_t i = 0; i < image.segments.size(); ++i) {
        const Segment& s = image.segments[i];
        out += i == 0 ? "\n" : ",\n";
        out += "    {\"vaddr\": \"" + hex32(s.vaddr) + "\", \"memsz\": \"" + hex32(s.memsz) + "\", \"filesz\": \"" +
               hex32(s.filesz) + "\", \"flags\": \"" + hex32(s.flags) + "\"}";
    }
    out += image.segments.empty() ? "],\n" : "\n  ],\n";
    out += "  \"symtab\": [";
    for (size_t i = 0; i < image.symtab.size(); ++i) {
        const Symbol& s = image.symtab[i];
        out += i == 0 ? "\n" : ",\n";
        out += "    {\"name\": ";
        append_json_string(out, s.name);
        out += ", \"addr\": \"" + hex32(s.addr) + "\", \"size\": " + std::to_string(s.size) + ", \"func\": " +
               (s.func ? "true" : "false") + "}";
    }
    out += image.symtab.empty() ? "]\n" : "\n  ]\n";
    out += "}\n";
    return out;
}

}  // namespace recomp
