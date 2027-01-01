#include "crash.hpp"
#include "ps2/crash.hpp"
#include "ps2/disc.hpp"
#include "ps2/disc_bundle.hpp"
#include "ps2/hide_home.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/iop_live.hpp"
#include "ps2/vu_live.hpp"
#include "switch_file.hpp"
#ifdef PS2_GS_PCSX2
#include "../runtime/src/gs/backend.hpp"
#include "../runtime/src/gs/pcsx2/pcsx2_gs.hpp"
#endif
#include "../runtime/src/iop/sio2.hpp"  // the host's memory card for player 2
#include "netplay.hpp"
#include "netplay_args.hpp"
#include "lobby.hpp"
#ifdef PS2_NETPLAY
#include "lobby_list.hpp"
#endif

#include "big_stack_thread.hpp"
#ifdef PS2_WINDOW
#include "window.hpp"
#endif
#ifdef PS2_PROFILE
#include "profile.hpp"
#endif

#include <functional>
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <string>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <process.h>
#endif
#include <atomic>
#include <chrono>
#include <thread>
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#ifdef PS2_WINDOW
#include <deque>
#include <mutex>
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <timeapi.h>
#include <shellapi.h>
#else
#include <unistd.h>
#ifdef __GLIBC__
#include <execinfo.h>
#endif
#ifdef PS2_WINDOW
#include <fcntl.h>
#endif
#endif

#ifndef _WIN32
extern char **environ;  // the process's environment, read once for the log head (log_start_lines)
#endif

void register_generated_code();
void register_generated_vu();

namespace {

// The game folder port.sh made (games/<name>): --game-dir when given, else the first of the program's folder, its parent and the
// disc image's folder that holds vu1/ or entries.txt. Empty when none does. The log starts before the arguments are read in full
// and needs the answer too, so this is one function used in both places.
std::filesystem::path find_game_dir(const std::string &program_location, const std::string &disc_path, const std::string &explicit_dir) {
    std::error_code error;
    if (!explicit_dir.empty()) return std::filesystem::absolute(ps2::os::path(explicit_dir), error);
    const std::filesystem::path program_file = std::filesystem::absolute(ps2::os::path(program_location), error);
    std::vector<std::filesystem::path> places{program_file.parent_path(), program_file.parent_path().parent_path()};
    if (!disc_path.empty()) {
        const std::filesystem::path disc = std::filesystem::absolute(ps2::os::path(disc_path), error);
        if (!error) places.push_back(disc.parent_path());
    }
    for (const auto &place : places)
        if (std::filesystem::is_directory(place / "vu1", error) || std::filesystem::is_regular_file(place / "entries.txt", error)) return place;
    return {};
}

// --language: a two-letter code or the console's own number (1 to 7); 0 for anything else
unsigned language_number(const std::string &text) {
    static const char *const kCodes[] = {"ja", "en", "fr", "es", "de", "it", "nl", "pt"};
    for (unsigned n = 1; n < 8; ++n)
        if (text == kCodes[n]) return n;
    const unsigned n = static_cast<unsigned>(std::strtoul(text.c_str(), nullptr, 10));
    return n >= 1 && n <= 7 ? n : 0;
}

// The disc's serial from the name of its boot program (SCES_536.88 -> SCES-53688), or "" when the name is not one.
std::string disc_serial(const std::string &path) {
    std::string name = path.substr(path.find_last_of("/\\:") + 1);
    name = name.substr(0, name.find(';'));
    if (name.size() != 11 || name[4] != '_' || name[8] != '.') return {};
    for (int i : {0, 1, 2, 3})
        if (name[i] < 'A' || name[i] > 'Z') return {};
    for (int i : {5, 6, 7, 9, 10})
        if (name[i] < '0' || name[i] > '9') return {};
    return name.substr(0, 4) + "-" + name.substr(5, 3) + name.substr(9, 2);
}

int usage() {
    std::fprintf(stderr,
                 "usage: ps2run [elf] [--arg text]... [--frames n] [--run-ahead 0|1|2] [--ntsc] [--misses file]\n"
                 "              [--disc image.iso] [--memcard card.ps2] [--pal | --ntsc] [--trace-syscalls] [--trace-io] [--trace-threads]\n"
                 "              [--trace-iop] [--trace-iop-hle] [--frames-dir dir] [--frame-every n] [--frame-at n]...\n"
                 "              [--press frame:button[+button][:frames]]... [--window] [--fullscreen]\n"
                 "              [--save-state frame:file] [--load-state file|newest] [--quick-dir dir] [--widescreen] [--widescreen-patches file] [--patches file]\n"
                 "              [--record file] [--no-record] [--replay file [--replay-continue]] [--rtc seconds] [--game-dir dir]\n"
#ifdef PS2_NETPLAY
                 "              [--netplay-host | --netplay-connect host] [--netplay-port n] [--netplay-delay auto|1..8 | --netplay-rollback 2..8]\n"
                 "              [--netplay-lobby-advertise (wait up to 3 hours)] [--netplay-room id] [--netplay-dht] [--netplay-game-id id]\n"
#endif
    );
    return 2;
}

#ifdef _WIN32
// On Windows ps2run is a window (GUI) program, so a double-click or a shortcut opens no console window. Such a program starts
// with no stdout or stderr unless its parent handed it a pipe or a file. This gives the output back where there is one:
//   - a stream the parent passed (a pipe, a file, NUL: port.sh, report.py, autotests.py, `> log.txt`) is used as it is;
//   - otherwise the program joins the console of its parent (cmd, PowerShell, Windows Terminal), so the log shows there;
//   - with no console either (double-click, shortcut, the app) the stream goes to NUL, so a write is harmless.
bool has_std_handle(DWORD which) {
    const HANDLE h = GetStdHandle(which);
    return h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
}

void connect_stream(std::FILE *stream, DWORD which, bool console) {
    // the C stream (printf, std::cerr) and the Windows handle (code that writes to it directly, like wgpu-native) both move
    const char *target = console ? "CONOUT$" : "NUL";
    if (!std::freopen(target, "wb", stream)) std::freopen("NUL", "wb", stream);
    const wchar_t *wide_target = console ? L"CONOUT$" : L"NUL";
    HANDLE h = CreateFileW(wide_target, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) SetStdHandle(which, h);
}

void connect_output() {
    const bool need_out = !has_std_handle(STD_OUTPUT_HANDLE), need_err = !has_std_handle(STD_ERROR_HANDLE);
    if (need_out || need_err) {
        // joins the console of the parent; "access denied" means this process has a console already. No console at all
        // (double-click, shortcut, a program without a window) fails here, and the missing streams go to NUL.
        const bool console = AttachConsole(ATTACH_PARENT_PROCESS) || GetLastError() == ERROR_ACCESS_DENIED;
        if (need_out) connect_stream(stdout, STD_OUTPUT_HANDLE, console);
        if (need_err) connect_stream(stderr, STD_ERROR_HANDLE, console);
    }
    // binary, so a log line ends in LF like on Linux (a stream without a descriptor has none to set)
    for (std::FILE *stream : {stdout, stderr}) {
        const int fd = _fileno(stream);
        if (fd >= 0) _setmode(fd, _O_BINARY);
    }
}
#endif

#ifdef PS2_WINDOW
// While a window is open the runner's log (stderr) is kept in two more places: in memory (the last lines go into an F9 report) and
// in a file, logs\ps2run_<date>_<time>.log next to the memory card (the newest 10 are kept). A program started by a double-click or a
// shortcut has no console, so without the file nobody could read what it said before it crashed. The log still reaches the
// original stderr (the console, a pipe, a file the parent passed, or nothing) as before and in the same order: stderr is pointed at
// a pipe, and a thread passes what comes out of it on.
class LogTee {
public:
    ~LogTee() { stop(); }

