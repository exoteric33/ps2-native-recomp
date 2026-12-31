#include "ps2/disc.hpp"
#include "ps2/disc_bundle.hpp"
#include "ps2/hitch.hpp"
#include "ps2/os.hpp"
#include "disc_folder.hpp"
#include "load_stats.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string_view>

namespace ps2::disc {

namespace {

std::FILE *g_file = nullptr;
Reader g_reader;
Probe g_probe;
std::uint64_t g_size = 0;
std::uint32_t g_layer1 = 0;
std::map<std::string, Entry> g_index;
// A two-layer disc has a file system on each layer, often with the same paths in both. The plain search (cdvdman's sceCdSearchFile,
// fileio's cdrom0:) reads layer 0's only, so g_index keeps layer 0's entry when both have a path; g_index1 holds layer 1's entries for
// sceCdLayerSearchFile with layer 1 (ps2sdk cdvdman.c, AFL-2.0: sceCdSearchFile is sceCdLayerSearchFile(..., 0), and only layer 1 adds
// the layer's start). Before 2026-11-10 layer 1's entry replaced layer 0's, and Champions of Norrath (issue #57) got the layer 1
// copy of \BG\DATA, read its directory (whose sectors count from layer 1's start) and loaded its data from the wrong layer.
std::map<std::string, Entry> g_index1;
bool g_walking_layer1 = false;
bool g_indexed = false;  // the reads while the file system is being read are not the game's

std::uint32_t u32(const std::uint8_t *p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

std::string upper(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// The image is untrusted (a damaged rip, or a crafted file): a directory that cannot be right is left out with one line, never
// read past its buffer. No real directory is near this size (a record is at least 34 bytes: 16 MiB is half a million names).
constexpr std::uint32_t kMaxDirectory = 16u << 20;

void damaged(const std::string &prefix, std::uint32_t sector, const char *why) {
    static int lines = 0;
    if (lines++ < 20) std::fprintf(stderr, "[disc] damaged directory '%s' at sector %u: %s (left out)\n", prefix.c_str(), sector, why);
}

void walk(std::uint32_t base, std::uint32_t lba, std::uint32_t size, const std::string &prefix, int depth, std::set<std::uint64_t> &seen) {
    if (depth > 16) return;
    // A directory that points back at itself or at a parent would be walked again and again: each extent is walked once.
    if (!seen.insert(std::uint64_t{base} + lba).second) return;
    if (size > kMaxDirectory) return damaged(prefix, base + lba, "too large");
    std::vector<std::uint8_t> data((size + kSector - 1) / kSector * kSector);
    if (!read(base + lba, static_cast<std::uint32_t>(data.size() / kSector), data.data())) return;
    std::size_t off = 0;
    while (off < size) {
        const std::uint8_t length = data[off];
        if (!length) {
            off = (off / kSector + 1) * kSector;
            continue;
        }
        // ISO 9660 (ECMA-119 9.1): a directory record is 33 bytes plus the name (at least one byte), all inside the directory.
        if (length < 34 || off + length > data.size()) return damaged(prefix, base + lba, "a record runs past its end");
        const std::uint8_t *rec = &data[off];
        off += length;
        const std::uint8_t name_len = rec[32];
        if (33u + name_len > length) {
            damaged(prefix, base + lba, "a name runs past its record");
            continue;
        }
        std::string name(reinterpret_cast<const char *>(rec + 33), name_len);
        if (name_len == 1 && (name[0] == 0 || name[0] == 1)) continue;
        const auto semi = name.find(';');
        if (semi != std::string::npos) name = name.substr(0, semi);
        const std::string path = prefix + upper(name);
        const bool dir = rec[25] & 2;
        const Entry entry{base + u32(rec + 2), u32(rec + 10), dir};
        if (g_walking_layer1) {
            g_index1[path] = entry;
            g_index.emplace(path, entry);  // layer 0's entry wins
        } else {
            g_index[path] = entry;
        }
        if (dir) walk(base, u32(rec + 2), u32(rec + 10), path + "/", depth + 1, seen);
    }
}

void index_layer(std::uint32_t pvd_sector, std::uint32_t base) {
    std::uint8_t pvd[kSector];
    if (!read(pvd_sector, 1, pvd) || std::memcmp(pvd, "\x01" "CD001", 6) != 0) return;
    const std::uint32_t root_lba = u32(pvd + 158);
    std::uint32_t root_size = u32(pvd + 166);
    if (root_size < 34) {
        std::uint8_t sec[kSector];
        if (read(base + root_lba, 1, sec) && sec[0] >= 34 && u32(sec + 2) == root_lba)
            root_size = u32(sec + 10);
    }
    std::set<std::uint64_t> seen;
    walk(base, root_lba, root_size, "", 0, seen);
}

void self_check();

}

bool open(const std::string &path) {
    if ((path == kBundleSentinel && open_bundle(path)) || open_folder(path) || open_bundle(path)) {
        if (g_file) {
            std::fclose(g_file);
            g_file = nullptr;
        }
        return true;
    }
    std::FILE *file = os::open(path, "rb");
    if (!file) return false;
#if defined(_WIN32)
    const long long end = _fseeki64(file, 0, SEEK_END) == 0 ? _ftelli64(file) : -1;
#else
    const long long end = fseeko(file, 0, SEEK_END) == 0 ? static_cast<long long>(ftello(file)) : -1;
#endif
    if (end < 0) {
        std::fprintf(stderr, "[disc] %s: cannot find the size of the image\n", path.c_str());
        std::fclose(file);
        return false;
    }
    // A second image (a disc swap) replaces the first: its file is closed once the reader no longer uses it, so it is neither
    // leaked nor kept locked.
    std::FILE *previous = g_file;
    g_file = file;
    const bool opened = open(path, static_cast<std::uint64_t>(end), [file](std::uint64_t offset, void *out, std::size_t bytes) -> std::size_t {
        // A failed seek reads nothing (read() then says "short read") instead of the sectors at the old position.
#if defined(_WIN32)
        if (_fseeki64(file, static_cast<long long>(offset), SEEK_SET) != 0) return 0;
#else
        if (fseeko(file, static_cast<off_t>(offset), SEEK_SET) != 0) return 0;
#endif
        return std::fread(out, 1, bytes, file);
    });
    if (previous) std::fclose(previous);
    return opened;
}

bool open(const std::string &name, std::uint64_t size, Reader reader, Probe probe) {
    g_reader = std::move(reader);
    g_probe = std::move(probe);
    g_size = size;
    g_layer1 = 0;  // a second image without a second layer must not keep the first one's
    g_index.clear();
    g_index1.clear();
    g_indexed = false;
    index_layer(16, 0);
    std::uint8_t pvd[kSector];
    read(16, 1, pvd);
    const std::uint32_t layer0 = u32(pvd + 80);
    for (std::uint32_t s = layer0; s < layer0 + 64 && static_cast<std::uint64_t>(s) * kSector < g_size; ++s) {
        std::uint8_t probe[kSector];
        if (read(s, 1, probe) && std::memcmp(probe, "\x01" "CD001", 6) == 0) {
            g_layer1 = s - 16;
            g_walking_layer1 = true;
            index_layer(s, g_layer1);
            g_walking_layer1 = false;
            break;
        }
    }
    std::fprintf(stderr, "[disc] %s: %zu files, %llu sectors, layer 1 at %u\n", name.c_str(), g_index.size(),
                 static_cast<unsigned long long>(g_size / kSector), g_layer1);
    g_indexed = true;
    if (!os::env("PS2_DISC_CHECK").empty()) self_check();
    return true;
}

bool is_open() { return static_cast<bool>(g_reader); }

static std::atomic<std::uint64_t> g_sectors_read{0};
std::uint64_t sectors_read() { return g_sectors_read.load(std::memory_order_relaxed); }

bool read(std::uint32_t sector, std::uint32_t count, void *out) {
    if (!g_reader) return false;
    g_sectors_read.fetch_add(count, std::memory_order_relaxed);
    const cost::Timer time_it(cost::kDisc);
    const std::size_t want = static_cast<std::size_t>(count) * kSector;
    if (cost::on()) cost::g_disc_bytes += want;
    const auto started = hitch::on() ? hitch::Clock::now() : hitch::Clock::time_point{};
    const std::size_t got = g_reader(static_cast<std::uint64_t>(sector) * kSector, out, want);
    if (hitch::on()) {  // PS2_HITCH_LOG=<ms>: a disc read that held the game up (one third of the limit, since a frame has other work too)
        const double ms = hitch::ms_since(started);
        if (ms > hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] disc read of %u sectors at sector %u (%.1f MB) took %.1f ms\n", count, sector, want / 1048576.0, ms);
    }
    if (got < want) std::memset(static_cast<std::uint8_t *>(out) + got, 0, want - got);
    // A game on a two-layer disc reads the second layer with the same sector numbers, which simply continue: the layer
    // boundary is not a gap in the image. Say so once, and say it when a read comes back short (the rest is filled with
    // zeros, which would otherwise go unnoticed). PS2_TRACE_DISC=1 prints every read in layer 1 and past the 4 GiB line.
    static const bool trace = !os::env("PS2_TRACE_DISC").empty();
    static std::uint32_t short_reads = 0, layer1_reads = 0;
    if (g_indexed && g_layer1 && count && sector + count > g_layer1 && (!layer1_reads++ || trace))
        std::fprintf(stderr, "[disc] read in layer 1: sector %u count %u (read %u)\n", sector, count, layer1_reads);
    if (got < want && count && short_reads++ < 20)
        std::fprintf(stderr, "[disc] short read: sector %u count %u, %zu of %zu bytes (the rest is zero)\n", sector, count, got, want);
    return got > 0 || !count;
}

namespace {

// FNV-1a of one sector, to compare with the same sector read by another program (scripts/disc.py reads the image with
// plain Python). The 4 GiB line lies in the second layer of a two-layer disc, and a read there is the one a 32-bit offset
// would get wrong.
std::uint64_t checksum(std::uint32_t sector) {
    std::uint8_t data[kSector];
    read(sector, 1, data);
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (const std::uint8_t b : data) h = (h ^ b) * 0x100000001B3ull;
    return h;
}

void self_check() {
    const std::uint32_t last = static_cast<std::uint32_t>(g_size / kSector ? g_size / kSector - 1 : 0);
    for (const std::uint32_t s : {0u, 16u, g_layer1, g_layer1 + 16u, (1u << 21) - 1u, 1u << 21, (1u << 21) + 1u, last})
        if (s <= last) std::fprintf(stderr, "[disc-check] sector %u fnv1a %016llx\n", s, static_cast<unsigned long long>(checksum(s)));
    for (const auto &[path, entry] : g_index)
        if (g_layer1 && !entry.directory && entry.sector >= g_layer1) {
            const std::uint32_t end = entry.sector + (entry.size ? (entry.size - 1) / kSector : 0);
            std::fprintf(stderr, "[disc-check] layer 1 file %s: sectors %u to %u, first %016llx, last %016llx\n", path.c_str(), entry.sector, end,
                         static_cast<unsigned long long>(checksum(entry.sector)), static_cast<unsigned long long>(checksum(end)));
        }
}

}

bool ready(std::uint32_t sector, std::uint32_t count) {
    return !g_probe || g_probe(static_cast<std::uint64_t>(sector) * kSector, static_cast<std::size_t>(count) * kSector);
}

namespace {
std::string index_key(const std::string &raw) {
    std::string path = raw;
    const auto colon = path.find(':');
    if (colon != std::string::npos) path = path.substr(colon + 1);
    std::replace(path.begin(), path.end(), '\\', '/');
    const auto semi = path.find(';');
    if (semi != std::string::npos) path = path.substr(0, semi);
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    return upper(path);
}
}

std::optional<Entry> find(const std::string &raw) {
    const std::string key = index_key(raw);
    auto it = g_index.find(key);
    if (it != g_index.end()) return it->second;
    // The console's search compares only the first 12 characters of a file's name (cdvdman_cmpname in ps2sdk's cdvdman.c, AFL-2.0), so a
    // longer name finds the 8.3 file it starts with. Heroes of Might and Magic: Quest for the DragonBone Staff restarts the IOP with
    // \IRX\IOPRP214.IMG.IMG;1 and needs \IRX\IOPRP214.IMG (issue #321). Folder names are compared whole.
    constexpr std::size_t kCompared = 12;
    const auto slash = key.rfind('/');
    const std::size_t name = slash == std::string::npos ? 0 : slash + 1;
    if (key.size() - name <= kCompared) return std::nullopt;
    it = g_index.find(key.substr(0, name + kCompared));
    if (it == g_index.end() || it->second.directory) return std::nullopt;
    return it->second;
}

std::optional<Entry> find(const std::string &raw, int layer) {
    if (layer != 0) {
        const auto it = g_index1.find(index_key(raw));
        if (it != g_index1.end()) return it->second;
    }
    return find(raw);  // layer 0, a one-layer disc, or a path only layer 0 has (as before)
}

namespace {

// One directory record at `off` of a directory's sectors; false where the list ends (a length of 0) or a record cannot be right.
struct Record {
    std::size_t length;
    std::uint32_t extent, size;
    const std::uint8_t *date;
    bool directory;
    std::string name;
};
bool record_at(const std::uint8_t *data, std::size_t end, std::size_t off, Record &r) {
    if (off >= end || data[off] < 34 || off + data[off] > end || 33u + data[off + 32] > data[off]) return false;
    const std::uint8_t *p = data + off;
    r = Record{p[0], u32(p + 2), u32(p + 10), p + 18, (p[25] & 2) != 0, std::string(reinterpret_cast<const char *>(p + 33), p[32])};
    return true;
}

// The folder `name` directly inside the directory at `lba`, compared exactly. The console finds it in the disc's path table, which names
// every folder, so all sectors of the parent count here.
std::optional<std::uint32_t> find_subfolder(std::uint32_t base, std::uint32_t lba, const std::string &name) {
    std::vector<std::uint8_t> data(kSector);
    Record r;
    if (!read(base + lba, 1, data.data()) || !record_at(data.data(), kSector, 0, r) || r.size > kMaxDirectory) return std::nullopt;
    data.resize(std::max<std::size_t>(1, (std::size_t{r.size} + kSector - 1) / kSector) * kSector);  // the first record is the folder itself
    if (!read(base + lba, static_cast<std::uint32_t>(data.size() / kSector), data.data())) return std::nullopt;
    for (std::size_t start = 0; start < data.size(); start += kSector)
        for (std::size_t off = start; record_at(data.data(), start + kSector, off, r); off += r.length)
            if (r.directory && r.name == name) return r.extent;
    return std::nullopt;
}

}

// Follows cdvdman (ps2sdk cdvdman.c, AFL-2.0: cdrom_dopen, CdSearchFileInner, CD_newmedia, CD_cachefile):
// - "\." is put behind the name unless it ends that way ("." alone becomes "\."), and the result must start with a backslash. So "",
//   ".", "\" and "\." are the root and "\FOLDER" and "\FOLDER\." a folder; "FOLDER" without the backslash (unless empty), "/FOLDER",
//   "\FOLDER\" and "\FOLDER;1" are not found, nor is a file's name. Folder names are compared exactly, small and capital letters too, and a name has at
//   most seven backslashes.
// - Only the folder's first sector is read, and at most 64 entries of it: the console never lists more.
// - The first two records are listed as "." and "..", then the rest in the disc's order with the name as it stands there, so a file
//   keeps its ";1" and a folder has none.
// - The date is the record's own (its time zone is left out).
std::optional<Folder> list_folder(const std::string &name, int layer) {
    constexpr std::size_t kNameBuffer = 128, kLevels = 8, kEntries = 64;
    if (!g_reader || layer < 0 || layer > 1 || (layer == 1 && !g_layer1)) return std::nullopt;
    std::string path = name == "." ? "\\." : name;
    if (path.size() < 2 || path.compare(path.size() - 2, 2, "\\.") != 0) path += "\\.";
    if (path.size() >= kNameBuffer || path.front() != '\\') return std::nullopt;
    if (static_cast<std::size_t>(std::count(path.begin(), path.end(), '\\')) >= kLevels) return std::nullopt;

    const std::uint32_t base = layer ? g_layer1 : 0;
    std::vector<std::uint8_t> data(kSector);
    if (!read(base + 16, 1, data.data()) || std::memcmp(data.data(), "\x01" "CD001", 6) != 0) return std::nullopt;
    const std::uint32_t root = u32(data.data() + 158);
    std::uint32_t lba = root;
    for (std::size_t at = 1, slash; (slash = path.find('\\', at)) != std::string::npos; at = slash + 1) {
        const std::string part = path.substr(at, slash - at);
        if (part.empty() && lba == root) continue;  // the root is its own parent and has an empty name
        const auto next = find_subfolder(base, lba, part);
        if (!next) return std::nullopt;
        lba = *next;
    }

    if (!read(base + lba, 1, data.data())) return std::nullopt;
    Folder folder{base + lba, {}};
    Record r;
    for (std::size_t off = 0; folder.entries.size() < kEntries && record_at(data.data(), kSector, off, r); off += r.length) {
        const std::size_t i = folder.entries.size();
        const std::uint32_t year = r.date[0] + 1900u;
        folder.entries.push_back(FolderEntry{i == 0 ? "." : i == 1 ? ".." : r.name, r.size, r.directory,
                                             {0, r.date[5], r.date[4], r.date[3], r.date[2], r.date[1], static_cast<std::uint8_t>(year),
                                              static_cast<std::uint8_t>(year >> 8)}});
    }
    if (folder.entries.empty()) return std::nullopt;
    return folder;
}

namespace {

bool read_boot_file(const std::string &path, std::size_t limit, std::vector<std::uint8_t> &out, std::string &why) {
    const auto entry = find(path);
    if (!entry || entry->directory) {
        why = path + ": file not found in the disc image";
        return false;
    }
    const std::uint64_t offset = std::uint64_t{entry->sector} * kSector;
    if (!entry->size || entry->size > limit || offset > g_size || entry->size > g_size - offset) {
        why = path + ": empty, too large or outside the disc image";
        return false;
    }
    out.resize(entry->size);
    // Boot is host I/O. Guest read() pads short sector reads with zeroes; here every file byte must be present.
    if (g_reader(offset, out.data(), out.size()) != out.size()) {
        out.clear();
        why = path + ": short read from the disc image";
        return false;
    }
    return true;
}

std::string_view trim_boot_value(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    return begin == std::string_view::npos ? std::string_view{} : text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

}

bool read_boot_elf(std::string &program, std::vector<std::uint8_t> &elf, std::string &why) {
    program.clear();
    elf.clear();
    why.clear();
    if (!is_open()) {
        why = "no disc image is open";
        return false;
    }
    // These are host allocation limits for untrusted file metadata, not PS2 hardware limits.
    std::vector<std::uint8_t> cnf;
    if (!read_boot_file("SYSTEM.CNF", 64u << 10, cnf, why)) return false;
    std::string_view text(reinterpret_cast<const char *>(cnf.data()), cnf.size());
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    text = text.substr(0, text.find('\0'));  // tolerate a padded configuration file
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        const auto equal = line.find('=');
        if (equal == std::string_view::npos || upper(std::string(trim_boot_value(line.substr(0, equal)))) != "BOOT2") continue;
        const auto value = trim_boot_value(line.substr(equal + 1));
        const auto colon = value.find(':');
        if (value.empty() || (colon != std::string_view::npos && upper(std::string(value.substr(0, colon))) != "CDROM0")) {
            why = "SYSTEM.CNF: BOOT2 must name a file on cdrom0";
            return false;
        }
        const std::string path(value);
        std::vector<std::uint8_t> bytes;
        if (!read_boot_file(path, 128u << 20, bytes, why)) return false;
        if (bytes.size() < 52 || std::memcmp(bytes.data(), "\x7F" "ELF\x01\x01", 6) != 0) {
            why = path + ": not a little endian ELF32 file";
            return false;
        }
        program = path;
        if (colon == std::string_view::npos)
            program = std::string("cdrom0:") + ((path.front() == '\\' || path.front() == '/') ? "" : "\\") + path;
        elf = std::move(bytes);
        return true;
    }
    why = "SYSTEM.CNF does not name a BOOT2 program";
    return false;
}

std::uint32_t layer1_start() { return g_layer1; }
std::uint64_t sector_count() { return g_size / kSector; }

}
