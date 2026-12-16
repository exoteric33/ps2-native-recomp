// A loaded image whose quick library is in the cache without its optimised one is made again on a later start:
// the player may close the game before the background build is in, and nothing else looks at loaded code again.
//
// No game and no disc. The made-up program and loaded code of tests/ee_live_upgrade.cpp (three functions at 0x00300000), in three runs of
// this program, one process each (the live translator is started once per process):
//   first  a miss makes the quick library; the run ends at once, before the background build is in. The cache must hold the image's marker.
//   later  the same cache, the image not in memory: the marker alone must bring the optimised library, and with the code put back in memory
//          it must serve all three functions.
//   old    the cache of "first" without its markers (as a runner before this change left it): once the image is in memory, its optimised
//          library must be made from memory.
// It needs a C++ compiler the live translator can find (clang++ on the PATH) and takes a few seconds.
//
//   ninja -C build/tests ps2eeliveimagetest && build/tests/ps2eeliveimagetest
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;

namespace {
constexpr std::uint32_t kBase = 0x00300000;        // the loaded code
constexpr std::uint32_t kA = kBase + 0x008, kB = kBase + 0x200, kC = kBase + 0x300;
constexpr std::uint32_t kPointer = 0x00200000;     // where memory holds the pointer to C
constexpr int kSkip = 77;

void put(std::vector<std::uint8_t> &out, std::size_t at, std::uint32_t v) {
    if (out.size() < at + 4) out.resize(at + 4);
    std::memcpy(out.data() + at, &v, 4);
}

// The smallest MIPS executable: one executable segment at 0x00100000 holding "jr ra; nop".
std::vector<std::uint8_t> tiny_program() {
    std::vector<std::uint8_t> e(0x200, 0);
    const std::uint8_t ident[] = {0x7F, 'E', 'L', 'F', 1, 1, 1};
    std::memcpy(e.data(), ident, sizeof ident);
    const auto h16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(e.data() + at, &v, 2); };
    h16(16, 2); h16(18, 8);                 // executable, MIPS
    put(e, 20, 1);                          // version
    put(e, 24, 0x00100000);                 // entry
    put(e, 28, 52);                         // program header at 52
    h16(40, 52); h16(42, 32); h16(44, 1);   // header size, program header size, one header
    put(e, 52 + 0, 1);                      // PT_LOAD
    put(e, 52 + 4, 0x100);                  // file offset
    put(e, 52 + 8, 0x00100000);             // virtual address
    put(e, 52 + 12, 0x00100000);
    put(e, 52 + 16, 8);                     // file size
    put(e, 52 + 20, 8);                     // memory size
    put(e, 52 + 24, 5);                     // read + execute
    put(e, 0x100, 0x03E00008);              // jr ra
    put(e, 0x104, 0);                       // nop
    return e;
}

// The game loads the code: Z (a return), A after it, B and C after junk words, and a pointer to C elsewhere in memory.
void load_code() {
    std::uint8_t *code = ps2::g_ram + kBase;
    const auto word = [&](std::uint32_t at, std::uint32_t v) { std::memcpy(code + (at - kBase), &v, 4); };
    word(kBase + 0x000, 0x03E00008); word(kBase + 0x004, 0);
    const auto function = [&](std::uint32_t at, std::uint32_t n) { word(at, 0x24020000u | n); word(at + 4, 0x03E00008); word(at + 8, 0); };
    function(kA, 1);
    word(kB - 4, 0x7C0F1234);
    function(kB, 2);
    word(kC - 4, 0x7C0F1234);
    function(kC, 3);
    std::memcpy(ps2::g_ram + kPointer, &kC, 4);
}

std::size_t count_files(const fs::path &cache, const char *extension) {
    std::error_code error;
    std::size_t n = 0;
    for (const auto &entry : fs::directory_iterator(cache, error)) n += entry.path().extension() == extension;
    return n;
}

using Clock = std::chrono::steady_clock;
double since(Clock::time_point began) { return std::chrono::duration<double>(Clock::now() - began).count(); }

int start(const fs::path &cache) {
    ps2::ee::live::start(tiny_program(), cache.string(), "");
    if (ps2::ee::live::active()) return 0;
    std::printf("ee live image: SKIP, no C++ compiler found for the live translator\n");
    return kSkip;
}