    // The log goes into `folder`; if no file can be made there (a folder that cannot be created or written), into a folder of the
    // system's temporary files instead, and the first lines say so. The pipe and the thread start either way.
    bool start(const std::filesystem::path &folder) {
        if (active_) return true;
        std::error_code error;
        std::filesystem::path place = folder;
        for (int attempt = 0; attempt < 2 && !file_; ++attempt) {
            if (attempt) {
                place = std::filesystem::temp_directory_path(error) / "ps2run-logs";
                if (error) break;
            }
            std::filesystem::create_directories(place, error);
            std::vector<std::filesystem::path> old;
            for (std::filesystem::directory_iterator it(place, error), end; !error && it != end; it.increment(error)) {
                const std::string name = ps2::os::utf8(it->path().filename());
                if (name.rfind("ps2run_", 0) == 0 && name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0) old.push_back(it->path());
            }
            std::sort(old.begin(), old.end());
            for (std::size_t i = 0; i + 9 < old.size(); ++i) std::filesystem::remove(old[i], error);
            const std::time_t t = std::time(nullptr);
            std::tm local{};
#ifdef _WIN32
            localtime_s(&local, &t);
#else
            localtime_r(&t, &local);
#endif
            char stamp[32];
            std::strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", &local);
            // two runs that start in the same second must not share a file
            std::filesystem::path file = place / (std::string("ps2run_") + stamp + ".log");
            for (int n = 2; std::filesystem::exists(file, error) && n < 100; ++n) file = place / (std::string("ps2run_") + stamp + "_" + std::to_string(n) + ".log");
            path_ = ps2::os::utf8(file);
            // "ab": every write goes to the end of the file, so a line written beside the copy thread (write_direct) is never written over
            file_ = ps2::os::open(path_, "ab");
        }
        int fds[2];
#ifdef _WIN32
        // The descriptor the stderr stream really writes to. It is 2 when the parent passed a stderr, but not when the program
        // started with no standard handles: connect_output() then reopened the stream onto NUL, and the C runtime gave it a new
        // descriptor (4, 5, ...) while 2 stayed unusable. Pointing only 2 at the pipe left fprintf(stderr) writing to NUL, so
        // the log file stayed empty for every shortcut, app and double-click start.
        err_fd_ = _fileno(stderr);
        if (err_fd_ < 0) {
            std::freopen("NUL", "wb", stderr);
            err_fd_ = _fileno(stderr);
        }
        if (err_fd_ < 0) err_fd_ = 2;
        if (_pipe(fds, 1 << 20, _O_BINARY) != 0) return false;
        saved_ = _dup(err_fd_);
        if (saved_ < 0) saved_ = _open("NUL", _O_WRONLY | _O_BINARY);
        if (_dup2(fds[1], err_fd_) != 0) return false;
        _setmode(err_fd_, _O_BINARY);
        SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(err_fd_)));  // code that writes to the handle (wgpu-native) too
#else
        if (pipe(fds) != 0) return false;
        saved_ = dup(2);
        if (saved_ < 0) saved_ = open("/dev/null", O_WRONLY);
        if (dup2(fds[1], 2) < 0) return false;
#endif
        read_fd_ = fds[0];
        write_fd_ = fds[1];
        homes_ = &ps2::os::home_names();  // read now, before a crash handler may need it (it must not allocate)
        active_ = true;
        thread_ = std::thread([this] { pump(); });
        if (!file_) std::fprintf(stderr, "[log] no log file could be made in %s or in the temporary folder: this log is not written to disk\n", ps2::os::utf8(folder).c_str());
        else if (place != folder) std::fprintf(stderr, "[log] %s cannot be written to; this log is written to %s instead\n", ps2::os::utf8(folder).c_str(), path_.c_str());
        else std::fprintf(stderr, "[log] this log is also written to %s\n", path_.c_str());
        return true;
    }

    // Like flush(), and when the copy thread has not got to the line in time (it is slow or stuck, for example while a virus scanner
    // holds the file), `last` is appended to the log file from here, so a crash line is in the file even then. Used by the crash handlers.
    // `last` is changed: the home folder in it becomes "~", as in the rest of the log.
    void flush_or_write(int wait_ms, char *last, std::size_t size) {
        if (!active_) return;
        if (flush(wait_ms)) return;
        if (path_.empty() || !size) return;
        char before = 0;
        size = ps2::os::hide_home(last, size, *homes_, true, before).out;
#ifdef _WIN32
        const HANDLE h = CreateFileW(ps2::os::path(path_).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        WriteFile(h, last, static_cast<DWORD>(size), &written, nullptr);
        CloseHandle(h);
#else
        const int fd = open(path_.c_str(), O_WRONLY | O_APPEND);
        if (fd < 0) return;
        const ssize_t ignored = write(fd, last, size);
        (void)ignored;
        close(fd);
#endif
    }

    // Everything written so far has been passed on and recorded when this returns (or wait_ms has passed). It takes no lock, so it
    // is safe in a crash handler even when the thread that crashed was holding one.
    bool flush(int wait_ms) {
        if (!active_) return true;
        const std::uint64_t want = ++sent_;
        put(write_fd_, kMarker, sizeof kMarker - 1);
        for (int waited = 0; seen_.load() < want && waited < wait_ms; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return seen_.load() >= want;
    }

    // stderr goes straight to where it went before; the file is closed. Safe to call twice.
    void stop() {
        if (!active_) return;
        flush(500);
        active_ = false;
#ifdef _WIN32
        _dup2(saved_, err_fd_);
        _setmode(err_fd_, _O_BINARY);
        SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(err_fd_)));
        _close(write_fd_);
#else
        dup2(saved_, 2);
        close(write_fd_);
#endif
        if (thread_.joinable()) thread_.join();
#ifdef _WIN32
        _close(read_fd_);
        _close(saved_);
#else
        close(read_fd_);
        close(saved_);
#endif
        if (file_) std::fclose(file_);
        file_ = nullptr;
    }

    std::string tail(std::size_t lines) {
        std::lock_guard<std::mutex> hold(m_);
        std::string out;
        for (std::size_t i = ring_.size() > lines ? ring_.size() - lines : 0; i < ring_.size(); ++i) out += ring_[i] + "\n";
        return out + partial_;
    }

    std::string head(std::size_t lines) {
        std::lock_guard<std::mutex> hold(m_);
        std::string out;
        for (std::size_t i = 0; i < head_.size() && i < lines; ++i) out += head_[i] + "\n";
        return out;
    }

private:
    // a line of its own that the reader takes out of the stream: it tells flush() that everything before it was handled
    static constexpr char kMarker[] = "\x1e<ps2run-log-flush>\x1e\n";
    static constexpr std::size_t kRingLines = 600, kHeadLines = 100;
    static constexpr std::size_t kFileLimit = 64u << 20;

    static void put(int fd, const char *data, std::size_t size) {
        while (size) {
#ifdef _WIN32
            const int n = _write(fd, data, static_cast<unsigned>(std::min<std::size_t>(size, 1u << 20)));
#else
            const ssize_t n = write(fd, data, size);
#endif
            if (n <= 0) return;
            data += n;
            size -= static_cast<std::size_t>(n);
        }
    }

    void pump() {
        ps2::crash::enter_thread(ps2::crash::Thread::Log);
        char buffer[8192];
        ps2::crash::test_here("tee");
        for (;;) {
#ifdef _WIN32
            const int n = _read(read_fd_, buffer, sizeof buffer);
#else
            const ssize_t n = read(read_fd_, buffer, sizeof buffer);
#endif
            if (n <= 0) {
                take({}, true);
                return;
            }
            std::string_view chunk(buffer, static_cast<std::size_t>(n));
            for (;;) {
                const std::size_t at = chunk.find(kMarker);
                const std::string_view part = at == std::string_view::npos ? chunk : chunk.substr(0, at);
                if (!part.empty()) take(part, false);
                if (at == std::string_view::npos) break;
                chunk.remove_prefix(at + sizeof kMarker - 1);
                take({}, true);  // everything written before the flush is out, also an end held back by take()
                ++seen_;
            }
        }
    }

    // The player's home folder becomes "~" in everything the copy passes on, writes to the file and keeps in memory (the F9 report
    // takes its log from there): a log is posted in public, and C:\Users\<name>\... names the player (ps2/hide_home.hpp).
    // The pipe may cut a home folder in two, so an end of a piece that may still become one is held back until
    // the next piece decides it, or until a flush or the end of the pipe (`final`). A plain search, no regex: this runs for every piece.
    void take(std::string_view part, bool final) {
        if (held_.empty() && (!homes_ || homes_->count == 0)) {
            if (!part.empty()) record(part);
            return;
        }
        held_.append(part);
        if (held_.empty()) return;
        const ps2::os::Hidden r = ps2::os::hide_home(held_.data(), held_.size(), *homes_, final, prev_);
        if (r.out) record(std::string_view(held_.data(), r.out));
        held_.erase(0, r.used);
    }

    void record(std::string_view part) {
        put(saved_, part.data(), part.size());
        std::lock_guard<std::mutex> hold(m_);
        if (file_ && written_ < kFileLimit) {
            std::fwrite(part.data(), 1, part.size(), file_);
            std::fflush(file_);
            written_ += part.size();
            if (written_ >= kFileLimit) std::fputs("\n[log] this file reached 64 MB and stops here\n", file_);
        }
        for (const char c : part) {
            if (c != '\n') {
                if (partial_.size() < 4000) partial_ += c;
                continue;
            }
            if (!partial_.empty() && partial_.back() == '\r') partial_.pop_back();
            if (head_.size() < kHeadLines) head_.push_back(partial_);
            ring_.push_back(std::move(partial_));
            partial_.clear();
            if (ring_.size() > kRingLines) ring_.pop_front();
        }
    }

    bool active_ = false;
    int read_fd_ = -1, write_fd_ = -1, saved_ = -1, err_fd_ = 2;
    std::FILE *file_ = nullptr;
    std::string path_;
    const ps2::os::HomeNames *homes_ = nullptr;
    std::string held_;  // the end of the last piece, held back by take()
    char prev_ = 0;     // the last character take() looked at
    std::thread thread_;
    std::mutex m_;
    std::atomic<std::uint64_t> sent_{0}, seen_{0};
    std::uint64_t written_ = 0;
    std::deque<std::string> ring_;
    std::vector<std::string> head_;
    std::string partial_;
};

LogTee g_log;
#endif

// After a crash the card is never written over the card file (the card in memory may be half of a save, or damaged): the newest
// card, if it changed since the file was last written, goes to "<card>.crash.ps2" beside it. This saves it and puts the line about
// it into `line` (snprintf only: no allocation, no stream lock), returning the line's length, 0 for none.
int crash_card_line(char *line, std::size_t size) {
    const char *where = nullptr;
    int length = 0;
    switch (ps2::save_memory_card_after_crash(&where)) {
    case 1:
        length = std::snprintf(line, size, "[mc] the card changed less than a second before the crash; that newest card is kept in %s (the card file keeps the last card written normally)\n", where);
        break;
    case 2: length = std::snprintf(line, size, "[mc] the card was being changed when the program crashed; the card file keeps the last card written normally\n"); break;
    case 3: length = std::snprintf(line, size, "[mc] the card changed before the crash, but no copy could be written; the card file keeps the last card written normally\n"); break;
    default: break;
    }
    return length < 0 ? 0 : std::min<int>(length, static_cast<int>(size) - 1);
}

