// No game data: an IOP module's sceSifCallRpc (sifcmd #16) to an EE server that was registered without a receive buffer. The bind
// reply hands back that server's buff, 0, and the console sends the call's data to EE address 0 all the same and delivers the call
// (sceSifCallRpc passes cd->buff to sceSifSendCmd as it is; ps2sdk sifrpc.c, AFL-2.0). The runner refused such a call ("reject"), so
// the caller never got its answer: Rayman Revolution's sound driver UBISOUND makes one at start (public issue 256, no sound at all).
// Checked here: a bound client with buff 0 sends the call packet and its data lands at EE address 0 (said once in the log, not per
// call); a client with a real buffer works as before; a client that was never bound (no server, no buffer) is still refused and
// sends nothing; a buffer that would reach past the end of EE memory is still refused.
// The IOP side is a synthetic module importing sifcmd #16; the EE side takes the packets as the bind test does (tests/sif_bind_wait.cpp).
// Build: ninja ps2sifcallnobuftest, run build/.../ps2sifcallnobuftest (prints "SIF call without EE buffer: 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/sif.hpp"
#include "ps2/memory.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;
namespace sif = ps2::sif;

int failed = 0;
void check(bool ok, const char *message) {
    // stdout: stderr is redirected into the capture file while the checks run
    if (!ok) { ++failed; std::printf("FAIL: %s\n", message); }
}

// IOP memory of the test: the caller's stack, its client structure (SifRpcClientData_t, 40 bytes) and the data it sends.
constexpr std::uint32_t kStack = 0x18400, kClient = 0x18000, kSend = 0x18100;
// EE memory: the DMA list and packet that tell the IOP where its packets go, and that receive buffer.
constexpr std::uint32_t kCmdBuffer = 0x0001E000u, kList = 0x1E00000, kSetRecv = 0x1E00100, kRecvBuf = 0x1E00800, kEeBuffer = 0x1E01000;
constexpr std::uint32_t kServer = 0x00123450u, kFn = 0x30000u;

std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x1A0);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);
    put(84, 1u); put(88, 0x100u); put(100, 0xA0u); put(104, 0xA0u);
    put(0x84, 0x80u); put(0x8C, 0xA0u);                                     // entry +0x80, text size
    put(0x100, 0x41E00000u); put(0x108, 0x101u);                            // import table of sifcmd 1.1
    std::memcpy(elf.data() + 0x10C, "sifcmd", 6);
    put(0x114, 0x03E00008u); put(0x118, 0x24000000u | 16u);                 // #16 sceSifCallRpc
    put(0x11C, 0u); put(0x120, 0u);
    put(0x180, 0x03E00008u);                                                 // module start (+0x80): jr ra; nop
    return elf;
}

std::uint32_t g_base = 0;

std::uint32_t ee32(std::uint32_t a) {
    std::uint32_t v;
    std::memcpy(&v, ps2::g_ram + a, 4);
    return v;
}

void send_packet(std::uint32_t packet, std::uint32_t size) {
    const std::uint32_t list[4] = {packet, kCmdBuffer, size, 0};
    std::memcpy(ps2::g_ram + kList, list, sizeof list);
    sif::set_dma(kList, 1);
}

// Where the IOP's packets land in EE memory (command 0x80000002, as sceSifInitCmd sends it).
void set_receive_buffer() {
    const std::uint32_t set_recv[6] = {24, 0, 0x80000002u, 0, kRecvBuf, 0};
    std::memcpy(ps2::g_ram + kSetRecv, set_recv, sizeof set_recv);
    send_packet(kSetRecv, sizeof set_recv);
}

// The client as a bind reply leaves it: the EE server's data pointer at +36, its receive buffer at +20.
void client(std::uint32_t server, std::uint32_t buff) {
    for (std::uint32_t i = 0; i < 40; i += 4) iop::write32(kClient + i, 0);
    iop::write32(kClient + 36, server);
    iop::write32(kClient + 20, buff);
}

// sceSifCallRpc(client, kFn, nowait, kSend, 12, 0, 0, 0, 0) from a module, as UBISOUND's call looks in the tester's log.
std::uint32_t call_rpc() {
    const std::uint32_t data[3] = {0x11111111u, 0x22222222u, 0x33333333u};
    for (std::uint32_t i = 0; i < 3; ++i) iop::write32(kSend + i * 4, data[i]);
    const std::uint32_t stack_args[5] = {12, 0, 0, 0, 0};  // send size, receive buffer, receive size, end function, its argument
    for (std::uint32_t i = 0; i < 5; ++i) iop::write32(kStack + 16 + i * 4, stack_args[i]);
    iop::Cpu c{};
    c.r[4] = kClient; c.r[5] = kFn; c.r[6] = 1; c.r[7] = kSend; c.r[29] = kStack; c.r[31] = 0x1000;
    iop::call_hle(c, iop::ram32(g_base + 0x14) & 0x03FFFFFFu);
    return c.r[2];
}

