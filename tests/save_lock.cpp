// No game data, no compiler: a save must not fail because the game starts a compiler, or because another program looks at the new file.
//
// The runner starts compilers while the game plays. A save is written to "<file>.tmp" and then renamed. A compiler that was started while the
// .tmp file was open used to get that file too (Windows gives a child every inheritable file) and held it until it ended, so the rename
// failed. This program is its own slow "compiler": it is started through the runner's own code (live::compile_and_link), says something on
// both outputs, reads its input to the end, and stays for a while. Checked: the rename succeeds while it still runs; its log and its input are as
// before; a file that another program holds for a moment is replaced all the same; and a memory card that could not be put in its place
// at the end of a run is there on the next start. Build: ninja ps2savelocktest, run ps2savelocktest [work folder].
#include "iop/sio2.hpp"
#include "live_build.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
namespace fs = std::filesystem;
namespace os = ps2::os;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;

constexpr std::size_t kCardBytes = 16384 * 528, kMarkerAt = 4000 * 528;
const char kMarker[] = "ps2-native-recomp card flush test, frame ";
const char kWatched[] = "PS2_SAVE_LOCK_WATCHED", kStay[] = "PS2_SAVE_LOCK_STAY";

int failed = 0, checks = 0;
bool check(bool ok, const std::string &message) {
    ++checks;
    if (!ok) {
        ++failed;
        std::fprintf(stderr, "FAIL: %s\n", message.c_str());
    }
    return ok;
}

Bytes read_file(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
std::string read_text(const fs::path &p) {
    const Bytes b = read_file(p);
    return std::string(b.begin(), b.end());
}
void write_file(const fs::path &p, const Bytes &data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
}
std::size_t count(const std::string &text, const std::string &what) {
    std::size_t n = 0;
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}
double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }

// ---- the slow "compiler"

// The two compilers run at the same time and write to one log. A line goes out in one write: the C streams may write it letter by letter,
// and the letters of the two would mix.
void say(int fd, const std::string &line) {
#ifdef _WIN32
    _write(fd, line.data(), static_cast<unsigned>(line.size()));
#else
    [[maybe_unused]] const auto written = write(fd, line.data(), line.size());
#endif
}

int compiler(int argc, char **argv) {
    std::string output;
    for (int i = 1; i + 1 < argc; ++i)
        if (!std::strcmp(argv[i], "-o")) output = argv[i + 1];
    const bool links = argc > 1 && !std::strcmp(argv[1], "-shared");
#ifndef _WIN32
    // An open file does not stop a rename here, so the child looks for the file among its own.
    struct stat want {}, have {};
    if (const std::string watched = os::env(kWatched); !watched.empty() && stat(watched.c_str(), &want) == 0)
        for (int fd = 3; fd < 256; ++fd)
            if (fstat(fd, &have) == 0 && have.st_ino == want.st_ino && have.st_dev == want.st_dev) say(1, "holds the save\n");
#endif
    std::size_t got = 0;
    char part[256];
    while (const std::size_t n = std::fread(part, 1, sizeof part, stdin)) got += n;
    const std::string who = links ? "linker" : "compiler";
    say(1, who + " on standard output, " + std::to_string(got) + " bytes of input\n");
    say(2, who + " on standard error\n");
    write_file(output + ".started", Bytes(1, 1));
    if (!links) std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(os::env(kStay).c_str())));
    write_file(output, Bytes(1, 2));
    return 0;
}

fs::path g_self, g_work;
int g_case = 0;
fs::path fresh_folder() {
    const fs::path dir = g_work / ("case" + std::to_string(++g_case));
    std::error_code error;
    fs::remove_all(dir, error);
    fs::create_directories(dir);
    return dir;
}