#ifdef _WIN32
// The memory card file is written when the game saves (50 frames after its last write) and again whenever the game ends. These
// two cover the ways a Windows program can be ended from outside while it is running:
//   - Ctrl+C, Ctrl+Break or closing the console window the program was started from (it is told, then given a few seconds):
//     the card file is written, as when the window is closed (unless a card command is in the middle of a page right then);
//   - a crash (an unhandled exception in the program itself): the newest card goes beside the card file, never over it
//     (crash_card_line, from after_crash).
// Both then let the system do what it would have done anyway: the program ends.
BOOL WINAPI on_console_event(DWORD) {
    ps2::flush_memory_card(true);
    return FALSE;
}
#else
// Linux and macOS: the memory card is not written inside the signal handler: almost nothing is safe there (an abort from a damaged heap
// comes while the allocator's lock is held, and the first allocation would hang the program instead of ending it). A helper thread,
// started with the handlers, waits on a pipe; after_crash wakes it with one byte (write() is safe in a handler) and waits up to two
// seconds for it. After SIGHUP (the terminal was closed, as Ctrl+C) the helper writes the card file as usual; after a crash or an abort
// it puts the newest card beside the card file, never over it (crash_card_line). SIGINT and SIGTERM are SDL's: it turns them into
// "window closed". SIGKILL (the compositor's "not responding" window, `hyprctl kill`) cannot be caught; a run that ends with neither
// "[ee] stopped after ..." nor a [crash] line has had one.
int g_card_wake[2] = {-1, -1};
std::atomic<int> g_card_done{0};  // lock-free, so the handler may read it

void card_helper() {
    char what = 0;
    for (;;) {
        const ssize_t got = read(g_card_wake[0], &what, 1);
        if (got == 1) break;
        if (got < 0 && errno == EINTR) continue;
        return;
    }
    if (what == 'h') ps2::flush_memory_card(true);
    else {
        char line[640];
        const int length = crash_card_line(line, sizeof line);
        if (length > 0) {
            ssize_t ignored = write(2, line, static_cast<std::size_t>(length));
            (void)ignored;
        }
    }
    g_card_done.store(1);
}

void start_card_helper() {
    if (pipe(g_card_wake) == 0) std::thread(card_helper).detach();
    else g_card_wake[0] = g_card_wake[1] = -1;
}
#endif

// What a crash does after host/crash.cpp has written its lines: the newest memory card is kept beside the card file
// (a closed terminal writes the card file as usual), and the log copy gets everything; if the copy thread is stuck (or is the thread
// that crashed), the report's lines go into the log file from here. Only file handles and fixed buffers: another thread may hold a lock.
void after_crash([[maybe_unused]] bool crashed, [[maybe_unused]] const char *report, [[maybe_unused]] std::size_t size) {
    static char all[8192 + 640];
    std::size_t length = 0;
#ifdef _WIN32
    char card[640];
    const int card_length = crash_card_line(card, sizeof card);
    if (card_length > 0) {
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), card, static_cast<DWORD>(card_length), &written, nullptr);
    }
#else
    const char what = crashed ? 'c' : 'h';
    if (g_card_wake[1] >= 0 && write(g_card_wake[1], &what, 1) == 1)
        for (int i = 0; i < 200 && !g_card_done.load(); ++i) {
            struct timespec pause = {0, 10 * 1000 * 1000};
            nanosleep(&pause, nullptr);
        }
    const int card_length = 0;  // the helper wrote its line itself
    const char *card = "";
#endif
#ifdef PS2_WINDOW
    length = std::min(size, sizeof all - 640);
    std::memcpy(all, report, length);
    if (card_length > 0) {
        std::memcpy(all + length, card, static_cast<std::size_t>(card_length));
        length += static_cast<std::size_t>(card_length);
    }
    g_log.flush_or_write(1500, all, length);
#else
    (void)all, (void)length, (void)card;
#endif
}

}

// Work done after the window opened and before the game runs: with a window it runs while the window goes on answering (window.cpp,
// while_window_answers), else here as it is.
static void while_window_open([[maybe_unused]] bool window, const std::function<void()> &work) {
#ifdef PS2_WINDOW
    if (window) return while_window_answers(work);
#endif
    work();
}

// One line about the machine for the log, next to the [gpu] lines: a tester's log then says which processor (and how many cores) the speed
// was seen on. The name comes from CPUID on x86 (any system); the core count and the split into fast and small cores (an "efficiency
// class" of Windows) from Windows' own list; elsewhere only the number of logical processors is known.
static void log_machine() {
    std::string name = "unknown processor";
#if defined(__x86_64__) || defined(__i386__)
    unsigned int regs[12] = {};
    if (__get_cpuid_max(0x80000000u, nullptr) >= 0x80000004u) {
        for (unsigned int i = 0; i < 3; ++i) __cpuid(0x80000002u + i, regs[i * 4], regs[i * 4 + 1], regs[i * 4 + 2], regs[i * 4 + 3]);
        name.assign(reinterpret_cast<const char *>(regs), 48);
        name.resize(std::strlen(name.c_str()));
        const auto first = name.find_first_not_of(' ');
        name = first == std::string::npos ? std::string("unknown processor") : name.substr(first);
    }
#endif
    char detail[160] = "";
    const unsigned int logical = std::thread::hardware_concurrency();
#ifdef _WIN32
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    std::vector<unsigned char> buffer(bytes);
    int cores = 0, best = -1, fast = 0;
    std::vector<int> classes;
    if (bytes && GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &bytes)) {
        for (DWORD at = 0; at < bytes;) {
            const auto *info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buffer.data() + at);
            if (info->Size == 0) break;
            ++cores;
            classes.push_back(info->Processor.EfficiencyClass);
            best = std::max<int>(best, info->Processor.EfficiencyClass);
            at += info->Size;
        }
        for (const int c : classes) fast += c == best;
    }
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    const double gigabytes = GlobalMemoryStatusEx(&memory) ? static_cast<double>(memory.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0) : 0.0;
    if (cores > 0 && fast < cores) std::snprintf(detail, sizeof detail, "%d cores (%d fast, %d small), %u logical processors", cores, fast, cores - fast, logical);
    else if (cores > 0) std::snprintf(detail, sizeof detail, "%d cores, %u logical processors", cores, logical);
    else std::snprintf(detail, sizeof detail, "%u logical processors", logical);
    if (gigabytes > 0.0) std::snprintf(detail + std::strlen(detail), sizeof detail - std::strlen(detail), ", %.0f GB RAM", gigabytes);
#else
    std::snprintf(detail, sizeof detail, "%u logical processors", logical);
#endif
    std::fprintf(stderr, "[cpu] %s: %s\n", name.c_str(), detail);
}

// The log head says how the runner was started (log_start_lines below): the arguments and the PS2_* switches. A log is posted in public
// by testers, and a path in it holds their folder names (C:\Users\<name>\...), so a path, or a value that holds one, is shortened to its
// last part: `C:\Users\bob\games\gow2\disc.iso` is `disc.iso`, `games/gow2/` is `gow2`. A leading frame number stays
// (`--save-state 100:C:\x\a.state` is `100:a.state`), and a last part that is the user's own account name is shown as `<user>`.
static std::string short_path(const std::string &text) {
    const auto separator = [](char c) { return c == '/' || c == '\\'; };
    const auto first_separator = std::find_if(text.begin(), text.end(), separator);
    if (first_separator == text.end()) return text;  // not a path: --frames, --widescreen, a number
    std::size_t keep = 0;  // "100:" before a path
    while (keep < text.size() && text[keep] >= '0' && text[keep] <= '9') ++keep;
    keep = keep && keep < text.size() && text[keep] == ':' ? keep + 1 : 0;
    std::string rest = text.substr(keep);
    while (rest.size() > 1 && separator(rest.back())) rest.pop_back();  // a folder written with a closing slash
    const auto cut = std::find_if(rest.rbegin(), rest.rend(), separator);
    std::string last = cut == rest.rend() ? rest : std::string(cut.base(), rest.end());
    if (last.empty()) last = rest;  // "/" alone
    std::string user = ps2::os::env("USERNAME");
    if (user.empty()) user = ps2::os::env("USER");
    if (!user.empty() && user.size() == last.size() &&
        std::equal(user.begin(), user.end(), last.begin(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); }))
        last = "<user>";
    return text.substr(0, keep) + last;
}

// Text for a log line: in quotes when it holds a blank or nothing at all, cut at 100 characters.
static std::string for_log(std::string text) {
    if (text.size() > 100) text = text.substr(0, 100) + "...";
    return text.empty() || text.find_first_of(" \t") != std::string::npos ? "\"" + text + "\"" : text;
}

// The PS2_* variables that are set, by name, read from the environment in one pass (Windows: the block of the process, UTF-16 made UTF-8;
// there the names are not case sensitive, so ps2_vu_check counts as it does for the code that reads it).
static std::vector<std::pair<std::string, std::string>> ps2_environment() {
    std::vector<std::pair<std::string, std::string>> found;
    const auto add = [&found](const std::string &entry) {
        const std::size_t equals = entry.find('=');
        if (equals == std::string::npos || equals <= 4) return;
        for (std::size_t i = 0; i < 4; ++i) {
            const char c = entry[i];
#ifdef _WIN32
            if (std::toupper(static_cast<unsigned char>(c)) != "PS2_"[i]) return;
#else
            if (c != "PS2_"[i]) return;
#endif
        }
        found.emplace_back(entry.substr(0, equals), entry.substr(equals + 1));
    };
#ifdef _WIN32
    if (wchar_t *block = GetEnvironmentStringsW()) {
        for (const wchar_t *at = block; *at; at += std::wcslen(at) + 1) add(ps2::os::utf8(at));
        FreeEnvironmentStringsW(block);
    }
#else
    for (char **at = environ; at && *at; ++at) add(*at);
#endif
    std::sort(found.begin(), found.end());
    return found;
}

// The switch file: switches.txt in the game's folder, next to keys.ini and the quick saves, holds PS2_* switches,
// one `PS2_NAME=value` per line (host/switch_file.cpp reads it). A tester who types `set PS2_...` in a Command Prompt and then starts the
// game from its shortcut never hands the switch over; a line in this file always reaches the runner. Applied once, before the log starts
// and before anything reads a switch; a switch already set in the real environment wins over the file. What it did is said in the log
// head (log_start_lines), from these lines.
static std::vector<std::string> g_switch_lines;

