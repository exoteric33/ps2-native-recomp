// No game data: the EE's sceCdInit and sceCdDiskReady wait until the drive is ready (cdvdfsv's servers 0x80000592, 0x8000059A and
// 0x8000059C, ps2sdk's cdvdman.c sceCdInit and sceCdDiskReady, AFL-2.0). The EE library starts sceCdPause and sceCdRead without waiting,
// and refuses the next drive command until the end of the last has arrived. A game that goes on with sceCdInit or a waiting sceCdDiskReady
// (Castlevania: Lament of Innocence at its start calls both) may rely on the drive being free afterwards. Section 1 is a loop made up after the counts in a player's log (for three sceCdInit three sceCdMmode, four sceCdDiskReady, one "is the disc ready" and one
// sceCdPause); the game's own code is not known. The EE side is played by hand, as in cdvd_break_ee.cpp. There is no disc image.
// Build: ninja ps2cdvdinittest, run it (prints "cdvd init from the EE: 0 failed").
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
constexpr std::uint32_t kInit = 0x80000592u, kNcmd = 0x80000595u, kScmd = 0x80000593u, kReady = 0x8000059Au, kReady2 = 0x8000059Cu;
constexpr std::uint32_t kList = 0x1E00000, kSetRecv = 0x1E00100, kRecvBuf = 0x1E00800;
// Per call: client struct, call packet, send data, receive buffer. Reads go to their own sector buffers.
constexpr std::uint32_t kClient[4] = {0x1E01000, 0x1E01040, 0x1E01080, 0x1E010C0};
constexpr std::uint32_t kPacket[4] = {0x1E01200, 0x1E01240, 0x1E01280, 0x1E012C0};
constexpr std::uint32_t kData[4] = {0x1E01400, 0x1E01500, 0x1E01600, 0x1E01700};
constexpr std::uint32_t kRecv[4] = {0x1E01900, 0x1E01940, 0x1E01980, 0x1E019C0};
constexpr std::uint32_t kSectors1 = 0x1E10000;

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

int g_ends[4] = {};       // end packets by client
int g_order = 0, g_ended_at[4] = {};

// Runs the IOP for 10 us and takes the end packet that arrived meanwhile, as the EE's SIF interrupt does.
void step() {
    iop::run(295 * 10);
    if (rd(kRecvBuf) == 0) return;
    const std::uint32_t cid = rd(kRecvBuf + 8), client = rd(kRecvBuf + 28);
    wr(kRecvBuf, 0);
    sif::packet_processed();
    for (int i = 0; i < 4; ++i)
        if (cid == 0x80000008u && client == kClient[i]) ++g_ends[i], g_ended_at[i] = ++g_order;
}
void run_us(int usec) {
    for (int t = 0; t < usec; t += 10) step();
}

// Client 0 is the library's for N commands, 1 for everything else that waits, 2 a second waiting caller.
int g_pending = 0;  // N commands sent without waiting
bool busy() { return g_ends[0] < g_pending; }

// A call that waits: the microseconds until its end, or -1 when none came within 20 ms.
int wait_end(int i, int before) {
    for (int t = 10; t <= 20000; t += 10) {
        step();
        if (g_ends[i] > before) return t;
    }
    return -1;
}
int waiting_call(int i, std::uint32_t server, std::uint32_t function, std::uint32_t word) {
    const int before = g_ends[i];
    wr(kData[i], word);
    call(i, server, function, 4);
    return wait_end(i, before);
}

void start() {
    iop::reset();
    set_receive_buffer();
    std::memset(g_ends, 0, sizeof g_ends);
    g_pending = 0;
}

void send_pause() {
    ++g_pending;
    call(0, kNcmd, 0x08, 0);
}
void send_read() {  // 4 sectors, 1.2 ms
    ++g_pending;
    std::memset(ps2::g_ram + kData[0], 0, 0x40);
    wr(kData[0] + 0, 100);
    wr(kData[0] + 4, 4);
    wr(kData[0] + 8, kSectors1);
    std::memset(ps2::g_ram + kSectors1, 0xAA, 4 * 2048);
    call(0, kNcmd, 0x01, 24);
}

// The library's sceCdPause: refused while the last drive command has not ended.
bool pause() {
    if (busy()) return false;
    if (waiting_call(1, kReady, 0, 1) < 0 || rd(kRecv[1]) != 2) return false;
    if (waiting_call(1, kNcmd, 0x0E, 0) < 0 || rd(kRecv[1]) != 2) return false;
    send_pause();
    return true;
}
}  // namespace

