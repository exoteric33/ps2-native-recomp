// No game data: the test switch PS2_CD_SEEK_MS=<n> (runtime/src/iop/cdvd.cpp, public issues 258 and 283) also holds for the EE's disc reads
// (cdvdfsv's N command 1): a read that does not go on where the last one ended takes n ms longer, one that does is as quick as without
// the switch. The servers are the runtime's own; there is no disc image, so a read fills its buffer with zeros. The EE side is played by
// hand (sceSifCallRpc's two transfers, the end packets taken as the EE's SIF interrupt handler takes them), as in sif_held_calls.cpp.
// The switch is read once per process: run `ps2cdvdeeseektest` (switch at 20 ms) and `ps2cdvdeeseektest off` (no switch: both reads
// end within 2 ms). Build: ninja ps2cdvdeeseektest. Each run prints "EE disc seek switch (...): 0 failed".
#include "iop/iop.hpp"
#include "iop/sif.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace sif = ps2::sif;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) {
        ++failed;
        std::printf("FAIL: %s\n", message);
    }
}

constexpr std::uint32_t kXor = 0xACACACACu, kCmdBuffer = 0x0001E000u, kRpcRecvAddr = 0xDEADBEF0u;
constexpr std::uint32_t kNcmd = 0x80000595u;
constexpr std::uint32_t kList = 0x1E00000, kSetRecv = 0x1E00100, kRecvBuf = 0x1E00800;
// Per call: client struct, call packet, send data, receive buffer. Reads go to their own sector buffers.
constexpr std::uint32_t kClient[2] = {0x1E01000, 0x1E01040};
constexpr std::uint32_t kPacket[2] = {0x1E01200, 0x1E01240};
constexpr std::uint32_t kData[2] = {0x1E01400, 0x1E01500};
constexpr std::uint32_t kRecv[2] = {0x1E01900, 0x1E01940};
constexpr std::uint32_t kSectors1 = 0x1E10000, kSectors2 = 0x1E20000;
enum { kRead1, kRead2 };

std::uint32_t rd(std::uint32_t a) {
    std::uint32_t v;
    std::memcpy(&v, ps2::g_ram + a, 4);
    return v;
}
void wr(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + a, &v, 4); }

void set_receive_buffer() {
    const std::uint32_t set_recv[6] = {24, 0, 0x80000002u, 0, kRecvBuf, 0};
    std::memcpy(ps2::g_ram + kSetRecv, set_recv, sizeof set_recv);
    const std::uint32_t list[4] = {kSetRecv, kCmdBuffer, sizeof set_recv, 0};
    std::memcpy(ps2::g_ram + kList, list, sizeof list);
    sif::set_dma(kList, 1);
}

// sceSifCallRpc of call `i`: the send data goes to the server's buffer, then the call packet; one sceSifSetDma with both.
void call(int i, std::uint32_t server, std::uint32_t function, std::uint32_t send_size) {
    wr(kClient[i] + 0, kPacket[i]);
    wr(kClient[i] + 4, 0x40u + i);
    wr(kClient[i] + 8, 0xFFFFFFFFu);
    wr(kRecv[i], 0xEEEEEEEEu);
    const std::uint32_t words[14] = {56, 0, 0x8000000Au, 0, 0, kPacket[i], 0x40u + i, kClient[i], function, send_size, kRecv[i], 4, 1, server ^ kXor};
    std::memcpy(ps2::g_ram + kPacket[i], words, sizeof words);
    const std::uint32_t list[8] = {kData[i], kRpcRecvAddr, send_size ? send_size : 16u, 0, kPacket[i], kCmdBuffer, sizeof words, 0};
    std::memcpy(ps2::g_ram + kList, list, sizeof list);
    sif::set_dma(kList, 2);
}

void read_call(int i, std::uint32_t sector, std::uint32_t buffer) {
    std::memset(ps2::g_ram + kData[i], 0, 0x40);
    wr(kData[i] + 0, sector);
    wr(kData[i] + 4, 1);  // one sector: 0.6 ms
    wr(kData[i] + 8, buffer);
    std::memset(ps2::g_ram + buffer, 0xAA, 2048);
    call(i, kNcmd, 0x01, 24);
}

// The calls whose end came, in order.
std::vector<int> g_ends;

int call_of_client(std::uint32_t client) {
    for (int i = 0; i < 2; ++i)
        if (client == kClient[i]) return i;
    return -1;
}

// Runs the IOP for `usec` and takes every end packet that arrives meanwhile, as the EE's SIF interrupt does.
void run_us(int usec) {
    for (int t = 0; t < usec; t += 10) {
        iop::run(295 * 10);  // EE cycles: the IOP clock is 1/8 of the EE's 294.912 MHz
        if (rd(kRecvBuf) != 0) {
            const std::uint32_t cid = rd(kRecvBuf + 8), client = rd(kRecvBuf + 28);
            wr(kRecvBuf, 0);
            sif::packet_processed();
            if (cid == 0x80000008u) g_ends.push_back(call_of_client(client));
        }
    }
}

bool ends_are(int only) { return g_ends.size() == 1 && g_ends[0] == only; }
}  // namespace

int main(int argc, char **argv) {
    const bool on = !(argc > 1 && std::strcmp(argv[1], "off") == 0);
#ifdef _WIN32
    _putenv_s("PS2_CD_SEEK_MS", on ? "20" : "");
#else
    on ? setenv("PS2_CD_SEEK_MS", "20", 1) : unsetenv("PS2_CD_SEEK_MS");
#endif
    iop::reset();
    set_receive_buffer();
    read_call(kRead1, 100, kSectors1);
    if (on) {
        run_us(5000);
        check(g_ends.empty(), "a read somewhere else has not ended after 5 ms");
        run_us(17000);
        check(ends_are(kRead1), "it has ended after 22 ms");
    } else {
        run_us(2000);
        check(ends_are(kRead1), "without the switch the read has ended after 2 ms");
    }
    g_ends.clear();
    read_call(kRead2, 101, kSectors2);
    run_us(2000);
    check(ends_are(kRead2), "a read that goes on where the last one ended takes 0.6 ms");
    std::printf("EE disc seek switch (%s): %d failed\n", on ? "20 ms" : "off", failed);
    return failed ? 1 : 0;
}
