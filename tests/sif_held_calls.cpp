// No game data: calls to cdvdfsv's N-command server (0x80000595) that come while a disc read on it is still held (issue #283,
// NHL Hitz 20-03: X pressed early on a loading screen, the game waits for ever). On the console the server's thread takes one call after
// the other: a read (N 1) returns only when its sectors are in EE memory, and a call that comes meanwhile waits on the thread's queue
// (ps2sdk iop/system/sifcmd sifrpc.c and iop/cdvd/cdvdfsv cdvdfsv.c, AFL-2.0). The file search (0x80000597) is served by the same
// thread. So for a read, a poll (N 0xE), a second read and a search sent in that order, every call gets its end, in that order, and a
// read's end comes only when its sectors are there. Before the fix the second call took the held read's place and the read's end was
// never sent. Then the same with a state saved in the middle and loaded again, and a state of version 12 (one held call) loaded.
// The servers are the runtime's own; there is no disc image, so a read fills its buffer with zeros. The EE side is played by hand
// (sceSifCallRpc's two transfers, the end packets taken as the EE's SIF interrupt handler takes them), as in sif_call_overlap.cpp.
// Build: ninja ps2sifheldtest, run build/.../ps2sifheldtest (prints "SIF held calls: 0 failed").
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
constexpr std::uint32_t kNcmd = 0x80000595u, kSearch = 0x80000597u;
constexpr std::uint32_t kList = 0x1E00000, kSetRecv = 0x1E00100, kRecvBuf = 0x1E00800;
// Per call: client struct, call packet, send data, receive buffer. Reads go to their own sector buffers.
constexpr std::uint32_t kClient[4] = {0x1E01000, 0x1E01040, 0x1E01080, 0x1E010C0};
constexpr std::uint32_t kPacket[4] = {0x1E01200, 0x1E01240, 0x1E01280, 0x1E012C0};
constexpr std::uint32_t kData[4] = {0x1E01400, 0x1E01500, 0x1E01600, 0x1E01700};
constexpr std::uint32_t kRecv[4] = {0x1E01900, 0x1E01940, 0x1E01980, 0x1E019C0};
constexpr std::uint32_t kSectors1 = 0x1E10000, kSectors2 = 0x1E20000;
enum { kRead1, kPoll, kRead2, kFind };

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

void read_call(int i, std::uint32_t sector, std::uint32_t buffer) {
    std::memset(ps2::g_ram + kData[i], 0, 0x40);
    wr(kData[i] + 0, sector);
    wr(kData[i] + 4, 1);  // one sector: 0.6 ms
    wr(kData[i] + 8, buffer);
    std::memset(ps2::g_ram + buffer, 0xAA, 2048);
    call(i, kNcmd, 0x01, 24);
}

void find_call(int i) {
    std::memset(ps2::g_ram + kData[i], 0, 0x140);
    std::strcpy(reinterpret_cast<char *>(ps2::g_ram + kData[i] + 0x24), "\\NOFILE.BIN;1");
    call(i, kSearch, 0x00, 0x128);
}

bool sectors_there(std::uint32_t buffer) { return ps2::g_ram[buffer] == 0 && ps2::g_ram[buffer + 2047] == 0; }

// The calls whose end came, in order, and what the EE saw at that moment.
struct End {
    int call;
    bool read1_there, read2_there;
};
std::vector<End> g_ends;

int call_of_client(std::uint32_t client) {
    for (int i = 0; i < 4; ++i)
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
            if (cid == 0x80000008u) g_ends.push_back(End{call_of_client(client), sectors_there(kSectors1), sectors_there(kSectors2)});
        }
    }
}

bool ends_are(std::initializer_list<int> want) {
    if (g_ends.size() != want.size()) return false;
    std::size_t k = 0;
    for (int w : want)
        if (g_ends[k++].call != w) return false;
    return true;
}

void print_ends(const char *what) {
    std::printf("%s:", what);
    for (const End &e : g_ends) std::printf(" %d", e.call);
    std::printf(" (0 read, 1 poll, 2 second read, 3 search)\n");
}

