// No game data. Random VIF1 lists (every UNPACK form, write cycles with skipping and filling, MSCAL and MSCNT with a program that reads its double
// buffer, DIRECT with a LABEL, MSKPATH3, interrupt bits) must do the same however they arrive:
//   1. a word at a time, which is the plain way: a command waits until its data is there;
//   2. as a DMA chain cut at random places (cnt, next, ref, end; with and without the tag's own two words; data in main memory, over its end, in the
//      scratchpad, over its end), on one thread;
//   3. the same chain with the vector thread on, and the list overwritten in memory as soon as the chain has ended.
// Compared: VU1's data memory, the program's counter, every VIF1 register, the DMA channel, SIGLBLID; with the vector thread also what DIRECT sends
//    to the drawing thread, in order. That thread's queue is there whenever the vector thread is, as in every program that runs a game: without it
//    the vector thread carried the LABELs out a second time, beside the emulation thread, and once in many runs one came out wrong.
// 4. A chain whose second half lies in VU1's own memory, where its first half has just put it: the vector thread must have done the first half before
//    the channel reads on (vif::Batch keeps back what a chain sends; it hung or read old data when the wait did not show that first).
// 5. SIGNAL, FINISH and LABEL in DIRECT data happen once, when the channel sends them, however late the vector thread gets to the data: a program
//    that has already answered them must not see them again.
// The hash printed at the end is over all results: the same number from two builds means the same behaviour.
// ninja ps2vifstreamtest && ./ps2vifstreamtest [lists] [seed]
#include "gs/queue.hpp"
#include "hw.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_ops.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

namespace {
namespace hw = ps2::hw;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using Words = std::vector<u32>;

constexpr u32 kVif1 = 0x10003C00u, kFbrst = kVif1 + 0x10u;
constexpr u32 kChcr = 0x10009000u, kQwc = 0x10009020u, kTadr = 0x10009030u;
constexpr u32 kStr = 0x100u, kChain = 0x5u, kTte = 0x40u;
constexpr u32 kCsr = 0x12001000u, kSiglblid = 0x12001080u, kVu1Memory = 0x1100C000u;
constexpr u32 kTags = 0x00200000u, kData = 0x00400000u;

std::mt19937 g_rng;
u32 any() { return static_cast<u32>(g_rng()); }  // its own result type is wider on Linux
u32 pick(u32 n) { return any() % n; }

// Every block of eight instruction pairs: copy the two quadwords at TOP to where vi2 points, move vi2 on, end.
void load_program() {
    const u32 lower[8] = {0x800106BCu, 0x01E10800u, 0x01E20801u, 0x03E20800u, 0x03E21001u, 0x10021002u, 0x8000033Cu, 0x8000033Cu};
    for (u32 at = 0; at < 16384; at += 8) {
        const u32 n = (at / 8) & 7u, pair[2] = {lower[n], n == 5 ? 0x400002FFu : 0x000002FFu};
        std::memcpy(ps2::g_vu1_code + at, pair, 8);
    }
    ps2::vu::code_changed(1);
}

struct Maker {
    Words w, direct;  // the list; what its DIRECTs hand to the GIF
    u32 cl = 4, wl = 4;

    void command(u32 code, u32 num, u32 imm) { w.push_back((code | (pick(60) ? 0u : 0x80u)) << 24 | (num & 0xFFu) << 16 | (imm & 0xFFFFu)); }
    void random_words(u32 n) { while (n--) w.push_back(pick(4) ? any() : pick(300)); }

    void unpack() {
        const u32 vn = pick(4), vl = pick(4), num = pick(40) ? 1 + pick(20) : pick(256);
        const bool v45 = vn == 3 && vl == 3, bad = vl == 3 && vn != 3;
        const u32 form = bad ? 0xCu : vn << 2 | vl;
        const u32 components = (form >> 2) + 1, bits = v45 ? 16 : components * ((form & 3u) == 0 ? 32 : (form & 3u) == 1 ? 16 : 8);
        const u32 count = num ? num : 256, w_len = wl ? wl : 256, c_len = cl == 0 && wl == 0 ? w_len : cl;
        u32 data = count;
        if (w_len > c_len) data = count / w_len * c_len + std::min(count % w_len, c_len);
        command(0x60u | (pick(4) ? 0u : 0x10u) | form, num, pick(1024) | (pick(2) ? 0x4000u : 0u) | (pick(3) ? 0x8000u : 0u));
        random_words((data * bits + 31) / 32);
    }

