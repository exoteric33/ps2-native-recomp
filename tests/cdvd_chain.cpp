// No game data: the EE's sceCdReadChain (cdvdfsv's N command 0x0F on server 0x80000595), a list of disc reads in one call. Action Man A.T.O.M.
// asks for it; it was answered at once without reading anything. After ps2sdk's ncmd.c, libcdvd-rpc.h and cdvdfsv.c (AFL-2.0): 64 entries of
// (sector, count, buffer) at most, ended by a word of 0xFFFFFFFF; bit 0 of a buffer says IOP memory; the read mode at +780, the EE address that
// gets the bytes read so far at +784; the call has no result and ends with the last entry; a sceCdBreak ends the running entry and the list.
// The disc is made up: every word of it tells its sector and place. The EE side is played by hand, as in cdvd_break_ee.cpp.
// Build: ninja ps2cdvdchaintest, run it (prints "cdvd read chain: N checks, 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/sif.hpp"
#include "ps2/disc.hpp"
#include "ps2/memory.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace sif = ps2::sif;
namespace kernel = ps2::iop::kernel;

int failed = 0, checks = 0;
std::string g_part;
void check(bool ok, const char *message) {
    ++checks;
    if (!ok) {
        ++failed;
        std::printf("FAIL: %s: %s\n", g_part.c_str(), message);
    }
}

constexpr std::uint32_t kXor = 0xACACACACu, kCmdBuffer = 0x0001E000u, kRpcRecvAddr = 0xDEADBEF0u;
constexpr std::uint32_t kNcmd = 0x80000595u, kScmd = 0x80000593u;
constexpr std::uint32_t kList = 0x1E00000, kSetRecv = 0x1E00100, kRecvBuf = 0x1E00800;
// Per call (0 the chain, 1 an S command, 2 a second N command): client struct, call packet, send data, receive buffer.
constexpr std::uint32_t kClient[3] = {0x1E01000, 0x1E01040, 0x1E01080};
constexpr std::uint32_t kPacket[3] = {0x1E01200, 0x1E01240, 0x1E01280};
constexpr std::uint32_t kData[3] = {0x1E02000, 0x1E01500, 0x1E01600};
constexpr std::uint32_t kRecv[3] = {0, 0x1E01940, 0x1E01980};  // the EE library gives the chain no receive buffer
constexpr std::uint32_t kPosition = 0x1E01A00, kPacketSize = 788, kEnd = 0xFFFFFFFFu;
constexpr std::uint32_t kEe = 0x1000000, kIop = 0x00100000, kDiscSectors = 100000, kUntouched = 0xA5A5A5A5u;

std::uint32_t rd(std::uint32_t a) {
    std::uint32_t v;
    std::memcpy(&v, ps2::g_ram + a, 4);
    return v;
}
void wr(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + a, &v, 4); }

std::uint32_t disc_word(std::uint32_t sector, std::uint32_t at) { return sector < 64 || sector >= kDiscSectors ? 0u : 0x80000000u | sector << 10 | at; }

void open_disc() {
    ps2::disc::open("chain.iso", std::uint64_t{kDiscSectors} * 2048, [](std::uint64_t offset, void *out, std::size_t bytes) -> std::size_t {
        const std::uint64_t size = std::uint64_t{kDiscSectors} * 2048;
        if (offset >= size) return 0;
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(bytes, size - offset));
        for (std::size_t i = 0; i + 4 <= n; i += 4) {
            const std::uint32_t v = disc_word(static_cast<std::uint32_t>((offset + i) / 2048), static_cast<std::uint32_t>((offset + i) % 2048 / 4));
            std::memcpy(static_cast<std::uint8_t *>(out) + i, &v, 4);
        }
        return n;
    });
}

struct MemoryStream : ps2::state::Stream {
    std::vector<std::uint8_t> data;
    std::size_t at = 0;
    MemoryStream(bool saving, bool transient) : Stream(saving, transient) {}
    void bytes(void *p, std::size_t n) override {
        if (saving()) {
            data.insert(data.end(), static_cast<std::uint8_t *>(p), static_cast<std::uint8_t *>(p) + n);
            return;
        }
        std::memcpy(p, data.data() + at, n);
        at += n;
    }
};
void save_or_load(ps2::state::Stream &s) {
    iop::state(s);
    sif::state(s);
}

