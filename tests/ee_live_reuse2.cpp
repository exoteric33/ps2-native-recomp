// A menu loaded again and again into one window, partly the same each time (#148, Steambot Chronicles): the reuse serves part of the
// translation made before, a miss in the window then translates only what is missing, and a C switch next to data the game writes is
// served too, exactly.
//
// No game and no disc. A made-up program with a code window at 0x00400000 (an executable segment with no contents in the file), as in
// tests/ee_live_reuse.cpp. The menu, version 1:
//   F      addiu v0, zero, 0x25; jr ra
//   SW     a C switch on a0: sltiu, beq to DEF, sll, lui/addiu of the table, addu, lw, jr v0; the cases C0..C3 return 0x10..0x13, DEF 0xFF
//   D      a word of data right after DEF's return that decodes as code (the translator takes it for a function); it is in SW's 16 KiB unit,
//          so the jr of SW could go there if nothing bounded it
//   B      b L; nop; a word of data; L: addiu v0, zero, 0x44; jr ra (the word after an always-taken branch is never run)
//   TAB    SW's table: the addresses of C0..C3
//   40 small functions in the second unit (addiu v0, zero, 0x100 + k; jr ra)
// Version 2 is version 1 with functions 20 to 31 replaced: Y (returns 0x77) where function 20 was, N (calls function 5, adds 0x1000) right
// after it, and data after them.
// Steps:
//   1. The first miss at F translates the window as a whole (one library).
//   2. The game writes D and B's data word: the library is out. A miss at SW is served by a view of it (no translation): the switch's
//      table says where its jr goes, and D is not one of them; B is served too.
//   3. Version 2 is loaded (and D written again): the view of step 2 is out. A miss at N: nothing made before serves N, but the library of
//      step 1 still serves most of the window, so only N is translated (a short translation): Y, which a whole translation would have
//      found, is not, and N's call of function 5 goes to the view.
//   4. A miss at Y is translated alone too.
//   5. The game changes a word of the table (case 1 goes to DEF now): every view that serves SW is out (the table's words are check words).
//      The miss at SW is served again by the library of step 1 with the new table; SW(1) returns 0xFF.
//   6. The game changes C3's code: SW is not served by anything made before (C3 is a word its jr can reach), it is translated (only what
//      is missing) and SW(3) returns the new value.
// With PS2_EE_LIVE_REUSE=1 (the first reuse only) steps 2 and 3 translate the whole window and the test fails there. It needs a C++ compiler
// the live translator can find (clang++ on the PATH).
//
//   ninja -C build/tests ps2eelivereuse2test && build/tests/ps2eelivereuse2test

#include "../runtime/src/dispatch_cache.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;

