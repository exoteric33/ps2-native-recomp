#define SDL_MAIN_HANDLED
#include <SDL.h>

#include "keymap.hpp"
#include "quickmenu.hpp"
#include "ps2/video.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool cond, const char *msg) {
    ++g_checks;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failed;
    }
}

void test_keymap_deinterlace_and_bilinear() {
    const auto def = keymap::defaults();
    check(def.deinterlace == 0, "default deinterlace is 0 (auto)");
    check(def.bilinear == -1, "default bilinear is -1 (auto: as the look says)");
    auto fresh = keymap::defaults();
    std::vector<std::string> fresh_problems;
    keymap::parse(keymap::default_file_text(), fresh, fresh_problems);
    check(fresh_problems.empty() && fresh.deinterlace == 0 && fresh.bilinear == -1, "a new keys.ini switches nothing on");

    const std::string base = "# keys.ini\n";
    for (int mode = 0; mode < 3; ++mode) {
        const std::string text = keymap::with_bilinear(keymap::with_deinterlace(base, mode), mode);
        auto cfg = keymap::defaults();
        std::vector<std::string> problems;
        keymap::parse(text, cfg, problems);
        check(problems.empty(), "round-trip produces no problems");
        check(cfg.deinterlace == mode, "deinterlace round-trips");
        check(cfg.bilinear == mode, "bilinear round-trips");
        cfg.bilinear = 1;
        keymap::parse(keymap::with_bilinear(text, -1), cfg, problems);
        check(problems.empty() && cfg.bilinear == -1, "bilinear goes back to auto");
    }

    auto bad = keymap::defaults();
    std::vector<std::string> problems;
    keymap::parse("deinterlace = bogus\nbilinear = bogus\n", bad, problems);
    check(problems.size() == 2, "invalid deinterlace and bilinear report problems");
    check(bad.deinterlace == 0, "invalid deinterlace keeps default");
    check(bad.bilinear == -1, "invalid bilinear keeps default");
}

void test_runtime_deinterlace_clamping() {
    ps2::set_deinterlace_mode(-1);
    check(ps2::deinterlace_mode() == 0, "deinterlace clamps -1 to 0");
    ps2::set_deinterlace_mode(0);
    check(ps2::deinterlace_mode() == 0, "deinterlace sets 0");
    ps2::set_deinterlace_mode(1);
    check(ps2::deinterlace_mode() == 1, "deinterlace sets 1");
    ps2::set_deinterlace_mode(2);
    check(ps2::deinterlace_mode() == 2, "deinterlace sets 2");
    ps2::set_deinterlace_mode(99);
    check(ps2::deinterlace_mode() == 2, "deinterlace clamps 99 to 2");
    ps2::set_deinterlace_mode(0);
}

// The three looks of PCSX2's renderer behind the six words of keys.ini.
void test_new_looks() {
    const auto look_in = [](const std::string &text) {
        auto c = keymap::defaults();
        std::vector<std::string> problems;
        keymap::parse(text, c, problems);
        check(problems.empty(), "the look line is read");
        return c.look;
    };
    const auto named = [&](const std::string &text) { return std::string(keymap::new_look_name(keymap::new_look(look_in(text)))); };
    check(named("") == "Soft", "no look line: PCSX2's own picture");
    check(named(keymap::default_file_text()) == "Soft", "a new keys.ini: PCSX2's own picture");
    check(named("look = sharp\n") == "Sharp" && named("look = crisp\n") == "Crisp" && named("look = crisp_edges\n") == "Crisp" && named("look = soft\n") == "Soft" &&
              named("look = soft_edges\n") == "Soft",
          "a chosen look gets the one of the same name");
    for (int before = 0; before < keymap::kLookCount; ++before) {
        for (int n = 0; n < keymap::kNewLookCount; ++n) {
            const int kept = keymap::look_for_new(n, before);
            check(keymap::new_look(kept) == n, "the look that is kept goes with the one chosen");
            check(look_in(keymap::with_look("# mine\n", kept)) == kept, "it is written with a word the older programs read");
        }
        check(keymap::look_for_new(keymap::new_look(before), before) == before, "round with F2 and back: the classic renderer's look is the one of before");
    }
    auto c = keymap::defaults();
    c.look = 4;
    check(keymap::card_text(c, true).find("now: Sharp (soft, crisp, sharp)") != std::string::npos, "the key card names PCSX2's looks");
    check(keymap::card_text(c).find("now: Sharp (sharp + smooth edges, ") != std::string::npos, "the key card names the classic looks");
}