void call(int i, std::uint32_t server, std::uint32_t function, std::uint32_t send_size) {
    wr(kClient[i] + 0, kPacket[i]);
    wr(kClient[i] + 4, 0x40u + i);
    wr(kClient[i] + 8, 0xFFFFFFFFu);
    if (kRecv[i]) wr(kRecv[i], 0xEEEEEEEEu);
    const std::uint32_t words[14] = {56, 0, 0x8000000Au, 0, 0, kPacket[i], 0x40u + i, kClient[i], function, send_size, kRecv[i], kRecv[i] ? 4u : 0u, 1, server ^ kXor};
    std::memcpy(ps2::g_ram + kPacket[i], words, sizeof words);
    const std::uint32_t list[8] = {kData[i], kRpcRecvAddr, send_size ? send_size : 16u, 0, kPacket[i], kCmdBuffer, sizeof words, 0};
    std::memcpy(ps2::g_ram + kList, list, sizeof list);
    sif::set_dma(kList, 2);
}

std::vector<int> g_ends;  // the calls (0 and 2) whose end came, in order

void run_us(int usec) {
    for (int t = 0; t < usec; t += 10) {
        iop::run(295 * 10);
        if (rd(kRecvBuf) != 0) {
            const std::uint32_t cid = rd(kRecvBuf + 8), client = rd(kRecvBuf + 28);
            wr(kRecvBuf, 0);
            sif::packet_processed();
            if (cid == 0x80000008u && client != kClient[1]) g_ends.push_back(client == kClient[0] ? 0 : 2);
        }
    }
}

std::uint32_t scmd(std::uint32_t function) {
    call(1, kScmd, function, 0);
    run_us(100);
    return rd(kRecv[1]);
}
std::uint32_t get_error() { return scmd(0x04); }
std::uint32_t get_status() { return scmd(0x0C); }

struct Entry {
    std::uint32_t sector, count, buffer;
};

void start() {
    iop::reset();
    const std::uint32_t set_recv[6] = {24, 0, 0x80000002u, 0, kRecvBuf, 0};
    std::memcpy(ps2::g_ram + kSetRecv, set_recv, sizeof set_recv);
    const std::uint32_t list[4] = {kSetRecv, kCmdBuffer, sizeof set_recv, 0};
    std::memcpy(ps2::g_ram + kList, list, sizeof list);
    sif::set_dma(kList, 1);
    g_ends.clear();
    wr(0, kUntouched);
    std::memset(ps2::g_ram + kEe, 0xA5, 0x200000);
    std::memset(iop::g_ram + kIop, 0xA5, 0x80000);
}

// The packet of sceCdReadChain. `end`: put the end mark behind the entries.
void chain(const std::vector<Entry> &entries, bool end = true, std::uint32_t mode = 0) {
    std::memset(ps2::g_ram + kData[0], 0, kPacketSize);
    std::uint32_t at = kData[0];
    for (const Entry &e : entries) { wr(at, e.sector); wr(at + 4, e.count); wr(at + 8, e.buffer); at += 12; }
    if (end) for (int i = 0; i < 3; ++i) wr(at + 4 * i, kEnd);
    wr(kData[0] + 780, mode);
    wr(kData[0] + 784, kPosition);
    wr(kPosition, 0);
    call(0, kNcmd, 0x0F, kPacketSize);
}

// Everything from `buffer` on: 1 the entry's sectors and nothing written behind them, 0 untouched, -1 anything else.
int state_of(const Entry &e) {
    const std::uint8_t *at = e.buffer & 1 ? iop::g_ram + (e.buffer & ~1u) : ps2::g_ram + e.buffer;
    std::uint32_t right = 0, untouched = 0, v;
    for (std::uint32_t i = 0; i < e.count * 512; ++i) {
        std::memcpy(&v, at + i * 4, 4);
        right += v == disc_word(e.sector + i / 512, i % 512);
        untouched += v == kUntouched;
    }
    std::memcpy(&v, at + e.count * 2048, 4);
    if (v != kUntouched) return -1;
    return right == e.count * 512 ? 1 : untouched == e.count * 512 ? 0 : -1;
}
bool ended() { return g_ends.size() == 1 && g_ends[0] == 0; }

