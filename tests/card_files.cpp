// No game data: files read from crafted memory card images by the runtime's card file system reader (runtime/src/iop/mcfs.cpp). The
// cards are built here with the standard 8 MB layout that scripts/mcformat.py writes (indirect FAT in cluster 8, FAT in clusters 9 to
// 40, the first allocatable cluster 41, the top folder at allocatable cluster 0): files of many sizes, chains that run backwards,
// folders inside folders, a top folder longer than one cluster, deleted entries; both image layouts; then one kind of damage at a time.
//
//   ps2cardfilestest                              the checks below
//   ps2cardfilestest CARD list PATH               the entries of a folder: "folder <entries> <name>" or "file <bytes> <name>" per line
//   ps2cardfilestest CARD read PATH OUT           the bytes of a file into OUT
// The last two read a card file the way the runtime does, for tests that make their cards with scripts/mcformat.py.
#include "iop/mcfs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {
namespace mcfs = ps2::iop::mcfs;

int failed = 0;
void check(bool ok, const std::string &message) {
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message.c_str()); }
}
bool has(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

void put32(std::uint8_t *p, std::uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i)); }
void put16(std::uint8_t *p, std::uint16_t v) { p[0] = static_cast<std::uint8_t>(v); p[1] = static_cast<std::uint8_t>(v >> 8); }

std::vector<std::uint8_t> pattern(std::size_t size, unsigned seed) {
    std::vector<std::uint8_t> out(size);
    std::uint32_t x = seed * 2654435761u + 1;
    for (auto &b : out) { x = x * 1103515245u + 12345u; b = static_cast<std::uint8_t>(x >> 16); }
    return out;
}

// A card being made: the data bytes of every page (the spare bytes are added by image()), the FAT, and the folders, which are written
// when finish() knows their sizes. Clusters are handed out from the lowest free one.
struct Builder {
    static constexpr std::uint32_t kPage = 512, kCluster = 1024, kClusters = 8192, kOffset = 41, kEnd = 8135, kIndirect = 8, kFat = 9;
    static constexpr std::uint16_t kDot = 0x8427, kDotDot = 0xA426, kFolderMode = 0x8427, kFileMode = 0x8497;
    struct Folder {
        std::string path;
        std::vector<std::vector<std::uint8_t>> entries;   // 512 bytes each
        std::vector<std::pair<std::size_t, std::size_t>> children;   // (entry index here, folder index) of the folders in it
        std::vector<std::uint32_t> clusters;
    };
    std::vector<std::uint8_t> data = std::vector<std::uint8_t>(std::size_t{kClusters} * kCluster, 0xFF);
    std::vector<std::uint32_t> fat = std::vector<std::uint32_t>(kEnd, 0x7FFFFFFF);
    std::vector<Folder> folders{Folder{"/", {}, {}, {0}}};
    std::map<std::string, std::vector<std::uint32_t>> chains;   // path -> its clusters, in chain order