template <class Open, class Close>
void compiler_case(const std::string &what, bool closed_on_exec, Open open, Close close) {
    const fs::path dir = fresh_folder(), target = dir / "game.p2s", temp = dir / "game.p2s.tmp";
    write_file(target, Bytes(1000, 1));
    auto file = open(temp);
    os::set_env(kWatched, os::utf8(temp));

    ps2::live::Job job;
    job.sources = {dir / "one.cpp", dir / "two.cpp"};
    job.include_dir = job.work = dir;
    job.library = dir / "library.out";
    job.compiler = g_self;
    std::string said;
    job.say = [&](const std::string &text) { said += text + "\n"; };
    std::atomic<bool> done{false}, built{false};
    ps2::live::Timing timing;
    std::thread builder([&] {
        built = ps2::live::compile_and_link(job, timing);
        done = true;
    });
    const auto began = std::chrono::steady_clock::now();
    while (!(fs::exists(dir / "one.o.started") && fs::exists(dir / "two.o.started")) && !done && ms_since(began) < 60000) std::this_thread::sleep_for(5ms);
    close(file);
    std::error_code error;
    fs::rename(temp, target, error);  // one plain try: nothing may hold the file at all
    const bool still_running = !done;
    check(still_running, what + ": the compilers were still running when the file was renamed");
    check(!error, what + ": the finished file takes the old one's place while they run (" + error.message() + ")");
    builder.join();
    check(built && said.empty(), what + ": both compilers and the linker ran and ended normally " + said);
    const std::string log = read_text(dir / "log.txt");
    check(count(log, "compiler on standard output, 0 bytes of input") == 2 && count(log, "compiler on standard error") == 2, what + ": the log has both outputs of both compilers, and their input was empty");
    check(count(log, "linker on standard output, 0 bytes of input") == 1 && count(log, "linker on standard error") == 1, what + ": the log has both outputs of the linker");
    if (closed_on_exec) check(count(log, "holds the save") == 0, what + ": no compiler got the open file");
}

void compiler_cases() {
    os::set_env(kStay, "1500");
    const auto close = [](std::FILE *f) { std::fclose(f); };
    compiler_case("a file of os::open", true, [](const fs::path &p) {
        std::FILE *f = os::open(os::utf8(p), "wb");
        std::fwrite("new", 1, 3, f);
        return f;
    }, close);
#ifdef _WIN32
    compiler_case("a file opened without os::open", false, [](const fs::path &p) { return _wfopen(p.c_str(), L"wb"); }, close);
#endif
}

#ifdef _WIN32
// Another program that reads the file and does not let anybody rename or delete it.
struct Holder {
    HANDLE handle;
    explicit Holder(const fs::path &p) : handle(CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr)) {}
    void release() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
    }
    ~Holder() { release(); }
};

void other_program_cases() {
    const Bytes before(1000, 1), next(2000, 2);
    std::string why;
    for (const char *held : {"game.p2s", "game.p2s.new"}) {
        const fs::path dir = fresh_folder(), target = dir / "game.p2s", made = dir / "game.p2s.new";
        write_file(target, before);
        write_file(made, next);
        Holder holder(dir / held);
        check(holder.handle != INVALID_HANDLE_VALUE, "held for a moment: the file is held");
        std::thread later([&] { std::this_thread::sleep_for(200ms); holder.release(); });
        check(os::move_replacing(os::utf8(made), os::utf8(target), &why), std::string("held for a moment, ") + held + ": the move succeeds once it is free (" + why + ")");
        later.join();
        check(read_file(target) == next, std::string("held for a moment, ") + held + ": the new file is in place");
    }
    const fs::path dir = fresh_folder(), target = dir / "game.p2s";
    write_file(target, before);
    {
        Holder holder(target);
        auto began = std::chrono::steady_clock::now();
        write_file(dir / "made", next);
        check(!os::move_replacing(os::utf8(dir / "made"), os::utf8(target), &why) && !why.empty(), "held for good: the move gives up and says why");
        const double one = ms_since(began);
        check(one >= 400 && one < 5000, "held for good: it gives up after about half a second (" + std::to_string(one) + " ms)");
        check(!os::replace_file(os::utf8(target), next.data(), next.size(), &why), "held for good: replace_file fails too");
        check(!fs::exists(dir / "game.p2s.tmp"), "held for good: replace_file leaves nothing behind when nobody asked for it");
    }
    check(read_file(target) == before, "held for good: the old file is whole");
    auto began = std::chrono::steady_clock::now();
    check(!os::move_replacing(os::utf8(dir / "not there"), os::utf8(target), &why) && ms_since(began) < 300, "another error is not tried again");
}
#endif

// ---- the memory card

// A blank card with one page of its own, `seed`, so that two cards are never the same.
Bytes card(std::uint8_t seed, bool marked = false) {
    Bytes c(kCardBytes, 0xFF);
    const auto page = [&](std::size_t at, const void *data, std::size_t size) {
        std::memset(c.data() + at, seed, 512);
        std::memcpy(c.data() + at, data, size);
        ps2::iop::sio2::page_ecc(c.data() + at, c.data() + at + 512);
    };
    page(10 * 528, &seed, 1);
    if (marked) page(kMarkerAt, kMarker, sizeof kMarker);
    return c;
}
bool marked(const Bytes &c) { return c.size() == kCardBytes && !std::memcmp(c.data() + kMarkerAt, kMarker, sizeof kMarker - 1); }