namespace {
constexpr std::uint32_t kProgram = 0x00100000, kProgramSize = 0x1000;
constexpr std::uint32_t kWindow = 0x00400000, kWindowSize = 0x10000;   // the segment; the game fills two units of it
constexpr std::uint32_t kF = kWindow + 0x100, kSW = kWindow + 0x200, kC0 = kWindow + 0x240, kDef = kWindow + 0x280, kD = kWindow + 0x28C;
constexpr std::uint32_t kB = kWindow + 0x300, kBData = kB + 8, kTab = kWindow + 0x3C0;
constexpr std::uint32_t kRun = kWindow + 0x4000;   // the 40 small functions
constexpr std::uint32_t kFunctions = 40;
constexpr std::uint32_t kK = kRun + 12 * 5;        // function 5, which N calls
constexpr std::uint32_t kY = kRun + 12 * 20, kN = kY + 12, kNewEnd = kRun + 12 * 32;
constexpr std::uint32_t kData = 0x4C000000;        // opcode 19: no instruction (stands for a table, text)
constexpr std::uint32_t kJrRa = 0x03E00008;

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

// What a game does after it wrote code (FlushCache): the dispatcher looks at the modules again.
void flush() { ps2::invalidate_window_instances(); }

std::uint32_t jal(std::uint32_t to) { return 0x0C000000u | ((to >> 2) & 0x03FFFFFFu); }
std::uint32_t beq_v0_zero(std::uint32_t at, std::uint32_t to) { return 0x10400000u | (((to - at - 4) >> 2) & 0xFFFFu); }

void ret(std::uint32_t at, std::uint32_t value) {   // addiu v0, zero, value; jr ra; nop
    poke(at, 0x24020000u | value);
    poke(at + 4, kJrRa);
    poke(at + 8, 0);
}

// The menu as the game loads it (version 1, or version 2 with functions 20 to 31 replaced).
void load_menu(int version) {
    for (std::uint32_t at = kWindow; at < kWindow + 0x8000; at += 4) poke(at, kData);
    ret(kF, 0x25);
    poke(kSW - 8, kJrRa);                                     // the end of something before SW, so SW follows a return
    poke(kSW - 4, 0);
    poke(kSW, 0x2C820004u);                                   // sltiu v0, a0, 4
    poke(kSW + 4, beq_v0_zero(kSW + 4, kDef));                // beq v0, zero, DEF
    poke(kSW + 8, 0x00041880u);                               // sll v1, a0, 2
    poke(kSW + 12, 0x3C020000u | (kTab >> 16));               // lui v0, hi(TAB)
    poke(kSW + 16, 0x24420000u | (kTab & 0xFFFFu));           // addiu v0, v0, lo(TAB)
    poke(kSW + 20, 0x00621821u);                              // addu v1, v1, v0
    poke(kSW + 24, 0x8C620000u);                              // lw v0, 0(v1)
    poke(kSW + 28, 0x00400008u);                              // jr v0
    poke(kSW + 32, 0);
    for (std::uint32_t k = 0; k < 4; ++k) {
        ret(kC0 + 16 * k, 0x10 + k);
        poke(kTab + 4 * k, kC0 + 16 * k);
    }
    poke(kDef - 4, 0);                                        // padding after C3's return: DEF is an entry, as C3 is
    ret(kDef, 0xFF);
    poke(kD, 0x24840001u);                                    // "data": addiu a0, a0, 1; jr ra; nop
    poke(kD + 4, kJrRa);
    poke(kD + 8, 0);
    poke(kB - 8, kJrRa);                                      // the end of something before B, so B follows a return
    poke(kB - 4, 0);
    poke(kB, 0x10000002u);                                    // b L (beq zero, zero)
    poke(kB + 4, 0);
    poke(kBData, 0x24A50001u);                                // "data" that decodes as addiu a1, a1, 1
    ret(kB + 12, 0x44);                                       // L
    poke(kRun - 8, kJrRa);
    poke(kRun - 4, 0);
    for (std::uint32_t k = 0; k < kFunctions; ++k) ret(kRun + 12 * k, 0x100 + k);
    if (version == 2) {
        for (std::uint32_t at = kY; at < kNewEnd; at += 4) poke(at, kData);
        ret(kY, 0x77);
        poke(kN, 0x03E0402Du);                                // daddu t0, ra, zero
        poke(kN + 4, jal(kK));                                // jal K
        poke(kN + 8, 0);
        poke(kN + 12, 0x24421000u);                           // addiu v0, v0, 0x1000
        poke(kN + 16, 0x0100F82Du);                           // daddu ra, t0, zero
        poke(kN + 20, kJrRa);
        poke(kN + 24, 0);
    }
}

// An executable with a code segment (a return at its entry) and the window: an executable segment with nothing in the file.
std::vector<std::uint8_t> program() {
    std::vector<std::uint8_t> e(0x100, 0);
    e[0] = 0x7F; e[1] = 'E'; e[2] = 'L'; e[3] = 'F'; e[4] = 1; e[5] = 1; e[6] = 1;
    const auto h16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(e.data() + at, &v, 2); };
    h16(16, 2); h16(18, 8);
    put(e, 20, 1);
    put(e, 24, kProgram);
    put(e, 28, 52);
    h16(40, 52); h16(42, 32); h16(44, 2);
    const auto segment = [&](std::size_t at, std::uint32_t offset, std::uint32_t address, std::uint32_t file, std::uint32_t memory) {
        put(e, at + 0, 1); put(e, at + 4, offset); put(e, at + 8, address); put(e, at + 12, address);
        put(e, at + 16, file); put(e, at + 20, memory); put(e, at + 24, 5);
    };
    segment(52, 0x100, kProgram, kProgramSize, kProgramSize);
    segment(84, 0, kWindow, 0, kWindowSize);
    std::vector<std::uint8_t> code(kProgramSize, 0);
    put(code, 0, kJrRa);
    e.insert(e.end(), code.begin(), code.end());
    return e;
}

