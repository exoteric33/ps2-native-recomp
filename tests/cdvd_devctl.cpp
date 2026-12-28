// No game data: devctl on "cdrom0:", from an IOP module (ioman #31) and from the EE (FILEIO call 23). The sound driver of a pachinko game
// (adm.irx) needs 0 from it when it starts and got -1 for every request. The requests and answers follow ps2sdk's cdrom_devctl (cdvdman.c,
// cdvd-ioctl.h, AFL-2.0). A synthetic module imports the calls; a guest thread shows that a request which starts the drive comes back only
// when the drive is done. Build: ninja ps2cdvddevctltest, run it (prints "cdvd devctl: N checks, 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/sif.hpp"
#include "ps2/memory.hpp"

#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace sif = ps2::sif;
namespace kernel = ps2::iop::kernel;

int failed = 0, checks = 0;
void check_eq(std::int64_t got, std::int64_t want, const std::string &message) {
    ++checks;
    if (got != want) { ++failed; std::printf("FAIL: %s (got %lld, want %lld)\n", message.c_str(), static_cast<long long>(got), static_cast<long long>(want)); }
}

// The module: cdvdman's imports, ioman's, and a thread that calls devctl. Offsets in the image, which sits at file 0x100.
constexpr std::uint32_t kRead = 0x14, kGetError = 0x1C, kSync = 0x24, kStatus = 0x2C, kStStat = 0x34, kStStart = 0x3C, kDevctl = 0x64, kThread = 0x100, kStart = 0x300;
constexpr std::uint32_t kStack = 0x18400, kName = 0x18000, kIn = 0x18100, kOut = 0x18140, kDone = 0x18180, kBuffer = 0x00180000;
constexpr std::uint32_t kUntouched = 0xA5A5A5A5u;

std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x500);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);
    put(84, 1u); put(88, 0x100u); put(100, 0x400u); put(104, 0x400u);
    put(0x84, kStart); put(0x8C, 0x400u);
    const auto table = [&](std::size_t at, const char *name, std::initializer_list<unsigned> functions) {
        put(at, 0x41E00000u); put(at + 8, 0x101u);
        std::memcpy(elf.data() + at + 12, name, std::strlen(name));
        at += 20;
        for (unsigned f : functions) { put(at, 0x03E00008u); put(at + 4, 0x24000000u | f); at += 8; }
    };
    table(0x100, "cdvdman", {6, 8, 11, 28, 60, 59});
    table(0x150, "ioman", {31});
    put(0x100 + kStart, 0x03E00008u);
    return elf;
}

std::uint32_t g_base = 0;
std::uint32_t call(std::uint32_t offset, std::uint32_t a0 = 0, std::uint32_t a1 = 0, std::uint32_t a2 = 0, std::uint32_t a3 = 0) {
    iop::Cpu c{};
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3; c.r[29] = kStack; c.r[31] = 0x1000;
    iop::call_hle(c, iop::ram32(g_base + offset) & 0x03FFFFFFu);
    return c.r[2];
}
void run_us(std::uint64_t us) { iop::run(us * 295); }

void name(const char *text) { std::memcpy(iop::g_ram + kName, text, std::strlen(text) + 1); }
std::int32_t devctl(std::uint32_t request, std::uint32_t in = 0) {
    iop::set_ram32(kIn, in);
    for (int i = 0; i < 4; ++i) iop::set_ram32(kOut + 4 * i, kUntouched);
    iop::set_ram32(kStack + 16, kOut);
    iop::set_ram32(kStack + 20, 4);
    return static_cast<std::int32_t>(call(kDevctl, kName, request, kIn, 4));
}
std::uint32_t out(int i = 0) { return iop::ram32(kOut + 4 * i); }

