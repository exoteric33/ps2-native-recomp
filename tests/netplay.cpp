#include "netplay.hpp"
#include "netplay_args.hpp"
#include "lobby.hpp"

#include <librats/node/node.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

namespace {
void set_data_dir(const std::string &path) {
#ifdef _WIN32
    _putenv_s("PS2_NETPLAY_DATA_DIR", path.c_str());
#else
    setenv("PS2_NETPLAY_DATA_DIR", path.c_str(), 1);
#endif
}
int fail(const char *message, const std::string &host_error = {}, const std::string &client_error = {}) {
    std::fprintf(stderr, "[netplay test] %s", message);
    if (!host_error.empty()) std::fprintf(stderr, " (host: %s)", host_error.c_str());
    if (!client_error.empty()) std::fprintf(stderr, " (client: %s)", client_error.c_str());
    std::fputc('\n', stderr);
    return 1;
}
}  // namespace

// 60 frames with rollback, the slow side with two pauses; the difference at the end must be found.
bool play_rollback(ps2::host::NetplaySession &s, bool slow, std::string &error) {
    ps2::NetplayPad local, remote;
    std::uint64_t from;
    for (unsigned first = 1; first <= 60; first += 4) {
        if (slow && (first == 5 || first == 29))
            std::this_thread::sleep_for(std::chrono::milliseconds(first == 5 ? 500 : 1500));
        for (unsigned n = first; n < first + 4; ++n) {
            local.buttons = n + (slow ? 100 : 0);
            if (!s.frame(n, false, local, remote, from, error)) return false;
        }
        bool changed = false;
        if (!s.confirm(first, first + 3, changed, error)) return false;
        for (unsigned n = first; n < first + 4; ++n) {
            if (!s.frame(n, true, local, remote, from, error) ||
                remote.buttons != n + (slow ? 0 : 100)) return false;
        }
        if (first == 17 && !s.check(20, 1234, error)) return false;
    }
    return !s.check(60, slow ? 42 : 43, error) && error.find("desync") != std::string::npos;
}

