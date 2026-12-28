#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ps2::host {

struct LobbyRoom {
    std::string game_id;
    std::string title;
    // The librats PeerId (64 hex characters), not an IP address. NetplaySession
    // resolves this identity through librats DHT/mDNS when the player joins.
    std::string address;
    std::uint16_t port = 28960;
    std::uint32_t rollback_frames = 8;  // 0: buttons are delayed instead
    bool pal = true;
    bool compatible = true;   // same game serial and video region as the current runner
    bool in_progress = false; // host already has its second player; visible but not joinable
};

// Discovers advertised sessions through librats' Mainline DHT and mDNS subsystems.
// The browser lists all sessions it discovers; only matching, waiting sessions can be joined.
// DHT discovery is best-effort, not an authoritative global room directory.
// The browser and the game runner share a persistent librats identity directory.
class LobbyBrowser {
public:
    LobbyBrowser();
    ~LobbyBrowser();
    LobbyBrowser(const LobbyBrowser &) = delete;
    LobbyBrowser &operator=(const LobbyBrowser &) = delete;

    bool start(const std::string &game_id, bool pal, std::string &error);
    void refresh();
    void poll();
    void stop();
    const std::vector<LobbyRoom> &rooms() const;
    const std::string &status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ps2::host
