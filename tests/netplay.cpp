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
#include <set>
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
// What a program compares before the start, with one number for the machine itself
using Parts = std::vector<ps2::NetplayPart>;
Parts machine(std::uint64_t state) { return {{"build", 7}, {"game", 8}, {"wide", 9}, {"code", 13, false}, {"scale", 10, false}, {"card", 11}, {"ee", state}, {"picture", 12, false}}; }
Parts changed(Parts parts, const std::string &name, std::uint64_t hash) {
    for (auto &part : parts) if (part.name == name) part.hash = hash;
    return parts;
}
// ... and while it runs: `state` is what the game can see, `card` what two graphics cards may have apart
Parts running(std::uint64_t state, std::uint64_t card = 1) { return {{"memory", state + 1}, {"regs", 5}, {"picture", card, false}}; }
}  // namespace

// The comparison and the words, without a network
int parts_test() {
    using ps2::host::netplay_differences;
    using ps2::host::netplay_start_message;
    const Parts own = machine(1);
    if (!netplay_differences(own, own).empty()) return fail("parts: the same machine differs from itself");
    const auto two = netplay_differences(own, changed(changed(own, "card", 99), "wide", 98));
    if (two.size() != 2 || two[0].name != "wide" || two[1].name != "card") return fail("parts: not the parts that differ, in their order");
    if (!netplay_differences(changed(own, "build", 0), own).empty() || !netplay_differences(own, changed(own, "build", 0)).empty()) return fail("parts: an unknown build counts as another one");
    const auto picture = netplay_differences(own, changed(own, "picture", 99));
    if (picture.size() != 1 || picture[0].ends) return fail("parts: the graphics memory ends the session");
    Parts more = own;
    more.push_back({"extra", 3});
    if (netplay_differences(own, more).size() != 1 || netplay_differences(more, own).size() != 1) return fail("parts: a part that only one side has is not a difference");
    for (const char *name : {"build", "game", "region", "patches", "wide", "language", "renderer", "multitap", "mics", "speed", "pace", "switches", "start", "card"})
        if (netplay_start_message(name).find("do not start the same") != std::string::npos) return fail((std::string("parts: no words of its own for ") + name).c_str());
    for (const char *name : {"", "memory", "eekern"})
        if (netplay_start_message(name).find("do not start the same") == std::string::npos) return fail("parts: the general words are gone");
    using ps2::host::netplay_parted_message;
    const std::string usual = "The two games are no longer the same (found at frame 120 in the main memory). Please start again together.";
    const auto parted = [](const std::set<std::string> &differed) { return netplay_parted_message(120, "the main memory", differed); };
    if (parted({}) != usual || parted({"picture"}) != usual) return fail("parts: the message of two games that part has changed");
    const std::string code = parted({"code"}), scale = parted({"scale"}), both = parted({"scale", "code", "picture"});
    if (code.find(usual + "\n") != 0 || code.find("entries.txt") == std::string::npos || code.find("overlays and programs") == std::string::npos ||
        code.find("resolution") != std::string::npos) return fail("parts: no words for two builds with other code");
    if (scale.find(usual + "\n") != 0 || scale.find("best 1x") == std::string::npos || scale.find("entries.txt") != std::string::npos)
        return fail("parts: no words for two resolutions");
    if (both != code + scale.substr(usual.size())) return fail("parts: not both reasons, the build first");
    std::puts("PASS: the parts of two machines and the words for them");
    return 0;
}

// A card with so many pages in use, spread over the whole of it (every page: 16384)
std::vector<std::uint8_t> some_card(std::size_t used, std::uint32_t seed) {
    using namespace ps2::host;
    std::vector<std::uint8_t> image(kNetplayCardBytes, 0xFF);
    std::uint32_t x = seed;
    for (std::size_t n = 0; n < used; ++n)
        for (std::size_t i = 0, at = n * kNetplayCardPages / used * kNetplayCardPage; i < kNetplayCardPage; ++i) image[at + i] = static_cast<std::uint8_t>((x = x * 1103515245u + 12345u) >> 16);
    return image;
}

