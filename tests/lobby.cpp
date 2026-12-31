#include "netplay.hpp"
#include "lobby.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

namespace {
void set_data_dir(const std::string &path) {
#ifdef _WIN32
    _putenv_s("PS2_NETPLAY_DATA_DIR", path.c_str());
#else
    setenv("PS2_NETPLAY_DATA_DIR", path.c_str(), 1);
#endif
}
bool expect_session(ps2::host::LobbyBrowser &browser, const char *game_id, bool pal,
                    const std::string &expected_peer, bool compatible, std::string &error) {
    if (!browser.start(game_id, pal, error, true)) return false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    bool listed_as_incompatible = false;
    while (std::chrono::steady_clock::now() < deadline) {
        browser.poll();
        for (const auto &room : browser.rooms()) {
            if (room.address == expected_peer) {
                listed_as_incompatible = room.compatible == compatible && !room.in_progress;
                browser.stop();
                return listed_as_incompatible;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    browser.stop();
    return false;
}

} // namespace

int main() {
    using ps2::host::LobbyBrowser;
    using ps2::host::NetplaySession;

    const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() / ("ps2-native-recomp-lobbytest-" + unique);
    std::filesystem::create_directories(root);
    set_data_dir((root / "browser").string());

    NetplaySession host;
    ps2::host::LobbyWays ways;  // this test is about the DHT
    ways.dht = true;
    host.set_ways(ways);
    LobbyBrowser browser;
    std::string host_error, browser_error;
    std::atomic<bool> cancel_host{false};
    bool host_open = false;
    std::thread host_thread([&] {
        host_open = host.open(NetplaySession::Role::Host, "", 0, true, 6, 1700000000,
                              host_error, true, [&] { return !cancel_host.load(); }, {},
                              "SLUS-20312", "Test Room", (root / "host").string());
    });

    if (!browser.start("SLUS-20312", true, browser_error, true)) {
        cancel_host.store(true);
        host_thread.join();
        std::filesystem::remove_all(root);
        std::fprintf(stderr, "librats browser start failed: %s\n", browser_error.c_str());
        return 1;
    }
    bool found = false;
    ps2::host::LobbyRoom found_room;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
        browser.poll();
        for (const auto &room : browser.rooms()) {
            if (room.game_id == "SLUS-20312" && room.title == "Test Room" &&
                room.rollback_frames == 6 && room.pal && room.compatible && !room.in_progress &&
                room.address.size() == 64 && room.port != 0) {
                found = true;
                found_room = room;
                break;
            }
        }
        if (found) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    browser.stop();
    if (!found) {
        cancel_host.store(true);
        host_thread.join();
        host.close();
        std::filesystem::remove_all(root);
        std::fprintf(stderr, "librats room advertisement was not discovered: %s\n", browser_error.c_str());
        return 1;
    }

    const bool wrong_game_listed = expect_session(browser, "SLES-99999", true, found_room.address, false, browser_error);
    const bool different_region_listed = expect_session(browser, "SLUS_203.12", false, found_room.address, true, browser_error);
    cancel_host.store(true);
    host_thread.join();
    host.close();
    std::filesystem::remove_all(root);

    if (!wrong_game_listed || !different_region_listed || host_open) {
        std::fprintf(stderr, "lobby filtering or host cancellation failed (host: %s; browser: %s)\n",
                     host_error.c_str(), browser_error.c_str());
        return 1;
    }
    std::puts("PASS: global librats DHT/mDNS session listing, compatible/incompatible classification, PeerId listing and host cancellation");
    return 0;
}
