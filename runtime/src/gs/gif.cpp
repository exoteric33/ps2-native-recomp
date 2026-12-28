#include "gif.hpp"

#include "backend.hpp"
#include "gs.hpp"
#include "queue.hpp"
#include "../vif.hpp"
#include "../vu_micro.hpp"

#include "ps2/os.hpp"
#include "ps2/pace.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace ps2::gs::trace { extern int g_path; }  // gs.cpp: the path the draw trace (PS2_TRACE_DRAWS) prints

namespace ps2::gif {

namespace {

struct Path {
    bool active = false;
    std::uint8_t reserved[3]{};  // initialize the serialized alignment gap
    std::uint32_t nloop = 0, loop = 0, nreg = 0, reg = 0, flg = 0;
    std::uint64_t regs = 0;
    bool eop = false;
    bool address_data = false;
    std::uint8_t tail[6]{};
};
static_assert(sizeof(Path) == 40);

Path g_paths[4];
std::uint32_t g_stat = 0;
// Channel 2 (PATH3) finishes synchronously here; games that start PATH3 and immediately poll
// GIF_STAT for OPH (bit 9) and APATH (bits 10..11) to see PATH3 active before kicking VIF1
// (e.g. 007: Quantum of Solace, WRC 4) otherwise spin forever. Tie the busy window to EE cycle
// time (2 cycles per quadword — the same 128-bit bus rate used by VIF1 and IPU — with a small
// minimum so an immediate poll after a tiny transfer still sees it) rather than a read count, so
// a read much later (e.g. GTA Vice City polling GIF_STAT once per frame) always sees idle.
constexpr std::uint64_t kPath3MinBusyCycles = 64;
std::uint64_t g_path3_busy_until = 0;
std::uint64_t g_tags[4][4];

template <typename Sink>
void walk(Path &p, const std::uint8_t *data, std::uint32_t qwc, Sink &sink) {
    for (std::uint32_t i = 0; i < qwc; ++i) {
        Reg128 q;
        std::memcpy(&q, data + static_cast<std::size_t>(i) * 16, 16);
        if (!p.active) {
            p.nloop = static_cast<std::uint32_t>(q.d[0]) & 0x7FFFu;
            p.eop = (q.d[0] >> 15) & 1u;
            p.flg = static_cast<std::uint32_t>(q.d[0] >> 58) & 3u;
            p.nreg = static_cast<std::uint32_t>(q.d[0] >> 60) & 0xFu;
            if (!p.nreg) p.nreg = 16;
            p.regs = q.d[1];
            p.loop = 0;
            p.reg = 0;
            sink.tag(p, q);
            p.active = p.nloop != 0;
            continue;
        }
        switch (p.flg) {
        case 0: {
            // PACKED data is nearly all of a draw: take the qwords one after another with the loop counters in registers (the sink is a call
            // the compiler cannot see into, so with `p` in memory it would load and store them for every qword) and write them back at the end.
            std::uint32_t reg = p.reg, loop = p.loop;
            const std::uint32_t nreg = p.nreg, nloop = p.nloop;
            const std::uint64_t regs = p.regs;
            if (sink.runs(regs, nreg)) {
                // the rest of this tag's data, or of this message, in one call (gs::write_packed_run)
                const std::uint64_t left = static_cast<std::uint64_t>(nloop - loop) * nreg - reg;
                const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::uint64_t>(left, qwc - i));
                sink.packed_run(data + static_cast<std::size_t>(i) * 16, n, regs, nreg, reg);
                const std::uint64_t done = static_cast<std::uint64_t>(loop) * nreg + reg + n;
                p.loop = static_cast<std::uint32_t>(done / nreg);
                p.reg = static_cast<std::uint32_t>(done % nreg);
                if (p.loop >= nloop) p.active = false;
                i += n - 1;
                break;
            }
            for (;;) {
                sink.packed(static_cast<std::uint32_t>(regs >> (reg * 4)) & 0xFu, q);
                if (++reg >= nreg) {
                    reg = 0;
                    if (++loop >= nloop) {
                        p.active = false;
                        break;
                    }
                }
                if (i + 1 >= qwc) break;
                ++i;
                std::memcpy(&q, data + static_cast<std::size_t>(i) * 16, 16);
            }
            p.reg = reg;
            p.loop = loop;
            break;
        }
        case 1:
            for (int half = 0; half < 2 && p.active; ++half) {
                sink.reglist(static_cast<std::uint32_t>(p.regs >> (p.reg * 4)) & 0xFu, q.d[half]);
                if (++p.reg >= p.nreg) {
                    p.reg = 0;
                    if (++p.loop >= p.nloop) p.active = false;
                }
            }
            break;
        default: {
            const std::uint32_t run = std::min(qwc - i, p.nloop - p.loop);
            sink.image(data + static_cast<std::size_t>(i) * 16, run);
            p.loop += run;
            i += run - 1;
            if (p.loop >= p.nloop) p.active = false;
            break;
        }
        }
    }
}

// In the path argument of a GIF message: end that path's packet there (end_runaway_kick).
constexpr int kEndPacket = 0x100;
// The data of this message are a gs::TripTicket standing for qwc quadwords of image data: a depth download's bytes, sent back
// unchanged (gs.cpp).
constexpr int kTripFlag = 0x200;

// Signs that the GIF is reading something that is not a packet (vertex data taken for a tag, which then sprays the rest over random
// registers): writes to GS registers that do not exist, and XGKICK packets without an end. A game does neither on purpose. Counted
// per path on the drawing thread (render()), with the first of each kept, and printed by stats(), so a player's log shows which
// path and from which frame on (public issue #69, Nickelodeon Barnyard: about 15000 writes to every missing register).
struct Odd {
    std::uint64_t count = 0;
    std::uint32_t frame = 0, reg = 0, address = 0;
    char how = 0;  // 'a' an A+D address, 'p' a PACKED register descriptor, 'r' a REGLIST one
    std::uint64_t tag[2] = {0, 0};
};
Odd g_missing[4], g_runaway[4];
std::uint64_t g_last_tag[4][2];

// The GS registers by address (GS manual, register list; 0x7F is the address ps2sdk writes as a NOP, and 0x0F, a NOP as a PACKED
// descriptor, is what WRC 4 fills its register lists up with: a write there does nothing, like one to any address without a register).
constexpr std::uint64_t kRegsLow = 0xA8F000041FF0B7FFull, kRegsHigh = 0x80000007001FFFFFull;
bool exists(std::uint32_t reg) { return reg < 64 ? ((kRegsLow >> reg) & 1u) : reg < 128 && ((kRegsHigh >> (reg - 64)) & 1u); }

// The first of each is also printed at once: a run that freezes later never reaches stats().
void note(Odd &o, int path, std::uint32_t reg, char how, std::uint32_t address) {
    if (snapshot::speculating() || o.count++) return;
    o.frame = gs::present_frame();
    o.reg = reg;
    o.how = how;
    o.address = address;
    o.tag[0] = g_last_tag[path][0];
    o.tag[1] = g_last_tag[path][1];
    if (how)
        std::fprintf(stderr, "[gif] path %d writes a GS register that does not exist about frame %u (%s 0x%02X, packet tag %016llX %016llX)\n", path, o.frame,
                     how == 'a' ? "A+D address" : how == 'p' ? "PACKED descriptor" : "REGLIST descriptor", reg,
                     static_cast<unsigned long long>(o.tag[1]), static_cast<unsigned long long>(o.tag[0]));
    else
        std::fprintf(stderr, "[gif] path %d: an XGKICK packet did not end within VU1's data memory about frame %u (kicked at 0x%03X, last tag %016llX %016llX)\n",
                     path, o.frame, address, static_cast<unsigned long long>(o.tag[1]), static_cast<unsigned long long>(o.tag[0]));
}

struct GsSink {
    int path;
    void tag(const Path &p, const Reg128 &q) {
        ++g_tags[path][p.flg];
        g_last_tag[path][0] = q.d[0];
        g_last_tag[path][1] = q.d[1];
        gs::g_state.q = 1.0f;
        if (((q.d[0] >> 46) & 1u) && p.flg == 0) gs::write(0x00, (q.d[0] >> 47) & 0x7FFu);
    }
    void packed(std::uint32_t reg, const Reg128 &q) {
        // 0xB is the one PACKED descriptor the GS manual leaves reserved; 0xE is A+D, whose address byte must name a register.
        if ((reg == 0xEu && !exists(static_cast<std::uint32_t>(q.d[1]) & 0xFFu)) || reg == 0xBu) [[unlikely]]
            note(g_missing[path], path, reg == 0xEu ? static_cast<std::uint32_t>(q.d[1]) & 0xFFu : reg, reg == 0xEu ? 'a' : 'p', 0);
        gs::write_packed(reg, q);
    }
    // True when none of the tag's descriptors is A+D (0xE, whose address is checked qword by qword) or the reserved 0xB: its data can then
    // go to the GS in runs (packed_run) with no check per qword.
    static bool runs(std::uint64_t regs, std::uint32_t nreg) {
        for (std::uint32_t r = 0; r < nreg; ++r) {
            const std::uint32_t d = static_cast<std::uint32_t>(regs >> (r * 4)) & 0xFu;
            if (d == 0xEu || d == 0xBu) return false;
        }
        return true;
    }
    void packed_run(const std::uint8_t *data, std::uint32_t count, std::uint64_t regs, std::uint32_t nreg, std::uint32_t reg) {
        gs::write_packed_run(data, count, regs, nreg, reg);
    }
    void reglist(std::uint32_t reg, std::uint64_t value) {
        if (reg == 0xBu || reg == 0xEu) [[unlikely]] note(g_missing[path], path, reg, 'r', 0);
        gs::write(reg, value);
    }
    void image(const std::uint8_t *data, std::uint32_t qwords) { gs::write_image(data, qwords); }
};

// PATH1's SIGNAL, FINISH and LABEL (gif.hpp): found by the thread that runs VU1 (the emulation thread or the vector thread), kept here
// in order until the emulation thread hands them on. Each carries the number of fences (path1_fence) that thread had passed when it found
// it, so the emulation thread can tell what was sent before a fence it posted. The count lets a delivery with nothing waiting skip the lock.
struct Found {
    std::uint32_t reg, fence;
    std::uint64_t value;
};
std::mutex g_path1_lock;
std::vector<Found> g_path1;
std::atomic<std::uint32_t> g_path1_count{0};
std::atomic<std::uint32_t> g_path1_fences{0};  // written only by the thread that runs VU1
std::uint64_t g_path1_delivered = 0;

void keep_path1(std::uint32_t reg, std::uint64_t value) {
    std::lock_guard<std::mutex> lock(g_path1_lock);
    g_path1.push_back({reg, g_path1_fences.load(std::memory_order_relaxed), value});
    g_path1_count.fetch_add(1, std::memory_order_release);
}

// `path1`: the packet is an XGKICK one, read by the thread that runs VU1. Its SIGNAL, FINISH and LABEL are kept for deliver_path1, and
// the transfer registers are noted only on the emulation thread (they are its shadow; with the vector thread on it does not see them,
// as before). FRAME_1/2 (0x4C/0x4D) go where SIGNAL goes, in console time like it: the picture pace's second sign of a new picture
// (gs::frame_set, ps2/pace.hpp into_shown). PATH1's are kept with the others, so the emulation thread compares them with the shown buffer.
void scan(Path &p, const std::uint8_t *data, std::uint32_t qwc, bool path1 = false, int path = 0) {
    std::uint32_t i = 0;
    while (i < qwc) {
        Reg128 q;
        if (!p.active) {
            std::memcpy(&q, data + static_cast<std::size_t>(i) * 16, 16);
            p.nloop = static_cast<std::uint32_t>(q.d[0]) & 0x7FFFu;
            p.flg = static_cast<std::uint32_t>(q.d[0] >> 58) & 3u;
            p.nreg = static_cast<std::uint32_t>(q.d[0] >> 60) & 0xFu;
            if (!p.nreg) p.nreg = 16;
            p.regs = q.d[1];
            p.loop = 0;
            p.reg = 0;
            p.address_data = false;
            if (p.flg == 0)
                for (std::uint32_t r = 0; r < p.nreg; ++r) p.address_data = p.address_data || ((p.regs >> (r * 4)) & 0xFu) == 0xEu;
            p.active = p.nloop != 0;
            ++i;
            continue;
        }
        if (p.flg == 0 && p.address_data) {
            for (; i < qwc && p.active; ++i) {
                const std::uint8_t *at = data + static_cast<std::size_t>(i) * 16;
                if (((p.regs >> (p.reg * 4)) & 0xFu) == 0xEu && ((at[8] >= 0x50 && at[8] <= 0x62) || (at[8] & 0xFEu) == 0x4Cu)) {
                    std::uint64_t value;
                    std::memcpy(&value, at, 8);
                    if (at[8] < 0x50) {
                        if (path1) keep_path1(at[8], value);
                        else gs::frame_set(path, value);
                    } else if (at[8] >= 0x60) {
                        if (path1) keep_path1(at[8], value);
                        else gs::signal(at[8], value);
                    } else if (at[8] <= 0x53 && (!path1 || gs::queue::role() != gs::queue::Role::Vu)) {
                        gs::note_transfer(at[8], value);
                    }
                }
                if (++p.reg >= p.nreg) {
                    p.reg = 0;
                    if (++p.loop >= p.nloop) p.active = false;
                }
            }
            continue;
        }
        const std::uint64_t done = static_cast<std::uint64_t>(p.loop) * p.nreg + p.reg;
        const std::uint64_t left = static_cast<std::uint64_t>(p.nloop) * p.nreg - done;
        std::uint64_t take, used;
        if (p.flg == 0) {
            take = used = std::min<std::uint64_t>(left, qwc - i);
        } else if (p.flg == 1) {
            take = std::min<std::uint64_t>((left + 1) / 2, qwc - i);
            used = std::min<std::uint64_t>(take * 2, left);
        } else {
            take = std::min<std::uint64_t>(p.nloop - p.loop, qwc - i);
            p.loop += static_cast<std::uint32_t>(take);
            if (p.loop >= p.nloop) p.active = false;
            i += static_cast<std::uint32_t>(take);
            continue;
        }
        p.loop = static_cast<std::uint32_t>((done + used) / p.nreg);
        p.reg = static_cast<std::uint32_t>((done + used) % p.nreg);
        if (used == left) p.active = false;
        i += static_cast<std::uint32_t>(take);
    }
}

Path g_scan[4];

// PATH3 under VIF1's MSKPATH3: while the mask is up a real GIF leaves channel 2's data
// waiting, and a mask that comes up while a packet is under way stops PATH3 at the packet's
// end (the tag with EOP). Games stream textures through a few slots of GS memory this way:
// the VIF1 list drops the mask and raises it again right away before each draw that needs
// the next texture, which lets exactly one packet through, and leaves it down at the end of
// the list, which lets the rest through. Channel 2 finishes at once here, so its data is
// held until then, in the thread that runs VIF1 for real so that it reaches the GS in order
// with VIF1's own.
struct Held {
    bool masked = false, mid_packet = false, flowing = false;
    std::uint64_t left = 0;
    bool eop = false;
    std::vector<std::uint8_t> data;
} g_held;

bool hold_here() { return !gs::queue::vu_active() || gs::queue::role() == gs::queue::Role::Vu; }

// The emulation thread reads PATH2 and PATH3 packets for SIGNAL, FINISH and LABEL before it sends them on (the vector thread only passes
// them on). PATH1 packets come only from the thread that runs VU1, which reads them itself (g_scan[1] is that thread's).
void scan_here(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (path == 1) scan(g_scan[1], data, qwc, true, 1);
    else if (gs::queue::role() != gs::queue::Role::Vu) scan(g_scan[path], data, qwc, false, path);
}

void out(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (!qwc) return;
    if (!gs::queue::active()) {
        if (gs::backend_on()) {  // another renderer does not hand SIGNAL, FINISH and LABEL on: they are read here, as with threads
            scan_here(path, data, qwc);
            render(path, data, qwc);
            return;
        }
        if (path == 1) {  // one thread: PATH1's SIGNAL, FINISH and LABEL wait for deliver_path1 here too, so the run matches one with threads
            scan(g_scan[1], data, qwc, true, 1);
            gs::path1_drawing(true);
            render(path, data, qwc);
            gs::path1_drawing(false);
            return;
        }
        render(path, data, qwc);
        return;
    }
    if (path & kTripFlag) {  // a ticket the vector thread passes on
        gs::queue::post(gs::queue::kGif, static_cast<std::uint32_t>(path), qwc, data, sizeof(gs::TripTicket));
        return;
    }
    if (gs::TripTicket ticket; gs::trip_match(data, qwc, ticket)) {
        // a depth download's bytes going back untouched: the ticket goes instead (the scan reads image data only if it is not)
        scan_here(path, data, qwc);
        gs::queue::post(gs::queue::kGif, static_cast<std::uint32_t>(path | kTripFlag), qwc, &ticket, sizeof ticket);
        return;
    }
    scan_here(path, data, qwc);
    gs::queue::post(gs::queue::kGif, static_cast<std::uint32_t>(path), qwc, data, qwc * 16);
}

// How many of these qwords belong to the packet under way; mid_packet is left set when
// the packet goes on past them.
std::uint32_t packet_length(const std::uint8_t *data, std::uint32_t qwc) {
    Held &h = g_held;
    std::uint32_t i = 0;
    while (i < qwc) {
        if (!h.left) {
            std::uint64_t tag;
            std::memcpy(&tag, data + static_cast<std::size_t>(i) * 16, 8);
            const std::uint64_t nloop = tag & 0x7FFFu, flg = (tag >> 58) & 3u;
            std::uint64_t nreg = (tag >> 60) & 0xFu;
            if (!nreg) nreg = 16;
            h.eop = (tag >> 15) & 1u;
            h.left = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
            h.mid_packet = true;
            ++i;
        } else {
            const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::uint64_t>(h.left, qwc - i));
            h.left -= take;
            i += take;
        }
        if (!h.left && h.eop) {
            h.mid_packet = false;
            return i;
        }
    }
    return qwc;
}

