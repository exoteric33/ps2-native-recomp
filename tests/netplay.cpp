#include "netplay.hpp"
#include "lobby.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <atomic>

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

int main() {
    using ps2::NetplayPad;
    using ps2::host::LobbyBrowser;
    using ps2::host::NetplaySession;

    const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() / ("ps2-native-recomp-netplaytest-" + unique);
    const std::string browser_dir = (root / "browser").string();
    const std::string host_dir = (root / "host").string();
    const std::string client_dir = (root / "client").string();
    std::filesystem::create_directories(root);
    set_data_dir(browser_dir);

    NetplaySession host, client;
    LobbyBrowser browser;
    std::string host_error, client_error, lobby_error;
    std::atomic<bool> cancel_host{false};
    bool host_open = false, host_verified = false;
    std::thread host_open_thread([&] {
        host_open = host.open(NetplaySession::Role::Host, "", 0, true, 6, 1700000000,
                             host_error, true, [&] { return !cancel_host.load(); }, {},
                             "SLUS-20312", "Rollback Test Room", host_dir, [](const auto &id) { return id.size() == 64; });
    });

    if (!browser.start("SLUS-20312", true, lobby_error)) {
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

    const bool client_open = client.open(NetplaySession::Role::Client, room.address, room.port, true, 4, 0,
                                         client_error, false, {}, {}, "SLUS-20312", {}, client_dir);
    host_open_thread.join();
    browser.stop();
    if (!host_open || !client_open) {
        host.close(); client.close();
        std::filesystem::remove_all(root);
        return fail("librats peer handshake failed", host_error, client_error);
    }

    // A host remains visible after the second player joins, but its advertisement
    // changes to FULL so new browsers can list it without offering another join slot.
    if (!browser.start("SLUS-20312", true, lobby_error)) {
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

    std::thread host_verify_thread([&] { host_verified = host.verify_initial_state(0x12345678, host_error); });
    const bool client_verified = client.verify_initial_state(0x12345678, client_error);
    host_verify_thread.join();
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