    Builder() {
        fat[0] = 0xFFFFFFFF;   // the top folder's first cluster
        folders[0].entries = {entry(kDot, 0, 0, "."), entry(kDotDot, 0, 0, "..")};
    }
    static std::vector<std::uint8_t> entry(std::uint16_t mode, std::uint32_t length, std::uint32_t cluster, const std::string &name) {
        std::vector<std::uint8_t> e(512, 0);
        put16(e.data(), mode);
        put32(e.data() + 4, length);
        put32(e.data() + 16, cluster);
        std::memcpy(e.data() + 64, name.data(), name.size());
        return e;
    }
    std::uint32_t take() {
        for (std::uint32_t c = 0; c < kEnd; ++c)
            if (!(fat[c] & 0x80000000u)) { fat[c] = 0xFFFFFFFF; return c; }
        return kEnd;
    }
    void link(const std::vector<std::uint32_t> &chain) {
        for (std::size_t i = 0; i < chain.size(); ++i) fat[chain[i]] = i + 1 < chain.size() ? (0x80000000u | chain[i + 1]) : 0xFFFFFFFFu;
    }
    std::size_t folder_of(const std::string &path) {
        for (std::size_t i = 0; i < folders.size(); ++i)
            if (folders[i].path == path) return i;
        return 0;
    }
    void folder(const std::string &parent, const std::string &name) {
        const std::size_t p = folder_of(parent), index = folders[p].entries.size();
        folders[p].entries.push_back(entry(kFolderMode, 0, 0, name));
        Folder f{parent == "/" ? "/" + name : parent + "/" + name, {entry(kDot, 0, 0, "."), entry(kDotDot, 0, 0, "..")}, {}, {}};
        folders.push_back(std::move(f));
        folders[p].children.push_back({index, folders.size() - 1});
    }
    // a file's clusters are taken now; `backwards` links them from the highest to the lowest
    void file(const std::string &parent, const std::string &name, const std::vector<std::uint8_t> &bytes, bool backwards = false) {
        std::vector<std::uint32_t> chain;
        for (std::size_t i = 0; i < (bytes.size() + kCluster - 1) / kCluster; ++i) chain.push_back(take());
        if (backwards) std::reverse(chain.begin(), chain.end());
        link(chain);
        for (std::size_t i = 0; i < chain.size(); ++i) {
            const std::size_t n = std::min<std::size_t>(kCluster, bytes.size() - i * kCluster);
            std::memcpy(data.data() + std::size_t{kOffset + chain[i]} * kCluster, bytes.data() + i * kCluster, n);
        }
        const std::size_t p = folder_of(parent);
        folders[p].entries.push_back(entry(kFileMode, static_cast<std::uint32_t>(bytes.size()), chain.empty() ? 0xFFFFFFFFu : chain[0], name));
        chains[(parent == "/" ? "/" : parent + "/") + name] = chain;
    }
    void deleted(const std::string &parent, const std::string &name) {
        folders[folder_of(parent)].entries.push_back(entry(kFileMode & ~0x8000, 5, 0, name));
    }
    void finish() {
        for (Folder &f : folders) {   // clusters for every folder; the top folder keeps cluster 0 and gets more after it
            const std::size_t need = (f.entries.size() * 512 + kCluster - 1) / kCluster;
            while (f.clusters.size() < need) f.clusters.push_back(take());
            link(f.clusters);
            chains[f.path] = f.clusters;
        }
        // a folder's entry count goes into its entry in the parent; only the top folder's "." holds its own (as consoles write it)
        put32(folders[0].entries[0].data() + 4, static_cast<std::uint32_t>(folders[0].entries.size()));
        for (Folder &f : folders)
            for (const auto &[index, child] : f.children) {
                put32(f.entries[index].data() + 4, static_cast<std::uint32_t>(folders[child].entries.size()));
                put32(f.entries[index].data() + 16, folders[child].clusters[0]);
            }
        for (const Folder &f : folders)
            for (std::size_t i = 0; i < f.entries.size(); ++i)
                std::memcpy(data.data() + std::size_t{kOffset + f.clusters[i / 2]} * kCluster + (i % 2) * 512, f.entries[i].data(), 512);
        for (std::uint32_t n = 0; n < 32; ++n) put32(data.data() + kIndirect * kCluster + 4 * n, kFat + n);
        for (std::uint32_t n = 32; n < 256; ++n) put32(data.data() + kIndirect * kCluster + 4 * n, 0xFFFFFFFF);
        for (std::uint32_t n = 0; n < 32 * 256; ++n) set_fat(n, n < kEnd ? fat[n] : 0xFFFFFFFF);
        std::uint8_t *sb = data.data();
        std::memset(sb, 0, 512);
        std::memcpy(sb, "Sony PS2 Memory Card Format 1.2.0.0", 35);
        put16(sb + 40, kPage);
        put16(sb + 42, 2);
        put16(sb + 44, 16);
        put16(sb + 46, 0xFF00);
        put32(sb + 48, kClusters);
        put32(sb + 52, kOffset);
        put32(sb + 56, kEnd);
        put32(sb + 60, 0);
        put32(sb + 64, 1023);
        put32(sb + 68, 1022);
        put32(sb + 80, kIndirect);
        for (int i = 0; i < 32; ++i) put32(sb + 208 + 4 * i, 0xFFFFFFFF);
        sb[336] = 2;
        sb[337] = 0x2B;
    }
    void set_fat(std::uint32_t n, std::uint32_t value) { put32(data.data() + std::size_t{kFat + n / 256} * kCluster + 4 * (n % 256), value); }
    std::uint8_t *at_cluster(std::uint32_t allocatable) { return data.data() + std::size_t{kOffset + allocatable} * kCluster; }
    // the card as a file holds it: with the 16 spare bytes after each page (filled with a pattern the reader must skip), or without
    std::vector<std::uint8_t> image(bool spare) const {
        if (!spare) return data;
        std::vector<std::uint8_t> out;
        out.reserve(std::size_t{kClusters} * 2 * 528);
        for (std::size_t page = 0; page < std::size_t{kClusters} * 2; ++page) {
            out.insert(out.end(), data.begin() + page * kPage, data.begin() + (page + 1) * kPage);
            for (int i = 0; i < 16; ++i) out.push_back(static_cast<std::uint8_t>(0xA5 ^ i ^ page));
        }
        return out;
    }
};

