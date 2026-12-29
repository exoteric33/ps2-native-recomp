// No game data: modload's load memory and the way out of it, for a game that manages the IOP's memory itself (Dirge of Cerberus, issue #322):
//   #28 AllocLoadMemory, #29 FreeLoadMemory, #9 LoadModuleBufferAddress with a place, #19 LoadModuleWithOption, #20 StopModule,
//   #21 UnloadModule; also that #9 without an address and #10 are as before, and that all of it is in a save state.
// Rules from ps2sdk (AFL-2.0): iop/system/modload/src/modload.c, iop/kernel/include/kerr.h.
// Build: ninja ps2iopmodloadtest (prints "iop modload: 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "ps2/disc.hpp"
#include "ps2/memory.hpp"
#include "ps2/state.hpp"

#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;

int failed = 0, checks = 0;
void check(bool ok, const char *message) {
    ++checks;
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message); }
}

constexpr std::uint32_t kImage = 0x200;
constexpr std::uint32_t kEntry = 0x20, kWord = 0x100, kTable = 0x110, kStub = 0x150;  // offsets in the image

// A module of kImage bytes with a relocation table. Started, it stores its own address (relocated) at `marker`, its argument count at
// marker + 4 and `value` at marker + 8, and returns `start`; called to stop (a negative count) it returns `stop`. It carries the export table
// of a library "modltest" and one import stub of it, neither registered by itself.
std::vector<std::uint8_t> module(std::uint32_t marker, std::uint16_t value, std::uint16_t start, std::uint16_t stop) {
    constexpr std::uint32_t kText = 0x100, kRel = kText + kImage, kSections = kRel + 24;
    std::vector<std::uint8_t> elf(kSections + 40);
    const auto put = [&](std::size_t at, auto v) { std::memcpy(elf.data() + at, &v, sizeof v); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(32, kSections); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(46, std::uint16_t{40}); put(48, std::uint16_t{1});
    put(52, 0x70000080u); put(56, 0x80u);                              // the iopmod record at file offset 0x80
    put(84, 1u); put(88, kText); put(100, kImage); put(104, kImage);   // the image
    put(0x84, kEntry);
    std::memcpy(elf.data() + 0x80 + 26, "made_up", 7);
    const std::uint32_t code[] = {
        0x3C080000u | (marker >> 16), 0x35080000u | (marker & 0xFFFFu),  // t0 = marker
        0x3C090000u, 0x8D290000u | kWord,                                // lui t1, %hi(word); lw t1, %lo(word)(t1): both relocated
        0xAD040004u, 0xAD090000u,                                        // sw a0, 4(t0); sw t1, 0(t0)
        0x340A0000u | value, 0xAD0A0008u,                                // ori t2, zero, value; sw t2, 8(t0)
        0x04800003u, 0x00000000u,                                        // bltz a0, stop; nop
        0x03E00008u, 0x34020000u | start,                                // jr ra; ori v0, zero, start
        0x03E00008u, 0x34020000u | stop,                                 // stop: jr ra; ori v0, zero, stop
    };
    std::memcpy(elf.data() + kText + kEntry, code, sizeof code);
    put(kText + kWord, kWord);                                           // a pointer to itself, relocated (R_MIPS_32)
    put(kText + kTable, 0x41C00000u); put(kText + kTable + 8, 0x101u); std::memcpy(elf.data() + kText + kTable + 12, "modltest", 8);
    put(kText + kTable + 20, 0u);
    put(kText + kStub, 0x41E00000u); put(kText + kStub + 8, 0x101u); std::memcpy(elf.data() + kText + kStub + 12, "modltest", 8);
    put(kText + kStub + 20, 0x03E00008u); put(kText + kStub + 24, 0x24000000u);
    put(kRel, kWord); put(kRel + 4, 2u);
    put(kRel + 8, kEntry + 8); put(kRel + 12, 5u); put(kRel + 16, kEntry + 12); put(kRel + 20, 6u);  // R_MIPS_HI16, R_MIPS_LO16
    put(kSections + 4, 9u); put(kSections + 16, kRel); put(kSections + 20, 24u);
    return elf;
}

// The caller: import stubs of modload and loadcore.
std::vector<std::uint8_t> importer(const std::vector<std::pair<const char *, std::vector<unsigned>>> &libraries) {
    std::vector<std::uint8_t> elf = module(0x7E0, 0, 2, 1);
    std::vector<std::uint8_t> image(elf.begin() + 0x100, elf.begin() + 0x100 + kImage);
    image.resize(0x800);
    std::memset(image.data() + kTable, 0, kImage - kTable);
    const auto put = [&](std::size_t at, std::uint32_t v) { std::memcpy(image.data() + at, &v, 4); };
    for (std::size_t t = 0; t < libraries.size(); ++t) {
        const std::size_t at = 0x200 + t * 0x100;
        put(at, 0x41E00000u); put(at + 8, 0x101u);
        std::memcpy(image.data() + at + 12, libraries[t].first, std::strlen(libraries[t].first));
        for (std::size_t i = 0; i < libraries[t].second.size(); ++i) {
            put(at + 0x14 + i * 8, 0x03E00008u);
            put(at + 0x18 + i * 8, 0x24000000u | libraries[t].second[i]);
        }
    }
    elf.resize(0x100);
    elf.insert(elf.end(), image.begin(), image.end());
    const std::uint32_t size = 0x800;
    std::memcpy(elf.data() + 100, &size, 4); std::memcpy(elf.data() + 104, &size, 4);
    std::memset(elf.data() + 46, 0, 4);  // no sections
    return elf;
}

std::map<std::string, std::map<unsigned, std::uint32_t>> g_hle;
std::uint32_t g_caller_pc = 0;

std::int32_t call(const char *library, unsigned index, std::vector<std::uint32_t> args) {
    iop::Cpu c{};
    c.r[29] = 0x1E000;
    c.r[31] = g_caller_pc;
    for (std::size_t i = 0; i < args.size() && i < 4; ++i) c.r[4 + i] = args[i];
    iop::call_hle(c, g_hle.at(library).at(index));
    return static_cast<std::int32_t>(c.r[2]);
}

// The answer of a call that makes its thread wait: made from a guest thread, which runs the import stub and stores what came back.
constexpr std::uint32_t kCode = 0x7000, kAnswer = 0x7100, kResult = 0x7104;
std::int32_t call_waiting(std::uint32_t stub, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2, std::uint32_t a3, std::uint32_t from) {
    iop::set_ram32(kAnswer, 0x5EED5EED);
    // where the call comes from decides which module it is (StopModule)
    const std::uint32_t code[] = {
        0x03E08021u, 0x27BDFFE0u, 0xAFA00010u,          // s0 = ra; sp -= 32; the fifth argument is 0
        0x0C000000u | (stub >> 2), 0u,                  // jal stub
        0x34080000u | kAnswer, 0xAD020000u,             // store the answer
        0x02000008u, 0x27BD0020u,                       // jr s0; sp += 32
    };
    for (std::size_t i = 0; i < std::size(code); ++i) iop::set_ram32(from + 4 * static_cast<std::uint32_t>(i), code[i]);
    const int t = kernel::create_thread(from, 0x800, 20, 0, 0x02000000u, 0);
    kernel::start_thread(t, a0, a1);
    kernel::Thread *thread = kernel::thread(t);
    thread->context.r[6] = a2;
    thread->context.r[7] = a3;
    iop::run(4'000'000);
    return static_cast<std::int32_t>(iop::ram32(kAnswer));
}

void put_module(std::uint32_t at, const std::vector<std::uint8_t> &elf) { std::memcpy(iop::g_ram + at, elf.data(), elf.size()); }
bool listed(int id) { return kernel::modules().count(id) != 0; }

}  // namespace

