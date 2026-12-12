// No game data: damaged or crafted input from a disc image must be refused cleanly, never crash, over-read, allocate gigabytes
// or loop for ever. Covers the ISO 9660 directory walk (disc.cpp), reading a whole file from the disc (iop/cdvd.cpp), the IOP
// module loader (iop/kernel.cpp) and the boot ELF loader (system.cpp), each with tiny hand-made images, plus one valid image of
// each kind that must still load as before. Build: ninja ps2discinputtest, run build/.../ps2discinputtest (prints
// "disc input: 0 failed").
#include "eerecomp_gen.hpp"
#include "elf.hpp"
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "ps2/disc.hpp"
#include "ps2/disc_bundle.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace ps2::iop::kernel {
std::vector<std::uint8_t> read_disc_file(const std::string &path);
}

namespace {
namespace disc = ps2::disc;
namespace iop = ps2::iop;

int failed = 0, checks = 0;
void check(bool ok, const char *message) {
    ++checks;
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message); }
}

template <typename T> void put(std::vector<std::uint8_t> &v, std::size_t at, T value) { std::memcpy(v.data() + at, &value, sizeof value); }

// ---- ISO 9660 (ECMA-119): a primary volume descriptor at sector 16, directory records of 33 bytes plus the name ----

constexpr std::uint32_t kSectors = 64;

std::vector<std::uint8_t> image(std::uint32_t root_lba, std::uint32_t root_size) {
    std::vector<std::uint8_t> img(kSectors * disc::kSector);
    std::uint8_t *pvd = img.data() + 16 * disc::kSector;
    std::memcpy(pvd, "\x01" "CD001\x01", 7);
    std::memcpy(pvd + 80, &kSectors, 4);          // volume space size: no second layer to look for
    std::memcpy(pvd + 156 + 2, &root_lba, 4);     // the root directory record: extent ...
    std::memcpy(pvd + 156 + 10, &root_size, 4);   // ... and data length
    return img;
}

// Writes one directory record at byte `at` and returns the offset after it.
std::size_t record(std::vector<std::uint8_t> &img, std::size_t at, std::uint32_t lba, std::uint32_t size, bool dir, const std::string &name,
                   int length_override = -1) {
    const std::size_t length = (33 + name.size() + 1) & ~std::size_t{1};
    img[at] = static_cast<std::uint8_t>(length_override >= 0 ? length_override : length);
    put(img, at + 2, lba);
    put(img, at + 10, size);
    img[at + 25] = dir ? 2 : 0;
    img[at + 32] = static_cast<std::uint8_t>(name.size());
    std::memcpy(img.data() + at + 33, name.data(), name.size());
    return at + length;
}

std::size_t dots(std::vector<std::uint8_t> &img, std::size_t at, std::uint32_t self, std::uint32_t parent) {
    at = record(img, at, self, disc::kSector, true, std::string(1, '\0'));
    return record(img, at, parent, disc::kSector, true, std::string(1, '\1'));
}

void open_image(const std::vector<std::uint8_t> &img, const char *name) {
    disc::open(name, img.size(), [&img](std::uint64_t offset, void *out, std::size_t bytes) -> std::size_t {
        if (offset >= img.size()) return 0;
        const std::size_t n = std::min<std::size_t>(bytes, img.size() - offset);
        std::memcpy(out, img.data() + offset, n);
        return n;
    });
}

void disc_tests() {
    const std::size_t S = disc::kSector;
    {   // a valid image: a file in the root and one in a sub-directory
        auto img = image(20, S);
        std::size_t at = dots(img, 20 * S, 20, 20);
        at = record(img, at, 30, 100, false, "SYSTEM.CNF;1");
        record(img, at, 21, S, true, "DATA");
        at = dots(img, 21 * S, 21, 20);
        record(img, at, 31, 5000, false, "A.BIN;1");
        std::memcpy(img.data() + 30 * S, "BOOT2 = cdrom0:\\X;1", 19);
        open_image(img, "valid.iso");
        const auto cnf = disc::find("cdrom0:\\SYSTEM.CNF;1");
        check(cnf && cnf->sector == 30 && cnf->size == 100 && !cnf->directory, "valid image: SYSTEM.CNF is found");
        const auto a = disc::find("cdrom0:\\DATA\\A.BIN;1");
        check(a && a->sector == 31 && a->size == 5000, "valid image: a file in a sub-directory is found");
        const auto data = iop::kernel::read_disc_file("cdrom0:\\SYSTEM.CNF;1");
        check(data.size() == 100 && std::memcmp(data.data(), "BOOT2", 5) == 0, "valid image: a whole file reads back");
    }
    {   // directories that point back at the root: 40 of them, which used to be followed 40^16 times
        auto img = image(20, S);
        std::size_t at = dots(img, 20 * S, 20, 20);
        for (int i = 0; i < 40; ++i) {
            char name[8];
            std::snprintf(name, sizeof name, "D%02d", i);
            at = record(img, at, 20, S, true, name);
        }
        const auto started = std::chrono::steady_clock::now();
        open_image(img, "loop.iso");
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        check(s < 5.0, "looping directories: indexing ends at once");
        check(disc::find("D00").has_value() && disc::find("D39").has_value(), "looping directories: the entries themselves are indexed");
    }
    {   // the last record of the directory says it is longer than what is left of the directory's sector
        auto img = image(20, S);
        std::size_t at = dots(img, 20 * S, 20, 20);
        at = record(img, at, 30, 10, false, "GOOD.BIN;1");
        while (at < S * 21 - 120) at = record(img, at, 31, 10, false, "F");  // fill the sector with small records (a zero length skips to the next sector)
        record(img, at, 31, 10, false, "BAD", 200);                          // less than 120 bytes before the end, says 200 bytes
        open_image(img, "long-record.iso");
        check(disc::find("GOOD.BIN").has_value(), "record past the end: the records before it are indexed");
        check(!disc::find("BAD").has_value(), "record past the end: it is refused");
    }
    {   // a record whose name length runs past its own length (and past the buffer)
        auto img = image(20, S);
        std::size_t at = dots(img, 20 * S, 20, 20);
        at = record(img, at, 30, 10, false, "GOOD.BIN;1");
        while (at < S * 21 - 68) at = record(img, at, 31, 10, false, "F");
        const std::size_t bad = at;
        record(img, bad, 31, 10, false, "B");
        img[bad] = 34;
        img[bad + 32] = 200;
        open_image(img, "long-name.iso");
        check(disc::find("GOOD.BIN").has_value(), "name past the record: the records before it are indexed");
        check(disc::find("GOOD.BIN") && disc::find("B") == std::nullopt, "name past the record: it is refused");
    }
    {   // a root directory of almost 4 GiB: the sector count used to wrap to 0, then the walk read past an empty buffer
        auto img = image(20, 0xFFFFF900u);
        dots(img, 20 * S, 20, 20);
        open_image(img, "huge-dir.iso");
        check(true, "huge directory: no crash");
    }
    {   // a sub-directory of 1 GiB: refused instead of allocated
        auto img = image(20, S);
        std::size_t at = dots(img, 20 * S, 20, 20);
        at = record(img, at, 21, 0x40000000u, true, "BIG");
        record(img, at, 30, 10, false, "AFTER.BIN;1");
        open_image(img, "big-dir.iso");
        check(disc::find("AFTER.BIN").has_value(), "big sub-directory: the walk goes on after it");
    }
    {   // a file of 4 GiB - 1: the size used to wrap, then the vector was grown to 4 GiB
        auto img = image(20, S);
        std::size_t at = dots(img, 20 * S, 20, 20);
        record(img, at, 30, 0xFFFFFFFFu, false, "HUGE.IRX;1");
        open_image(img, "huge-file.iso");
        check(disc::find("HUGE.IRX").has_value(), "huge file: it is in the index");
        check(iop::kernel::read_disc_file("cdrom0:\\HUGE.IRX;1").empty(), "huge file: reading it whole is refused");
    }
}

