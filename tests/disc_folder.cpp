// No game data: a game lists a folder of the disc (dopen, dread, dclose), from the EE through FILEIO in both packet layouts and from an IOP
// module through ioman. All of these answered -1 before. The disc is made up in memory: two layers, a root directory of two sectors, a
// folder with a folder in it, an empty folder and a folder that only the root's second sector names.
// What a listing must hold follows cdvdman in ps2sdk (AFL-2.0): "." and ".." first, then the names as they stand on the disc, in its order,
// from the folder's first sector only.
// Build: ninja ps2discfoldertest, run build/.../ps2discfoldertest (prints "disc folders: 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/sif.hpp"
#include "ps2/disc.hpp"
#include "ps2/memory.hpp"
#include "ps2/state.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace sif = ps2::sif;
namespace disc = ps2::disc;

int failed = 0;
void check(bool ok, const std::string &message) {
    if (!ok) { ++failed; std::printf("FAIL: %s\n", message.c_str()); }
}

// ---- the disc ----
constexpr std::uint32_t kSector = 2048, kLayer1 = 60;
constexpr std::uint32_t kRoot = 20, kData = 24, kEmpty = 25, kLate = 26, kDeep = 27, kMany = 28, kImages = 29;
std::vector<std::uint8_t> g_img;
void put(std::size_t at, std::uint32_t v) { std::memcpy(g_img.data() + at, &v, 4); }
std::size_t record(std::size_t at, std::uint32_t lba, std::uint32_t size, bool dir, const std::string &name) {
    const std::size_t length = (33 + name.size() + 1) & ~std::size_t{1};
    static const std::uint8_t date[7] = {105, 11, 24, 13, 45, 59, 36};  // 2005-11-24 13:45:59, time zone 36
    g_img[at] = static_cast<std::uint8_t>(length);
    put(at + 2, lba);
    put(at + 10, size);
    std::memcpy(g_img.data() + at + 18, date, 7);
    g_img[at + 25] = dir ? 2 : 0;
    g_img[at + 32] = static_cast<std::uint8_t>(name.size());
    std::memcpy(g_img.data() + at + 33, name.data(), name.size());
    return at + length;
}
std::size_t folder(std::uint32_t base, std::uint32_t lba, std::uint32_t size, std::uint32_t parent) {
    std::size_t at = std::size_t{base + lba} * kSector;
    at = record(at, lba, size, true, std::string(1, '\0'));
    return record(at, parent, kSector, true, std::string(1, '\1'));
}
void volume(std::uint32_t base, std::uint32_t root_size) {
    const std::size_t pvd = std::size_t{base + 16} * kSector;
    std::memcpy(g_img.data() + pvd, "\x01" "CD001\x01", 7);
    put(pvd + 80, kLayer1);
    put(pvd + 156 + 2, kRoot);
    put(pvd + 156 + 10, root_size);
}
int g_first_sector = 0;  // files the root's first sector holds
void open_disc() {
    g_img.assign(100 * kSector, 0);
    volume(0, 2 * kSector);
    std::size_t at = folder(0, kRoot, 2 * kSector, kRoot);
    at = record(at, 30, 1234, false, "SYSTEM.CNF;1");
    at = record(at, kData, kSector, true, "DATA");
    at = record(at, kEmpty, kSector, true, "EMPTY");
    at = record(at, kMany, kSector, true, "MANY");
    for (; at + 48 <= std::size_t{kRoot + 1} * kSector; ++g_first_sector) {
        char name[16];
        std::snprintf(name, sizeof name, "FILE%04d.BIN;1", g_first_sector);
        at = record(at, 30, 1, false, name);
    }
    at = record(std::size_t{kRoot + 1} * kSector, 30, 7, false, "SECOND.BIN;1");
    at = record(at, kLate, kSector, true, "LATE");
    record(at, kImages, kSector, true, "IMAGES");
    // Made-up IOP images: a FILEIO in the list of modules and the two version texts are all the runtime reads.
    at = folder(0, kImages, kSector, kRoot);
    std::uint32_t lba = 40;
    for (const std::string version : {"2000", "2240", "3100"}) {
        at = record(at, lba, 128, false, "IOPRP" + version.substr(0, 3) + ".IMG;1");
        std::uint8_t *const image = g_img.data() + std::size_t{lba++} * kSector;
        std::memcpy(image, "FILEIO", 6);
        std::memcpy(image + 32, ("PsIIfileio  " + version).data(), 16);
        std::memcpy(image + 64, ("PsIIloadfile" + version).data(), 16);
    }

    at = folder(0, kData, kSector, kRoot);
    at = record(at, 31, 0x12345, false, "Z.BIN;1");
    at = record(at, kDeep, kSector, true, "DEEP");
    record(at, 32, 0, false, "A.BIN;1");
    folder(0, kEmpty, kSector, kRoot);
    record(folder(0, kLate, kSector, kRoot), 30, 9, false, "L.BIN;1");
    record(folder(0, kDeep, kSector, kData), 30, 5, false, "D.BIN;1");
    at = folder(0, kMany, kSector, kRoot);  // as many short names as fit
    for (int i = 0; at + 36 <= std::size_t{kMany + 1} * kSector && i < 80; ++i) at = record(at, 30, 1, false, std::string(1, 'A') + static_cast<char>('0' + i % 10));

    volume(kLayer1, kSector);
    at = folder(kLayer1, kRoot, kSector, kRoot);
    record(at, 30, 77, false, "UPPER.BIN;1");
    disc::open("folders.iso", g_img.size(), [](std::uint64_t offset, void *out, std::size_t bytes) -> std::size_t {
        if (offset >= g_img.size()) return 0;
        const std::size_t n = std::min<std::size_t>(bytes, g_img.size() - offset);
        std::memcpy(out, g_img.data() + offset, n);
        return n;
    });
}

