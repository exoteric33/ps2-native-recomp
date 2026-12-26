// Fixed-base overlay check-word fail hint: repeated misses against a large overlay whose mismatch sits near
// the end of its check array must stay O(1) without ever skipping a live RAM check when the bytes are restored
// or a different word changes. No game needed: ninja ps2dispatchfailhinttest.
#include "dispatch_cache.hpp"
#include "ps2/generated.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
void unit_fn(ps2::Cpu &c, std::uint32_t entry, std::uint32_t) {
    ps2::set32(c.r[2], entry);
    c.pc = c.r[31].w[0];
}

constexpr std::uint32_t kBase = 0x00400000;
constexpr std::uint32_t kSize = 0x00400000;          // 4 MiB fixed-base overlay (like Ratchet: Deadlocked planet overlays)
constexpr std::uint32_t kCheckCount = 524288;        // 512k check words (2 MiB of checked code)
constexpr std::uint32_t kKnownOff = 0x40;
constexpr std::uint32_t kLastIdx = kCheckCount - 1;
constexpr std::uint32_t kMidIdx = kCheckCount / 2;
constexpr int kMissIters = 20000;

int g_failed = 0;
void check(bool ok, const char *what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

void write_word(std::uint32_t addr, std::uint32_t v) { std::memcpy(ps2::g_ram + addr, &v, 4); }
}

int main() {
    std::printf("fixed-base module loaded_at() fail hint:\n");

    std::vector<std::uint16_t> entries(kSize / 4, 0);
    entries[kKnownOff / 4] = 1;
    std::vector<std::uint32_t> checks(static_cast<std::size_t>(kCheckCount) * 2);

    for (std::uint32_t i = 0; i < kCheckCount; ++i) {
        const std::uint32_t off = i * 4;
        const std::uint32_t word = 0x24020000u | (i & 0xFFFFu);
        write_word(kBase + off, word);
        checks[static_cast<std::size_t>(i) * 2] = off;
        checks[static_cast<std::size_t>(i) * 2 + 1] = word;
    }

    ps2::UnitInfo unit{0, kSize, unit_fn, entries.data()};
    const ps2::ModuleInfo module{"synthetic_4mb", kBase, kSize, checks.data(), kCheckCount, &unit, 1};
    const ps2::UnitInfo none{};
    ps2::register_units(&none, 0);
    ps2::register_modules(&module, 1);

    // 1. Mutate the very last check word so a linear scan from index 0 would scan all 512k words per miss.
    const std::uint32_t last_off = kLastIdx * 4;
    const std::uint32_t last_orig = checks[static_cast<std::size_t>(kLastIdx) * 2 + 1];
    write_word(kBase + last_off, last_orig ^ 0xFFFFFFFFu);

    const auto t0 = std::chrono::steady_clock::now();
    bool any_hit = false;
    for (int i = 0; i < kMissIters; ++i) {
        if (ps2::has_code(kBase + kKnownOff)) {
            any_hit = true;
            break;
        }
    }
    const double ms1 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  %d misses with late mismatch took %.2f ms\n", kMissIters, ms1);
    check(!any_hit, "late mismatch rejects every lookup");
    check(ms1 < 200.0, "repeated misses with late mismatch stay O(1) (< 200 ms)");

    // 2. Restore the last word: fail hint must not cause a false negative.
    write_word(kBase + last_off, last_orig);
    check(ps2::has_code(kBase + kKnownOff), "restoring mismatched word immediately allows match");

    // 3. Invalidate instances and mutate a different word in the middle: hint must update to the new mismatch.
    ps2::invalidate_window_instances();
    const std::uint32_t mid_off = kMidIdx * 4;
    const std::uint32_t mid_orig = checks[static_cast<std::size_t>(kMidIdx) * 2 + 1];
    write_word(kBase + mid_off, mid_orig ^ 0xFFFFFFFFu);

    const auto t1 = std::chrono::steady_clock::now();
    any_hit = false;
    for (int i = 0; i < kMissIters; ++i) {
        if (ps2::has_code(kBase + kKnownOff)) {
            any_hit = true;
            break;
        }
    }
    const double ms2 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    std::printf("  %d misses after moving mismatch to middle took %.2f ms\n", kMissIters, ms2);
    check(!any_hit, "moved mismatch rejects every lookup");
    check(ms2 < 200.0, "repeated misses after moving mismatch stay O(1) (< 200 ms)");

    // 4. Restore the middle word and verify dispatch executes the entry.
    write_word(kBase + mid_off, mid_orig);
    ps2::Cpu c{};
    c.pc = kBase + kKnownOff;
    c.r[31].w[0] = 0x00100000;
    ps2::dispatch(c, 0, 0);
    check(c.r[2].w[0] == 1 && c.pc == 0x00100000, "restoring moved mismatch allows dispatch to run entry 1");

    if (g_failed) {
        std::printf("dispatch fail hint: %d checks FAILED\n", g_failed);
        return 1;
    }
    std::printf("dispatch fail hint: PASS\n");
    return 0;
}
