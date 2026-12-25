// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: a film without a window. Every picture is a new texture and nothing is ever shown, so nothing but our renderer tells the driver to give the
// old ones back. The program's memory must not grow with the number of pictures.
//     ninja ps2pcsx2memorytest; ps2pcsx2memorytest [d3d11|d3d12|vulkan] [pictures]
#include "gs/backend.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "ps2/os.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

using namespace ps2;

namespace {

struct alignas(16) Quad {
    std::uint64_t d[2];
};
using Data = std::vector<Quad>;

// what the program has asked the system for, in MB (a graphics chip without its own memory takes its textures from there, too)
std::uint64_t memory_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX m{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&m), sizeof m);
    return m.PrivateUsage >> 20;
#else
    unsigned long long pages = 0, resident = 0;
    if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%llu %llu", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return resident * 4096 >> 20;
#endif
}

void send(int path, const Data &q) { gif::transfer(path, reinterpret_cast<const std::uint8_t *>(q.data()), static_cast<std::uint32_t>(q.size())); }

void send_registers(const Data &p) {
    Data q{{{p.size() | (1ull << 15) | (1ull << 60), 0xE}}};
    q.insert(q.end(), p.begin(), p.end());
    send(3, q);
}

constexpr std::uint32_t kWide = 512, kHigh = 448, kLoaded = 0x2000;  // the film's picture and its place in the GS's memory, in blocks

// One picture of a film: loaded in strips of 16 pixels, as the film chip gives it out, then drawn over the whole screen.
void picture(std::uint32_t number, Data &strip) {
    for (std::uint32_t x = 0; x < kWide; x += 16) {
        send_registers({{{(static_cast<std::uint64_t>(kLoaded) | (kWide / 64) << 16) << 32, 0x50}}, {{static_cast<std::uint64_t>(x) << 32, 0x51}}, {{16 | static_cast<std::uint64_t>(kHigh) << 32, 0x52}}, {{0, 0x53}}});
        strip[0] = {{(strip.size() - 1) | (1ull << 15) | (2ull << 58), 0}};
        for (std::size_t i = 1; i < strip.size(); ++i) strip[i] = {{number * 0x0101010101010101ull + i, number * 0x0301030103010301ull + x}};
        send(2, strip);
    }
    const auto xyz = [](std::uint32_t x, std::uint32_t y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; };
    send_registers({
        {{1, 0x1A}},                                                                                                                             // PRMODECONT
        {{10ull << 16, 0x4C}},                                                                                                                   // FRAME_1
        {{0x1C0 | 1ull << 24 | 1ull << 32, 0x4E}},                                                                                               // ZBUF_1, not written
        {{639ull << 16 | 447ull << 48, 0x40}},                                                                                                   // SCISSOR_1
        {{0, 0x18}},                                                                                                                             // XYOFFSET_1
        {{0x30000, 0x47}},                                                                                                                       // TEST_1
        {{kLoaded | static_cast<std::uint64_t>(kWide / 64) << 14 | 9ull << 26 | 9ull << 30 | 1ull << 34 | 1ull << 35, 0x06}},                    // TEX0_1
        {{0, 0x3F}},                                                                                                                             // TEXFLUSH
        {{6 | 1 << 4 | 1 << 8, 0x00}},                                                                                                           // PRIM: a textured rectangle
        {{0x80808080u, 0x01}},
        {{0, 0x03}},
        {{xyz(0, 0), 0x05}},
        {{xyz(kWide, kHigh), 0x03}},
        {{xyz(640, 448), 0x05}},
    });
}

}  // namespace

int main(int argc, char **argv) {
    const std::string api = argc > 1 ? argv[1] : "d3d11";
    const std::uint32_t pictures = argc > 2 ? static_cast<std::uint32_t>(std::atoi(argv[2])) : 1200;
    os::set_env("PS2_GS", "pcsx2");
    os::set_env("PS2_GS_API", api);
    gs::offer(gs::pcsx2::backend());
    gs::init();
    gs::reset();
    if (!gs::backend_on()) return std::printf("PCSX2's renderer does not open here (%s)\n", api.c_str()), 2;
    gs::write_privileged(0x12000000, 1 | 1 << 2 | 0xFF << 8);                                   // PMODE: circuit 1
    gs::write_privileged(0x12000020, 0);                                                        // SMODE2: not interlaced
    gs::write_privileged(0x12000070, 10 << 9);                                                  // DISPFB1
    gs::write_privileged(0x12000080, 636 | 50 << 12 | 3 << 23 | 2559ull << 32 | 447ull << 44);  // DISPLAY1
    Data strip(16 * kHigh / 4 + 1);
    std::uint64_t early = 0, now = 0;
    std::uint32_t at = 0;
    // The pools of textures are full after 200 pictures. A growth of 1 GB is stopped: the driver must not run out of memory in a test.
    for (at = 1; at <= pictures && now < early + 1024; ++at) {
        picture(at, strip);
        gs::vblank(at & 1);
        now = memory_mb();
        if (at <= 200) early = now;
        if (at % 200 == 0) std::printf("picture %u: %llu MB\n", at, static_cast<unsigned long long>(now));
    }
    const bool ok = now < early + 150;
    std::printf("%s: %llu MB after 200 pictures, %llu MB after %u: %s\n", api.c_str(), static_cast<unsigned long long>(early), static_cast<unsigned long long>(now), at - 1, ok ? "passed" : "FAILED");
    std::fflush(stdout);
    gs::close_backend();
    std::_Exit(ok ? 0 : 1);
}