// Lets held data out while PATH3 may run; with only_one, just the next packet.
void release(bool only_one) {
    Held &h = g_held;
    std::size_t done = 0;
    const std::uint32_t total = static_cast<std::uint32_t>(h.data.size() / 16);
    while (done < total && (!h.masked || h.mid_packet)) {
        const std::uint8_t *at = h.data.data() + done * 16;
        const std::uint32_t n = packet_length(at, static_cast<std::uint32_t>(total - done));
        out(3, at, n);
        done += n;
        if (only_one && !h.mid_packet) break;
    }
    h.data.erase(h.data.begin(), h.data.begin() + static_cast<std::ptrdiff_t>(done * 16));
}

}

// The emulation thread's: this run has handed PATH1 writes on since it started or since its last state save or load, so it hands them on
// at every delivery point from now on, not only at a vblank. Read inline by deliver_path1 and path1_live (gif.hpp).
bool g_path1_live = false;

// The queue of PATH3 uploads that wait for a TEXFLUSH (below, before transfer)
namespace texq {
void drop();
void end_path1();
}

void drop_held() {
    const bool masked = g_held.masked;
    texq::drop();
    g_held = Held{};
    g_held.masked = masked;
}

void reset() {
    g_stat = 0;
    g_path3_busy_until = 0;
    if (hold_here()) {
        drop_held();
        g_scan[1] = Path{};  // PATH1's reader belongs to the thread that runs VU1; the vector thread resets its own (reset_path1_scan)
    }
    if (gs::backend_on()) g_scan[0] = g_scan[2] = g_scan[3] = Path{};
    if (gs::queue::active()) {
        g_scan[0] = g_scan[2] = g_scan[3] = Path{};
        gs::queue::post(gs::queue::kGifReset, 0, 0, nullptr, 0);
        return;
    }
    render_reset();
}