    void one() {
        switch (const u32 k = pick(100); k) {
        case 0: case 1: case 2: command(0x02, 0, pick(4) ? 0x40 + pick(300) : 0); break;  // OFFSET
        case 3: case 4: command(0x03, 0, pick(300)); break;                               // BASE
        case 5: case 6: command(0x04, 0, pick(1024)); break;                              // ITOP
        case 7: case 8: case 9: command(0x05, 0, pick(4)); break;                         // STMOD
        case 10: command(0x06, 0, pick(2) << 15); break;                                  // MSKPATH3
        case 11: case 12: command(0x07, 0, any()); break;                               // MARK
        case 13: command(pick(2) ? 0x10 : 0x11, 0, 0); break;                             // FLUSHE, FLUSH
        case 14: case 15: command(0x20, 0, 0); w.push_back(any()); break;               // STMASK
        case 16: case 17: command(0x30, 0, 0); random_words(4); break;                    // STROW
        case 18: case 19: command(0x31, 0, 0); random_words(4); break;                    // STCOL
        case 20: case 21: {                                                               // DIRECT: a tag and LABEL
            command(pick(2) ? 0x50 : 0x51, 0, 2);
            w.insert(w.end(), {0x8001u, 1u << 28, 0xEu, 0u, any(), any(), 0x62u, 0u});
            direct.insert(direct.end(), w.end() - 8, w.end());
            break;
        }
        default:
            if (k < 35) command(0x14 + pick(2), 0, pick(256) * 8);  // MSCAL, MSCALF
            else if (k < 40) command(0x17, 0, 0);                   // MSCNT
            else if (k < 48) command(0x00, 0, pick(2));             // NOP
            else if (k < 62) {                                      // STCYCL: mostly normal or skipping, now and then a fill
                static constexpr u32 kCycles[10][2] = {{4, 4}, {1, 1}, {4, 1}, {2, 1}, {3, 2}, {6, 2}, {1, 4}, {0, 0}, {2, 0}, {0, 3}};
                const u32 i = pick(10);
                cl = kCycles[i][0], wl = kCycles[i][1];
                command(0x01, 0, wl << 8 | cl);
            } else unpack();
        }
    }
};

Maker make_list() {
    Maker m;
    m.w = {0x01000404u, 0x05000000u, 0x20000000u, 0u, 0x30000000u, 1u, 2u, 3u, 4u, 0x31000000u, 5u, 6u, 7u, 8u, 0x03000000u, 0x02000000u, 0x04000000u, 0x07000000u, 0x06000000u,
           0x50000002u, 0x8001u, 1u << 28, 0xEu, 0u, 0u, 0xFFFFFFFFu, 0x62u, 0u};  // every register these lists use, LABEL too: a list starts from the same state everywhere
    m.direct.assign(m.w.end() - 8, m.w.end());
    for (u32 n = 10 + pick(120); n; --n) m.one();
    m.w.insert(m.w.end(), {0x10000000u, 0x06000000u, 0u, 0u});  // FLUSHE starts a program that still waits; the mask is up again
    return m;
}

struct Result {
    std::vector<std::uint8_t> memory;
    Words registers;
    bool operator==(const Result &) const = default;
};

void fresh() {
    hw::write32(kFbrst, 1);
    ps2::vu::reset();
    ps2::drain_vu_thread();
    std::memset(ps2::g_vu1_mem, 0, 16384);
    load_program();
}

Result result() {
    ps2::drain_vu_thread();
    Result r;
    r.memory.assign(ps2::g_vu1_mem, ps2::g_vu1_mem + 16384);
    for (u32 at = 0; at < 0x180; at += 0x10) r.registers.push_back(at == 0x10 ? 0 : hw::read32(kVif1 + at));
    r.registers.push_back(ps2::vu::regs(1).vi[2]);
    r.registers.push_back(hw::read32(kSiglblid));
    r.registers.push_back(hw::read32(kSiglblid + 4));
    return r;
}

// The interrupt bit stops the unit until the program writes FBRST.STC.
bool go_on() {
    if (!(hw::read32(kVif1) & 0x400u)) return false;
    hw::write32(kFbrst, 8);
    return true;
}

Result a_word_at_a_time(const Words &w) {
    fresh();
    for (const u32 word : w) {
        ps2::vif::transfer_words(1, &word, 1);
        while (go_on()) {}
    }
    return result();
}

struct Piece { std::uint8_t *at; u32 words; };  // where the chain's list lies, to overwrite it

// Quadword `i` behind `address`, as the DMA controller finds it: the scratchpad and main memory both begin again at their end.
std::uint8_t *place(u32 address, u32 i) {
    address += i * 16;
    return address & 0x80000000u ? ps2::g_spr + (address & 0x3FF0u) : ps2::g_ram + (address & (ps2::kRamSize - 16));
}

struct Chain { u32 chcr; std::vector<std::uint8_t *> quadwords; };

Chain lay_out(Words w) {
    Chain c{kChain | kStr | (pick(4) ? kTte : 0u), {}};
    u32 tag = kTags, data = kData;
    std::size_t at = 0;
    bool spr_used = false, end_used = false;
    while (true) {
        u32 q[4] = {};
        if (c.chcr & kTte) {
            for (u32 i = 0; i < 2 && at < w.size(); ++i) q[2 + i] = w[at++];
        }
        const std::size_t left = (w.size() - at + 3) / 4;
        const u32 most = pick(3) ? 6 : 60, qwc = static_cast<u32>(std::min<std::size_t>(left, pick(most)));
        const bool last = qwc == left;
        u32 id = last ? (pick(2) ? 7 : 0) : (const u32[]){1, 2, 3, 3}[pick(4)], from = tag + 16, next = 0;
        if (id == 0 || id == 3) {
            from = data;
            if (const u32 where = pick(8); where == 0 && !spr_used) from = 0x80000000u | (0x4000u - 16 * (1 + pick(8))), spr_used = true;  // over the scratchpad's end
            else if (where == 1 && !end_used) from = ps2::kRamSize - 16 * (1 + pick(8)), end_used = true;                               // over main memory's end
            else data += qwc * 16 + pick(3) * 16;
        }
        if (id == 2) next = tag + 16 + qwc * 16 + 16 * pick(4);
        q[0] = qwc | id << 28;
        q[1] = id == 2 ? next : from;
        std::memcpy(ps2::g_ram + tag, q, 16);
        c.quadwords.push_back(ps2::g_ram + tag);
        for (u32 i = 0; i < qwc; ++i) {
            u32 v[4] = {};
            for (u32 &x : v)
                if (at < w.size()) x = w[at++];
            std::memcpy(place(from, i), v, 16);
            c.quadwords.push_back(place(from, i));
        }
        if (last) return c;
        tag = id == 1 ? tag + 16 + qwc * 16 : id == 2 ? next : tag + 16;
    }
}

Result as_a_chain(const Chain &c, bool overwrite) {
    fresh();
    hw::write32(kQwc, 0);
    hw::write32(kTadr, kTags);
    hw::write32(kChcr, c.chcr);
    while (go_on()) {}
    const bool ended = !(hw::read32(kChcr) & kStr);
    if (overwrite)
        for (std::uint8_t *q : c.quadwords) std::memset(q, 0xA5, 16);
    Result r = result();
    r.registers.push_back(ended ? 1 : 0);
    return r;
}

u64 g_hash = 0xCBF29CE484222325ull;
void hash(const Result &r) {
    const auto add = [](const void *p, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) g_hash = (g_hash ^ static_cast<const std::uint8_t *>(p)[i]) * 0x100000001B3ull;
    };
    add(r.memory.data(), r.memory.size());
    add(r.registers.data(), r.registers.size() * 4);
}