// Guest code that calls devctl(name, request, kIn, 4, kOut, 4) and writes the answer to kDone, then 1 to kDone + 4.
void write_request(std::uint32_t request) {
    const auto lui = [](std::uint32_t rt, std::uint32_t v) { return 0x3C000000u | rt << 16 | v >> 16; };
    const auto ori = [](std::uint32_t rt, std::uint32_t v) { return 0x34000000u | rt << 21 | rt << 16 | (v & 0xFFFFu); };
    const auto sw = [](std::uint32_t rt, std::uint32_t base, std::uint32_t off) { return 0xAC000000u | base << 21 | rt << 16 | off; };
    const std::uint32_t code[] = {
        0x27BDFFE0u, sw(31, 29, 28),                                               // addiu sp, -32; sw ra
        lui(4, kName), ori(4, kName), lui(5, request), ori(5, request), lui(6, kIn), ori(6, kIn), 0x24070004u,
        lui(8, kOut), ori(8, kOut), sw(8, 29, 16), sw(7, 29, 20),
        0x0C000000u | (g_base + kDevctl) >> 2, 0,                                   // jal devctl
        lui(8, kDone), ori(8, kDone), sw(2, 8, 0), 0x24090001u, sw(9, 8, 4),
        0x8FBF001Cu, 0x03E00008u, 0x27BD0020u};
    for (std::size_t i = 0; i < std::size(code); ++i) iop::set_ram32(g_base + kThread + 4 * static_cast<std::uint32_t>(i), code[i]);
}
void start_thread(std::uint32_t request, std::uint32_t in) {
    iop::set_ram32(kIn, in);
    iop::set_ram32(kOut, kUntouched);
    iop::set_ram32(kDone, kUntouched);
    iop::set_ram32(kDone + 4, 0);
    write_request(request);
    kernel::start_thread(kernel::create_thread(g_base + kThread, 0x1000, 20, 0, 0, 0), 0);
}

struct Command {
    const char *what;
    std::uint32_t request;
    std::uint64_t before, after;
};
constexpr Command kCommands[] = {{"seek", 0x4383, 300, 700}, {"standby", 0x4384, 300, 700}, {"stop", 0x4385, 160000, 170000}, {"pause", 0x4386, 300, 700}};

