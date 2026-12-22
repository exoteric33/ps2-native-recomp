// Part of ps2-native-recomp, GPL-3.0-or-later.
// No graphics card, no game data: what PCSX2's failed checks say and do when the graphics device is lost.
//     ninja ps2pcsx2losslogtest; ps2pcsx2losslogtest
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "ps2_loss.h"

#include "common/Assertions.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int g_failed = 0, g_told = 0;
std::string g_why;

void check(const char *what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "BAD ", what);
    g_failed += !ok;
}

std::string log_of(const char *path) {
    std::fflush(stderr);
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

}

int main(int argc, char **argv) {
    using namespace ps2::gs::pcsx2;
    if (argc > 1 && !std::strcmp(argv[1], "end")) {
        pxFailRel("a check with nobody to help");
        return 0;  // it must not come here
    }
    const char *const path = "pcsx2-loss-test.log";
    if (!std::freopen(path, "w", stderr)) return 2;

    check("nobody listens: PCSX2 goes its own way", !ps2_gs_lost("first"));
    set_loss_calls([](const char *why) { g_told++, g_why = why; }, nullptr);
    check("told", ps2_gs_lost("a refused list") && g_told == 1 && g_why == "a refused list");
    check("told once", ps2_gs_lost("again") && g_told == 1);
    pxFailRel("Host GPU lost too many times, a test says");
    std::string log = log_of(path);
    check("a failed check goes on while the change is on its way", true);
    check("and is in the log with its place", log.find("pcsx2_loss_log.cpp:") != std::string::npos && log.find("lost too many times, a test says") != std::string::npos);
    check("not beyond help yet", !dead());
    ps2_gs_dead();
    check("beyond help", dead());
    next_loss_run();
    check("opened again: all forgotten", !dead() && ps2_gs_lost("next") && g_told == 2);
    refuse_loss("the classic renderer did not start");
    check("refused: PCSX2 goes its own way", !ps2_gs_lost("later") && g_told == 2);
    next_loss_run();
    ps2_gs_lost("a removed device");
    ps2_gs_dead(true);
    check("a removed device is beyond help at once", dead());
    refuse_loss("the classic renderer did not start");
    check("refused: PCSX2 may open a new one", !dead() && !ps2_gs_lost("later"));
    for (int i = 0; i < 20; i++) ps2_gs_copy_cut("copy", 0, 0, 128, 64, 64, 64, 0, 0, 64, 64);
    log = log_of(path);
    int lines = 0;
    for (std::size_t at = 0; (at = log.find("reaches past an edge", at)) != std::string::npos; at++) lines++;
    check("copies past an edge are told a few times only", lines == 8);
#ifndef _WIN32  // Windows shows PCSX2's dialog there
    const std::string command = std::string("'") + argv[0] + "' end 2> " + path;
    check("without a lost device a failed check ends the program", std::system(command.c_str()) != 0);
    check("with its text in the log", log_of(path).find("a check with nobody to help") != std::string::npos);
#endif
    std::remove(path);
    std::printf(g_failed ? "%d BAD\n" : "all right\n", g_failed);
    return g_failed != 0;
}