// Not next to each other on the disc; 1.2 ms, 1.0 ms and 0.8 ms (0.4 ms for a command, 0.2 ms a sector).
const std::vector<Entry> kThree = {{1000, 4, kEe}, {5000, 3, kIop | 1}, {300, 2, kEe + 0x10000}};

void check_three(int a, int b, int c, const char *message) {
    check(state_of(kThree[0]) == a && state_of(kThree[1]) == b && state_of(kThree[2]) == c, message);
}

// A break in the second entry, from the EE (S command 0x16) or from an IOP module (sceCdBreak).
void broken(bool from_ee) {
    g_part = from_ee ? "break from the EE" : "break from the IOP";
    start();
    chain(kThree);
    run_us(1400);
    check_three(1, 0, 0, "only the first entry is there");
    if (from_ee) check(scmd(0x16) == 1, "sceCdBreak answers 1");
    else kernel::cd_break();
    check(kernel::cd_error() == 1, "the error is 1 at once");
    MemoryStream out(true, false);
    save_or_load(out);
    for (int round = 0; round < 2; ++round) {
        if (round) {
            g_part += ", loaded in the middle";
            start();
            MemoryStream in(false, false);
            in.data = out.data;
            save_or_load(in);
        }
        run_us(4000);
        check(ended(), "the call gets its one end");
        check_three(round ? 0 : 1, 0, 0, "nothing more was read");
        check(round || rd(kPosition) == 4 * 2048, "the position stays at the first entry");
        check(get_error() == 1, "the error stays");
        check(get_status() == 0x0A, "the drive is free");
    }
    chain({kThree[2]});
    run_us(1500);
    check(state_of(kThree[2]) == 1 && g_ends.size() == 2, "the next chain is whole");
    check(get_error() == 0, "and clears the error");
}

void saved(bool transient) {
    g_part = transient ? "run-ahead's checkpoint in the middle" : "a saved state in the middle";
    start();
    chain(kThree);
    run_us(1400);
    MemoryStream out(true, transient);
    const std::vector<std::uint8_t> iop_memory(iop::g_ram, iop::g_ram + iop::kRamSize);
    save_or_load(out);
    run_us(4000);
    check(ended(), "goes on after the save");
    check_three(1, 1, 1, "with all entries");
    if (!transient) start();
    std::memset(ps2::g_ram + kEe, 0xA5, 0x200000);
    std::memset(ps2::g_ram + kData[0], 0, kPacketSize);  // the list itself is no longer needed
    std::memcpy(iop::g_ram, iop_memory.data(), iop_memory.size());
    g_ends.clear();
    MemoryStream in(false, transient);
    in.data = out.data;
    save_or_load(in);
    run_us(1200);
    check(g_ends.empty(), "loaded: not over before its time");
    check_three(0, 1, 0, "loaded: the second entry is read, the first is not read again");
    run_us(1000);
    check(ended(), "loaded: ends in time");
    check_three(0, 1, 1, "loaded: the rest of the list is there");
    check(rd(kPosition) == 9 * 2048, "loaded: the position counts all entries");
}
}  // namespace