// ---- the three callers, each with dopen, dread and dclose ----
constexpr std::uint32_t kXor = 0xACACACACu, kFileio = 0x80000001u, kSentinel = 0xFEEDFEEDu;
constexpr std::uint32_t kArgs = 0x1E00200, kRecv = 0x1E00700, kList = 0x1E00000, kPacket = 0x1E00100, kResult = 0x1E00800, kDest = 0x1E01000;
constexpr std::uint32_t kIopText = 0x1F0000, kIopDest = 0x1F1000;

struct Packet {
    std::vector<std::uint8_t> bytes;
    explicit Packet(std::size_t size) : bytes(size, 0) {}
    Packet &u32(std::size_t at, std::uint32_t v) { std::memcpy(bytes.data() + at, &v, 4); return *this; }
    Packet &text(std::size_t at, const std::string &s) { std::memcpy(bytes.data() + at, s.c_str(), s.size()); return *this; }
};
std::int32_t ee_call(std::uint32_t method, const Packet &p) {
    std::memset(ps2::g_ram + kArgs, 0, 0x400);
    std::memcpy(ps2::g_ram + kArgs, p.bytes.data(), p.bytes.size());
    ps2::st32(kRecv, kSentinel);
    const std::uint32_t size = static_cast<std::uint32_t>(p.bytes.size());
    const std::uint32_t packet[14] = {56, 0, 0x8000000Au, 0, 0, 0, 0, 0, method, size, kRecv, 4, 0, kFileio ^ kXor};
    std::memcpy(ps2::g_ram + kPacket, packet, sizeof packet);
    const std::uint32_t list[8] = {kArgs, 0xDEADBEF0u, size, 0, kPacket, 0x0001E000u, sizeof packet, 0};
    std::memcpy(ps2::g_ram + kList, list, sizeof list);
    sif::set_dma(kList, 2);
    iop::run(4096);
    return static_cast<std::int32_t>(ps2::ld32(kRecv));
}

struct Entry {
    std::int32_t result = 0;
    std::uint32_t mode = 0, size = 0;
    std::uint8_t times[24] = {};
    std::string name;
    bool operator==(const Entry &) const = default;
};
struct Stat {
    const char *path;
    std::uint32_t mode, size;
};
struct Caller {
    std::string name;
    std::uint32_t folder_mode = 0x27, file_mode = 0x17;
    virtual std::int32_t dopen(const std::string &path) = 0;
    virtual Entry dread(std::int32_t fd) = 0;
    virtual std::int32_t dclose(std::int32_t fd) = 0;
    virtual std::pair<std::uint32_t, std::uint32_t> stat(const std::string &path) = 0;  // mode and size, 0 and 0 when it fails
    explicit Caller(std::string n) : name(std::move(n)) {}
    virtual ~Caller() = default;
};
Entry entry_at(const std::uint8_t *p, std::uint32_t name, std::int32_t result) {
    Entry e;
    e.result = result;
    std::memcpy(&e.mode, p, 4);
    std::memcpy(&e.size, p + 8, 4);
    std::memcpy(e.times, p + 12, 24);
    e.name = reinterpret_cast<const char *>(p + name);
    return e;
}

