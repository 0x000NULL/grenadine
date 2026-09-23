// Minimal PNG encoder for frame dumps (`--dump-dir`, M3.4). Own code, no dependency.
//
// Output: 8-bit RGB (colour type 2), non-interlaced; IHDR, one IDAT, IEND. The zlib stream uses
// stored (uncompressed) deflate blocks of at most 65535 bytes, header 0x78 0x01, Adler-32
// trailer; chunk CRCs are CRC-32 (ISO 3309 / PNG spec polynomial 0xEDB88320); every scanline
// has filter type 0. No time, text or gamma chunk: the bytes are a pure function of the pixels,
// so equal frames give byte-identical files on every host. A 640x448 frame is ~861 KB.
#pragma once
#include <string>
#include <vector>

#include "common/types.h"

namespace recomp::rt {

/// PNG file bytes of a width x height RGB8 image (rows top to bottom, 3 bytes per pixel).
std::vector<u8> png_encode_rgb(u32 width, u32 height, const u8* rgb);
/// Writes png_encode_rgb's bytes to `path`. False on an I/O error.
bool png_write_rgb(const std::string& path, u32 width, u32 height, const u8* rgb);

/// CRC-32 and Adler-32 as the encoder uses them (exposed for tests).
u32 png_crc32(const u8* data, std::size_t len, u32 crc = 0);
u32 png_adler32(const u8* data, std::size_t len, u32 adler = 1);

}  // namespace recomp::rt