int g_failed = 0;
void compare(const Result &want, const Result &got, u32 list, const char *how) {
    if (want == got) return;
    if (++g_failed > 5) return;
    std::printf("FAIL: list %u %s\n", list, how);
    for (std::size_t i = 0; i < want.registers.size(); ++i)
        if (want.registers[i] != got.registers[i]) std::printf("  register %zu: %08X, wanted %08X\n", i, got.registers[i], want.registers[i]);
    for (u32 i = 0; i < 16384; i += 16)
        if (std::memcmp(want.memory.data() + i, got.memory.data() + i, 16)) {
            std::printf("  first different quadword of VU1 memory: %u\n", i / 16);
            break;
        }
}

// 4. The first tag writes, by UNPACK, quadwords into VU1's memory that are themselves VIF commands; the second tag reads its data there.
bool chain_through_vu1_memory(u32 round) {
    fresh();
    const u32 stmod = 0x05000000u;  // the list before this one may have left a mode that changes what UNPACK writes
    ps2::vif::transfer_words(1, &stmod, 1);
    const u32 value = 0x1000u + round;
    const u32 list[8 * 4] = {
        4u | 1u << 28, 0, 0x01000404u, 0x6C000020u | 3u << 16,  // CNT, 4 quadwords; STCYCL 4/4, UNPACK V4-32 of 3 quadwords to 0x20
        0u, 0u, 0u, 0x6C000040u | 2u << 16,                     // NOP x 3, UNPACK V4-32 of 2 quadwords to 0x40
        value, value + 1, value + 2, value + 3, value + 4, value + 5, value + 6, value + 7,
        0u, 0u, 0u, 0u,                                         // NOP x 4
        3u | 0u << 28, kVu1Memory + 0x200u, 0u, 0u,             // REFE: 3 quadwords from there
    };
    std::memcpy(ps2::g_ram + kTags, list, sizeof list);
    hw::write32(kQwc, 0);
    hw::write32(kTadr, kTags);
    hw::write32(kChcr, kChain | kTte | kStr);
    ps2::drain_vu_thread();
    u32 got[8];
    std::memcpy(got, ps2::g_vu1_mem + 0x400, sizeof got);
    for (u32 i = 0; i < 8; ++i)
        if (got[i] != value + i) return false;
    return true;
}

