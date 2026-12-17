// No game data: the live translator's check of pointers into a loaded program (recomp/analysis.cpp, Explorer::tentative). A pointer names a
// function only when everything the code there reaches decodes as code.
// 1. The verdicts: a function that a pointer names is taken; a pointer to data that runs on into something that is no code is not, nor is one
//    that meets that data later; a pointer at a delay slot that ends by itself stays a function although its branch leads into data.
// 2. The time: 15,565 pointers into 4 MiB of data that mostly decodes (Ratchet & Clank 3's level program: 9 s of waiting
//    for 368 instructions). This took 23 s here before walks remembered where they had failed, 2.5 s after.
// Build: ninja ps2liveguesstest (prints "live guess: 0 failed").
#include "recomp/eerecomp_gen.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace {
int g_failed = 0;
void check(bool ok, const char *what) {
    if (!ok) { ++g_failed; std::printf("FAIL: %s\n", what); }
}

constexpr std::uint32_t kBase = 0x00374000, kJrRa = 0x03E00008, kLoad = 0x24020001;
constexpr std::uint32_t kNoCode = 0x4C000000;  // opcode 19: invalid instruction

struct Program {
    recomp::LiveRequest request;
    explicit Program(std::uint32_t size) {
        request.base = kBase;
        request.image.assign(size, 0);
        request.name = "guess";
        request.prefix = "m_guess_";
        request.stamp = 1;
        request.sparse_checks = request.focused = true;
        request.entries = {kBase};
        put(0, kLoad); put(4, kJrRa); put(8, 0);   // the function that was missed: 3 instructions
    }
    void put(std::uint32_t at, std::uint32_t word) { std::memcpy(request.image.data() + at, &word, 4); }
    recomp::LiveResult run() const {
        const auto out = std::filesystem::temp_directory_path() / "ps2-live-guess-test";
        std::filesystem::remove_all(out);
        std::filesystem::create_directories(out);
        const recomp::LiveResult result = recomp::generate_live(request, out);
        std::filesystem::remove_all(out);
        return result;
    }
};
}

int main() {
    {
        Program p(0x1000);
        for (std::uint32_t at = 0x10; at < 0x1000; at += 4) p.put(at, kNoCode);
        p.put(0x100, kLoad); p.put(0x104, kLoad); p.put(0x108, kJrRa); p.put(0x10C, 0);     // a function: 4 instructions
        for (std::uint32_t at = 0x200; at < 0x240; at += 4) p.put(at, kLoad);               // data that decodes and runs into no code
        p.put(0x300, 0x10000000u | ((0x220 - 0x304) / 4 & 0xFFFF)); p.put(0x304, 0x42000018);   // a branch into that data; its slot is an `eret`
        p.request.candidates = {kBase + 0x100};
        check(p.run().code == 7, "a pointer to a function brings it in (3 + 4 instructions)");
        p.request.candidates = {kBase + 0x200, kBase + 0x210, kBase + 0x23C};
        check(p.run().code == 3, "pointers into data that runs into no code bring nothing in");
        p.request.candidates = {kBase + 0x100, kBase + 0x200, kBase + 0x300};
        check(p.run().code == 7, "nor does code that branches into it");
        p.request.candidates = {kBase + 0x200, kBase + 0x300, kBase + 0x304};
        check(p.run().code == 4, "the delay slot of that branch, entered by itself, ends there: 1 instruction");
    }
    {
        Program p(4u << 20);
        constexpr std::uint32_t kSd = 0xFFFFFFFF;  // sd ra, -1(ra) keeps the timed walks long
        std::uint32_t seed = 1;
        const auto random = [&] { return (seed = seed * 1664525u + 1013904223u) >> 8; };
        for (std::uint32_t at = 0x100; at < p.request.image.size(); at += 4)
            p.put(at, random() % 4000 == 0 ? kSd : (at & 0x40) ? 0u : 0x24000000u | (random() >> 4 & 0xFFFF));
        for (int i = 0; i < 15565; ++i) p.request.candidates.push_back(kBase + 0x100 + random() % ((p.request.image.size() - 0x200) / 4) * 4);
        const auto began = std::chrono::steady_clock::now();
        const recomp::LiveResult result = p.run();
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        std::printf("15565 pointers into 4 MiB of data: %.1f s, %zu instructions\n", seconds, result.code);
        check(result.ok && result.code == 3, "the data brings nothing in");
        check(seconds < 12, "and the check of the pointers is quick");
    }
    std::printf("live guess: %d failed\n", g_failed);
    return g_failed ? 1 : 0;
}