[[maybe_unused]] static void apply_switch_file() {
    std::filesystem::path file = ps2::os::path(ps2::quick_folder(switch_file::kName));
    if (file.empty()) return;  // a runner without the quick keys has no game folder for it
    std::string shown = switch_file::kName;
    std::error_code error;
    if (!std::filesystem::is_regular_file(file, error)) {
        // Windows hides known extensions: a file Notepad saved as "switches.txt" with "Text documents" picked is switches.txt.txt
        std::filesystem::path doubled = file;
        doubled += ".txt";
        if (!std::filesystem::is_regular_file(doubled, error)) return;
        file = doubled;
        shown += ".txt";
    }
    std::string text;
    std::FILE *f = ps2::os::open(ps2::os::utf8(file), "rb");
    if (!f) {
        g_switch_lines.push_back("[switches] could not read " + shown);
        return;
    }
    char buffer[4096];
    for (std::size_t got; text.size() < (1u << 16) && (got = std::fread(buffer, 1, sizeof buffer, f)) > 0;) text.append(buffer, got);
    std::fclose(f);
    const switch_file::Parsed parsed = switch_file::parse(text);
    std::string taken, ignored;
    const auto add = [](std::string &list, const std::string &item) { list += (list.empty() ? "" : "; ") + item; };
    for (const auto &[name, value] : parsed.switches) {
        if (!ps2::os::env(name.c_str()).empty()) add(ignored, name + " (also set outside the file: that one counts)");
        else if (!ps2::os::set_env(name.c_str(), value)) add(ignored, name + " (the system refused it)");
        else taken += (taken.empty() ? "" : " ") + name + "=" + for_log(short_path(value));
    }
    for (const std::string &note : parsed.ignored) add(ignored, note);
    g_switch_lines.push_back(taken.empty() ? "[switches] " + shown + " sets no switch" : "[switches] from " + shown + ": " + taken);
    if (!ignored.empty()) g_switch_lines.push_back("[switches] ignored in " + shown + ": " + ignored);
}

// The first lines of every log (window or headless) say how the runner was started: the arguments, which show the extras (--widescreen,
// --patches <file>) and the disc, and the PS2_* switches that change what it does. Both are read once, here, before anything changes
// the environment (the runner sets PS2_VU_RECORD and PS2_WINDOW_TITLE itself later; those are not the user's). Paths are shortened
// (short_path) so the lines can be posted as they are. Nothing here runs per frame.
const char *ps2_build_line();  // host/build_version.cpp: which version of this project the program was built from
static void log_start_lines(int argc, char **argv) {
    std::string line;
    for (int i = 0; i < argc; ++i) line += (i ? " " : "") + for_log(short_path(argv[i]));
    std::fprintf(stderr, "[run] started with: %s\n", line.c_str());
    std::fprintf(stderr, "%s\n", ps2_build_line());
    for (const std::string &switches : g_switch_lines) std::fprintf(stderr, "%s\n", switches.c_str());
    line.clear();
    for (const auto &[name, value] : ps2_environment()) line += (line.empty() ? "" : " ") + name + "=" + for_log(short_path(value));
    if (line.empty()) std::fprintf(stderr, "[env] no PS2_ variable is set\n");
    else std::fprintf(stderr, "[env] PS2_ variables set: %s\n", line.c_str());
}

// The window run's threads without a window (PS2_THREADS=1): this thread draws, one runs the vector units, one is the emulation.
// The emulation waits for the drawing as in a window (post_present lets it run two pictures ahead), nothing is shown.
// --frames-dir works too: the pictures are read back here, on the drawing side, at the same frames as in a run with one thread, under the
// same names (a picture that cannot be shown, such as one while the display is off, is skipped).
static int run_threads_headless(const std::function<int()> &emulate) {
    ps2::init_graphics();
    ps2::g_options.on_vblank = [] { ps2::post_present(); };
    const std::string pictures = ps2::g_options.frames_dir;
    ps2::g_options.frames_dir.clear();  // the emulation thread must not read the picture back itself
    ps2::g_options.sync_pictures = true;
    ps2::start_render_thread();
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
    std::atomic<bool> done{false};
    int result = 0;
    ps2::host::BigStackThread emulation([&] {
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    });
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> none, save = [&](const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height) {
        if (!ps2::frame_capture_requested(ps2::picture_frame())) return;
        char name[48];
        std::snprintf(name, sizeof name, "/frame_%05u.ppm", ps2::picture_frame());
        if (std::FILE *f = ps2::os::open(pictures + name, "wb")) {
            std::fprintf(f, "P6\n%u %u\n255\n", width, height);
            for (std::uint32_t i = 0; i < width * height; ++i) {
                const std::uint8_t px[3] = {static_cast<std::uint8_t>(rgba[i]), static_cast<std::uint8_t>(rgba[i] >> 8), static_cast<std::uint8_t>(rgba[i] >> 16)};
                std::fwrite(px, 1, 3, f);
            }
            std::fclose(f);
        }
    };
    while (!done.load())
        if (ps2::render_pending(false, pictures.empty() ? none : save, nullptr, 8.0) == ps2::Rendered::idle) ps2::wait_render_work(4);
    emulation.join();
#ifdef PS2_GS_PCSX2
    ps2::gs::close_backend();
#endif
    std::fflush(nullptr);
    std::_Exit(result);
}

// What this program was compiled for, read by host/cpu_check.cpp before anything else runs. Plain constants: nothing to execute.
extern "C" const int ps2run_compiled_for_avx2, ps2run_compiled_for_fma;
#ifdef __AVX2__
const int ps2run_compiled_for_avx2 = 1;
#else
const int ps2run_compiled_for_avx2 = 0;
#endif
#ifdef __FMA__
const int ps2run_compiled_for_fma = 1;
#else
const int ps2run_compiled_for_fma = 0;
#endif

#ifdef PS2_GS_PCSX2
// PCSX2's renderer is compiled for SSE4.1 even where the rest of the program is not. On a processor without it (before about 2008) the change
// to it ended the game with an illegal instruction (issue #330). PS2_TEST_NO_SSE41=1: as on such a processor.
static bool runs_pcsx2_renderer() {
#if defined(__x86_64__)
    if (!ps2::gs::pcsx2::kNeedsSse41) return true;
    const char *test = std::getenv("PS2_TEST_NO_SSE41");
    __builtin_cpu_init();
    return __builtin_cpu_supports("sse4.1") && !(test && std::strcmp(test, "1") == 0);
#else
    return true;
#endif
}
#endif

