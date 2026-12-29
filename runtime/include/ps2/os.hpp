#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <io.h>
#elif !defined(__EMSCRIPTEN__)
#include <fcntl.h>
#include <unistd.h>
#endif

// Paths and environment values are UTF-8 inside the runner. Windows reads a char* path in the ANSI code page, so a name with
// characters outside it (a Chinese folder name, say) breaks there; every file the runner opens for the user goes through these.
namespace ps2::os {

inline std::filesystem::path path(const std::string &text) {
    try {
        return std::filesystem::path(std::u8string(text.begin(), text.end()));
    } catch (const std::exception &) {
        return std::filesystem::path(text);  // not valid UTF-8: take it as the system's own encoding
    }
}

inline std::string utf8(const std::filesystem::path &p) {
    const std::u8string text = p.u8string();
    return std::string(text.begin(), text.end());
}

// The programs this one starts (the compilers, curl) do not get the file: on Windows a file cannot be renamed or replaced while one of
// them still has it.
inline std::FILE *open(const std::string &text, const char *mode) {
#ifdef _WIN32
    return _wfopen(path(text).c_str(), (std::wstring(mode, mode + std::strlen(mode)) + L'N').c_str());  // N: not inherited
#else
    std::FILE *f = std::fopen(text.c_str(), mode);
#ifndef __EMSCRIPTEN__
    if (f) fcntl(fileno(f), F_SETFD, FD_CLOEXEC);  // not the mode letter "e", which not every C library knows
#endif
    return f;
#endif
}

inline std::string env(const char *name) {
#ifdef _WIN32
    const wchar_t *value = _wgetenv(std::wstring(name, name + std::strlen(name)).c_str());
    return value ? utf8(value) : std::string();
#else
    const char *value = std::getenv(name);
    return value ? value : std::string();
#endif
}

// Work for the end of the process. The runtime and the host register theirs here instead of with std::atexit; it runs
// when the process ends, the last registered first, as std::atexit's does (it is registered there too).
// end_before_driver_teardown() is called once the graphics driver is loaded and has made its programs. From then on (Linux) the
// process ends right after the exit work registered before and after it, and the graphics driver's own teardown (the static destructors
// of the libraries it loaded and its exit handler) does not run: the system frees what the driver holds. NVIDIA's Linux driver
// recompiles shaders on threads of its own while the game runs; when the process ended during such a compile, the teardown took the
// compiler down under that thread: a crash in libnvidia-gpucomp, or a hang with that thread at 100 %.
namespace exit_detail {
struct Work {
    std::mutex lock;
    std::vector<void (*)()> early;  // registered before end_before_driver_teardown: run by its handler, the last first
    std::vector<void (*)()> late;   // registered after it: only end_of_run needs them by name
    std::vector<bool (*)()> background;
    bool ending = false;
};
inline Work &work() {
    static Work *w = new Work;  // never destroyed: exit handlers use it until the process is gone
    return *w;
}
// Runs the functions of one list, the last registered first; one that registers another is fine.
inline void run_all(std::vector<void (*)()> &list) {
    for (;;) {
        void (*fn)() = nullptr;
        {
            std::lock_guard<std::mutex> hold(work().lock);
            if (list.empty()) return;
            fn = list.back();
            list.pop_back();
        }
        fn();
    }
}
}

inline void at_exit(void (*fn)()) {
    std::atexit(fn);
    exit_detail::Work &w = exit_detail::work();
    std::lock_guard<std::mutex> hold(w.lock);
    (w.ending ? w.late : w.early).push_back(fn);  // a late one is run by std::atexit, before the handler below
}

// Threads that work in the background with objects that exit() destroys: the live translations. at_run_end registers a function that
// tells such a thread to stop and returns true once it is idle (it is called again and again until then, so it must not wait itself).
// main returns through end_of_run(status), before any exit handler or destructor runs: it asks all of them to stop and waits until they
// are idle, `limit_ms` at most. A thread that is still busy then (a long translation cannot be broken off) would go on while exit()
// destroys what it uses, which crashed the program; so the process ends here instead: the exit work runs, the
// destructors do not.
inline void at_run_end(bool (*stop)()) {
    exit_detail::Work &w = exit_detail::work();
    std::lock_guard<std::mutex> hold(w.lock);
    w.background.push_back(stop);
}

inline int end_of_run(int status, int limit_ms = 3000) {
    exit_detail::Work &w = exit_detail::work();
    std::vector<bool (*)()> background;
    {
        std::lock_guard<std::mutex> hold(w.lock);
        background = w.background;
    }
    const auto began = std::chrono::steady_clock::now();
    for (;;) {
        bool idle = true;
        for (bool (*stop)() : background) idle = stop() && idle;  // every one is asked in every round
        if (idle) return status;
        if (std::chrono::steady_clock::now() - began >= std::chrono::milliseconds(limit_ms)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    exit_detail::run_all(w.late);
    exit_detail::run_all(w.early);
    std::fflush(nullptr);
    std::_Exit(status);
}

inline void end_before_driver_teardown() {
#if defined(__linux__) && defined(__GLIBC__)
    exit_detail::Work &w = exit_detail::work();
    {
        std::lock_guard<std::mutex> hold(w.lock);
        // a second renderer loads another driver: its teardown is skipped too, and this call's handler runs all work registered so far
        w.early.insert(w.early.end(), w.late.begin(), w.late.end());
        w.late.clear();
        w.ending = true;
    }
    // on_exit (glibc) hands the handler the status given to exit(); std::atexit's run every handler registered after this one first
    on_exit([](int status, void *) {
        exit_detail::run_all(exit_detail::work().early);
        std::fflush(nullptr);
        _exit(status);
    }, nullptr);
#endif
}

// Sets an environment value for this process and the code it runs later; the value is UTF-8. env() reads back exactly what
// was set, also for names with characters outside the ANSI code page. Returns false when the system refused.
inline bool set_env(const char *name, const std::string &value) {
#ifdef _WIN32
    return _wputenv_s(std::wstring(name, name + std::strlen(name)).c_str(), path(value).c_str()) == 0;
#else
    return setenv(name, value.c_str(), 1) == 0;
#endif
}

// Moves the file `from` over `to` (UTF-8 paths) in one step, and returns only once the new name is on the disk: on Windows
// MoveFileExW with MOVEFILE_REPLACE_EXISTING and MOVEFILE_WRITE_THROUGH, elsewhere rename() and then a sync of the folder. Without
// that last part a power cut a moment after the move can bring back the old file, or on some file systems a file of zeros.
// On Windows another program (a virus scanner, a backup, the search index) can hold a fresh file for a moment; the move is then tried
// again for up to half a second. Returns false (and why, if asked) when the move did not happen. Defined in runtime/src/os.cpp.
bool move_replacing(const std::string &from, const std::string &to, std::string *why = nullptr);

// Holds a lock file for as long as this object lives (in practice: the whole run), so that two runs of the program never use the
// same memory card at the same time; each would write its own card over the other's saves. On Windows the file is opened with no
// sharing and is deleted when it is closed, which the system also does when the program crashes or is killed; elsewhere it is an
// flock(), which ends with the process too, and the empty file stays.
class FileLock {
public:
    FileLock() = default;
    FileLock(const FileLock &) = delete;
    FileLock &operator=(const FileLock &) = delete;
    ~FileLock() { release(); }
    // false when another run holds it (or the file cannot be made: then `why` says so and `busy` is false)
    bool take(const std::string &file, bool &busy, std::string &why);
    void release();
    bool held() const { return handle_ != -1; }

private:
    std::intptr_t handle_ = -1;
};

// Replaces the file `target` (a UTF-8 path) with `size` bytes from `data` so that the file is always whole, the old one or the
// new one: the bytes go to "<target>.tmp" in the same folder, are forced to the disk, and the finished file then takes the old
// one's place in one step (move_replacing above). A crash, a kill, a power cut or a full disk in the middle leaves the old file
// as it was, plus a stray .tmp file that the next write overwrites.
// Returns false (and why, if asked) when the file was not replaced; the old file is then untouched. The temporary file is deleted then,
// unless the caller gives `kept`: a finished one that only could not take the old one's place stays, and `kept` says so.
// PS2_TEST_CUT_BEFORE_RENAME=1 ends the program right before the rename, as a crash there would (tests/save_files.cpp).
inline bool replace_file(const std::string &target, const void *data, std::size_t size, std::string *why = nullptr, bool *kept = nullptr) {
    const std::string temp = target + ".tmp";
    if (kept) *kept = false;
    std::FILE *f = open(temp, "wb");
    if (!f) {
        if (why) *why = "cannot create " + temp;
        return false;
    }
    bool ok = size == 0 || std::fwrite(data, 1, size, f) == size;
    ok = std::fflush(f) == 0 && ok;
#ifdef _WIN32
    ok = _commit(_fileno(f)) == 0 && ok;
#elif !defined(__EMSCRIPTEN__)
    ok = fsync(fileno(f)) == 0 && ok;
#endif
    ok = std::fclose(f) == 0 && ok;
    std::error_code error;
    if (!ok) {
        if (why) *why = "cannot write " + temp + " (is the disk full?)";
        std::filesystem::remove(path(temp), error);
        return false;
    }
    static const bool cut = !env("PS2_TEST_CUT_BEFORE_RENAME").empty();
    if (cut) std::_Exit(3);
    // Twice, so about a second in all when another program holds one of the two files (a virus scanner on a 45 MB save state takes a while).
    std::string failed;
    if (move_replacing(temp, target, &failed) || move_replacing(temp, target, &failed)) return true;
    if (why) *why = "cannot replace " + target + ": " + failed;
    if (kept) *kept = true;
    else std::filesystem::remove(path(temp), error);
    return false;
}

}
