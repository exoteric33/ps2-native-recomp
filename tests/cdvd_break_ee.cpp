// No game data: the EE's sceCdBreak and sceCdGetError (cdvdfsv's S commands 0x16 and 4 on server 0x80000593) and the drive they share with the
// IOP's own library (issue #313, NeoGeo Battle Coliseum: pressing Start calls sceCdBreak until sceCdGetError says 1, aborted, and it always
// said 0). After ps2sdk's cdvdman.c and cdvdfsv.c (AFL-2.0): a break always sets the error, also with nothing running; a read it breaks
// off leaves the memory alone but still gets its end; the next command to the drive clears the error; the stream's sectors are in the IOP's
// buffer already and still arrive. There is no disc image, so a read fills its buffer with zeros. The EE side is played by hand, as in
// sif_held_calls.cpp. Build: ninja ps2cdvdbreaktest, run it (prints "cdvd break from the EE: 0 failed").
#include "iop/iop.hpp"
#include "iop/sif.hpp"
#include "ps2/memory.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <cstdio>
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
constexpr std::uint32_t kNcmd = 0x80000595u, kScmd = 0x80000593u;
constexpr std::uint32_t kList = 0x1E00000, kSetRecv = 0x1E00100, kRecvBuf = 0x1E00800;
// Per call: client struct, call packet, send data, receive buffer. Reads go to their own sector buffers.
constexpr std::uint32_t kClient[4] = {0x1E01000, 0x1E01040, 0x1E01080, 0x1E010C0};
constexpr std::uint32_t kPacket[4] = {0x1E01200, 0x1E01240, 0x1E01280, 0x1E012C0};
constexpr std::uint32_t kData[4] = {0x1E01400, 0x1E01500, 0x1E01600, 0x1E01700};
constexpr std::uint32_t kRecv[4] = {0x1E01900, 0x1E01940, 0x1E01980, 0x1E019C0};
constexpr std::uint32_t kSectors1 = 0x1E10000, kIopBuffer = 0x00180000;

std::uint32_t rd(std::uint32_t a) {
    std::uint32_t v;
    std::memcpy(&v, ps2::g_ram + a, 4);
    return v;
}
void wr(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + a, &v, 4); }

struct MemoryStream : ps2::state::Stream {
    std::vector<std::uint8_t> data;
    std::size_t at = 0;
    explicit MemoryStream(bool saving, std::uint32_t version) : Stream(saving) { set_version(version); }
    void bytes(void *p, std::size_t n) override {
        if (saving()) {
            data.insert(data.end(), static_cast<std::uint8_t *>(p), static_cast<std::uint8_t *>(p) + n);
            return;
        }
        std::memcpy(p, data.data() + at, n);
        at += n;
    }
};

// What a state of the whole machine holds of the two sides that matter here (system.cpp machine_state: the IOP, then the SIF).
void save_or_load(ps2::state::Stream &s) {
    iop::state(s);
    sif::state(s);
}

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

// A disc read of 4 sectors (1.2 ms). Function 1 is sceCdRead, 0xD sceCdReadIOPm, 9 a stream call (`command` 2: sceCdStRead).
void read_call(std::uint32_t function, std::uint32_t command = 0) {
    std::memset(ps2::g_ram + kData[0], 0, 0x40);
    wr(kData[0] + 0, 100);
    wr(kData[0] + 4, 4);
    wr(kData[0] + 8, function == 0x0D ? kIopBuffer : kSectors1);
    wr(kData[0] + 12, command);
    std::memset(ps2::g_ram + kSectors1, 0xAA, 4 * 2048);
    std::memset(iop::g_ram + kIopBuffer, 0xAA, 4 * 2048);
    call(0, kNcmd, function, 24);
}

int g_read_ends = 0;