int main(int argc, char **argv) {
    // first: what can go wrong from here on is reported (crash::install), and this thread keeps stack for the report
#ifdef _WIN32
    ps2::host::reserve_crash_stack();
#endif
    crash::install(after_crash);
#ifndef _WIN32
    start_card_helper();
#endif
    ps2::crash::enter_thread(ps2::crash::Thread::Main);
#ifdef PS2_GS_PCSX2
    if (runs_pcsx2_renderer()) ps2::gs::offer(ps2::gs::pcsx2::backend());  // PS2_GS=pcsx2 takes it
    else ps2::gs::refuse("PCSX2's renderer needs a processor with SSE4.1, which this PC does not have.");
#endif
#ifdef _WIN32
    // The runtime uses short SDL/condition-variable waits; request 1 ms timer granularity for Windows pacing.
    timeBeginPeriod(1);
    // Windows 11 takes that back while nobody sees the window and it makes no sound (covered or minimized, muted): a wait of 1 ms then lasts
    // up to 15, and a 60 Hz game runs at about 41. This asks to keep it; an older Windows does not know the flag and refuses, which is fine.
    PROCESS_POWER_THROTTLING_STATE timers{PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
    using SetInformation = BOOL(WINAPI *)(HANDLE, int, void *, DWORD);  // by name: a system without it still starts the program
    if (const auto set = reinterpret_cast<SetInformation>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation"))))
        set(GetCurrentProcess(), ProcessPowerThrottling, &timers, sizeof(timers));
    connect_output();
    // argv is in the ANSI code page and loses every character outside it: take the UTF-16 command line and use it as UTF-8
    std::vector<std::string> utf8_args;
    std::vector<char *> utf8_argv;
    int wide_argc = 0;
    if (wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &wide_argc)) {
        for (int i = 0; i < wide_argc; ++i) utf8_args.push_back(ps2::os::utf8(wide[i]));
        LocalFree(wide);
        for (std::string &a : utf8_args) utf8_argv.push_back(a.data());
        utf8_argv.push_back(nullptr);
        argc = wide_argc;
        argv = utf8_argv.data();
    }
#endif
    // A game packed into this very file (tools/ps2_disc_toolkit bundle) starts with no program: the disc comes from
    // the file itself and the saves go beside it. Any option after the name still works (--frames, --window, ...).
    ps2::disc::SelfBundleInfo bundle_info;
    const bool use_self_bundle = (argc < 2 || argv[1][0] == '-') && ps2::disc::detect_self_bundle(&bundle_info);
    if ((argc < 2 || argv[1][0] == '-') && !use_self_bundle && !ps2::disc::bundle_problem().empty()) {
        // A game too big for one Windows program file comes as the program plus a data file beside it; that file is missing or
        // damaged. Said in plain words (a box on a double-click, where no console shows).
        const std::string problem = ps2::disc::bundle_problem();  // already in the log ([disc-bundle] ...)
#ifdef _WIN32
        if (argc < 2) {
            const std::wstring text = ps2::os::path(problem).wstring();
            MessageBoxW(nullptr, text.c_str(), L"The game cannot start", MB_OK | MB_ICONERROR);
        }
#endif
        return 1;
    }
    if (argc < 2 && !use_self_bundle) return usage();
    const bool from_disc = use_self_bundle || argv[1][0] == '-';
    std::string program = from_disc ? std::string() : argv[1];
    if (use_self_bundle) {
        const std::string saves_dir = ps2::disc::bundle_writable_data_dir();
        ps2::g_options.disc_path = ps2::disc::kBundleSentinel;
        if (!saves_dir.empty()) {
            ps2::g_options.memcard_path = saves_dir + "/memcard.ps2";
            ps2::g_options.quick_dir = saves_dir;
        }
    }
    std::vector<std::uint8_t> disc_elf;
#ifdef PS2_WINDOW
    // The log copy starts before anything else that can fail (the arguments, the window, the translation set-up, the disc), so
    // whatever ends the run later leaves a log file behind: the app points a player at it ("Logs are not being created", public
    // issue 42). Only the arguments that say where it goes are read here; main reads them all again below.
    {
        bool window_run = false;
        bool has_max_frames = false;
        std::string early_disc, early_game_dir;
        for (int i = from_disc ? 1 : 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--window" || a == "--fullscreen") window_run = true;
            else if (a == "--frames" && i + 1 < argc) { has_max_frames = true; ++i; }
            else if (a == "--memcard" && i + 1 < argc) ps2::g_options.memcard_path = argv[++i];
            else if (a == "--quick-dir" && i + 1 < argc) ps2::g_options.quick_dir = argv[++i];
            else if (a == "--disc" && i + 1 < argc) early_disc = argv[++i];
            else if (a == "--game-dir" && i + 1 < argc) early_game_dir = argv[++i];
        }
        // A packed game started without --frames plays in a window (below), so it keeps a log file like one: a double-click leaves one
        // in saves/logs (contributed with the single-file pack)
        if (use_self_bundle && !has_max_frames) window_run = true;
        if (!from_disc) ps2::g_options.program_path = argv[1];
        // The log goes where the quick saves go (the memory card's folder, else the game folder), so the game folder must be known
        // by now, as it is later. An image-only start has no program path yet: its folder stands in for it, as below.
        ps2::g_options.game_dir = use_self_bundle ? ps2::g_options.quick_dir
                                                  : ps2::os::utf8(find_game_dir(from_disc ? early_disc : argv[1], early_disc, early_game_dir).lexically_normal());
        // the switches of switches.txt (that folder is known now), before any switch is read: the log copy's own two come next
        apply_switch_file();
        // PS2_CRASH_TEST=<thread>:<kind>[:<frame>]: a failure on purpose to look at the crash lines, off unless set (ps2/crash.hpp). Read
        // after the switch file, so the file can hold it too, and before the log copy starts: its thread ("tee") checks the plan at once.
        ps2::crash::test_parse(ps2::os::env("PS2_CRASH_TEST").c_str());
        // PS2_LOG_COPY=1 (a test aid): a headless run keeps the log copy too, so the log file can be tested without a window
        if (ps2::os::env("PS2_LOG_COPY") == "1") window_run = true;
        // PS2_NO_LOG_COPY=1 leaves the log alone (no memory copy, no file): the way back if the pipe is ever in the way
        if (window_run && ps2::os::env("PS2_NO_LOG_COPY").empty() && g_log.start(ps2::os::path(ps2::quick_folder("logs")))) {
            ps2::g_options.recent_log = [](std::size_t lines) { return g_log.tail(lines); };
            ps2::g_options.first_log = [](std::size_t lines) { return g_log.head(lines); };
            ps2::g_options.on_exit = [] { g_log.stop(); };
            ps2::os::at_exit([] { g_log.stop(); });  // the window run that returns from main
        }
    }
#else
    ps2::crash::test_parse(ps2::os::env("PS2_CRASH_TEST").c_str());  // as in the block above, a runner without a window
#endif
    log_start_lines(argc, argv);  // the first lines of the log: the arguments and the PS2_* switches
    // the switches the runtime tests as plain flags, now that switches.txt is in the environment (a global filled when the program loads
    // would miss the file's switches); after the log's first lines, so the [interp] line lands in the log copy too
    ps2::read_switches();
    ps2::crash::test_here("main");
#ifdef _WIN32
    SetConsoleCtrlHandler(on_console_event, TRUE);
#endif
#ifdef _WIN32
    ps2::os::at_exit([] { timeEndPeriod(1); ps2::flush_memory_card(); });
#else
    ps2::os::at_exit([] { ps2::flush_memory_card(); });
#endif
    std::vector<std::string> args{from_disc ? std::string() : std::string(argv[1])};
    [[maybe_unused]] bool window = false, fullscreen = false;
    std::string load_path, given_game_dir;
    bool no_record = false, patches_given = false;
    bool netplay_host = false;
    std::string netplay_connect;
    std::uint16_t netplay_port = 28960;
    bool netplay_port_set = false;
    std::uint32_t netplay_rollback = 8, netplay_delay = 255;  // 255: from the connection's delay; 0: rollback
    // Hosts advertise automatically. This flag only extends the no-player waiting period to three hours.
    bool netplay_lobby_advertise = false;
    [[maybe_unused]] bool netplay_asked = false;  // the menu asked before it restarted the game (Host, Join): not once more
    std::string netplay_game_id, netplay_room;  // the room: its id in the list of open games
    [[maybe_unused]] bool netplay_dht = false;  // the public network (DHT) may be used without asking
    ps2::g_options.disc_program = from_disc;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        ps2::g_options.command_line += (i ? " " : "") + (a.find_first_of(" \t") == std::string::npos ? a : "\"" + a + "\"");
    }
    for (int i = from_disc ? 1 : 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--arg" && i + 1 < argc) args.push_back(argv[++i]);
        else if (a == "--run-ahead" && i + 1 < argc) {
            const std::string depth = argv[++i];
            if (depth != "0" && depth != "1" && depth != "2") {
                std::fprintf(stderr, "--run-ahead expects 0, 1 or 2 frames\n");
                return 1;
            }
            ps2::g_options.run_ahead = depth[0] - '0';
        }
        else if (a == "--frames" && i + 1 < argc) ps2::g_options.max_frames = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--ntsc" || a == "--pal") {
            ps2::g_options.pal = a == "--pal";
            ps2::g_options.rate_forced = true;
        }
        else if (a == "--misses" && i + 1 < argc) ps2::g_options.misses_path = argv[++i];
        else if (a == "--trace-syscalls") ps2::g_options.trace_syscalls = true;
        else if (a == "--widescreen") ps2::g_options.widescreen = true;
        else if (a == "--language" && i + 1 < argc) {
            // the language the console is set to, which multi-language discs (Urban Reign PAL: en fr de es it) show their text in
            ps2::g_options.language = language_number(argv[++i]);
            if (!ps2::g_options.language) return usage();
        }
        else if (a == "--patches" && i + 1 < argc) {
            if (!ps2::load_patches(argv[++i])) return usage();
            patches_given = true;
        }
        else if (a == "--widescreen-patches" && i + 1 < argc) {
            if (!ps2::load_widescreen_patches(argv[++i])) return usage();
        }
        else if (a == "--trace-io") ps2::g_options.trace_io = true;
        else if (a == "--trace-threads") ps2::g_options.trace_threads = true;
        else if (a == "--disc" && i + 1 < argc) ps2::g_options.disc_path = argv[++i];
        else if (a == "--game-dir" && i + 1 < argc) given_game_dir = argv[++i];
        else if (a == "--memcard" && i + 1 < argc) ps2::g_options.memcard_path = argv[++i];
        else if (a == "--trace-iop") ps2::g_options.trace_iop_modules = true;
        else if (a == "--trace-iop-hle") ps2::g_options.trace_iop_hle = true;
        else if (a == "--frames-dir" && i + 1 < argc) ps2::g_options.frames_dir = argv[++i];
        else if (a == "--frame-at" && i + 1 < argc) ps2::g_options.frame_capture_frames.push_back(std::strtoull(argv[++i], nullptr, 10));
        else if (a == "--press" && i + 1 < argc) {
            ps2::Press press;
            if (!ps2::parse_press(argv[++i], press)) return usage();
            ps2::g_options.presses.push_back(press);
        }
        else if (a == "--axis" && i + 1 < argc) {
            ps2::AxisPress press;
            if (!ps2::parse_axis(argv[++i], press)) return usage();
            ps2::g_options.axis_presses.push_back(press);
        }
#ifdef PS2_WINDOW
        else if (a == "--window") window = true;
        else if (a == "--fullscreen") window = fullscreen = true;
#endif
        else if (a == "--frame-every" && i + 1 < argc) ps2::g_options.frame_every = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--save-state" && i + 1 < argc) {
            const std::string spec = argv[++i];
            const auto colon = spec.find(':');
            if (colon == std::string::npos) return usage();
            ps2::g_options.save_state_frame = std::strtoull(spec.substr(0, colon).c_str(), nullptr, 10);
            ps2::g_options.save_state_path = spec.substr(colon + 1);
        }
        else if (a == "--load-state" && i + 1 < argc) load_path = argv[++i];
        else if (a == "--record" && i + 1 < argc) ps2::g_options.record_path = argv[++i];
        else if (a == "--no-record") no_record = true;
        else if (a == "--replay" && i + 1 < argc) ps2::g_options.replay_path = argv[++i];
        else if (a == "--replay-continue") ps2::g_options.replay_continue = true;
        else if (a == "--netplay-host") netplay_host = true;
        else if (a == "--netplay-connect" && i + 1 < argc) netplay_connect = argv[++i];
        else if (a == "--netplay-lobby-advertise") netplay_lobby_advertise = true;
        else if (a == "--netplay-asked") netplay_asked = true;
        else if (a == "--netplay-dht") netplay_dht = true;
        else if (a == "--netplay-room" && i + 1 < argc) netplay_room = argv[++i];
        else if (a == "--netplay-game-id" && i + 1 < argc) netplay_game_id = argv[++i];
        else if (a == "--netplay-port" && i + 1 < argc) {
            const unsigned long value = std::strtoul(argv[++i], nullptr, 10);
            if (value == 0 || value > 65535) return usage();
            netplay_port = static_cast<std::uint16_t>(value);
            netplay_port_set = true;
        }
        else if (a == "--netplay-rollback" && i + 1 < argc) {
            const unsigned long value = std::strtoul(argv[++i], nullptr, 10);
            if (value < 2 || value > 8) return usage();
            netplay_rollback = static_cast<std::uint32_t>(value);
            netplay_delay = 0;
        }
        else if (a == "--netplay-delay" && i + 1 < argc) {
            const std::string text = argv[++i];
            const unsigned long value = text == "auto" ? 255 : std::strtoul(text.c_str(), nullptr, 10);
            if (value < 1 || (value > 8 && value != 255)) return usage();
            netplay_delay = static_cast<std::uint32_t>(value);
        }
        else if (a == "--rtc" && i + 1 < argc) ps2::g_options.rtc_epoch = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--quick-dir" && i + 1 < argc) ps2::g_options.quick_dir = argv[++i];
        else return usage();
    }
    // A 16:9 picture that comes with a patch list but with no words of its own to switch is built into the game (Options::widescreen_built).
    if (netplay_host && !netplay_connect.empty()) {
        std::fprintf(stderr, "[netplay] choose either --netplay-host or --netplay-connect, not both\n");
        return usage();
    }
    const bool netplay_requested = netplay_host || !netplay_connect.empty();