// ---- IOP modules (IRX): an ELF with an iopmod program header (type 0x70000080) and one PT_LOAD ----

struct Irx {
    std::uint32_t phoff = 52, iopmod_off = 0x80, load_off = 0x100, filesz = 0x200, memsz = 0x200;
    std::uint32_t text = 0x200, data = 0, bss = 0;
    std::uint32_t shoff = 0, rel_off = 0, rel_size = 0;
    std::uint16_t shnum = 0;
};

std::vector<std::uint8_t> irx(const Irx &m) {
    std::vector<std::uint8_t> elf(0x400);
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(elf, 16, std::uint16_t{0xFF80}); put(elf, 18, std::uint16_t{8}); put(elf, 20, 1u);
    put(elf, 28, m.phoff); put(elf, 32, m.shoff); put(elf, 40, std::uint16_t{52}); put(elf, 42, std::uint16_t{32});
    put(elf, 44, std::uint16_t{2}); put(elf, 46, std::uint16_t{40}); put(elf, 48, m.shnum);
    put(elf, 52, 0x70000080u); put(elf, 56, m.iopmod_off);
    put(elf, 84, 1u); put(elf, 88, m.load_off); put(elf, 100, m.filesz); put(elf, 104, m.memsz);
    put(elf, 0x84, 0x1E0u);  // the iopmod record: entry, gp, text, data, bss sizes
    put(elf, 0x8C, m.text); put(elf, 0x90, m.data); put(elf, 0x94, m.bss);
    put(elf, 0x100 + 0x1E0, 0x03E00008u);  // jr ra
    if (m.shnum) { put(elf, 0x300 + 4, 9u); put(elf, 0x300 + 16, m.rel_off); put(elf, 0x300 + 20, m.rel_size); }
    return elf;
}

void irx_tests() {
    iop::reset();
    check(iop::load_module_buffer(irx({}), "valid.irx", "") >= 0, "valid module: loads");
    {
        Irx m; m.shoff = 0x300; m.shnum = 1; m.rel_off = 0x380; m.rel_size = 8;
        check(iop::load_module_buffer(irx(m), "valid-rel.irx", "") >= 0, "valid module with a relocation table: loads");
    }
    const auto refused = [](const Irx &m, const char *message) { check(iop::load_module_buffer(irx(m), "bad.irx", "") == -1, message); };
    { Irx m; m.phoff = 0xFFFFFF00u; refused(m, "program headers past the end: refused"); }
    { Irx m; m.iopmod_off = 0xFFFFFFF0u; refused(m, "iopmod record past the end: refused"); }
    { Irx m; m.memsz = 0x10; m.text = 0x10; refused(m, "file size larger than the module's memory: refused"); }
    { Irx m; m.filesz = 0x10000; m.memsz = 0x10000; m.text = 0x10000; refused(m, "contents past the end of the file: refused"); }
    { Irx m; m.load_off = 0xFFFFFF00u; refused(m, "contents offset past the end: refused"); }
    { Irx m; m.text = 0xFFFFFFC0u; refused(m, "sizes that wrap round 4 GiB: refused"); }
    { Irx m; m.text = 0x00300000u; refused(m, "a module larger than IOP memory: refused"); }
    { Irx m; m.shoff = 0xFFFFFF00u; m.shnum = 1; refused(m, "section headers past the end: refused"); }
    { Irx m; m.shoff = 0x300; m.shnum = 1; m.rel_off = 0x7FFFFFF0u; m.rel_size = 0x80; refused(m, "relocation table past the end: refused"); }
    { Irx m; m.shoff = 0x300; m.shnum = 1; m.rel_off = 0x380; m.rel_size = 0xFFFFFFF8u; refused(m, "relocation table too long: refused"); }
    check(iop::load_module_buffer(irx({}), "valid-again.irx", "") >= 0, "valid module after the refused ones: loads");
}

// ---- booting directly from SYSTEM.CNF in an ISO ----

struct BootDisc {
    std::vector<std::uint8_t> bytes;
    std::size_t cnf_record, elf_record;
};

BootDisc boot_disc(const std::string &cnf) {
    BootDisc out{image(20, disc::kSector), 0, 0};
    auto at = dots(out.bytes, 20 * disc::kSector, 20, 20);
    out.cnf_record = at;
    at = record(out.bytes, at, 30, static_cast<std::uint32_t>(cnf.size()), false, "SYSTEM.CNF;1");
    out.elf_record = at;
    record(out.bytes, at, 31, 53, false, "BOOT.ELF;1");
    std::memcpy(out.bytes.data() + 30 * disc::kSector, cnf.data(), cnf.size());
    std::memcpy(out.bytes.data() + 31 * disc::kSector, "\177ELF\1\1\1", 7);
    return out;
}