// ps2sdk's EE library (fileio.c): the name at +0 in 256 bytes; the handle; the handle and the buffer. The entry is 300 bytes.
struct Old : Caller {
    Old() : Caller("old layout") {}
    std::int32_t dopen(const std::string &path) override { return ee_call(9, Packet(256).text(0, path)); }
    Entry dread(std::int32_t fd) override {
        std::memset(ps2::g_ram + kDest, 0xEE, 512);
        const std::int32_t r = ee_call(11, Packet(16).u32(0, static_cast<std::uint32_t>(fd)).u32(4, kDest));
        check(ps2::g_ram[kDest + 300] == 0xEE, "old layout: dread writes at most 300 bytes");
        if (r < 0) check(ps2::g_ram[kDest] == 0xEE, "old layout: a dread that fails writes nothing");
        return entry_at(ps2::g_ram + kDest, 40, r);
    }
    std::pair<std::uint32_t, std::uint32_t> stat(const std::string &path) override {
        if (ee_call(12, Packet(260).u32(0, kDest).text(4, path)) != 0) return {0, 0};
        return {ps2::ld32(kDest), ps2::ld32(kDest + 8)};
    }
    std::int32_t dclose(std::int32_t fd) override { return ee_call(10, Packet(4).u32(0, static_cast<std::uint32_t>(fd))); }
};

// The library of FILEIO 2.x: three words in front, the answer behind a header of 16 bytes in the buffer of call 255. For a dread the
// library then copies 324 bytes from +24 of that buffer to the address at +20; that copy is done here.
struct New : Caller {
    New(const std::string &version, std::uint32_t folder, std::uint32_t file) : Caller("newer layout, " + version) {
        folder_mode = folder;
        file_mode = file;
    }
    std::int32_t call(std::uint32_t method, Packet p) {
        std::memset(ps2::g_ram + kResult, 0xEE, 0x440);
        p.u32(0, 0x41).u32(4, kDest + 0x800).u32(8, 4);
        ee_call(method, p);
        check(ps2::ld32(kResult) == 0x41 && ps2::ld32(kResult + 4) == method && ps2::ld32(kResult + 8) == kDest + 0x800 && ps2::ld32(kResult + 12) == 4,
              "newer layout: the answer's header names the call");
        return static_cast<std::int32_t>(ps2::ld32(kResult + 16));
    }
    std::int32_t dopen(const std::string &path) override { return call(9, Packet(path.size() + 13).text(12, path)); }
    Entry dread(std::int32_t fd) override {
        const std::int32_t r = call(11, Packet(32).u32(12, static_cast<std::uint32_t>(fd)).u32(16, kDest));
        check(ps2::ld32(kResult + 20) == kDest, "newer layout: dread's answer carries the game's buffer address");
        return entry_at(ps2::g_ram + kResult + 24, 64, r);
    }
    std::pair<std::uint32_t, std::uint32_t> stat(const std::string &path) override {
        if (call(12, Packet(path.size() + 17).u32(12, kDest).text(16, path)) != 0) return {0, 0};
        return {ps2::ld32(kResult + 24), ps2::ld32(kResult + 32)};
    }
    std::int32_t dclose(std::int32_t fd) override { return call(10, Packet(20).u32(12, static_cast<std::uint32_t>(fd))); }
};

struct Iop : Caller {
    Iop() : Caller("ioman") {}
    static std::int32_t call(std::uint32_t index, std::uint32_t a, std::uint32_t b) {
        iop::Cpu c{};
        c.r[4] = a;
        c.r[5] = b;
        c.r[29] = 0x1F8000;
        check(iop::kernel::call_library(c, "ioman", index), "ioman has the call");
        return static_cast<std::int32_t>(c.r[2]);
    }
    std::int32_t dopen(const std::string &path) override {
        std::memcpy(iop::ram_write(kIopText, 256), path.c_str(), path.size() + 1);
        return call(13, kIopText, 0);
    }
    Entry dread(std::int32_t fd) override {
        std::uint8_t *const p = iop::ram_write(kIopDest, 512);
        std::memset(p, 0xEE, 512);
        const std::int32_t r = call(15, static_cast<std::uint32_t>(fd), kIopDest);
        check(p[300] == 0xEE, "ioman: dread writes at most 300 bytes");
        return entry_at(p, 40, r);
    }
    std::pair<std::uint32_t, std::uint32_t> stat(const std::string &path) override {
        std::memcpy(iop::ram_write(kIopText, 256), path.c_str(), path.size() + 1);
        if (call(16, kIopText, kIopDest) != 0) return {0, 0};
        return {iop::ram32(kIopDest), iop::ram32(kIopDest + 8)};
    }
    std::int32_t dclose(std::int32_t fd) override { return call(14, static_cast<std::uint32_t>(fd), 0); }
};