void render_reset() {
    for (Path &p : g_paths) p = Path{};
    if (const gs::Backend *b = gs::backend()) b->gif_reset();
}

// Another renderer reads the packets itself (gs/backend.hpp). After a loaded state it first gets the packets that were under way.
bool g_paths_loaded = false;

static void render_other(const gs::Backend &b, int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (g_paths_loaded) [[unlikely]] {
        g_paths_loaded = false;
        gs::PathState to[4] = {};
        for (int i = 1; i < 4; ++i) {
            const Path &p = g_paths[i];
            if (!p.active) continue;
            to[i].tag[0] = (p.nloop - p.loop) | (p.eop ? 1u << 15 : 0u) | (static_cast<std::uint64_t>(p.flg) << 58) | (static_cast<std::uint64_t>(p.nreg & 15u) << 60);
            to[i].tag[1] = p.regs;
            to[i].reg = p.reg;
        }
        b.load_paths(to);
    }
    if (path & kEndPacket) [[unlikely]] {
        note(g_runaway[path & 3], path & 3, 0, 0, qwc);
        b.end_packet(path & 3);
        return;
    }
    if (path & kTripFlag) [[unlikely]] {  // as in render() below; the renderer knows its own packets
        path &= 3;
        gs::TripTicket ticket;
        std::memcpy(&ticket, data, sizeof ticket);
        if (gs::trip_restore(ticket, qwc, path)) return;
        std::vector<std::uint8_t> bytes = gs::trip_bytes(ticket);
        bytes.resize(static_cast<std::size_t>(qwc) * 16);
        b.transfer(path, bytes.data(), qwc);
        return;
    }
    b.transfer(path & 3, data, qwc);
}

