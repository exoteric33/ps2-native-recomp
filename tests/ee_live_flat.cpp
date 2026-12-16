// A loaded-code region (flat overlay, memory outside any ELF segment) replaced by a new overlay at the same base address must be
// translated as a whole again once the earlier whole translation no longer matches enough of memory within the current region
// (100% for tiny modules < 8 checks, >= 50% for larger ones), while misses inside an overlay that still matches stay focused
// (runtime/src/ee_live.cpp).
//
// No game and no disc. Supervisor runs --cold and --warm child processes in an exclusively created cache directory and cleans up
// after both exit (avoiding open-DLL removal issues on Windows):
//   1. Overlay A whole translation (10 hard checks verified); A2 enters with whole build, isolated A3 does not.
//   2. Focused miss at A3 WITHOUT mutating A (focused lib shares A's name and has 3 checks).
//   3. Overlay B replaces A keeping ALL 3 words of A3 identical (3/3 match on focused A3, 2/10 on whole A):
//      whole_units provenance must reject focused A3 so B translates as a whole (11 checks, B2 enters).
//   4. 1-word mutation in B (10/11 still match): miss at B3 stays focused (does not pull in B4).
//   5. Overlay A returns intact: served from step 1 + step 2 libraries with 0 new libraries.
//   6. Split region (plain + with a kViewCovers view covering 43/45 entries in unit 0): unit 1 cleared and S loads into unit 2
//      -> neither flat_whole_present() nor window_reused() may block whole translation of S at the new base.
//   7. Shrinking region keeping same base: 3-unit overlay with 14/19 checks in unit 2; unit 1 cleared and unit 0 replaced ->
//      out-of-region checks in unit 2 count as misses, so unit 0 translates as a whole.
//   8. Exact 50% boundary (5/10 stays focused, 4/10 translates whole) and tiny module (< 8 checks: 2/3 translates whole).
//   9. Warm-cache restart (--warm): verifies 'w' provenance in BOTH directions:
//      (a) positive: mutating 1 word of A (9/10 still match) + new isolated miss stays focused ('w' recovered from disk);
//      (b) negative: Overlay C replaces A keeping ALL 3 words of A3 identical (3/3 match on focused A3) -> C translates whole.
// Needs a C++ compiler on PATH: ninja ps2eeliveflattest && ./ps2eeliveflattest
#include "dispatch_cache.hpp"
#include "live_build.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {
constexpr std::uint32_t kProgram = 0x00100000, kProgramSize = 0x1000;
constexpr std::uint32_t kBase = 0x00400000, kSize = 0x8000;
constexpr std::uint32_t kSplitBase = 0x00440000;
constexpr std::uint32_t kThreshBase = 0x00480000;
constexpr std::uint32_t kTinyBase = 0x004C0000;
constexpr std::uint32_t kViewBase = 0x00500000;
constexpr std::uint32_t kShrinkBase = 0x00540000;
constexpr std::uint32_t kData = 0x4C000000;  // opcode 19: invalid instruction (non-zero filler)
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
void flush() { ps2::invalidate_window_instances(); }
std::uint32_t jal(std::uint32_t to) { return 0x0C000000u | ((to >> 2) & 0x03FFFFFFu); }

void ret(std::uint32_t at, std::uint32_t value) {  // addiu v0, zero, value; jr ra; nop
    poke(at, 0x24020000u | value);
    poke(at + 4, kJrRa);
    poke(at + 8, 0);
}