std::vector<Entry> list(Caller &c, const std::string &path) {
    std::vector<Entry> all;
    const std::int32_t fd = c.dopen(path);
    if (fd < 0) return all;
    for (Entry e; all.size() < 200 && (e = c.dread(fd)).result > 0;) all.push_back(e);
    c.dclose(fd);
    return all;
}
std::string names(const std::vector<Entry> &all) {
    std::string s;
    for (const Entry &e : all) s += (s.empty() ? "" : " ") + e.name;
    return s;
}

void run(Caller &c) {
    const auto ok = [&c](bool good, const std::string &what) { check(good, c.name + ": " + what); };

    // The entries themselves.
    std::int32_t fd = c.dopen("cdrom0:\\DATA");
    ok(fd >= 3, "dopen gives a handle");
    Entry e = c.dread(fd);
    ok(e.result == 1 && e.name == "." && e.mode == c.folder_mode && e.size == kSector, "the first entry is the folder itself");
    e = c.dread(fd);
    ok(e.result == 2 && e.name == ".." && e.mode == c.folder_mode, "the second is its parent");
    e = c.dread(fd);
    ok(e.result == 7 && e.name == "Z.BIN;1" && e.mode == c.file_mode && e.size == 0x12345, "a file has its ;1, its size and a file's mode; the result is the name's length");
    static const std::uint8_t time[8] = {0, 59, 45, 13, 24, 11, 2005 & 0xFF, 2005 >> 8};
    ok(!std::memcmp(e.times, time, 8) && !std::memcmp(e.times + 8, time, 8) && !std::memcmp(e.times + 16, time, 8), "the record's date is in all three times");
    // A state saved in the middle of a listing goes on with the same entry, with a file open beside it.
    ps2::state::Writer out;
    iop::state(out);
    const Entry next = c.dread(fd);
    ok(next.name == "DEEP" && next.mode == c.folder_mode, "a folder in the folder has no ;1");
    c.dread(fd);
    c.dclose(fd);
    ps2::state::Reader in(out.out.data(), out.out.size());
    iop::state(in);
    ok(c.dread(fd) == next, "a loaded state goes on where the listing was");
    e = c.dread(fd);
    ok(e.result == 7 && e.name == "A.BIN;1" && e.size == 0, "the disc's order stays, an empty file is listed");
    for (int i = 0; i < 2; ++i) {
        e = c.dread(fd);
        ok(e.result == 0 && e.name.empty() && e.size == 0 && e.mode == c.file_mode, "0 and an empty name behind the last entry");
    }
    ok(c.dclose(fd) == 0, "dclose");
    ok(c.dclose(fd) == -9, "a second dclose is refused");
    ok(c.dread(fd).result == -9, "dread on a closed handle is refused");

    // Which names are taken.
    const std::string root = names(list(c, "cdrom0:\\"));
    ok(root.starts_with(". .. SYSTEM.CNF;1 DATA EMPTY MANY FILE0000.BIN;1 "), "the root");
    ok(static_cast<int>(list(c, "cdrom0:\\").size()) == 6 + g_first_sector && root.find("SECOND") == std::string::npos,
       "only the root's first sector is listed, as on the console");
    for (const char *same : {"cdrom0:", "cdrom0:.", "cdrom0:\\.", "cdrom:\\"}) ok(names(list(c, same)) == root && !root.empty(), std::string(same) + " is the root");
    ok(names(list(c, "cdrom0:\\DATA\\.")) == ". .. Z.BIN;1 DEEP A.BIN;1", "\\DATA\\.");
    ok(names(list(c, "cdrom0:\\DATA\\DEEP")) == ". .. D.BIN;1", "a folder in a folder");
    ok(names(list(c, "cdrom0:\\EMPTY")) == ". ..", "an empty folder");
    ok(names(list(c, "cdrom0:\\LATE")) == ". .. L.BIN;1", "a folder named in the root's second sector");
    ok(list(c, "cdrom0:\\MANY").size() == 57, "a folder whose sector is full to the end");
    ok(names(list(c, "cdrom1:\\")) == ". .. UPPER.BIN;1", "cdrom1: is the second layer");
    for (const char *missing : {"cdrom0:\\NOSUCH", "cdrom0:\\SYSTEM.CNF;1", "cdrom0:\\SYSTEM.CNF", "cdrom0:\\DATA;1", "cdrom0:\\DATA\\", "cdrom0:DATA", "cdrom0:/DATA",
                                "cdrom0:\\data", "cdrom0:\\DATA\\NOSUCH", "cdrom1:\\DATA", "cdrom2:\\"})
        ok(c.dopen(missing) == -2, std::string(missing) + " is -2");
    ok(c.dopen("mc0:\\") == -1 && c.dopen("host:") == -1, "other devices answer -1 as before");

    // stat has the same mode bits.
    for (const auto &[path, mode, size] : {Stat{"cdrom0:\\DATA", c.folder_mode, kSector}, Stat{"cdrom0:\\DATA\\Z.BIN;1", c.file_mode, 0x12345u}, Stat{"cdrom0:\\NOSUCH", 0, 0}})
        ok(c.stat(path) == std::pair(mode, size), std::string("stat of ") + path);

    // The handles.
    std::vector<std::int32_t> open;
    for (int i = 0; i < 16; ++i) open.push_back(c.dopen("cdrom0:\\EMPTY"));
    ok(open.front() >= 3 && open.back() >= 3 && std::adjacent_find(open.begin(), open.end()) == open.end(), "16 folders are open at once");
    ok(c.dopen("cdrom0:\\EMPTY") == -24, "the 17th is refused");
    c.dread(open[0]);
    ok(c.dread(open[1]).name == "." && c.dread(open[0]).name == "..", "each handle has its own place");
    ok(c.dclose(open[5]) == 0 && c.dopen("cdrom0:\\DATA") == open[5], "a closed handle is free again");
    for (const std::int32_t h : open) c.dclose(h);
}