void from_the_iop() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "devctltest.irx", "");
    check_eq(id > 0, 1, "the module loads");
    if (id <= 0) return;
    g_base = kernel::modules().at(id).base;
    run_us(1000);
    name("cdrom0:");

    check_eq(devctl(0x430C), 0, "read clock");
    check_eq((out(0) & 0xFF) == 0 && out(0) != kUntouched && out(1) != kUntouched && out(2) == kUntouched, 1, "read clock: 8 bytes, the first is 0");
    check_eq(devctl(0x431F), 0, "disk type");
    check_eq(out(), 0x14, "disk type: a PS2 DVD");
    check_eq(devctl(0x4321, 2), 0, "tray check");
    check_eq(out(), 1, "tray check: 1 the first time");
    check_eq(devctl(0x4321, 2), 0, "tray check again");
    check_eq(out(), 0, "tray check: then 0");
    check_eq(devctl(0x4320), 0, "last error");
    check_eq(out(), 0, "last error: none");
    check_eq(devctl(0x4328), 0, "break with nothing running");
    check_eq(out(), kUntouched, "break: writes nothing");
    check_eq(devctl(0x4320), 0, "last error again");
    check_eq(out(), 1, "last error: aborted, the same as sceCdGetError");
    check_eq(call(kGetError), 1, "sceCdGetError");
    check_eq(devctl(0x4322), 0, "status");
    check_eq(out(), 0x0A, "status: paused");
    check_eq(call(kStatus), 0x0A, "status: the same as sceCdStatus");
    check_eq(devctl(0x4325, 1), 0, "disk ready");
    check_eq(out(), 2, "disk ready: complete");
    call(kRead, 2000, 8, kBuffer, 0);
    check_eq(devctl(0x4322), 0, "status during a read");
    check_eq(out(), 6, "status during a read: reading");
    check_eq(devctl(0x4325, 1), 0, "disk ready during a read");
    check_eq(out(), 6, "disk ready during a read: not ready");
    check_eq(devctl(0x4383, 100), -5, "a seek during a read fails");
    run_us(5000);
    check_eq(devctl(0x4389), 0, "dual layer");
    check_eq(out(), 0, "dual layer: one layer");
    for (const std::uint32_t r : {0x4324u, 0x4380u, 0x4381u, 0x4382u, 0x4387u, 0x4388u, 0x438Au, 0x438Cu, 0x438Du, 0x438Eu, 0x438Fu, 0x4390u, 0x4395u, 0x4397u}) {
        char what[40];
        std::snprintf(what, sizeof what, "request 0x%X", r);
        check_eq(devctl(r, 5), 0, what);
        check_eq(out(), kUntouched, std::string(what) + " writes nothing");
    }
    // stream init (sectors, banks, buffer): sceCdStStat then knows the buffer
    iop::set_ram32(kIn + 4, 4);
    iop::set_ram32(kIn + 8, kBuffer);
    check_eq(devctl(0x4327, 32), 0, "stream init");
    call(kStStart, 3000, 0);
    check_eq(call(kStStat), 32, "stream init reaches the stream of sceCdStStat");
    for (const std::uint32_t r : {0x1234u, 0x4326u, 0x4392u}) {
        check_eq(devctl(r), -5, "a request that is not done fails with EIO");
        check_eq(out(), kUntouched, "and writes nothing");
    }
    name("dev9x:");
    check_eq(devctl(0x4320), -1, "another device still gets -1");
    check_eq(out(), kUntouched, "and nothing written");
    name("cdrom0:");

    for (const Command &c : kCommands) {
        const std::string what = c.what;
        start_thread(c.request, 100);
        run_us(c.before);
        check_eq(iop::ram32(kDone + 4), 0, what + ": the thread waits while the drive works");
        check_eq(call(kSync, 1), 1, what + ": the drive is busy");
        run_us(c.after - c.before);
        check_eq(iop::ram32(kDone + 4), 1, what + ": comes back when it is done");
        check_eq(iop::ram32(kDone), 0, what + ": with 0");
        check_eq(call(kSync, 1), 0, what + ": the drive is free");
    }
    // Refused while another command runs: the thread gets -5 at once and does not wait.
    call(kRead, 2000, 8, kBuffer, 0);
    start_thread(0x4384, 0);
    run_us(300);
    check_eq(iop::ram32(kDone + 4), 1, "standby during a read comes back at once");
    check_eq(static_cast<std::int32_t>(iop::ram32(kDone)), -5, "with EIO");
    run_us(5000);
    // An interrupt handler (the module's code as a handler, run by call_guest): the command starts, the call does not sleep, and the thread that was
    // interrupted is not touched when the drive is done.
    start_thread(0x4385, 0);  // a thread that waits for a stop, 166 ms
    run_us(170000);
    check_eq(iop::ram32(kDone + 4), 1, "the stop before the interrupt is done");
    write_request(0x4384);
    iop::set_ram32(kDone, kUntouched);
    iop::set_ram32(kDone + 4, 0);
    kernel::call_guest(g_base + kThread);
    check_eq(iop::ram32(kDone + 4), 1, "in an interrupt handler the call does not wait");
    check_eq(iop::ram32(kDone), 0, "and answers 0: the command was accepted");
    check_eq(call(kSync, 1), 1, "the drive works on it");
    run_us(700);
    check_eq(call(kSync, 1), 0, "and is done with it later");
    call(kRead, 2000, 8, kBuffer, 0);  // 2.4 ms
    start_thread(0x4325, 0);
    run_us(1000);
    check_eq(iop::ram32(kDone + 4), 0, "disk ready, mode 0, waits for the read");
    run_us(2000);
    check_eq(iop::ram32(kDone + 4), 1, "disk ready, mode 0, comes back");
    check_eq(iop::ram32(kDone), 0, "with 0");
    check_eq(iop::ram32(kOut), 2, "and says complete");
}

// ---- the EE: FILEIO call 23 in the newer packet layout, after a reboot with IOPRP205.IMG (as in fileio_layouts.cpp) ----
constexpr std::uint32_t kXor = 0xACACACACu, kFileio = 0x80000001u;
constexpr std::uint32_t kList = 0x1E00000, kPacket = 0x1E00100, kRecv = 0x1E00300, kResult = 0x1E00800, kEeOut = 0x1E00900, kArgs = 0x1E01000;

