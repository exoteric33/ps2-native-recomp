#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps2::disc {

inline constexpr const char *kBundleSentinel = "@bundle";

// Two versions of the pack, told apart by the footer's magic (the last 64 bytes of the file):
//   "PS2PACK1": every TOC offset is a byte offset in the file (the pack of before; still read).
//   "PS2PACK2": the disc's files are stored in blocks, each compressed with deflate on its own or kept as it is when that saves
//               less than 3 %. A TOC entry with kBundleFlagPacked has its bundle_offset in the uncompressed
//               stream of those blocks; one entry of kind kBundleBlockIndex says where the block index lies. Runners of before
//               refuse such a pack instead of reading compressed bytes as disc sectors.
inline constexpr const char *kBundleMagicV1 = "PS2PACK1";
inline constexpr const char *kBundleMagicV2 = "PS2PACK2";
inline constexpr std::uint8_t kBundleKindAsset = 0, kBundleKindSpan = 1, kBundleBlockIndex = 2;
inline constexpr std::uint8_t kBundleFlagPacked = 1;  // bundle_offset is an offset in the packed stream, not in the file

#pragma pack(push, 1)
struct Ps2BundleFooter {
    char magic[8];               // "PS2PACK1" or "PS2PACK2"
    std::uint64_t bundle_start;  // byte offset where appended payload starts
    std::uint64_t toc_offset;    // byte offset where TOC starts
    std::uint64_t toc_size;      // byte length of TOC
    std::uint64_t total_sectors; // virtual disc total_sectors
    std::uint32_t layer1_start;  // virtual disc layer1_start
    std::uint32_t entry_count;   // number of TOC entries
    char game_id[16];            // null-terminated game identifier (e.g. "mhdos")
};

struct Ps2BundleTocEntryHeader {
    std::uint8_t kind;           // 0 = ASSET, 1 = DISC_SPAN, 2 = BLOCK_INDEX (PS2PACK2)
    std::uint8_t flags;          // 0 = raw/uncompressed, kBundleFlagPacked = in the packed stream (PS2PACK2)
    std::uint16_t reserved;      // 0
    std::uint32_t path_len;      // UTF-8 byte length of virtual_path following header
    std::uint64_t disk_offset;   // for DISC_SPAN: start byte offset on virtual ISO (sector * 2048); BLOCK_INDEX: the stream's length
    std::uint64_t bundle_offset; // absolute byte offset inside the executable file (packed: offset in the stream)
    std::uint64_t byte_length;   // payload size in bytes
};

// The block index of a PS2PACK2 pack (at the BLOCK_INDEX entry's bundle_offset): this header, then block_count entries. Block i
// holds the stream's bytes [i * block_size, (i + 1) * block_size), the last one fewer. Two blocks with the same bytes may share
// their stored bytes (same offset).
struct Ps2BundleBlockIndexHeader {
    char magic[4];               // "BLK1"
    std::uint32_t block_size;    // bytes of stream per block (131072)
    std::uint32_t block_count;
    std::uint32_t reserved;      // 0
};

struct Ps2BundleBlock {
    std::uint64_t offset;        // where its stored bytes start, a byte offset like bundle_offset
    std::uint32_t stored;        // their length
    std::uint8_t codec;          // 0 = stored as it is, 1 = raw deflate (RFC 1951)
    std::uint8_t reserved[3];
};
#pragma pack(pop)

static_assert(sizeof(Ps2BundleFooter) == 64, "Ps2BundleFooter must be 64 bytes");
static_assert(sizeof(Ps2BundleTocEntryHeader) == 32, "Ps2BundleTocEntryHeader must be 32 bytes");
static_assert(sizeof(Ps2BundleBlockIndexHeader) == 16 && sizeof(Ps2BundleBlock) == 16, "block index entries are 16 bytes");

struct SelfBundleInfo {
    std::string exe_path;
    std::string game_id;
    std::string boot_elf_arg;       // e.g. "cdrom0:\\SLPM_662.80;1"
    std::uint64_t bundle_start = 0;
    std::uint64_t toc_offset = 0;
    std::uint64_t total_sectors = 0;
    std::uint32_t layer1_start = 0;
    int version = 1;                // 1 = PS2PACK1, 2 = PS2PACK2 (compressed blocks)
};

// Returns the absolute UTF-8 path of the currently running executable.
std::string current_executable_path();

// Checks whether `exe_path` (or the current executable if empty) contains an
// appended PS2PACK1 bundle. Thread-safe and cached after first probe.
bool detect_self_bundle(SelfBundleInfo *out_info = nullptr, const std::string &exe_path = {});

// Mounts the virtual disc directly from the PS2PACK1 bundle inside `exe_path`
// (or the current executable when `path == "@bundle"`).
bool open_bundle(const std::string &path);

// Why the program's own game could not be opened (a split pack whose data file is missing or damaged), in plain words; "" if none.
std::string bundle_problem();

// Reads a named virtual asset (e.g. "boot.elf", "translations/01_ui_system.json")
// from the active self-bundle into `out`.
bool read_bundle_asset(const std::string &virtual_path, std::vector<std::uint8_t> &out);

// Lists all asset virtual paths in the bundle starting with `prefix` (e.g. "translations/").
std::vector<std::string> list_bundle_assets(const std::string &prefix);

// Returns a writable user data directory for saves/logs/quick-states when running
// as a single-file bundle: prefers `<exe_dir>/saves` if writable, falling back to
// `$XDG_DATA_HOME/ps2recomp/<game_id>` on Linux or `%APPDATA%\ps2recomp\<game_id>` on Windows.
std::string bundle_writable_data_dir();

// Extracts bundled runtime shared libraries under `subdir` (e.g. "ee-live" or "vu1-live")
// into a persistent user cache directory if not already extracted.
// Returns the extracted directory path, or empty string if the bundle has no files in `subdir`.
std::string ensure_bundle_live_cache(const std::string &subdir);

}  // namespace ps2::disc