void render(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (const gs::Backend *b = gs::backend()) [[unlikely]] {
        render_other(*b, path, data, qwc);
        return;
    }
    gs::trace::g_path = path & 3;  // one store a message; the draw trace prints it with each shape
    if (path & kTripFlag) [[unlikely]] {
        path &= 3;
        gs::TripTicket ticket;
        std::memcpy(&ticket, data, sizeof ticket);
        Path &p = g_paths[path];
        if (p.active && p.flg >= 2 && p.nloop - p.loop >= qwc && gs::trip_restore(ticket, qwc, path)) {  // as walk() takes image data
            p.loop += qwc;
            if (p.loop >= p.nloop) p.active = false;
            return;
        }
        const std::vector<std::uint8_t> &bytes = gs::trip_bytes(ticket);
        const std::vector<std::uint8_t> none(bytes.size() >= static_cast<std::size_t>(qwc) * 16 ? 0 : static_cast<std::size_t>(qwc) * 16);
        GsSink sink{path};
        walk(p, none.empty() ? bytes.data() : none.data(), qwc, sink);
        return;
    }
    if (path & kEndPacket) [[unlikely]] {
        path &= 3;
        note(g_runaway[path], path, 0, 0, qwc);  // qwc carries the kick address here
        g_paths[path].active = false;
        return;
    }
    GsSink sink{path};
    walk(g_paths[path], data, qwc, sink);
}

// VU1's GIF reads a kicked packet round the data memory until a tag with EOP has had all its data, and the next XGKICK waits for
// that and then starts with a tag of its own (EE manual, PATH1). vu::xgkick sends at most one pass over the memory and stops before a
// tag whose data is more than the memory holds; when the packet has not ended by then (only a tag that is not one, such as vertex
// data, does that) this ends it, in order with the data, so the next kick is read as a new packet instead of as more of this one. Without it one bad tag with a large NLOOP swallowed the
// packets of many kicks after it and sprayed them over random GS registers.
void end_runaway_kick(std::uint32_t address) {
    g_scan[1].active = false;
    texq::end_path1();
    if (!gs::queue::active()) {
        render(1 | kEndPacket, nullptr, address);
        return;
    }
    gs::queue::post(gs::queue::kGif, static_cast<std::uint32_t>(1 | kEndPacket), address, nullptr, 0);
}

static void transfer_now(int path, const std::uint8_t *data, std::uint32_t qwc);