// Runs the IOP for `usec` and takes every end packet that arrives meanwhile, as the EE's SIF interrupt does.
void run_us(int usec) {
    for (int t = 0; t < usec; t += 10) {
        iop::run(295 * 10);
        if (rd(kRecvBuf) != 0) {
            const std::uint32_t cid = rd(kRecvBuf + 8), client = rd(kRecvBuf + 28);
            wr(kRecvBuf, 0);
            sif::packet_processed();
            if (cid == 0x80000008u && client == kClient[0]) ++g_read_ends;
        }
    }
}

std::uint32_t scmd(std::uint32_t function) {
    call(1, kScmd, function, 0);
    run_us(200);
    return rd(kRecv[1]);
}
std::uint32_t get_error() { return scmd(0x04); }
std::uint32_t cd_break() { return scmd(0x16); }

// 0: untouched, 1: the sectors are there, 2: a part
int sectors(const std::uint8_t *at) {
    std::size_t zero = 0;
    for (std::size_t k = 0; k < 4 * 2048; ++k) zero += at[k] == 0;
    return zero == 0 ? 0 : zero == 4 * 2048 ? 1 : 2;
}
const std::uint8_t *ee_buffer() { return ps2::g_ram + kSectors1; }
const std::uint8_t *iop_buffer() { return iop::g_ram + kIopBuffer; }

void start() {
    iop::reset();
    set_receive_buffer();
    g_read_ends = 0;
}

void broken(std::uint32_t function, const std::uint8_t *buffer, const char *what) {
    char text[160];
    const auto say = [&](bool ok, const char *message) {
        std::snprintf(text, sizeof text, "%s: %s", what, message);
        check(ok, text);
    };
    start();
    read_call(function);
    run_us(100);
    say(get_error() == 0, "no error while it runs");
    say(cd_break() == 1, "sceCdBreak answers 1");
    say(get_error() == 1, "sceCdGetError says 1 (aborted) at once");
    say(g_read_ends == 0, "the read has not ended yet");
    MemoryStream out(true, 13);
    save_or_load(out);
    for (int round = 0; round < 2; ++round) {
        if (round) {
            start();
            MemoryStream in(false, 13);
            in.data = out.data;
            save_or_load(in);
        }
        run_us(3000);
        say(g_read_ends == 1, round ? "loaded in the middle: the read gets its end" : "the read gets its end");
        say(sectors(buffer) == 0, round ? "loaded in the middle: nothing was written" : "nothing was written");
        say(get_error() == 1, round ? "loaded in the middle: the error stays" : "the error stays");
    }
    read_call(function);
    run_us(3000);
    say(g_read_ends == 2 && sectors(buffer) == 1, "the next read is whole");
    say(get_error() == 0, "and clears the error");
}
}  // namespace

int main() {
    // 1. the game's loop: break, then look at the error, with nothing running
    start();
    check(get_error() == 0, "1. no error at the start");
    check(cd_break() == 1, "1. sceCdBreak answers 1");
    check(get_error() == 1 && get_error() == 1, "1. sceCdGetError says 1, and goes on saying it");
    call(0, kNcmd, 0x0E, 0);  // sceCdNCmdDiskReady
    run_us(500);
    check(get_error() == 1, "1. asking whether the disc is ready does not clear it");
    read_call(0x01);
    run_us(3000);
    check(sectors(ee_buffer()) == 1, "1. a read after it is whole");
    check(get_error() == 0, "1. and clears the error");

    broken(0x01, ee_buffer(), "2. a read to the EE");
    broken(0x0D, iop_buffer(), "3. a read to the IOP");

    // 4. a stream read
    start();
    read_call(0x09, 1);  // sceCdStStart
    run_us(500);
    read_call(0x09, 2);  // sceCdStRead
    run_us(100);
    cd_break();
    run_us(3000);
    check(g_read_ends == 2 && rd(kRecv[0]) == 4 && sectors(ee_buffer()) == 1, "4. the stream's sectors arrive although a break came");
    check(get_error() == 1, "4. the error is there");
    read_call(0x09, 2);
    run_us(3000);
    check(get_error() == 0, "4. the next stream read clears it");

    std::printf("cdvd break from the EE: %d failed\n", failed);
    return failed ? 1 : 0;
}