void boot_disc_tests() {
    const std::string cnf = "BOOT2 = cdrom0:\\BOOT.ELF;1\r\nVER = 1.00\r\n";
    auto valid = boot_disc(cnf);
    open_image(valid.bytes, "boot.iso");
    std::string program, why;
    std::vector<std::uint8_t> elf;
    check(disc::read_boot_elf(program, elf, why) && program == "cdrom0:\\BOOT.ELF;1" && elf.size() == 53 && why.empty(),
          "ISO boot: BOOT2 path and exact ELF bytes, excluding sector padding");
    auto padded = boot_disc(std::string("\xEF\xBB\xBF\tboot2\t=\tcdrom0:\\BOOT.ELF;1 \n") + '\0' + "trailing padding");
    open_image(padded.bytes, "padded-cnf.iso");
    check(disc::read_boot_elf(program, elf, why) && elf.size() == 53, "ISO boot: BOM, mixed case, tabs, LF and NUL padding");
    auto relative = boot_disc("BOOT2 = BOOT.ELF;1\n");
    open_image(relative.bytes, "relative-boot.iso");
    check(disc::read_boot_elf(program, elf, why) && program == "cdrom0:\\BOOT.ELF;1",
          "ISO boot: relative BOOT2 becomes a guest disc path without duplicating ;1");
    const auto refuse = [&](BootDisc &bad, const char *what) {
        open_image(bad.bytes, "bad-boot.iso");
        program = "stale";
        elf.assign(4, 0xFF);
        check(!disc::read_boot_elf(program, elf, why) && program.empty() && elf.empty() && !why.empty(), what);
    };
    { auto bad = valid; bad.bytes[bad.cnf_record + 33] = 'X'; refuse(bad, "ISO boot: missing SYSTEM.CNF"); }
    { auto bad = valid; bad.bytes[bad.cnf_record + 25] = 2; refuse(bad, "ISO boot: SYSTEM.CNF is a directory"); }
    { auto bad = boot_disc("BOOT = cdrom0:\\BOOT.ELF;1\n"); refuse(bad, "ISO boot: missing BOOT2"); }
    { auto bad = boot_disc("BOOT2 = \t\r\n"); refuse(bad, "ISO boot: empty BOOT2"); }
    { auto bad = boot_disc("BOOT2 = host:BOOT.ELF\n"); refuse(bad, "ISO boot: host path is not opened"); }
    { auto bad = valid; bad.bytes[bad.elf_record + 33] = 'X'; refuse(bad, "ISO boot: missing boot program"); }
    { auto bad = valid; bad.bytes[bad.elf_record + 25] = 2; refuse(bad, "ISO boot: boot program is a directory"); }
    { auto bad = valid; bad.bytes[31 * disc::kSector] = 0; refuse(bad, "ISO boot: invalid ELF magic"); }
    { auto bad = valid; put(bad.bytes, bad.elf_record + 10, 51u); refuse(bad, "ISO boot: truncated ELF header"); }
    { auto bad = valid; put(bad.bytes, bad.cnf_record + 10, 65537u); refuse(bad, "ISO boot: configuration allocation is bounded"); }
    { auto bad = valid; put(bad.bytes, bad.elf_record + 10, 0xFFFFFFFFu); refuse(bad, "ISO boot: ELF allocation is bounded"); }
    { auto bad = valid; put(bad.bytes, bad.elf_record + 2, 0xFFFFFFFFu); refuse(bad, "ISO boot: ELF extent outside the image"); }
    disc::open("short-boot.iso", valid.bytes.size(), [&valid](std::uint64_t offset, void *out, std::size_t bytes) -> std::size_t {
        if (offset >= valid.bytes.size()) return 0;
        auto count = std::min<std::size_t>(bytes, valid.bytes.size() - offset);
        if (offset == 31 * disc::kSector && count) --count;
        std::memcpy(out, valid.bytes.data() + offset, count);
        return count;
    });
    check(!disc::read_boot_elf(program, elf, why) && why.find("short read") != std::string::npos,
          "ISO boot: a positive but short reader result is refused");
    auto nested = image(20, disc::kSector);
    const std::string nested_cnf = "BOOT2=cdrom0:\\DIR\\BOOT.ELF;1\n";
    auto at = dots(nested, 20 * disc::kSector, 20, 20);
    at = record(nested, at, 30, static_cast<std::uint32_t>(nested_cnf.size()), false, "SYSTEM.CNF;1");
    record(nested, at, 21, disc::kSector, true, "DIR");
    at = dots(nested, 21 * disc::kSector, 21, 20);
    record(nested, at, 31, 53, false, "BOOT.ELF;1");
    std::memcpy(nested.data() + 30 * disc::kSector, nested_cnf.data(), nested_cnf.size());
    std::memcpy(nested.data() + 31 * disc::kSector, "\177ELF\1\1\1", 7);
    open_image(nested, "nested-boot.iso");
    check(disc::read_boot_elf(program, elf, why) && program == "cdrom0:\\DIR\\BOOT.ELF;1", "ISO boot: program in a sub-directory");
}

// ---- the boot ELF: PT_LOAD segments copied into the 32 MiB of EE memory ----

struct Segment { std::uint32_t offset = 0x100, vaddr = 0x00100000, filesz = 0x10, memsz = 0x40; };

// The file holds the segment `s`, and after it `last` when given (a second program header at 84, like the empty entry that ends
// some retail boot ELFs).
bool boot(const Segment &s, std::uint32_t phoff, std::uint32_t &entry, const Segment *last = nullptr) {
    std::vector<std::uint8_t> elf(0x200);
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(elf, 24, 0x00100008u); put(elf, 28, phoff); put(elf, 42, std::uint16_t{32}); put(elf, 44, static_cast<std::uint16_t>(last ? 2 : 1));
    put(elf, 52, 1u); put(elf, 56, s.offset); put(elf, 60, s.vaddr); put(elf, 68, s.filesz); put(elf, 72, s.memsz);
    if (last) { put(elf, 84, 1u); put(elf, 88, last->offset); put(elf, 92, last->vaddr); put(elf, 100, last->filesz); put(elf, 104, last->memsz); }
    for (int i = 0; i < 16; ++i) elf[0x100 + i] = static_cast<std::uint8_t>(0xA0 + i);
    const auto path = std::filesystem::temp_directory_path() / "ps2-disc-input-test.elf";
    { std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size())); }
    const bool ok = ps2::load_elf(path.string(), entry);
    std::filesystem::remove(path);
    return ok;
}
bool boot(const Segment &s, std::uint32_t phoff = 52) { std::uint32_t entry = 0; return boot(s, phoff, entry); }

