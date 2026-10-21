// The HLE memory card: mcman's file system on a host directory (M4.3, DECISIONS #58). The card in
// port P is the folder `<card root>/mc<P>/`; every file and directory on the card is a file or
// directory there, with the same name and the same bytes. The RPC server of ps2sdk's libmc
// (MCSERV / XMCSERV, 0x80000400) is platforms/ps2/src/iop/mcserv.cpp; the `mc0:` / `mc1:` ioman
// device behind fileio is in iop/fileio.cpp. Both call this layer, which mirrors mcman's exports
// (McDetectCard, McOpen, McGetDir, ...) and their sceMcRes* answers, so it can be tested without
// SIF (tests/unit/memcard_test.cpp).
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk 3304cd8
// iop/memorycard/mcman (main.c, ps2mc_fio.c, mcdev.c, mcsio2.c: detection, open/getdir/chdir/
// delete/setinfo semantics, mode bits of new entries, the free-cluster count, MAX_FDHANDLES,
// mcman_ioerrcode), iop/memorycard/mcserv (the RPC server), ee/rpc/memorycard (libmc) and
// common/include/libmc-common.h (sceMcRes*, sceMcFileAttr*, sceMcTblGetDir).
//
// The model:
//   * Presence. Port 0 always holds a card: its folder (and the card root) is created at the
//     first access when missing. Port 1 holds a card while `<card root>/mc1/` exists (create the
//     folder to insert one). No multitap: slot != 0 and port > 1 are empty. An empty port answers
//     -11 (what mcman's PS1 probe returns after its retries).
//   * Detection, as mcman's probe: the first access to a card after the run started (or after it
//     was inserted) answers -1 (sceMcResChangedCard) for a formatted card, -2 (sceMcResNoFormat)
//     for an unformatted one; later accesses answer 0. Every operation probes first, so an
//     operation on a card nobody probed yet answers -1 / -2 and does nothing, as on mcman.
//   * Format state: a card folder is a formatted card. mcUnformat empties the folder and leaves
//     the card unformatted for the rest of the run (an unformatted card cannot be represented in
//     a folder, so the next run sees a formatted, empty card); its next probe answers -2 once
//     (mcman re-reads a card whose cardform is 0); mcFormat empties it and formats. Operations on
//     an unformatted card answer -2.
//   * Names. '/' separates components, a leading '/' starts at the card root, otherwise at the
//     port's current directory (mcChdir; the ioman device uses the same one). "." and ".." work
//     as on the card (".." of the root is the root). A component is at most kNameMax (31) bytes
//     and must be a portable host file name (the fileio rule, ps2/iop/fileio.h): anything else
//     is -4, as if it did not exist (mcman would store a 32-byte name unterminated). Lookups
//     compare names byte for byte, as mcman does; creating or renaming to a name that differs
//     from an existing one only in ASCII case is -5 (sceMcResDeniedPermit), because a Windows
//     host could not keep both. Symbolic links / reparse points on the card are invisible.
//   * Entries. A directory holds slots, as on mcman: a new entry takes the first slot whose entry
//     was deleted, else a new one; deleting keeps the slot (the directory never shrinks, its
//     clusters stay used, mcGetEntSpace counts the free slots); listings walk the slots in order.
//     The slots are kept for the directories the guest changed in this run; any other directory
//     (and every directory in the next run) is its folder, sorted by name bytes, without free
//     slots. A directory other than the root lists "." and ".." first, as mcman's getdir does.
//     Mode bits as mcman writes them: directories 0x8427 (R|W|X|SUBDIR|0400|EXISTS), new files
//     0x8417 (R|W|X|FILE|0400|EXISTS) until closed after a write, then 0x8497 (|CLOSED), which is
//     also what every file found on the host reports. Times come from the RTC, which is the fixed
//     clock of DECISIONS #26 (2000-01-01 00:00:00): created = modified = that instant, for every
//     entry. mcSetFileInfo changes of modes, attr and times last for the run only (a folder has
//     no portable place for them); renames are real.
//   * Space: an 8 MB card, kAllocatableClusters (8001) clusters of 1 KiB. A file uses
//     ceil(size / 1024) clusters, a directory ceil((2 + entries) / 2) (two 512-byte entries per
//     cluster, "." and ".." included), the root as well; free = 8001 - used, so an empty card
//     reports 8000 (freed directory slots still count). A write past the free space answers -3
//     (sceMcResFullDevice), keeps the file's size, leaves the card full (the file holds every
//     cluster it got, for the run) and closes the handle, as mcman's write does.
//   * Handles: kMaxHandles (3) open files or directories at once over both ports (mcman's
//     MAX_FDHANDLES), else -7. Deleting something that is open answers -5, as on mcman; renaming
//     it too (mcman would allow that, Windows cannot rename an open file, and the guest must see
//     the same answer on both hosts).
// Determinism: nothing reads a host clock; listings are sorted; the card content enters the state
// hash (state_bytes) as a digest of the tree.
#pragma once
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"