int first(const fs::path &cache) {
    if (const int r = start(cache)) return r;
    load_code();
    ps2::ee::live::translate_missing(kB);
    const int rb = ps2::serving_rank(kB);
    const std::size_t markers = count_files(cache, ".image");
    std::printf("  first: B served by rank %d (0 = quick), %zu image marker(s) in the cache; the run ends before the optimised build\n", rb, markers);
    std::fflush(stdout);
    std::_Exit(rb == 0 && markers == 1 ? 0 : 1);
}

int later(const fs::path &cache) {
    if (const int r = start(cache)) return r;
    if (count_files(cache, ".image") != 1) {
        std::printf("  later: FAIL, the cache has no image marker at the start\n");
        return 1;
    }
    const auto began = Clock::now();
    while (count_files(cache, ".image") && since(began) < 300) {   // the image is not in memory meanwhile
        ps2::ee::live::frame_tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const bool gone = count_files(cache, ".image") == 0;
    load_code();
    for (int i = 0; i < 4; ++i) ps2::ee::live::frame_tick();
    const int ra = ps2::serving_rank(kA), rb = ps2::serving_rank(kB), rc = ps2::serving_rank(kC);
    std::printf("  later: marker %s after %.1f s without the image in memory; then ranks A %d, B %d, C %d (1 = optimised)\n", gone ? "gone" : "still there", since(began), ra, rb, rc);
    std::fflush(stdout);
    std::_Exit(gone && ra == 1 && rb == 1 && rc == 1 ? 0 : 1);
}

int old(const fs::path &cache) {
    if (const int r = start(cache)) return r;
    load_code();
    const auto began = Clock::now();
    for (; since(began) < 300 && ps2::serving_rank(kB) != 1; std::this_thread::sleep_for(std::chrono::milliseconds(20))) ps2::ee::live::frame_tick();
    const int ra = ps2::serving_rank(kA), rb = ps2::serving_rank(kB), rc = ps2::serving_rank(kC);
    std::printf("  old: after %.1f s with the image in memory: ranks A %d, B %d, C %d (1 = optimised)\n", since(began), ra, rb, rc);
    std::fflush(stdout);
    std::_Exit(rb == 1 && rc == 1 ? 0 : 1);
}

int run(const std::string &self, const char *phase, const fs::path &cache) {
    std::string command = "\"" + self + "\" " + phase + " \"" + cache.string() + "\"";
#ifdef _WIN32
    command = "\"" + command + "\"";   // cmd /c drops the outer pair
#endif
    std::fflush(stdout);
    int r = std::system(command.c_str());
#ifndef _WIN32
    r = WIFEXITED(r) ? WEXITSTATUS(r) : 1;
#endif
    return r;
}
}

int main(int argc, char **argv) {
    if (argc == 3) {
        const std::string phase = argv[1];
        if (phase == "first") return first(argv[2]);
        if (phase == "later") return later(argv[2]);
        if (phase == "old") return old(argv[2]);
        return 2;
    }
    const fs::path cache = fs::temp_directory_path() / "ps2-ee-live-image-test", before = cache.string() + "-old";
    std::error_code error;
    fs::remove_all(cache, error);
    fs::remove_all(before, error);
    const std::string self = argv[0];

    int r = run(self, "first", cache);
    if (r == kSkip) return kSkip;
    int failed = r != 0;
    if (r) std::printf("  FAIL the first run did not leave a quick library with its image marker\n");
    // The cache as a runner without image markers leaves it
    fs::copy(cache, before, fs::copy_options::recursive, error);
    for (const char *extension : {".image", ".calls", ".mark"})
        for (bool again = true; again;) {
            again = false;
            for (const auto &entry : fs::directory_iterator(before, error))
                if (entry.path().extension() == extension) {
                    fs::remove(entry.path(), error);
                    again = true;
                    break;
                }
        }
    if ((r = run(self, "later", cache))) { std::printf("  FAIL the later start did not make the optimised library from the marker\n"); ++failed; }
    if ((r = run(self, "old", before))) { std::printf("  FAIL the start with an old cache did not make the optimised library from memory\n"); ++failed; }
    std::printf(failed ? "ee live image: %d checks FAILED\n" : "ee live image: PASS\n", failed);
    fs::remove_all(cache, error);
    fs::remove_all(before, error);
    return failed ? 1 : 0;
}