int main() {
    iop::reset();
    const int caller = iop::load_module_buffer(importer({{"modload", {8, 9, 10, 19, 20, 21, 28, 29}}, {"loadcore", {6, 7}}, {"sysmem", {4, 5, 8}}}), "caller.irx", "");
    check(caller > 0, "the calling module loads");
    if (caller <= 0) return 1;
    const std::uint32_t base = kernel::modules().at(caller).base;
    std::map<unsigned, std::uint32_t> stub;
    for (std::size_t t = 0; t < 3; ++t) {
        const std::uint32_t at = base + 0x200 + static_cast<std::uint32_t>(t) * 0x100;
        const std::string library = iop::ram_string(at + 12, 8);
        for (std::uint32_t i = at + 20; iop::ram32(i) >> 26 == iop::kHleOpcode; i += 8) {
            g_hle[library][iop::ram32(i + 4) & 0xFFFFu] = iop::ram32(i) & 0x03FFFFFFu;
            if (t == 0) stub[iop::ram32(i + 4) & 0xFFFFu] = i;
        }
    }
    iop::run(2'000'000);
    g_caller_pc = base + 0x700;
    const std::uint32_t caller_code = base + 0x700;

    constexpr std::uint32_t kBuffer = 0x180000, kMarker = 0x7F0;
    const std::int32_t free_before = call("sysmem", 8, {});
    put_module(kBuffer, module(kMarker, 0x1111, 2, 1));

    // ---- without an address nothing is new: the lowest free memory, a place of its own each time ----
    const std::uint32_t lowest = static_cast<std::uint32_t>(call("sysmem", 4, {0, 0x100, 0}));
    call("sysmem", 5, {lowest});
    const std::int32_t plain = call("modload", 9, {kBuffer, 0, 0});
    check(plain == caller + 1 && kernel::modules().at(plain).base == lowest, "#9 without an address: the next id, at the start of the lowest free block");
    const std::int32_t plain10 = call("modload", 10, {kBuffer});
    check(plain10 == plain + 1 && kernel::modules().at(plain10).base == lowest + 0x300, "#10: the same, behind it");
    check(iop::ram32(lowest + kWord) == lowest + kWord, "its words are relocated");
    check(call("modload", 21, {static_cast<std::uint32_t>(plain)}) == plain && call("modload", 21, {static_cast<std::uint32_t>(plain10)}) == plain10,
          "#21 unloads modules that were never started and gives back their id");
    check(!listed(plain) && !listed(plain10) && call("sysmem", 8, {}) == free_before, "they are gone and their memory is free");

    // ---- #28 AllocLoadMemory, #9 with a place ----
    check(call("modload", 28, {0, 0x400000, 0}) == 0, "#28 gives 0 for more than there is");
    const auto block = static_cast<std::uint32_t>(call("modload", 28, {0, 0x1000, 0}));
    check(block == lowest && free_before - call("sysmem", 8, {}) == 0x1000, "#28 gives a block like AllocSysMemory");
    const std::int32_t a = call("modload", 9, {kBuffer, block, 0x800});
    check(a > 0 && kernel::modules().at(a).base == block + 0x840, "#9 puts the module at block + offset + 0x40");
    check(iop::ram32(block + 0x840 + kWord) == block + 0x840 + kWord && kernel::modules().at(a).entry == block + 0x840 + kEntry, "with its words and entry for that address");
    check(free_before - call("sysmem", 8, {}) == 0x1000, "and takes no other memory");
    check(call("modload", 9, {kBuffer, block, 0x10}) == -217, "an offset below 0x20 is refused");
    check(call("modload", 9, {kBuffer, block, 0x408}) == -217, "an offset that is no multiple of 16 is refused");
    check(call("modload", 9, {kBuffer, block, 0x800}) == -205 && call("modload", 9, {kBuffer, block, 0x5D0}) == -205 && call("modload", 9, {kBuffer, block, 0xA30}) == -205,
          "a place that is taken, also in part, is refused");
    const std::int32_t below = call("modload", 9, {kBuffer, block, 0x5C0});
    const std::int32_t behind = call("modload", 9, {kBuffer, block, 1});
    check(below > 0 && kernel::modules().at(below).base == block + 0x600, "right below another module there is room");
    check(behind > 0 && kernel::modules().at(behind).base == block + 0xA80, "offset 1 puts it behind the last one");
    check(call("modload", 9, {kBuffer, 0x150000, 0x20}) == -400, "a block that did not come from #28 is refused");
    check(call("modload", 9, {0x1C0000, block, 0x20}) == -201, "a buffer that is no module is refused");
    const std::int32_t at_address = call("modload", 9, {kBuffer, 0x140000, 0});
    check(at_address > 0 && kernel::modules().at(at_address).base == 0x140030, "offset 0: into free memory at the address");
    check(call("modload", 9, {kBuffer, 0x140000, 0}) == -400, "offset 0: not into used memory");
    check(call("modload", 21, {static_cast<std::uint32_t>(at_address)}) == at_address && free_before - call("sysmem", 8, {}) == 0x1000, "unloaded, that memory is free");

    // ---- start, stop, unload ----
    check(call("modload", 29, {block}) == -205, "#29 keeps a block with modules in it");
    check(call("modload", 29, {0x140000}) == -1, "#29 knows only blocks of #28");
    const auto id = static_cast<std::uint32_t>(a);
    check(call_waiting(stub[20], id, 0, 0, kResult, caller_code) == -207, "#20 refuses a module that was not started");
    check(call_waiting(stub[8], id, 0, 0, 0, caller_code) == a, "the placed module starts");
    check(iop::ram32(kMarker) == block + 0x840 + kWord && iop::ram32(kMarker + 4) == 1 && iop::ram32(kMarker + 8) == 0x1111, "and runs its code, which finds its data");
    check(call_waiting(stub[8], id, 0, 0, 0, caller_code) == -206, "it does not start twice");
    check(call("modload", 21, {id}) == -210, "#21 refuses a module that runs");
    check(call_waiting(stub[20], 999, 0, 0, kResult, caller_code) == -202 && call("modload", 21, {999}) == -202, "#20 and #21 know no such module");
    check(call_waiting(stub[20], id, 0, 0, kResult, kCode) == -209, "#20 refuses a caller that is no module");
    check(call_waiting(stub[20], static_cast<std::uint32_t>(caller), 0, 0, kResult, caller_code) == -209, "a module cannot stop itself with #20");

    // its library is there until it goes, and is linked against
    check(call("loadcore", 6, {block + 0x840 + kTable}) == 0 && kernel::library_exists("modltest"), "the module registers its library");
    const std::int32_t client = call("modload", 9, {kBuffer, block, 0x200});
    check(client > 0 && iop::ram32(block + 0x240 + kStub + 20) == 0x08000000u, "a module placed after that is linked to it");
    check(call("modload", 21, {static_cast<std::uint32_t>(client)}) == client, "and can go again");

    // a save state in the middle, loaded into another program state
    ps2::state::Writer saved;
    saved.set_version(13);
    const std::int32_t free_saved = call("sysmem", 8, {});
    kernel::state(saved);
    const std::vector<std::uint8_t> ram(iop::g_ram, iop::g_ram + iop::kRamSize);

    iop::set_ram32(0x7200, 0x00796568u);  // "hey"
    check(call_waiting(stub[20], id, 4, 0x7200, kResult, caller_code) == a, "#20 stops it");
    check(iop::ram32(kResult) == 1 && iop::ram32(kMarker + 4) == 0xFFFFFFFEu, "its entry ran with minus the number of arguments, the result is stored");
    check(call_waiting(stub[20], id, 0, 0, kResult, caller_code) == -208, "it is stopped only once");
    check(call("modload", 21, {id}) == a && !listed(a), "#21 unloads the stopped module");
    check(!kernel::library_exists("modltest"), "its library goes with it");
    check(call("modload", 21, {id}) == -202, "and only once");

    // other code at the same place: the new code runs (decoded copies, blocks)
    put_module(kBuffer, module(kMarker, 0x2222, 0, 1));
    const std::int32_t b = call("modload", 9, {kBuffer, block, 0x800});
    check(b > 0 && b != a && kernel::modules().at(b).base == block + 0x840, "the place is free for another module");
    check(call_waiting(stub[8], static_cast<std::uint32_t>(b), 0, 0, 0, caller_code) == b && iop::ram32(kMarker + 8) == 0x2222, "the new module's code runs there");
    check(call_waiting(stub[20], static_cast<std::uint32_t>(b), 0, 0, kResult, caller_code) == -211 && call("modload", 21, {static_cast<std::uint32_t>(b)}) == -211,
          "a module that returned 0 cannot be removed");

    // a module that does not stay leaves its place at once; one that says no stays started
    put_module(kBuffer, module(kMarker, 0x3333, 1, 1));
    const std::int32_t gone = call("modload", 9, {kBuffer, block, 0x200});
    check(gone > 0 && call_waiting(stub[8], static_cast<std::uint32_t>(gone), 0, 0, 0, caller_code) == gone && !listed(gone), "a module that returns 1 leaves");
    put_module(kBuffer, module(kMarker, 0x4444, 2, 2));
    const std::int32_t stays = call("modload", 9, {kBuffer, block, 0x200});
    check(stays > 0 && call_waiting(stub[8], static_cast<std::uint32_t>(stays), 0, 0, 0, caller_code) == stays, "its place is free");
    check(call_waiting(stub[20], static_cast<std::uint32_t>(stays), 0, 0, kResult, caller_code) == -209 && iop::ram32(kResult) == 2, "a module may refuse to stop");
    check(call("modload", 21, {static_cast<std::uint32_t>(stays)}) == -210, "and then stays");

    // ---- the save state: the block, the flags and the modules are back ----
    ps2::state::Reader loaded(saved.out.data(), saved.out.size());
    loaded.set_version(13);
    std::memcpy(iop::g_ram, ram.data(), ram.size());
    kernel::state(loaded);
    check(listed(a) && !listed(b) && kernel::modules().at(a).id == a && kernel::library_exists("modltest"), "a loaded state has its modules and libraries");
    check(call("sysmem", 8, {}) == free_saved, "and as much free memory");
    check(call("modload", 29, {block}) == -205 && call("modload", 9, {kBuffer, block, 0x800}) == -205, "the block still knows its modules");
    check(call_waiting(stub[20], id, 0, 0, kResult, caller_code) == a && call("modload", 21, {id}) == a, "the module can be stopped and unloaded");
    check(call("modload", 21, {static_cast<std::uint32_t>(below)}) == below && call("modload", 21, {static_cast<std::uint32_t>(behind)}) == behind, "the others too");
    check(call("modload", 29, {block + 0x20000000u}) == 0 && call("modload", 29, {block}) == -1, "#29 frees the empty block, once");
    const auto again = static_cast<std::uint32_t>(call("modload", 28, {0, 0x1000, 0}));
    check(again == block && call("modload", 9, {kBuffer, again, 0x20}) > 0, "and it can be had and used again");

    // ---- #19 LoadModuleWithOption ----
    std::vector<std::uint8_t> file = module(kMarker, 0x5555, 2, 1);
    // a small ISO 9660 image with that one file
    constexpr std::uint32_t kSector = ps2::disc::kSector;
    std::vector<std::uint8_t> image(24 * kSector);
    const auto both = [&](std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) image[at + i] = image[at + 7 - i] = static_cast<std::uint8_t>(v >> (8 * i)); };
    const auto entry = [&](std::size_t at, const std::string &name, std::uint32_t sector, std::uint32_t size, bool directory) {
        const std::size_t length = (33 + name.size() + 1) & ~std::size_t{1};
        image[at] = static_cast<std::uint8_t>(length);
        both(at + 2, sector); both(at + 10, size);
        image[at + 25] = directory ? 2 : 0; image[at + 28] = image[at + 31] = 1;
        image[at + 32] = static_cast<std::uint8_t>(name.size());
        std::memcpy(image.data() + at + 33, name.data(), name.size());
        return at + length;
    };
    const std::size_t volume = 16 * kSector;
    image[volume] = 1; std::memcpy(&image[volume + 1], "CD001\1", 6);
    both(volume + 80, 24); image[volume + 120] = image[volume + 123] = image[volume + 124] = image[volume + 127] = 1;
    image[volume + 129] = 8; image[volume + 130] = 8;
    entry(volume + 156, std::string(1, '\0'), 20, kSector, true);
    image[volume + kSector] = 255; std::memcpy(&image[volume + kSector + 1], "CD001\1", 6);
    std::size_t at = entry(20 * kSector, std::string(1, '\0'), 20, kSector, true);
    at = entry(at, std::string(1, '\1'), 20, kSector, true);
    entry(at, "TEST.IRX;1", 21, static_cast<std::uint32_t>(file.size()), false);
    std::memcpy(&image[21 * kSector], file.data(), file.size());
    ps2::disc::open("modload-test.iso", image.size(), [&](std::uint64_t offset, void *out, std::size_t bytes) -> std::size_t {
        const std::size_t n = offset < image.size() ? std::min<std::size_t>(bytes, image.size() - offset) : 0;
        std::memcpy(out, image.data() + offset, n);
        return n;
    });
    constexpr std::uint32_t kName = 0x7300, kMissing = 0x7340, kOption = 0x7380;
    std::strcpy(reinterpret_cast<char *>(iop::ram_write(kName, 32)), "cdrom0:\\TEST.IRX;1");
    std::strcpy(reinterpret_cast<char *>(iop::ram_write(kMissing, 32)), "cdrom0:\\NOT.IRX;1");
    const auto option = [&](std::uint32_t position, std::uint32_t access, std::uint32_t addr, std::uint32_t offset) {
        std::memset(iop::ram_write(kOption, 32), 0, 32);
        iop::set_ram32(kOption, position | access << 8); iop::set_ram32(kOption + 4, addr); iop::set_ram32(kOption + 8, offset);
        return kOption;
    };
    const std::int32_t disc = call("modload", 19, {kName, option(2, 0x82, again, 0x600)});
    check(disc > 0 && kernel::modules().at(disc).base == again + 0x640, "#19 loads a file of the disc to its place in the block (the option word of Dirge of Cerberus)");
    check(disc > 0 && call_waiting(stub[8], static_cast<std::uint32_t>(disc), 0, 0, 0, caller_code) == disc && iop::ram32(kMarker + 8) == 0x5555, "and it starts");
    check(call("modload", 19, {kMissing, option(2, 1, again, 0x900)}) == -203, "#19: no such file");
    check(call("modload", 19, {kName, option(3, 1, again, 0x900)}) == -218 && call("modload", 19, {kName, option(2, 3, again, 0x900)}) == -219, "#19: a wrong position or access");
    check(call("modload", 19, {kName, option(2, 4, again, 0x600)}) == -205, "#19: a place that is taken");
    const std::int32_t high = call("modload", 19, {kName, option(1, 1, 0, 0)});
    check(high > 0 && kernel::modules().at(high).base > 0x1C0000, "#19: position 1 is the highest free memory");

    std::printf("iop modload: %d of %d checks failed\n", failed, checks);
    std::printf("iop modload: %d failed\n", failed);
    return failed ? 1 : 0;
}