int main() {
    open_disc();

    g_part = "one entry";
    start();
    chain({kThree[0]});
    run_us(1100);
    check(g_ends.empty() && state_of(kThree[0]) == 0, "not answered before the sectors are due");
    run_us(200);
    check(ended() && state_of(kThree[0]) == 1, "answered with the sectors in memory, after 1.2 ms");
    check(rd(kPosition) == 4 * 2048, "the position is the bytes read");
    check(rd(0) == kUntouched, "no result is written: the call has no receive buffer");

    g_part = "three entries, both memories";
    start();
    chain(kThree);
    check(get_status() == 0x06, "sceCdStatus says reading (EE)");
    check(kernel::cd_status() == 0x06, "sceCdStatus says reading (IOP)");
    run_us(1000);
    check_three(0, 0, 0, "nothing after 1.1 ms");
    run_us(200);
    check_three(1, 0, 0, "the first after 1.2 ms");
    check(rd(kPosition) == 4 * 2048, "the position after it");
    run_us(1000);
    check_three(1, 1, 0, "the second after 2.2 ms");
    check(rd(kPosition) == 7 * 2048 && g_ends.empty(), "the position after it, and no end yet");
    check(kernel::cd_status() == 0x06, "still reading");
    run_us(600);
    check_three(1, 1, 0, "the third not after 2.9 ms");
    run_us(200);
    check_three(1, 1, 1, "all three after 3.0 ms");
    check(ended() && rd(kPosition) == 9 * 2048, "one end, with the last entry");
    check(get_status() == 0x0A && get_error() == 0, "the drive is free, no error");
    run_us(10000);
    check(ended(), "and no second end");

    g_part = "the most entries, no end mark";
    start();
    std::vector<Entry> many;
    for (std::uint32_t i = 0; i < 64; ++i) many.push_back({70 + i * 37, 1, i & 1 ? (kIop + i * 0x1000) | 1 : kEe + i * 0x1000});
    std::vector<Entry> list = many;
    list.push_back({90000, 1, kEe + 0x100000});  // the 65th place is not an entry
    chain(list, false);
    run_us(38200);
    check(g_ends.empty(), "64 entries are not over before 38.4 ms");
    run_us(400);
    std::uint32_t there = 0;
    for (const Entry &e : many) there += state_of(e) == 1;
    check(ended() && there == 64, "all 64 are there after it");
    check(state_of(list[64]) == 0, "a 65th is not read");

    for (int word = 0; word < 3; ++word) {
        g_part = "an end mark in one word only";
        start();
        std::vector<Entry> cut = kThree;
        (word == 0 ? cut[1].sector : word == 1 ? cut[1].count : cut[1].buffer) = kEnd;
        chain(cut);
        run_us(4000);
        check(ended() && state_of(kThree[0]) == 1 && state_of(kThree[1]) == 0 && state_of(kThree[2]) == 0, "ends the list");
    }

    g_part = "an empty list";
    start();
    chain({});
    run_us(300);
    check(ended() && rd(kPosition) == 0 && rd(0) == kUntouched, "is answered at once and writes nothing");

    g_part = "bad entries";
    start();
    chain({{1000, 0, kEe}, {kDiscSectors + 5, 1, kEe + 0x1000}, {1000, 0x00FFFFFF, ps2::kRamSize - 2048}, {2000, 0x00FFFFFF, 0x001FF001}, {3000, 1, kEe + 0x3000}});
    run_us(400000);
    check(ended(), "a chain with them ends");
    check(rd(kEe) == kUntouched, "no sectors: nothing is written");
    check(rd(kEe + 0x1000) == 0 && rd(kEe + 0x1800) == kUntouched, "a sector behind the disc's end: zeros, as sceCdRead gives");
    check(rd(ps2::kRamSize - 2048) == disc_word(1000, 0), "a count past the end of memory is cut");
    check(state_of({3000, 1, kEe + 0x3000}) == 1, "the entry after them is read");

    g_part = "a chain over its own list";
    start();
    chain({{1000, 1, kData[0] & ~0x7FFu}, kThree[2]});
    run_us(2000);
    check(ended() && state_of(kThree[2]) == 1, "still reads the rest of the list");

    g_part = "sectors of 2340 bytes";
    start();
    chain({kThree[0]}, true, 2u << 16);
    run_us(1500);
    check(state_of(kThree[0]) == 1 && rd(kPosition) == 4 * 2340, "count for the position only, the data of a DVD stays 2048");

    g_part = "a read sent during the chain";
    start();
    chain(kThree);
    std::memset(ps2::g_ram + kData[2], 0, 0x40);
    wr(kData[2], 7000); wr(kData[2] + 4, 1); wr(kData[2] + 8, kEe + 0x20000);
    call(2, kNcmd, 0x01, 24);
    run_us(3100);
    check(ended() && state_of({7000, 1, kEe + 0x20000}) == 0, "waits for the chain's end");
    run_us(700);
    check(g_ends == std::vector<int>({0, 2}) && state_of({7000, 1, kEe + 0x20000}) == 1, "and is done after it");

    broken(true);
    broken(false);
    saved(false);
    saved(true);

    std::printf("cdvd read chain: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