const std::vector<std::size_t> kSizes = {0, 1, 511, 1023, 1024, 1025, 3000, 70000};

// The card most checks use: files of every size in kSizes in the top folder (F0 ... F7; F6 runs backwards), a folder DIR with a
// folder SUB and files in both, deleted entries, a name used by a deleted entry and an existing one, a file in lower case.
Builder good_card() {
    Builder b;
    for (std::size_t i = 0; i < kSizes.size(); ++i) b.file("/", "F" + std::to_string(i), pattern(kSizes[i], static_cast<unsigned>(i)), i == 6);
    b.folder("/", "DIR");
    b.file("/DIR", "A", pattern(2500, 100));
    b.folder("/DIR", "SUB");
    b.file("/DIR/SUB", "DEEP", pattern(4096, 101), true);
    b.deleted("/", "GONE");
    b.deleted("/", "TWIN");
    b.file("/", "TWIN", pattern(1500, 102));
    b.file("/", "lower", pattern(10, 103));
    b.finish();
    return b;
}

std::string read_error(const std::vector<std::uint8_t> &image, const std::string &path) {
    const mcfs::Card card(image.data(), image.size());
    std::vector<std::uint8_t> out;
    std::string why;
    if (!card.ok()) return card.problem();
    return card.read(path, out, why) ? std::string() : why;
}

void good_cards() {
    Builder b = good_card();
    for (const bool spare : {true, false}) {
        const std::vector<std::uint8_t> image = b.image(spare);
        const mcfs::Card card(image.data(), image.size());
        const std::string layout = spare ? " (528-byte pages)" : " (512-byte pages)";
        check(card.ok(), "the card is read" + layout + ": " + card.problem());
        if (!card.ok()) continue;
        check(card.spare() == spare && card.cluster_bytes() == 1024, "the layout and the cluster size" + layout);
        std::vector<std::uint8_t> out;
        std::string why;
        for (std::size_t i = 0; i < kSizes.size(); ++i) {
            const bool read = card.read("F" + std::to_string(i), out, why);
            check(read && out == pattern(kSizes[i], static_cast<unsigned>(i)),
                  "F" + std::to_string(i) + " (" + std::to_string(kSizes[i]) + " bytes) reads back" + layout + (read ? "" : ": " + why));
        }
        check(card.read("/DIR/SUB/DEEP", out, why) && out == pattern(4096, 101), "a file two folders down, chain backwards" + layout);
        check(card.read("DIR/A", out, why) && out == pattern(2500, 100), "a path without the leading /" + layout);
        check(card.read("//DIR/./SUB//DEEP", out, why) && out == pattern(4096, 101), "empty names and . are skipped" + layout);
        check(card.read("DIR/SUB/../A", out, why) && out == pattern(2500, 100), ".. goes up a folder" + layout);
        check(card.read("/../../DIR/A", out, why) && out == pattern(2500, 100), ".. at the top stays at the top" + layout);
        check(card.read("TWIN", out, why) && out == pattern(1500, 102), "a deleted entry of the same name is passed over" + layout);
        check(card.read("lower", out, why) && out == pattern(10, 103), "a lower-case name" + layout);
    }
    const std::vector<std::uint8_t> image = b.image(true);
    const mcfs::Card card(image.data(), image.size());
    std::vector<mcfs::Entry> list;
    std::string why;
    check(card.list("/", list, why) && list.size() == kSizes.size() + 3, "the top folder lists its existing entries");
    if (list.size() == kSizes.size() + 3) {
        check(list[0].name == "F0" && list[0].length == 0 && !list[0].folder(), "the first entry, an empty file");
        check(list[kSizes.size()].name == "DIR" && list[kSizes.size()].folder() && list[kSizes.size()].length == 4, "DIR, with its entry count");
        check(list[kSizes.size() + 1].name == "TWIN" && list[kSizes.size() + 2].name == "lower", "deleted entries are left out, the order kept");
    }
    check(b.chains["/"].size() == 8 && b.chains["/"][0] == 0 && b.chains["/"][1] != 1, "(the top folder's 15 entries take 8 clusters, not in a row)");
    check(card.list("DIR/", list, why) && list.size() == 2 && list[0].name == "A" && list[1].name == "SUB", "a folder lists its entries");
    check(card.list("/DIR/SUB/..", list, why) && list.size() == 2, "a folder named through ..");
    mcfs::Entry e;
    check(card.find("DIR/SUB", e, why) && e.folder() && e.length == 3 && e.cluster == b.chains["/DIR/SUB"][0], "find gives a folder's entry");
    check(card.find("DIR/SUB/DEEP", e, why) && !e.folder() && e.length == 4096 && e.cluster == b.chains["/DIR/SUB/DEEP"][0],
          "find gives a file's entry");
    // the misses, in words
    std::vector<std::uint8_t> out;
    check(!card.read("NOPE", out, why) && why == "no NOPE in /", "a missing file: " + why);
    check(!card.read("dir/A", out, why) && why == "no dir in /", "names compare exactly: " + why);
    check(!card.read("GONE", out, why) && why == "no GONE in /", "a deleted file is not there: " + why);
    check(!card.read("DIR/SUB/NOPE", out, why) && why == "no NOPE in /DIR/SUB", "a miss two folders down: " + why);
    check(!card.read("DIR", out, why) && why == "/DIR is a folder, not a file", "a folder is not read as a file: " + why);
    check(!card.read("/", out, why) && why == "/ is a folder, not a file", "the top folder is not a file: " + why);
    check(!card.read("DIR/A/X", out, why) && why == "/DIR/A is a file, not a folder", "a name after a file: " + why);
    check(!card.list("DIR/A", list, why) && why == "/DIR/A is a file, not a folder", "a file is not listed: " + why);
    check(!card.find("/", e, why) && has(why, "top folder"), "the top folder has no entry: " + why);
}

