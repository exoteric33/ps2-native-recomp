#include "mcfs.hpp"

#include <algorithm>
#include <cstring>

// Where each rule comes from (public documentation and permissive sources only):
//   [mymc]  mymc by Ross Ridge, public domain (https://github.com/ps2dev/mymc): ps2mc.py for the superblock (pack_superblock's
//           layout), the FAT reached through the indirect FAT (read_fat_cluster, read_fat, lookup_fat), the chains (fat_chain),
//           folders (path_search, search_directory, _directory) and paths (pathname_split); ps2mc_dir.py for the entry layout
//           (_dirent_fmt) and the mode bits.
//   [nr]    this repository's scripts/mcformat.py, which checks a card by the same rules (check_file_system) and found that only the top
//           folder's "." entry holds the entry count: a folder below it takes the count from its entry in the parent. Its checks also
//           follow ps2sdk's mcman (AFL-2.0), as its docstring says.
// The numbers: a page has 512 data bytes and 16 spare bytes ([mymc] _calculate_derived: 4 spare bytes per 128); a cluster is two
// pages; the FAT has one 32-bit entry per allocatable cluster, bit 31 set for "in use", the other 31 bits the next cluster of the
// chain, 0xFFFFFFFF its last cluster; a folder is a chain of 512-byte entries.

