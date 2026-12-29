// No game data: what the stop log says about a driver that never answers. An IOP program registers an RPC server whose function only
// loops on DelayThread; the EE sends two calls. The first never returns, the second waits in the queue. iop::dump() and sif::dump()
// must name the loop (return address with its module), the delay it asked for, the running call and the queued one.
// The EE side is played by hand (sceSifCallRpc's two transfers), as in sif_held_calls.cpp.
// Build: ninja ps2iopwaitlogtest, run build/.../ps2iopwaitlogtest (prints "iop wait log: 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/sif.hpp"
#include "ps2/memory.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;
namespace sif = ps2::sif;
using u32 = std::uint32_t;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) {
        ++failed;
        std::printf("FAIL: %s\n", message);
    }
}

// The module's imports: library, then the function numbers in the order of their stubs.
struct Imports {
    const char *library;
    std::vector<unsigned> functions;
};
const std::vector<Imports> kImports = {{"thbase", {20, 33}}, {"sifcmd", {17, 19, 22}}};
constexpr u32 kServerId = 0x12345678u, kStartCode = 0x300u, kFunction = 0x380u, kQueue = 0x3C0u, kServer = 0x400u, kBuffer = 0x480u;
constexpr u32 kLoopReturn = kFunction + 8, kAsked = 16666;

std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x700);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);                              // the iopmod record at file offset 0x80
    put(84, 1u); put(88, 0x100u); put(100, 0x600u); put(104, 0x600u);  // the loaded image: file 0x100, 0x600 bytes
    put(0x84, 0x2E0u);                                                 // entry of the module start
    std::size_t at = 0x100;
    for (const Imports &i : kImports) {
        put(at, 0x41E00000u); put(at + 8, 0x101u);
        std::memcpy(elf.data() + at + 12, i.library, std::strlen(i.library));
        for (std::size_t n = 0; n < i.functions.size(); ++n) {
            put(at + 20 + n * 8, 0x03E00008u);
            put(at + 24 + n * 8, 0x24000000u | i.functions[n]);
        }
        at += 20 + i.functions.size() * 8 + 8;
    }
    put(0x100 + 0x2E0, 0x03E00008u);  // jr ra; nop
    return elf;
}

u32 g_base = 0;

// Where the program calls a function of an import table.
u32 stub(const char *library, unsigned function) {
    u32 at = g_base;
    for (const Imports &i : kImports) {
        for (std::size_t n = 0; n < i.functions.size(); ++n)
            if (!std::strcmp(i.library, library) && i.functions[n] == function) return at + 20 + static_cast<u32>(n) * 8;
        at += 20 + static_cast<u32>(i.functions.size()) * 8 + 8;
    }
    return 0;
}

u32 jal(u32 to) { return 0x0C000000u | ((to >> 2) & 0x03FFFFFFu); }
// addiu reg, zero/base... as two instructions: lui + ori
void li(std::vector<u32> &code, unsigned reg, u32 value) {
    code.push_back(0x3C000000u | (reg << 16) | (value >> 16));
    code.push_back(0x34000000u | (reg << 21) | (reg << 16) | (value & 0xFFFFu));
}
void write_code(u32 at, const std::vector<u32> &code) {
    for (std::size_t i = 0; i < code.size(); ++i) iop::set_ram32(at + static_cast<u32>(i) * 4, code[i]);
}

// GetThreadId, sceSifSetRpcQueue, sceSifRegisterRpc, sceSifRpcLoop
void write_program() {
    std::vector<u32> c;
    c.push_back(jal(stub("thbase", 20))); c.push_back(0);
    li(c, 4, g_base + kQueue);
    c.push_back(jal(stub("sifcmd", 19))); c.push_back(0x00402821u);  // delay slot: a1 = v0
    li(c, 4, g_base + kServer);
    li(c, 5, kServerId);
    li(c, 6, g_base + kFunction);
    li(c, 7, g_base + kBuffer);
    c.push_back(0xAFA00010u);  // sw zero, 0x10(sp): no cancel function
    c.push_back(0xAFA00014u);  // sw zero, 0x14(sp)
    li(c, 8, g_base + kQueue);
    c.push_back(jal(stub("sifcmd", 17))); c.push_back(0xAFA80018u);  // delay slot: sw t0, 0x18(sp): the queue
    li(c, 4, g_base + kQueue);
    c.push_back(jal(stub("sifcmd", 22))); c.push_back(0);
    write_code(g_base + kStartCode, c);
    // The server function: for ever DelayThread(16666).
    write_code(g_base + kFunction, {jal(stub("thbase", 33)), 0x24040000u | kAsked, 0x08000000u | ((g_base + kFunction) >> 2 & 0x03FFFFFFu), 0});
}

constexpr u32 kCmdBuffer = 0x0001E000u, kList = 0x1E00000, kClient = 0x1E01000, kPacket = 0x1E01200, kData = 0x1E01400, kRecv = 0x1E01900;

// sceSifCallRpc of call `i` to a server of a module, whose endpoint is the server data's address.
void call(int i, u32 function) {
    const u32 client = kClient + 0x40 * i, packet = kPacket + 0x40 * i;
    const u32 words[14] = {56, 0, 0x8000000Au, 0, 0, packet, 0x40u + i, client, function, 16, kRecv, 4, 1, g_base + kServer};
    std::memcpy(ps2::g_ram + packet, words, sizeof words);
    const u32 list[8] = {kData, 0xDEADBEF0u, 16, 0, packet, kCmdBuffer, sizeof words, 0};
    std::memcpy(ps2::g_ram + kList, list, sizeof list);
    sif::set_dma(kList, 2);
}

void run_us(int usec) { iop::run(std::uint64_t{295} * usec); }  // EE cycles

std::string dumps() {
    const char *path = "iop_wait_log.tmp";
    std::fflush(stderr);
    if (!std::freopen(path, "wb", stderr)) return {};
    iop::dump();
    sif::dump();
    std::fflush(stderr);
    std::string out;
    if (std::FILE *f = std::fopen(path, "rb")) {
        char b[4096];
        for (std::size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;) out.append(b, n);
        std::fclose(f);
    }
    return out;
}
}  // namespace

int main() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "testsnd.irx", "");
    if (id <= 0) {
        std::printf("the synthetic module does not load\n");
        return 1;
    }
    g_base = kernel::modules().at(id).base;
    run_us(1000);
    write_program();
    const int thread = kernel::create_thread(g_base + kStartCode, 0x1000, 32, 0, 0, 0);
    kernel::start_thread(thread, 0);
    run_us(1000);
    call(0, 5);
    run_us(1000);
    call(1, 7);
    run_us(1000);

    const std::string log = dumps();
    std::printf("%s", log.c_str());
    char want[200];
    const auto has = [&](const char *message) { check(log.find(want) != std::string::npos, message); };
    std::snprintf(want, sizeof want, "(waits out a delay (DelayThread)), ra 0x%08X (%s+0x%X), asked %u us, runs call fn 5 of server 0x%08X",
                  g_base + kLoopReturn, kernel::modules().at(id).name.c_str(), kLoopReturn, kAsked, kServerId);
    has("the thread's line names the loop, the delay and the running call");
    std::snprintf(want, sizeof want, "has 1 requests: server 0x%08X fn 7\n", kServerId);
    has("the queue's line names the waiting call");
    std::snprintf(want, sizeof want, "call fn 5 is waiting for its reply (server 0x%08X)", kServerId);
    has("the held call's line names the server");

    std::printf("iop wait log: %d failed\n", failed);
    std::remove("iop_wait_log.tmp");
    return failed ? 1 : 0;
}
