// The picture pace's second sign of a new picture, for games that copy each picture into one shown buffer (runtime/include/ps2/pace.hpp,
// into_shown). No game needed: ninja ps2pacecopytest && ./ps2pacecopytest
// A made-up GS (PMODE, DISPFB1/2) and made-up games that set FRAME_1 the way a one-buffer game (God of War II) and a two-buffer game do;
// every FRAME write goes through into_shown, and the refreshes it names go through the same counter and hold the kernel uses.
#include "ps2/pace.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int g_failed = 0;

void check(bool ok, const char *what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

// FRAME_1: FBP in bits 0-8 (units of 2048 words), FBW in bits 16-21, PSM in bits 24-29, FBMSK in bits 32-63 (GS manual).
std::uint64_t frame_reg(std::uint64_t fbp, std::uint64_t fbw = 10, std::uint64_t psm = 0, std::uint64_t mask = 0) {
    return fbp | fbw << 16 | psm << 24 | mask << 32;
}
// DISPFB1/2: FBP in bits 0-8 (the same unit), FBW in bits 9-14, PSM in bits 15-19, DBX/DBY above.
std::uint64_t dispfb_reg(std::uint64_t fbp, std::uint64_t fbw = 10, std::uint64_t psm = 0, std::uint64_t dbx = 0, std::uint64_t dby = 0) {
    return fbp | fbw << 9 | psm << 15 | dbx << 32 | dby << 43;
}

struct Gs {
    std::uint64_t pmode = 1, dispfb1 = 0, dispfb2 = 0;
};

// What the kernel does with a FRAME write (gs::frame_set, kernel::pace_copy), for a game whose pace uses the copy sign.
struct Kernel {
    ps2::pace::Hold hold;
    ps2::pace::Count copies;
    int holds = 0;
    std::uint64_t until = 0;
    void frame_write(const Gs &gs, std::uint64_t value, std::uint64_t refresh) {
        if (!ps2::pace::into_shown(value, gs.pmode, gs.dispfb1, gs.dispfb2)) return;
        copies.picture(refresh);
        if (const std::uint64_t u = hold.copied(refresh)) ++holds, until = u;
    }
};

constexpr std::uint64_t kShown = 0x000, kWork = 0x070;  // the TV's buffer at base 0, the game's own picture at 0x70 * 2048 words

// A one-buffer game: it draws its picture into the work buffer for `work` refreshes, copies it into the shown buffer (FRAME at the shown
// base, then a second pass for the overlay, the same refresh), waits for the next vertical blank and starts the next picture. Refresh k
// starts at time k. Returns the refresh of each copy.
std::vector<std::uint64_t> one_buffer(Kernel &k, double work, int count) {
    Gs gs;
    gs.dispfb1 = dispfb_reg(kShown);
    std::vector<std::uint64_t> copied;
    double t = 0.25;
    for (int i = 0; i < count; ++i) {
        const auto start = static_cast<std::uint64_t>(std::floor(t));
        k.frame_write(gs, frame_reg(kWork), start);                       // the 3D picture
        k.frame_write(gs, frame_reg(0x0A0, 4, 0x02), start);              // a shadow map somewhere else
        const auto done = static_cast<std::uint64_t>(std::floor(t + work));
        k.until = 0;
        k.frame_write(gs, frame_reg(kShown), done);                       // the copy into the shown buffer
        k.frame_write(gs, frame_reg(kShown, 10, 0, 0xFF000000u), done);   // the overlay on top, the same refresh: the same picture
        copied.push_back(done);
        t = k.until ? static_cast<double>(k.until) : static_cast<double>(done + 1);  // held to that vertical blank, or the next one
    }
    return copied;
}

bool gaps_are(const std::vector<std::uint64_t> &r, std::uint64_t gap) {
    for (std::size_t i = 3; i < r.size(); ++i)
        if (r[i] - r[i - 1] != gap) return false;
    return true;
}

// Which thread a hold is for: the old rule (the current thread, whatever it is; 0 in the idle loop) and the one now.
using ThreadRule = int (*)(bool in_handler, int current, bool current_runs, int busiest);
int old_rule(bool in_handler, int current, bool, int) { return in_handler ? -1 : current; }

// A game like Ghost Recon 2 in its log (#141): its main thread (1) does the picture's work and starts the drawing, then waits in
// the idle loop for the next vertical blank; the copy into the shown buffer is drawn while no thread runs (a transfer that goes on from
// a timed event, or VU1's drawing handed on when the processor idles). A helper thread (3, higher priority) runs first after every
// vertical blank. The kernel's hold is modelled as kernel.cpp has it: asked at the sign (pace_hold), served at the next safe point of
// the thread it is for (pace_serve), dropped once its refresh has come. Returns the refreshes of the copies.
struct Threads {
    ps2::pace::Hold hold;
    ps2::pace::Count copies;
    ps2::pace::Busy busy;
    ThreadRule rule = old_rule;
    std::uint64_t until = 0, held_until[4] = {};
    int pin = 0, served = 0, helper_held = 0;

    // A safe point (kernel service) of thread `t` in refresh `r`: true when it is held from here.
    bool safe_point(int t, std::uint64_t r) {
        busy.ran(t);
        if (!until) return false;
        if (r >= until) return until = 0, false;
        if (pin < 0) pin = t;
        if (t != pin) return false;
        held_until[t] = until;
        until = 0;
        ++served;
        if (t == 3) ++helper_held;
        return true;
    }
    void copy_sign(std::uint64_t r, bool in_handler, int current, bool current_runs) {
        copies.picture(r);
        if (const std::uint64_t u = hold.copied(r)) until = u, pin = rule(in_handler, current, current_runs, busy.busiest());
    }
};

std::vector<std::uint64_t> idle_copier(Threads &k, int refreshes) {
    std::vector<std::uint64_t> copied;
    for (std::uint64_t r = 1; r <= static_cast<std::uint64_t>(refreshes); ++r) {
        k.busy.refresh();                                                   // the vertical blank
        if (k.held_until[3] <= r) k.safe_point(3, r);                       // the helper runs first, one time slice
        if (k.held_until[1] > r) continue;                                  // main is held through this refresh
        bool held = false;
        for (int slice = 0; slice < 10 && !held; ++slice) held = k.safe_point(1, r);
        if (held) continue;
        k.copy_sign(r, false, 0, false);                                    // main waits in the idle loop; the copy is drawn now
        copied.push_back(r);
    }
    return copied;
}

}  // namespace