std::size_t libraries(const fs::path &cache) {
    std::size_t n = 0;
    std::error_code error;
    for (const auto &entry : fs::directory_iterator(cache, error))
        if (entry.is_regular_file() && entry.path().filename().string().find("whole") == std::string::npos && entry.path().extension() != ".mark") ++n;
    return n;
}

// Runs the game function at pc with a0 to its return; v0.
std::uint32_t run(std::uint32_t pc, std::uint32_t a0 = 0) {
    ps2::Cpu c{};
    c.pc = pc;
    ps2::set32(c.r[31], ps2::kHandlerReturn);
    ps2::set32(c.r[4], a0);
    c.budget = 1000000;
    ps2::dispatch(c, 0, 1);
    if (c.pc != ps2::kHandlerReturn) std::printf("  (the function at 0x%08X ended at 0x%08X)\n", pc, c.pc);
    return c.r[2].w[0];
}

double seconds(std::chrono::steady_clock::time_point since) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count(); }
}

int main() {
    const fs::path cache = fs::temp_directory_path() / "ps2-ee-live-reuse2-test";
    std::error_code error;
    fs::remove_all(cache, error);
    // One library per translation: no second build of the same code with other flags in the background.
#ifdef _WIN32
    _putenv_s("PS2_EE_LIVE_QUICK", "off");
#else
    setenv("PS2_EE_LIVE_QUICK", "off", 1);
#endif
    for (std::uint32_t at = kProgram; at < kProgram + 8; at += 4) poke(at, at == kProgram ? kJrRa : 0);
    load_menu(1);
    ps2::ee::live::start(program(), cache.string(), "");
    if (!ps2::ee::live::active()) {
        std::printf("ee live reuse 2: SKIP, no C++ compiler found for the live translator\n");
        return 77;
    }
    using Clock = std::chrono::steady_clock;

    // 1. The first miss translates the window as a whole.
    auto began = Clock::now();
    check(ps2::ee::live::translate_missing(kF) && ps2::has_code(kF), "the first miss at F brings it in");
    std::printf("1. first miss at F: %zu library, %.1f s\n", libraries(cache), seconds(began));
    check(libraries(cache) == 1, "one library after the first miss");
    check(ps2::has_code(kSW) && ps2::has_code(kB) && ps2::has_code(kD) && ps2::has_code(kRun), "the whole window came in (SW, B, D, the small functions)");
    check(run(kSW, 2) == 0x12 && run(kSW, 7) == 0xFF && run(kB) == 0x44, "SW(2) returns 0x12, SW(7) 0xFF, B 0x44");

    // 2. Data the translator took for code changes, next to the switch and after the always-taken branch: a view serves SW and B.
    poke(kD, 0x24840002u);
    poke(kBData, 0x24A50002u);
    flush();
    check(!ps2::has_code(kSW), "the library of step 1 still serves SW after a word it checks changed");
    began = Clock::now();
    check(ps2::ee::live::translate_missing(kSW) && ps2::has_code(kSW), "the miss at SW after D changed is served");
    std::printf("2. D and B's data changed, miss at SW: %zu libraries, %.3f s\n", libraries(cache), seconds(began));
    check(libraries(cache) == 1, "the miss at SW translated (a new library): its switch was not bounded by its table");
    check(run(kSW, 1) == 0x11 && run(kSW, 3) == 0x13 && run(kSW, 4) == 0xFF, "SW(1) returns 0x11, SW(3) 0x13, SW(4) 0xFF");
    check(ps2::has_code(kB) && run(kB) == 0x44, "B is not served after the word behind its always-taken branch changed");
    check(!ps2::has_code(kD), "D is served although its word changed");

    // The target may already be in v0 when an interrupt changes TAB. A view of the new table
    // can serve a fresh call to SW, but cannot vouch for a jump using the old value.
    const auto sources = ps2::modules_covering(kSW);
    check(sources.size() == 1 && sources[0].module->count &&
          !ps2::view_in_place(kSW + 28, sources[0].module->units[0].function),
          "a view bounded by a jump table accepted a target loaded before an interrupt");

    // 3. Version 2: part of the menu is new. The miss at N translates only N.
    load_menu(2);
    poke(kD, 0x24840003u);
    flush();
    check(!ps2::has_code(kN) && !ps2::has_code(kY), "N or Y has code before version 2 was translated");
    began = Clock::now();
    check(ps2::ee::live::translate_missing(kN) && ps2::has_code(kN), "the miss at N brings it in");
    std::printf("3. version 2, miss at N: %zu libraries, %.1f s, Y %s\n", libraries(cache), seconds(began), ps2::has_code(kY) ? "came in with it" : "not translated");
    check(libraries(cache) == 2, "the miss at N made more than one library");
    check(!ps2::has_code(kY), "the miss at N translated the whole window (Y came in with it)");
    check(run(kN) == 0x1105, "N returns 0x1105 (function 5's 0x105 + 0x1000)");
    check(ps2::has_code(kSW) && ps2::has_code(kK) && ps2::has_code(kF), "the rest of version 2 (SW, function 5, F) is not served by the library of step 1");

    // 4. Y: translated alone too.
    began = Clock::now();
    check(ps2::ee::live::translate_missing(kY) && ps2::has_code(kY), "the miss at Y brings it in");
    std::printf("4. miss at Y: %zu libraries, %.1f s\n", libraries(cache), seconds(began));
    check(libraries(cache) == 3, "the miss at Y made more than one library");
    check(run(kY) == 0x77, "Y returns 0x77");

    // 5. A word of the table changes: what serves SW is out, and the new table is followed.
    poke(kTab + 4, kDef);
    flush();
    check(!ps2::has_code(kSW), "SW is still served after a word of its table changed");
    check(ps2::ee::live::translate_missing(kSW) && ps2::has_code(kSW), "the miss at SW after its table changed is served");
    std::printf("5. a word of the table changed, miss at SW: %zu libraries, SW(1) returns 0x%X\n", libraries(cache), run(kSW, 1));
    check(libraries(cache) == 3, "the miss at SW after its table changed was translated");
    check(run(kSW, 1) == 0xFF && run(kSW, 2) == 0x12, "SW(1) returns 0xFF (the table's new word), SW(2) 0x12");

    // 6. A case's code changes: SW is translated again, and runs the new code.
    poke(kC0 + 16 * 3, 0x24020053u);
    flush();
    check(!ps2::has_code(kSW), "SW is still served after the code of a case changed");
    began = Clock::now();
    check(ps2::ee::live::translate_missing(kSW) && ps2::has_code(kSW), "the miss at SW after C3 changed brings it in");
    std::printf("6. C3 changed, miss at SW: %zu libraries, %.1f s, SW(3) returns 0x%X\n", libraries(cache), seconds(began), run(kSW, 3));
    check(libraries(cache) == 4, "the miss at SW after C3 changed did not make one more library");
    check(run(kSW, 3) == 0x53 && run(kSW, 0) == 0x10 && run(kSW, 1) == 0xFF, "SW(3) returns 0x53 (the new code), SW(0) 0x10, SW(1) 0xFF");

    std::printf(g_failed ? "ee live reuse 2: %d checks FAILED\n" : "ee live reuse 2: PASS\n", g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