void load_overlay_at(std::uint32_t base, std::uint32_t size, std::uint32_t v1_add, std::uint32_t v1b,
                     std::uint32_t v2, std::uint32_t v3, int layout) {
    for (std::uint32_t at = base; at < base + size; at += 4) poke(at, kData);
    const std::uint32_t f1 = base + 0x100, f1b = base + 0x140, f2 = base + 0x14C, f3 = base + 0x200;
    if (layout == 0) {
        // 7 words in F1 + 3 words in F1b = 10 hard check words.
        poke(f1 + 0, 0x03E0402Du);                // daddu t0, ra, zero
        poke(f1 + 4, jal(f1b));                   // jal f1b
        poke(f1 + 8, 0);                          // nop
        poke(f1 + 12, 0x24420000u | v1_add);      // addiu v0, v0, v1_add
        poke(f1 + 16, 0x0100F82Du);               // daddu ra, t0, zero
        poke(f1 + 20, kJrRa);                     // jr ra
        poke(f1 + 24, 0);                         // nop
    } else if (layout == 1) {
        // 8 words in F1 + 3 words in F1b = 11 hard check words (only jr ra + nop of F1b match layout 0 -> 2/10).
        poke(f1 + 0, 0x03E0482Du);                // daddu t1, ra, zero
        poke(f1 + 4, 0x24030001u);                // addiu v1, zero, 1
        poke(f1 + 8, jal(f1b));                   // jal f1b
        poke(f1 + 12, 0);                         // nop
        poke(f1 + 16, 0x24420000u | v1_add);      // addiu v0, v0, v1_add
        poke(f1 + 20, 0x0120F82Du);               // daddu ra, t1, zero
        poke(f1 + 24, kJrRa);                     // jr ra
        poke(f1 + 28, 0);                         // nop
    } else {
        // Layout 2 (for warm-cache replacement C): distinct from both layout 0 and layout 1.
        poke(f1 + 0, 0x03E0502Du);                // daddu t2, ra, zero
        poke(f1 + 4, 0x24050002u);                // addiu a1, zero, 2
        poke(f1 + 8, 0x24060003u);                // addiu a2, zero, 3
        poke(f1 + 12, jal(f1b));                  // jal f1b
        poke(f1 + 16, 0);                         // nop
        poke(f1 + 20, 0x24420000u | v1_add);      // addiu v0, v0, v1_add
        poke(f1 + 24, 0x0140F82Du);               // daddu ra, t2, zero
        poke(f1 + 28, kJrRa);                     // jr ra
        poke(f1 + 32, 0);                         // nop
    }
    ret(f1b, v1b);
    ret(f2, v2);
    ret(f3, v3);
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

std::size_t libraries(const fs::path &cache) {
    std::size_t n = 0;
    std::error_code error;
    for (const auto &entry : fs::directory_iterator(cache, error))
        if (entry.is_regular_file() && entry.path().extension() == ps2::live::kLibraryExtension) ++n;
    return n;
}

std::uint32_t run(std::uint32_t pc) {
    ps2::Cpu c{};
    c.pc = pc;
    ps2::set32(c.r[31], ps2::kHandlerReturn);
    c.budget = 1000000;
    ps2::dispatch(c, 0, 1);
    check(c.pc == ps2::kHandlerReturn, "function returned cleanly to kHandlerReturn");
    return c.r[2].w[0];
}

void unset_focus_env() {
#ifdef _WIN32
    _putenv_s("PS2_EE_LIVE_FOCUS", "");
#else
    unsetenv("PS2_EE_LIVE_FOCUS");
#endif
}

const ps2::ModuleInfo *latest_covering(std::uint32_t pc, std::uint32_t base) {
    const auto cov = ps2::modules_covering(pc);
    for (auto it = cov.rbegin(); it != cov.rend(); ++it)
        if (it->module->fixed_base == base) return it->module;
    return nullptr;
}

int spawn_self(const char *argv0, const char *mode, const fs::path &cache) {
    if (!ps2::os::set_env("PS2_EE_LIVE_FLAT_CACHE", ps2::os::utf8(cache))) return 127;
    std::fflush(nullptr);
#ifdef _WIN32
    wchar_t self_buf[32768];
    const DWORD n = GetModuleFileNameW(nullptr, self_buf, 32768);
    if (!n || n >= 32768) return 127;
    const auto quote = [](const std::wstring &s) {
        std::wstring out = L"\"";
        std::size_t bs = 0;
        for (wchar_t ch : s) {
            if (ch == L'\\') {
                ++bs;
            } else if (ch == L'"') {
                out.append(bs * 2 + 1, L'\\');
                out.push_back(L'"');
                bs = 0;
            } else {
                out.append(bs, L'\\');
                out.push_back(ch);
                bs = 0;
            }
        }
        out.append(bs * 2, L'\\');
        out.push_back(L'"');
        return out;
    };
    const std::wstring self(self_buf, n);
    const std::wstring qself = quote(self);
    const std::wstring wmode(mode, mode + std::strlen(mode));
    const wchar_t *args[] = {qself.c_str(), wmode.c_str(), nullptr};
    return static_cast<int>(_wspawnv(_P_WAIT, self.c_str(), args));
#else
    const pid_t pid = fork();
    if (pid < 0) return 127;
    if (pid == 0) {
        char *const args[] = {const_cast<char *>(argv0), const_cast<char *>(mode), nullptr};
        execvp(argv0, args);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return 127;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
#endif
}

fs::path create_exclusive_cache_dir() {
    const fs::path tmp = fs::temp_directory_path();
    const auto base_stamp = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
    for (unsigned attempt = 0; attempt < 256; ++attempt) {
        const fs::path candidate = tmp / ("ps2-ee-live-flat-test-" + std::to_string(base_stamp) + "-" + std::to_string(attempt));
        std::error_code ec;
        if (fs::create_directory(candidate, ec) && !ec) return candidate;
    }
    return {};
}

int run_cold(const fs::path &cache) {
    ps2::os::set_env("PS2_EE_LIVE_QUICK", "off");
    unset_focus_env();

    for (std::uint32_t at = kProgram; at < kProgram + 8; at += 4) poke(at, at == kProgram ? kJrRa : 0);
    load_overlay_at(kBase, kSize, 0x10, 0x01, 0x22, 0x33, 0);
    ps2::ee::live::start(program(), ps2::os::utf8(cache), "");
    if (!ps2::ee::live::active()) {
        std::printf("ee live flat: SKIP, no C++ compiler found for the live translator\n");
        return 77;
    }

    const std::uint32_t f1 = kBase + 0x100, f1b = kBase + 0x140, f2 = kBase + 0x14C, f3 = kBase + 0x200;
    const std::uint32_t f4 = kBase + 0x508, mut = kBase + 0x7000;

    // 1. First miss in Overlay A translates it as a whole (10 hard checks).
    check(ps2::ee::live::translate_missing(f1) && ps2::has_code(f1), "1: miss at A1 translates");
    check(libraries(cache) == 1, "1: one library after overlay A");
    const ps2::ModuleInfo *modA = latest_covering(f1, kBase);
    check(modA && modA->check_count == 10, "1: overlay A whole module has exactly 10 check words");
    check(ps2::has_code(f2), "1: A2 came in with whole translation of overlay A");
    check(!ps2::has_code(f3), "1: isolated A3 not translated yet");
    check(run(f1) == 0x11 && run(f2) == 0x22, "1: A1 returns 0x11, A2 returns 0x22");

    // 2. Focused miss at A3 WITHOUT mutating A (hash intact -> focused lib shares A's name and has 3 checks).
    check(ps2::ee::live::translate_missing(f3) && ps2::has_code(f3), "2: focused miss at A3 with intact hash translates");
    check(libraries(cache) == 2, "2: second library for focused miss A3");
    const ps2::ModuleInfo *modA3 = latest_covering(f3, kBase);
    check(modA3 && modA3->check_count == 3, "2: focused A3 module has 3 check words");
    check(run(f3) == 0x33, "2: A3 returns 0x33");

    // 3. Overlay B replaces A keeping ALL 3 words of A3 identical (0x33 -> 3/3 = 100% match on focused A3, while whole A matches 2/10).
    //    Without whole_units provenance, focused A3 would match 3/3 and block whole translation of B.
    load_overlay_at(kBase, kSize, 0x50, 0x05, 0x66, 0x33, 1);
    flush();
    check(!ps2::has_code(f1) && !ps2::has_code(f2), "3: overlay A modules no longer serve overlay B");
    check(ps2::has_code(f3), "3: focused A3 still matches 3/3 words in overlay B (discriminates provenance)");
    check(ps2::ee::live::translate_missing(f1) && ps2::has_code(f1), "3: miss at B1 translates");
    check(libraries(cache) == 3, "3: third library for whole overlay B");
    const ps2::ModuleInfo *modB = latest_covering(f1, kBase);
    check(modB && modB->check_count == 11, "3: overlay B whole module has exactly 11 check words");
    check(ps2::has_code(f2), "3: B2 came in with whole translation of overlay B (not blocked by 3/3 focused A3)");
    check(run(f1) == 0x55 && run(f2) == 0x66, "3: B1 returns 0x55, B2 returns 0x66");

    // 4. 1-word mutation in B1b (10/11 still match) + mutable data + isolated B3b + sentinel B4 after return: miss at B3b stays focused.
    const std::uint32_t f3b = kBase + 0x240;
    ret(f3b, 0x77);
    poke(mut, 0x87654321u);
    poke(f1b, 0x24020006u);
    poke(f4 - 8, kJrRa);
    poke(f4 - 4, 0);
    ret(f4, 0x88);
    flush();
    check(!ps2::has_code(f1), "4: exact overlay B module invalidated by 1-word mutation");
    check(ps2::ee::live::translate_missing(f3b) && ps2::has_code(f3b), "4: miss at B3b translates");
    check(libraries(cache) == 4, "4: fourth library for focused miss B3b");
    check(!ps2::has_code(f4), "4: miss at B3b stayed focused despite 1-word mutation (did not translate B4)");
    check(run(f3b) == 0x77, "4: B3b returns 0x77");

    // 5. Overlay A returns intact: served from step 1 whole library + step 2 focused library with 0 new libraries.
    load_overlay_at(kBase, kSize, 0x10, 0x01, 0x22, 0x33, 0);
    flush();
    check(ps2::has_code(f1) && ps2::has_code(f2) && ps2::has_code(f3), "5: overlay A served again on return");
    check(libraries(cache) == 4, "5: no new library when overlay A returns");
    check(run(f1) == 0x11 && run(f2) == 0x22 && run(f3) == 0x33, "5: A1/A2/A3 return 0x11/0x22/0x33");

    // 6a. Plain split region: A spans 3 units (0x00440000..0x0044BFFF) with checks in unit 0.
    //     Unit 1 is cleared and S loads into unit 2 (0x00448000): different base must translate S as a whole.
    load_overlay_at(kSplitBase, 0xC000, 0x10, 0x01, 0x22, 0x33, 0);
    check(ps2::ee::live::translate_missing(kSplitBase + 0x100), "6a: 3-unit region translates whole");
    check(libraries(cache) == 5, "6a: fifth library for 3-unit region");
    std::memset(ps2::g_ram + kSplitBase + 0x4000, 0, 0x4000);
    load_overlay_at(kSplitBase + 0x8000, 0x4000, 0x40, 0x02, 0x44, 0x45, 1);
    flush();
    check(ps2::ee::live::translate_missing(kSplitBase + 0x8100), "6a: split unit 2 translates");
    check(libraries(cache) == 6, "6a: sixth library for split unit 2");
    check(ps2::has_code(kSplitBase + 0x814C), "6a: split unit 2 translated as a whole (S2 came in)");
    check(run(kSplitBase + 0x8100) == 0x42 && run(kSplitBase + 0x814C) == 0x44, "6a: S1=0x42, S2=0x44");

    // 6b. Split region with an active kViewCovers view:
    //     3 units at kViewBase where v0 calls fn_bad (1 entry) and fn_good (calls 20 leaf functions g[0..19] -> 41 entries).
    //     Mutating fn_bad invalidates only v0's entry + fn_bad (2 of 45 entries -> 43/45 = 95.6% >= 90% intact), so a miss
    //     on intact g[0] installs a kViewCovers view covering [kViewBase, kViewBase+0xC000). Then zero unit 1 and load S into
    //     unit 2 while keeping unit 0 intact: window_reused() is true for unit 2, yet !flat allows S to translate as a whole!
    for (std::uint32_t at = kViewBase; at < kViewBase + 0xC000; at += 4) poke(at, kData);
    const std::uint32_t v0 = kViewBase + 0x100, fn_bad = kViewBase + 0x180, fn_good = kViewBase + 0x200;
    poke(v0 + 0, 0x27BDFFF0u); poke(v0 + 4, 0xAFBF0000u);
    poke(v0 + 8, jal(fn_bad)); poke(v0 + 12, 0);
    poke(v0 + 16, jal(fn_good)); poke(v0 + 20, 0);
    poke(v0 + 24, 0x8FBF0000u); poke(v0 + 28, kJrRa); poke(v0 + 32, 0x27BD0010u);
    ret(fn_bad, 0x01);
    poke(fn_good + 0, 0x27BDFFF0u); poke(fn_good + 4, 0xAFBF0000u);
    for (std::uint32_t i = 0; i < 20; ++i) {
        const std::uint32_t g = kViewBase + 0x400 + i * 0x10;
        poke(fn_good + 8 + i * 8, jal(g));
        poke(fn_good + 12 + i * 8, 0);
        ret(g, 0x10 + i);
    }
    poke(fn_good + 8 + 20 * 8, 0x8FBF0000u);
    poke(fn_good + 12 + 20 * 8, kJrRa);
    poke(fn_good + 16 + 20 * 8, 0x27BD0010u);
    check(ps2::ee::live::translate_missing(v0), "6b: 3-unit view region translates whole");
    // Mutate fn_bad and miss on intact g[0] to install a kViewCovers view (>= 90% of entries intact).
    ret(fn_bad, 0x79);
    flush();
    check(ps2::ee::live::translate_missing(kViewBase + 0x400), "6b: miss on intact g[0] installs kViewCovers view");
    // Clear unit 1 and load S into unit 2 (kViewBase + 0x8000) while unit 0's intact functions remain.
    std::memset(ps2::g_ram + kViewBase + 0x4000, 0, 0x4000);
    load_overlay_at(kViewBase + 0x8000, 0x4000, 0x30, 0x03, 0x34, 0x35, 1);
    flush();
    check(ps2::window_reused(kViewBase + 0x8000, 0x4000), "6b: precondition: kViewCovers view makes window_reused() true");
    check(ps2::ee::live::translate_missing(kViewBase + 0x8100), "6b: split unit 2 with active view translates");
    check(ps2::has_code(kViewBase + 0x814C), "6b: kViewCovers view did not block whole translation of split unit 2 (S2 came in)");
    check(run(kViewBase + 0x8100) == 0x33 && run(kViewBase + 0x814C) == 0x34, "6b: S1=0x33, S2=0x34");

    // 7. Shrinking region keeping the same base:
    //    3-unit region at kShrinkBase where 14 of 19 checks live in unit 2 (kShrinkBase + 0x8100) and 5 in unit 0.
    //    Clear unit 1 and replace unit 0 completely (size shrinks from 0xC000 to 0x4000 at the same base):
    //    the 14 intact check words in unit 2 lie outside [kShrinkBase, kShrinkBase + 0x4000) and must count as misses -> whole translation.
    for (std::uint32_t at = kShrinkBase; at < kShrinkBase + 0xC000; at += 4) poke(at, kData);
    // Unit 0 entry at +0x100 calls unit 2 (+0x8100, 14 words) via jal so unit 2 is a registered function entry with 14 hard check words.
    const std::uint32_t sh_u0 = kShrinkBase + 0x100, sh_u2 = kShrinkBase + 0x8100;
    poke(sh_u0 + 0, 0x03E08021u); // addu s0, ra, zero
    poke(sh_u0 + 4, jal(sh_u2));
    poke(sh_u0 + 8, 0);
    poke(sh_u0 + 12, 0x02000008u); // jr s0
    poke(sh_u0 + 16, 0);
    for (std::uint32_t i = 0; i < 11; ++i) {
        poke(sh_u2 + i * 4, 0x24030001u + i); // addiu v1, zero, 1..11
    }
    poke(sh_u2 + 44, 0x24020019u); // addiu v0, zero, 0x19
    poke(sh_u2 + 48, kJrRa);
    poke(sh_u2 + 52, 0);
    check(ps2::ee::live::translate_missing(sh_u0), "7: 3-unit shrinking region translates whole");
    check(run(sh_u0) == 0x19, "7: initial 3-unit region returns 0x19 via unit 2");
    const ps2::ModuleInfo *modShrink = latest_covering(sh_u0, kShrinkBase);
    std::uint32_t shrink_u2_checks = 0;
    if (modShrink) {
        for (std::uint32_t k = 0; k < modShrink->check_count; ++k) {
            if (modShrink->checks[2 * k] >= 0x4000u) ++shrink_u2_checks;
        }
    }
    check(modShrink && modShrink->check_count == 19 && shrink_u2_checks == 14,
          "7: precondition: 14 of 19 check words lie in unit 2 (>= 0x4000)");
    // Zero middle unit 1 (shrinking loaded_run at kShrinkBase to 1 unit = 0x4000) and replace unit 0 completely, leaving unit 2 intact.
    std::memset(ps2::g_ram + kShrinkBase + 0x4000, 0, 0x4000);
    load_overlay_at(kShrinkBase, 0x4000, 0x60, 0x04, 0x65, 0x66, 1);
    flush();
    check(ps2::ee::live::translate_missing(sh_u0), "7: shrunk unit 0 translates");
    check(ps2::has_code(kShrinkBase + 0x14C), "7: shrunk unit 0 translated as a whole (checks in unit 2 counted as misses)");
    check(run(sh_u0) == 0x64 && run(kShrinkBase + 0x14C) == 0x65, "7: shrunk unit 0 F1=0x64, F2=0x65");

    // 8. Exact threshold boundary (5/10 stays focused, 4/10 translates whole) and tiny module (< 8 checks: 2/3 translates whole).
    load_overlay_at(kThreshBase, kSize, 0x10, 0x01, 0x22, 0x33, 0);
    const std::uint32_t tf1 = kThreshBase + 0x100, tf3 = kThreshBase + 0x200, tf3b = kThreshBase + 0x240;
    const std::uint32_t ts1 = kThreshBase + 0x508, ts2 = kThreshBase + 0x548;
    ret(tf3b, 0x34);
    check(ps2::ee::live::translate_missing(tf1), "8: threshold overlay translates whole");
    const ps2::ModuleInfo *modT = latest_covering(tf1, kThreshBase);
    check(modT && modT->check_count == 10, "8: threshold overlay has 10 check words");
    if (modT && modT->check_count == 10) {
        // Mutate exactly 5 of 10 check words (leaving 5/10 = 50% matching -> must stay focused).
        for (std::uint32_t k = 0; k < 5; ++k) poke(kThreshBase + modT->checks[2 * k], modT->checks[2 * k + 1] ^ 1u);
        poke(ts1 - 8, kJrRa); poke(ts1 - 4, 0); ret(ts1, 0x71);
        flush();
        check(ps2::ee::live::translate_missing(tf3) && ps2::has_code(tf3), "8: 5/10 miss at T3 translates");
        check(!ps2::has_code(ts1), "8: 5/10 matching stayed focused (did not translate sentinel TS1)");
        // Mutate a 6th check word (leaving 4/10 = 40% matching -> must translate whole).
        poke(kThreshBase + modT->checks[2 * 5], modT->checks[2 * 5 + 1] ^ 1u);
        poke(ts2 - 8, kJrRa); poke(ts2 - 4, 0); ret(ts2, 0x72);
        flush();
        check(ps2::ee::live::translate_missing(tf3b) && ps2::has_code(tf3b), "8: 4/10 miss at T3b translates");
        check(ps2::has_code(ts2), "8: 4/10 matching translated whole (sentinel TS2 came in)");
    }

    // Tiny module (3 check words < 8): 1-word change (2/3) must translate whole.
    for (std::uint32_t at = kTinyBase; at < kTinyBase + 0x4000; at += 4) poke(at, kData);
    ret(kTinyBase + 0x100, 0x11);
    check(ps2::ee::live::translate_missing(kTinyBase + 0x100), "8: tiny 3-word module translates whole");
    const ps2::ModuleInfo *modTiny = latest_covering(kTinyBase + 0x100, kTinyBase);
    check(modTiny && modTiny->check_count == 3, "8: tiny module has exactly 3 check words");
    if (modTiny && modTiny->check_count == 3) {
        ret(kTinyBase + 0x100, 0x22);  // changes 1 of 3 words (addiu immediate), leaving jr ra + nop intact (2/3)
        poke(kTinyBase + 0x10C, 0x24020033u); poke(kTinyBase + 0x110, kJrRa); poke(kTinyBase + 0x114, 0);  // after return
        flush();
        check(ps2::ee::live::translate_missing(kTinyBase + 0x100), "8: tiny modified module translates");
        check(ps2::has_code(kTinyBase + 0x10C), "8: tiny 2/3 module translated whole (sentinel after return came in)");
    }

    std::printf(g_failed ? "ee live flat (cold): %d checks FAILED\n" : "ee live flat (cold): PASS\n", g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}

int run_warm(const fs::path &cache) {
    ps2::os::set_env("PS2_EE_LIVE_QUICK", "off");
    unset_focus_env();
    for (std::uint32_t at = kProgram; at < kProgram + 8; at += 4) poke(at, at == kProgram ? kJrRa : 0);
    load_overlay_at(kBase, kSize, 0x10, 0x01, 0x22, 0x33, 0);
    ps2::ee::live::start(program(), ps2::os::utf8(cache), "");
    if (!ps2::ee::live::active()) return 77;

    const std::size_t before = libraries(cache);
    const std::uint32_t f1 = kBase + 0x100, f1b = kBase + 0x140, f2 = kBase + 0x14C, f3 = kBase + 0x200;
    check(ps2::has_code(f1) && ps2::has_code(f2) && ps2::has_code(f3), "warm: A1/A2/A3 served immediately from cache");
    check(run(f1) == 0x11 && run(f2) == 0x22 && run(f3) == 0x33, "warm: A1/A2/A3 return 0x11/0x22/0x33");
    check(libraries(cache) == before, "warm: no new library for cached overlay A");

    // 9a. Positive provenance test after warm restart: mutate data (changes image name so g->whole misses) and 1 word of A1b
    //     (leaving 9/10 checks of cached whole A matching), plant isolated A3w and after-return sentinel ASw.
    //     Because 'w' was recovered into g->whole_units at start(), flat_whole_present() returns true -> miss stays focused (ASw not translated).
    const std::uint32_t f3w = kBase + 0x280, fsw = kBase + 0x548;
    poke(kBase + 0x7000, 0x13572468u);
    poke(f1b, 0x24020002u);
    ret(f3w, 0x44);
    poke(fsw - 8, kJrRa); poke(fsw - 4, 0); ret(fsw, 0x89);
    flush();
    check(ps2::ee::live::translate_missing(f3w) && ps2::has_code(f3w), "warm 9a: miss at A3w translates");
    check(!ps2::has_code(fsw), "warm 9a: 'w' provenance recovered from cache kept miss focused (sentinel ASw not translated)");
    check(run(f3w) == 0x44, "warm 9a: A3w returns 0x44");
    check(libraries(cache) == before + 1, "warm 9a: one focused library added for A3w");

    // 9b. Negative provenance test after warm restart: load Overlay C (layout 2) keeping ALL 3 words of A3 identical (0x33 -> 3/3 match on focused A3).
    //     Focused A3 from warm cache MUST NOT masquerade as a whole module -> C translates as a whole (C2 enters).
    load_overlay_at(kBase, kSize, 0x90, 0x09, 0xAA, 0x33, 2);
    flush();
    check(!ps2::has_code(f1) && !ps2::has_code(f2), "warm 9b: cached A/B modules do not serve overlay C");
    check(ps2::has_code(f3), "warm 9b: focused A3 matches 3/3 words in overlay C (discriminates provenance)");
    check(ps2::ee::live::translate_missing(f1) && ps2::has_code(f1), "warm 9b: overlay C miss at C1 translates");
    check(ps2::has_code(f2), "warm 9b: C2 came in with whole translation of overlay C after restart");
    check(run(f1) == 0x99 && run(f2) == 0xAA, "warm 9b: C1 returns 0x99, C2 returns 0xAA");
    check(libraries(cache) == before + 2, "warm 9b: exactly one new library for whole overlay C");

    std::printf(g_failed ? "ee live flat (warm): %d checks FAILED\n" : "ee live flat (warm): PASS\n", g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}

}  // namespace

int main(int argc, char **argv) {
    if (argc == 2) {
        const std::string env_cache = ps2::os::env("PS2_EE_LIVE_FLAT_CACHE");
        if (!env_cache.empty()) {
            if (std::strcmp(argv[1], "--cold") == 0) return run_cold(ps2::os::path(env_cache));
            if (std::strcmp(argv[1], "--warm") == 0) return run_warm(ps2::os::path(env_cache));
        }
    }

    const fs::path cache = create_exclusive_cache_dir();
    if (cache.empty()) {
        std::fprintf(stderr, "ee live flat: failed to create exclusive cache directory\n");
        return 1;
    }
    const int cold_rc = spawn_self(argv[0], "--cold", cache);
    int rc = cold_rc;
    if (cold_rc == 0) {
        const int warm_rc = spawn_self(argv[0], "--warm", cache);
        rc = warm_rc;
    }
    std::error_code ec;
    fs::remove_all(cache, ec);
    if (rc == 0) std::printf("ee live flat: PASS\n");
    return rc;
}