// PATH3 uploads that real hardware interleaves with PATH1/PATH2 draws by timing (switch PS2_PATH3_TEXFLUSH_QUEUE, off unless set; read
// on first use, so switches.txt can set it). Gradius V's movies decode a frame into six 256x256 tiles, send them one after the other by
// GIF DMA to the same GS address and then start one VIF1 chain that draws six quads, each after a FLUSHA and a TEXFLUSH. On a console
// the transfers take time and run beside VIF1, whose FLUSHA waits for each one, so every quad gets its own tile. Here a DMA finishes
// when it starts and VIF1 runs after it, so all six tiles landed before the first quad and every quad drew the last tile: the picture
// came out as a grid of one repeated tile. With the switch on, an upload to the same place (BITBLTBUF, TRXPOS and TRXREG) as the one
// before it, with no TEXFLUSH from PATH1 or PATH2 in between, is held; each TEXFLUSH that finds no upload since the last one lets the
// next held upload out just before it. A new upload that finds the others still held (nobody drew them) sends them on first.
namespace texq {

// The games that get it without the switch, by the serial of their disc; PS2_PATH3_TEXFLUSH_QUEUE=0 turns it off for them, =1 on for
// any other game.
constexpr const char *kListed[] = {
    "SLUS-20712",  // Gradius V (USA): its movies, intro first, came out as a grid of one tile
    // Europe and Japan: the same game, not tried. An entry does nothing unless a game sends two uploads to the same place with no
    // TEXFLUSH between them.
    "SLES-52095",
    "SLPM-62462",
    "SLPM-62621",
};

bool on() {
    static const bool value = [] {
        const std::string serial = pace::serial_of(g_options.program_path);
        const std::string set = os::env("PS2_PATH3_TEXFLUSH_QUEUE");
        const bool listed = std::any_of(std::begin(kListed), std::end(kListed), [&](const char *s) { return serial == s; });
        const bool chosen = set.empty() ? listed : set != "0";
        if (chosen)
            std::fprintf(stderr, "[gif] PATH3 uploads to the place of the one before wait for the next TEXFLUSH (%s)\n",
                         set.empty() ? ("built-in list for " + serial).c_str() : "PS2_PATH3_TEXFLUSH_QUEUE");
        return chosen;
    }();
    return value;
}

struct Unit {
    std::vector<std::uint8_t> bytes;
};
constexpr std::size_t kMostHeld = 4u << 20;  // bytes: as much as the GS has memory. More than that was not meant to be drawn tile by tile

// A GIF tag reader for one path: where it is in the current tag.
struct Reader {
    std::uint64_t left = 0;  // qwords of data still to come in this tag
    std::uint32_t flg = 0, nreg = 0, j = 0;
    std::uint64_t regs = 0;
};

struct State {
    Reader path3, other[3];
    std::vector<std::uint8_t> tag_bytes;  // PATH3: the packed or reglist tag being read, kept whole until its end
    std::uint64_t key[3] = {}, last_key[3] = {};
    bool key_seen = false, have_last = false;
    bool in_order = false;  // the PATH3 tag being read draws, copies or reads back: it needs what was sent before it
    int since_flush = 0;  // PATH3 uploads that went to the GS since the last TEXFLUSH of PATH1 or PATH2
    std::vector<Unit> held;
};
State g;

std::uint64_t data_left(std::uint64_t tag) {
    const std::uint64_t nloop = tag & 0x7FFFu, flg = (tag >> 58) & 3u;
    std::uint64_t nreg = (tag >> 60) & 0xFu;
    if (!nreg) nreg = 16;
    return flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
}

void start_tag(Reader &r, const std::uint8_t *q) {
    std::uint64_t tag, regs;
    std::memcpy(&tag, q, 8);
    std::memcpy(&regs, q + 8, 8);
    r.flg = static_cast<std::uint32_t>((tag >> 58) & 3u);
    r.nreg = static_cast<std::uint32_t>((tag >> 60) & 0xFu);
    if (!r.nreg) r.nreg = 16;
    r.regs = regs;
    r.j = 0;
    r.left = data_left(tag);
}

int packed_register(Reader &r, const std::uint8_t *q, std::uint64_t &value);

// Data that does not come through the reader (a depth trip's ticket stands for image data): pass over it.
void skip(Reader &r, std::uint32_t qwc) { r.left -= std::min<std::uint64_t>(r.left, qwc); }

// PATH3 in its order: behind what is held, or straight on.
void send_on(const std::uint8_t *data, std::uint32_t qwc) {
    if (g.held.empty()) transfer_now(3, data, qwc);
    else g.held.back().bytes.insert(g.held.back().bytes.end(), data, data + static_cast<std::size_t>(qwc) * 16);
}

// SIGNAL, FINISH and LABEL never wait with a held upload: the vector thread's emulation side has read them before (scan_here), and the
// game may wait for them before it starts the VIF1 list that would let the upload out. They go on alone; the held tag gets a NOP there.
void signals_first(std::vector<std::uint8_t> &tag_bytes) {
    Reader r;
    start_tag(r, tag_bytes.data());
    for (std::size_t at = 16; r.flg == 0 && at < tag_bytes.size(); at += 16) {
        std::uint64_t value;
        const int reg = packed_register(r, tag_bytes.data() + at, value);
        if (reg < 0x60 || reg > 0x62) continue;
        const std::uint64_t alone[4] = {1ull | (1ull << 15) | (1ull << 60), 0xE, value, static_cast<std::uint64_t>(reg)};
        transfer_now(3, reinterpret_cast<const std::uint8_t *>(alone), 2);
        tag_bytes[at + 8] = 0x7F;
    }
}

// One data qword of a PACKED tag: the register it writes when it is an A+D one (else -1), and its value.
int packed_register(Reader &r, const std::uint8_t *q, std::uint64_t &value) {
    const std::uint32_t desc = static_cast<std::uint32_t>((r.regs >> (4 * r.j)) & 0xFu);
    r.j = (r.j + 1) % r.nreg;
    if (r.flg != 0 || desc != 0xE) return -1;
    std::memcpy(&value, q, 8);
    return q[8];
}

void send_held_one() {
    if (g.held.empty()) return;
    Unit u = std::move(g.held.front());
    g.held.erase(g.held.begin());
    transfer_now(3, u.bytes.data(), static_cast<std::uint32_t>(u.bytes.size() / 16));
    ++g.since_flush;
}

void send_held_all() {
    while (!g.held.empty()) send_held_one();
}

// PATH1 or PATH2 data: a TEXFLUSH in it lets the next held upload out first.
void scan_other(int path, const std::uint8_t *data, std::uint32_t qwc) {
    Reader &r = g.other[path];
    bool flush = false;
    for (std::uint32_t i = 0; i < qwc; ++i) {
        const std::uint8_t *q = data + static_cast<std::size_t>(i) * 16;
        if (!r.left) {
            start_tag(r, q);
            continue;
        }
        --r.left;
        std::uint64_t value;
        if (r.flg == 0 && packed_register(r, q, value) == 0x3F) flush = true;
    }
    if (!flush) return;
    if (!g.since_flush) send_held_one();
    g.since_flush = 0;
}

// A whole PACKED or REGLIST tag of PATH3: an upload's setup (it writes TRXDIR) is held or sent on, anything else keeps its place.
void end_path3_tag() {
    std::vector<std::uint8_t> bytes;
    bytes.swap(g.tag_bytes);
    const std::uint32_t qwc = static_cast<std::uint32_t>(bytes.size() / 16);
    const bool in_order = std::exchange(g.in_order, false);
    if (!g.key_seen) {
        if (in_order) send_held_all();
        if (!g.held.empty()) signals_first(bytes);
        send_on(bytes.data(), qwc);
        return;
    }
    g.key_seen = false;
    const bool same = g.have_last && std::equal(g.key, g.key + 3, g.last_key);
    std::copy(g.key, g.key + 3, g.last_key);
    g.have_last = true;
    std::size_t waiting = 0;
    for (const Unit &u : g.held) waiting += u.bytes.size();
    if (same && !in_order && g.since_flush > 0 && !g_held.masked && waiting < kMostHeld) {  // under the mask the VIF1 list hands them out itself
        signals_first(bytes);
        g.held.push_back(Unit{std::move(bytes)});
        return;
    }
    send_held_all();  // left over: nothing drew them, so they go before the new one, in their order
    transfer_now(3, bytes.data(), qwc);
    ++g.since_flush;
}

void feed_path3(const std::uint8_t *data, std::uint32_t qwc) {
    Reader &r = g.path3;
    std::uint32_t i = 0;
    while (i < qwc) {
        const std::uint8_t *q = data + static_cast<std::size_t>(i) * 16;
        if (!r.left) {
            start_tag(r, q);
            ++i;
            if (r.flg >= 2) {  // IMAGE: an upload may have several of them, each keeps its place
                send_on(q, 1);
                continue;
            }
            g.tag_bytes.assign(q, q + 16);
            for (std::uint32_t n = 0; n < r.nreg; ++n) {  // XYZF2 and XYZ2, the registers that draw
                const std::uint32_t desc = static_cast<std::uint32_t>(r.regs >> (4 * n)) & 0xFu;
                g.in_order |= r.left && (desc == 4 || desc == 5);
            }
            if (!r.left) end_path3_tag();
            continue;
        }
        if (r.flg >= 2) {
            const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::uint64_t>(r.left, qwc - i));
            send_on(q, take);
            r.left -= take;
            i += take;
            continue;
        }
        std::uint64_t value;
        const int reg = packed_register(r, q, value);
        if (reg == 0x50) g.key[0] = value;
        else if (reg == 0x51) g.key[1] = value;
        else if (reg == 0x52) g.key[2] = value;
        else if (reg == 0x53 && (value & 3u) == 0) g.key_seen = true;  // TRXDIR 0: EE to GS
        else if (reg == 0x53 || reg == 0x04 || reg == 0x05) g.in_order = true;
        g.tag_bytes.insert(g.tag_bytes.end(), q, q + 16);
        --r.left;
        ++i;
        if (!r.left) end_path3_tag();
    }
}