#ifdef PS2_WINDOW
    // A double-click on a game packed into one file plays. This comes before netplay asks for a window: when the menu starts such a game
    // again as host, its arguments still name none, and the game ended right there without a word (public issue #338).
    if (use_self_bundle && !window && ps2::g_options.max_frames == 0) window = true;
#endif
#ifndef PS2_NETPLAY
    if (netplay_requested || netplay_lobby_advertise) {
        std::fprintf(stderr, "Rebuild with -DPS2_NETPLAY=ON to use netplay.\n");
        return 2;
    }
#endif
    if (netplay_lobby_advertise && !netplay_host) {
        std::fprintf(stderr, "[netplay] --netplay-lobby-advertise requires --netplay-host\n");
        return usage();
    }
    if (!netplay_room.empty() && netplay_connect.size() != 64) {
        std::fprintf(stderr, "[netplay] --netplay-room requires --netplay-connect with the host's PeerId\n");
        return usage();
    }
    if (netplay_requested) {
        if (ps2::g_options.run_ahead) {
            std::fprintf(stderr, "[netplay] --run-ahead cannot be combined with netplay\n");
            return usage();
        }
#ifdef PS2_WINDOW
        if (!window) {
            std::fprintf(stderr, "[netplay] netplay needs --window\n");
            return usage();
        }
#else  // a build without a window cannot ask, so it says it
        if (netplay_lobby_advertise) std::fprintf(stderr, "[netplay] this game is shown in a public list; whoever joins can see your IP address\n");
        else if (!netplay_room.empty()) std::fprintf(stderr, "[netplay] the host can see your IP address\n");
        else if (netplay_connect.size() == 64) std::fprintf(stderr, "[netplay] others can see your IP address: this uses a public network (DHT) and your local one\n");
#endif
        if (!ps2::g_options.replay_path.empty() || !ps2::g_options.record_path.empty() || !ps2::g_options.presses.empty() ||
            !ps2::g_options.axis_presses.empty() || ps2::g_options.save_state_frame) {
            std::fprintf(stderr, "[netplay] --record, --replay, scripted input, and --save-state cannot be combined with netplay\n");
            return usage();
        }
        // --netplay-connect accepts host or host:port; an explicit --netplay-port overrides the address suffix.
        const std::size_t colon = netplay_connect.rfind(':');
        if (colon != std::string::npos && colon + 1 < netplay_connect.size()) {
            const std::string port_text = netplay_connect.substr(colon + 1);
            const bool numeric = std::all_of(port_text.begin(), port_text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
            if (numeric) {
                const unsigned long value = std::strtoul(port_text.c_str(), nullptr, 10);
                if (value == 0 || value > 65535) return usage();
                if (!netplay_port_set) netplay_port = static_cast<std::uint16_t>(value);
                netplay_connect.resize(colon);
            }
        }
    }
    ps2::g_options.netplay_enabled = netplay_requested;
    ps2::g_options.netplay_player = netplay_connect.empty() ? 1 : 2;  // known before the machine starts: player 2's own memory card is never opened
    ps2::g_options.netplay_delayed = netplay_requested && netplay_delay;
    ps2::g_options.netplay_rollback_frames = netplay_rollback;
    ps2::g_options.netplay_port = netplay_port;
    ps2::g_options.netplay_lobby_advertise = netplay_lobby_advertise;
    ps2::g_options.widescreen_built = ps2::g_options.widescreen && patches_given && ps2::g_options.wide_patches.empty();
    if (ps2::g_options.widescreen_built) std::fprintf(stderr, "[wide] the 16:9 picture comes with this game's patches: the widescreen switch is off\n");
    std::sort(ps2::g_options.frame_capture_frames.begin(), ps2::g_options.frame_capture_frames.end());
    ps2::g_options.frame_capture_frames.erase(
        std::unique(ps2::g_options.frame_capture_frames.begin(), ps2::g_options.frame_capture_frames.end()),
        ps2::g_options.frame_capture_frames.end());

    std::string program_location = program;
    if (from_disc) {
        if (ps2::g_options.disc_path.empty()) return usage();
        if (!ps2::disc::open(ps2::g_options.disc_path)) {
            std::fprintf(stderr, "[elf] cannot open disc image %s\n", ps2::g_options.disc_path.c_str());
            return 1;
        }
        std::string why;
        if (!ps2::disc::read_boot_elf(program, disc_elf, why)) {
            std::fprintf(stderr, "[elf] %s\n", why.c_str());
            return 1;
        }
        args[0] = program;
        // A location anchor for caches/reports; this path is never opened for disc boot.
        std::string name = program;
        std::replace(name.begin(), name.end(), '\\', '/');
        name = name.substr(name.find_last_of("/:") + 1);
        name = name.substr(0, name.find(';'));
        program_location = use_self_bundle ? bundle_info.exe_path
                                           : ps2::os::utf8(ps2::os::path(ps2::g_options.disc_path).parent_path() / ps2::os::path(name));
        std::fprintf(stderr, "[elf] read %s from disc (%zu bytes)\n", program.c_str(), disc_elf.size());
    }
    ps2::g_options.program_path = program_location;
    if (netplay_game_id.empty()) {
        // Started from the disc: the name the disc has for it. A game packed into one file has no other, and each player may call that file as they like.
        const std::string boot = from_disc ? program : program_location;
        netplay_game_id = disc_serial(boot);
        if (netplay_game_id.empty()) {
            std::string base = boot.substr(boot.find_last_of("/\\:") + 1);
            base = base.substr(0, base.find(';'));
            const std::size_t dot = base.find_last_of('.');
            if (dot != std::string::npos) base.resize(dot);
            for (char &c : base) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) c = '_';
            netplay_game_id = base.empty() ? "ps2-custom-game" : "custom-" + base;
        }
    }
    ps2::g_options.netplay_game_id = netplay_game_id;

    // The image can be on another drive, and a portable runner need not be in the build tree. --game-dir names the folder
    // port.sh made independently of both paths. Otherwise keep looking around the ELF, then beside the image, as before.
    std::error_code error;
    const std::filesystem::path program_file = std::filesystem::absolute(ps2::os::path(program_location), error);
    std::filesystem::path game_dir;
    if (!given_game_dir.empty()) {
        game_dir = std::filesystem::absolute(ps2::os::path(given_game_dir), error);
        if (error || !std::filesystem::is_directory(game_dir, error)) {
            std::fprintf(stderr, "[game] not a directory: %s\n", given_game_dir.c_str());
            return 1;
        }
    } else if (use_self_bundle) {
        game_dir = ps2::os::path(ps2::g_options.quick_dir);  // the saves folder beside the packed file, else the user's data folder
    } else {
        game_dir = find_game_dir(program_location, ps2::g_options.disc_path, {});
    }
    game_dir = game_dir.lexically_normal();
    ps2::g_options.game_dir = ps2::os::utf8(game_dir);
    const std::filesystem::path data_dir = game_dir.empty() ? program_file.parent_path() : game_dir;

#ifdef PS2_NETPLAY
    ps2::host::g_lobby_start.build = ps2::host::list_build(ps2_build_line());
    ps2::host::g_lobby_start.pal = ps2::g_options.rate_forced ? ps2::g_options.pal : ps2::host::list_pal(netplay_game_id, ps2::g_options.pal);
