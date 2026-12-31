#include "kernel.hpp"
#include "sif.hpp"

#include "ps2/disc.hpp"
#include "ps2/memory.hpp"

#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <ctime>
#include <vector>

namespace ps2::iop {
// libs.cpp: a guest size that reaches past the end of memory is said there (rate-limited).
void bad_span(const char *what, std::uint32_t address, std::uint64_t size, const char *outcome);
}

namespace ps2::iop::kernel {

namespace {

// A read the EE asks for is cut to the sectors that reach the end of the memory it goes to (the last one may be partial, as before),
// so a bad count does not ask the host for a buffer of up to 8 TB: up to the end of EE memory, or 2 MiB for the IOP (mirrored).
std::uint32_t ee_sectors(std::uint32_t dst, std::uint32_t count) {
    const std::uint32_t most = (ps2::kRamSize - (dst & (ps2::kRamSize - 1)) + disc::kSector - 1) / disc::kSector;
    if (count <= most) return count;
    bad_span("cdvdfsv read to EE", dst, std::uint64_t{count} * disc::kSector, "cut at the end of EE memory");
    return most;
}

std::uint32_t iop_sectors(std::uint32_t dst, std::uint32_t count) {
    constexpr std::uint32_t kMost = kRamSize / disc::kSector;
    if (count <= kMost) return count;
    bad_span("cdvdfsv read to IOP", dst, std::uint64_t{count} * disc::kSector, "cut to 2 MiB");
    return kMost;
}

// A name in EE memory, read byte by byte round the 32 MiB and at most `limit` long, so one without its 0 cannot run past g_ram.
std::string ee_text(std::uint32_t a, std::size_t limit) {
    std::string s;
    for (std::size_t i = 0; i < limit; ++i) {
        const char ch = static_cast<char>(ps2::g_ram[(a + i) & (ps2::kRamSize - 1)]);
        if (!ch) break;
        s += ch;
    }
    return s;
}

std::uint32_t ee32(std::uint32_t a) { return load<std::uint32_t>(ps2::g_ram + (a & (ps2::kRamSize - 1))); }
void set_ee32(std::uint32_t a, std::uint32_t v) {
    store<std::uint32_t>(ps2::g_ram + (a & (ps2::kRamSize - 1)), v);
    ps2::watch_span(a, 4, "cdvd:result");
}

std::uint8_t bcd(int v) { return static_cast<std::uint8_t>(((v / 10) << 4) | (v % 10)); }

bool g_streaming = false;
std::uint32_t g_stream_pos = 0;
// The stream buffer the game set up with sceCdStInit (ps2sdk cdvdstm.c, command 5: the buffer's size in sectors and its number of banks);
// not part of a save state (0 after loading one: sceCdStStat then answers kStreamBufferDefault until the game sets the stream up again).
std::uint32_t g_stream_buffer = 0;
std::uint32_t g_stream_banks = 0;
constexpr std::uint32_t kStreamBufferDefault = 16;

// sceCdStStat of a full buffer. cdvdstm.c fills one bank after the other and never the bank the reader is in, so a full buffer holds all
// banks but one: (banks - 1) times the sectors of a bank.
std::uint32_t stream_full() {
    if (!g_stream_buffer) return kStreamBufferDefault;
    if (g_stream_banks < 2) return g_stream_buffer;
    return (g_stream_banks - 1) * (g_stream_buffer / g_stream_banks);
}

constexpr std::uint32_t kInitServer = 0x80000592u, kNcmdServer = 0x80000595u, kReadyServer = 0x8000059Au, kReadyServer2 = 0x8000059Cu;

// An N command of the EE has ended: its answer goes out, and a sceCdInit or sceCdDiskReady that waited for the drive gets its own a
// moment later.
void end_ncmd() {
    sif::complete_call(kNcmdServer);
    for (const std::uint32_t server : {kInitServer, kReadyServer, kReadyServer2})
        if (sif::held_method(server)) schedule(now() + usec_to_cycles(50), Job{kJobFsvComplete, server});
}

std::uint64_t delay(std::uint32_t sectors) { return usec_to_cycles(400) + static_cast<std::uint64_t>(sectors) * usec_to_cycles(200); }

void read_to_ee(std::uint32_t sector, std::uint32_t count, std::uint32_t dst) {
    std::vector<std::uint8_t> data(static_cast<std::size_t>(count) * disc::kSector);
    disc::read(sector, count, data.data());
    const std::uint32_t at = dst & (ps2::kRamSize - 1);
    std::memcpy(ps2::g_ram + at, data.data(), std::min<std::size_t>(data.size(), ps2::kRamSize - at));
    ps2::watch_span(at, static_cast<std::uint32_t>(std::min<std::size_t>(data.size(), ps2::kRamSize - at)), "cdvd:read");
}

void read_to_iop(std::uint32_t sector, std::uint32_t count, std::uint32_t dst) {
    std::vector<std::uint8_t> data(static_cast<std::size_t>(count) * disc::kSector);
    disc::read(sector, count, data.data());
    for (std::size_t i = 0; i < data.size(); ++i) write8(dst + static_cast<std::uint32_t>(i), data[i]);
}

// sceCdReadChain, N command 0x0F (ps2sdk ee/rpc/cdvd/src/ncmd.c sceCdReadChain, common/include/libcdvd-rpc.h cdvdfsv_rpc5_0F_inpacket_t and
// iop/cdvd/cdvdfsv/src/cdvdfsv.c cdvdfsv_rpc5_0F_readchain, AFL-2.0). The packet is 788 bytes: 65 entries of three words (sector, number of
// sectors, buffer), the read mode at +780, the EE address of the read position at +784. The list ends at the first entry with a word of
// 0xFFFFFFFF, or after 64 entries. Bit 0 of a buffer says IOP memory (the rest is the address), else it is EE memory. The entries are read
// one after the other, and after each one the bytes read so far go to the read position. The call ends with the last entry and gives no
// result of its own: a game looks at sceCdGetError. sceCdBreak ends the running entry without data and the rest is not read.
// The mode's sector size counts for the read position only: the data of a DVD, which every disc is here, always has 2048 bytes a sector.
//
// The whole list becomes jobs when the call comes, as the console has the list in the IOP's memory by then, so a chain may load over it, and
// a saved state keeps the rest of the list with the jobs it saves anyway. Job::a says what a job is.
enum : std::uint32_t {
    kChainEntry,     // b sector, c count, d buffer with its bit 0
    kChainPosition,  // b EE address, c bytes read so far
    kChainEnd,
};
constexpr std::uint32_t kChainMost = 64, kChainMode = 780, kChainPositionAt = 784, kChainPacket = 788, kListEnd = 0xFFFFFFFFu;

// False when the list is empty: nothing to wait for.
bool start_chain(std::uint32_t args, std::uint32_t size) {
    std::uint32_t position_at = 0, sector_size = disc::kSector;
    if (size >= kChainPacket) {
        position_at = ee32(args + kChainPositionAt);
        const std::uint32_t pattern = ee32(args + kChainMode) >> 16 & 0xFFu;  // SCECdSecS2048 0, SCECdSecS2328 1, SCECdSecS2340 2
        sector_size = pattern == 1 ? 2328u : pattern == 2 ? 2340u : disc::kSector;
    }
    std::uint64_t at = now();
    std::uint32_t position = 0, entries = 0;
    for (; entries < kChainMost && (entries + 1) * 12 <= size; ++entries) {
        const std::uint32_t entry = args + entries * 12;
        const std::uint32_t sector = ee32(entry), asked = ee32(entry + 4), buffer = ee32(entry + 8);
        if (sector == kListEnd || asked == kListEnd || buffer == kListEnd) break;
        const std::uint32_t count = buffer & 1u ? iop_sectors(buffer & ~1u, asked) : ee_sectors(buffer, asked);
        if (g_trace_hle) std::fprintf(stderr, "[cdvdfsv] chain entry %u: sector %u count %u to 0x%08X (%s)\n", entries, sector, count, buffer & ~1u, buffer & 1u ? "IOP" : "EE");
        disc::ready(sector, count);
        at += delay(count) + cd_ee_seek_cycles(sector, count);
        schedule(at, Job{kJobFsvChain, kChainEntry, sector, count, buffer});
        position += count * sector_size;
        if (position_at) schedule(at, Job{kJobFsvChain, kChainPosition, position_at, position});
    }
    if (entries) schedule(at, Job{kJobFsvChain, kChainEnd});
    return entries != 0;
}

void run_chain(const Job &j) {
    if (j.a == kChainEntry) {
        if (cd_ee_read_broken()) {
            for (const std::uint32_t rest : {kChainEntry, kChainPosition, kChainEnd}) cancel(kJobFsvChain, rest);
            end_ncmd();
            return;
        }
        // Only the web page's disc can be late (disc::ready): the read then waits for it, and the entries stay in their order.
        if (j.d & 1u) read_to_iop(j.b, j.c, j.d & ~1u);
        else read_to_ee(j.b, j.c, j.d);
    } else if (j.a == kChainPosition) {
        set_ee32(j.b, j.c);
    } else {
        cd_ee_read_broken();  // a break in the very moment of the end came too late, and must not end the next read
        end_ncmd();
    }
}

}

bool cd_clock(std::uint8_t *to) {
    // in Japan time (UTC+9) as the console's clock chip keeps it, the whole date shifted (cdvd.cpp write_clock)
    const std::time_t t = static_cast<std::time_t>(rtc_seconds() + 9 * 3600);
    const std::tm *tm = std::gmtime(&t);
    if (!tm) return false;
    to[0] = 0;
    to[1] = bcd(tm->tm_sec);
    to[2] = bcd(tm->tm_min);
    to[3] = bcd(tm->tm_hour);
    to[4] = 0;
    to[5] = bcd(tm->tm_mday);
    to[6] = bcd(tm->tm_mon + 1);
    to[7] = bcd(tm->tm_year % 100);
    return true;
}

void install_cdvdfsv() {
    g_streaming = false;
    g_stream_pos = 0;
    g_stream_buffer = 0;
    g_stream_banks = 0;
    register_job(kJobFsvRead, [](const Job &j) {
        if (g_trace_hle) std::fprintf(stderr, "[cdvdfsv] stream write lsn %u count %u to 0x%08X\n", j.a, j.b, j.c);
        if (!disc::ready(j.a, j.b)) {
            schedule(now() + usec_to_cycles(1000), j);
            return;
        }
        if (!cd_ee_read_broken()) read_to_ee(j.a, j.b, j.c);
        end_ncmd();
    });
    register_job(kJobFsvComplete, [](const Job &j) {
        if (j.a) sif::complete_call(j.a);  // a server whose call waited for the drive (end_ncmd)
        else end_ncmd();
    });
    register_job(kJobFsvIopRead, [](const Job &j) {
        if (!disc::ready(j.a, j.b)) {
            schedule(now() + usec_to_cycles(1000), j);
            return;
        }
        if (!cd_ee_read_broken()) read_to_iop(j.a, j.b, j.c);
        end_ncmd();
    });
    register_job(kJobFsvChain, run_chain);
    // cdvdfsv's RPC threads (ps2sdk iop/cdvd/cdvdfsv cdvdfsv.c, AFL-2.0): one serves init (0x80000592), sceCdDiskReady (0x8000059A) and
    // the S commands (0x80000593); one the file search (0x80000597) and the N commands (0x80000595), so a search or a poll that comes
    // during a read waits until the read has ended; one 0x8000059C. Each thread takes one call after the other (sif.cpp, g_hle_waiting).
    constexpr std::uint32_t kInitThread = kInitServer, kNcmdThread = kNcmdServer;
    // sceCdInit(SCECdINIT, 0) answers only when the drive is ready (ps2sdk cdvdman.c sceCdInit: it looks every 10 ms until the drive has no
    // command left), so a command the EE started without waiting for it (sceCdPause, sceCdRead) has ended when the game goes on. Answered at
    // once, the game's next command finds the library still busy and is refused; a loop of that kind is what the
    // log of Castlevania: Lament of Innocence shows. The other modes (SCECdINoD 1, SCECdEXIT 5) and an idle drive are answered at once.
    sif::register_hle_server(kInitServer, [](std::uint32_t, std::uint32_t args, std::uint32_t size, std::uint32_t ret, std::uint32_t ret_size) {
        if (ret_size >= 16) set_ee32(ret + 12, 0xFF);
        const bool waits = size < 4 || ee32(args) == 0;
        return !(waits && sif::held_method(kNcmdServer));
    }, kInitThread);
    sif::register_hle_server(0x80000593u, [](std::uint32_t method, std::uint32_t args, std::uint32_t, std::uint32_t ret, std::uint32_t ret_size) {
        switch (method) {
        case 0x01: set_ee32(ret, cd_clock(ps2::g_ram + ret + 4) ? 1u : 0u); break;
        case 0x03: set_ee32(ret, 0x14); break;
        case 0x04: set_ee32(ret, cd_error()); break;
        // sceCdTrayReq(mode, &traychk): EE sends `mode` at args+0 (SCECdTrayCheck = 2) and receives {result, traychk}.
        // Share cdvdman's tray_check flag so whichever side checks first after boot/reset observes 1 once, then 0.
        case 0x05: {
            const std::uint32_t traycnt = cd_tray_req(ee32(args));
            set_ee32(ret, 1);
            if (ret_size >= 8) set_ee32(ret + 4, traycnt);
            break;
        }
        case 0x0C: set_ee32(ret, cd_status()); break;
        case 0x16: cd_break(); set_ee32(ret, 1); break;
        case 0x22: set_ee32(ret, 1); break;
        case 0x27:
            set_ee32(ret, 1);
            set_ee32(ret + 4, disc::layer1_start() ? 1u : 0u);
            if (ret_size >= 12) set_ee32(ret + 8, disc::layer1_start());
            break;
        default:
            std::fprintf(stderr, "[cdvdfsv] unknown S command 0x%X\n", method);
            set_ee32(ret, 1);
            break;
        }
        return true;
    }, kInitThread);
    sif::register_hle_server(0x80000595u, [](std::uint32_t method, std::uint32_t args, std::uint32_t size, std::uint32_t ret, std::uint32_t ret_size) {
        const std::uint32_t sector = ee32(args), dst = ee32(args + 8);
        std::uint32_t count = ee32(args + 4);
        if (g_trace_hle) std::fprintf(stderr, "[cdvdfsv] N 0x%X sector %u count %u to 0x%08X\n", method, sector, count, dst);
        // Every command that reaches the drive starts with no error (ps2sdk cdvdman.c, cdvdman_send_ncmd, AFL-2.0): all but "is the disc
        // ready" (0xE) and the stream's calls that only look, stop or set up its buffer. A stream read is served from sectors the IOP has
        // already, so a sceCdBreak meanwhile does not take them away; the reads (1, 0xD) then write nothing, and still get their end.
        if (const std::uint32_t cmd = method == 0x09 ? ee32(args + 12) : 1u; method != 0x0E && cmd != 3 && cmd != 5 && cmd != 6) cd_clear_error();
        switch (method) {
        case 0x01:
            if (ret_size >= 4) set_ee32(ret, 0);
            count = ee_sectors(dst, count);
            disc::ready(sector, count);
            schedule(now() + delay(count) + cd_ee_seek_cycles(sector, count), Job{kJobFsvRead, sector, count, dst});
            return false;
        case 0x04: set_ee32(ret, 1); return true;
        case 0x05: return true;
        case 0x08:
            schedule(now() + delay(0), Job{kJobFsvComplete});
            return false;
        case 0x09: {
            const std::uint32_t cmd = ee32(args + 12);
            if (g_trace_hle) std::fprintf(stderr, "[cdvdfsv] stream cmd %u (pos %u)\n", cmd, g_stream_pos);
            switch (cmd) {
            case 1: g_stream_pos = sector; g_streaming = true; set_ee32(ret, 1); return true;
            case 2: {
                count = ee_sectors(dst, count);
                const std::uint32_t pos = g_stream_pos;
                g_stream_pos += count;
                set_ee32(ret, count);
                disc::ready(pos, count);
                schedule(now() + delay(count), Job{kJobFsvRead, pos, count, dst});
                return false;
            }
            case 3: g_streaming = false; set_ee32(ret, 1); return true;
            case 4: case 9: g_stream_pos = sector; set_ee32(ret, 1); return true;
            case 5: g_stream_buffer = sector; g_stream_banks = count; set_ee32(ret, 1); return true;
            // sceCdStStat: how many sectors the stream buffer holds now (ps2sdk cdvdstm.c, command 6: the filled banks times the sectors
            // per bank). The disc is always ahead here, so a started stream has its buffer full, a stopped one nothing.
            // This used to answer the lbn field of the call, which is 0, so a game waiting for data in the buffer waited for ever.
            case 6: set_ee32(ret, g_streaming ? stream_full() : 0u); return true;
            default: set_ee32(ret, 1); return true;
            }
        }
        case 0x0D:
            if (ret_size >= 4) set_ee32(ret, 0);
            count = iop_sectors(dst, count);
            disc::ready(sector, count);
            schedule(now() + delay(count) + cd_ee_seek_cycles(sector, count), Job{kJobFsvIopRead, sector, count, dst});
            return false;
        case 0x0E: set_ee32(ret, 2); return true;
        case 0x0F: return !start_chain(args, size);
        default:
            std::fprintf(stderr, "[cdvdfsv] unknown N command 0x%X\n", method);
            set_ee32(ret, 1);
            return true;
        }
    }, kNcmdThread);
    // The old EE library's power-off server: its call 1 waits for the console to be switched off, which never happens here, so it is held
    // for good and must not keep later calls waiting.
    sif::register_hle_server(0x80000596u, [](std::uint32_t method, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
        return method != 0x01;
    }, sif::kHleNoQueue);
    sif::register_hle_server(0x80000597u, [](std::uint32_t, std::uint32_t args, std::uint32_t size, std::uint32_t ret, std::uint32_t) {
        const std::uint32_t offset = size == 0x124 ? 0x20u : 0x24u;
        const std::string path = ee_text((args & (ps2::kRamSize - 1)) + offset, 1024);
        // The 0x12C packet (ps2sdk libcdvd-rpc.h cdvdfsv_rpc4_sz12c_inpacket_t: file, attributes, path, EE address, layer) is
        // sceCdLayerSearchFile; the newer EE library's sceCdSearchFile sends it too, with layer 0. The smaller packets have no layer.
        const int layer = size == 0x12C ? static_cast<int>(ee32(args + 0x128)) : 0;
        const auto entry = disc::find(path, layer);
        if (entry) {
            set_ee32(args, entry->sector);
            set_ee32(args + 4, entry->size);
        }
        std::fprintf(stderr, "[cdvdfsv] search %s%s -> %s\n", path.c_str(), layer ? " (layer 1)" : "", entry ? "found" : "missing");
        set_ee32(ret, entry ? 1u : 0u);
        return true;
    }, kNcmdThread);
    // sceCdDiskReady (ps2sdk cdvdman.c, AFL-2.0) while an N command of the EE runs: mode 0 answers 2 only when the command has ended, mode 8
    // gives the drive's status byte (here 2, as ever), every other mode says at once 6 (SCECdNotReady). An idle drive answers 2. A request
    // without a mode counts as mode 0, as for sceCdInit. Commands of the IOP's own library are not looked at.
    const auto ready = [](std::uint32_t, std::uint32_t args, std::uint32_t size, std::uint32_t ret, std::uint32_t) {
        const std::uint32_t mode = size >= 4 ? ee32(args) : 0u;
        const bool busy = mode != 8 && sif::held_method(kNcmdServer);
        set_ee32(ret, busy && mode != 0 ? 6u : 2u);  // for a call that waits, what it will find when its end arrives
        return !(busy && mode == 0);
    };
    sif::register_hle_server(kReadyServer, ready, kInitThread);
    sif::register_hle_server(kReadyServer2, ready);
}

}

namespace ps2::iop::kernel {

void cdvdfsv_state(ps2::state::Stream &s) {
    s.tag("cdvdfsv");
    s.pod(g_streaming);
    s.pod(g_stream_pos);
    if (s.transient()) {
        s.pod(g_stream_buffer);
        s.pod(g_stream_banks);
    }
}

}
