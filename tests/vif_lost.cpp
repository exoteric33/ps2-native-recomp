// No game data: VIF1 loses its place and then starts a program that never ends, thousands of times (data read as commands). The first ones
// get the full limit of instructions, the rest a low one until the unit is reset; without a lost stream nothing changes.
// Build and run: ninja ps2viflosttest && build/<dir>/ps2viflosttest
#include "hw.hpp"
#include "vif.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
int failed = 0;
void check(bool ok, const char *what) {
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", what); }
}

constexpr std::uint32_t kMscal = 0x14000000u, kMark = 0x07000000u, kUnknown = 0x3C028007u;  // the word in the log of #276
constexpr std::uint32_t kNopUpper = 0x000002FFu;

void feed(const std::vector<std::uint32_t> &w) { ps2::vif::transfer_words(1, w.data(), static_cast<std::uint32_t>(w.size())); }

// The rounds of the loop in the last start (16 bits): the program counts them from 0 and stores the count each round.
unsigned rounds() {
    std::uint16_t n;
    std::memcpy(&n, ps2::g_vu1_mem, 2);
    return n;
}
}

int main() {
    ps2::vif::reset();
    // IADDIU vi1,vi0,0 / loop: IADDI vi1,vi1,1 / B loop / (delay slot) ISW.x vi1,0(vi0)
    feed({0x4A040000u, 0x10010000u, kNopUpper, 0x80010872u, kNopUpper, 0x400007FEu, kNopUpper, 0x0B010000u, kNopUpper});

    constexpr unsigned kFull = (1'000'000u - 1) / 3 & 0xFFFFu, kLow = (32'768u - 1) / 3;
    auto near = [](unsigned got, unsigned want) { return got + 2 >= want && got <= want + 2; };
    using Clock = std::chrono::steady_clock;
    auto t = Clock::now();
    for (int i = 0; i < 6; ++i) feed({kMscal});
    const double one = std::chrono::duration<double>(Clock::now() - t).count() / 6;
    check(near(rounds(), kFull), "a program that does not end gets the full limit while the stream is in step, however often it starts");

    feed({kUnknown});
    for (int i = 0; i < 4; ++i) feed({kMscal});
    check(near(rounds(), kFull), "the first four after the stream is lost get the full limit");
    feed({kMscal});
    check(near(rounds(), kLow), "the fifth gets the low one");

    std::vector<std::uint32_t> many(3000, kMscal);
    many.push_back(kMark | 0x276);
    t = Clock::now();
    feed(many);
    const double all = std::chrono::duration<double>(Clock::now() - t).count();
    check(ps2::vif::read(1, 0x30) == 0x276, "the MARK behind 3000 starts ran");
    std::printf("one program at the full limit: %.1f ms; 3000 after the stream was lost: %.2f s (before: %.0f s)\n", one * 1000, all, one * 3000);

    ps2::vif::write(1, 0x10, 1);  // VIF1_FBRST.RST
    feed({kMscal});
    check(near(rounds(), kFull), "a reset of VIF1 brings the full limit back");

    std::printf("vif lost stream: %d failed\n", failed);
    return failed ? 1 : 0;
}