void empty_card() {
    Builder b;
    b.finish();
    const std::vector<std::uint8_t> image = b.image(true);
    const mcfs::Card card(image.data(), image.size());
    std::vector<mcfs::Entry> list;
    std::vector<std::uint8_t> out;
    std::string why;
    check(card.ok() && card.list("", list, why) && list.empty(), "a formatted, empty card has an empty top folder");
    check(!card.read("X", out, why) && why == "no X in /", "nothing to read on it");
}

// One kind of damage at a time, on the good card: the file it hits is refused with words that say what is wrong. Damage to one file or
// folder leaves the others readable (F1 is checked); damage the whole card shares (`card`) makes the card refused at once.
void damaged_cards() {
    const auto spoiled = [](const std::function<void(Builder &)> &spoil) {
        Builder b = good_card();
        spoil(b);
        return b.image(true);
    };
    const auto hit = [&](const std::string &what, const std::function<void(Builder &)> &spoil, const std::string &path, const std::string &words) {
        const std::vector<std::uint8_t> image = spoiled(spoil);
        const std::string error = read_error(image, path);
        check(has(error, words), what + ": got \"" + error + "\"");
        check(read_error(image, "F1").empty(), what + ": another file still reads");
    };
    const auto card = [&](const std::string &what, const std::function<void(Builder &)> &spoil, const std::string &words) {
        const std::vector<std::uint8_t> image = spoiled(spoil);
        const mcfs::Card c(image.data(), image.size());
        check(!c.ok() && has(c.problem(), words) && read_error(image, "F1") == c.problem(), what + ": got \"" + c.problem() + "\"");
    };
    hit("a free cluster in a chain", [](Builder &b) { b.set_fat(b.chains["/F7"][1], 0x7FFFFFFF); }, "F7",
        "file /F7: its chain uses cluster " + std::to_string(good_card().chains["/F7"][1]) + ", which the FAT marks free");
    hit("a chain that loops", [](Builder &b) { b.set_fat(b.chains["/F7"][2], 0x80000000u | b.chains["/F7"][0]); }, "F7",
        "its chain comes back to cluster");
    hit("a chain that leaves the card", [](Builder &b) { b.set_fat(b.chains["/F7"][0], 0x80000000u | 9000); }, "F7",
        "file /F7: its chain reaches cluster 9000, past the last allocatable cluster (8134)");
    hit("a chain cut short", [](Builder &b) { b.set_fat(b.chains["/F6"][0], 0xFFFFFFFF); }, "F6",
        "file /F6: 3000 bytes need 3 cluster(s), its chain ends after 1");
    // the top folder's entries: "." and ".." in its first cluster, then two in each cluster (F2 is entry 4: cluster 2, the first half)
    hit("a length longer than the card", [](Builder &b) { put32(b.at_cluster(b.chains["/"][2]) + 4, 0xFFFFFFFF); }, "F2",
        "file /F2: 4294967295 bytes need 4194304 clusters, more than the card's 8135");
    hit("a folder with a spoiled \"..\"", [](Builder &b) { b.at_cluster(b.chains["/DIR"][0])[512 + 64] = 'X'; }, "DIR/A",
        "folder /DIR: its first two entries are not \".\" and \"..\"");
    // DIR's entries A and SUB fill its second cluster: SUB's entry is its second half
    hit("a folder entry count beyond the card", [](Builder &b) { put32(b.at_cluster(b.chains["/DIR"][1]) + 512 + 4, 100000); }, "DIR/SUB/DEEP",
        "folder /DIR/SUB: it says it has 100000 entries, more than the card can hold");
    // damage the whole card shares: the card is refused at once
    card("the top folder's count", [](Builder &b) { put32(b.at_cluster(0) + 4, 1); }, "folder /: it says it has 1 entries");
    card("an indirect FAT slot of 0", [](Builder &b) { put32(b.data.data() + 80, 0); }, "indirect FAT list gives cluster 0, outside the table area");
    card("a FAT cluster outside the table area", [](Builder &b) { put32(b.data.data() + 8 * 1024, 5000); },
         "the indirect FAT gives cluster 5000 for FAT cluster 0, outside the table area (clusters 1 to 40)");
    card("no magic", [](Builder &b) { b.data[3] = 'x'; }, "not a formatted card");
    card("pages of 1024 bytes", [](Builder &b) { put16(b.data.data() + 40, 1024); }, "pages of 1024 bytes");
    card("no allocatable area", [](Builder &b) { put32(b.data.data() + 52, 0); }, "areas do not fit the card (first allocatable cluster 0");
    card("the top folder past the end", [](Builder &b) { put32(b.data.data() + 60, 9000); }, "top folder starts at allocatable cluster 9000");
    // images of the wrong size
    {
        std::vector<std::uint8_t> image = good_card().image(true);
        image.resize(image.size() - 528);
        check(has(read_error(image, "F1"),
                  "the image holds 8650224 bytes, but its superblock's 16384 pages take 8650752 with their spare bytes or 8388608 without"),
              "an image one page short: " + read_error(image, "F1"));
        const std::uint8_t tiny[10] = {};
        check(has(mcfs::Card(tiny, sizeof tiny).problem(), "too short"), "a ten-byte image");
        check(has(mcfs::Card(nullptr, 0).problem(), "too short"), "no image at all");
        std::vector<std::uint8_t> blank(8650752, 0xFF);
        check(has(mcfs::Card(blank.data(), blank.size()).problem(), "not a formatted card"), "an erased card");
    }
}

