#pragma once

#include "lobby_meet.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ps2::host {

// The parts that differ between this PC's list and the other one's, in the order of the first; a part that only one of them has counts as different.
// One that either side does not know (hash 0) does not.
std::vector<NetplayPart> netplay_differences(const std::vector<NetplayPart> &own, const std::vector<NetplayPart> &other);
// What the players read when the games do not start the same because of this part: what is different and what to do about it.
std::string netplay_start_message(const std::string &part);
// What the players read when the games part while playing. `where` says in words what differs now; `different_at_start` names the parts that
// were different at the start and let in, and each of them that can make two games part adds a line with the reason and what to do.
std::string netplay_parted_message(std::uint64_t frame, const std::string &where, const std::set<std::string> &different_at_start);

// The host's memory card on its way to the joining player. Packed: the pages in use one after the other, then one bit for each page of the card
// (the first page is the highest bit of the first byte) that says whether it is among them. A page that is not is empty: 528 times 0xFF.
constexpr std::size_t kNetplayCardPage = 528, kNetplayCardPages = 16384, kNetplayCardBytes = kNetplayCardPage * kNetplayCardPages;
std::vector<std::uint8_t> netplay_pack_card(const std::vector<std::uint8_t> &image);  // empty when it is not a card image
std::uint64_t netplay_card_hash(const std::uint8_t *image, std::size_t size);
std::uint32_t netplay_card_pieces(std::size_t packed_size);
std::vector<std::uint8_t> netplay_card_piece(const std::vector<std::uint8_t> &packed, std::uint32_t index);  // the message with this piece

// The joining player's side of it. Everything it is given comes from somebody else's PC: nothing is written outside one buffer of a card's
// size, and nothing comes out of it but a whole card with the hash that was announced.
class NetplayCardIn {
public:
    bool begin(std::uint32_t packed_size, std::uint64_t hash);  // false: no card has this size
    bool take(const std::uint8_t *message, std::size_t size);   // a piece in any order; false: not one, or one that is here already
    std::uint32_t pieces() const { return pieces_; }
    std::uint32_t have() const { return have_; }                // so many from the first one on, without a gap
    bool complete() const { return pieces_ && have_ == pieces_; }
    bool finish(std::vector<std::uint8_t> &image);              // false: not complete, or not the card that was announced
private:
    std::vector<std::uint8_t> data_;
    std::vector<bool> here_;
    std::uint32_t pieces_ = 0, have_ = 0;
    std::uint64_t hash_ = 0;
};

// Two-player rollback transport over librats. The host is player 1; the joining
// player identifies the host by its stable, authenticated librats PeerId.
class NetplaySession {
public:
    // PS2 RTC stores two BCD digits for years 2000 through 2099 (UTC+9).
    static constexpr bool valid_epoch(std::uint64_t seconds) {
        return seconds >= 946684800ull - 32400 && seconds < 4102444800ull - 32400;
    }
    enum class Role { Host, Client };

    NetplaySession();
    ~NetplaySession();
    NetplaySession(const NetplaySession &) = delete;
    NetplaySession &operator=(const NetplaySession &) = delete;

    // Which ways lead to the other player besides the local network and a direct address (said before open()): the list, the DHT.
    void set_ways(LobbyWays ways);

    // Host listens on `port`; client finds a 64-character PeerId through the list, the local
    // network or the DHT (or accepts a direct host:port for manual diagnostics).
    // The host can publish a lobby room while waiting. Whoever finds it may join: the first one with the same game is
    // player 2, and nobody after that is let in (unless verify_initial_state sends the first one away).
    bool open(Role role, const std::string &address, std::uint16_t port, bool pal, std::uint32_t rollback_frames,
              std::uint64_t preferred_epoch, std::string &error, bool wait_for_lobby_peer = false,
              const std::function<bool()> &cancel_wait = {}, const std::function<void()> &pump_events = {},
              const std::string &game_id = {}, const std::string &room_title = {},
              const std::string &data_dir_override = {});
    // The host's memory card counts for both. The host says what it has before verify_initial_state(), which sends it to each player who comes, before
    // the comparison. The joining player takes it between open() and verify_initial_state() and lets its game use it, in memory only; false: the
    // session is over, and `error` says why. (A joining player who does not ask for it gets it in verify_initial_state(), and it is dropped.)
    void set_card(bool present, const std::vector<std::uint8_t> &image);
    bool receive_card(bool &present, std::vector<std::uint8_t> &image, std::string &error);
    // Compares both machines. The host sends a player whose machine differs, who does not answer or who disappears away and waits for the next
    // one, as long as open() would have waited: false means that nobody came in time or that the wait was cancelled. The joining player gets
    // the reason: the first part that differs and ends the session. Both logs get the whole list. After it rollback_frames() and delay() are
    // those agreed with the player who stayed.
    bool verify_initial_state(const std::vector<NetplayPart> &parts, std::string &error);

    std::uint64_t rtc_epoch() const;
    std::uint32_t rollback_frames() const;
    int local_player() const;
    std::string local_peer_id() const;

    // Called once at each vblank. `replay` reads the already-recorded local input and the latest authoritative remote input.
    bool frame(std::uint64_t frame, bool replay, NetplayPad &local, NetplayPad &remote,
               std::uint64_t &rollback_from, std::string &error);

    bool confirm(std::uint64_t first, std::uint64_t last, bool &changed, std::string &error);
    // Compares the parts of both machines. A part the game cannot see (NetplayPart::ends) is one line in the log when it differs, once a session.
    bool check(std::uint64_t frame, const std::vector<NetplayPart> &parts, std::string &error);

    // The other way to play, without going back: a button counts `frames` frames after it was pressed, for both players, so the other
    // player's is there in time. Nothing is guessed or played twice, and any renderer can draw. 0: rollback. kAuto: from the connection's
    // delay, measured at the start. Said before open(); both players must have chosen the same way, not the same number.
    static constexpr std::uint32_t kMaxDelay = 8, kAuto = 255;
    void set_delay(std::uint32_t frames);
    std::uint32_t delay() const;
    // Once at each vblank: takes this frame's sample of the own pad, gives back both pads that count in this frame, and waits for the
    // other player's if it is not there yet. `parts` stands for the machine up to here and is looked at every 50 PAL or 60 NTSC frames (else it
    // may be empty); a difference is reported some frames later, as with check().
    bool turn(std::uint64_t frame, const std::vector<NetplayPart> &parts, NetplayPad &local, NetplayPad &remote, std::string &error);
    // The other player is told that this one leaves, and with `graphics_lost` that it is because the graphics driver stopped here.
    void close(bool graphics_lost = false);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ps2::host