void elf_tests() {
    std::memset(ps2::g_ram + 0x100000, 0xEE, 0x80);
    std::uint32_t entry = 0;
    check(boot({}, 52, entry) && entry == 0x00100008u, "valid boot ELF: loads");
    check(ps2::g_ram[0x100000] == 0xA0 && ps2::g_ram[0x10000F] == 0xAF && ps2::g_ram[0x100010] == 0 && ps2::g_ram[0x10003F] == 0 &&
          ps2::g_ram[0x100040] == 0xEE, "valid boot ELF: contents copied, the rest of the segment cleared, nothing more");
    { Segment s; s.memsz = 0xFFF00000u; check(!boot(s), "boot ELF memory size that wraps: refused"); }
    { Segment s; s.offset = 0xFFFFFFF0u; s.filesz = 0x20; s.memsz = 0x20; check(!boot(s), "boot ELF file offset that wraps: refused"); }
    { Segment s; s.vaddr = ps2::kRamSize - 0x10; s.filesz = 0x100; s.memsz = 0x10; check(!boot(s), "boot ELF contents past the end of memory: refused"); }
    check(!boot({}, 0xFFFFFF00u), "boot ELF program headers past the end: refused");

    // The empty entry that ends the boot ELFs of Pro Evolution Soccer 2 and 2008 (as the tester reported them): no contents,
    // 0x800 bytes, wholly past the 32 MiB of memory. Built here without a disc.
    for (const std::uint32_t at : {0x03000000u, 0x04000000u}) {
        char name[96];
        std::uint8_t *const guard = ps2::g_ram + ps2::kRamSize;    // the bytes just past the end of memory must stay as they are
        std::memset(ps2::g_ram + 0x100000, 0xEE, 0x80);
        std::memset(guard, 0x5A, 64);
        Segment empty; empty.vaddr = at; empty.filesz = 0; empty.memsz = 0x800; empty.offset = 0;
        entry = 0;
        std::snprintf(name, sizeof name, "boot ELF with an empty segment at 0x%08X: loads", at);
        check(boot({}, 52, entry, &empty) && entry == 0x00100008u, name);
        std::snprintf(name, sizeof name, "boot ELF with an empty segment at 0x%08X: the real segment copied, nothing else touched", at);
        bool guard_ok = true;
        for (int i = 0; i < 64; ++i) guard_ok = guard_ok && guard[i] == 0x5A;
        check(ps2::g_ram[0x100000] == 0xA0 && ps2::g_ram[0x10000F] == 0xAF && ps2::g_ram[0x100010] == 0 && ps2::g_ram[0x10003F] == 0 &&
              ps2::g_ram[0x100040] == 0xEE && guard_ok, name);
        Segment real = empty; real.filesz = 0x10;               // contents outside memory
        std::snprintf(name, sizeof name, "boot ELF with contents at 0x%08X: refused", at);
        check(!boot({}, 52, entry, &real), name);
        real = empty; real.offset = 0x100; real.filesz = 0x10;
        std::snprintf(name, sizeof name, "boot ELF with contents at 0x%08X listed first: refused", at);
        check(!boot(real, 52, entry), name);
    }
    // Starting inside memory and running past its end stays refused, with or without contents.
    { Segment e; e.vaddr = ps2::kRamSize - 0x400; e.filesz = 0; e.memsz = 0x800; check(!boot({}, 52, entry, &e), "boot ELF empty segment that straddles the end of memory: refused"); }
    { Segment e; e.vaddr = ps2::kRamSize - 0x400; e.filesz = 0; e.memsz = 0xFFFFFFF0u; check(!boot({}, 52, entry, &e), "boot ELF empty segment from inside memory, size that wraps: refused"); }
    // Wholly outside: nothing is written, whatever the size says.
    { Segment e; e.vaddr = 0xFFFFFF00u; e.filesz = 0; e.memsz = 0x800; check(boot({}, 52, entry, &e), "boot ELF empty segment at the top of the address space: ignored"); }
    { Segment e; e.vaddr = ps2::kRamSize; e.filesz = 0; e.memsz = 0x800; check(boot({}, 52, entry, &e), "boot ELF empty segment right at the end of memory: ignored"); }

    // The static translator and code-window scanner apply the same bounds: ignore empty or out-of-RAM segments
    // (Champions of Norrath's 0-byte entry at 0, PES 6's 0x03000000, Onimusha's 0x03800000, WRC 3's 0x70000000) and
    // bound 16 KiB window stepping by each overlay slot's extent (Yu-Gi-Oh! Duelists of the Roses's 833 overlay headers
    // sharing a 32 KiB slot at 0x01E00000).
    {
        std::vector<std::uint8_t> elf(52 + 56 * 32 + 0x100);
        std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
        put(elf, 24, 0x00100008u); put(elf, 28, 52u); put(elf, 42, std::uint16_t{32}); put(elf, 44, std::uint16_t{56});
        const auto add_ph = [&](std::size_t idx, std::uint32_t off, std::uint32_t vaddr, std::uint32_t filesz, std::uint32_t memsz, std::uint32_t flags) {
            const std::size_t at = 52 + idx * 32;
            put(elf, at + 0, 1u); put(elf, at + 4, off); put(elf, at + 8, vaddr);
            put(elf, at + 16, filesz); put(elf, at + 20, memsz); put(elf, at + 24, flags);
        };
        put(elf, 52 + 56 * 32, 0x03E00008u);                      // jr ra: the code has instructions (zero bytes alone would be a window)
        add_ph(0, 52 + 56 * 32, 0x00100000u, 0x20u, 0x40u, 5u);   // main executable code
        add_ph(1, 0, 0x00000000u, 0u, 0u, 7u);                    // empty executable header at 0 (Champions of Norrath)
        add_ph(2, 0, 0x03000000u, 0u, 0x800u, 7u);                // empty executable header past 32 MiB (PES 6 / Onimusha)
        add_ph(3, 0, 0x70000000u, 0u, 0x1000u, 6u);               // scratchpad BSS header (WRC 3)
        add_ph(4, 0, 0x00200000u, 0u, 0x1000u, 6u);               // overlapping non-executable BSS headers
        add_ph(5, 0, 0x00200000u, 0u, 0x3000u, 6u);
        for (std::size_t i = 0; i < 50; ++i)
            add_ph(6 + i, 0, 0x01E00000u, 0u, 0x8000u, 7u);       // 50 overlay headers sharing one 32 KiB slot (2 x 16 KiB units)

        const auto wins = recomp::code_windows(elf);
        check(wins.size() == 2 && wins[0] == 0x01E00000u && wins[1] == 0x01E04000u,
              "code_windows: ignores 0-size and out-of-RAM headers and bounds stepping to the overlay slot");
        const auto img = recomp::Image::load(elf);
        check(img.segments().size() == 2 && img.segments()[0].address == 0x00100000u &&
              img.segments()[1].address == 0x00200000u && img.segments()[1].bytes.size() == 0x3000u,
              "Image::load: skips scratchpad/out-of-RAM headers and merges overlapping zero-file-size BSS segments");
    }

    // File bytes that are all zero are no code either: such an executable segment is a code window (Suikoden V links its overlays to
    // 0x92A80 zero bytes at 0x00A51600 and the program calls into them), and an image there may reach to the end of the segment, past
    // the usual 256 KiB. A zero-filled segment that is not executable stays data.
    {
        std::vector<std::uint8_t> elf(52 + 32 * 3 + 0x300);
        std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
        put(elf, 24, 0x00100000u); put(elf, 28, 52u); put(elf, 42, std::uint16_t{32}); put(elf, 44, std::uint16_t{3});
        const auto add_ph = [&](std::size_t idx, std::uint32_t off, std::uint32_t vaddr, std::uint32_t filesz, std::uint32_t memsz, std::uint32_t flags) {
            const std::size_t at = 52 + idx * 32;
            put(elf, at + 0, 1u); put(elf, at + 4, off); put(elf, at + 8, vaddr);
            put(elf, at + 16, filesz); put(elf, at + 20, memsz); put(elf, at + 24, flags);
        };
        const std::uint32_t code = 52 + 32 * 3, zeros = code + 0x100, data = zeros + 0x100;
        put(elf, code, 0x03E00008u);                                     // jr ra: the program has code
        add_ph(0, code, 0x00100000u, 0x100u, 0x100u, 5u);
        add_ph(1, zeros, 0x00A51600u, 0x100u, 0x92A80u, 7u);             // the overlay segment: zero bytes in the file
        add_ph(2, data, 0x00300000u, 0x100u, 0x100u, 6u);                // zero-filled data

        const auto wins = recomp::code_windows(elf);
        check(wins.size() == 1 && wins[0] == 0x00A50000u, "code_windows: an executable segment of zero bytes is a window");
        check(recomp::window_cap(elf, 0x00A50000u) == 0x98000u && recomp::window_cap(elf, 0x00100000u) == recomp::kWindowCap,
              "window_cap: a window segment longer than kWindowCap reaches to its end, other places keep kWindowCap");
        const auto img = recomp::Image::load(elf);
        check(img.segments().size() == 2 && img.segments()[0].address == 0x00100000u && img.segments()[1].address == 0x00300000u,
              "Image::load: the zero-filled window is not translated, zero-filled data is kept");
        const auto code_segs = recomp::code_segments(elf), file_segs = recomp::file_segments(elf);
        check(code_segs.size() == 1 && code_segs[0].first == 0x00100000u && file_segs.size() == 2 && file_segs[1].first == 0x00300000u,
              "code_segments/file_segments: the zero-filled window is neither program code nor file contents");

        std::vector<std::uint8_t> ram(0x00B00000u);
        for (std::uint32_t a = 0x00A51600u; a < ram.size(); a += 0x100) ram[a] = 1;   // the overlay and the game's data past it
        check(recomp::window_extent(ram.data(), static_cast<std::uint32_t>(ram.size()), 0x00A50000u) == recomp::kWindowCap &&
                  recomp::window_extent(ram.data(), static_cast<std::uint32_t>(ram.size()), 0x00A50000u, recomp::window_cap(elf, 0x00A50000u)) == 0x98000u,
              "window_extent: stops at its cap, the window's cap covers the whole overlay but not the memory past its segment");
    }

    // Two file-backed images at one address are alternative code, while ordinary code under
    // an empty window or in partially overlapping executable segments stays available for AOT.
    for (const bool reverse : {false, true}) {
        constexpr std::uint32_t headers = 52, payload = headers + 7 * 32;
        constexpr std::uint32_t main = 0x00100000, overlay = 0x01780000;
        constexpr std::uint32_t short_code = 0x03E00008, long_code = 0x24020001;
        std::vector<std::uint8_t> elf(payload + 0x200);
        std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
        put(elf, 24, main); put(elf, 28, headers); put(elf, 42, std::uint16_t{32}); put(elf, 44, std::uint16_t{7});
        const auto add_ph = [&](std::uint32_t index, std::uint32_t offset, std::uint32_t addr, std::uint32_t size, std::uint32_t mem) {
            const std::uint32_t at = headers + index * 32;
            put(elf, at, 1u); put(elf, at + 4, offset); put(elf, at + 8, addr);
            put(elf, at + 16, size); put(elf, at + 20, mem); put(elf, at + 24, 7u); put(elf, at + 28, 4u);
        };
        put(elf, payload, 0x03E00008u); put(elf, payload + 0x40, short_code);
        put(elf, payload + 0x80, long_code); put(elf, payload + 0xC0, 0x24020002u);
        put(elf, payload + 0x100, 0x24020003u);
        add_ph(0, payload, main, 0x40, 0x40);
        add_ph(1, 0, main - 0x4000, 0, 0x8000);
        add_ph(2, payload + 0xC0, main + 0x8000, 0x40, 0x80);
        add_ph(3, payload + 0x100, main + 0x8040, 0x40, 0x80);
        add_ph(reverse ? 6 : 4, payload + 0x40, overlay, 0x40, 0x7140);
        add_ph(5, payload + 0x80, overlay, 0x40, 0x40100);
        add_ph(reverse ? 4 : 6, 0, overlay, 0, 0x8000);
        const auto windows = recomp::code_windows(elf);
        check(windows == std::vector<std::uint32_t>{main - 0x4000, overlay} && recomp::window_cap(elf, overlay) == 0x44000,
              "file-backed overlays share one window and its cap covers the largest image in either PHDR order");
        const auto image = recomp::Image::load(elf);
        check(image.segments().size() == 3 && image.word(main) == short_code && !image.word(overlay) &&
                  recomp::code_segments(elf).size() == 3 && recomp::file_segments(elf).size() == 3,
              "file-backed overlays are excluded from AOT while intersecting ordinary code stays available");
        std::uint32_t entry = 0, loaded_code = 0;
        const bool loaded = ps2::load_elf(elf, entry);
        std::memcpy(&loaded_code, ps2::g_ram + overlay, sizeof loaded_code);
        check(loaded && entry == main && loaded_code == (reverse ? short_code : long_code),
              "runtime ELF loading retains the later file-backed overlay in RAM");
    }
}

