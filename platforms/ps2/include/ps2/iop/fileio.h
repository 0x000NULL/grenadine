// The HLE IOP's ioman layer behind the FILEIO RPC server (0x80000001, ps2/sif.h): one guest fd
// space holding console ttys and a `host:` directory on the host filesystem (STATUS.md M2.4,
// DECISIONS.md #22). The RPC server (src/iop/rpc_servers.cpp) only marshals arguments; every
// file operation, the path mapping and the errno values live here so they can be tested without
// SIF.
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk common/include
// (fileio-common.h, io_common.h, iox_stat.h: FIO_O_* flags, io_stat_t / io_dirent_t layouts,
// FIO_SO_* mode bits), iop/fs/fileio (what each FILEIO function sends back and how many bytes it
// DMAs), ee/libcglue/src (ps2sdkapi.c: how the EE turns the replies into POSIX results) and
// Play! Source/iop/Iop_Ioman.cpp + ioman/PathDirectoryIterator.cpp (dread returns the name length,
// 0 at the end; no "." / ".." entries).
//
// Host root and path rules (a security boundary; tests/unit/fileio_test.cpp):
//   * Devices `host:` and `host0:` map into one host directory, the root (set_host_root; the
//     runtime's `--host-dir`, runtime/src/main_stub.cpp). `host:foo`, `host:/foo`, `host0:\foo`
//     all name <root>/foo. `rom0:`/`rom:` is an empty device (no BIOS): every name is -ENOENT.
//     `mc0:`/`mc1:` is mcman's ioman device once an mcman module is loaded (M4.3,
//     ps2/iop/memcard.h: the memory card folders, mcman's errno mapping). Every other device
//     (cdrom0:, ...) is -ENODEV.
//   * The part after the colon is split on '/' and '\'; empty and "." components are dropped,
//     ".." removes the previous component and is -EACCES when there is none (it would leave the
//     root). Nothing else is ever resolved against the host: an absolute host path such as
//     `host:/etc/passwd` is <root>/etc/passwd.
//   * Every component must be a portable file name, identical on Linux and Windows: no control
//     characters, none of < > : " | ? *, no trailing '.' or ' ', not a Windows device name
//     (CON, PRN, AUX, NUL, COM0-9, LPT0-9, with or without an extension), valid UTF-8. Anything
//     else is -EACCES. This also rules out drive letters and alternate data streams.
//   * No component below the root may be a symbolic link (on Windows: any reparse point, which
//     covers symlinks and junctions), whether it points inside the root or not: -EACCES. The
//     root itself is canonicalised once, so it may be reached through a link.
//   * dread lists only entries that pass the same rules, so everything listed can be opened.
// Determinism: dread returns the entries sorted by their UTF-8 bytes (host directory order is
// not stable), snapshotted at dopen; getstat and dread report fixed mode bits (files 0x16 =
// FIO_SO_IFREG|R|W, directories 0x27 = FIO_SO_IFDIR|R|W|X, whatever the host permissions) and a
// fixed timestamp (kFixedTime, 2000-01-01 00:00:00) for ctime/atime/mtime; only the size comes
// from the host. No wall clock is read.
#pragma once
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"