void advance(int cycles) {
    ps2::set_budget(ps2::g_cpu, cycles);
    ps2::g_cpu.budget = 0;
    ps2::preempt(ps2::g_cpu);
}

// 5. `vector_thread` is called when the program has answered everything: the vector thread sees the data only then.
bool signals_happen_once(const std::function<void()> &vector_thread) {
    const u32 list[6 * 4] = {
        5u | 7u << 28, 0u, 0u, 0u,               // END, 5 quadwords
        0u, 0u, 0u, 0x50000004u,                 // NOP x 3, DIRECT of 4 quadwords
        0x8003u, 1u << 28, 0xEu, 0u,             // a tag for three registers by address
        0x51u, 0xFFFFFFFFu, 0x60u, 0u,           // SIGNAL
        0u, 0u, 0x61u, 0u,                       // FINISH
        0x1ABE1u, 0xFFFFFFFFu, 0x62u, 0u,        // LABEL
    };
    const u64 answer = 0x1234567889ABCDEFull;
    std::memcpy(ps2::g_ram + kTags, list, sizeof list);
    advance(20000);  // a FINISH of the lists before this is through
    hw::write64(kCsr, 3);
    hw::write64(kSiglblid, 0);
    hw::write32(kQwc, 0);
    hw::write32(kTadr, kTags);
    hw::write32(kChcr, kChain | kStr);
    bool ok = hw::read64(kSiglblid) == 0x0001ABE100000051ull && (hw::read64(kCsr) & 1);
    for (u32 i = 0; i < 100 && !(hw::read64(kCsr) & 2); ++i) advance(200);
    ok = ok && (hw::read64(kCsr) & 2);
    hw::write64(kCsr, 3);
    hw::write64(kSiglblid, answer);
    vector_thread();
    ps2::drain_vu_thread();
    advance(20000);
    const u64 csr = hw::read64(kCsr) & 3, siglblid = hw::read64(kSiglblid);
    hw::write64(kSiglblid, 0);  // as the lists expect it
    if (csr || siglblid != answer)
        std::printf("  a second time: SIGNAL %s, FINISH %s, SIGLBLID %016llX\n", csr & 1 ? "yes" : "no", csr & 2 ? "yes" : "no", static_cast<unsigned long long>(siglblid));
    return ok && !csr && siglblid == answer;
}

