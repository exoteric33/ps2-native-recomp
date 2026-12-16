// An overlay replaced at the same address by a newer link of the same code: the functions start the same, but one of them differs in
// the middle of a long straight piece, past the first words that a check of it covers (here the address of a table that moved), and
// another function is different from its start. The library of the first overlay must not run for the second one, also for functions
// that are found only through pointers in memory (runtime/src/ee_live.cpp, recomp/eerecomp_gen.cpp: which words decide about a library).
// No game and no disc. Needs a C++ compiler on PATH: ninja ps2eeliverelinktest && ./ps2eeliverelinktest
#include "dispatch_cache.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
constexpr std::uint32_t kProgram = 0x00100000, kProgramSize = 0x1000;
constexpr std::uint32_t kBase = 0x00400000, kSize = 0x4000;
constexpr std::uint32_t kData = 0x4C000000;  // opcode 19: invalid instruction (non-zero filler)
constexpr std::uint32_t kJrRa = 0x03E00008;
constexpr std::uint32_t kEntry = kBase + 0x100, kTable = kBase + 0x180, kGuessed = kBase + 0x200, kLong = kBase + 0x300, kOther = kBase + 0x400;

int g_failed = 0;

void check(bool ok, const char *what) {
    if (ok) return;
    std::printf("  FAIL %s\n", what);
    ++g_failed;
}

void put(std::vector<std::uint8_t> &out, std::size_t at, std::uint32_t v) {
    if (out.size() < at + 4) out.resize(at + 4, 0);
    std::memcpy(out.data() + at, &v, 4);
}

void poke(std::uint32_t at, std::uint32_t v) { std::memcpy(ps2::g_ram + at, &v, 4); }
void flush() { ps2::invalidate_window_instances(); }
std::uint32_t jal(std::uint32_t to) { return 0x0C000000u | ((to >> 2) & 0x03FFFFFFu); }

// `address`: the number that word 20 of the long function puts into v0. `relinked`: the other function is another one.
void load_overlay(std::uint32_t address, bool relinked) {
    for (std::uint32_t at = kBase; at < kBase + kSize; at += 4) poke(at, kData);
    poke(kEntry + 0, 0x24020011u);  // addiu v0, zero, 0x11
    poke(kEntry + 4, kJrRa);
    poke(kEntry + 8, 0);
    poke(kTable, kGuessed);  // the only thing that names the next function
    poke(kGuessed + 0x00, 0x27BDFFF0u);  // addiu sp, sp, -16
    poke(kGuessed + 0x04, 0xAFBF0000u);  // sw ra, 0(sp)
    poke(kGuessed + 0x08, jal(kOther));
    poke(kGuessed + 0x0C, 0);
    poke(kGuessed + 0x10, jal(kLong));
    poke(kGuessed + 0x14, 0);
    poke(kGuessed + 0x18, 0x8FBF0000u);  // lw ra, 0(sp)
    poke(kGuessed + 0x1C, kJrRa);
    poke(kGuessed + 0x20, 0x27BD0010u);  // addiu sp, sp, 16
    for (std::uint32_t k = 0; k < 24; ++k) poke(kLong + 4 * k, 0x24630001u);  // addiu v1, v1, 1
    poke(kLong + 4 * 20, 0x24020000u | address);                             // addiu v0, zero, address
    poke(kLong + 4 * 24, kJrRa);
    poke(kLong + 4 * 25, 0);
    poke(kOther + 0, relinked ? 0x24050005u : 0x24040004u);
    poke(kOther + 4, kJrRa);
    poke(kOther + 8, relinked ? 0x24070007u : 0u);
}

std::vector<std::uint8_t> program() {
    std::vector<std::uint8_t> e(0x100, 0);
    e[0] = 0x7F; e[1] = 'E'; e[2] = 'L'; e[3] = 'F'; e[4] = 1; e[5] = 1; e[6] = 1;
    const auto h16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(e.data() + at, &v, 2); };
    h16(16, 2); h16(18, 8);
    put(e, 20, 1); put(e, 24, kProgram); put(e, 28, 52);
    h16(40, 52); h16(42, 32); h16(44, 1);
    put(e, 52, 1); put(e, 56, 0x100); put(e, 60, kProgram); put(e, 64, kProgram);
    put(e, 68, kProgramSize); put(e, 72, kProgramSize); put(e, 76, 5);
    std::vector<std::uint8_t> code(kProgramSize, 0);
    put(code, 0, kJrRa);
    e.insert(e.end(), code.begin(), code.end());
    return e;
}

std::uint32_t run(std::uint32_t pc) {
    ps2::Cpu c{};
    c.pc = pc;
    ps2::set32(c.r[29], 0x01FF0000u);
    ps2::set32(c.r[31], ps2::kHandlerReturn);
    c.budget = 1000000;
    ps2::dispatch(c, 0, 1);
    check(c.pc == ps2::kHandlerReturn, "the function came back");
    return c.r[2].w[0];
}

}  // namespace

int main() {
    const fs::path cache = fs::temp_directory_path() / ("ps2-ee-live-relink-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directory(cache);
    ps2::os::set_env("PS2_EE_LIVE_QUICK", "off");
    for (std::uint32_t at = kProgram; at < kProgram + 8; at += 4) poke(at, at == kProgram ? kJrRa : 0);
    load_overlay(0x123, false);
    ps2::ee::live::start(program(), ps2::os::utf8(cache), "");
    if (!ps2::ee::live::active()) {
        std::printf("ee live relink: SKIP, no C++ compiler found for the live translator\n");
        return 77;
    }
    check(ps2::ee::live::translate_missing(kEntry), "the first overlay is translated");
    check(ps2::has_code(kGuessed) && ps2::has_code(kLong), "the functions behind the pointer came in with it");
    check(run(kLong) == 0x123, "the long function of the first overlay");

    load_overlay(0x456, true);
    flush();
    for (const std::uint32_t pc : {kLong, kGuessed}) {
        const bool served = ps2::has_code(pc);
        if (!served) check(ps2::ee::live::translate_missing(pc), "a function of the second overlay is translated");
        const std::uint32_t got = run(pc);
        std::printf("0x%08X: %s, v0 = 0x%X (0x456 is in memory)\n", pc, served ? "served by the old library" : "translated again", got);
        check(got == 0x456, "the second overlay's own code runs");
    }
    std::printf("ee live relink: %d failed\n", g_failed);
    return g_failed != 0;
}