void disc_folder_tests() {
    const std::size_t S = disc::kSector;
    auto img = image(20, S);
    std::size_t at = dots(img, 20 * S, 20, 20);
    record(img, at, 30, 19, false, "SYSTEM.CNF;1");
    const char *cnf_text = "BOOT2 = cdrom0:\\X;1";

    const auto dir = std::filesystem::temp_directory_path() / "ps2-disc-folder-test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir / "layer0", ec);

    {
        std::ofstream meta(dir / "disc_meta.bin", std::ios::binary);
        meta.write(reinterpret_cast<const char *>(img.data() + 16 * S), static_cast<std::streamsize>(5 * S));
    }
    {
        std::ofstream f(dir / "layer0" / "SYSTEM.CNF", std::ios::binary);
        f.write(cnf_text, 19);
    }
    {
        std::ofstream mf(dir / "disc_manifest.tsv");
        mf << "# ps2-disc-manifest v1\n"
           << "TOTAL_SECTORS\t64\tLAYER1_START\t0\n"
           << "META\t16\t5\t0\n"
           << "FILE\t0\t30\t19\tSYSTEM.CNF\tlayer0/SYSTEM.CNF\n";
    }

    check(disc::open(dir.string()), "disc_folder: valid extracted directory mounts");
    const auto cnf = disc::find("cdrom0:\\SYSTEM.CNF;1");
    check(cnf && cnf->sector == 30 && cnf->size == 19, "disc_folder: SYSTEM.CNF is indexed from disc_meta.bin");
    const auto data = iop::kernel::read_disc_file("cdrom0:\\SYSTEM.CNF;1");
    check(data.size() == 19 && std::memcmp(data.data(), cnf_text, 19) == 0, "disc_folder: extracted file reads back at its LBA");
    std::filesystem::remove_all(dir, ec);
}