void test_quickmenu_rows() {
    // Classic renderer: Deinterlace and Bilinear are visible and usable.
    quickmenu::Menu m;
    m.set_picture_entries(true);
    m.open();
    quickmenu::Values v;
    v.look = "Sharp + smooth edges";
    v.renderer = "classic";
    v.scale_now = v.scale_next = 1;
    v.sharp_now = v.sharp_next = 1;
    v.deinterlace = 2;
    v.bilinear = 1;

    bool saw_deinterlace = false;
    bool saw_bilinear = false;
    for (int i = 0; i < 20; ++i) {
        const auto c = m.side();
        if (c == quickmenu::Command::deinterlace) saw_deinterlace = true;
        if (c == quickmenu::Command::bilinear) saw_bilinear = true;
        m.move(1);
    }
    check(saw_deinterlace, "Classic renderer: Quick Menu exposes Command::deinterlace");
    check(saw_bilinear, "Classic renderer: Quick Menu exposes Command::bilinear");

    quickmenu::Picture pic_classic;
    m.draw(960, 720, v, pic_classic);
    check(pic_classic.width > 0 && pic_classic.height > 0, "Classic renderer: Quick Menu draws with deinterlace and bilinear rows");

    // The sharp looks do not use the filter: the row is there but passed over, and the highlight leaves it.
    m.open();
    while (m.side() != quickmenu::Command::bilinear) m.move(1);
    m.set_bilinear_entry(false);
    check(m.side() != quickmenu::Command::bilinear, "sharp look: the highlight leaves the bilinear row");
    bool saw_bilinear_sharp = false, saw_deinterlace_sharp = false;
    for (int i = 0; i < 20; ++i, m.move(1)) {
        saw_bilinear_sharp = saw_bilinear_sharp || m.side() == quickmenu::Command::bilinear;
        saw_deinterlace_sharp = saw_deinterlace_sharp || m.side() == quickmenu::Command::deinterlace;
    }
    check(!saw_bilinear_sharp && saw_deinterlace_sharp, "sharp look: bilinear is passed over, deinterlace is not");
    quickmenu::Picture pic_sharp;
    m.draw(960, 720, v, pic_sharp);
    check(pic_sharp.height == pic_classic.height && pic_sharp.width == pic_classic.width, "sharp look: the menu keeps its size");
    check(m.row_text(quickmenu::Command::bilinear, v) == "Bilinear filter: for Soft and Crisp looks", "sharp look: the dim bilinear row names itself and why");
    check(m.row_text(quickmenu::Command::overscan, v).rfind("Overscan crop:  <", 0) == 0, "sharp look: overscan crop is not dim");
    m.set_bilinear_entry(true);
    m.set_renderer_entry(false);
    check(m.row_text(quickmenu::Command::renderer, v) == "Renderer: only one in this program", "dim renderer row");
    quickmenu::Values old_cpu = v;
    old_cpu.renderer_why = "classic (the new one needs SSE4.1)";
    check(m.row_text(quickmenu::Command::renderer, old_cpu) == "Renderer: classic (the new one needs SSE4.1)", "dim renderer row, processor too old");

    // PCSX2's renderer: Deinterlace and Bilinear MUST be hidden / not visible.
    m.set_picture_entries(false);
    m.open();
    v.renderer = "new (PCSX2)";
    bool saw_deinterlace_hw = false;
    bool saw_bilinear_hw = false;
    for (int i = 0; i < 20; ++i) {
        const auto c = m.side();
        if (c == quickmenu::Command::deinterlace) saw_deinterlace_hw = true;
        if (c == quickmenu::Command::bilinear) saw_bilinear_hw = true;
        m.move(1);
    }
    check(!saw_deinterlace_hw, "PCSX2 renderer: Command::deinterlace is hidden");
    check(!saw_bilinear_hw, "PCSX2 renderer: Command::bilinear is hidden");
    v.look = keymap::new_look_name(2);
    v.overscan = 2;
    check(m.row_text(quickmenu::Command::look, v) == "Picture look:  < Sharp >", "PCSX2 renderer: the look row works");
    check(m.row_text(quickmenu::Command::overscan, v) == "Overscan crop:  < 5% >", "PCSX2 renderer: the overscan row works");
    check(m.row_text(quickmenu::Command::sharp_2d, v).empty(), "PCSX2 renderer: no text and menus line");
    m.open();
    bool saw_look = false, saw_overscan = false, saw_text = false;
    for (int i = 0; i < 20; ++i, m.move(1)) {
        const auto c = m.side();
        saw_look = saw_look || c == quickmenu::Command::look;
        saw_overscan = saw_overscan || c == quickmenu::Command::overscan;
        saw_text = saw_text || c == quickmenu::Command::sharp_2d;
    }
    check(saw_look && saw_overscan && !saw_text, "PCSX2 renderer: look and overscan can be chosen, text and menus is passed over");
    check(m.row_text(quickmenu::Command::bilinear, v).empty(), "PCSX2 renderer: no bilinear line");

    quickmenu::Picture pic_hw;
    m.draw(960, 720, v, pic_hw);
    check(pic_hw.width > 0 && pic_hw.height > 0, "PCSX2 renderer: Quick Menu draws without deinterlace/bilinear rows");
    check(pic_hw.height < pic_classic.height, "PCSX2 renderer: Quick Menu height is smaller with hidden rows");
}

}  // namespace

int main(int, char **) {
    test_keymap_deinterlace_and_bilinear();
    test_runtime_deinterlace_clamping();
    test_new_looks();
    test_quickmenu_rows();
    std::printf("video filter test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