namespace ps2::iop::fileio {

using recomp::s32;
using recomp::u32;
using recomp::u8;

// ioman open flags (io_common.h FIO_O_*).
inline constexpr u32 kORdonly = 0x0001;
inline constexpr u32 kOWronly = 0x0002;
inline constexpr u32 kORdwr = 0x0003;
inline constexpr u32 kODiropen = 0x0008;
inline constexpr u32 kONblock = 0x0010;
inline constexpr u32 kOAppend = 0x0100;
inline constexpr u32 kOCreat = 0x0200;
inline constexpr u32 kOTrunc = 0x0400;
inline constexpr u32 kOExcl = 0x0800;

// ioman stat mode bits (iox_stat.h FIO_SO_*), what libcglue's io_to_posix_mode decodes.
inline constexpr u32 kSoIfreg = 0x0010;
inline constexpr u32 kSoIfdir = 0x0020;
inline constexpr u32 kSoIroth = 0x0004;
inline constexpr u32 kSoIwoth = 0x0002;
inline constexpr u32 kSoIxoth = 0x0001;
inline constexpr u32 kModeFile = kSoIfreg | kSoIroth | kSoIwoth;             // 0x16
inline constexpr u32 kModeDir = kSoIfdir | kSoIroth | kSoIwoth | kSoIxoth;  // 0x27

// Guest errno values (newlib numbering, which ps2sdk's ioman/libcglue use), returned negated.
inline constexpr s32 kENOENT = 2;
inline constexpr s32 kEIO = 5;
inline constexpr s32 kEBADF = 9;
inline constexpr s32 kEACCES = 13;
inline constexpr s32 kEBUSY = 16;
inline constexpr s32 kEEXIST = 17;
inline constexpr s32 kENODEV = 19;
inline constexpr s32 kENOTDIR = 20;
inline constexpr s32 kEISDIR = 21;
inline constexpr s32 kEINVAL = 22;
inline constexpr s32 kEMFILE = 24;
inline constexpr s32 kENOTEMPTY = 90;

/// First fd handed out (0..2 are the console: 1 and 2 write to it, 0 reads EOF).
inline constexpr s32 kFirstFd = 3;
/// At most this many handles (files, directories, ttys) are open at once; more is -EMFILE.
inline constexpr s32 kMaxHandles = 128;

/// io_stat_t (40 bytes): mode, attr, size, ctime[8], atime[8], mtime[8], hisize. Time bytes:
/// [0] unused, [1] sec, [2] min, [3] hour, [4] day, [5] month (1-12), [6..7] year little-endian.
struct IoStat {
    u32 mode = 0;
    u32 attr = 0;
    u32 size = 0;
    u8 ctime[8] = {};
    u8 atime[8] = {};
    u8 mtime[8] = {};
    u32 hisize = 0;
};
inline constexpr std::size_t kIoStatSize = 40;
/// io_dirent_t: io_stat_t, char name[256], void* privdata = 300 bytes (what fileio DMAs back).
inline constexpr std::size_t kIoDirentSize = 300;
inline constexpr std::size_t kNameMax = 256;
/// The fixed timestamp of every stat: 2000-01-01 00:00:00.
inline constexpr u8 kFixedTime[8] = {0, 0, 0, 0, 1, 1, 0xD0, 0x07};

/// Little-endian guest layouts.
void stat_to_bytes(const IoStat& st, u8 out[kIoStatSize]);
void dirent_to_bytes(const IoStat& st, std::string_view name, u8 out[kIoDirentSize]);

/// Sets the host directory `host:` maps to (canonicalised). False, with `error`, when it does not
/// exist or is not a directory; the previous root is kept then. An empty `dir` unsets it (every
/// host: access is then -ENODEV).
bool set_host_root(const std::filesystem::path& dir, std::string* error);
/// The canonical host root, empty when unset.
const std::filesystem::path& host_root();

/// A file name component that means the same file on Linux and Windows (the rule above; also
/// the memory card's, ps2/iop/memcard.h).
bool portable_name(std::string_view component);
/// True when `p` exists and is a symbolic link (Windows: any reparse point); `exists` reports
/// whether anything is there at all.
bool is_link(const std::filesystem::path& p, bool* exists);

/// Maps a guest path to a host path under the root (rules above). Returns 0, -ENOENT (rom0:),
/// -ENODEV (not a host: path or no root set) or -EACCES (escapes the root / not portable / a symlink).
s32 map_path(std::string_view guest, std::filesystem::path* out);

// ioman operations. Each returns >= 0 on success and a negated guest errno on failure.
s32 open(std::string_view name, u32 flags);
s32 close(s32 fd);
/// Reads up to `size` bytes into `out` (resized to what was read); returns the count.
s32 read(s32 fd, u32 size, std::vector<u8>* out);
/// fd 1/2 and tty fds go to the console sink (ps2::mmio_console_write).
s32 write(s32 fd, const u8* data, u32 size);
s32 lseek(s32 fd, s32 offset, s32 whence);
s32 remove(std::string_view name);
s32 mkdir(std::string_view name);
s32 rmdir(std::string_view name);
s32 dopen(std::string_view name);
s32 dclose(s32 fd);
/// Next entry of a dopen'ed directory: returns strlen(name) (> 0) and fills `st`/`name`, 0 at
/// the end.
s32 dread(s32 fd, IoStat* st, std::string* name);
s32 getstat(std::string_view name, IoStat* st);
/// host: accepted when the path exists (returns 0) but changes nothing: modes and times are
/// fixed. mc0:/mc1: go to the memory card's mc_chstat with `cbit` (FIO_CST_*) and `st`.
s32 chstat(std::string_view name, u32 cbit = 0, const IoStat& st = IoStat{});

/// Closes every handle (sif::reset). The host root is configuration and is kept.
void reset();

}  // namespace ps2::iop::fileio
