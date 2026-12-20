// The exit work of ps2::os::at_exit (runtime/include/ps2/os.hpp): once end_before_driver_teardown() is called, the
// process ends right after the work registered before and after it, with the status given to exit(), and an exit handler registered in
// between (where the graphics driver's teardown sits) does not run. Without that call everything runs as std::atexit runs it.
//   clang++ -std=c++20 -Iruntime/include tests/exit_order.cpp -o exit_order && ./exit_order
// It runs itself twice as a child ("child end" and "child plain") and checks what each printed and its exit status. No game needed.
#include "ps2/os.hpp"

#include <cstdio>
#include <cstring>
#include <string>

#if defined(__linux__) && defined(__GLIBC__)
#include <sys/wait.h>

static void say_early() { std::printf("early "); }
static void say_driver() { std::printf("driver "); }
static void say_late() { std::printf("late "); }

static void say_second() { std::printf("second-driver "); }
static void say_last() { std::printf("last "); }

static int child(bool end, bool twice) {
    ps2::os::at_exit(say_early);   // the host's card flush, the live builds: registered before the driver is loaded
    std::atexit(say_driver);       // stands for the driver's teardown, registered when its libraries load
    if (end) ps2::os::end_before_driver_teardown();
    ps2::os::at_exit(say_late);    // the runtime's work registered during the run
    if (twice) {  // a second renderer with a driver of its own
        std::atexit(say_second);
        ps2::os::end_before_driver_teardown();
        ps2::os::at_exit(say_last);
    }
    std::printf("main ");          // left in stdout's buffer: the end handler must flush it
    return 7;
}

static bool check(const std::string &self, const char *mode, const char *want) {
    const std::string command = self + " child " + mode;
    std::FILE *p = popen(command.c_str(), "r");
    if (!p) return false;
    char text[256] = {};
    const std::size_t got = std::fread(text, 1, sizeof text - 1, p);
    text[got] = 0;
    const int status = pclose(p);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    const bool ok = std::strcmp(text, want) == 0 && code == 7;
    std::printf("%s %-5s: \"%s\" exit %d (want \"%s\" exit 7)\n", ok ? "PASS" : "FAIL", mode, text, code, want);
    return ok;
}

int main(int argc, char **argv) {
    if (argc == 3 && std::strcmp(argv[1], "child") == 0) return child(std::strcmp(argv[2], "plain") != 0, std::strcmp(argv[2], "twice") == 0);
    bool ok = check(argv[0], "end", "main late early ");
    ok = check(argv[0], "twice", "main last late early ") && ok;
    ok = check(argv[0], "plain", "main late driver early ") && ok;
    return ok ? 0 : 1;
}
#else
int main() {
    std::printf("SKIP: the end before the driver's teardown is for Linux with glibc only\n");
    return 0;
}
#endif