int command_line(int argc, char **argv) {
    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!in.good() && !in.eof()) { std::fprintf(stderr, "error: cannot read %s\n", argv[1]); return 2; }
    const mcfs::Card card(image.data(), image.size());
    std::string why;
    const std::string what = argv[2];
    if (what == "list" && argc == 4) {
        std::vector<mcfs::Entry> list;
        if (!card.list(argv[3], list, why)) { std::fprintf(stderr, "error: %s\n", why.c_str()); return 1; }
        for (const mcfs::Entry &e : list) std::printf("%s %u %s\n", e.folder() ? "folder" : "file", e.length, e.name.c_str());
        return 0;
    }
    if (what == "read" && argc == 5) {
        std::vector<std::uint8_t> out;
        if (!card.read(argv[3], out, why)) { std::fprintf(stderr, "error: %s\n", why.c_str()); return 1; }
        std::ofstream file(argv[4], std::ios::binary);
        file.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
        return file.good() ? 0 : 2;
    }
    std::fprintf(stderr, "usage: ps2cardfilestest [CARD list PATH | CARD read PATH OUT]\n");
    return 2;
}

}

int main(int argc, char **argv) {
    if (argc > 1) return command_line(argc, argv);
    good_cards();
    empty_card();
    damaged_cards();
    if (failed) return 1;
    std::puts("card files: all checks passed");
    return 0;
}