// ps2sdk SifIopReset("rom0:UDNL <image>", 0): the reboot request that switches the runtime to the newer protocol.
void reboot_with_image(const std::string &image) {
    constexpr std::uint32_t kReboot = 0x00120000, kRebootList = 0x00121000;
    const std::string arg = "rom0:UDNL " + image;
    std::memset(ps2::g_ram + kReboot, 0, 104);
    ps2::st32(kReboot, 104); ps2::st32(kReboot + 8, 0x80000003u); ps2::st32(kReboot + 16, static_cast<std::uint32_t>(arg.size()));
    std::memcpy(ps2::g_ram + kReboot + 24, arg.data(), arg.size());
    sif::set_reg(0x80000000u, 0);
    const std::uint32_t to = sif::get_reg(0x80000000u);
    sif::set_reg(4, 0x40000);
    ps2::st32(kRebootList, kReboot); ps2::st32(kRebootList + 4, to); ps2::st32(kRebootList + 8, 104); ps2::st32(kRebootList + 12, 0);
    sif::set_dma(kRebootList, 1);
    iop::run(4096);
}
}  // namespace

int main() {
    open_disc();
    iop::reset();
    Old old;
    Iop module;
    run(old);  // the synchronous protocol
    run(module);

    // Files and folders share the handles, and a call for the one does not take the other.
    const std::int32_t dir = old.dopen("cdrom0:\\DATA");
    std::memcpy(iop::ram_write(kIopText, 256), "cdrom0:\\DATA\\Z.BIN;1", 21);
    const std::int32_t file = Iop::call(4, kIopText, 1);
    check(dir >= 3 && file >= 3 && dir != file, "a file and a folder are open side by side");
    check(old.dread(file).result == -9, "dread on a file is refused");
    check(ee_call(2, Packet(16).u32(0, static_cast<std::uint32_t>(dir)).u32(4, kDest).u32(8, 16)) == -9, "read on a folder is refused");
    check(Iop::call(8, static_cast<std::uint32_t>(dir), 0) == -9 && old.dread(dir).name == ".", "lseek on a folder is refused and moves nothing");
    check(Iop::call(5, static_cast<std::uint32_t>(dir), 0) == 0 && Iop::call(5, static_cast<std::uint32_t>(file), 0) == 0, "close takes both");

    // The mode bits follow the version of the IOP image: the newer ones from 2.24 on.
    for (const char *version : {"2000", "2240", "3100"}) {
        reboot_with_image("cdrom0:\\IMAGES\\IOPRP" + std::string(version, 3) + ".IMG;1");
        ee_call(255, Packet(16).u32(0, kResult));
        check(!std::memcmp(ps2::g_ram + kRecv, version, 4), std::string("call 255 answers ") + version);
        const bool older = !std::strcmp(version, "2000");
        New newer(version, older ? 0x27 : 0x116D, older ? 0x17 : 0x2124);
        run(newer);
    }
    for (int i = 0; i < 90; ++i) ps2::st32(kResult + 4 * i, kSentinel);
    run(old);  // a library with the old layout under the newer protocol
    check(ps2::ld32(kResult + 16) == kSentinel, "old layout: nothing is written to the newer protocol's buffer");

    std::printf("disc folders: %d failed\n", failed);
    return failed ? 1 : 0;
}