void ee_call(std::uint32_t method, std::uint32_t size) {
    const std::uint32_t packet[14] = {56, 0, 0x8000000Au, 0, 0, 0, 0, 0, method, size, kRecv, 4, 0, kFileio ^ kXor};
    std::memcpy(ps2::g_ram + kPacket, packet, sizeof packet);
    const std::uint32_t list[8] = {kArgs, 0xDEADBEF0u, size, 0, kPacket, 0x0001E000u, sizeof packet, 0};
    std::memcpy(ps2::g_ram + kList, list, sizeof list);
    sif::set_dma(kList, 2);
    iop::run(4096);
}

std::int32_t ee_devctl(const char *device, std::uint32_t request, std::uint32_t in = 0) {
    std::memset(ps2::g_ram + kArgs, 0, 0x820);
    ps2::st32(kArgs, kResult);
    std::memcpy(ps2::g_ram + kArgs + 12, device, std::strlen(device));
    ps2::st32(kArgs + 0x40C, in);
    ps2::st32(kArgs + 0x80C, request);
    ps2::st32(kArgs + 0x810, 4);
    ps2::st32(kArgs + 0x814, kEeOut);
    ps2::st32(kArgs + 0x818, 4);
    for (int i = 0; i < 4; ++i) ps2::st32(kEeOut + 4 * i, kUntouched);
    ps2::st32(kResult + 16, kUntouched);
    ee_call(23, 0x820);
    return static_cast<std::int32_t>(ps2::ld32(kResult + 16));
}
std::uint32_t ee_out(int i = 0) { return ps2::ld32(kEeOut + 4 * i); }

void from_the_ee() {
    iop::reset();
    constexpr std::uint32_t kReboot = 0x00120000, kRebootList = 0x00121000, kBootEnd = 0x40000;
    const char arg[] = "rom0:UDNL IOPRP205.IMG";
    std::memset(ps2::g_ram + kReboot, 0, 104);
    ps2::st32(kReboot, 104); ps2::st32(kReboot + 8, 0x80000003u); ps2::st32(kReboot + 16, sizeof arg - 1);
    std::memcpy(ps2::g_ram + kReboot + 24, arg, sizeof arg - 1);
    sif::set_reg(0x80000000u, 0);
    const std::uint32_t to = sif::get_reg(0x80000000u);
    sif::set_reg(4, kBootEnd);
    ps2::st32(kRebootList, kReboot); ps2::st32(kRebootList + 4, to); ps2::st32(kRebootList + 8, 104); ps2::st32(kRebootList + 12, 0);
    sif::set_dma(kRebootList, 1);
    iop::run(4096);
    ps2::st32(kArgs, kResult);
    ee_call(255, 16);

    check_eq(ee_devctl("cdrom0:", 0x4322), 0, "EE: status");
    check_eq(ee_out(), 0x0A, "EE: status, paused, as before");
    check_eq(ee_devctl("cdrom0:", 0x4325, 1), 0, "EE: disk ready");
    check_eq(ee_out(), 2, "EE: disk ready, as before");
    check_eq(ee_devctl("cdrom0:", 0x4320), 0, "EE: last error");
    check_eq(ee_out(), 0, "EE: last error, none, as before");
    check_eq(ee_devctl("cdrom0:", 0x430C), 0, "EE: clock");
    check_eq((ee_out(0) & 0xFF) == 0 && ee_out(0) != kUntouched && ee_out(1) != kUntouched && ee_out(2) == kUntouched, 1, "EE: clock, 8 bytes");
    check_eq(ee_devctl("cdrom0:", 0x431F), 0, "EE: disk type");
    check_eq(ee_out(), 0x14, "EE: disk type, a PS2 DVD");
    check_eq(ee_devctl("cdrom0:", 0x4381), 0, "EE: speed for streams");
    check_eq(ee_out(), kUntouched, "EE: speed for streams writes nothing");
    check_eq(ee_devctl("cdrom0:", 0x1234), -5, "EE: an unknown request fails with EIO");
    check_eq(ee_out(), kUntouched, "EE: and writes nothing");
    check_eq(ee_devctl("dev9x:", 0x4402), -19, "EE: another device, no such device, as before");
}
}  // namespace

int main() {
    from_the_iop();
    from_the_ee();
    std::printf("cdvd devctl: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