// One run of a game in a process of its own (the card is loaded once per run). "save": the game changes the card and the run ends at once;
// "look": it only starts and ends. What it logged comes back in `log`.
int run(const char *mode, const fs::path &file, std::string &log) {
    const fs::path out = file.parent_path() / "run.log";
    std::string command = "\"" + os::utf8(g_self) + "\" " + mode + " \"" + os::utf8(file) + "\" 2> \"" + os::utf8(out) + "\"";
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    const int code = std::system(command.c_str());
    log = read_text(out);
    return code;
}
int run_card(const std::string &mode, const std::string &file) {
    ps2::g_options.memcard_path = file;
    if (mode == "save") os::set_env("PS2_TEST_CARD_DIRTY", "0");
    ps2::iop::sio2::reset();
    ps2::iop::sio2::flush_cards();
    ps2::flush_memory_card(false);
    return 0;
}
std::size_t backups_like(const fs::path &dir, const Bytes &want) {
    std::size_t n = 0;
    std::error_code error;
    for (fs::directory_iterator it(dir / "card.backups", error), end; !error && it != end; it.increment(error)) n += read_file(it->path()) == want;
    return n;
}

void card_cases() {
    const auto now = fs::file_time_type::clock::now();
    std::string log;
#ifdef _WIN32
    {
        const fs::path dir = fresh_folder(), file = dir / "card.ps2", temp = dir / "card.ps2.tmp";
        const Bytes before = card(1);
        write_file(file, before);
        {
            Holder backup_program(file);
            check(run("save", file, log) == 0, "card held at the end: the run ended normally");
            check(read_file(file) == before, "card held at the end: the old card is whole");
            check(marked(read_file(temp)), "card held at the end: the finished new card stays beside it");
            check(count(log, "the next start") == 1, "card held at the end: the log says so once");
            check(run("look", file, log) == 0 && marked(read_file(temp)) && read_file(file) == before, "card held on the next start too: nothing is lost");
        }
        check(run("look", file, log) == 0 && marked(read_file(file)), "card held at the end: the next start takes the new card");
        check(!fs::exists(temp), "card held at the end: nothing is left over then");
        check(backups_like(dir, before) == 1, "card held at the end: the old card is among the backups, once");
    }
#endif
    {
        const fs::path dir = fresh_folder(), file = dir / "card.ps2", temp = dir / "card.ps2.tmp";
        const Bytes before = card(2), newer = card(2, true);
        write_file(file, before);
        write_file(temp, newer);
        fs::last_write_time(file, now - 1min);
        check(run("look", file, log) == 0 && read_file(file) == newer && !fs::exists(temp), "a finished newer card: the next start takes it");
        check(backups_like(dir, before) == 1, "a finished newer card: the old one is among the backups");
        check(run("save", file, log) == 0 && backups_like(dir, newer) == 1, "a finished newer card: it is itself copied before it is replaced");
    }
    {
        const fs::path dir = fresh_folder(), file = dir / "card.ps2", temp = dir / "card.ps2.tmp";
        write_file(temp, card(3, true));
        check(run("look", file, log) == 0 && read_file(file) == card(3, true), "the very first save of a card: the next start takes it");
    }
    {
        const fs::path dir = fresh_folder(), file = dir / "card.ps2", temp = dir / "card.ps2.tmp";
        write_file(file, card(4));
        write_file(temp, card(5, true));
        fs::last_write_time(temp, now - 60min);
        check(run("look", file, log) == 0 && read_file(file) == card(4), "a leftover older than the card is not taken");
    }
    {
        const fs::path dir = fresh_folder(), file = dir / "card.ps2", temp = dir / "card.ps2.tmp";
        write_file(file, card(6));
        fs::last_write_time(file, now - 1min);
        Bytes half = card(7, true);
        half.resize(kCardBytes / 2);
        write_file(temp, half);
        check(run("look", file, log) == 0 && read_file(file) == card(6), "a card cut short is not taken");
        half.resize(kCardBytes, 0);
        write_file(temp, half);
        check(run("look", file, log) == 0 && read_file(file) == card(6), "a card whose second half is zeros is not taken");
    }
}

}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i)
        if (!std::strcmp(argv[i], "-c") || !std::strcmp(argv[i], "-shared")) return compiler(argc, argv);
    if (argc == 3) return run_card(argv[1], argv[2]);
    g_self = fs::absolute(argv[0]);
#ifdef _WIN32
    if (!g_self.has_extension()) g_self += ".exe";
#endif
    const bool own = argc < 2;
    g_work = own ? fs::temp_directory_path() / ("ps2-save-lock-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())) : fs::absolute(argv[1]);
    compiler_cases();
#ifdef _WIN32
    other_program_cases();
#endif
    card_cases();
    std::error_code error;
    if (own) fs::remove_all(g_work, error);
    std::printf("save lock: %d failed (%d checks)\n", failed, checks);
    return failed ? 1 : 0;
}
