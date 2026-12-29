// Every F9 problem report has its picture (runtime/src/quick_keys.inc, take_picture), or info.txt says why there is none. No game needed:
// ninja ps2reportpicturetest.
//
// The frame is the one of a window run: the emulation thread posts a picture and waits for the frame's time, then looks for a key and serves
// it; the main thread draws. A key pressed in that wait comes after the picture was shown, which left the report without one. A made-up
// renderer whose picture has the number of its vertical blank as its colour says which picture a report got. The program runs itself
// once per case, since a renderer and the threads are chosen once.
#include "../runtime/src/system.cpp"

using namespace ps2;

static std::atomic<std::uint32_t> g_vsyncs{0};
static std::atomic<int> g_read_ms{0};
static std::uint64_t g_shown_pmode = 0;
static int g_failed = 0;

static void check(bool ok, const char *what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++g_failed;
}

static const gs::Backend &fake() {
    static gs::Backend b{};
    b.name = "fake";
    b.open = [](const gs::BackendOptions &) { return true; };
    b.transfer = [](int, const std::uint8_t *, std::uint32_t) {};
    b.end_packet = [](int) {};
    b.gif_reset = [] {};
    b.reset = [](bool) {};
    b.vsync = [](const gs::PrivRegs &regs) { g_shown_pmode = regs.pmode, ++g_vsyncs; };
    b.read_image = [](std::uint8_t *, std::uint32_t) {};
    b.trip_save = [](std::uint32_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint32_t) { return false; };
    b.trip_restore = [](std::uint32_t, int, std::uint32_t) { return false; };
    b.trip_read = [](std::uint32_t, std::uint8_t *, std::uint32_t) { return false; };
    b.transfer_registers = [](std::uint64_t &, std::uint64_t &, std::uint64_t &) {};
    b.picture = [](std::vector<std::uint32_t> &rgba, std::uint32_t &w, std::uint32_t &h) {
        std::this_thread::sleep_for(std::chrono::milliseconds(g_read_ms.load()));
        if (!(g_shown_pmode & 3)) return false;
        w = 8, h = 4;
        rgba.assign(w * h, 0xFF000000u | g_vsyncs.load());
        return true;
    };
    b.set_window = [](int, void *, std::uint64_t, void *, std::uint32_t, std::uint32_t) { return false; };
    b.resize_window = [](std::uint32_t, std::uint32_t) {};
    b.present_again = [] {};
    b.overlay = [](const std::uint32_t *, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {};
    b.max_scale = 1;
    b.set_scale = [](std::uint32_t) { return 1u; };
    b.set_widescreen = [](bool) {};
    b.wait_idle = [] {};
    b.load = [](const gs::State &, const std::uint8_t *, const gs::Extras &) {};
    b.save = [](gs::State &, std::uint8_t *, gs::Extras &) { return true; };
    b.load_paths = [](const gs::PathState (&)[4]) {};
    b.stats = [] { return gs::BackendStats{}; };
    b.busy_ms = [] { return 0.0; };
    b.close = [] {};
    return b;
}

struct Report {
    int folders = 0;
    bool picture = false;
    std::uint32_t colour = 0;  // of the first pixel
    std::string info;
};

// the newest report; it is removed, so the next one is alone again
static Report take_report() {
    quick::worker().drain(20000);
    Report r;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(quick::reports_dir(), error)) {
        ++r.folders;
        std::vector<std::uint8_t> bytes;
        if (quick::read_whole(entry.path() / "picture.png", bytes) && bytes.size() > 52) {
            r.picture = true;  // signature 8, IHDR 25, IDAT's length and name 8, zlib 2, stored block 5, filter 1 (make_png)
            r.colour = bytes[49] | bytes[50] << 8 | bytes[51] << 16;
        }
        if (quick::read_whole(entry.path() / "info.txt", bytes)) r.info.assign(bytes.begin(), bytes.end());
    }
    std::filesystem::remove_all(quick::reports_dir(), error);
    return r;
}

enum class Key { none, before_picture, after_picture };

static void frame(bool threads, Key press) {
    ++g_frames;
    if (press == Key::before_picture) quick_request(QuickKey::report);
    if (threads) post_present();
    else present_frame();
    std::this_thread::sleep_for(std::chrono::milliseconds(threads ? 40 : 1));  // the wait for the frame's time: the picture is shown in it
    if (press == Key::after_picture) quick_request(QuickKey::report);
    gs::vblank(true);
    if (quick::vblank_tick()) quick::service();
}