void disc_bundle_tests() {
    const std::size_t S = disc::kSector;
    auto img = image(20, S);
    std::size_t at = dots(img, 20 * S, 20, 20);
    record(img, at, 30, 19, false, "SYSTEM.CNF;1");
    const char *cnf_text = "BOOT2 = cdrom0:\\X;1";
    const char *boot_arg = "cdrom0:\\X;1";

    const auto bundle_path = std::filesystem::temp_directory_path() / "ps2-disc-bundle-test.bin";
    std::error_code ec;
    std::filesystem::remove(bundle_path, ec);

    std::vector<std::uint8_t> blob(128, 0x90);  // synthetic runner prefix
    std::uint64_t payload_start = 0;
    {
        const auto append_bytes = [&](const void *src, std::size_t len) -> std::uint64_t {
            const std::uint64_t off = blob.size();
            const auto *p = static_cast<const std::uint8_t *>(src);
            blob.insert(blob.end(), p, p + len);
            return off;
        };

        const std::uint64_t bundle_start = blob.size();
        payload_start = bundle_start;
        const std::uint64_t boot_off = append_bytes(boot_arg, 11);
        const std::uint64_t meta_off = append_bytes(img.data() + 16 * S, 5 * S);
        const std::uint64_t cnf_off = append_bytes(cnf_text, 19);

        const std::uint64_t toc_offset = blob.size();
        const auto add_toc = [&](std::uint8_t kind, std::uint64_t disk_off, std::uint64_t b_off, std::uint64_t len, const std::string &vpath) {
            disc::Ps2BundleTocEntryHeader hdr{};
            hdr.kind = kind;
            hdr.path_len = static_cast<std::uint32_t>(vpath.size());
            hdr.disk_offset = disk_off;
            hdr.bundle_offset = b_off;
            hdr.byte_length = len;
            append_bytes(&hdr, sizeof(hdr));
            append_bytes(vpath.data(), vpath.size());
        };
        add_toc(0, 0, boot_off, 11, "boot_name.txt");
        add_toc(1, 16 * S, meta_off, 5 * S, "__META__");
        add_toc(1, 30 * S, cnf_off, 19, "SYSTEM.CNF");
        const std::uint64_t toc_size = blob.size() - toc_offset;

        disc::Ps2BundleFooter footer{};
        std::memcpy(footer.magic, "PS2PACK1", 8);
        footer.bundle_start = bundle_start;
        footer.toc_offset = toc_offset;
        footer.toc_size = toc_size;
        footer.total_sectors = kSectors;
        footer.layer1_start = 0;
        footer.entry_count = 3;
        std::strcpy(footer.game_id, "testgame");
        append_bytes(&footer, sizeof(footer));

        std::ofstream out(bundle_path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(blob.data()), static_cast<std::streamsize>(blob.size()));
    }

    disc::SelfBundleInfo info{};
    check(disc::detect_self_bundle(&info, bundle_path.string()), "disc_bundle: PS2PACK1 trailer detected");
    check(info.game_id == "testgame" && info.boot_elf_arg == boot_arg, "disc_bundle: game_id and boot_name.txt parsed");
    std::vector<std::uint8_t> asset;
    check(disc::read_bundle_asset("boot_name.txt", asset) && asset.size() == 11, "disc_bundle: asset reads back");
    check(disc::open(disc::kBundleSentinel), "disc_bundle: @bundle mounts as virtual disc");
    const auto data = iop::kernel::read_disc_file("cdrom0:\\SYSTEM.CNF;1");
    check(data.size() == 19 && std::memcmp(data.data(), cnf_text, 19) == 0, "disc_bundle: virtual disc file reads back from bundle");
    std::filesystem::remove(bundle_path, ec);

    // The split layout (a game too big for one Windows program file): the program ends with the data file's name, its length and
    // "PS2PACKS"; the data file beside it holds the payload from bundle_start on, with the same offsets.
    const auto dir = std::filesystem::temp_directory_path() / "ps2-disc-bundle-split";
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const std::string data_name = "game.ps2pack";
    const auto program_path = dir / "game.exe";
    const auto data_path = dir / data_name;
    {
        std::ofstream prog(program_path, std::ios::binary);
        prog.write(reinterpret_cast<const char *>(blob.data()), static_cast<std::streamsize>(payload_start));
        const std::uint32_t len = static_cast<std::uint32_t>(data_name.size());
        prog.write(data_name.data(), len);
        prog.write(reinterpret_cast<const char *>(&len), 4);
        prog.write("PS2PACKS", 8);
        std::ofstream dat(data_path, std::ios::binary);
        dat.write(reinterpret_cast<const char *>(blob.data() + payload_start), static_cast<std::streamsize>(blob.size() - payload_start));
    }
    info = {};
    check(disc::detect_self_bundle(&info, program_path.string()), "disc_bundle: split pack found through the program's tail");
    check(info.game_id == "testgame" && info.boot_elf_arg == boot_arg, "disc_bundle: split pack's TOC read at its offset");
    check(disc::open(disc::kBundleSentinel), "disc_bundle: split pack mounts as virtual disc");
    const auto split_data = iop::kernel::read_disc_file("cdrom0:\\SYSTEM.CNF;1");
    check(split_data.size() == 19 && std::memcmp(split_data.data(), cnf_text, 19) == 0, "disc_bundle: split pack file reads back");
    check(disc::detect_self_bundle(&info, data_path.string()), "disc_bundle: the data file alone opens too (--disc)");
    const auto lonely_path = dir / "lonely.exe";  // a program whose data file is not there
    {
        std::ofstream prog(lonely_path, std::ios::binary);
        prog.write(reinterpret_cast<const char *>(blob.data()), static_cast<std::streamsize>(payload_start));
        const std::string gone = "gone.ps2pack";
        const std::uint32_t len = static_cast<std::uint32_t>(gone.size());
        prog.write(gone.data(), len);
        prog.write(reinterpret_cast<const char *>(&len), 4);
        prog.write("PS2PACKS", 8);
    }
    check(!disc::detect_self_bundle(&info, lonely_path.string()) && disc::bundle_problem().find("missing") != std::string::npos,
          "disc_bundle: a missing data file is refused and said in plain words");
    std::filesystem::remove_all(dir, ec);
}

