#pragma once

#include "lobby_meet.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ps2::host {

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
    // Compares both machines. The host sends a player whose machine differs, who does not answer or who disappears away and waits for the next
    // one, as long as open() would have waited: false means that nobody came in time or that the wait was cancelled. The joining player gets
    // the reason. After it rollback_frames() and delay() are those agreed with the player who stayed.
    bool verify_initial_state(std::uint64_t state_hash, std::string &error);

    std::uint64_t rtc_epoch() const;
    std::uint32_t rollback_frames() const;
    int local_player() const;
    std::string local_peer_id() const;

    // Called once at each vblank. `replay` reads the already-recorded local input and the latest authoritative remote input.
    bool frame(std::uint64_t frame, bool replay, NetplayPad &local, NetplayPad &remote,
               std::uint64_t &rollback_from, std::string &error);

    bool confirm(std::uint64_t first, std::uint64_t last, bool &changed, std::string &error);
    bool check(std::uint64_t frame, std::uint64_t digest, std::string &error);

    // The other way to play, without going back: a button counts `frames` frames after it was pressed, for both players, so the other
    // player's is there in time. Nothing is guessed or played twice, and any renderer can draw. 0: rollback. kAuto: from the connection's
    // delay, measured at the start. Said before open(); both players must have chosen the same way, not the same number.
    static constexpr std::uint32_t kMaxDelay = 8, kAuto = 255;
    void set_delay(std::uint32_t frames);
    std::uint32_t delay() const;
    // Once at each vblank: takes this frame's sample of the own pad, gives back both pads that count in this frame, and waits for the
    // other player's if it is not there yet. `digest` stands for the machine up to here; a difference is reported some frames later.
    bool turn(std::uint64_t frame, std::uint64_t digest, NetplayPad &local, NetplayPad &remote, std::string &error);
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ps2::host