// Nothing waits any more and every reader starts anew. What was held had been sent by the game, so a GIF reset does not lose it.
void drop() {
    send_held_all();
    if (!g.tag_bytes.empty()) transfer_now(3, g.tag_bytes.data(), static_cast<std::uint32_t>(g.tag_bytes.size() / 16));
    g = State{};
}

// An XGKICK packet without an end was cut (end_runaway_kick)
void end_path1() { g.other[1] = Reader{}; }

// PATH3's reader is ahead of the GS, which stands between two tags.
bool ahead() { return !g.held.empty() || !g.tag_bytes.empty(); }

// The part of a save state (since version 15) and of a checkpoint: a film's tiles wait here over a vertical blank, where states are made.
// Without it (an older state, or one of a run without the queue) the readers begin where the GIF's own stand (`at`).
void state(ps2::state::Stream &s, const Path (&at)[4]) {
    bool there = s.saving() && on();
    if (s.transient() || s.version() >= 15) s.pod(there);
    if (s.loading()) g = State{};
    if (there) {
        for (Reader *r : {&g.path3, &g.other[0], &g.other[1], &g.other[2]}) {
            s.pod(r->left);
            s.pod(r->flg);
            s.pod(r->nreg);
            s.pod(r->j);
            s.pod(r->regs);
        }
        s.vec(g.tag_bytes);
        s.pod(g.key);
        s.pod(g.last_key);
        s.pod(g.key_seen);
        s.pod(g.have_last);
        s.pod(g.in_order);
        s.pod(g.since_flush);
        s.vec(g.held, [&s](Unit &u) { s.vec(u.bytes); });
        if (s.saving() || on()) return;
        g = State{};  // saved with the queue, loaded without: the tiles that waited are left out
    }
    if (s.saving()) return;
    for (int p = 1; p < 4; ++p) {
        if (!at[p].active) continue;
        Reader &r = p == 3 ? g.path3 : g.other[p];
        const std::uint64_t left = static_cast<std::uint64_t>(at[p].nloop - at[p].loop) * at[p].nreg - at[p].reg;
        r.left = at[p].flg == 0 ? left : at[p].flg == 1 ? (left + 1) / 2 : at[p].nloop - at[p].loop;
        r.flg = at[p].flg;
        r.nreg = at[p].nreg;
        r.j = at[p].reg;
        r.regs = at[p].regs;
    }
}

}  // namespace texq