// In place of the drawing thread: takes what the vector thread hands on, and keeps what came from DIRECT.
std::mutex g_drawn_lock;
Words g_drawn;
void drawing_thread() {
    namespace queue = ps2::gs::queue;
    queue::role() = queue::Role::Render;
    for (;;) {
        queue::Header h;
        const std::uint8_t *data = nullptr;
        while (queue::render().peek(h, data)) {
            if (h.type == queue::kGif && h.arg0 == 2) {
                const std::lock_guard<std::mutex> lock(g_drawn_lock);
                const std::size_t at = g_drawn.size();
                g_drawn.resize(at + h.arg1 * 4);
                std::memcpy(g_drawn.data() + at, data, h.arg1 * 16);
            }
            queue::render().pop(h);
        }
        queue::render().wait_for_work(4);
    }
}
Words drawn(std::size_t words) {  // the last messages may still be on the way
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);;) {
        {
            const std::lock_guard<std::mutex> lock(g_drawn_lock);
            if (g_drawn.size() >= words || std::chrono::steady_clock::now() > until) return std::move(g_drawn);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

}

int main(int argc, char **argv) {
    const u32 lists = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : 2000, seed = argc > 2 ? static_cast<u32>(std::atoi(argv[2])) : 1;
    ps2::boot(0x00100000u, {});
    hw::write32(0x1000E000u, 1);  // D_CTRL.DMAE
    const auto list_of = [&](u32 i) { g_rng.seed(seed * 1000003u + i); return make_list(); };

    std::vector<Result> want(lists);
    u64 words = 0;
    for (u32 i = 0; i < lists; ++i) {
        const Words w = list_of(i).w;
        words += w.size();
        want[i] = a_word_at_a_time(w);
        want[i].registers.push_back(1);  // the channel has ended
        hash(want[i]);
        compare(want[i], as_a_chain(lay_out(w), false), i, "as a chain, one thread");
    }
    if (!chain_through_vu1_memory(0)) ++g_failed, std::printf("FAIL: a chain through VU1 memory, one thread\n");
    if (!signals_happen_once([] {})) ++g_failed, std::printf("FAIL: SIGNAL, FINISH and LABEL by DIRECT, one thread\n");

    std::thread([] {  // a wait that never ends is a failure, not a test that hangs
        std::this_thread::sleep_for(std::chrono::seconds(300));
        std::printf("FAIL: no end after 300 s (a wait for the vector thread that nothing ends)\n");
        std::fflush(stdout);
        std::_Exit(1);
    }).detach();
    ps2::start_render_thread();
    std::thread(drawing_thread).detach();
    ps2::start_vu_thread();
    if (!signals_happen_once([] { std::thread(ps2::run_vu_thread).detach(); })) ++g_failed, std::printf("FAIL: SIGNAL, FINISH and LABEL by DIRECT, with a late vector thread\n");
    drawn(16);
    u32 stale = 0;
    for (u32 i = 0; i < 200; ++i) stale += !chain_through_vu1_memory(i);
    if (stale) ++g_failed, std::printf("FAIL: a chain through VU1 memory read old data in %u of 200 rounds\n", stale);
    Words direct;
    for (u32 i = 0; i < lists; ++i) {
        const Maker m = list_of(i);
        direct.insert(direct.end(), m.direct.begin(), m.direct.end());
        compare(want[i], as_a_chain(lay_out(m.w), true), i, "as a chain, with the vector thread");
    }
    if (drawn(direct.size()) != direct) ++g_failed, std::printf("FAIL: DIRECT's data reached the drawing thread changed or in another order\n");

    std::printf("vif stream: %u lists, %llu words, hash %016llx, %d failed\n", lists, static_cast<unsigned long long>(words), static_cast<unsigned long long>(g_hash), g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
