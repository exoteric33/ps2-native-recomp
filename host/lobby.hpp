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
    // finds the way to it when the player joins.
    std::string address;
    std::string id;           // in the list of our server; empty: only found on the local network or the DHT
    long age = -1;            // seconds the room has waited; -1: not known
    bool other_version = false;  // the same game, built from another version of this project
    std::uint16_t port = 28960;
    std::uint32_t rollback_frames = 8;  // 0: buttons are delayed instead
    bool pal = true;
    bool compatible = true;   // same game serial and video region as the current runner
    bool in_progress = false; // host already has its second player; visible but not joinable
};

// What the menu hands to the program that it starts again as one side of a session (host/main.cpp), and the version main() tells the menu.
struct LobbyStart {
    bool pal = true;    // the region of this game in the list and between the two players: the disc's, or the one --pal / --ntsc forces
    std::string build;  // list_build() of this program's version
    std::string room;   // joining: the room's id in the list
    bool dht = false;   // the player said yes to the public network (DHT)
};
inline LobbyStart g_lobby_start;

// The open sessions of everybody: those in the list of our server and those on the local network, each once, the ones that can be joined first.
// Asks the list at the pace the server wants, and only between start() and stop(). The Mainline DHT, which shows this PC's address to
// strangers, is searched only with `dht`: when the server does not answer, and after a question.
// The browser and the joining game share a persistent librats identity directory.
class LobbyBrowser {
public:
    LobbyBrowser();
    ~LobbyBrowser();
    LobbyBrowser(const LobbyBrowser &) = delete;
    LobbyBrowser &operator=(const LobbyBrowser &) = delete;

    bool start(const std::string &game_id, bool pal, std::string &error, bool dht = false);
    void poll();
    void stop();
    const std::vector<LobbyRoom> &rooms() const;
    const std::string &status() const;
    bool list_fails() const;  // the list cannot be used now: time to offer the DHT (never while it is searched already)
    bool searches_dht() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ps2::host
