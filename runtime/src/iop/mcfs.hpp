#pragma once
// Files on a PS2 memory card image, read the way the card's own file system lays them out: the superblock, the allocation table
// (FAT) reached through the indirect FAT, folders of 512-byte entries and the cluster chains of files. Read only. The runtime uses it
// where it has to read a card itself rather than leave that to a game's card driver: a program or an IOP image that starts from a card.
// The rules are the ones scripts/mcformat.py checks a card by; where each comes from is in mcfs.cpp.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::iop::mcfs {

// The mode bits of a folder entry that matter here ([mymc] ps2mc_dir.py DF_FILE, DF_DIR, DF_EXISTS).
constexpr std::uint16_t kModeFile = 0x0010, kModeFolder = 0x0020, kModeExists = 0x8000;

struct Entry {
    std::string name;
    std::uint16_t mode = 0;
    std::uint32_t length = 0;   // a file's bytes; a folder's entries, "." and ".." included
    std::uint32_t cluster = 0;  // the first cluster, counted from the card's first allocatable cluster
    bool folder() const { return (mode & kModeFolder) != 0; }
};

// A card image as a ".ps2" file holds it: pages of 512 data bytes each followed by its 16 spare bytes (ECC), or the data bytes alone
// (a raw dump without the spare area); the superblock's geometry and the image's size tell which. The bytes are not copied: they must
// stay in place, unchanged, while the Card is used. The spare bytes are not looked at (the card loader checks the ECC of every page).
class Card {
public:
    Card(const std::uint8_t *data, std::size_t size);

    bool ok() const { return problem_.empty(); }
    // why the image cannot be read as a card, in words; empty when it can
    const std::string &problem() const { return problem_; }
    bool spare() const { return stride_ != page_; }          // pages carry their spare bytes (the .ps2 layout)
    std::uint32_t cluster_bytes() const { return cluster_; }

    // The bytes of the file at `path`, or false with `why` in words. Paths use '/' between names, as on the console ("BOOT/PROG",
    // "/BOOT/PROG"); empty names and "." are skipped, ".." goes up a folder. Names compare exactly: a card's names are case-sensitive.
    bool read(const std::string &path, std::vector<std::uint8_t> &out, std::string &why) const;
    // The existing entries of the folder at `path` ("" or "/" is the top folder), in their order on the card, without "." and "..".
    bool list(const std::string &path, std::vector<Entry> &out, std::string &why) const;
    // The entry of the file or folder at `path` (not the top folder), or false with `why`.
    bool find(const std::string &path, Entry &out, std::string &why) const;

private:
    struct Folder {
        std::uint32_t cluster = 0, count = 0;
        std::string path;   // as shown in messages: "/" or "/A/B"
    };
    const std::uint8_t *data_ = nullptr;
    std::string problem_;
    std::uint32_t page_ = 0, stride_ = 0, pages_per_cluster_ = 0, cluster_ = 0, clusters_ = 0;
    std::uint32_t alloc_offset_ = 0, alloc_end_ = 0, root_ = 0;
    std::uint32_t indirect_[32] = {};

    std::uint32_t word(std::uint32_t cluster, std::uint32_t index) const;               // a 32-bit word of an absolute cluster
    void copy_cluster(std::uint32_t cluster, std::uint8_t *out) const;                  // the data bytes of an absolute cluster
    bool fat(std::uint32_t n, std::uint32_t &entry, std::string &why) const;            // the FAT entry of allocatable cluster n
    bool chain(std::uint32_t first, std::uint64_t bytes, const std::string &what, std::vector<std::uint8_t> &out, std::string &why) const;
    bool entries(const Folder &folder, std::vector<Entry> &out, std::string &why) const;  // every entry, "." and ".." included
    bool walk(const std::string &path, Folder &folder, Entry &entry, bool &top, std::string &why) const;
};

}