void transfer(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if ((path & 3) == 3 && qwc > 0 && gs::queue::role() != gs::queue::Role::Vu) {
        const std::uint64_t t = now();
        const std::uint64_t start = std::max(g_path3_busy_until, t);
        g_path3_busy_until = std::max(start + std::uint64_t{2} * qwc, t + kPath3MinBusyCycles);
    }
    // every packet goes through the readers (the mask is handled after them, in transfer_now), so they never lose their place
    if (texq::on() && !(path & kEndPacket) && qwc && hold_here()) [[unlikely]] {
        if ((path & 3) == 3) {
            if (!(path & kTripFlag)) {
                texq::feed_path3(data, qwc);
                return;
            }
            if (texq::ahead() || texq::g.path3.flg < 2 || texq::g.path3.left < qwc) {  // it would be held: as bytes, then
                gs::TripTicket ticket;
                std::memcpy(&ticket, data, sizeof ticket);
                std::vector<std::uint8_t> bytes = gs::trip_fetch(ticket);
                bytes.resize(static_cast<std::size_t>(qwc) * 16);
                texq::feed_path3(bytes.data(), qwc);
                return;
            }
            texq::skip(texq::g.path3, qwc);
        } else if (path & kTripFlag) {
            texq::skip(texq::g.other[path & 3], qwc);
        } else {
            texq::scan_other(path, data, qwc);
        }
    }
    transfer_now(path, data, qwc);
}

static void transfer_now(int path, const std::uint8_t *data, std::uint32_t qwc) {
    if (path & kEndPacket) [[unlikely]] {  // the message above, should it come through the vector thread's queue
        end_runaway_kick(qwc);
        return;
    }
    Held &h = g_held;
    if (path & kTripFlag) [[unlikely]] {  // a depth trip's ticket (out() above, or VIF1 DIRECT data: transfer_ticket), here on the vector thread
        if (h.flowing && !h.masked) {  // as below: once the mask is down, whatever is still held goes ahead of anything new
            h.flowing = false;
            release(false);
        }
        if ((path & 3) == 3) {
            if (!h.data.empty() || (h.masked && !h.mid_packet) || h.left < qwc) {  // it would be held or cut: as bytes, then
                gs::TripTicket ticket;
                std::memcpy(&ticket, data, sizeof ticket);
                std::vector<std::uint8_t> bytes = gs::trip_fetch(ticket);
                bytes.resize(static_cast<std::size_t>(qwc) * 16);
                transfer_now(3, bytes.data(), qwc);
                return;
            }
            h.left -= qwc;  // what packet_length does with data inside a tag
            if (!h.left && h.eop) h.mid_packet = false;
        }
        out(path, data, qwc);
        return;
    }
    if (!hold_here()) {
        out(path, data, qwc);
        return;
    }
    // Once the mask is down, whatever is still held goes ahead of anything new.
    if (h.flowing && !h.masked) {
        h.flowing = false;
        release(false);
    }
    if (path != 3) {
        out(path, data, qwc);
        return;
    }
    if (h.data.empty() && (!h.masked || h.mid_packet)) {
        std::uint32_t done = 0;
        while (done < qwc && (!h.masked || h.mid_packet)) done += packet_length(data + static_cast<std::size_t>(done) * 16, qwc - done);
        out(3, data, done);
        data += static_cast<std::size_t>(done) * 16;
        qwc -= done;
    }
    h.data.insert(h.data.end(), data, data + static_cast<std::size_t>(qwc) * 16);
}

void transfer_ticket(int path, const gs::TripTicket &ticket, std::uint32_t qwc) {
    transfer(path | kTripFlag, reinterpret_cast<const std::uint8_t *>(&ticket), qwc);
}

void scan_signals(int path, const std::uint8_t *data, std::uint32_t qwc) { scan(g_scan[path], data, qwc, false, path); }

namespace {
std::uint64_t g_path1_waits = 0;  // deliveries that had to let the vector thread finish first (stats)
bool trace_path1() {
    static const bool on = std::getenv("PS2_TRACE_PATH1") != nullptr;  // debugging: a line for every PATH1 SIGNAL, FINISH and LABEL handed on
    return on;
}

// Hands on, in order, everything kept (all) or what was found before the thread that runs VU1 passed fence `before`.
bool hand_on(bool all, std::uint32_t before) {
    if (!g_path1_count.load(std::memory_order_acquire)) return false;
    std::vector<Found> found;
    {
        std::lock_guard<std::mutex> lock(g_path1_lock);
        std::size_t n = 0;
        while (n < g_path1.size() && (all || static_cast<std::int32_t>(g_path1[n].fence - before) < 0)) ++n;
        found.assign(g_path1.begin(), g_path1.begin() + static_cast<std::ptrdiff_t>(n));
        g_path1.erase(g_path1.begin(), g_path1.begin() + static_cast<std::ptrdiff_t>(n));
        g_path1_count.store(static_cast<std::uint32_t>(g_path1.size()), std::memory_order_relaxed);
    }
    // FRAME_1/2 are kept for the picture pace only: they do not make the run hand PATH1's on at every delivery point (g_path1_live), and a
    // delivery of only them is no delivery to the callers (a game that sends no SIGNAL, FINISH or LABEL by PATH1 runs as before).
    std::size_t signals = 0;
    for (const Found &f : found) {
        if (f.reg < 0x60) {
            gs::frame_set(1, f.value);
            continue;
        }
        ++signals;
        if (trace_path1() && !snapshot::speculating())
            std::fprintf(stderr, "[gif] PATH1 %s 0x%016llX handed to the GS at cycle %llu (frame %llu)\n", f.reg == 0x60 ? "SIGNAL" : f.reg == 0x61 ? "FINISH" : "LABEL",
                         static_cast<unsigned long long>(f.value), static_cast<unsigned long long>(now()), static_cast<unsigned long long>(frame_count()));
        gs::signal(f.reg, f.value);
    }
    g_path1_delivered += signals;
    if (signals) g_path1_live = true;
    return signals != 0;
}

// Everything the emulation thread sent before this point has been read for PATH1 writes: with the vector thread on, an empty queue
// means it has (a message is taken off after its work); otherwise it is let finish first.
void read_all_sent() {
    if (gs::queue::vu_active() && gs::queue::role() == gs::queue::Role::Emulation && !gs::queue::vu().empty()) {
        ++g_path1_waits;
        drain_vu_thread();
    }
}

}

// Only called once the run is live (deliver_path1 in gif.hpp checks that inline): a run that has not used them yet gets them at the
// vblank (deliver_path1_before) and pays nothing at the delivery points.
bool deliver_path1_live() {
    read_all_sent();
    return hand_on(true, 0);
}

void deliver_path1_before(std::uint32_t fence) { hand_on(false, fence); }

