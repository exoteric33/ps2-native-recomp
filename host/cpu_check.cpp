// The first code ps2run runs: does this processor have what the rest of the program was compiled for? scripts/cxx.sh builds with
// -mavx2 when the PC that builds has AVX2, so a built game folder or a single-file game carried to an older PC used to stop at the
// first such instruction ("illegal instruction", wherever that happened to be). Now it says so in one sentence and ends.
//
// CMakeLists.txt compiles this file for the plain x86-64 every PC has, and its check runs before the constructors of every other
// file (constructor priority). It may only call C functions: an inline function of a C++ header can be the copy another file compiled
// with AVX2, since the linker keeps one of them.
#if defined(__x86_64__) && !defined(__EMSCRIPTEN__)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

#if defined(__AVX2__) || defined(__AVX__)
#error "cpu_check.cpp must be compiled without AVX (CMakeLists.txt)"
#endif

extern "C" const int ps2run_compiled_for_avx2, ps2run_compiled_for_fma;  // host/main.cpp, compiled like the rest of the program

namespace {

const char *missing() {
    __builtin_cpu_init();
    // PS2_TEST_NO_AVX2=1: as on a processor without it, to see the message (the check itself is the one below)
    const char *test = getenv("PS2_TEST_NO_AVX2");
    const bool without = test && strcmp(test, "1") == 0;
    if (ps2run_compiled_for_avx2 && (without || !__builtin_cpu_supports("avx2"))) return "AVX2";
    if (ps2run_compiled_for_fma && (without || !__builtin_cpu_supports("fma"))) return "FMA";
    return nullptr;
}

__attribute__((constructor(101))) void check_processor() {
    const char *what = missing();
    if (!what) return;
    char text[512];
    snprintf(text, sizeof text,
             "This game was built for processors with %s, and this PC's processor does not have it. It was most likely built on another PC. "
             "Build the game again on this PC, then it runs here too.",
             what);
#ifdef _WIN32
    char line[600];
    const int length = snprintf(line, sizeof line, "[cpu] %s\n", text);
    // Nothing is set up yet: the stream the parent passed, or the console it has
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if ((!err || err == INVALID_HANDLE_VALUE || GetFileType(err) == FILE_TYPE_UNKNOWN) && AttachConsole(ATTACH_PARENT_PROCESS))
        err = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD written = 0;
    if (err && err != INVALID_HANDLE_VALUE) WriteFile(err, line, static_cast<DWORD>(length), &written, nullptr);
    // A box where nobody reads that: a game window (the app, a shortcut) or a double-click on a single-file game (no arguments)
    const char *command = GetCommandLineA();
    const char *rest = *command == '"' ? strchr(command + 1, '"') : strchr(command, ' ');
    if (rest && *rest == '"') ++rest;
    while (rest && *rest == ' ') ++rest;
    if (!rest || !*rest || strstr(rest, "--window")) MessageBoxA(nullptr, text, "The game cannot start", MB_OK | MB_ICONERROR);
    ExitProcess(0xC000001Du);  // the code Windows gives the crash this replaces: the app explains both the same way
#else
    fprintf(stderr, "[cpu] %s\n", text);
    _exit(132);  // what a shell shows for that crash (SIGILL)
#endif
}

}

#endif