// A deflate stream of one stored block (RFC 1951 3.2.4: BFINAL=1, BTYPE=00, LEN, NLEN, the bytes): the runtime's inflate takes it
// like any other, so a hand-made pack can have compressed blocks without a compressor here (tests/pack_split.py packs real ones).
std::vector<std::uint8_t> deflate_stored(const std::uint8_t *p, std::size_t n) {
    std::vector<std::uint8_t> out = {0x01, static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8),
                                     static_cast<std::uint8_t>(~n), static_cast<std::uint8_t>(~n >> 8)};
    out.insert(out.end(), p, p + n);
    return out;
}

// PS2PACK2: the disc's files in a stream of blocks, block 0 stored, blocks 1 and 2 deflated; SYSTEM.CNF lies
// across the edge of blocks 0 and 1, BIG.BIN over all three, the last block shorter than the others.
void disc_bundle_v2_tests() {
    const std::size_t S = disc::kSector;
    auto img = image(20, S);
    std::size_t at = dots(img, 20 * S, 20, 20);
    record(img, at, 30, 19, false, "SYSTEM.CNF;1");
    const char *cnf_text = "BOOT2 = cdrom0:\\X;1";
    constexpr std::uint32_t kBlock = 4096;
    std::vector<std::uint8_t> stream(10000);
    for (std::size_t i = 0; i < stream.size(); ++i) stream[i] = static_cast<std::uint8_t>(i * 7 + 3);
    std::memcpy(stream.data() + 4090, cnf_text, 19);

    struct Built {
        std::vector<std::uint8_t> blob;
        std::uint64_t block_table = 0;  // where the first index entry lies
        std::uint64_t block2 = 0;       // where block 2's stored bytes lie
    };
    const auto build = [&]() {
        Built b;
        std::vector<std::uint8_t> &blob = b.blob;
        blob.assign(128, 0x90);
        const auto append = [&](const void *src, std::size_t len) {
            const std::uint64_t off = blob.size();
            blob.insert(blob.end(), static_cast<const std::uint8_t *>(src), static_cast<const std::uint8_t *>(src) + len);
            return off;
        };
        const std::uint64_t bundle_start = blob.size();
        const std::uint64_t boot_off = append("cdrom0:\\X;1", 11);
        const std::uint64_t meta_off = append(img.data() + 16 * S, 5 * S);
        disc::Ps2BundleBlock blocks[3] = {};
        for (int i = 0; i < 3; ++i) {
            const std::size_t from = static_cast<std::size_t>(i) * kBlock, len = std::min<std::size_t>(kBlock, stream.size() - from);
            const std::vector<std::uint8_t> stored = i == 0 ? std::vector<std::uint8_t>(stream.begin() + from, stream.begin() + from + len)
                                                            : deflate_stored(stream.data() + from, len);
            blocks[i].offset = append(stored.data(), stored.size());
            blocks[i].stored = static_cast<std::uint32_t>(stored.size());
            blocks[i].codec = i == 0 ? 0 : 1;
        }
        b.block2 = blocks[2].offset;
        disc::Ps2BundleBlockIndexHeader ih{};
        std::memcpy(ih.magic, "BLK1", 4);
        ih.block_size = kBlock;
        ih.block_count = 3;
        const std::uint64_t index_off = append(&ih, sizeof ih);
        b.block_table = append(blocks, sizeof blocks);
        const std::uint64_t toc_offset = blob.size();
        int entries = 0;
        const auto add_toc = [&](std::uint8_t kind, std::uint8_t flags, std::uint64_t disk_off, std::uint64_t b_off, std::uint64_t len, const std::string &vpath) {
            disc::Ps2BundleTocEntryHeader hdr{};
            hdr.kind = kind;
            hdr.flags = flags;
            hdr.path_len = static_cast<std::uint32_t>(vpath.size());
            hdr.disk_offset = disk_off;
            hdr.bundle_offset = b_off;
            hdr.byte_length = len;
            append(&hdr, sizeof hdr);
            append(vpath.data(), vpath.size());
            ++entries;
        };
        add_toc(disc::kBundleKindAsset, 0, 0, boot_off, 11, "boot_name.txt");
        add_toc(disc::kBundleKindSpan, 0, 16 * S, meta_off, 5 * S, "__META__");
        add_toc(disc::kBundleKindSpan, disc::kBundleFlagPacked, 30 * S, 4090, 19, "SYSTEM.CNF");
        add_toc(disc::kBundleKindSpan, disc::kBundleFlagPacked, 40 * S, 0, stream.size(), "BIG.BIN");
        add_toc(disc::kBundleBlockIndex, 0, stream.size(), index_off, sizeof ih + sizeof blocks, "__BLOCKS__");
        disc::Ps2BundleFooter footer{};
        std::memcpy(footer.magic, "PS2PACK2", 8);
        footer.bundle_start = bundle_start;
        footer.toc_offset = toc_offset;
        footer.toc_size = blob.size() - toc_offset;
        footer.total_sectors = kSectors;
        footer.entry_count = static_cast<std::uint32_t>(entries);
        std::strcpy(footer.game_id, "packed");
        append(&footer, sizeof footer);
        return b;
    };
    const auto write = [](const std::filesystem::path &path, const std::vector<std::uint8_t> &blob) {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(blob.data()), static_cast<std::streamsize>(blob.size()));
    };
    const auto dir = std::filesystem::temp_directory_path() / "ps2-disc-bundle-v2";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    const Built good = build();
    write(dir / "good.exe", good.blob);
    disc::SelfBundleInfo info{};
    check(disc::detect_self_bundle(&info, (dir / "good.exe").string()) && info.version == 2 && info.game_id == "packed",
          "disc_bundle v2: PS2PACK2 footer and block index read");
    check(disc::open(disc::kBundleSentinel), "disc_bundle v2: mounts as virtual disc");
    const auto cnf = iop::kernel::read_disc_file("cdrom0:\\SYSTEM.CNF;1");
    check(cnf.size() == 19 && std::memcmp(cnf.data(), cnf_text, 19) == 0, "disc_bundle v2: a file across a block edge reads back");
    std::vector<std::uint8_t> big(5 * S);
    check(disc::read(40, 5, big.data()) && std::memcmp(big.data(), stream.data(), stream.size()) == 0 &&
              std::all_of(big.begin() + static_cast<std::ptrdiff_t>(stream.size()), big.end(), [](std::uint8_t v) { return v == 0; }),
          "disc_bundle v2: stored and deflated blocks read back, up to the very end of the stream");
    std::vector<std::uint8_t> last(S);
    check(disc::read(44, 1, last.data()) && std::memcmp(last.data(), stream.data() + 4 * S, stream.size() - 4 * S) == 0,
          "disc_bundle v2: the last sector alone (only the end of the short last block)");

    Built damaged = good;  // block 2 says BTYPE=11, which deflate does not have
    damaged.blob[static_cast<std::size_t>(damaged.block2)] = 0x07;
    write(dir / "damaged.exe", damaged.blob);
    check(disc::detect_self_bundle(&info, (dir / "damaged.exe").string()) && disc::open(disc::kBundleSentinel),
          "disc_bundle v2: a pack with a damaged block still mounts");
    std::fill(big.begin(), big.end(), 0xEE);
    const bool read_ok = disc::read(40, 5, big.data());
    check(read_ok && std::memcmp(big.data(), stream.data(), 2 * kBlock) == 0 &&
              std::all_of(big.begin() + 2 * kBlock, big.end(), [](std::uint8_t v) { return v == 0; }),
          "disc_bundle v2: a damaged block reads as zeros (and is said in the log), the others read right, no crash");

    Built outside = good;  // block 1's stored bytes said to lie past the end of the file
    const std::uint64_t far = 1ull << 40;
    std::memcpy(outside.blob.data() + outside.block_table + sizeof(disc::Ps2BundleBlock), &far, 8);
    write(dir / "outside.exe", outside.blob);
    check(!disc::detect_self_bundle(&info, (dir / "outside.exe").string()), "disc_bundle v2: a block index pointing outside the file is refused");
    std::filesystem::remove_all(dir, ec);
}