void path1_fence() { g_path1_fences.store(g_path1_fences.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }

void save_path1() {
    read_all_sent();
    hand_on(true, 0);
    g_path1_live = false;
}

void forget_path1() {
    std::lock_guard<std::mutex> lock(g_path1_lock);
    g_path1.clear();
    g_path1_count.store(0, std::memory_order_relaxed);
    g_path1_live = false;
}

void reset_path1_scan() { g_scan[1] = Path{}; }

bool busy(int path) { return g_paths[path].active; }

void stats() {
    for (int p = 1; p < 4; ++p)
        std::fprintf(stderr, "[gif] path %d tags: packed %llu reglist %llu image %llu\n", p,
                     static_cast<unsigned long long>(g_tags[p][0]), static_cast<unsigned long long>(g_tags[p][1]),
                     static_cast<unsigned long long>(g_tags[p][2] + g_tags[p][3]));
    for (int p = 1; p < 4; ++p) {
        if (const Odd &o = g_missing[p]; o.count)
            std::fprintf(stderr, "[gif] path %d: %llu writes to GS registers that do not exist (the first about frame %u): the GIF read something that is not a packet\n",
                         p, static_cast<unsigned long long>(o.count), o.frame);
        if (const Odd &o = g_runaway[p]; o.count)
            std::fprintf(stderr, "[gif] path %d: %llu XGKICK packets did not end within VU1's data memory (the first about frame %u); each was cut there\n",
                         p, static_cast<unsigned long long>(o.count), o.frame);
    }
    vu::runaway_summary();
    if (g_path1_delivered || trace_path1())
        std::fprintf(stderr, "[gif] path 1: %llu SIGNAL, FINISH and LABEL writes handed to the GS; the emulation thread waited %llu times for the vector thread to read its packets first\n",
                     static_cast<unsigned long long>(g_path1_delivered), static_cast<unsigned long long>(g_path1_waits));
}

std::uint32_t read(std::uint32_t a) {
    // While PATH3 is masked a real GIF holds the stalled channel 2 transfer in its FIFO, and
    // games wait for FQC to read non-zero before they touch the GS; channel 2 finishes at
    // once here, so report the FIFO full for as long as the mask is up.
    if ((a & 0xF0u) == 0x20u) {
        std::uint32_t v = g_stat | ((g_stat & 2u) ? 16u << 24 : 0u);
        if (!(g_stat & 2u) && now() < g_path3_busy_until) {
            v |= (1u << 9) | (3u << 10);  // OPH = 1, APATH = 3 (PATH3)
        }
        return v;
    }
    return 0;
}

void write(std::uint32_t a, std::uint32_t v) {
    if ((a & 0xF0u) == 0x00u && (v & 1u)) reset();
    if ((a & 0xF0u) == 0x10u) g_stat = (g_stat & ~1u) | (v & 1u);
}

void vif1_idle() {
    if (!hold_here()) {
        gs::queue::vu().post(gs::queue::kPath3Idle, 0, 0, nullptr, 0);
        return;
    }
    vif::flush(1);
    Held &h = g_held;
    h.flowing = false;
    if (!h.masked) release(false);
}

void set_path3_masked(bool masked) {
    if (gs::queue::role() != gs::queue::Role::Vu) g_stat = (g_stat & ~2u) | (masked ? 2u : 0u);
    static const bool trace = std::getenv("PS2_TRACE_PATH3") != nullptr;
    if (trace && !snapshot::speculating()) std::fprintf(stderr, "[gif] path3 %s\n", masked ? "masked" : "unmasked");
    if (!hold_here()) return;
    Held &h = g_held;
    const bool was = h.masked;
    h.masked = masked;
    // The packet that starts as the mask drops gets through even if the mask goes straight
    // back up; the rest waits for more GIF traffic or for VIF1 to go idle with it still down.
    if (was && !masked && !h.data.empty()) {
        release(true);
        h.flowing = !h.data.empty();
    }
}

bool path3_masked() { return (g_stat & 2u) != 0; }

}

namespace ps2::gif {

// The other renderer begins in the middle of the packets our own walk stands in.
static void paths_to_backend() {
    g_paths_loaded = true;
    if (gs::queue::active()) return;
    for (int p = 2; p < 4; ++p) {  // a run with one thread and the painter does not have the emulation side's walk
        g_scan[p] = g_paths[p];
        g_scan[p].address_data = false;
        for (std::uint32_t r = 0; g_scan[p].flg == 0 && r < g_scan[p].nreg; ++r) g_scan[p].address_data |= ((g_scan[p].regs >> (r * 4)) & 0xFu) == 0xEu;
    }
}

// The other way: our walk goes on from where the emulation side's stands. PATH3's may be ahead of what the renderer got (texq).
static void paths_from_scan() {
    for (int p = 1; p < 4; ++p) g_paths[p] = p == 3 && texq::ahead() ? Path{} : g_scan[p];
}

void state(ps2::state::Stream &s) {
    s.tag("gif");
    // with another renderer our walk over the packets stands still; the emulation side's one is at the same place (nothing is under way
    // between the threads at a state)
    if (s.saving() && gs::backend_on())
        paths_from_scan();
    s.pod(g_paths);
    s.pod(g_stat);
    s.pod(g_tags);
    s.pod(g_scan);
    texq::state(s, g_paths);
    if (s.transient()) {
        // Run-ahead is single threaded. Leave undelivered PATH1 writes at their original fences and
        // preserve PATH3's partial packet, even when the mask is currently down and more data is flowing.
        s.vec(g_path1);
        auto fences = g_path1_fences.load(std::memory_order_relaxed);
        s.pod(fences);
        if (s.loading()) {
            g_path1_fences.store(fences, std::memory_order_relaxed);
            g_path1_count.store(static_cast<std::uint32_t>(g_path1.size()), std::memory_order_relaxed);
        }
        s.pod(g_path1_live);
        s.pod(g_path1_delivered);
        s.pod(g_path3_busy_until);
        s.pod(g_held.masked);
        s.pod(g_held.mid_packet);
        s.pod(g_held.flowing);
        s.pod(g_held.left);
        s.pod(g_held.eop);
        s.vec(g_held.data);
        s.pod(g_last_tag);
        return;
    }
    if (s.loading()) g_path3_busy_until = 0;
    if (s.loading() && gs::backend_on()) paths_to_backend();
}

void renderer_changed(bool other) {
    if (other) paths_to_backend();
    else paths_from_scan();
}

}
