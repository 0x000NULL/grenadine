// Minimal PNG encoder (recomp/png.h).
#include "recomp/png.h"

#include <cstdio>

namespace recomp::rt {

namespace {

struct CrcTable {
    u32 t[256];
    constexpr CrcTable() : t{} {
        for (u32 n = 0; n < 256; ++n) {
            u32 c = n;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[n] = c;
        }
    }
};
constexpr CrcTable kCrc;

void put32be(std::vector<u8>& out, u32 v) {
    out.push_back(static_cast<u8>(v >> 24));
    out.push_back(static_cast<u8>(v >> 16));
    out.push_back(static_cast<u8>(v >> 8));
    out.push_back(static_cast<u8>(v));
}

void chunk(std::vector<u8>& out, const char (&type)[5], const std::vector<u8>& data) {
    put32be(out, static_cast<u32>(data.size()));
    const std::size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put32be(out, png_crc32(out.data() + start, out.size() - start));
}

}  // namespace

u32 png_crc32(const u8* data, std::size_t len, u32 crc) {
    crc = ~crc;
    for (std::size_t i = 0; i < len; ++i) crc = kCrc.t[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

u32 png_adler32(const u8* data, std::size_t len, u32 adler) {
    u32 a = adler & 0xFFFFu, b = adler >> 16;
    for (std::size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return b << 16 | a;
}

std::vector<u8> png_encode_rgb(u32 width, u32 height, const u8* rgb) {
    // Raw scanlines: filter byte 0 + the row.
    const std::size_t row = static_cast<std::size_t>(width) * 3;
    std::vector<u8> raw;
    raw.reserve((row + 1) * height);
    for (u32 y = 0; y < height; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb + y * row, rgb + (y + 1) * row);
    }
    // zlib: CMF 0x78 (deflate, 32 K window), FLG 0x01 (check bits; no dictionary, level 0).
    std::vector<u8> z;
    z.reserve(raw.size() + raw.size() / 65535 * 5 + 16);
    z.push_back(0x78);
    z.push_back(0x01);
    std::size_t pos = 0;
    do {
        const std::size_t n = raw.size() - pos < 65535 ? raw.size() - pos : 65535;
        const bool last = pos + n == raw.size();
        z.push_back(last ? 1 : 0);  // BFINAL, BTYPE 00 (stored)
        z.push_back(static_cast<u8>(n));
        z.push_back(static_cast<u8>(n >> 8));
        z.push_back(static_cast<u8>(~n));
        z.push_back(static_cast<u8>(~n >> 8));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos), raw.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
    } while (pos < raw.size());
    put32be(z, png_adler32(raw.data(), raw.size()));

    std::vector<u8> out = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<u8> ihdr;
    put32be(ihdr, width);
    put32be(ihdr, height);
    ihdr.push_back(8);  // bit depth
    ihdr.push_back(2);  // colour type: RGB
    ihdr.push_back(0);  // compression
    ihdr.push_back(0);  // filter
    ihdr.push_back(0);  // interlace
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    return out;
}

bool png_write_rgb(const std::string& path, u32 width, u32 height, const u8* rgb) {
    const std::vector<u8> bytes = png_encode_rgb(width, height, rgb);
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    return std::fclose(f) == 0 && ok;
}

}  // namespace recomp::rt
