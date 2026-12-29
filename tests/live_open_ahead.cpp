// open_ahead() (runtime/src/live_build.hpp) opens the libraries earlier runs left with several threads before they are loaded one after the
// other. It must leave nothing open (a library of another version is deleted right after), take broken, empty and missing files, and the
// libraries must load afterwards. No game needed: ninja ps2liveopenaheadtest.
#include "live_build.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace lb = ps2::live;

namespace {
int g_failed = 0;
void check(bool ok, const std::string &what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failed;
}
void write(const fs::path &p, const std::string &text) { std::ofstream(p, std::ios::binary) << text; }
}

int main() {
    std::error_code error;
    const fs::path dir = fs::current_path() / "open-ahead";
    fs::remove_all(dir, error);
    fs::create_directories(dir);
    lb::open_ahead({});
    lb::open_ahead({dir / "alone-and-missing"});

    std::vector<fs::path> files, real;
#ifdef _WIN32
    const char *root = std::getenv("SystemRoot");
    const fs::path library = fs::path(root ? root : "C:\\Windows") / "System32" / "version.dll";
    for (int i = 0; i < 40; ++i) {
        real.push_back(dir / ("real" + std::to_string(i) + ".dll"));
        fs::copy_file(library, real.back(), error);
        if (i == 0) check(!error, "a system library to copy: " + library.string());
    }
#endif
    files = real;
    for (int i = 0; i < 20; ++i) {
        files.push_back(dir / ("broken" + std::to_string(i)));
        write(files.back(), "this is no program file");
        files.push_back(dir / ("empty" + std::to_string(i)));
        write(files.back(), "");
        files.push_back(dir / ("missing" + std::to_string(i)));
    }
    lb::open_ahead(files);
    lb::open_ahead(files);   // the same ones again

    if (!real.empty()) {
        check(lb::open_library(real.front()) != nullptr, "a library loads afterwards");
        real.erase(real.begin());   // that one stays loaded, Windows does not delete it
    }
    int kept = 0, gone = 0;
    for (const fs::path &p : files) {
        if (!fs::exists(p, error)) continue;
        if (fs::remove(p, error)) ++gone;
        else ++kept;
    }
    check(kept == (real.empty() ? 0 : 1), std::to_string(gone) + " files deleted right after, " + std::to_string(kept) + " still in use");
    std::printf("live open ahead: %s\n", g_failed ? "FAILED" : "PASS");
    std::fflush(stdout);
    std::_Exit(g_failed != 0);
}