int main() {
    // The sign itself.
    check(ps2::pace::into_shown(frame_reg(0), 1, dispfb_reg(0), 0), "FRAME_1 at the base DISPFB1 shows (EN1 on): into the shown buffer");
    check(ps2::pace::into_shown(frame_reg(0x46, 10, 0x02, 0xFFFFFFFFu), 1, dispfb_reg(0x46, 10, 0x00, 5, 7), 0),
          "only the base counts: FBW, PSM, the write mask and DBX/DBY do not");
    check(!ps2::pace::into_shown(frame_reg(0x70), 1, dispfb_reg(0), 0), "FRAME_1 at another base: not the shown buffer");
    check(!ps2::pace::into_shown(frame_reg(0), 0, dispfb_reg(0), dispfb_reg(0)), "no read circuit on (PMODE 0): nothing is shown");
    check(!ps2::pace::into_shown(frame_reg(0x46), 1, dispfb_reg(0), dispfb_reg(0x46)), "DISPFB2's base with only EN1 on: not shown");
    check(ps2::pace::into_shown(frame_reg(0x46), 2, dispfb_reg(0), dispfb_reg(0x46)), "DISPFB2's base with EN2 on: shown");
    check(ps2::pace::into_shown(frame_reg(0x46), 3, dispfb_reg(0), dispfb_reg(0x46)) && ps2::pace::into_shown(frame_reg(0), 3, dispfb_reg(0), dispfb_reg(0x46)),
          "both circuits on: either base is shown");
    check(ps2::pace::into_shown(frame_reg(0x100), 1, dispfb_reg(0x100, 1), 0),
          "FBP is 9 bits in both: bit 9 of DISPFB (the lowest bit of FBW) is not part of the base");

    // A one-buffer game that is quick (0.4 of a refresh): a copy every refresh with the pace off, every second one with 'pace = 30 copy'.
    {
        Kernel off;
        const std::vector<std::uint64_t> r = one_buffer(off, 0.4, 40);
        check(gaps_are(r, 1) && off.holds == 0, "one buffer, pace off: a picture every refresh, never held");
        check(off.copies.pictures == 40, "one buffer, pace off: the count sees 40 pictures in 40 refreshes (two FRAME writes a refresh count once)");
        check(off.copies.gaps[0] == 39, "one buffer, pace off: 39 gaps of 1 refresh");
    }
    {
        Kernel on;
        on.hold.every = 2;
        const std::vector<std::uint64_t> r = one_buffer(on, 0.4, 40);
        check(gaps_are(r, 2), "one buffer, 'pace = 30 copy': a picture every second refresh");
        check(on.holds >= 38, "one buffer, 'pace = 30 copy': held once for every picture");
        check(r[31] - r[1] == 60, "one buffer, 'pace = 30 copy': 30 pictures in 60 refreshes");
        check(on.copies.gaps[1] >= 38 && on.copies.gaps[0] <= 1, "one buffer, 'pace = 30 copy': the count sees the gaps of 2 (one gap of 1 before the first hold)");
    }
    {
        Kernel twenty;
        twenty.hold.every = 3;
        check(gaps_are(one_buffer(twenty, 0.4, 40), 3), "one buffer, 'pace = 20 copy': a picture every third refresh");
    }
    {   // a game that already needs 1.5 refreshes a picture is not held, the same as with the pace off
        Kernel slow, slow_off;
        slow.hold.every = 2;
        const std::vector<std::uint64_t> a = one_buffer(slow, 1.5, 40), b = one_buffer(slow_off, 1.5, 40);
        check(a == b && slow.holds == 0, "one buffer, slow (1.5 refreshes a picture): not held, the same pictures as with the pace off");
    }

    // A two-buffer game: it draws into the buffer the TV does not show and swaps DISPFB at the vertical blank. Its FRAME is never the
    // shown buffer, so the copy count stays at 0 and the swap count is what the line uses.
    {
        Gs gs;
        Kernel k;
        ps2::pace::Count flips;
        std::uint64_t front = 0x000, back = 0x046;
        gs.dispfb1 = dispfb_reg(front);
        for (std::uint64_t refresh = 0; refresh < 60; ++refresh) {
            k.frame_write(gs, frame_reg(back), refresh);
            std::swap(front, back);
            gs.dispfb1 = dispfb_reg(front);
            flips.picture(refresh);
        }
        check(k.copies.pictures == 0 && flips.pictures == 60, "two buffers: no copy sign, 60 swaps in 60 refreshes");
    }

    // Which thread a hold is for (pace.hpp, hold_thread).
    check(ps2::pace::hold_thread(true, 1, true, 1) == -1, "hold thread: a sign in an interrupt handler holds the thread that runs after it");
    check(ps2::pace::hold_thread(false, 4, true, 1) == 4, "hold thread: a sign in a running thread holds that thread (as before)");
    check(ps2::pace::hold_thread(false, 0, false, 1) == 1, "hold thread: a sign while no thread runs holds the thread that ran the most lately");
    check(ps2::pace::hold_thread(false, 0, false, 0) == -1, "hold thread: no thread ran yet (after a load): the thread that runs next");
    {
        ps2::pace::Busy b;
        for (int i = 0; i < 10; ++i) b.ran(1);
        b.ran(3);
        b.refresh();
        b.ran(3);
        check(b.busiest() == 1, "busy: the thread with the most time slices over the last refreshes, not the one that ran last");
    }

    // A one-buffer game whose copy is drawn while it waits in the idle loop (Ghost Recon 2's log in #141: held 115 times in 8020 refreshes,
    // 2200 gaps of 1 refresh). The old rule held "thread 0", which never runs: the game was never held.
    {
        Threads before;
        before.hold.every = 2;
        const std::vector<std::uint64_t> r = idle_copier(before, 60);
        check(gaps_are(r, 1) && before.served == 0, "idle copier, old rule: still a picture every refresh, the hold is never served (the bug in #141)");
    }
    {
        Threads now;
        now.hold.every = 2;
        now.rule = ps2::pace::hold_thread;
        const std::vector<std::uint64_t> r = idle_copier(now, 60);
        check(gaps_are(r, 2), "idle copier, 'pace = 30 copy': a picture every second refresh");
        check(now.served >= 28 && now.helper_held == 0, "idle copier: held once for every picture, always the main thread, never the helper");
        check(now.copies.gaps[1] >= 28 && now.copies.gaps[0] <= 1, "idle copier: the count sees the gaps of 2");
    }
    {
        Threads off;
        off.rule = ps2::pace::hold_thread;
        check(gaps_are(idle_copier(off, 60), 1) && off.served == 0, "idle copier, pace off: a picture every refresh, never held");
    }

    // The setting's words.
    check(ps2::pace::parse_setting("30 copy").every == 2 && ps2::pace::parse_setting("30 copy").sign == ps2::pace::Sign::copy,
          "setting: '30 copy' is one picture every 2 refreshes by the copy sign");
    check(ps2::pace::parse_setting(" 20 COPY ").every == 3 && ps2::pace::parse_setting("20 copy").sign == ps2::pace::Sign::copy, "setting: '20 copy', any case");
    check(ps2::pace::parse_setting("30").sign == ps2::pace::Sign::flip && ps2::pace::parse_setting("30 flip").sign == ps2::pace::Sign::flip,
          "setting: '30' and '30 flip' keep the swap sign (HSX as before)");
    check(ps2::pace::parse_setting("off copy").every == 1, "setting: 'off copy' is off");
    check(!ps2::pace::parse_setting("30 copies").every && !ps2::pace::parse_setting("copy").every, "setting: '30 copies' and 'copy' alone are not settings");

    // The built-in list: Ghost Recon 2 (USA) by the copy sign (#141: 30 in gameplay on PCSX2), HSX by the swap as before.
    const ps2::pace::Listed *gr2 = ps2::pace::listed(ps2::pace::serial_of("cdrom0:\\SLUS_211.05;1"));
    check(gr2 && gr2->every == 2 && gr2->sign == ps2::pace::Sign::copy, "list: Ghost Recon 2 (USA, SLUS-21105) gets 30 by the copy sign");
    const ps2::pace::Listed *hsx = ps2::pace::listed("SLUS-20592");
    check(hsx && hsx->every == 2 && hsx->sign == ps2::pace::Sign::flip, "list: HSX (USA) keeps 30 by the swap sign");
    check(!ps2::pace::listed("SCUS-97481"), "list: God of War II (USA) is not listed");

    std::printf("%s\n", g_failed ? "FAILED" : "all passed");
    return g_failed ? 1 : 0;
}