// The call packet that reached the EE's receive buffer (taken as the EE's SIF handler takes it), or false.
bool took_call(std::uint32_t &fn, std::uint32_t &size, std::uint32_t &server) {
    for (int i = 0; i < 8 && ee32(kRecvBuf + 8) != 0x8000000Au; ++i) sif::pump();
    if (ee32(kRecvBuf + 8) != 0x8000000Au) return false;
    fn = ee32(kRecvBuf + 32);
    size = ee32(kRecvBuf + 36);
    server = ee32(kRecvBuf + 52);
    std::memset(ps2::g_ram + kRecvBuf, 0, 64);
    sif::packet_processed();
    return true;
}

std::size_t count(const std::string &text, const std::string &what) {
    std::size_t n = 0;
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}
}  // namespace

int main() {
    const std::filesystem::path capture = std::filesystem::temp_directory_path() / "ps2-sif-call-nobuf-test.txt";
    if (!std::freopen(capture.string().c_str(), "w", stderr)) {
        std::printf("cannot open %s\n", capture.string().c_str());
        return 1;
    }
    iop::reset();
    set_receive_buffer();
    const int id = iop::load_module_buffer(module(), "driver.irx", "");
    check(id > 0, "the synthetic IOP module loads");
    if (id <= 0) { std::printf("SIF call without EE buffer: %d failed\n", failed); return 1; }
    g_base = kernel::modules().at(id).base;
    check(iop::ram32(g_base + 0x14) >> 26 == iop::kHleOpcode, "its import links to sifcmd #16 in the runner");
    std::memset(ps2::g_ram + kRecvBuf, 0, 64);

    std::uint32_t fn = 0, size = 0, server = 0;

    // 1. Bound, EE server without a receive buffer: the call goes out, the data lands at EE address 0.
    std::memset(ps2::g_ram, 0, 16);
    client(kServer, 0);
    check(call_rpc() == 0, "a call to a server without a receive buffer is accepted");
    check(took_call(fn, size, server), "its call packet reaches the EE");
    check(fn == kFn && size == 12 && server == kServer, "the packet carries the function, the size and the server");
    check(ee32(0) == 0x11111111u && ee32(4) == 0x22222222u && ee32(8) == 0x33333333u, "the data lands at EE address 0, as the console's DMA puts it");
    check(ee32(12) == 0, "nothing past the 12 bytes is written");

    // 2. The same client again: delivered again, and the log says it once only.
    std::memset(ps2::g_ram, 0, 16);
    check(call_rpc() == 0 && took_call(fn, size, server) && ee32(0) == 0x11111111u, "a second call is delivered the same way");

    // 3. A client with a real buffer: as before.
    client(kServer, kEeBuffer);
    std::memset(ps2::g_ram + kEeBuffer, 0, 16);
    std::memset(ps2::g_ram, 0, 16);
    check(call_rpc() == 0 && took_call(fn, size, server), "a call to a server with a buffer is delivered");
    check(ee32(kEeBuffer) == 0x11111111u && ee32(kEeBuffer + 8) == 0x33333333u, "its data goes into the server's buffer");
    check(ee32(0) == 0, "and not to EE address 0");

    // 4. A client that was never bound (no server, no buffer): still refused, nothing sent, nothing written.
    client(0, 0);
    std::memset(ps2::g_ram, 0, 16);
    check(call_rpc() == static_cast<std::uint32_t>(-1), "a call on a client that was never bound is refused");
    check(!took_call(fn, size, server), "it sends no packet");
    check(ee32(0) == 0, "it writes nothing to EE memory");

    // 5. A buffer that reaches past the end of EE memory: still refused.
    client(kServer, ps2::kRamSize - 8);
    check(call_rpc() == static_cast<std::uint32_t>(-1), "a buffer past the end of EE memory is refused");
    check(!took_call(fn, size, server), "it sends no packet either");

    std::fflush(stderr);
    std::ostringstream text;
    text << std::ifstream(capture).rdbuf();
    const std::string log = text.str();
    check(count(log, "has no receive buffer; the 12 bytes go to EE address 0") == 1, "the log says it once per client, not per call");
    check(count(log, "[sif:iop-rpc] reject") == 2, "the two refused calls are logged");

    std::printf("SIF call without EE buffer: %d failed\n", failed);
    return failed ? 1 : 0;
}