void check_finish(const char *what) {
    char text[160];
    run_us(5000);
    print_ends(what);
    std::snprintf(text, sizeof text, "%s: the four ends come in the order of the calls: read, poll, second read, search", what);
    check(ends_are({kRead1, kPoll, kRead2, kFind}), text);
    if (g_ends.size() == 4) {
        std::snprintf(text, sizeof text, "%s: the first read's sectors are there at its end", what);
        check(g_ends[0].read1_there, text);
        std::snprintf(text, sizeof text, "%s: the second read has not started at the first read's end", what);
        check(!g_ends[0].read2_there, text);
        std::snprintf(text, sizeof text, "%s: the second read's sectors are there at its end", what);
        check(g_ends[2].read2_there, text);
    }
    std::snprintf(text, sizeof text, "%s: the poll answers 2 (sceCdNCmdDiskReady: ready)", what);
    check(rd(kRecv[kPoll]) == 2, text);
    std::snprintf(text, sizeof text, "%s: the search answers 0 (no such file)", what);
    check(rd(kRecv[kFind]) == 0, text);
}

void start() {
    iop::reset();
    set_receive_buffer();
    g_ends.clear();
}
}  // namespace

int main() {
    // 1. No overlap: a read, its end, then a poll. Both answered (this worked before the fix too).
    start();
    read_call(kRead1, 100, kSectors1);
    run_us(2000);
    call(kPoll, kNcmd, 0x0E, 0);
    run_us(1000);
    print_ends("1. no overlap");
    check(ends_are({kRead1, kPoll}), "1. a read and a later poll both end");

    // 2. The poll, a second read and a search come while the first read is held.
    start();
    read_call(kRead1, 100, kSectors1);
    run_us(100);
    call(kPoll, kNcmd, 0x0E, 0);
    read_call(kRead2, 200, kSectors2);
    find_call(kFind);
    run_us(200);
    check(g_ends.empty(), "2. nothing ends while the first read is held");
    check_finish("2. overlapping calls");

    // 3. The same, with a state saved while the read is held and the three calls wait; then loaded and run on.
    start();
    read_call(kRead1, 100, kSectors1);
    run_us(100);
    call(kPoll, kNcmd, 0x0E, 0);
    read_call(kRead2, 200, kSectors2);
    find_call(kFind);
    run_us(200);
    MemoryStream out(true, 13);
    save_or_load(out);
    check_finish("3a. run on after saving");
    // Load it into a fresh IOP (as a program started with --load-state); the EE's memory is not part of this partial state, so its buffers
    // are filled again as they were.
    start();
    for (std::uint32_t buffer : {kSectors1, kSectors2}) std::memset(ps2::g_ram + buffer, 0xAA, 2048);
    for (int i = 0; i < 4; ++i) wr(kRecv[i], 0xEEEEEEEEu);
    MemoryStream in(false, 13);
    in.data = out.data;
    save_or_load(in);
    check(in.at == in.data.size(), "3b. the state is read to its end");
    check_finish("3b. run on after loading");

    // 4. A state of version 12 (what runners before this change wrote): one held read, nothing waiting. It loads and the read ends.
    start();
    read_call(kRead1, 100, kSectors1);
    run_us(100);
    MemoryStream old_out(true, 12);
    save_or_load(old_out);
    start();
    std::memset(ps2::g_ram + kSectors1, 0xAA, 2048);
    MemoryStream old_in(false, 12);
    old_in.data = old_out.data;
    save_or_load(old_in);
    check(old_in.at == old_in.data.size(), "4. the version 12 state is read to its end");
    run_us(2000);
    call(kPoll, kNcmd, 0x0E, 0);
    run_us(1000);
    print_ends("4. version 12 state");
    check(ends_are({kRead1, kPoll}), "4. the read held in a version 12 state ends after loading, then a poll");
    check(!g_ends.empty() && g_ends[0].read1_there, "4. with its sectors there");

    std::printf("SIF held calls: %d failed\n", failed);
    return failed ? 1 : 0;
}