int main() {
    // 1. sceCdInit, sceCdMmode, sceCdDiskReady, sceCdPause until two pauses in a row were accepted. Either of the first two calls, waiting or
    // saying "not ready", is enough to end it; which one a game relies on is not known.
    const struct {
        std::uint32_t init, ready;
        const char *name;
    } ways[3] = {{0, 0, "1. init mode 0, ready mode 0"}, {1, 0, "1. init mode 1, ready mode 0"}, {1, 1, "1. init mode 1, ready mode 1 until not 6"}};
    for (const auto &way : ways) {
        start();
        int passes = 0;
        for (int accepted = 0; accepted < 2 && passes < 60; ++passes) {
            waiting_call(1, kInit, 0, way.init);
            waiting_call(1, kScmd, 0x22, 2);
            for (int asked = 0; asked < 100; ++asked)
                if (waiting_call(1, kReady, 0, way.ready) < 0 || rd(kRecv[1]) != 6) break;
            accepted = pause() ? accepted + 1 : 0;
        }
        std::printf("%s: the loop took %d passes\n", way.name, passes);
        check(passes == 2, way.name);
    }

    // 2. a drive with nothing to do
    start();
    const int idle = waiting_call(1, kInit, 0, 0);
    check(idle > 0 && idle <= 100, "2. sceCdInit of an idle drive is answered at once");

    // 3. each command the game may have left running: the init comes after its end
    for (int read = 0; read < 2; ++read) {
        start();
        read ? send_read() : send_pause();
        run_us(100);
        const int us = waiting_call(1, kInit, 0, 0);
        check(us > 0 && !busy() && g_ended_at[0] < g_ended_at[1], read ? "3. sceCdInit waits for the read" : "3. sceCdInit waits for the pause");
        check(us > 0 && us <= (read ? 1300 : 500), "3. and no longer than that");
        if (read) check(rd(kSectors1) == 0, "3. the read's sectors are there");
        const int next = waiting_call(1, kInit, 0, 0);
        check(next > 0 && next <= 100, "3. the next one is answered at once");
    }

    // 4. sceCdInit(SCECdINoD) does not look at the drive
    start();
    send_pause();
    const int no_wait = waiting_call(1, kInit, 0, 1);
    check(no_wait > 0 && no_wait <= 100 && busy(), "4. mode 1 is answered while the pause runs");
    run_us(1000);
    check(g_ends[0] == 1 && g_ends[1] == 1, "4. and each call has one end");

    // 5. one thread serves init, S commands and sceCdDiskReady: another caller waits behind the init. A state in the middle goes on.
    start();
    send_read();
    wr(kData[1], 0);
    call(1, kInit, 0, 4);
    run_us(100);
    wr(kData[2], 2);
    call(2, kScmd, 0x22, 4);
    run_us(200);
    check(g_ends[1] == 0 && g_ends[2] == 0, "5. both wait while the read runs");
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
        check(g_ends[0] == 1 && g_ends[1] == 1 && g_ends[2] == 1, round ? "5. loaded in the middle: every call has its end" : "5. every call has its end");
        check(g_ended_at[0] < g_ended_at[1] && g_ended_at[1] < g_ended_at[2], round ? "5. loaded in the middle: in order" : "5. in order");
    }

    // 6. sceCdDiskReady on both servers: an idle drive, then a pause and a read in each mode
    for (const std::uint32_t server : {kReady, kReady2}) {
        for (std::uint32_t mode : {0u, 1u, 8u}) {
            start();
            const int us = waiting_call(1, server, 0, mode);
            check(us > 0 && us <= 100 && rd(kRecv[1]) == 2, "6. an idle drive is ready at once");
        }
        for (int read = 0; read < 2; ++read) {
            start();
            read ? send_read() : send_pause();
            run_us(100);
            int us = waiting_call(1, server, 0, 1);
            check(us > 0 && us <= 100 && rd(kRecv[1]) == 6 && busy(), "6. mode 1 says not ready during the command");
            us = waiting_call(1, server, 0, 8);
            check(us > 0 && us <= 100 && rd(kRecv[1]) == 2 && busy(), "6. mode 8 as before");
            us = waiting_call(1, server, 0, 0);
            check(us > 0 && !busy() && g_ended_at[0] < g_ended_at[1] && rd(kRecv[1]) == 2, "6. mode 0 comes after the command's end");
            check(us > 0 && us <= (read ? 1300 : 500), "6. and no longer than that");
            us = waiting_call(1, server, 0, 1);
            check(us > 0 && us <= 100 && rd(kRecv[1]) == 2, "6. ready after the end");
        }
        // a request of zero bytes counts as mode 0
        start();
        send_pause();
        const int before = g_ends[1];
        call(1, server, 0, 0);
        const int us = wait_end(1, before);
        check(us > 0 && !busy() && g_ended_at[0] < g_ended_at[1], "6. no mode waits like mode 0");
    }

    // 7. a sceCdInit or a sceCdDiskReady on 0x8000059A waits at the same time as a sceCdDiskReady on 0x8000059C, and a second call waits
    // behind the first on its thread. Each gets one answer; also from a state saved in the middle.
    for (const std::uint32_t first : {kInit, kReady}) {
        start();
        send_read();
        run_us(100);
        wr(kData[1], 0);
        call(1, first, 0, 4);
        wr(kData[3], 0);
        call(3, kReady2, 0, 4);
        wr(kData[2], 0);
        call(2, kReady, 0, 4);
        run_us(200);
        check(g_ends[1] == 0 && g_ends[2] == 0 && g_ends[3] == 0, "7. all wait while the read runs");
        MemoryStream both(true, 13);
        save_or_load(both);
        for (int round = 0; round < 2; ++round) {
            if (round) {
                start();
                MemoryStream in(false, 13);
                in.data = both.data;
                save_or_load(in);
            }
            run_us(3000);
            check(g_ends[0] == 1 && g_ends[1] == 1 && g_ends[2] == 1 && g_ends[3] == 1, round ? "7. loaded in the middle: one end each" : "7. one end each");
            check(g_ended_at[0] < g_ended_at[1] && g_ended_at[1] < g_ended_at[2] && g_ended_at[0] < g_ended_at[3],
                  round ? "7. loaded in the middle: in order" : "7. in order");
        }
    }

    sif::dump();  // the log's line: init by mode, S and N commands by number
    std::printf("cdvd init from the EE: %d failed\n", failed);
    return failed ? 1 : 0;
}
