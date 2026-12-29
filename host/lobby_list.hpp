#pragma once

// The list of open netplay games on our server (server/lobby/): the requests, and what their answers mean. Requests go out
// through the system's own curl program, each in a thread of its own, so that nothing here ever makes the window or the end of the game wait.
// No librats and no window in here: tests/lobby_list.cpp runs it alone.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ps2::host {

// Where the list is, "" for none. PS2_LOBBY_SERVER names another one: https://host[:port], or http://127.0.0.1[:port] for tests; "0" turns it off.
std::string list_server();

class ListRequest {
public:
    static constexpr int kNoCurl = -1;  // there is no curl program on this PC
    struct Answer {
        int status = 0;  // HTTP's; 0: no answer
        std::string body;
    };
    ListRequest() = default;
    ~ListRequest() { cancel(); }
    ListRequest(const ListRequest &) = delete;
    ListRequest &operator=(const ListRequest &) = delete;

    // GET without a body, POST with one. `seconds`: the longest it may take
    void start(const std::string &path, const std::string &body, int seconds);
    bool running() const { return state_ != nullptr; }  // until its answer was taken
    std::optional<Answer> take();                       // the answer, once it is there
    void cancel();                                      // ends the curl process; does not wait for it
    // For /leave when the game ends: nobody reads the answer, and the curl process (5 seconds at most) may outlive this one.
    static void send_off(const std::string &path, const std::string &body);

    struct State;

private:
    std::shared_ptr<State> state_;
};

// --- what the answers say. Everything that does not have the form the protocol gives it is left out.

struct ListedGame {
    std::string id, peer, serial, name, build;
    bool pal = true;
    int delay = 1;
    long age = 0;
};
struct Meeting {
    std::string peer, address;  // "203.0.113.5:50211"
};
bool read_rooms(const std::string &body, std::vector<ListedGame> &rooms, int &again);
bool read_joiners(const std::string &body, std::vector<Meeting> &joiners);
bool read_host(const std::string &body, Meeting &host);
// The server's own sentence, "" when the body is not one of its refusals (Cloudflare's pages). `again`: -1 when it has none
std::string read_refusal(const std::string &body, int &again);

// How long to wait before the same request goes out again, in seconds: as the server says, else 5, 10, 20, 40 and then always 60.
class ListPace {
public:
    int after(const ListRequest::Answer &answer);
    int failures() const { return failures_; }  // in a row, without any word from our server

private:
    int failures_ = 0;
};

std::string list_serial(const std::string &game_id);   // "SLUS-20123" for that and for "SLUS_201.23"; "" for a game without a disc number
// PAL or NTSC, from the number (SLES, SCES, SCED: Europe). The console only knows it once the game has set its picture, too late for a host that waits before the start.
bool list_pal(const std::string &game_id, bool otherwise);
// The first 10 digits of the version a program was built from, out of "git 63decf2d00", "63decf2d00" or the log's whole line; ten zeros when it
// does not say one (no git, a zip that was never updated).
inline constexpr char kUnknownBuild[] = "0000000000";
std::string list_build(const std::string &version);
std::string list_token();                              // 32 random digits
std::string host_body(const std::string &token, const std::string &peer, const std::string &serial, bool pal, bool delay, const std::string &build, std::uint16_t port);
std::string join_body(const std::string &id, const std::string &peer, std::uint16_t port);
std::string leave_body(const std::string &token);
bool is_room_id(const std::string &text);

}  // namespace ps2::host
