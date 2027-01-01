// Part of ps2-native-recomp, GPL-3.0-or-later.
// A renderer asks for the swap chain of the game's window: how often, and the refusals made on purpose by tests.
#pragma once

#include <cstdlib>
#include <cstring>

namespace ps2::gs::swap_chain {

// Windows gives a window one swap chain of the flip kind. When the renderer changes, the old one can still be on its way out (the driver, or a
// program that draws over games and holds its pictures), so a refused renderer asks again for half a second.
inline constexpr int kTries = 10, kWaitMs = 50;
inline int tries = kTries;  // of the classic renderer; gs.cpp takes one while the game waits for it

// PS2_TEST_SWAP_CHAIN=<who>:<n>[:<after>][,...], for tests only: d3d12, d3d11, vulkan (PCSX2's renderer) or classic asks n times in vain, after it
// was let through `after` times. True: this time counts as refused.
inline bool test_refuses(const char *who) {
    static const char *spec = std::getenv("PS2_TEST_SWAP_CHAIN");
    if (!spec) return false;
    constexpr const char *names[] = {"d3d12", "d3d11", "vulkan", "classic"};
    static long asked[4] = {};  // one renderer opens at a time
    for (int i = 0; i < 4; ++i) {
        if (std::strcmp(who, names[i]) != 0) continue;
        const char *at = std::strstr(spec, who);
        if (!at || at[std::strlen(who)] != ':') return false;
        char *end = nullptr;
        const long n = std::strtol(at + std::strlen(who) + 1, &end, 10), after = *end == ':' ? std::strtol(end + 1, nullptr, 10) : 0;
        const long now = asked[i]++;
        return now >= after && now < after + n;
    }
    return false;
}

}