// tests/pack_split.py: reads the whole virtual disc of a pack the bundler made, through the runtime's reader, in reads of varying
// length, into a file to compare with the disc. ps2discinputtest --read-pack <pack> <out>
int read_pack(const char *pack, const char *out_path) {
    if (!disc::open(pack)) {
        std::fprintf(stderr, "read-pack: %s does not open\n", pack);
        return 2;
    }
    const std::uint64_t sectors = disc::sector_count();
    std::FILE *out = std::fopen(out_path, "wb");
    if (!out) return 2;
    static const std::uint32_t steps[] = {1, 3, 64, 7, 2, 129, 16, 5};
    std::vector<std::uint8_t> buf;
    std::uint64_t s = 0;
    for (std::size_t k = 0; s < sectors; ++k) {
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::uint64_t>(steps[k % 8], sectors - s));
        buf.assign(static_cast<std::size_t>(n) * disc::kSector, 0);
        disc::read(static_cast<std::uint32_t>(s), n, buf.data());
        std::fwrite(buf.data(), 1, buf.size(), out);
        s += n;
    }
    std::fclose(out);
    std::printf("read-pack: %llu sectors\n", static_cast<unsigned long long>(sectors));
    return 0;
}

}

int main(int argc, char **argv) {
    if (argc == 4 && std::strcmp(argv[1], "--read-pack") == 0) return read_pack(argv[2], argv[3]);
    disc_tests();
    disc_folder_tests();
    disc_bundle_tests();
    disc_bundle_v2_tests();
    irx_tests();
    elf_tests();
    boot_disc_tests();
    std::printf("disc input: %d failed of %d checks\n", failed, checks);
    return failed ? 1 : 0;
}