// The memory card in pieces, without a network: only the card that was announced comes out, whatever arrives.
int card_parts_test() {
    using namespace ps2::host;
    const auto take = [](NetplayCardIn &in, const std::vector<std::uint8_t> &m) { return in.take(m.data(), m.size()); };
    for (const std::size_t used : {std::size_t{0}, std::size_t{1}, std::size_t{5}, std::size_t{2001}, kNetplayCardPages - 1, kNetplayCardPages}) {
        const auto image = some_card(used, 7);
        const auto packed = netplay_pack_card(image);
        const auto hash = netplay_card_hash(image.data(), image.size());
        if (packed.size() != 2048 + used * 528) return fail("card: empty pages are sent, or used ones are not");
        const std::uint32_t pieces = netplay_card_pieces(packed.size());
        std::vector<std::uint32_t> order(pieces);
        for (std::uint32_t i = 0; i < pieces; ++i) order[i] = i;
        for (int way = 0; way < 3; ++way) {  // in order, backwards, mixed; each piece twice
            if (way == 1) std::reverse(order.begin(), order.end());
            if (way == 2) for (std::uint32_t i = 0; i < pieces; ++i) std::swap(order[i], order[(i * 7919u + 13) % pieces]);
            NetplayCardIn in;
            if (!in.begin(static_cast<std::uint32_t>(packed.size()), hash) || in.pieces() != pieces) return fail("card: a true size is refused");
            std::vector<std::uint8_t> out;
            for (std::uint32_t i = 0; i < pieces; ++i) {
                if (in.complete() || in.finish(out)) return fail("card: finished before the last piece");
                const auto piece = netplay_card_piece(packed, order[i]);
                if (piece.size() > 1040 || !take(in, piece)) return fail("card: a piece is refused");
                if (take(in, piece)) return fail("card: the same piece counts twice");
            }
            if (!in.complete() || !in.finish(out) || out != image) return fail("card: another card came out");
        }
    }
    const auto image = some_card(40, 9);
    const auto packed = netplay_pack_card(image);
    const auto hash = netplay_card_hash(image.data(), image.size());
    const auto size = static_cast<std::uint32_t>(packed.size());
    NetplayCardIn in;
    for (const std::uint32_t wrong : {0u, 1u, 2047u, 2049u, size - 1, size + 1, static_cast<std::uint32_t>(2048 + kNetplayCardBytes + 528), 0x7FFFFFFFu, 0xFFFFFFFFu})
        if (in.begin(wrong, hash) || in.pieces()) return fail("card: a size that no card has is taken");
    if (take(in, netplay_card_piece(packed, 0))) return fail("card: a piece is taken before a card was announced");
    if (!netplay_pack_card(std::vector<std::uint8_t>(kNetplayCardBytes - 1)).empty()) return fail("card: half a card is sent");
    const auto all = [&](std::uint32_t announced, std::uint64_t announced_hash, const std::vector<std::uint8_t> &sent, std::uint32_t without) {
        std::vector<std::uint8_t> out;
        if (!in.begin(announced, announced_hash)) return false;
        for (std::uint32_t i = 0; i < netplay_card_pieces(sent.size()); ++i) if (i != without) take(in, netplay_card_piece(sent, i));
        return in.finish(out);
    };
    if (!all(size, hash, packed, ~0u)) return fail("card: a true card is refused");
    if (all(size, hash + 1, packed, ~0u)) return fail("card: a wrong hash is taken");
    if (all(size, hash, packed, 0) || all(size, hash, packed, 3) || all(size, hash, packed, netplay_card_pieces(size) - 1)) return fail("card: a missing piece is not noticed");
    if (all(size + 528, hash, packed, ~0u) || all(size - 528, hash, packed, ~0u)) return fail("card: a wrong length is taken");
    auto spoiled = packed;
    spoiled[1000] ^= 1;
    if (all(size, hash, spoiled, ~0u)) return fail("card: a changed byte is not noticed");
    for (int what = 0; what < 2; ++what) {  // the list of pages in use says more, or fewer, than there are
        spoiled = packed;
        std::fill(spoiled.end() - 2048, spoiled.end(), what ? 0xFF : 0x00);
        if (all(size, hash, spoiled, ~0u)) return fail("card: a wrong list of pages is taken");
    }
    if (!in.begin(size, hash)) return fail("card: a true size is refused");
    auto piece = netplay_card_piece(packed, 2);
    for (const std::uint32_t index : {netplay_card_pieces(size), 0x00400000u, 0xFFFFFFFFu}) {
        for (int i = 0; i < 4; ++i) piece[12 + i] = static_cast<std::uint8_t>(index >> (24 - 8 * i));
        if (take(in, piece)) return fail("card: a piece from outside the card is taken");
    }
    for (std::size_t length : {std::size_t{0}, std::size_t{9}, std::size_t{16}, std::size_t{17}, std::size_t{1039}}) {
        auto shorter = netplay_card_piece(packed, 2);
        shorter.resize(length);
        if (take(in, shorter)) return fail("card: a piece that was cut short is taken");
    }
    auto longer = netplay_card_piece(packed, netplay_card_pieces(size) - 1);
    longer.push_back(0);
    if (take(in, longer)) return fail("card: a last piece that is too long is taken");
    std::puts("PASS: the memory card in pieces: any order, twice, missing, cut, wrong length, wrong hash");
    return 0;
}

