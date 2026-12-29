#pragma once

// How two players of the list get to each other: the host keeps its room in the list and dials whoever
// joins, the joining player asks for the host's address and dials it. Both do it over the very UDP socket the game uses afterwards, at the same
// moment, so that both routers let the other one through. A thread of its own does this beside the wait in netplay.cpp.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace librats { class Node; }

namespace ps2::host {

struct LobbyWays {
    bool list = false;       // the list of our server
    bool dht = false;        // the public network (DHT) may be used, but only while the list does not answer
    std::string room;        // joining: the room's id in the list
    std::string build;       // of this program (list_build)
    // Asked once, on the thread that waits, when the list does not answer and `dht` is false. May take as long as the player does.
    std::function<bool()> ask_dht;
    std::function<void(const std::string &)> say;  // what the window shows while the host waits
};

bool dht_possible();  // PS2_NETPLAY_DHT=0 and PS2_NETPLAY_LAN=0 take a way away altogether (for tests: nothing may show this PC's address)
bool lan_possible();

class LobbyMeet {
public:
    LobbyMeet(librats::Node &node, const std::string &data_dir, LobbyWays ways);  // before the node starts: adds the local network's search and the DHT
    ~LobbyMeet();
    LobbyMeet(const LobbyMeet &) = delete;
    LobbyMeet &operator=(const LobbyMeet &) = delete;

    void host(const std::string &game_id, bool pal, bool delayed);  // after the node has started
    void join(const std::string &host_peer);
    void look();             // from the thread that waits, often: questions and texts for the window
    std::string over() const;  // joining: why there will be no connection; "" as long as there may be one
    void stop();             // the two play, or it is over: no more requests, and the host's room leaves the list

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ps2::host
