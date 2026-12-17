// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data and no graphics card: PCSX2's fixes for single games (runtime/src/gs/pcsx2/game_list.cpp).
//     ninja ps2pcsx2listtest; ps2pcsx2listtest                                     the checks
//     ps2pcsx2listtest <serial> [resolution [PS2_GS_FIXES [PS2_GS_BLEND]]]         what a game would get
#include "gs/pcsx2/game_list.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

using namespace ps2::gs::pcsx2;

namespace {

struct Row {
    const char *fixes, *serials;
};
const Row kRows[] = {
#include "gs_hw_fixes.inc"
};

int g_failed = 0;

void check(const char *what, bool ok, const std::string &more = "") {
    std::printf("%s %s%s\n", ok ? "ok  " : "BAD ", what, ok ? "" : (": " + more).c_str());
    g_failed += !ok;
}

bool has(const std::string &text, const char *part) { return text.find(part) != std::string::npos; }

using Options = Pcsx2Config::GSOptions;

Options with(const FixSettings &settings, float scale, std::string &log) {
    Options gs;
    gs.UpscaleMultiplier = scale;
    log = apply_fixes(gs, settings);
    return gs;
}

}  // namespace

int main(int argc, char **argv) {
    std::string log;
    if (argc > 1) {
        with({argv[1], true, argc > 4 ? std::atoi(argv[4]) : -1, argc > 3 ? argv[3] : ""}, argc > 2 ? static_cast<float>(std::atof(argv[2])) : 1.0f, log);
        std::fputs(log.c_str(), stdout);
        return 0;
    }

    // serials in our forms
    check("SCUS_974.81", list_serial("SCUS_974.81") == "SCUS-97481");
    check("SCUS-97481", list_serial("SCUS-97481") == "SCUS-97481");
    check("a boot path", list_serial("cdrom0:\\scus_974.81;1") == "SCUS-97481");
    const std::string entry(list_entry("SCUS-97481"));
    check("God of War II has an entry in every form", has(entry, "autoFlush=1") && list_entry("SCUS_974.81") == entry && list_entry("games/gow2/disc/SCUS_974.81") == entry, entry);
    check("no entry", list_entry("SCUS-00000").empty() && list_entry("").empty() && list_entry("SCUS-9748").empty() && list_entry("CUS-97481").empty());
    check("an alias (Gran Turismo 4)", has(std::string(list_entry("SCUS_973.28")), "GSC_PolyphonyDigitalGames") && has(std::string(list_entry("SCUS_973.28")), "halfPixelOffset=4"));

    const Options plain;
    Options gs = with({"SCUS_974.81"}, 4.0f, log);
    check("above 1x: all of God of War II's", gs.UserHacks_AutoFlush == GSHWAutoFlushLevel::SpritesOnly && gs.UserHacks_HalfPixelOffset == GSHalfPixelOffset::NativeWTexOffset &&
              gs.UserHacks_NativeScaling == GSNativeScaling::Normal && gs.UserHacks_AlignSpriteX, log);
    check("the log names them", has(log, "SCUS-97481") && has(log, "halfPixelOffset=5") && !has(log, "only above 1x"), log);
    gs = with({"SCUS_974.81"}, 1.0f, log);
    check("at 1x: only those that count there", gs.UserHacks_AutoFlush == GSHWAutoFlushLevel::SpritesOnly && gs.UserHacks_HalfPixelOffset == GSHalfPixelOffset::Off &&
              gs.UserHacks_NativeScaling == GSNativeScaling::Off && !gs.UserHacks_AlignSpriteX && has(log, "only above 1x: "), log);
    gs = with({"SCUS-00000"}, 4.0f, log);
    check("a game without an entry changes nothing", gs == plain || (gs.UpscaleMultiplier = 1.0f, gs == plain), log);
    check("and the log says so", has(log, "no fixes for SCUS-00000"), log);
    gs = with({""}, 4.0f, log);
    check("a serial nobody knows", has(log, "not known") && gs.UserHacks_AutoFlush == plain.UserHacks_AutoFlush, log);

    // the player's settings win
    gs = with({"SCUS_974.81", true, -1, "halfPixelOffset=2,autoFlush=0"}, 4.0f, log);
    check("PS2_GS_FIXES wins, the rest of the list stays", gs.UserHacks_HalfPixelOffset == GSHalfPixelOffset::Special && gs.UserHacks_AutoFlush == GSHWAutoFlushLevel::Disabled &&
              gs.UserHacks_NativeScaling == GSNativeScaling::Normal && has(log, "set by hand"), log);
    gs = with({"SCUS_974.81", false}, 4.0f, log);
    check("PS2_GS_LIST=0", gs.UserHacks_AutoFlush == plain.UserHacks_AutoFlush && !gs.UserHacks_AlignSpriteX && has(log, "PS2_GS_LIST=0"), log);
    gs = with({"", true, -1, "nonsense=1,autoFlush=9,halfPixelOffset=x"}, 4.0f, log);
    check("what is not known is named", has(log, "nonsense=1") && has(log, "autoFlush=9") && has(log, "halfPixelOffset=x") && gs.UserHacks_AutoFlush == plain.UserHacks_AutoFlush, log);

    // blending levels, deinterlacing and functions: one game for each from the list itself
    const auto first = [](const char *fix) {
        for (const Row &row : kRows)
            if (const char *at = std::strstr(row.fixes, fix); at && (at == row.fixes || at[-1] == ',')) return std::string(row.serials, std::strcspn(row.serials, " "));
        return std::string();
    };
    std::string game = first("minimumBlendingLevel=4");
    gs = with({game}, 1.0f, log);
    check("a minimum blending level raises it", gs.AccurateBlendingUnit == AccBlendLevel::Full, game + " " + log);
    gs = with({game, true, 1}, 1.0f, log);
    check("PS2_GS_BLEND wins over it", gs.AccurateBlendingUnit == AccBlendLevel::Basic, log);
    gs = with({first("maximumBlendingLevel=0")}, 1.0f, log);
    check("a maximum blending level lowers it", gs.AccurateBlendingUnit == AccBlendLevel::Minimum, log);
    game = first("recommendedBlendingLevel=4");
    gs = with({game}, 1.0f, log);
    check("a recommended one is only a hint", gs.AccurateBlendingUnit == plain.AccurateBlendingUnit && has(log, "recommends") && has(log, "PS2_GS_BLEND=4"), log);
    gs = with({game, true, 4}, 1.0f, log);
    check("and no hint once it is set", gs.AccurateBlendingUnit == AccBlendLevel::Full && !has(log, "recommends"), log);
    game = first("deinterlace=9");
    gs = with({game, true, -1, "deinterlace=1"}, 1.0f, log);
    check("deinterlacing by hand", gs.InterlaceMode == GSInterlaceMode::Off, log);
    gs = with({game}, 1.0f, log);
    check("deinterlacing from the list", gs.InterlaceMode == GSInterlaceMode::AdaptiveBFF, log);
    game = first("getSkipCount=GSC_MetalGearSolid3");
    gs = with({game}, 1.0f, log);
    check("a function by name", gs.GetSkipCountFunctionId >= 0, log);
    gs = with({game, true, -1, "getSkipCount=0"}, 1.0f, log);
    check("and out again by hand", gs.GetSkipCountFunctionId == -1, log);

    // the renderer here knows every fix and every function of the list
    int rows = 0;
    std::string missing;
    for (const Row &row : kRows) {
        const std::string serial(row.serials, std::strcspn(row.serials, " "));
        for (const float scale : {1.0f, 3.0f}) with({serial}, scale, log);
        if (list_entry(serial) != row.fixes || has(log, "not possible")) missing += serial + " ";
        rows++;
    }
    check("every entry of the list can be applied", missing.empty() && rows > 400, missing);
    std::printf(g_failed ? "%d BAD\n" : "all right\n", g_failed);
    return g_failed != 0;
}