// The host's memory card over a connection: the one player 2 gets is the host's, with somebody else shouting in between, and one that does not
// hold what it announced ends the session.
int card_test(const std::filesystem::path &root, std::uint16_t port) {
    using ps2::host::NetplaySession;
    using Clock = std::chrono::steady_clock;
    const char *channel = "ps2-native-recomp/netplay-v1";
    librats::NodeConfig config;
    config.bind_address = "127.0.0.1";
    config.protocol = "ps2-native-recomp/netplay/2";
    config.reactor_threads = 1;
    int round = 0;
    for (const std::size_t used : {std::size_t{0}, std::size_t{2000}, ps2::host::kNetplayCardPages}) {
        const std::string name = "card-" + std::to_string(round) + "-";
        const auto image = some_card(used, 3);
        const bool has = round != 0;
        NetplaySession host, client;
        std::vector<std::string> said;
        ps2::host::LobbyWays ways;
        ways.say = [&](const std::string &text) { said.push_back(text); };
        client.set_ways(ways);
        std::string he, ce;
        std::atomic<bool> go_on{true}, listening{false}, ok{false};
        host.set_delay(round == 1 ? 2 : 0);
        client.set_delay(round == 1 ? 2 : 0);
        host.set_card(has, image);
        const auto my_port = static_cast<std::uint16_t>(port + round);
        std::thread hosting([&] {
            ok = host.open(NetplaySession::Role::Host, "", my_port, false, 8, 1700000000, he, false, [&] { return go_on.load(); }, [&] { listening = true; }, "TEST", "",
                           (root / (name + "host")).string()) &&
                 host.verify_initial_state(machine(1234), he);
            listening = true;
        });
        struct Join { std::thread &t; std::atomic<bool> &go_on; ~Join() { go_on = false; if (t.joinable()) t.join(); } } join{hosting, go_on};
        while (!listening) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        // Somebody else is connected and says "I have the card and here is my game" all the time. If the host listened, it would stop sending.
        config.listen_port = 0;
        config.data_dir = (root / (name + "stranger")).string();
        librats::Node stranger(config);
        if (!stranger.start()) return fail("card: the third party could not start");
        stranger.connect("127.0.0.1", my_port);
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        while (stranger.peers().empty() && Clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (stranger.peers().empty()) return fail("card: the third party could not connect");
        const auto target = stranger.peers().front().id;
        if (!client.open(NetplaySession::Role::Client, "127.0.0.1", my_port, false, 8, 0, ce, false, {}, {}, "TEST", "", (root / (name + "client")).string()))
            return fail("card: no session", he, ce);
        std::vector<std::uint8_t> ready(36), ack(36);
        for (auto *packet : {&ready, &ack}) { std::memcpy(packet->data(), "PS2RNP02", 8); (*packet)[9] = 6; }
        ready[8] = 3;
        ack[8] = 14;
        ack[14] = 1;  // "256 pieces are here"
        for (int i = 0; i < 200; ++i) {
            stranger.send(target, channel, librats::ByteView(i % 2 ? ready : ack));
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        const auto from = Clock::now();
        bool present = !has;
        std::vector<std::uint8_t> got;
        if (!client.receive_card(present, got, ce)) return fail("card: it did not arrive", he, ce);
        const double took = std::chrono::duration<double>(Clock::now() - from).count();
        if (present != has || got != (has ? image : std::vector<std::uint8_t>())) return fail("card: another one arrived");
        if (!client.verify_initial_state(machine(1234), ce)) return fail("card: the session did not start after it", he, ce);
        hosting.join();
        if (!ok) return fail("card: the host did not start", he, ce);
        if (round == 2 && std::find(said.begin(), said.end(), "Getting the host's memory card: 50%") == said.end()) return fail("card: the window does not say how far it is");
        std::printf("card: %zu pages in use: %.2f s on this PC\n", has ? used : 0, took);
        ++round;
    }

    // A host that announces one thing and sends another
    const auto image = some_card(40, 5);
    const auto packed = ps2::host::netplay_pack_card(image);
    const auto hash = ps2::host::netplay_card_hash(image.data(), image.size());
    const struct { const char *what; std::uint32_t size; std::uint64_t hash; bool pieces; const char *says; } bad[] = {
        {"a size no card has", static_cast<std::uint32_t>(packed.size() + 1), hash, true, "did not arrive whole"},
        {"4 GB", 0xFFFFFFFFu, hash, true, "did not arrive whole"},
        {"another hash", static_cast<std::uint32_t>(packed.size()), hash ^ 1, true, "did not arrive whole"},
        {"nothing after the announcement", static_cast<std::uint32_t>(packed.size()), hash, false, "does not arrive"}};
    for (const auto &b : bad) {
        const auto my_port = static_cast<std::uint16_t>(port + round);
        config.listen_port = my_port;
        config.data_dir = (root / ("card-bad-" + std::to_string(round))).string();
        const auto control = [](std::uint8_t type, std::uint32_t window, std::uint64_t epoch, std::uint64_t h, std::uint8_t status) {
            std::vector<std::uint8_t> m(36);
            std::memcpy(m.data(), "PS2RNP02", 8);
            m[8] = type;
            m[9] = 6;
            for (int i = 0; i < 4; ++i) m[12 + i] = static_cast<std::uint8_t>(window >> (24 - 8 * i));
            for (int i = 0; i < 8; ++i) m[16 + i] = static_cast<std::uint8_t>(epoch >> (56 - 8 * i)), m[24 + i] = static_cast<std::uint8_t>(h >> (56 - 8 * i));
            m[35] = status;
            return m;
        };
        librats::Node liar(config);
        std::atomic<bool> asked{false}, answered{false};
        liar.on(channel, [&](const librats::Peer &source, librats::ByteView bytes) {
            if (bytes.size() != 36) return;
            if (bytes.data()[8] == 1) { source.send(channel, librats::ByteView(control(2, 8, 1700000000, 0, 0))); asked = true; }
            if (bytes.data()[8] == 14) answered = true;
        });
        if (!liar.start()) return fail("card: the lying host could not start");
        std::atomic<bool> over{false};
        std::thread lying([&] {
            for (int n = 0; !over; ++n) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                if (!asked || liar.peers().empty()) continue;
                const auto to = liar.peers().front().id;
                if (n % 5 == 0) liar.send(to, channel, librats::ByteView(control(12, b.size, 1700000000, b.hash, 1)));
                if (answered && b.pieces) for (std::uint32_t i = 0; i < ps2::host::netplay_card_pieces(packed.size()); ++i) liar.send(to, channel, librats::ByteView(ps2::host::netplay_card_piece(packed, i)));
            }
        });
        NetplaySession client;
        std::string ce;
        bool present = false, came = false, taken = true;
        std::vector<std::uint8_t> got;
        const auto from = Clock::now();
        came = client.open(NetplaySession::Role::Client, "127.0.0.1", my_port, false, 8, 0, ce, false, {}, {}, "TEST", "", (root / ("card-client-" + std::to_string(round))).string());
        if (came) taken = client.receive_card(present, got, ce);
        const double took = std::chrono::duration<double>(Clock::now() - from).count();
        over = true;
        lying.join();
        liar.stop();
        if (!came || taken || present || !got.empty() || ce.find(b.says) == std::string::npos || took > 20) return fail((std::string("card: a host that announces ") + b.what).c_str(), {}, ce);
        ++round;
    }
    std::puts("PASS: the host's memory card reaches player 2, nobody else has a say, and a card that is not what was announced ends the session");
    return 0;
}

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
        if (first == 17 && !s.check(20, running(1234), error)) return false;
        if (first == 37 && !s.check(40, running(77, slow ? 1 : 2), error)) return false;  // only what the game cannot see differs: it goes on
    }
    // Then the main memory: it ends, and the reason names it and nothing else.
    return !s.check(60, running(slow ? 42 : 43, slow ? 1 : 2), error) && error.find("found at frame 60 in the main memory)") != std::string::npos;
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
    std::thread verify([&] { ok = host.verify_initial_state(machine(1234), he); });
    const bool verified = client.verify_initial_state(machine(1234), ce);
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
        std::thread verify([&] { ok = host.verify_initial_state(machine(1234), he); });
        const bool verified = client.verify_initial_state(machine(1234), ce);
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
        if (!s.turn(n, running(differs_at && n >= differs_at ? n + player : n, player), local, remote, error)) return false;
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
        while (p.client.turn(n, running(0), local, remote, why)) ++n;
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
    if (ok || !found || d.he.find("found at frame 120 in the main memory)") == std::string::npos ||
        d.ce.find("found at frame 120 in the main memory)") == std::string::npos) return fail("delay: a difference is not found", d.he, d.ce);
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
             host.verify_initial_state(machine(1234), he);
        listening = over = true;
    });
    struct Join { std::thread &t; std::atomic<bool> &go_on; ~Join() { go_on = false; if (t.joinable()) t.join(); } } join{hosting, go_on};
    while (!listening) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto from = Clock::now();
    const auto seconds = [&] { return std::chrono::duration<double>(Clock::now() - from).count(); };
    // a player as the program has it; the reason why it ended is in `why`
    const auto comes = [&](NetplaySession &s, const char *who, std::uint64_t start, std::uint32_t window, std::string &why) {
        s.set_delay(delayed ? 3 : 0);
        return s.open(NetplaySession::Role::Client, "127.0.0.1", port, false, window, 0, why, false, {}, {}, "TEST", "", dir(who)) &&
               s.rtc_epoch() == 1700000000 && s.verify_initial_state(machine(start), why);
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
        (*packet)[9] = 6;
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

// Whose start differs in one part is told which one, and so is the host's log; the resolution and the graphics memory alone let the player in.
// A program with an older protocol gets an answer it can read.
int why_test(const std::filesystem::path &root, std::uint16_t port) {
    using ps2::host::NetplaySession;
    std::atomic<bool> go_on{true}, listening{false}, ok{false};
    NetplaySession host;
    std::string he;
    host.set_delay(2);
    std::thread hosting([&] {
        ok = host.open(NetplaySession::Role::Host, "", port, false, 8, 1700000000, he, false, [&] { return go_on.load(); }, [&] { listening = true; }, "TEST", "",
                       (root / "why-host").string()) &&
             host.verify_initial_state(machine(1234), he);
        listening = true;
    });
    struct Join { std::thread &t; std::atomic<bool> &go_on; ~Join() { go_on = false; if (t.joinable()) t.join(); } } join{hosting, go_on};
    while (!listening) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto comes = [&](NetplaySession &s, const std::string &who, const Parts &parts, std::string &why) {  // each from a folder of its own, or it is refused at once
        s.set_delay(2);
        return s.open(NetplaySession::Role::Client, "127.0.0.1", port, false, 8, 0, why, false, {}, {}, "TEST", "", (root / ("why-" + who)).string()) && s.verify_initial_state(parts, why);
    };

    {   // version 5, which knows nothing of the card: its hello, and the refusal in its own version, with the status it knows (5) at the end
        std::atomic<int> answers{0};
        librats::NodeConfig config;
        config.listen_port = 0;
        config.bind_address = "127.0.0.1";
        config.protocol = "ps2-native-recomp/netplay/2";
        config.data_dir = (root / "why-old").string();
        config.reactor_threads = 1;
        librats::Node old(config);
        old.on("ps2-native-recomp/netplay-v1", [&](const librats::Peer &, librats::ByteView bytes) {
            if (bytes.size() == 36 && bytes.data()[8] == 5 && bytes.data()[9] == 5 && bytes.data()[35] == 5) ++answers;
        });
        if (!old.start()) return fail("why: the old player could not start");
        old.connect("127.0.0.1", port);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        std::vector<std::uint8_t> hello(36);
        std::memcpy(hello.data(), "PS2RNP02", 8);
        hello[8] = 1;
        hello[9] = 5;
        while (!answers && std::chrono::steady_clock::now() < deadline) {
            for (const auto &peer : old.peers()) old.send(peer.id, "ps2-native-recomp/netplay-v1", librats::ByteView(hello));
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!answers) return fail("why: a player with an older version gets no answer");
        old.stop();
    }
    const struct { const char *part, *says; } wrong[] = {{"card", "memory card did not get into this game"}, {"wide", "widescreen"}, {"build", "different versions of this project"}, {"ee", "do not start the same (ee)"}};
    for (const auto &w : wrong) {
        for (int again = 0; again < 2; ++again) {  // compared, then refused without comparing: the same words
            NetplaySession s;
            std::string why;
            if (comes(s, w.part, changed(machine(1234), w.part, 99), why)) return fail((std::string("why: let in with another ") + w.part).c_str());
            if (why.find(w.says) == std::string::npos) return fail((std::string("why: not the right words for ") + w.part).c_str(), he, why);
        }
    }
    NetplaySession right;
    std::string ce;
    const bool in = comes(right, "right", changed(changed(machine(1234), "picture", 99), "scale", 98), ce);
    if (!in) go_on = false;
    hosting.join();
    if (!in || !ok) return fail("why: a player with another graphics memory and resolution is not let in", he, ce);
    std::puts("PASS: the part that differs is named at the start, the graphics memory alone is no reason, an older version gets an answer");
    return 0;
}

// Parts that are let in at the start come back in the message when the games part; those of a player who was sent away do not.
int parted_test(const std::filesystem::path &root, std::uint16_t port) {
    using ps2::host::NetplaySession;
    for (const bool other_build : {true, false}) {
        const std::string name = other_build ? "parted-other-" : "parted-same-";
        std::atomic<bool> go_on{true}, listening{false}, ok{false};
        NetplaySession host, client;
        std::string he, ce;
        host.set_delay(2);
        client.set_delay(2);
        std::thread hosting([&] {
            ok = host.open(NetplaySession::Role::Host, "", static_cast<std::uint16_t>(port + !other_build), false, 8, 1700000000, he, false,
                           [&] { return go_on.load(); }, [&] { listening = true; }, "TEST", "", (root / (name + "host")).string()) &&
                 host.verify_initial_state(machine(1234), he);
            listening = true;
        });
        struct Join { std::thread &t; std::atomic<bool> &go_on; ~Join() { go_on = false; if (t.joinable()) t.join(); } } join{hosting, go_on};
        while (!listening) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const auto comes = [&](NetplaySession &s, const std::string &who, const Parts &parts, std::string &why) {
            return s.open(NetplaySession::Role::Client, "127.0.0.1", static_cast<std::uint16_t>(port + !other_build), false, 8, 0, why, false, {}, {}, "TEST", "",
                          (root / (name + who)).string()) &&
                   s.verify_initial_state(parts, why);
        };
        if (!other_build) {  // one with another build and another card is sent away first
            NetplaySession away;
            std::string why;
            away.set_delay(2);
            if (comes(away, "away", changed(changed(machine(1234), "code", 97), "card", 99), why)) return fail("parted: let in with another card");
        }
        const Parts parts = other_build ? changed(changed(machine(1234), "code", 97), "scale", 98) : machine(1234);
        if (!comes(client, "client", parts, ce)) return fail("parted: no session", he, ce);
        hosting.join();
        if (!ok) return fail("parted: the host did not start", he, ce);
        Pace a, b;
        bool played = false;
        std::thread other([&] { played = play_delayed(host, 1, client.delay(), 400, 90, a, he); });
        const bool mine = play_delayed(client, 2, host.delay(), 400, 90, b, ce);
        other.join();
        const std::string expected = ps2::host::netplay_parted_message(120, "the main memory",
            other_build ? std::set<std::string>{"code", "scale"} : std::set<std::string>{});
        if (played || mine || he != expected || ce != expected) return fail(other_build ? "parted: a side is not told why" : "parted: a player is told of another one's build", he, ce);
    }
    std::puts("PASS: two games that part say what was different at the start");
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
    const std::uint64_t start = std::strtoull(argv[host ? 3 : 5], nullptr, 10);
    std::string error;
    const bool opened = session.open(host ? NetplaySession::Role::Host : NetplaySession::Role::Client, host ? "" : argv[2], host ? 0 : 28960, false, 8, 1700000000, error, host,
                                     [&] { return passed() < limit; }, {}, argv[host ? 2 : 4], "Test room", {});
    if (opened) std::printf("connected after %.1f s\n", passed());
    Pace pace;
    if (!opened || !session.verify_initial_state(machine(start), error) || !play_delayed(session, session.local_player(), 3, 120, 0, pace, error)) {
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
    if (argc == 2 && std::string(argv[1]) == "--parts") {  // without a network
        std::filesystem::remove_all(root);
        const int result = parts_test();
        return result ? result : card_parts_test();
    }
    if (argc == 2 && std::string(argv[1]) == "--card") {  // the host's memory card alone, about 20 seconds
        int result = card_parts_test();
        if (!result) result = card_test(root, 38980);
        std::filesystem::remove_all(root);
        return result;
    }
    if (argc == 2 && std::string(argv[1]) == "--why") {  // the words at the start alone
        int result = parts_test();
        if (!result) result = why_test(root, 38969);
        if (!result) result = parted_test(root, 38970);
        std::filesystem::remove_all(root);
        return result;
    }
    if (argc == 2 && std::string(argv[1]) == "--direct") {
        int result = parts_test();
        if (!result) result = card_parts_test();
        if (!result) result = direct_test(root);
        if (!result) result = card_test(root, 38980);
        if (!result) result = why_test(root, 38969);
        if (!result) result = parted_test(root, 38970);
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
        host_open_thread = std::thread([&] { host_verified = host_open && host.verify_initial_state(machine(0x12345678), host_error); });
        const bool sent_away = came && !wrong.verify_initial_state(machine(0x99), why) && why.find("do not start the same") != std::string::npos;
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
    const bool client_verified = client_open && client.verify_initial_state(machine(0x12345678), client_error);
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