namespace ps2::iop::mcfs {

namespace {

constexpr char kMagic[] = "Sony PS2 Memory Card Format ";   // 28 bytes, the start of the superblock in page 0 [mymc]
constexpr std::uint32_t kEntryBytes = 512;
constexpr std::uint32_t kInUse = 0x80000000u, kChainEnd = 0xFFFFFFFFu;
constexpr std::uint32_t kIndirectSlots = 32;                 // the superblock's indirect FAT list [mymc] pack_superblock

std::uint16_t u16(const std::uint8_t *p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }
std::uint32_t u32(const std::uint8_t *p) { return static_cast<std::uint32_t>(p[0] | p[1] << 8 | p[2] << 16 | static_cast<std::uint32_t>(p[3]) << 24); }
std::string num(std::uint64_t n) { return std::to_string(n); }

std::string join(const std::string &folder, const std::string &name) { return folder == "/" ? "/" + name : folder + "/" + name; }

// the names of a path, '/' between them; empty names (a leading, doubled or trailing '/') are dropped [mymc] pathname_split
std::vector<std::string> split(const std::string &path) {
    std::vector<std::string> out;
    std::string name;
    for (const char ch : path + "/") {
        if (ch != '/') { name += ch; continue; }
        if (!name.empty()) out.push_back(name);
        name.clear();
    }
    return out;
}

}

Card::Card(const std::uint8_t *data, std::size_t size) : data_(data) {
    if (!data || size < 512) {
        problem_ = "too short for a memory card (" + num(size) + " bytes; its first page alone has 512)";
        return;
    }
    // The superblock is in page 0's data bytes, the same place in both layouts. Its fields, in [mymc] pack_superblock's order
    // ("<28s12sHHHHLLLLLL8x128s128sbbxx"): magic, version, page size, pages per cluster, pages per erase block, a word, clusters on
    // the card, the first allocatable cluster, the number of allocatable clusters, the top folder's cluster, the two backup blocks,
    // 8 unused bytes, the indirect FAT list (32 words), the bad block list (32 words), card type and flags.
    if (std::memcmp(data, kMagic, sizeof kMagic - 1) != 0) {
        problem_ = "not a formatted card: its first page does not start with \"Sony PS2 Memory Card Format\"";
        return;
    }
    page_ = u16(data + 40);
    pages_per_cluster_ = u16(data + 42);
    clusters_ = u32(data + 48);
    alloc_offset_ = u32(data + 52);
    alloc_end_ = u32(data + 56);
    root_ = u32(data + 60);
    for (std::uint32_t i = 0; i < kIndirectSlots; ++i) indirect_[i] = u32(data + 80 + 4 * i);
    if (page_ != 512) {
        problem_ = "its superblock gives pages of " + num(page_) + " bytes; a card's pages have 512";
        return;
    }
    if (pages_per_cluster_ < 1 || pages_per_cluster_ > 16) {
        problem_ = "its superblock gives " + num(pages_per_cluster_) + " pages per cluster (a card has 2)";
        return;
    }
    cluster_ = page_ * pages_per_cluster_;
    // The image holds every page of the card, with its spare bytes or without them.
    const std::uint64_t pages = std::uint64_t{clusters_} * pages_per_cluster_, spare = page_ / 32;
    if (clusters_ && size == pages * (page_ + spare)) stride_ = page_ + static_cast<std::uint32_t>(spare);
    else if (clusters_ && size == pages * page_) stride_ = page_;
    else {
        problem_ = "the image holds " + num(size) + " bytes, but its superblock's " + num(pages) + " pages take " + num(pages * (page_ + spare)) +
                   " with their spare bytes or " + num(pages * page_) + " without";
        return;
    }
    if (alloc_offset_ == 0 || alloc_offset_ >= clusters_ || alloc_end_ == 0 || std::uint64_t{alloc_offset_} + alloc_end_ > clusters_) {
        problem_ = "its superblock's areas do not fit the card (first allocatable cluster " + num(alloc_offset_) + ", " + num(alloc_end_) +
                   " allocatable clusters, " + num(clusters_) + " clusters in all)";
        return;
    }
    if (root_ >= alloc_end_) {
        problem_ = "its top folder starts at allocatable cluster " + num(root_) + ", past the last one (" + num(alloc_end_ - 1) + ")";
        return;
    }
    const std::uint32_t per = cluster_ / 4;
    const std::uint64_t fat_clusters = (std::uint64_t{alloc_end_} + per - 1) / per;
    if ((fat_clusters + per - 1) / per > kIndirectSlots) {
        problem_ = "its " + num(alloc_end_) + " allocatable clusters need more FAT than the superblock's indirect list can reach";
        return;
    }
    // The top folder must be readable: its "." entry gives its entry count [nr].
    std::vector<Entry> top;
    std::string why;
    if (!entries(Folder{root_, word(alloc_offset_ + root_, 1), "/"}, top, why)) problem_ = why;
}

std::uint32_t Card::word(std::uint32_t cluster, std::uint32_t index) const {
    const std::uint64_t at = std::uint64_t{cluster} * cluster_ + std::uint64_t{index} * 4;
    return u32(data_ + (at / page_) * stride_ + at % page_);
}

void Card::copy_cluster(std::uint32_t cluster, std::uint8_t *out) const {
    for (std::uint32_t p = 0; p < pages_per_cluster_; ++p)
        std::memcpy(out + std::size_t{p} * page_, data_ + (std::uint64_t{cluster} * pages_per_cluster_ + p) * stride_, page_);
}

// The FAT entry of allocatable cluster n. The FAT's clusters are listed by the indirect FAT, whose clusters the superblock lists;
// both kinds are absolute cluster numbers in the table area before the first allocatable cluster [mymc] read_fat_cluster, read_fat; [nr].
bool Card::fat(std::uint32_t n, std::uint32_t &entry, std::string &why) const {
    const std::uint32_t per = cluster_ / 4, fat_index = n / per, slot = fat_index / per;
    const std::uint32_t indirect = indirect_[slot];
    if (indirect == 0 || indirect >= alloc_offset_) {
        why = "the superblock's indirect FAT list gives cluster " + num(indirect) + ", outside the table area (clusters 1 to " +
              num(alloc_offset_ - 1) + ")";
        return false;
    }
    const std::uint32_t table = word(indirect, fat_index % per);
    if (table == 0 || table >= alloc_offset_) {
        why = "the indirect FAT gives cluster " + num(table) + " for FAT cluster " + num(fat_index) + ", outside the table area (clusters 1 to " +
              num(alloc_offset_ - 1) + ")";
        return false;
    }
    entry = word(table, n % per);
    return true;
}

// `bytes` from the chain that starts at allocatable cluster `first`: as many clusters as the bytes need, each one in use in the FAT,
// none twice; what the last needed cluster's entry says next is not looked at [mymc] fat_chain; [nr].
bool Card::chain(std::uint32_t first, std::uint64_t bytes, const std::string &what, std::vector<std::uint8_t> &out, std::string &why) const {
    out.clear();
    const std::uint64_t need = (bytes + cluster_ - 1) / cluster_;
    if (need == 0) return true;
    if (need > alloc_end_) {
        why = what + ": " + num(bytes) + " bytes need " + num(need) + " clusters, more than the card's " + num(alloc_end_);
        return false;
    }
    out.resize(static_cast<std::size_t>(need) * cluster_);
    std::vector<bool> seen(alloc_end_);
    std::uint32_t cur = first;
    for (std::uint64_t i = 0; i < need; ++i) {
        if (cur >= alloc_end_) {
            why = what + ": its chain reaches cluster " + num(cur) + ", past the last allocatable cluster (" + num(alloc_end_ - 1) + ")";
            return false;
        }
        if (seen[cur]) {
            why = what + ": its chain comes back to cluster " + num(cur);
            return false;
        }
        seen[cur] = true;
        std::uint32_t entry = 0;
        if (!fat(cur, entry, why)) {
            why = what + ": " + why;
            return false;
        }
        if (!(entry & kInUse)) {
            why = what + ": its chain uses cluster " + num(cur) + ", which the FAT marks free";
            return false;
        }
        copy_cluster(alloc_offset_ + cur, out.data() + static_cast<std::size_t>(i) * cluster_);
        if (i + 1 == need) break;
        if (entry == kChainEnd) {
            why = what + ": " + num(bytes) + " bytes need " + num(need) + " cluster(s), its chain ends after " + num(i + 1);
            return false;
        }
        cur = entry & ~kInUse;
    }
    out.resize(static_cast<std::size_t>(bytes));
    return true;
}

// Every entry of a folder, deleted ones too. An entry, [mymc] ps2mc_dir.py _dirent_fmt ("<HHL8sLL8sL28x448s"): mode, a half word,
// length, created, first cluster, its index in the parent, modified, attributes, 28 unused bytes, the name (up to its first 0).
bool Card::entries(const Folder &folder, std::vector<Entry> &out, std::string &why) const {
    out.clear();
    if (folder.count < 2) {
        why = "folder " + folder.path + ": it says it has " + num(folder.count) + " entries; a folder has at least \".\" and \"..\"";
        return false;
    }
    if (std::uint64_t{folder.count} * kEntryBytes > std::uint64_t{alloc_end_} * cluster_) {
        why = "folder " + folder.path + ": it says it has " + num(folder.count) + " entries, more than the card can hold";
        return false;
    }
    std::vector<std::uint8_t> bytes;
    if (!chain(folder.cluster, std::uint64_t{folder.count} * kEntryBytes, "folder " + folder.path, bytes, why)) return false;
    for (std::uint32_t i = 0; i < folder.count; ++i) {
        const std::uint8_t *e = bytes.data() + std::size_t{i} * kEntryBytes;
        Entry entry;
        entry.mode = u16(e);
        entry.length = u32(e + 4);
        entry.cluster = u32(e + 16);
        const std::uint8_t *name = e + 64, *end = std::find(name, e + kEntryBytes, std::uint8_t{0});
        entry.name.assign(reinterpret_cast<const char *>(name), static_cast<std::size_t>(end - name));
        out.push_back(std::move(entry));
    }
    const auto dot = [](const Entry &e, const char *name) { return e.name == name && (e.mode & kModeExists) && e.folder(); };
    if (!dot(out[0], ".") || !dot(out[1], "..")) {
        why = "folder " + folder.path + ": its first two entries are not \".\" and \"..\" (a damaged folder)";
        out.clear();
        return false;
    }
    return true;
}

// Follows `path` from the top folder [mymc] path_search: "." stays, ".." goes up (the top folder's parent is itself), every other name
// must be an existing entry of the folder reached so far, and only the last one may be a file. `folder` is the folder the path names
// (or, for a file, the folder that holds it); `entry` the entry of the last name; `top` says the path names the top folder.
bool Card::walk(const std::string &path, Folder &folder, Entry &entry, bool &top, std::string &why) const {
    struct Step {
        Folder folder;
        Entry entry;
    };
    std::vector<Step> steps{Step{Folder{root_, word(alloc_offset_ + root_, 1), "/"}, Entry{}}};
    bool file = false;
    std::string shown;
    for (const std::string &name : split(path)) {
        if (file) {
            why = shown + " is a file, not a folder";
            return false;
        }
        if (name == ".") continue;
        if (name == "..") {
            if (steps.size() > 1) steps.pop_back();
            continue;
        }
        std::vector<Entry> list;
        if (!entries(steps.back().folder, list, why)) return false;
        const Entry *found = nullptr;
        for (std::size_t i = 2; i < list.size() && !found; ++i)
            if ((list[i].mode & kModeExists) && list[i].name == name) found = &list[i];
        if (!found) {
            why = "no " + name + " in " + steps.back().folder.path;
            return false;
        }
        shown = join(steps.back().folder.path, name);
        if (found->folder()) {
            steps.push_back(Step{Folder{found->cluster, found->length, shown}, *found});
        } else {
            file = true;
            entry = *found;
            folder = steps.back().folder;
        }
    }
    top = !file && steps.size() == 1;
    if (!file) {
        folder = steps.back().folder;
        entry = steps.back().entry;
    }
    return true;
}

bool Card::read(const std::string &path, std::vector<std::uint8_t> &out, std::string &why) const {
    out.clear();
    if (!ok()) { why = problem_; return false; }
    Folder folder;
    Entry entry;
    bool top = false;
    if (!walk(path, folder, entry, top, why)) return false;
    if (top || entry.folder()) {
        why = folder.path + " is a folder, not a file";   // for a folder, walk gives the folder itself
        return false;
    }
    return chain(entry.cluster, entry.length, "file " + join(folder.path, entry.name), out, why);
}

bool Card::list(const std::string &path, std::vector<Entry> &out, std::string &why) const {
    out.clear();
    if (!ok()) { why = problem_; return false; }
    Folder folder;
    Entry entry;
    bool top = false;
    if (!walk(path, folder, entry, top, why)) return false;
    if (!top && !entry.folder()) {
        why = join(folder.path, entry.name) + " is a file, not a folder";
        return false;
    }
    std::vector<Entry> all;
    if (!entries(folder, all, why)) return false;
    for (std::size_t i = 2; i < all.size(); ++i)
        if (all[i].mode & kModeExists) out.push_back(std::move(all[i]));
    return true;
}

bool Card::find(const std::string &path, Entry &out, std::string &why) const {
    if (!ok()) { why = problem_; return false; }
    Folder folder;
    bool top = false;
    if (!walk(path, folder, out, top, why)) return false;
    if (top) {
        why = "the top folder has no entry of its own";
        return false;
    }
    return true;
}

}
