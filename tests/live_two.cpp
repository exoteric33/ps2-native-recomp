// Two copies of one game build in the same cache folder. The one that starts second clears away what earlier runs left unfinished, and
// must leave alone what the first one is building right now. Until 2026-12-26 it deleted that too: "cannot start <compiler>", and the
// first copy went without the code (seen with Tekken 5, three copies side by side).
// No game, no disc and no compiler needed.
//
//   clang++ -std=c++20 -O1 -Iruntime/include -Iruntime/src tests/live_two.cpp runtime/src/live_build.cpp -o live_two_test [-ldl]
//   ./live_two_test        (it starts itself a second time as "the other copy")
#include "live_build.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace lb = ps2::live;

static int failed = 0;
static void check(bool ok, const char *what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], "wait") == 0) {   // the other copy: runs until it is ended
        std::this_thread::sleep_for(std::chrono::seconds(60));
        return 0;
    }
    std::error_code error;
    const fs::path cache = fs::temp_directory_path(error) / "ps2-live-two-test";
    fs::remove_all(cache, error);
    fs::create_directories(cache, error);
    if (error) {
        std::fprintf(stderr, "cannot make %s\n", cache.string().c_str());
        return 2;
    }

    // The other copy, and the folder it builds in
#ifdef _WIN32
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, sizeof self);
    std::string line = "\"" + std::string(self) + "\" wait";
    STARTUPINFOA si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return 2;
    const std::string other = std::to_string(pi.dwProcessId);
#else
    const pid_t child = fork();
    if (child == 0) {
        execl(argv[0], argv[0], "wait", static_cast<char *>(nullptr));
        _exit(127);
    }
    const std::string other = std::to_string(child);
#endif
    const std::string mine = lb::work_name("0123456789a");
    check(mine.rfind("work-", 0) == 0 && mine.size() > 17 && mine.compare(mine.size() - 12, 12, "-0123456789a") == 0, "a folder is named work-<process>-<id>");
    check(mine != "work-" + other + "-0123456789a", "each copy has its own names");

    const fs::path building = cache / ("work-" + other + "-0123456789a");
    fs::create_directories(building / "src", error);
    std::ofstream(building / "src" / "part.cpp") << "int x;\n";
    check(!lb::left_over(building), "a folder of a copy that runs stays");
    fs::last_write_time(building, fs::file_time_type::clock::now() - std::chrono::hours(23), error);
    check(!error && !lb::left_over(building), "... also after 23 hours");
    fs::last_write_time(building, fs::file_time_type::clock::now() - std::chrono::hours(25), error);
    check(!error && lb::left_over(building), "... but not after a day without a change (another program may have the number by then)");
    fs::last_write_time(building, fs::file_time_type::clock::now(), error);
    check(!error && !lb::left_over(building), "... and it stays once something is written again");

    check(lb::left_over(cache / mine), "a folder with this process' own number is from before it started again in place");
    for (const char *old : {"work-19b5a0c1d2e", "work-19b5a0c1d2ebwq", "work-12345678901", "work-1a2b3c4d-0011223344556677", "work-12345678-0011223344556677", "work-", "work-0-1", "work-99999999999999999999-1"})
        check(lb::left_over(cache / old), (std::string("the name of an older version goes: ") + old).c_str());
    for (const char *no : {"include", "networking", "1a2b3c4d-19b5a0c1d2e.dll"}) check(!lb::left_over(cache / no), (std::string("not a work folder: ") + no).c_str());

    // The other copy ends
#ifdef _WIN32
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    check(lb::left_over(building), "its folder goes when it has ended, even while somebody still holds a handle to it");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
#else
    kill(child, SIGKILL);
    waitpid(child, nullptr, 0);
#endif
    check(lb::left_over(building), "its folder goes when it has ended");

    // A build that loses its folder says why it cannot go on
    std::string said;
    lb::Job job;
    job.work = cache / "gone";
    job.sources = {job.work / "src" / "part.cpp"};
    job.compiler = "clang++";
    job.library = job.work / "library";
    job.say = [&](const std::string &text) { said = text; };
    lb::Timing timing;
    const bool built = lb::compile_and_link(job, timing);
    std::printf("     a build without its folder says: %s\n", said.c_str());
    check(!built && said.rfind("cannot start clang++ (", 0) == 0 && said.size() > 26 && said.back() == ')' && said.find("error 0)") == std::string::npos, "the message gives the reason");

    fs::remove_all(cache, error);
    std::printf(failed ? "FAIL: %d\n" : "live two: PASS\n", failed);
    return failed ? 1 : 0;
}
