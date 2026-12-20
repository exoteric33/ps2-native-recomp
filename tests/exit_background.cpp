// The end of a run while a thread works in the background (ps2::os::at_run_end and end_of_run, runtime/include/ps2/os.hpp):
// the live translation's thread used objects that exit() had destroyed. Here such a thread walks over a global object until it is told to stop. main must stop it and wait for it before the object goes; one that does not stop in time must not
// see the object go either: the process then ends after its exit work, without the destructors, with the status of the run.
//   clang++ -std=c++20 -Iruntime/include tests/exit_background.cpp -o exit_background && ./exit_background     (or the target ps2exitbackgroundtest)
// It runs itself as a child ("child <case>") and checks what each child printed and its exit status. No game and no disc needed.
#include "ps2/os.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#ifndef _WIN32
#include <sys/wait.h>
#endif

static std::atomic<bool> g_stop{false}, g_working{false}, g_gone{false};

// Stands for the globals the translator uses.
struct Tables {
    ~Tables() {
        std::printf("%s ", g_working.load() ? "DESTROYED-IN-USE" : "destroyed");
        std::fflush(stdout);
        g_gone = true;
        // time for a thread that still works to see it
        if (g_working.load()) std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
} g_tables;

static void start_worker(int stop_takes_ms) {
    g_working = true;
    std::thread([stop_takes_ms] {
        while (!g_stop.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        for (int ms = 0; ms < stop_takes_ms; ++ms) {  // the part that cannot be broken off
            if (g_gone.load()) {
                std::printf("CRASH ");
                std::fflush(stdout);
                std::_Exit(99);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::printf("idle ");
        g_working = false;
    }).detach();
}

static int child(const std::string &mode) {
    ps2::os::at_exit([] { std::printf("work "); });
    if (mode != "none") {
        start_worker(mode == "stuck" ? 5000 : 100);
        ps2::os::at_run_end([] {
            g_stop = true;
            return !g_working.load();
        });
    }
    if (mode == "driver") {  // together with the end before the graphics driver's teardown (Linux)
        ps2::os::end_before_driver_teardown();
        ps2::os::at_exit([] { std::printf("late "); });
    }
    std::printf("main ");
    if (mode == "old") {  // what the program did before: straight into exit()
        g_stop = true;
        return 7;
    }
    return ps2::os::end_of_run(7, mode == "stuck" ? 300 : 3000);
}

static bool check(const std::string &self, const char *mode, const std::string &want) {
#ifdef _WIN32
    std::FILE *p = _popen(("\"\"" + self + "\" child " + mode + "\"").c_str(), "r");
#else
    std::FILE *p = popen(("\"" + self + "\" child " + mode).c_str(), "r");
#endif
    if (!p) return false;
    char text[256] = {};
    const std::size_t got = std::fread(text, 1, sizeof text - 1, p);
    text[got] = 0;
#ifdef _WIN32
    const int code = _pclose(p);
#else
    const int status = pclose(p), code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
    // "old" shows that the test sees the fault: the object goes while the thread works
    const bool old = std::strcmp(mode, "old") == 0;
    const bool ok = old ? std::strstr(text, "DESTROYED-IN-USE") != nullptr : want == text && code == 7;
    std::printf("%s %-6s: \"%s\" exit %d (want \"%s\"%s)\n", ok ? "PASS" : "FAIL", mode, text, code, want.c_str(), old ? "" : " exit 7");
    return ok;
}

int main(int argc, char **argv) {
    if (argc == 3 && std::strcmp(argv[1], "child") == 0) return child(argv[2]);
    bool ok = check(argv[0], "none", "main work destroyed ");
    ok = check(argv[0], "stops", "main idle work destroyed ") && ok;
    ok = check(argv[0], "stuck", "main work ") && ok;
#if defined(__linux__) && defined(__GLIBC__)
    ok = check(argv[0], "driver", "main idle late work ") && ok;
#endif
    ok = check(argv[0], "old", "main ... DESTROYED-IN-USE ...") && ok;
    std::fflush(stdout);
    std::_Exit(ok ? 0 : 1);  // this process's own g_tables has nothing to say
}