namespace ps2::iop::mc {

using recomp::s32;
using recomp::u16;
using recomp::u32;
using recomp::u8;

// sceMcRes* (libmc-common.h).
inline constexpr s32 kSucceed = 0;
inline constexpr s32 kChangedCard = -1;
inline constexpr s32 kNoFormat = -2;
inline constexpr s32 kFullDevice = -3;
inline constexpr s32 kNoEntry = -4;
inline constexpr s32 kDeniedPermit = -5;
inline constexpr s32 kNotEmpty = -6;
inline constexpr s32 kUpLimitHandle = -7;
inline constexpr s32 kNoCard = -11;  // an empty port (mcman's PS1 probe after 5 retries)

// sceMcFileAttr* and the open flags that share the bit space (libmc-common.h).
inline constexpr u32 kAttrReadable = 0x0001;
inline constexpr u32 kAttrWriteable = 0x0002;
inline constexpr u32 kAttrExecutable = 0x0004;
inline constexpr u32 kAttrDupProhibit = 0x0008;
inline constexpr u32 kAttrFile = 0x0010;
inline constexpr u32 kAttrSubdir = 0x0020;
inline constexpr u32 kCreateDir = 0x0040;
inline constexpr u32 kAttrClosed = 0x0080;
inline constexpr u32 kCreateFile = 0x0200;
inline constexpr u32 kAttr0400 = 0x0400;
inline constexpr u32 kAttrPdaExec = 0x0800;
inline constexpr u32 kAttrPs1 = 0x1000;
inline constexpr u32 kAttrHidden = 0x2000;
inline constexpr u32 kAttrExists = 0x8000;
inline constexpr u16 kModeDir = 0x8427;
inline constexpr u16 kModeNewFile = 0x8417;
inline constexpr u16 kModeFile = 0x8497;

// sceMcType*.
inline constexpr s32 kTypeNone = 0;
inline constexpr s32 kTypePs2 = 2;

inline constexpr u32 kClusterSize = 1024;
inline constexpr u32 kAllocatableClusters = 8001;  // mcman's format: clusters_per_card / 1000 * 1000 + 1
inline constexpr int kMaxHandles = 3;
inline constexpr std::size_t kNameMax = 31;
inline constexpr int kPorts = 2;

/// sceMcStDateTime: Resv2, Sec, Min, Hour, Day, Month, Year (u16 LE). The RTC's fixed instant
/// (DECISIONS #26, iop/cdvd.cpp): 2000-01-01 00:00:00.
inline constexpr u8 kRtcTime[8] = {0, 0, 0, 0, 1, 1, 0xD0, 0x07};

/// sceMcTblGetDir (64 bytes): _Create[8], _Modify[8], FileSizeByte, AttrFile (u16), Reserve1
/// (u16), Reserve2 (u32), PdaAplNo (u32), EntryName[32].
struct TblEntry {
    u8 create[8] = {};
    u8 modify[8] = {};
    u32 size = 0;
    u16 attr = 0;
    u16 reserve1 = 0;
    u32 reserve2 = 0;
    u32 pda = 0;
    std::string name;  // at most 31 bytes
};
inline constexpr std::size_t kTblEntrySize = 64;
void tbl_to_bytes(const TblEntry& e, u8 out[kTblEntrySize]);
TblEntry tbl_from_bytes(const u8 in[kTblEntrySize]);

/// mcman's ioman stat of an entry (io_stat_t through the old ioman: mode = SCE_STM_* bits).
struct Stat {
    u32 mode = 0;  // R 1, W 2, X 4, DupProhibit 8, file 0x10, dir 0x20, PdaExec 0x800, PS1 0x1000
    u32 attr = 0;
    u32 size = 0;
    u8 ctime[8] = {};
    u8 mtime[8] = {};
};

/// Sets the card root (the runtime's `--mc-dir`; default `<executable dir>/memcard`). Nothing is
/// created until the guest touches a card. Configuration: survives reset().
void set_root(const std::filesystem::path& dir);
const std::filesystem::path& root();

/// The mcman module is loaded (loadfile.cpp): the `mc` ioman device exists for fileio.
void set_device_loaded(bool loaded);
bool device_loaded();

// ------------------------------------------------------------------ mcman's exports
/// McDetectCard: 0, -1 / -2 at the first probe of a card, kNoCard for an empty port.
s32 detect(int port, int slot);
/// McGetMcType: kTypePs2 for a present card (after detect), else kTypeNone.
s32 card_type(int port, int slot);
/// McGetFormat > 0.
bool formatted(int port, int slot);
/// McGetFreeClusters: 0 for an unformatted or absent card.
s32 free_clusters(int port, int slot);

/// McOpen: an fd (0..2) for a file or a directory; 0 for a directory created with kCreateDir.
s32 open(int port, int slot, std::string_view name, u32 flags);
s32 close(s32 fd);
s32 flush(s32 fd);
/// McSeek: origin 0 SET, 2 END, anything else CUR; a negative result becomes 0.
s32 seek(s32 fd, s32 offset, s32 origin);
/// McRead: bytes read into `out` (resized), or an error.
s32 read(s32 fd, u32 size, std::vector<u8>* out);
s32 write(s32 fd, const u8* data, u32 size);
/// McGetDir: `flags` == 0 starts a listing of `name` ("dir/pattern", '*' and '?' wildcards),
/// otherwise continues the last one; appends up to `maxent` entries and returns their count.
s32 get_dir(int port, int slot, std::string_view name, u32 flags, s32 maxent, std::vector<TblEntry>* out);
/// McChDir: on success `cwd` is the new current directory ("/" or "/A/B").
s32 chdir(int port, int slot, std::string_view name, std::string* cwd);
/// The port's current directory as McChDir reports it.
std::string current_dir(int port);
/// McSetFileInfo (flags: 1 created, 2 modified, 4 / 0x200 mode bits, 8 attr, 0x10 rename).
s32 set_file_info(int port, int slot, std::string_view name, const TblEntry& info, u32 flags);
/// McDelete (flags != 0, mcman's undelete, is not supported: -4).
s32 remove(int port, int slot, std::string_view name, u32 flags);
s32 format(int port, int slot);
s32 unformat(int port, int slot);
/// McGetEntSpace: free directory entries in the directory's clusters.
s32 get_ent_space(int port, int slot, std::string_view name);

// ------------------------------------------------------- the ioman device (mc0:, mc1:)
/// mcman_ioerrcode: sceMcRes* -> negated errno (-4 -> -ENOENT, -5 -> -EACCES, -2 -> -EFORMAT,
/// ...); results >= 0 unchanged.
s32 io_errno(s32 result);
/// "mc0:" -> 0, "mc1:" -> 1 (mcman's modloadcb: "mc" + unit number); -1 for other devices.
int io_port(std::string_view device);
/// mc_open, mc_mkdir, mc_remove/mc_rmdir, mc_dopen, mc_getstat, mc_chstat of mcman's ioman
/// device: probe (a first -1 is absorbed), then the export; errno-style results.
s32 io_open(int port, std::string_view name, u32 flags);
s32 io_mkdir(int port, std::string_view name);
s32 io_remove(int port, std::string_view name);
s32 io_dopen(int port, std::string_view name);
s32 io_getstat(int port, std::string_view name, Stat* st);
/// statmask: FIO_CST_MODE 1, ATTR 2, CT 8, MT 0x20.
s32 io_chstat(int port, std::string_view name, const Stat& st, u32 statmask);
/// mc_dread: 1 and the next entry ("." and ".." included), 0 at the end; errno-style errors.
s32 io_dread(s32 fd, Stat* st, std::string* name);

/// Closes every handle and forgets detection, current directories and the run's attribute
/// changes (sif::reset). The root and the module flag are kept.
void reset();

/// State hash item 9 (ps2/state_hash.h): per port, a u32 state (0 = not touched by the guest,
/// 1 = empty port, 2 = unformatted, 3 = formatted) and the SHA-256 of the card tree (32 zero
/// bytes unless formatted): every entry depth first in name order, its path relative to the
/// card, its kind, mode, attr, times and, for a file, its size and bytes. 72 bytes.
void state_bytes(u8 out[72]);

}  // namespace ps2::iop::mc