#endif
#ifdef PS2_WINDOW
#ifdef PS2_NETPLAY
    if (window && !netplay_requested) {
        const std::vector<std::string> original_args(argv, argv + argc);
        ps2::g_options.netplay_relaunch = [original_args, netplay_game_id, netplay_rollback, netplay_delay](bool as_host, const std::string &address, std::uint16_t port, std::string &why) -> bool {
            if (ps2::g_options.run_ahead) {
                why = "Disable run-ahead before starting netplay.";
                return false;
            }
            std::vector<std::string> child_args;
            child_args.reserve(original_args.size() + 8);
            for (std::size_t i = 0; i < original_args.size(); ++i) {
                const std::string &arg = original_args[i];
                if (arg == "--netplay-host" || arg == "--netplay-lobby-advertise" || arg == "--netplay-asked" || arg == "--netplay-dht") continue;
                if (arg == "--netplay-connect" || arg == "--netplay-room" || arg == "--netplay-port" || arg == "--netplay-rollback" || arg == "--netplay-delay" || arg == "--netplay-game-id") {
                    if (i + 1 < original_args.size()) ++i;
                    continue;
                }
                child_args.push_back(arg);
            }
            if (child_args.empty()) { why = "The original runner command line is unavailable."; return false; }
            if (as_host) {
                child_args.push_back("--netplay-host");
                child_args.push_back("--netplay-lobby-advertise");
            } else {
                child_args.push_back("--netplay-connect");
                child_args.push_back(address);
                if (!ps2::host::g_lobby_start.room.empty()) {
                    child_args.push_back("--netplay-room");
                    child_args.push_back(ps2::host::g_lobby_start.room);
                }
            }
            if (ps2::host::g_lobby_start.dht) child_args.push_back("--netplay-dht");
            child_args.push_back("--netplay-asked");
            child_args.push_back("--netplay-port");
            child_args.push_back(std::to_string(port));
            child_args.push_back("--netplay-game-id");
            child_args.push_back(netplay_game_id);
            child_args.push_back(netplay_delay ? "--netplay-delay" : "--netplay-rollback");
            child_args.push_back(!netplay_delay ? std::to_string(netplay_rollback) : netplay_delay == 255 ? "auto" : std::to_string(netplay_delay));
#ifdef _WIN32
            std::vector<std::wstring> wide_storage;
            wide_storage.reserve(child_args.size());
            const auto executable = ps2::os::path(child_args.front()).wstring();
            for (const auto &arg : child_args)
                wide_storage.push_back(ps2::host::quote_windows_arg(ps2::os::path(arg).wstring()));
            std::vector<const wchar_t *> wide_argv;
            wide_argv.reserve(wide_storage.size() + 1);
            for (const std::wstring &arg : wide_storage) wide_argv.push_back(arg.c_str());
            wide_argv.push_back(nullptr);
            // The process image is about to be replaced. Stop the log tee while its pump thread is still
            // alive so the new runner does not inherit a pipe whose reader thread has disappeared.
            g_log.stop();
            std::fflush(nullptr);
            // Windows cannot replace a process: _wexecv starts a new one and ends this one, so the process ID
            // changes, and a launcher that waits for the old one (Steam) sees the game end. It returns only on error.
            _wexecv(executable.c_str(), wide_argv.data());
            why = "Windows could not restart the netplay runner in-place: " + std::string(std::strerror(errno));
            g_log.start(ps2::os::path(ps2::quick_folder("logs")));
            return false;
#else
            std::vector<char *> native_argv;
            native_argv.reserve(child_args.size() + 1);
            for (std::string &arg : child_args) native_argv.push_back(arg.data());
            native_argv.push_back(nullptr);
            // The process image is about to be replaced. Stop the log tee while its pump thread is still
            // alive so the new runner does not inherit a pipe whose reader thread has disappeared.
            g_log.stop();
            std::fflush(nullptr);
            // Steam Deck/Steam tracks the initially launched process. posix_spawn followed by
            // halting this process makes Steam believe the game has exited, and it can kill the
            // child runner. execv atomically replaces this process, keeping the same PID and
            // process group while starting from the original boot arguments.
#if defined(__linux__)
            // Resolve the symlink to the real path, rather than exec'ing /proc/self/exe directly:
            // packaged builds can rely on $ORIGIN for their adjacent shared libraries.
            std::error_code executable_error;
            const std::filesystem::path runner_executable = std::filesystem::read_symlink("/proc/self/exe", executable_error);
            if (!executable_error && !runner_executable.empty())
                execv(runner_executable.c_str(), native_argv.data());
            else
                execvp(native_argv[0], native_argv.data());
#else
            execvp(native_argv[0], native_argv.data());
#endif
            why = "Could not restart the netplay runner in-place: " + std::string(std::strerror(errno));
            g_log.start(ps2::os::path(ps2::quick_folder("logs")));
            return false;
#endif
        };
    }
#endif
    // Playing records the vector programs that are not compiled into this build into the vu1 and vu0 folders of the game that
    // port.sh made, games/<name>/{vu1,vu0}, so `port.sh <name> <image> --no-explore` can compile them afterwards (docs/gow2.md,
    // docs/vu0-native.md). Without that, a game is slow wherever the exploring runs did not go: unknown programs run in the
    // interpreter. A PS2_VU_RECORD or PS2_VU0_RECORD the user set wins, each on its own. This runs before anything reads the
    // variables (the vector unit code reads them on its first program, long after main).
    if (window) {
        for (int unit : {1, 0}) {
            const char *setting = unit ? "PS2_VU_RECORD" : "PS2_VU0_RECORD";
            if (!ps2::os::env(setting).empty()) continue;
            const std::filesystem::path directory = (data_dir / (unit ? "vu1" : "vu0")).lexically_normal();
            if (std::filesystem::is_directory(directory, error) && ps2::os::set_env(setting, ps2::os::utf8(directory)))
                std::fprintf(stderr, "[vu%d] recording vector programs that are not compiled yet into %s\n", unit, ps2::os::env(setting).c_str());
        }
    }
    // A window run with no --memcard has no card in slot 1, so the game cannot save and says so in its own words. The line
    // port.sh prints at the end did not name a card, and a tester who started a game that way thought memory cards were
    // broken (issue #129). Say it once at the start, with the card the app uses for this game (games/<name>/<name>.ps2).
    if (window && ps2::g_options.memcard_path.empty() && ps2::g_options.netplay_player != 2) {  // (player 2 gets the host's)
        if (game_dir.empty())
            std::fprintf(stderr, "[mc] no memory card in slot 1, so the game cannot save: start it with --memcard <file>.ps2 (a new file is made)\n");
        else
            std::fprintf(stderr, "[mc] no memory card in slot 1, so the game cannot save: start it with --memcard %s (the app's card for this game; a new file is made)\n",
                         ps2::os::utf8((game_dir / (ps2::os::utf8(game_dir.filename()) + ".ps2")).lexically_normal()).c_str());
    }
#ifdef PS2_GS_PCSX2
    {   // PCSX2's renderer looks up the picture fixes for this game by its serial (a game packed into one file: the disc's program has it)
        std::string serial = disc_serial(program_location);
        if (serial.empty()) serial = disc_serial(program);
        if (serial.empty()) {  // started with another program of the disc (Gran Turismo 4's core.elf): the disc names its boot program
            std::string boot, why;
            std::vector<std::uint8_t> elf;
            const bool open = ps2::disc::is_open() || (!ps2::g_options.disc_path.empty() && ps2::disc::open(ps2::g_options.disc_path));
            if (open && ps2::disc::read_boot_elf(boot, elf, why)) serial = disc_serial(boot);
        }
        ps2::gs::pcsx2::set_game(serial, 0, "");
    }
#endif
    // The window says which game runs: PS2_WINDOW_TITLE when a launcher sets it, else the disc's serial.
    if (window && ps2::os::env("PS2_WINDOW_TITLE").empty())
        if (const std::string serial = disc_serial(program_location); !serial.empty()) ps2::os::set_env("PS2_WINDOW_TITLE", serial);
    if (window && !open_window(fullscreen)) return 1;
    if (window) ps2::crash::enter_thread(ps2::crash::Thread::Gpu);  // this thread shows the pictures from now on
#endif
    // Vector programs the build does not know are compiled in the background while the game runs (docs/vu-live.md). On in a window,
    // off in headless runs unless PS2_VU_LIVE asks: PS2_VU_LIVE=1 (or a folder for the compiled libraries), PS2_VU_LIVE=0 switches it off.
    // The libraries go next to the game: the game folder that port.sh made (the one with the vu1 folder), else the program's own folder.
    {
        const std::string setting = ps2::os::env("PS2_VU_LIVE");
        if (setting != "0" && setting != "off" && (window || !setting.empty() || use_self_bundle)) {
            std::string cache = setting == "1" || setting == "on" ? std::string() : setting;
            if (cache.empty() && use_self_bundle) cache = ps2::disc::ensure_bundle_live_cache("vu1-live");  // libraries packed with the game
            if (cache.empty()) cache = ps2::os::utf8(data_dir / "vu1-live");
            while_window_open(window, [&] { ps2::vu::live::start(cache); });
        }
    }
    // Hot IOP blocks (e.g. sound drivers) are compiled to native code in the background while the game runs.
    // On in a window, off in headless runs unless PS2_IOP_LIVE asks: PS2_IOP_LIVE=1 (or a cache folder), PS2_IOP_LIVE=0 turns it off.
    // Without a compiler on the PC, and until the blocks are compiled, the interpreter runs them.
    {
        const std::string setting = ps2::os::env("PS2_IOP_LIVE");
        if (setting != "0" && setting != "off" && (window || !setting.empty() || use_self_bundle)) {
            std::string cache = setting == "1" || setting == "on" ? std::string() : setting;
            if (cache.empty() && use_self_bundle) cache = ps2::disc::ensure_bundle_live_cache("iop-live");
            if (cache.empty()) cache = ps2::os::utf8(data_dir / "iop-live");
            while_window_open(window, [&] { ps2::iop::live::start(cache); });
        }
    }
    register_generated_code();
    register_generated_vu();
    // Live EE translation runs new x86-64 blocks while a worker compiles the library.
    // On in a window, off in headless runs unless PS2_EE_LIVE asks (a headless run is how
    // port.sh explores, and it wants the stop): PS2_EE_LIVE=1 (or a folder for the compiled libraries), PS2_EE_LIVE=0 switches it off.
    // The libraries go next to the game like the vector programs'; entries.txt and overlays\ of the game folder get what was found.
    {
        const std::string setting = ps2::os::env("PS2_EE_LIVE");
        if (setting != "0" && setting != "off" && (window || !setting.empty() || use_self_bundle)) {
            std::string cache = setting.empty() || setting == "1" || setting == "on" ? ps2::os::utf8(data_dir / "ee-live") : setting;
            if (use_self_bundle && (setting.empty() || setting == "1" || setting == "on")) {
                const std::string packed = ps2::disc::ensure_bundle_live_cache("ee-live");  // libraries packed with the game
                if (!packed.empty()) cache = packed;
            }
            // A packed game has no game folder: nothing to write entries.txt and overlays into
            while_window_open(window, [&] {
                if (use_self_bundle) ps2::ee::live::start(disc_elf, cache, std::string());
                else if (from_disc) ps2::ee::live::start(disc_elf, cache, ps2::os::utf8(game_dir));
                else ps2::ee::live::start(program_location, cache, ps2::os::utf8(game_dir));
            });
        }
    }
#ifdef PS2_NETPLAY
    ps2::host::NetplaySession netplay;
    std::string netplay_over;  // why a session that was running ended
