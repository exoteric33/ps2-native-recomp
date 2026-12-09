// The home folder in logs and reports (runtime/include/ps2/hide_home.hpp), no game and no runtime needed:
// ninja ps2hidehometest && ./ps2hidehometest. Prints FAIL lines and ends with 1 when a case is wrong.
#include "ps2/hide_home.hpp"

#include <cstdio>
#include <string>

using ps2::os::HomeNames;

static int g_failed = 0;

static void check(const char *what, const std::string &got, const std::string &want) {
    if (got == want) return;
    ++g_failed;
    std::printf("FAIL %s\n  got:  %s\n  want: %s\n", what, got.c_str(), want.c_str());
}

// the text fed in pieces of `piece` bytes, as the log copy gets it from its pipe
static std::string streamed(const std::string &text, const HomeNames &h, std::size_t piece) {
    std::string held, out;
    char prev = 0;
    for (std::size_t at = 0; at <= text.size(); at += piece) {
        const bool last = at + piece > text.size();
        held += text.substr(at, piece);
        const ps2::os::Hidden r = ps2::os::hide_home(held.data(), held.size(), h, last, prev);
        out.append(held, 0, r.out);
        held.erase(0, r.used);
        if (last) break;
    }
    return out + held;
}

static void both(const char *what, const HomeNames &h, const std::string &text, const std::string &want) {
    check(what, ps2::os::hide_home(text, h), want);
    for (std::size_t piece : {1u, 2u, 3u, 7u, 16u}) check((std::string(what) + " (in pieces of " + std::to_string(piece) + ")").c_str(), streamed(text, h, piece), want);
}

int main() {
    HomeNames win;
    ps2::os::add_home(win, "C:\\Users\\al", true);
    ps2::os::add_home(win, "C:\\Users\\AL~1", true);
    ps2::os::add_home(win, "/c/Users/al", true);
    both("windows path", win, "[log] this log is also written to C:\\Users\\al\\Desktop\\x\\games\\gow2\\logs\\a.log\n",
         "[log] this log is also written to ~\\Desktop\\x\\games\\gow2\\logs\\a.log\n");
    both("forward slashes", win, "[vu-live] compiler C:/Users/al/Desktop/x/tools/portable/llvm/bin/clang++.exe\n",
         "[vu-live] compiler ~/Desktop/x/tools/portable/llvm/bin/clang++.exe\n");
    both("mixed slashes and case", win, "program: c:/users\\AL\\Desktop/x\\SCUS_974.81", "program: ~\\Desktop/x\\SCUS_974.81");
    both("the folder alone", win, "home is C:\\Users\\al.", "home is ~.");
    both("closing slash", win, "\"C:\\Users\\al\\\"", "\"~\\\"");
    both("short form", win, "C:\\Users\\AL~1\\AppData\\Local\\Temp\\x", "~\\AppData\\Local\\Temp\\x");
    both("git bash form", win, "cd /c/Users/al/Desktop && ls", "cd ~/Desktop && ls");
    both("two in a line", win, "--disc C:\\Users\\al\\a.iso --memcard C:\\Users\\al\\b.ps2", "--disc ~\\a.iso --memcard ~\\b.ps2");
    both("another user", win, "C:\\Users\\alice\\Desktop\\x", "C:\\Users\\alice\\Desktop\\x");
    both("another user, dotted", win, "C:\\Users\\al.bob\\x and C:\\Users\\al_2", "C:\\Users\\al.bob\\x and C:\\Users\\al_2");
    both("outside the home folder", win, "D:\\games\\C:\\Users\\al\\x E:\\Users\\al\\x", "D:\\games\\C:\\Users\\al\\x E:\\Users\\al\\x");
    both("only starts like it", win, "C:\\Users\\a and C:\\Users\\", "C:\\Users\\a and C:\\Users\\");
    both("nothing to do", win, "[gpu] adapter Intel(R) UHD Graphics\n", "[gpu] adapter Intel(R) UHD Graphics\n");
    both("non-ASCII after it", win, "C:\\Users\\al\xC3\xA9\\x", "C:\\Users\\al\xC3\xA9\\x");

    HomeNames prefix_of_other;  // C:\Users\al is a prefix of C:\Users\alice: only al's own paths change
    ps2::os::add_home(prefix_of_other, "C:\\Users\\alice", true);
    ps2::os::add_home(prefix_of_other, "C:\\Users\\al", true);
    both("al vs alice", prefix_of_other, "C:\\Users\\al\\x C:\\Users\\alice\\y C:\\Users\\alicex\\z", "~\\x ~\\y C:\\Users\\alicex\\z");

    HomeNames posix;
    ps2::os::add_home(posix, "/home/al/", false);
    both("linux", posix, "[log] this log is also written to /home/al/ps2/games/gow2/logs/a.log", "[log] this log is also written to ~/ps2/games/gow2/logs/a.log");
    both("linux: case counts", posix, "/HOME/AL/x /home/al", "/HOME/AL/x ~");
    both("linux: backslash is a name", posix, "/home/al\\x", "/home/al\\x");
    both("linux: inside another path", posix, "/mnt/old/home/al/x", "/mnt/old/home/al/x");
    both("linux: another user", posix, "/home/alice/x /home/al:/usr/bin", "/home/alice/x ~:/usr/bin");
    HomeNames mac;
    ps2::os::add_home(mac, "/Users/al", false);
    both("macos", mac, "card: /Users/al/Library/x.ps2 (and /Users/al)", "card: ~/Library/x.ps2 (and ~)");

    HomeNames none;  // too short to replace: never touched
    check("drive root refused", std::to_string(ps2::os::add_home(none, "C:\\", true)), "0");
    check("root refused", std::to_string(ps2::os::add_home(none, "/", false)), "0");
    check("short refused", std::to_string(ps2::os::add_home(none, "/a", false)), "0");
    both("no home folder", none, "C:\\Users\\al\\x /home/al", "C:\\Users\\al\\x /home/al");

    // the crash handler's in-place call: never longer, no allocation
    char crash[] = "[mc] the newest card is kept in C:\\Users\\al\\x\\gow2.crash.ps2\n";
    char prev = 0;
    const ps2::os::Hidden r = ps2::os::hide_home(crash, sizeof crash - 1, win, true, prev);
    check("in place", std::string(crash, r.out), "[mc] the newest card is kept in ~\\x\\gow2.crash.ps2\n");

    std::printf("%s\n", g_failed ? "hide_home: FAILED" : "hide_home: all cases pass");
    return g_failed ? 1 : 0;
}