int direct_test(const std::filesystem::path &root) {
    using namespace ps2::host;
    static_assert(!NetplaySession::valid_epoch(UINT64_MAX) && !NetplaySession::valid_epoch(0));
    static_assert(NetplaySession::valid_epoch(1700000000));
    if (quote_windows_arg(L"") != L"\"\"" ||
        quote_windows_arg(LR"(C:\My Games\)") != LR"("C:\My Games\\")" ||
        quote_windows_arg(L"a\"b") != L"\"a\\\"b\"") return fail("Windows argument quoting");

    NetplaySession host, client;
    std::string he, ce;
    std::atomic<bool> waiting{true}, listening{false};
    constexpr std::uint16_t port = 38961;
    bool ok = false;
    std::thread accept([&] {
        ok = host.open(NetplaySession::Role::Host, "", port, false, 4, 1700000000, he, false,
                       [&] { return waiting.load(); }, [&] { listening = true; }, "TEST", "",
                       (root / "host").string());
        listening = true;
    });
    while (!listening) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const bool joined = client.open(NetplaySession::Role::Client, "127.0.0.1", port, false, 4, 0, ce,
                                    false, {}, {}, "TEST", "", (root / "client").string());
    if (!joined) waiting = false;
    accept.join();
    if (!ok || !joined || client.rtc_epoch() != 1700000000)
        return fail("direct handshake", he, ce);
    std::thread verify([&] { ok = host.verify_initial_state(1234, he); });
    const bool verified = client.verify_initial_state(1234, ce);
    verify.join();
    if (!ok || !verified) return fail("verification", he, ce);

    // Nobody is asked: the first one was let in and is player 2. A second one who comes now is not let in, and the game goes on (below).
    NetplaySession second;
    std::string se;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    if (host.local_player() != 1 || client.local_player() != 2) return fail("the first one to join is not player 2");
    if (second.open(NetplaySession::Role::Client, "127.0.0.1", port, false, 4, 0, se, false, [&] { return std::chrono::steady_clock::now() < until; },
                    {}, "TEST", "", (root / "second").string()))
        return fail("a second player was let into a full session");

    // Somebody else who is connected too, as anybody from the session list can be: junk must neither end the game nor be stored.
    librats::NodeConfig config;
    config.listen_port = 0;
    config.bind_address = "127.0.0.1";
    config.protocol = "ps2-native-recomp/netplay/2";
    config.data_dir = (root / "stranger").string();
    config.reactor_threads = 1;
    librats::Node stranger(config);
    if (!stranger.start()) return fail("the third party could not start");
    stranger.connect("127.0.0.1", port);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    const auto late = [&] { return std::chrono::steady_clock::now() > deadline; };
    while (stranger.peers().empty() && !late()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (stranger.peers().empty()) return fail("the third party could not connect");
    const auto target = stranger.peers().front().id;
    const std::vector<std::uint8_t> junk(36, 0x5A), big(1u << 20, 0x5A);
    const auto throw_at_host = [&](const std::vector<std::uint8_t> &bytes) {
        while (!stranger.send(target, "ps2-native-recomp/netplay-v1", librats::ByteView(bytes)) && !late())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    throw_at_host(big);
    for (int i = 0; i < 3000; ++i) throw_at_host(junk);
    if (late()) return fail("the third party could not send");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // until it has arrived

    std::thread fast([&] { ok = play_rollback(host, false, he); });
    const bool slow = play_rollback(client, true, ce);
    fast.join();
    if (!ok || !slow) return fail("confirmed input or hash mismatch handling", he, ce);
    std::puts("PASS: direct handshake without a question, a second player kept out, stalled peers, confirmed inputs, a third party's junk and desync detection");
    return 0;
}

// Two sessions on this PC that delay the buttons (--netplay-delay). `frames` at 60 a second; both sides must get the same two pads in every
// frame, each the sample its player gave `delay` frames before.
struct Pair {
    std::atomic<bool> waiting{true}, listening{false};  // the session asks them until it ends
    ps2::host::NetplaySession host, client;
    std::string he, ce;
    bool open(const std::filesystem::path &root, std::uint16_t port, std::uint32_t host_delay, std::uint32_t client_delay) {
        using ps2::host::NetplaySession;
        bool ok = false;
        host.set_delay(host_delay);
        client.set_delay(client_delay);
        std::thread accept([&] {
            ok = host.open(NetplaySession::Role::Host, "", port, false, 8, 1700000000, he, false, [&] { return waiting.load(); },
                           [&] { listening = true; }, "TEST", "", (root / "delay-host").string());
            listening = true;
        });
        while (!listening) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const bool joined = client.open(NetplaySession::Role::Client, "127.0.0.1", port, false, 8, 0, ce, false, {}, {}, "TEST", "",
                                        (root / "delay-client").string());
        if (!joined) waiting = false;
        accept.join();
        if (!ok || !joined) return false;
        std::thread verify([&] { ok = host.verify_initial_state(1234, he); });
        const bool verified = client.verify_initial_state(1234, ce);
        verify.join();
        return ok && verified;
    }
};
std::uint16_t pressed(int player, std::uint64_t frame) { return static_cast<std::uint16_t>((frame * 2654435761u >> 7) + player * 7919); }

struct Pace { double fps = 0, longest = 0; int late = 0; };
bool play_delayed(ps2::host::NetplaySession &s, int player, unsigned other_delay, unsigned frames, unsigned differs_at, Pace &pace, std::string &error, unsigned stops_at = 0) {
    using Clock = std::chrono::steady_clock;
    const auto period = std::chrono::microseconds(16683);
    const auto start = Clock::now();
    auto next = start, shown = start;
    const unsigned own_delay = s.delay();
    for (std::uint64_t n = 1; n <= frames; ++n) {
        ps2::NetplayPad local, remote;
        local.connected = true;
        local.buttons = pressed(player, n);
        if (!s.turn(n, differs_at && n >= differs_at ? n + player : n, local, remote, error)) return false;
        const std::uint16_t mine = n > own_delay ? pressed(player, n - own_delay) : 0, theirs = n > other_delay ? pressed(3 - player, n - other_delay) : 0;
        if (local.buttons != mine || remote.buttons != theirs || !local.connected || !remote.connected) {
            error = "wrong buttons in frame " + std::to_string(n);
            return false;
        }
        const auto now = Clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - shown).count();
        shown = now;
        if (n > 60) {
            pace.longest = std::max(pace.longest, ms);
            pace.late += ms > 25;
        }
        if (stops_at && n == stops_at) std::this_thread::sleep_for(std::chrono::seconds(1));
        next = std::max(next + period, now - period);
        std::this_thread::sleep_until(next);
    }
    pace.fps = frames / std::chrono::duration<double>(Clock::now() - start).count();
    return true;
}

int delay_test(const std::filesystem::path &root, unsigned frames, std::uint32_t delay, int port) {
    using ps2::host::NetplaySession;
    {
        Pair p;  // one takes frames back, the other delays: refused, and told why
        if (p.open(root, static_cast<std::uint16_t>(port), 0, 3)) return fail("a session with rollback let in a player with delay");
        if (p.ce.find("Both players need the same") == std::string::npos) return fail("the refused player is not told why", p.he, p.ce);
    }
    Pair p;
    if (!p.open(root, static_cast<std::uint16_t>(port + 1), delay, delay == NetplaySession::kAuto ? delay : delay + 1)) return fail("delay: no session", p.he, p.ce);
    const unsigned hd = p.host.delay(), cd = p.client.delay();
    Pace a, b;
    bool ok = false;
    std::thread other([&] { ok = play_delayed(p.host, 1, cd, frames, 0, a, p.he); });
    const bool mine = play_delayed(p.client, 2, hd, frames, 0, b, p.ce);
    other.join();
    if (!ok || !mine) return fail("delay: play", p.he, p.ce);
    std::printf("delay %u and %u frames: %.1f and %.1f frames a second, longest %.0f and %.0f ms, %d and %d of %u over 25 ms\n", hd, cd, a.fps, b.fps,
                a.longest, b.longest, a.late, b.late, frames - 60);
    {
        // the host closes the game: the other one hears it at once
        const auto from = std::chrono::steady_clock::now();
        p.host.close();
        ps2::NetplayPad local, remote;
        std::string why;
        std::uint64_t n = frames + 1;
        while (p.client.turn(n, 0, local, remote, why)) ++n;
        if (why.find("has left") == std::string::npos || std::chrono::steady_clock::now() - from > std::chrono::seconds(3))
            return fail("the other player is not told that this one left", {}, why);
    }
    {
        Pair s;  // the largest delay, and each side stands still for a second once: the other one waits, nothing else
        if (!s.open(root, static_cast<std::uint16_t>(port + 3), 8, 8)) return fail("delay: no third session", s.he, s.ce);
        Pace a8, b8;
        std::thread one([&] { ok = play_delayed(s.host, 1, 8, 240, 0, a8, s.he, 70); });
        const bool two = play_delayed(s.client, 2, 8, 240, 0, b8, s.ce, 150);
        one.join();
        if (!ok || !two) return fail("delay: a side that stands still for a second", s.he, s.ce);
    }
    Pair d;  // from frame 90 on the two machines differ
    if (!d.open(root, static_cast<std::uint16_t>(port + 2), 2, 2)) return fail("delay: no second session", d.he, d.ce);
    Pace unused;
    std::thread third([&] { ok = play_delayed(d.host, 1, 2, 400, 90, unused, d.he); });
    const bool found = !play_delayed(d.client, 2, 2, 400, 90, unused, d.ce);
    third.join();
    if (ok || !found || (d.he + d.ce).find("found at frame 120") == std::string::npos) return fail("delay: a difference is not found", d.he, d.ce);
    std::puts("PASS: delayed buttons, the same pads on both sides, a player who leaves, a difference between the machines");
    return 0;
}

// A machine that differs, the same one again, one that leaves, one that vanishes, one that says hello and then nothing, a crowd of messages, and then a right one: all in one session
// of the host. With delay the right one is somebody new; with rollback it is the first one again, once the host does not refuse them any more.
int next_player_test(const std::filesystem::path &root, std::uint16_t port, bool delayed) {
    using ps2::host::NetplaySession;
    using Clock = std::chrono::steady_clock;
    const char *way = delayed ? "next player, delay" : "next player, rollback";
    const auto bad = [&](const char *what, const std::string &h = {}, const std::string &c = {}) { return fail((std::string(way) + ": " + what).c_str(), h, c); };
    const auto dir = [&](const char *who) { return (root / (std::string(delayed ? "next-d-" : "next-r-") + who)).string(); };
    std::atomic<bool> go_on{true}, listening{false}, over{false}, ok{false};
    std::atomic<std::int64_t> longest{0};  // between two looks of the host's window at its events, in ms
    NetplaySession host;
    std::string he;
    host.set_delay(delayed ? NetplaySession::kAuto : 0);
    auto last = Clock::now();  // (the session asks its callbacks until it is closed, so they outlive the thread)
    const auto pump = [&] {
        const auto now = Clock::now();
        if (listening) longest = std::max<std::int64_t>(longest, std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count());
        last = now;
        listening = true;
    };
    std::thread hosting([&] {
        ok = host.open(NetplaySession::Role::Host, "", port, false, 6, 1700000000, he, false, [&] { return go_on.load(); }, pump, "TEST", "", dir("host")) &&
             host.verify_initial_state(1234, he);
        listening = over = true;
    });
    struct Join { std::thread &t; std::atomic<bool> &go_on; ~Join() { go_on = false; if (t.joinable()) t.join(); } } join{hosting, go_on};
    while (!listening) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto from = Clock::now();
    const auto seconds = [&] { return std::chrono::duration<double>(Clock::now() - from).count(); };
    // a player as the program has it; the reason why it ended is in `why`
    const auto comes = [&](NetplaySession &s, const char *who, std::uint64_t machine, std::uint32_t window, std::string &why) {
        s.set_delay(delayed ? 3 : 0);
        return s.open(NetplaySession::Role::Client, "127.0.0.1", port, false, window, 0, why, false, {}, {}, "TEST", "", dir(who)) &&
               s.rtc_epoch() == 1700000000 && s.verify_initial_state(machine, why);
    };
    const std::string differs = "do not start the same";
    for (int i = 0; i < 2; ++i) {  // compared, then refused without comparing: with the right machine it would be let in
        NetplaySession wrong;
        std::string why;
        if (comes(wrong, "wrong", i ? 1234 : 99, 2, why)) return bad(i ? "the player who was sent away came straight back in" : "a different machine was let in");
        if (why.find(differs) == std::string::npos) return bad("the one sent away is not told why", he, why);
        if (over) return bad("the host's session ended with the wrong player", he);
    }
    const double refused_at = seconds();

    {
        NetplaySession leaver;  // closes the game before both are compared
        std::string why;
        leaver.set_delay(delayed ? 3 : 0);
        if (!leaver.open(NetplaySession::Role::Client, "127.0.0.1", port, false, 2, 0, why, false, {}, {}, "TEST", "", dir("leaver")))
            return bad("the player who leaves did not get to the host", he, why);
    }
    librats::NodeConfig config;  // a bare connection that says hello, presses a button and is silent
    config.listen_port = 0;
    config.bind_address = "127.0.0.1";
    config.protocol = "ps2-native-recomp/netplay/2";
    config.data_dir = dir("silent");
    config.reactor_threads = 1;
    std::atomic<int> refusals{0}, welcomes{0};
    librats::Node silent(config);
    const char *channel = "ps2-native-recomp/netplay-v1";
    silent.on(channel, [&](const librats::Peer &, librats::ByteView bytes) {
        if (bytes.size() != 36) return;
        if (bytes.data()[8] == 5 && bytes.data()[35] == 6) ++refusals;
        if (bytes.data()[8] == 2) ++welcomes;
    });
    if (!silent.start()) return bad("the silent player could not start");
    config.data_dir = dir("vanishing");
    librats::Node vanishing(config);  // says hello and is gone without a word
    std::atomic<bool> welcomed{false};
    vanishing.on(channel, [&](const librats::Peer &, librats::ByteView bytes) { if (bytes.size() == 36 && bytes.data()[8] == 2) welcomed = true; });
    if (!vanishing.start()) return bad("the vanishing player could not start");
    vanishing.connect("127.0.0.1", port);
    silent.connect("127.0.0.1", port);
    const auto until = [&](double end, const auto &there) {
        while (!there() && seconds() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return there();
    };
    if (!until(refused_at + 10, [&] { return !silent.peers().empty(); })) return bad("the silent player could not connect");
    const auto target = silent.peers().front().id;
    std::vector<std::uint8_t> hello(36), press(16 + 17);
    for (auto *packet : {&hello, &press}) {
        std::memcpy(packet->data(), "PS2RNP02", 8);
        (*packet)[9] = 4;
    }
    hello[8] = 1;
    hello[10] = delayed;
    hello[15] = 2;  // a small window, which must not stay for the next player
    std::uint64_t game = 14695981039346656037ull;
    for (const char c : {'T', 'E', 'S', 'T'}) { game ^= static_cast<std::uint8_t>(c); game *= 1099511628211ull; }
    for (int i = 0; i < 8; ++i) hello[24 + i] = static_cast<std::uint8_t>(game >> (56 - 8 * i));
    press[8] = 6;
    press[10] = 1;
    press[16 + 7] = 1;             // frame 1
    press[16 + 8] = press[16 + 9] = 0xEE;
    if (!until(seconds() + 5, [&] { return !vanishing.peers().empty(); }) || !vanishing.send(target, channel, librats::ByteView(hello)) ||
        !until(seconds() + 5, [&] { return welcomed.load(); })) return bad("the host still waits for the player who left", he);
    vanishing.stop();
    const double hello_at = seconds();
    if (!until(hello_at + 5, [&] {  // asks again and again until it is its turn, as a real one does
            if (!welcomes) silent.send(target, channel, librats::ByteView(hello));
            return welcomes > 0;
        })) return bad("the host still waits for the player who vanished", he);
    silent.send(target, channel, librats::ByteView(press));
    if (!until(hello_at + 20, [&] { return refusals > 0; })) return bad("the host waits for the silent player for more than 20 s", he);
    const double waited = seconds() - hello_at;
    const int before = refusals;
    for (int i = 0; i < 5000; ++i) silent.send(target, channel, librats::ByteView(i % 5 ? press : hello));  // 1,000 hellos
    if (!until(seconds() + 5, [&] { return refusals > before; })) return bad("the silent player is not refused", he);
    if (over) return bad("the host's session ended with the silent player", he);

    if (!delayed) until(refused_at + 30.5, [] { return false; });
    NetplaySession right;
    std::string ce;
    const bool in = comes(right, delayed ? "right" : "wrong", 1234, 5, ce);
    if (!in) go_on = false;
    hosting.join();
    if (!in || !ok) return bad("the right player did not get in", he, ce);
    const double all = seconds();
    if (delayed ? host.delay() < 2 || host.delay() > 8 : host.rollback_frames() != 5 || right.rollback_frames() != 5)
        return bad("the session kept something of an earlier player");
    if (host.rtc_epoch() != 1700000000) return bad("the clock is another one");
    const long long pause = longest;  // until the game runs
    if (pause > 1000) return bad(("the host's window stood still for " + std::to_string(pause) + " ms").c_str());
    bool same = false, mine = false;
    if (delayed) {
        Pace a, b;
        const unsigned hd = host.delay(), cd = right.delay();
        std::thread other([&] { same = play_delayed(host, 1, cd, 120, 0, a, he); });
        mine = play_delayed(right, 2, hd, 120, 0, b, ce);
        other.join();
    } else {
        std::thread other([&] { same = play_rollback(host, false, he); });
        mine = play_rollback(right, true, ce);
        other.join();
    }
    if (!same || !mine) return bad("play with the right player", he, ce);
    std::printf("PASS: %s: two wrong tries, one who left, one who vanished, a silent player (%.1f s), %d answers to 1,000 hellos, the right one after %.1f s, longest pause of the window %lld ms\n",
                way, waited, refusals - before, all, pause);
    return 0;
}

int next_players_test(const std::filesystem::path &root, std::uint16_t port) {  // both ways to play at once: each waits half a minute
    int delayed = 0;
    std::thread one([&] { delayed = next_player_test(root, port, true); });
    const int rollback = next_player_test(root, static_cast<std::uint16_t>(port + 1), false);
    one.join();
    return delayed | rollback;
}

// Through the list of open games; tests/lobby_client.py starts both sides against a stand-in, tests/lobby_routers.py behind routers.
//   --list-host <game id> <machine> <seconds>     hosts until a player with the same machine has played 120 frames, or for so long
//   --list-join <peer> <room> <game id> <machine>
//   --list-browse <game id> <seconds> [dht]       what the menu would show, a line for every change
int list_test(char **argv) {
    using ps2::host::NetplaySession;
    using Clock = std::chrono::steady_clock;
    const std::string what = argv[1];
    const auto from = Clock::now();
    const auto passed = [&] { return std::chrono::duration<double>(Clock::now() - from).count(); };
    ps2::host::g_lobby_start.build = "63decf2d00";
    if (what == "--list-browse") {
        ps2::host::LobbyBrowser browser;
        std::string error, last;
        if (!browser.start(argv[2], false, error)) return fail("the browser did not start", error);
        double slowest = 0;
        while (passed() < std::atof(argv[3])) {
            const double before = passed();
            browser.poll();
            slowest = std::max(slowest, passed() - before);
            std::string now = "status " + browser.status() + (browser.list_fails() ? " [offer the DHT]" : "") + "\n";
            for (const auto &room : browser.rooms())
                now += "room " + (room.id.empty() ? "-" : room.id) + " " + room.address.substr(0, 8) + " " + room.game_id + (room.pal ? " PAL " : " NTSC ") +
                       (!room.compatible ? "other-game" : room.other_version ? "other-version" : room.in_progress ? "full" : "join") + " " + room.title + "\n";
            if (now != last) std::printf("%.1f s\n%s", passed(), now.c_str());
            std::fflush(stdout);
            last = now;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const double before = passed();
        browser.stop();
        std::printf("the slowest look took %.0f ms, the end %.0f ms\n", slowest * 1000, (passed() - before) * 1000);
        return 0;
    }
    const bool host = what == "--list-host";
    NetplaySession session;
    session.set_delay(3);
    ps2::host::LobbyWays ways;
    ways.list = true;
    ways.build = ps2::host::g_lobby_start.build;
    if (!host) ways.room = argv[3];
    ways.ask_dht = [] { std::puts("asked for the DHT"); return false; };
    ways.say = [&](const std::string &text) { std::printf("%.1f s the window says: %s\n", passed(), text.c_str()); std::fflush(stdout); };
    session.set_ways(ways);
    const double limit = host ? std::atof(argv[4]) : 120;
    const std::uint64_t machine = std::strtoull(argv[host ? 3 : 5], nullptr, 10);
    std::string error;
    const bool opened = session.open(host ? NetplaySession::Role::Host : NetplaySession::Role::Client, host ? "" : argv[2], host ? 0 : 28960, false, 8, 1700000000, error, host,
                                     [&] { return passed() < limit; }, {}, argv[host ? 2 : 4], "Test room", {});
    if (opened) std::printf("connected after %.1f s\n", passed());
    Pace pace;
    if (!opened || !session.verify_initial_state(machine, error) || !play_delayed(session, session.local_player(), 3, 120, 0, pace, error)) {
        const double before = passed();
        session.close();
        std::printf("ended after %.1f s (closing took %.0f ms): %s\n", before, (passed() - before) * 1000, error.c_str());
        return 1;
    }
    std::printf("PASS: played as player %d\n", session.local_player());
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // the other side's last frames
    return 0;
}

int main(int argc, char **argv) {
    using ps2::NetplayPad;
    using ps2::host::LobbyBrowser;
    using ps2::host::NetplaySession;

    if (argc >= 4 && std::string(argv[1]).rfind("--list-", 0) == 0) return list_test(argv);
    const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() / ("ps2-native-recomp-netplaytest-" + unique);
    const std::string browser_dir = (root / "browser").string();
    const std::string host_dir = (root / "host").string();
    const std::string client_dir = (root / "client").string();
    std::filesystem::create_directories(root);
    if (argc >= 2 && std::string(argv[1]) == "--delay") {  // --delay [frames [delay (255: auto) [first port]]]
        const int result = delay_test(root, argc > 2 ? std::atoi(argv[2]) : 300, argc > 3 ? std::atoi(argv[3]) : NetplaySession::kAuto, argc > 4 ? std::atoi(argv[4]) : 38963);
        std::filesystem::remove_all(root);
        return result;
    }
    if (argc == 2 && std::string(argv[1]) == "--next") {  // the last part of --direct alone
        const int result = next_players_test(root, 38967);
        std::filesystem::remove_all(root);
        return result;
    }
    if (argc == 2 && std::string(argv[1]) == "--direct") {
        int result = direct_test(root);
        if (!result) result = delay_test(root, 300, 3, 38963);
        if (!result) result = next_players_test(root, 38967);
        std::filesystem::remove_all(root);
        return result;
    }
    set_data_dir(browser_dir);

    NetplaySession host, client;
    LobbyBrowser browser;
    std::string host_error, client_error, lobby_error;
    std::atomic<bool> cancel_host{false};
    ps2::host::LobbyWays dht;  // this part is about the DHT
    dht.dht = true;
    host.set_ways(dht);
    client.set_ways(dht);
    bool host_open = false, host_verified = false;
    std::thread host_open_thread([&] {
        host_open = host.open(NetplaySession::Role::Host, "", 0, true, 6, 1700000000,
                             host_error, true, [&] { return !cancel_host.load(); }, {},
                             "SLUS-20312", "Rollback Test Room", host_dir);
    });

    if (!browser.start("SLUS-20312", true, lobby_error, true)) {
        cancel_host.store(true);
        host_open_thread.join();
        return fail("librats lobby browser could not start", host_error, lobby_error);
    }
    bool found = false;
    ps2::host::LobbyRoom room;
    const auto discover_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < discover_deadline) {
        browser.poll();
        if (!browser.rooms().empty()) {
            room = browser.rooms().front();
            found = room.game_id == "SLUS-20312" && room.title == "Rollback Test Room" &&
                    room.rollback_frames == 6 && room.pal && room.address.size() == 64;
            if (found) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (!found) {
        browser.stop();
        cancel_host.store(true);
        host_open_thread.join();
        std::filesystem::remove_all(root);
        return fail("host room was not discovered via librats mDNS/DHT", host_error, lobby_error);
    }

    // A player with another machine first: the room is full while the host compares, then open again.
    {
        const auto listed = [&](bool full) {
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(12);
            while (std::chrono::steady_clock::now() < end) {
                browser.poll();
                for (const auto &session : browser.rooms())
                    if (session.address == room.address && session.in_progress == full) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            return false;
        };
        NetplaySession wrong;
        wrong.set_ways(dht);
        std::string why;
        const bool came = wrong.open(NetplaySession::Role::Client, room.address, room.port, true, 2, 0, why, false, {}, {}, "SLUS-20312", {}, (root / "wrong").string());
        if (!came) cancel_host.store(true);
        const bool full = came && listed(true);
        host_open_thread.join();
        host_open_thread = std::thread([&] { host_verified = host_open && host.verify_initial_state(0x12345678, host_error); });
        const bool sent_away = came && !wrong.verify_initial_state(0x99, why) && why.find("do not start the same") != std::string::npos;
        const bool open_again = sent_away && listed(false);
        if (!open_again) {
            cancel_host.store(true);
            host_open_thread.join();
            browser.stop();
            std::filesystem::remove_all(root);
            return fail(!came ? "the first player did not get to the host" : !full ? "the room is not full while the host compares" :
                        !sent_away ? "a different machine was not sent away" : "the room is not open again", host_error, why);
        }
    }
    const bool client_open = client.open(NetplaySession::Role::Client, room.address, room.port, true, 4, 0,
                                         client_error, false, {}, {}, "SLUS-20312", {}, client_dir);
    const bool client_verified = client_open && client.verify_initial_state(0x12345678, client_error);
    if (!client_verified) cancel_host.store(true);
    host_open_thread.join();
    browser.stop();
    if (!host_open || !client_open) {
        host.close(); client.close();
        std::filesystem::remove_all(root);
        return fail("librats peer handshake failed", host_error, client_error);
    }

    // A host remains visible after the second player joins, but its advertisement
    // changes to FULL so new browsers can list it without offering another join slot.
    if (!browser.start("SLUS-20312", true, lobby_error, true)) {
        host.close(); client.close();
        std::filesystem::remove_all(root);
        return fail("session monitor could not start", {}, lobby_error);
    }
    bool full_session_listed = false;
    const auto full_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (std::chrono::steady_clock::now() < full_deadline) {
        browser.poll();
        for (const auto &session : browser.rooms()) {
            if (session.address == room.address && session.compatible && session.in_progress) {
                full_session_listed = true;
                break;
            }
        }
        if (full_session_listed) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    browser.stop();
    if (!full_session_listed) {
        host.close(); client.close();
        std::filesystem::remove_all(root);
        return fail("an in-progress netplay session was not listed as full", {}, lobby_error);
    }

    if (host.rollback_frames() != 4 || client.rollback_frames() != 4) {
        host.close(); client.close();
        std::filesystem::remove_all(root);
        return fail("peers did not negotiate the smaller rollback window");
    }

    if (!host_verified || !client_verified) {
        host.close(); client.close();
        std::filesystem::remove_all(root);
        return fail("initial-state verification failed", host_error, client_error);
    }

    NetplayPad host_local, host_remote, client_local, client_remote;
    host_local.connected = client_local.connected = true;
    host_local.buttons = 0x1234;
    client_local.buttons = 0x5678;
    std::uint64_t host_rollback = UINT64_MAX, client_rollback = UINT64_MAX;
    std::string error;
    if (!host.frame(1, false, host_local, host_remote, host_rollback, error)) {
        host.close(); client.close(); std::filesystem::remove_all(root);
        return fail("host could not send frame-one input", error);
    }
    if (!client.frame(1, false, client_local, client_remote, client_rollback, error)) {
        host.close(); client.close(); std::filesystem::remove_all(root);
        return fail("client could not send frame-one input", {}, error);
    }
    if (host_rollback != UINT64_MAX || client_rollback != UINT64_MAX) {
        host.close(); client.close(); std::filesystem::remove_all(root);
        return fail("an input was marked for rollback before its peer had predicted it");
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    host_local.buttons++;
    host_rollback = client_rollback = UINT64_MAX;
    if (!host.frame(2, false, host_local, host_remote, host_rollback, error) ||
        !client.frame(2, false, client_local, client_remote, client_rollback, error)) {
        host.close(); client.close(); std::filesystem::remove_all(root);
        return fail("frame-two input exchange failed", error);
    }
    if (host_rollback != 1 || (client_rollback != UINT64_MAX && client_rollback != 1)) {
        host.close(); client.close(); std::filesystem::remove_all(root);
        return fail("late input did not trigger rollback on the peer that predicted it");
    }

    NetplayPad replay_local, replay_remote;
    std::uint64_t ignored = UINT64_MAX;
    if (!host.frame(1, true, replay_local, replay_remote, ignored, error) ||
        !replay_local.connected || replay_local.buttons != 0x1234 ||
        !replay_remote.connected || replay_remote.buttons != 0x5678) {
        host.close(); client.close(); std::filesystem::remove_all(root);
        return fail("host replay did not return corrected frame-one inputs", error);
    }
    replay_local = {};
    replay_remote = {};
    ignored = UINT64_MAX;
    if (!client.frame(1, true, replay_local, replay_remote, ignored, error) ||
        !replay_local.connected || replay_local.buttons != 0x5678 ||
        !replay_remote.connected || replay_remote.buttons != 0x1234) {
        host.close(); client.close(); std::filesystem::remove_all(root);
        return fail("client replay did not return corrected frame-one inputs", {}, error);
    }

    host.close();
    client.close();
    std::filesystem::remove_all(root);
    std::puts("PASS: global session discovery, full-session advertisement, authenticated peer handshake, state verification, input exchange and rollback replay");
    return 0;
}