#endif
    // Everything up to the first frame. With netplay it asks and shows things in the window, so there run_window calls it on the window's
    // thread, before the game has one of its own.
    bool loaded_already = false;
    const auto load = [&]() -> int {
        loaded_already = true;
        std::uint32_t entry = 0;
        const bool loaded = from_disc ? ps2::load_elf(disc_elf, entry) : ps2::load_elf(program, entry);
        if (!loaded) {
            std::fprintf(stderr, "cannot load %s\n", program.c_str());
            return 1;
        }
        // Segments are in EE RAM and live analysis owns its ELF bytes; release the host boot buffer.
        std::vector<std::uint8_t>().swap(disc_elf);
        ps2::boot(entry, args);
        if (load_path == "newest") {  // the newest quick save (F5) of this game
            load_path = ps2::quick_newest_state();
            if (load_path.empty()) std::fprintf(stderr, "[state] there is no quick save yet: starting from the beginning\n");
        }
        if (!load_path.empty() && !ps2::load_state(load_path)) return 1;
        ps2::g_options.load_state_path = load_path;
#ifdef PS2_NETPLAY
        if (netplay_requested) {
            netplay.set_delay(netplay_delay);
            std::string why;
            const std::string room_title = ps2::os::env("PS2_WINDOW_TITLE").empty() ? netplay_game_id : ps2::os::env("PS2_WINDOW_TITLE");
            const auto role = netplay_host ? ps2::host::NetplaySession::Role::Host : ps2::host::NetplaySession::Role::Client;
            ps2::host::LobbyWays ways;
            ways.list = netplay_lobby_advertise || !netplay_room.empty();
            ways.room = netplay_room;
            ways.build = ps2::host::g_lobby_start.build;
            const bool search = netplay_connect.size() == 64 && netplay_room.empty();  // only a PeerId: the local network and the DHT
            ways.dht = netplay_dht || (search && !netplay_asked);                      // (asked for just below, or it is in the log)
#ifdef PS2_WINDOW
            if (!netplay_asked && (netplay_lobby_advertise || netplay_connect.size() == 64) &&
                !approve_netplay(netplay_host ? std::string("Host this game?\nIt is shown in a public list. Whoever joins can see your IP address.\n") + ps2::host::kNetplayHostCard :
                                 search       ? std::string("Look for this player?\nThis puts your IP address on a public network (DHT)\nand on your local one.\n") + ps2::host::kNetplayJoinCard :
                                                std::string("Join this game?\nThe host can see your IP address.\n") + ps2::host::kNetplayJoinCard)) {
                std::fprintf(stderr, "[netplay] declined: the game ends\n");
                return 1;
            }
            ways.ask_dht = [] {
                return approve_netplay("This game cannot be put into the list of games at the moment.\nUse the old way? This puts your IP address on a public network (DHT),\nwhere other players can see it.");
            };
            ways.say = [](const std::string &text) { netplay_waits(text); };
#else
            ways.ask_dht = [] {
                std::fprintf(stderr, "[netplay] others can see your IP address: this game cannot be put into the list of games at the moment, so this uses a public network (DHT)\n");
                return true;
            };
            ways.say = [](const std::string &text) { std::fprintf(stderr, "[netplay] %s\n", text.c_str()); };
#endif
            netplay.set_ways(std::move(ways));
#ifdef PS2_WINDOW
            netplay_waits(netplay_host ? "Waiting for player 2" : "Connecting to the host");
#endif
            // The reason in the window as well: without a console (Steam Deck) the game would only be gone.
            const auto ended = [](const std::string &reason) {
                std::fprintf(stderr, "[netplay] %s\n", reason.c_str());
#ifdef PS2_WINDOW
                netplay_ended(reason);
#endif
            };
            if (!netplay.open(role, netplay_connect, netplay_port, ps2::host::g_lobby_start.pal, netplay_rollback,
                              ps2::g_options.rtc_epoch, why, netplay_host && netplay_lobby_advertise, ps2::g_options.netplay_cancel_wait,
                              ps2::g_options.keep_alive, netplay_game_id, room_title)) {
                ended(why);
                return 1;
            }
            ps2::g_options.rtc_epoch = netplay.rtc_epoch();
            ps2::g_options.netplay_player = netplay.local_player();
            // The host's memory card counts for both. The joining player's game gets it in memory, before anything is compared or runs.
            {
                std::vector<std::uint8_t> card;
                bool present = false;
                if (netplay_host) {
                    present = ps2::memory_card_image(card, true);
                    netplay.set_card(present, card);
                } else if (!netplay.receive_card(present, card, why)) {
                    ended(why);
                    return 1;
                } else if (!ps2::iop::sio2::use_host_card(std::move(card), present)) {
                    ended("could not use the host's memory card");
                    return 1;
                }
            }
            // What both games must have in common, each part by itself, so that the message can name the one that differs. First the version
            // the program was built from (one that does not know it says 0, which is never a difference).
            std::uint64_t build = 0;
            if (const std::string &version = ps2::host::g_lobby_start.build; version != ps2::host::kUnknownBuild) build = std::strtoull(version.c_str(), nullptr, 16);
            std::vector<ps2::NetplayPart> parts{{"build", build}};
            if (!ps2::netplay_start_parts(parts)) {
                ended("could not capture the initial machine state");
                return 1;
            }
            if (!netplay.verify_initial_state(parts, why)) {  // the host stays in here until a player with the same start has come
                ended(why);
                return 1;
            }
            ps2::g_options.netplay_rollback_frames = netplay.rollback_frames();
#ifdef PS2_WINDOW
            netplay_waits("");
#endif
            const auto over = [&netplay_over](const std::string &reason) {
                std::fprintf(stderr, "[netplay] %s\n", reason.c_str());
                netplay_over = reason;
                return false;
            };
            if (netplay.delay()) {
                ps2::g_options.netplay_turn = [&netplay, over](std::uint64_t frame, const std::vector<ps2::NetplayPart> &parts, ps2::NetplayPad &local, ps2::NetplayPad &remote) {
                    std::string error;
                    return netplay.turn(frame, parts, local, remote, error) || over(error);
                };
                std::fprintf(stderr, "[netplay] you are player %d\n", ps2::g_options.netplay_player);
                return 0;
            }
            ps2::g_options.netplay_confirm = [&netplay, over](auto first, auto last, bool &changed) {
                std::string error;
                return netplay.confirm(first, last, changed, error) || over(error);
            };
            ps2::g_options.netplay_check = [&netplay, over](std::uint64_t frame, const std::vector<ps2::NetplayPart> &parts) {
                std::string error;
                return netplay.check(frame, parts, error) || over(error);
            };
            ps2::g_options.netplay_frame = [&netplay, over](std::uint64_t frame, bool replay, ps2::NetplayPad &local,
                                                       ps2::NetplayPad &remote, std::uint64_t &rollback_from) {
                std::string error;
                return netplay.frame(frame, replay, local, remote, rollback_from, error) || over(error);
            };
            std::fprintf(stderr, "[netplay] you are player %d\n", ps2::g_options.netplay_player);
        }
#endif
        return 0;
    };
    const auto emulate = [&]() -> int {
        ps2::crash::enter_thread(ps2::crash::Thread::Game);  // the emulation thread (named again in ps2::run, the same name)
        ps2::crash::test_here("emu");
        if (!loaded_already)
            if (const int failed = load()) return failed;
        // Recording and replay are mutually exclusive with rollback netplay: frame input is exchanged live instead.
        const bool replaying = !ps2::g_options.replay_path.empty();
        ps2::g_options.auto_record = !netplay_requested && window && !no_record && !replaying && ps2::os::env("PS2_RECORD") != "0";
        if (replaying) {
            if (!ps2::replay_begin()) return 5;
        } else if (!netplay_requested) {
            ps2::record_begin_run();
        }
#ifdef PS2_PROFILE
        const char *profile = std::getenv("PS2_PROFILE");
        const char *profile_from = std::getenv("PS2_PROFILE_FROM");
        if (profile) start_profile(profile_from ? std::strtoull(profile_from, nullptr, 10) : 0);
#endif
        // run() ends however the game ends: the window was closed, --frames was reached, the program quit or stopped (halt)
        const int result = ps2::run();
        ps2::g_options.netplay_frame = {};
        ps2::g_options.netplay_confirm = {};
        ps2::g_options.netplay_check = {};
        ps2::g_options.netplay_turn = {};
#ifdef PS2_PROFILE
        if (profile) write_profile(profile);
#endif
        ps2::flush_memory_card();  // a save in the last 50 frames is not written by the usual timer yet
#ifdef PS2_NETPLAY
        std::string gone;
        netplay.close(ps2::graphics_gone(gone));  // so that the other player hears at once that this one has left, and why
#endif
        if (ps2::replay_active()) return ps2::replay_status();  // 0 same to the end, 3 another way, 4 the game ended early, 5 wrong start
        return result;
    };
#ifdef PS2_WINDOW
    if (window) {
        log_machine();
#ifdef PS2_NETPLAY
        if (netplay_requested)
            return ps2::os::end_of_run(run_window(emulate, load, [&] { if (!netplay_over.empty()) netplay_ended(netplay_over); }));
#endif
        return ps2::os::end_of_run(run_window(emulate));
    }
#endif
    // PS2_THREADS=1: a headless run with the three threads of a window run (emulation, vector units, drawing) so that replays and
    // tests can cover the path a player's window takes (docs/sh2.md).
    if (!ps2::g_options.run_ahead && ps2::os::env("PS2_THREADS") == "1") {
        log_machine();
        return run_threads_headless(emulate);
    }
    const int result = emulate();
#ifdef PS2_GS_PCSX2
    ps2::gs::close_backend();  // PCSX2's renderer lets go of its device before the live translations are stopped
#endif
    // Short, headless cache tests need the completed library on disk after gameplay ends.
    if (ps2::os::env("PS2_EE_LIVE_DRAIN") == "1") ps2::ee::live::drain_misses();
    return ps2::os::end_of_run(result);
}