static double timed_frame(bool threads, Key press) {
    const auto start = std::chrono::steady_clock::now();
    frame(threads, press);
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

static void display_on(bool on) { gs::write_privileged(0x12000000, on ? 2 : 0); }

static void frames(bool threads, bool made_up) {
    // circuit 2 shows 640 x 224 from the start of the memory, 32 bits a pixel; its first pixel is 0x332211
    gs::write_privileged(0x12000090, 10u << 9);
    gs::write_privileged(0x120000A0, (223ull << 44) | (2559ull << 32) | (3ull << 23));
    if (!made_up) gs::write_pixel(0, 0, 10, 0, 0, 0x80332211u);
    display_on(true);
    for (int i = 0; i < 3; ++i) frame(threads, Key::none);

    const auto expect = [&](const char *what, Key press) {
        const std::uint32_t before = g_vsyncs;
        frame(threads, press);
        const Report r = take_report();
        std::printf("  %s: %d report, picture %d, colour %X, blanks %u to %u\n", what, r.folders, r.picture, r.colour, before, g_vsyncs.load());
        check(r.folders == 1 && r.picture, what);
        check(r.colour == (made_up ? before + 1 : 0x332211u), "  it is the picture on the screen");
        if (made_up) check(g_vsyncs == before + 1, "  the report made no picture of its own");
    };
    for (int i = 0; i < 5; ++i) {
        expect("F9 after the picture was shown", Key::after_picture);
        frame(threads, Key::none);
        expect("F9 before the picture is shown", Key::before_picture);
    }

    display_on(false);
    frame(threads, Key::none);
    frame(threads, Key::after_picture);
    Report r = take_report();
    check(r.folders == 1 && !r.picture && r.info.find("(no picture: the game had the display switched off") != std::string::npos, "display off: info.txt says so");
    display_on(true);
    frame(threads, Key::none);

    if (threads && made_up) {
        g_read_ms = 3500;
        const double ms = timed_frame(threads, Key::after_picture);
        g_read_ms = 0;
        r = take_report();
        std::printf("  a read-back that takes 3.5 s: the frame took %.0f ms\n", ms);
        check(r.folders == 1 && !r.picture && r.info.find("(no picture: the drawing thread did not answer") != std::string::npos, "a stuck driver: info.txt says so");
        check(ms < 3300, "  and the game goes on before the driver answers");
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        frame(threads, Key::none);
        expect("F9 after that", Key::after_picture);
    }
}

static int run_case(const std::string &which) {
    const bool threads = which.find("-one") == std::string::npos, made_up = which.rfind("fake", 0) == 0;
    const auto folder = std::filesystem::temp_directory_path() / ("ps2-report-picture-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(folder);
    g_options.quick_dir = os::utf8(folder);
    if (made_up) gs::offer(fake());
    gs::init();
    gs::reset();
    if (!threads) {
        frames(false, made_up);
    } else {
        start_render_thread();
        std::atomic<bool> done{false}, hang{false};
        std::thread emulation([&] {
            frames(true, made_up);
            hang = true;  // the game stands still from here on: the window writes the report
            while (hang) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            done = true;
            wake_render_thread();
        });
        while (!done) {
            if (hang) {
                while (gs::render_pending(quick::on_present, 8.0) != Rendered::idle) {}
                quick::report(true);
                const Report r = take_report();
                check(r.folders == 1 && r.picture && r.colour == (made_up ? g_vsyncs.load() : 0x332211u), "the emergency report has the last picture");
                hang = false;
            }
            if (render_pending(false, nullptr, nullptr, 8.0) == Rendered::idle) wait_render_work(4);
        }
        emulation.join();
    }
    quick::finish();
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    std::printf("%s: %d failed\n", which.c_str(), g_failed);
    std::fflush(nullptr);
    std::_Exit(g_failed ? 1 : 0);
}

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1) return run_case(argv[1]);
    int failed = 0;
    for (const std::string which : {"fake", "fake-one", "software", "software-one"}) {
#ifdef _WIN32
        _putenv_s("PS2_GS", which.rfind("fake", 0) == 0 ? "fake" : "software");
        const std::string command = "\"\"" + std::string(argv[0]) + "\" " + which + " 2>nul\"";
#else
        setenv("PS2_GS", which.rfind("fake", 0) == 0 ? "fake" : "software", 1);
        const std::string command = "\"" + std::string(argv[0]) + "\" " + which + " 2>/dev/null";
#endif
        if (std::system(command.c_str()) != 0) ++failed;
    }
    std::printf("report picture: %d of 4 cases failed\n", failed);
    return failed ? 1 : 0;
}
