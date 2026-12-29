#include "netplay.hpp"
#include "librats_support.hpp"

#include <librats/node/node.h>
#include <librats/peer/peer_id.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace ps2::host {
namespace {
constexpr char kProtocol[] = "ps2-native-recomp/netplay/2";  // 2: also delayed buttons. Older builds do not see each other's sessions
constexpr char kNetplayChannel[] = "ps2-native-recomp/netplay-v1";
constexpr char kLobbyChannel[] = "ps2-native-recomp/lobby-v1";
constexpr std::array<std::uint8_t, 8> kMagic{'P', 'S', '2', 'R', 'N', 'P', '0', '2'};
constexpr std::uint8_t kVersion = 4;  // 4: control messages say in byte 10 whether buttons are delayed or frames taken back
constexpr std::uint8_t kHello = 1, kWelcome = 2, kReady = 3, kStart = 4, kReject = 5, kInput = 6, kAck = 7, kDigest = 8,
                       kPing = 9, kPong = 10, kLeave = 11;
constexpr std::size_t kControlSize = 36, kInputHeaderSize = 16, kInputEntrySize = 17, kRedundancy = 8;
constexpr std::size_t kMaxPacket = kInputHeaderSize + kRedundancy * kInputEntrySize;  // the longest message of this protocol
constexpr auto kHandshakeRetry = std::chrono::milliseconds(300);
constexpr auto kHandshakeTimeout = std::chrono::seconds(45);
// The host compares its game with one player at a time and goes on to the next one when that fails. A game answers within a second or two; one
// that says hello and then nothing holds the room for this long at most.
constexpr auto kCompareTimeout = std::chrono::seconds(15);
// So long the same player is refused after that. Nobody has ended the game, copied a memory card and joined again in half a minute, so whoever
// comes sooner brings the same game. A lost connection may be back at once: only a program that joins and leaves in a loop meets the 5 s.
constexpr auto kRefuseSameGame = std::chrono::seconds(30), kRefuseLost = std::chrono::seconds(5);
constexpr std::size_t kMaxRefused = 64;
constexpr unsigned kMaxPlayerLines = 200;  // in the log, for one session
// Why a player is not let in (the status of kReject)
constexpr std::uint32_t kOtherRegion = 1, kOtherGame = 2, kOtherWayToPlay = 4, kOtherStart = 5, kNoAnswer = 6;
constexpr std::array<std::uint8_t, 8> kLobbyMagic{'P', 'S', '2', 'L', 'B', 'R', '0', '2'};
constexpr std::uint8_t kLegacyLobbyVersion = 1;
constexpr std::uint8_t kGlobalLobbyVersion = 2;
constexpr std::uint8_t kLobbyQuery = 1;
constexpr std::uint8_t kLobbyAdvert = 2;
constexpr std::uint8_t kLobbyWaiting = 0;
constexpr std::uint8_t kLobbyInProgress = 1;

void put_u32(std::uint8_t *out, std::uint32_t value) {
    out[0] = static_cast<std::uint8_t>(value >> 24);
    out[1] = static_cast<std::uint8_t>(value >> 16);
    out[2] = static_cast<std::uint8_t>(value >> 8);
    out[3] = static_cast<std::uint8_t>(value);
}
std::uint32_t get_u32(const std::uint8_t *in) {
    return (std::uint32_t(in[0]) << 24) | (std::uint32_t(in[1]) << 16) | (std::uint32_t(in[2]) << 8) | in[3];
}
void put_u64(std::uint8_t *out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) out[i] = static_cast<std::uint8_t>(value >> (56 - i * 8));
}
std::uint64_t get_u64(const std::uint8_t *in) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value = (value << 8) | in[i];
    return value;
}
std::uint64_t game_id_hash(const std::string &game_id) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const unsigned char c : game_id) { hash ^= c; hash *= 1099511628211ull; }
    return hash;
}
std::uint64_t clock_us() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool same_pad(const NetplayPad &a, const NetplayPad &b) {
    return a.buttons == b.buttons && std::memcmp(a.axes, b.axes, sizeof a.axes) == 0 && a.l2 == b.l2 &&
           a.r2 == b.r2 && a.connected == b.connected;
}
void encode_pad(std::uint8_t *out, const NetplayPad &pad) {
    out[0] = static_cast<std::uint8_t>(pad.buttons >> 8);
    out[1] = static_cast<std::uint8_t>(pad.buttons);
    std::memcpy(out + 2, pad.axes, sizeof pad.axes);
    out[6] = pad.l2;
    out[7] = pad.r2;
    out[8] = pad.connected ? 1 : 0;
}
NetplayPad decode_pad(const std::uint8_t *in) {
    NetplayPad pad;
    pad.buttons = static_cast<std::uint16_t>((std::uint16_t(in[0]) << 8) | in[1]);
    std::memcpy(pad.axes, in + 2, sizeof pad.axes);
    pad.l2 = in[6];
    pad.r2 = in[7];
    pad.connected = in[8] != 0;
    return pad;
}
std::array<std::uint8_t, kControlSize> control_packet(std::uint8_t type, bool pal, std::uint32_t window,
                                                       std::uint64_t epoch, std::uint64_t hash,
                                                       std::uint32_t status = 0, bool delayed = false) {
    std::array<std::uint8_t, kControlSize> packet{};
    std::copy(kMagic.begin(), kMagic.end(), packet.begin());
    packet[8] = type;
    packet[9] = kVersion;
    packet[10] = delayed ? 1 : 0;
    packet[11] = pal ? 1 : 0;
    put_u32(packet.data() + 12, window);
    put_u64(packet.data() + 16, epoch);
    put_u64(packet.data() + 24, hash);
    put_u32(packet.data() + 32, status);
    return packet;
}
bool valid_packet(const std::uint8_t *data, std::size_t size) {
    return data && size >= 10 && std::equal(kMagic.begin(), kMagic.end(), data) && data[9] == kVersion;
}
bool valid_lobby_query(const std::uint8_t *data, std::size_t size, const std::string &game_id,
                       bool pal, std::uint8_t &query_version) {
    if (!data || size < 16 || !std::equal(kLobbyMagic.begin(), kLobbyMagic.end(), data) ||
        data[9] != kLobbyQuery) return false;
    query_version = data[8];
    const std::size_t game_size = data[12], title_size = data[13];
    if (title_size != 0 || size != 16 + game_size) return false;
    if (query_version == kLegacyLobbyVersion) {
        if ((data[10] != 0) != pal || game_size == 0 || game_size > 120) return false;
        return std::string(reinterpret_cast<const char *>(data + 16), game_size) == game_id;
    }
    // Version 2 is a global query. Game id and region are intentionally wildcarded;
    // the browser filters the complete session advertisements locally.
    return query_version == kGlobalLobbyVersion && data[10] == 0xFF && game_size == 0;
}
std::vector<std::uint8_t> make_lobby_advert(const std::string &game_id, const std::string &title,
                                             bool pal, std::uint16_t port, std::uint32_t window,
                                             std::uint8_t version, bool in_progress, bool delayed) {
    auto safe = [](const std::string &text) {
        std::string result;
        for (unsigned char c : text) {
            if (result.size() >= 120) break;
            if (c >= 32 && c <= 126) result.push_back(static_cast<char>(c));
        }
        return result;
    };
    const std::string game = safe(game_id);
    const std::string name = safe(title);
    const std::size_t text_offset = version == kGlobalLobbyVersion ? 17 : 16;
    std::vector<std::uint8_t> packet(text_offset + game.size() + name.size());
    std::copy(kLobbyMagic.begin(), kLobbyMagic.end(), packet.begin());
    packet[8] = version;
    packet[9] = kLobbyAdvert;
    packet[10] = static_cast<std::uint8_t>((pal ? 1 : 0) | (delayed ? 2 : 0));
    packet[11] = static_cast<std::uint8_t>(std::clamp<std::uint32_t>(window, 2, 8));
    packet[12] = static_cast<std::uint8_t>(game.size());
    packet[13] = static_cast<std::uint8_t>(name.size());
    packet[14] = static_cast<std::uint8_t>(port >> 8);
    packet[15] = static_cast<std::uint8_t>(port);
    if (version == kGlobalLobbyVersion) packet[16] = in_progress ? kLobbyInProgress : kLobbyWaiting;
    if (!game.empty()) std::memcpy(packet.data() + text_offset, game.data(), game.size());
    if (!name.empty()) std::memcpy(packet.data() + text_offset + game.size(), name.data(), name.size());
    return packet;
}

constexpr const char *kOtherWay = "One of you plays with --netplay-delay and the other with --netplay-rollback. Both players need the same one.";
// Shown in the window, so it names what a player can do about it. The memory card is the usual one: each player has saves of their own.
constexpr const char *kDifferentStart = "The two games do not start the same. Both players need the same build of the game, the same settings and a copy of the same memory card file.";

const char *refusal(std::uint32_t status) {
    switch (status) {
        case kOtherRegion: return "the host uses a different video region (PAL/NTSC)";
        case kOtherWayToPlay: return kOtherWay;
        case kOtherStart: return kDifferentStart;
        case kNoAnswer: return "The host got no answer from your game. Please try again in half a minute.";
        default: return "the host selected a different PS2 game serial";
    }
}

}  // namespace

struct NetplaySession::Impl {
    struct Inbound {
        librats::PeerId peer;
        std::vector<std::uint8_t> bytes;
    };

    std::unique_ptr<librats::Node> node;
    LobbyWays ways;
    std::unique_ptr<LobbyMeet> meet;       // while the players look for each other; never outlives the node
    std::optional<librats::PeerId> peer;
    std::optional<librats::PeerId> requested_peer;
    mutable std::mutex inbox_mutex;
    std::condition_variable arrived;
    std::deque<Inbound> inbox;
    std::optional<librats::PeerId> only;  // the other player, once there is one (guarded by inbox_mutex)
    std::atomic<bool> overflow{false};
    std::map<std::uint64_t, std::uint64_t> digests;
    std::function<void()> pump;
    std::function<bool()> running;
    std::vector<std::uint8_t> lobby_advert_legacy;
    std::vector<std::uint8_t> lobby_advert_global;
    std::mutex lobby_advert_mutex;
    std::atomic<bool> advertise_lobby{false};
    std::atomic<bool> lobby_advert_ready{false};
    std::atomic<bool> lobby_session_in_progress{false};
    Role role = Role::Host;
    std::uint64_t epoch = 0, current_frame = 0, rollback_pending = UINT64_MAX;
    std::uint32_t window = 8, sequence = 0;
    std::uint32_t delay = 0;               // 0: rollback
    std::uint64_t first_turn = 0;
    unsigned unsent = 0;                   // packets in a row that could not be sent; each carries the last kRedundancy samples
    std::map<std::uint64_t, std::uint64_t> own_digests;
    std::atomic<bool> left{false};         // the other player closed the game
    std::atomic<bool> dropped{false};      // the connection to the other player is gone; only the start asks this
    struct Refused { std::uint32_t status; std::chrono::steady_clock::time_point until; };
    std::map<librats::PeerId, Refused> refused;           // host: who was sent away a moment ago
    std::chrono::steady_clock::time_point wait_until{};   // host: counts from the start, not from the last player
    std::string last_refusal;                             // host: for the message when nobody else came
    std::uint32_t own_window = 8, own_delay = 0;          // as asked for, before a player changed them
    unsigned player_lines = 0;
    std::string room_title;
    std::mutex ping_mutex;
    std::vector<double> round_trips;       // milliseconds
    bool pal = true, opened = false, verified = false, failed = false;
    std::string game_id;
    std::map<std::uint64_t, NetplayPad> local_inputs, remote_inputs, used_remote;

    // Everybody who is connected can send here, strangers from the session list too: nothing long is stored, and nothing from
    // anybody else once the other player is known, so that a third party can neither fill the memory nor end the game.
    void queue(const librats::PeerId &source, librats::ByteView bytes) {
        if (bytes.size() > kMaxPacket) return;
        std::lock_guard<std::mutex> lock(inbox_mutex);
        if (only && source != *only) return;
        if (!only && role == Role::Host) {  // waiting: one hello of each player is all there is to know
            if (bytes.size() != kControlSize || !valid_packet(bytes.data(), bytes.size()) || bytes.data()[8] != kHello) return;
            if (std::any_of(inbox.begin(), inbox.end(), [&](const Inbound &message) { return message.peer == source; })) return;
        }
        if (inbox.size() >= 2048) { if (only) overflow = true; return; }
        inbox.push_back({source, bytes.to_bytes()});
        arrived.notify_one();
    }
    // What is answered at once, on the library's thread: the emulation looks at its messages only once a frame.
    bool quick(const librats::Peer &source, librats::ByteView bytes) {
        if (bytes.size() != kControlSize || !valid_packet(bytes.data(), bytes.size())) return false;
        const std::uint8_t type = bytes.data()[8];
        if (type != kPing && type != kPong && type != kLeave) return false;
        {
            std::lock_guard<std::mutex> lock(inbox_mutex);
            if (!only || source.id() != *only) return true;
        }
        if (type == kPing) {
            const auto answer = control_packet(kPong, pal, 0, 0, get_u64(bytes.data() + 24));
            source.send(kNetplayChannel, librats::ByteView(answer.data(), answer.size()));
        } else if (type == kPong) {
            const double ms = (static_cast<double>(clock_us()) - static_cast<double>(get_u64(bytes.data() + 24))) / 1000.0;
            std::lock_guard<std::mutex> lock(ping_mutex);
            if (ms >= 0 && ms < 10000 && round_trips.size() < 64) round_trips.push_back(ms);
        } else {
            left = true;
        }
        return true;
    }
    void play_with(const librats::PeerId &other) {
        peer = other;
        std::lock_guard<std::mutex> lock(inbox_mutex);
        only = other;
        left = dropped = false;
        std::erase_if(inbox, [&](const Inbound &message) { return message.peer != other; });
    }
    std::vector<Inbound> take_inbox() {
        std::vector<Inbound> out;
        std::lock_guard<std::mutex> lock(inbox_mutex);
        out.reserve(inbox.size());
        while (!inbox.empty()) { out.push_back(std::move(inbox.front())); inbox.pop_front(); }
        return out;
    }
    bool send_to(const librats::PeerId &to, const std::uint8_t *data, std::size_t size,
                 librats::SendOptions options = {}) {
        if (!node) return false;
        return node->send(to, kNetplayChannel, librats::ByteView(data, size), options);
    }
    bool send_control_to(const librats::PeerId &to, std::uint8_t type, std::uint64_t hash = 0,
                         std::uint32_t status = 0) {
        const auto packet = control_packet(type, pal, window, epoch, hash, status, delay != 0);
        return send_to(to, packet.data(), packet.size());
    }
    bool send_control(std::uint8_t type, std::uint64_t hash = 0, std::uint32_t status = 0) {
        return peer && send_control_to(*peer, type, hash, status);
    }
    void advertise(bool in_progress) {
        if (!advertise_lobby.load(std::memory_order_acquire)) return;
        const std::string &name = room_title.empty() ? game_id : room_title;
        std::lock_guard<std::mutex> lock(lobby_advert_mutex);
        lobby_session_in_progress.store(in_progress, std::memory_order_release);
        lobby_advert_legacy = make_lobby_advert(game_id, name, pal, node->listen_port(), window, kLegacyLobbyVersion, false, delay != 0);
        lobby_advert_global = make_lobby_advert(game_id, name, pal, node->listen_port(), window, kGlobalLobbyVersion, in_progress, delay != 0);
    }
    // Everything one player leaves behind: the next one must find the session as the first one did. The clock (epoch) belongs to the host's
    // machine and stays.
    void forget_player() {
        {
            std::lock_guard<std::mutex> lock(inbox_mutex);
            inbox.clear();
            only.reset();
            left = dropped = overflow = false;
        }
        peer.reset();
        {
            std::lock_guard<std::mutex> lock(ping_mutex);
            round_trips.clear();
        }
        verified = failed = false;
        window = own_window;
        delay = own_delay;
        digests.clear();
        own_digests.clear();
        local_inputs.clear();
        remote_inputs.clear();
        used_remote.clear();
        rollback_pending = UINT64_MAX;
        first_turn = current_frame = 0;
        sequence = unsent = 0;
    }
    // The host's player 2 does not become one. The other side has been told already, or cannot be told.
    void send_away(std::uint32_t status, const std::string &why, std::chrono::seconds refuse) {
        const auto now = std::chrono::steady_clock::now();
        if (++player_lines <= kMaxPlayerLines)
            std::fprintf(stderr, "[netplay] player 2 (%s) did not get in: %s Waiting for the next one%s\n", peer->short_hex().c_str(),
                         why.c_str(), player_lines == kMaxPlayerLines ? " (no more lines about players from here on)" : "");
        last_refusal = why;
        std::erase_if(refused, [&](const auto &entry) { return entry.second.until <= now; });
        if (refused.size() >= kMaxRefused)
            refused.erase(std::min_element(refused.begin(), refused.end(), [](const auto &a, const auto &b) { return a.second.until < b.second.until; }));
        refused[*peer] = {status, now + refuse};
        forget_player();
        advertise(false);
    }
    void lost_player() {
        const std::string why = gone();
        send_away(kNoAnswer, why, kRefuseLost);
    }
    // Host: until somebody with the same game says hello. False: nobody came in time, or the wait was cancelled.
    bool wait_for_player(std::string &error) {
        while (std::chrono::steady_clock::now() < wait_until) {
            if (pump) pump();
            if (meet) meet->look();
            if (running && !running()) { error = "netplay host wait was cancelled"; return false; }
            for (const auto &message : take_inbox()) {  // only hellos, one of each player (queue)
                const std::uint8_t *packet = message.bytes.data();
                std::uint32_t status = 0;
                if ((packet[11] != 0) != pal) status = kOtherRegion;
                else if (get_u64(packet + 24) != game_id_hash(game_id)) status = kOtherGame;
                else if ((packet[10] != 0) != (delay != 0)) status = kOtherWayToPlay;
                else if (const auto it = refused.find(message.peer); it != refused.end() && std::chrono::steady_clock::now() < it->second.until) status = it->second.status;
                if (status) {
                    send_control_to(message.peer, kReject, 0, status);
                    continue;
                }
                play_with(message.peer);
                window = std::min(window, std::clamp<std::uint32_t>(get_u32(packet + 12), 2, 8));
                advertise(true);
                if (!send_control(kWelcome)) {
                    lost_player();
                    break;
                }
                if (player_lines < kMaxPlayerLines) say_connected();
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        error = "timed out waiting for player 2";
        if (!last_refusal.empty()) error += ". The last one who came did not get in: " + last_refusal;
        return false;
    }
    void say_connected() const {
        std::fprintf(stderr, "[netplay] %s connected through librats; peer %s; rollback window %u frames; shared RTC epoch %llu\n",
                     role == Role::Host ? "player 1" : "player 2", peer ? peer->short_hex().c_str() : "unknown",
                     window, static_cast<unsigned long long>(epoch));
    }
    // Host: is the player's machine the same as this one? False: that player is forgotten, or `error` says why the session is over.
    bool compare_with_player(std::uint64_t state_hash, std::string &error) {
        const auto deadline = std::chrono::steady_clock::now() + kCompareTimeout;
        auto next_send = std::chrono::steady_clock::time_point{};
        bool started = false;
        for (;;) {
            if (pump) pump();
            if (running && !running()) { error = "netplay host wait was cancelled"; return false; }
            const bool lost = left || dropped;  // asked before the messages are taken: what came before the end still counts
            if (std::chrono::steady_clock::now() >= next_send) {
                send_control(started ? kStart : kWelcome, started ? state_hash : 0);
                next_send = std::chrono::steady_clock::now() + kHandshakeRetry;
            }
            for (const auto &message : take_inbox()) {
                const auto &packet = message.bytes;
                // The first sample can share the same receive batch as the start ACK.
                if (packet.size() >= kInputHeaderSize && valid_packet(packet.data(), packet.size()) && packet[8] == kInput) {
                    queue(message.peer, librats::ByteView(packet));
                    continue;
                }
                if (packet.size() != kControlSize || !valid_packet(packet.data(), packet.size())) continue;
                if (packet[8] == kHello) {
                    send_control(kWelcome);
                } else if (packet[8] == kReady) {
                    if (get_u64(packet.data() + 24) != state_hash) {
                        send_control(kStart, state_hash, 2);
                        send_away(kOtherStart, kDifferentStart, kRefuseSameGame);
                        return false;
                    }
                    started = true;
                    send_control(kStart, state_hash);
                } else if (packet[8] == kAck && started) {
                    return true;
                }
            }
            if (lost) { lost_player(); return false; }
            if (overflow || std::chrono::steady_clock::now() >= deadline) {
                send_control(kReject, 0, kNoAnswer);
                send_control(kLeave);  // for one who has begun already, because only the last answer did not come
                send_away(kNoAnswer, overflow ? "It sent too much." : "It did not answer in time.", kRefuseSameGame);
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    // How long a button is on its way: half a round trip of the slower ones, in frames, and one frame for the turn of both games.
    double measure_delay() {
        double way = 0;
        for (int i = 0; i < 12; ++i) {
            send_control(kPing, clock_us());
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (pump) pump();
        }
        {
            std::lock_guard<std::mutex> lock(ping_mutex);
            std::sort(round_trips.begin(), round_trips.end());
            if (!round_trips.empty()) way = round_trips[round_trips.size() * 3 / 4] / 2;
        }
        if (delay == kAuto) delay = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::ceil(way / (pal ? 20.0 : 1000.0 / 60.0))) + 1, 2, kMaxDelay);
        return way;
    }
    void reset() {
        advertise_lobby.store(false, std::memory_order_release);
        lobby_advert_ready.store(false, std::memory_order_release);
        lobby_session_in_progress.store(false, std::memory_order_release);
        meet.reset();
        if (node) {
            if (opened && send_control(kLeave)) std::this_thread::sleep_for(std::chrono::milliseconds(100));  // or the other one waits 30 s
            node->stop();
            node.reset();
        }
        forget_player();
        requested_peer.reset();
        {
            std::lock_guard<std::mutex> lock(lobby_advert_mutex);
            lobby_advert_legacy.clear();
            lobby_advert_global.clear();
        }
        opened = false;
        refused.clear();
        last_refusal.clear();
        player_lines = 0;
        epoch = 0;
        game_id.clear();
    }
    NetplayPad predict_remote(std::uint64_t frame) const {
        if (const auto exact = remote_inputs.find(frame); exact != remote_inputs.end()) return exact->second;
        auto it = remote_inputs.lower_bound(frame);
        if (it == remote_inputs.begin()) return NetplayPad{};
        --it;
        return it->second;
    }
    void prune(std::uint64_t frame) {
        const std::uint64_t keep_from = frame > std::uint64_t(window) + 16 ? frame - window - 16 : 0;
        auto erase_old = [keep_from](auto &history) { history.erase(history.begin(), history.lower_bound(keep_from)); };
        erase_old(local_inputs);
        erase_old(used_remote);
        auto cut = remote_inputs.lower_bound(keep_from);
        if (cut != remote_inputs.begin()) { auto keep = std::prev(cut); remote_inputs.erase(remote_inputs.begin(), keep); }
    }
    void receive_inputs() {
        const auto messages = take_inbox();
        for (const auto &message : messages) {
            if (!peer || message.peer != *peer) continue;
            const auto &buffer = message.bytes;
            const std::size_t size = buffer.size();
            if (size == kControlSize && valid_packet(buffer.data(), size) && buffer[8] == kDigest) {
                const auto at = get_u64(buffer.data() + 16);
                if (delay) {  // compared when both are there; the other one is at most two delays ahead or behind
                    if (at > current_frame + 4 * kMaxDelay || digests.size() > 16) failed = true;
                    else digests.emplace(at, get_u64(buffer.data() + 24));
                    continue;
                }
                if (at < current_frame || at - current_frame > window || !digests.emplace(at, get_u64(buffer.data() + 24)).second)
                    failed = true;
                continue;
            }
            if (size < kInputHeaderSize || !valid_packet(buffer.data(), size) || buffer[8] != kInput) continue;
            const std::uint8_t count = buffer[10];
            if (count > kRedundancy || size != kInputHeaderSize + count * kInputEntrySize) continue;
            for (std::uint8_t i = 0; i < count; ++i) {
                const std::uint8_t *entry = buffer.data() + kInputHeaderSize + i * kInputEntrySize;
                const std::uint64_t frame = get_u64(entry);
                const NetplayPad sample = decode_pad(entry + 8);
                // With delay the other side may stand one frame past our last sample, and its own sample is for up to kMaxDelay frames later.
                if (frame > current_frame && frame - current_frame > (delay ? kMaxDelay + 1 : window)) { failed = true; return; }
                if (current_frame > frame && current_frame - frame > window + kRedundancy) {
                    if (delay) continue;  // played long ago
                    failed = true;
                    return;
                }
                const auto prior = remote_inputs.find(frame);
                if (prior != remote_inputs.end()) {
                    if (!same_pad(prior->second, sample)) failed = true;
                    continue;
                }
                remote_inputs[frame] = sample;
                const auto used = used_remote.find(frame);
                if (used != used_remote.end() && frame <= current_frame && !same_pad(used->second, sample)) {
                    if (current_frame - frame > window) {
                        failed = true;
                        std::fprintf(stderr, "[netplay] remote input for frame %llu arrived outside the %u-frame rollback window\n",
                                     static_cast<unsigned long long>(frame), window);
                        return;
                    }
                    rollback_pending = std::min(rollback_pending, frame);
                }
            }
        }
    }
    // why nothing can be sent any more, or nothing comes
    const char *gone() const { return left ? "The other player has left the game." : "The connection to the other player is lost."; }
    template<class Ready>
    bool wait_for(Ready ready, std::string &error) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        for (;;) {
            receive_inputs();
            if (failed || overflow) error = "invalid input history or netplay queue overflow";
            else if (ready()) return true;
            else if (left) error = gone();
            else if (running && !running()) error = "netplay wait cancelled";
            else if (std::chrono::steady_clock::now() >= deadline) error = "No answer from the other player for 30 seconds.";
            else {
                if (pump) pump();
                std::unique_lock<std::mutex> lock(inbox_mutex);
                arrived.wait_for(lock, std::chrono::milliseconds(1), [this] { return !inbox.empty() || left; });
                continue;
            }
            failed = true;
            return false;
        }
    }
    bool send_inputs(std::uint64_t frame) {
        if (!peer) return false;
        std::vector<std::pair<std::uint64_t, NetplayPad>> samples;
        auto it = local_inputs.upper_bound(frame);
        while (it != local_inputs.begin() && samples.size() < kRedundancy) {
            --it;
            samples.emplace_back(it->first, it->second);
        }
        std::reverse(samples.begin(), samples.end());
        std::vector<std::uint8_t> packet(kInputHeaderSize + samples.size() * kInputEntrySize);
        std::copy(kMagic.begin(), kMagic.end(), packet.begin());
        packet[8] = kInput;
        packet[9] = kVersion;
        packet[10] = static_cast<std::uint8_t>(samples.size());
        packet[11] = 0;
        put_u32(packet.data() + 12, ++sequence);
        for (std::size_t i = 0; i < samples.size(); ++i) {
            std::uint8_t *entry = packet.data() + kInputHeaderSize + i * kInputEntrySize;
            put_u64(entry, samples[i].first);
            encode_pad(entry + 8, samples[i].second);
        }
        // Default delivery is reliable. Live packets expire during ordinary stalls.
        return send_to(*peer, packet.data(), packet.size());
    }
};

NetplaySession::NetplaySession() : impl_(std::make_unique<Impl>()) {}
NetplaySession::~NetplaySession() { close(); }

bool NetplaySession::open(Role role, const std::string &address, std::uint16_t port, bool pal,
                          std::uint32_t rollback_frames, std::uint64_t preferred_epoch, std::string &error,
                          bool wait_for_lobby_peer, const std::function<bool()> &cancel_wait,
                          const std::function<void()> &pump_events, const std::string &game_id,
                          const std::string &room_title, const std::string &data_dir_override) {
    close();
    Impl &p = *impl_;
    if (role == Role::Host) {
        p.epoch = preferred_epoch ? preferred_epoch : static_cast<std::uint64_t>(std::time(nullptr));
        if (!valid_epoch(p.epoch)) { error = "host RTC must be in 2000-2099"; return false; }
    }
    p.role = role;
    p.pump = pump_events;
    p.running = cancel_wait;
    p.pal = pal;
    p.window = p.own_window = p.delay ? kMaxDelay : std::clamp<std::uint32_t>(rollback_frames, 2, 8);
    p.game_id = game_id;
    p.room_title = room_title;

    const auto requested_peer = role == Role::Client ? librats::PeerId::from_hex(address) : std::nullopt;
    const bool advertise = role == Role::Host && wait_for_lobby_peer && !game_id.empty();
    const bool use_discovery = advertise || requested_peer.has_value();
    const std::string data_dir = data_dir_override.empty() ? librats_data_directory() : data_dir_override;

    librats::NodeConfig config;
    config.listen_port = role == Role::Host ? port : 0;
    config.protocol = kProtocol;
    // A game in the list has a new PeerId every time (no folder: the library makes one), so that nobody can follow a player through the list
    // from day to day. The joining player keeps the stored one: the host refuses it for half a minute when the games differ (kRefuseSameGame).
    config.data_dir = advertise ? std::string() : data_dir;
    config.reactor_threads = 1;
    config.max_peers = 64;
    {
        std::lock_guard<std::mutex> lock(p.lobby_advert_mutex);
        p.lobby_advert_legacy.clear();
        p.lobby_advert_global.clear();
    }
    p.lobby_advert_ready.store(false, std::memory_order_release);
    p.lobby_session_in_progress.store(false, std::memory_order_release);
    p.advertise_lobby.store(advertise, std::memory_order_release);

    p.node = std::make_unique<librats::Node>(config);
    // A direct host:port connection must not get confused with unrelated peers
    // discovered on the way. PeerId joins and hosts use the list, mDNS and, if there is no list, the DHT.
    if (use_discovery) p.meet = std::make_unique<LobbyMeet>(*p.node, data_dir, p.ways);
    p.node->on(kNetplayChannel, [&p](const librats::Peer &source, librats::ByteView bytes) {
        if (!p.quick(source, bytes)) p.queue(source.id(), bytes);
    });
    p.node->on(kLobbyChannel, [&p](const librats::Peer &source, librats::ByteView bytes) {
        if (!p.advertise_lobby.load(std::memory_order_acquire) ||
            !p.lobby_advert_ready.load(std::memory_order_acquire)) return;
        std::uint8_t query_version = 0;
        if (!valid_lobby_query(bytes.data(), bytes.size(), p.game_id, p.pal, query_version)) return;
        std::vector<std::uint8_t> response;
        {
            std::lock_guard<std::mutex> lock(p.lobby_advert_mutex);
            // Legacy clients only understand waiting rooms. New clients also receive
            // full sessions, which remain visible in the global session browser.
            if (query_version == kLegacyLobbyVersion) {
                if (p.lobby_session_in_progress.load(std::memory_order_acquire)) return;
                response = p.lobby_advert_legacy;
            } else {
                response = p.lobby_advert_global;
            }
        }
        if (!response.empty()) source.send(kLobbyChannel, librats::ByteView(response));
    });
    p.node->on_peer_disconnected([&p](const librats::PeerId &id, auto) {
        std::lock_guard<std::mutex> lock(p.inbox_mutex);
        if (p.only && id == *p.only) p.dropped = true;
    });
    if (!p.node->start()) {
        error = "librats could not start its P2P listener on port " + std::to_string(config.listen_port);
        p.reset();
        return false;
    }
    p.advertise(false);
    p.lobby_advert_ready.store(true, std::memory_order_release);

    if (p.meet && role == Role::Host) p.meet->host(game_id, pal, p.delay != 0);
    if (role == Role::Client) {
        p.requested_peer = requested_peer;
        if (p.meet) p.meet->join(address);
        if (!p.requested_peer && !address.empty()) {
            p.node->connect(address, port);
        } else if (!p.requested_peer) {
            error = "the lobby room did not contain a valid librats PeerId";
            p.reset();
            return false;
        }
    }

    if (role == Role::Host) {
        p.wait_until = std::chrono::steady_clock::now() + (wait_for_lobby_peer ? std::chrono::hours(3) : kHandshakeTimeout);
        if (!p.wait_for_player(error)) {
            p.reset();
            return false;
        }
        p.opened = true;
        return true;
    }

    const auto deadline = std::chrono::steady_clock::now() + kHandshakeTimeout;
    auto next_retry = std::chrono::steady_clock::time_point{};
    bool connected = false;
    while (std::chrono::steady_clock::now() < deadline && !connected) {
        if (pump_events) pump_events();
        if (cancel_wait && !cancel_wait()) {
            error = "netplay connection was cancelled";
            p.reset();
            return false;
        }

        if (!p.peer && p.requested_peer && p.node->peer(*p.requested_peer).has_value()) {
            p.play_with(*p.requested_peer);
        }
        if (!p.peer && p.meet) {
            p.meet->look();
            if (error = p.meet->over(); !error.empty()) {
                p.reset();
                return false;
            }
        }
        if (!p.peer && !p.requested_peer) {
            const auto peers = p.node->peers();
            if (!peers.empty()) p.play_with(peers.front().id);
        }
        if (p.peer && std::chrono::steady_clock::now() >= next_retry) {
            if (!p.send_control(kHello, game_id_hash(game_id))) {
                // A not-yet-established connection or transient queue state is retried below.
            }
            next_retry = std::chrono::steady_clock::now() + kHandshakeRetry;
        }
        for (const auto &message : p.take_inbox()) {
            if (!p.peer || message.peer != *p.peer) continue;
            const auto &packet = message.bytes;
            if (packet.size() != kControlSize || !valid_packet(packet.data(), packet.size())) continue;
            if (packet[8] == kReject) {
                error = refusal(get_u32(packet.data() + 32));
                p.reset();
                return false;
            }
            if (packet[8] != kWelcome) continue;
            if ((packet[11] != 0) != pal) {
                error = "the host selected a different video region (PAL/NTSC)";
                p.reset();
                return false;
            }
            p.window = std::min(p.window, std::clamp<std::uint32_t>(get_u32(packet.data() + 12), 2, 8));
            const auto epoch = get_u64(packet.data() + 16);
            if (!valid_epoch(epoch)) {
                error = "host supplied an invalid RTC epoch";
                p.reset();
                return false;
            }
            p.epoch = epoch;
            connected = true;
            break;
        }
        if (!connected) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!connected) {
        error = "could not discover/connect to the selected peer";
        p.reset();
        return false;
    }

    p.opened = true;
    if (p.meet) p.meet->stop();
    p.say_connected();
    return true;
}

bool NetplaySession::verify_initial_state(std::uint64_t state_hash, std::string &error) {
    Impl &p = *impl_;
    if (!p.opened || !p.peer || !p.node) { error = "librats netplay session is not open"; return false; }

    double way = 0;
    if (p.role == Role::Host) {
        // The machine does not run while it waits, so the hash holds for every player who comes.
        error.clear();
        for (;;) {
            if (p.compare_with_player(state_hash, error)) {
                if (p.delay) way = p.measure_delay();
                if (!p.left && !p.dropped) break;
                p.lost_player();
            }
            if (!error.empty() || !p.wait_for_player(error)) {
                p.reset();
                return false;
            }
        }
    } else {
        const auto deadline = std::chrono::steady_clock::now() + kHandshakeTimeout;
        auto next_send = std::chrono::steady_clock::time_point{};
        bool started = false;
        while (!started) {
            if (p.pump) p.pump();
            const bool lost = p.left || p.dropped;  // asked before the messages are taken: the host's reason comes before its end
            if (p.running && !p.running()) error = "netplay connection was cancelled";
            else if (std::chrono::steady_clock::now() >= deadline) error = "timed out waiting for the host to start netplay";
            else error.clear();
            if (error.empty() && !lost && std::chrono::steady_clock::now() >= next_send) {
                p.send_control(kReady, state_hash);  // (one that cannot be sent: the next one, or the connection is lost)
                next_send = std::chrono::steady_clock::now() + kHandshakeRetry;
            }
            for (const auto &message : p.take_inbox()) {
                const auto &packet = message.bytes;
                // The first sample can share the same receive batch as the start.
                if (packet.size() >= kInputHeaderSize && valid_packet(packet.data(), packet.size()) && packet[8] == kInput) {
                    p.queue(message.peer, librats::ByteView(packet));
                    continue;
                }
                if (packet.size() != kControlSize || !valid_packet(packet.data(), packet.size())) continue;
                if (packet[8] == kReject) {
                    error = refusal(get_u32(packet.data() + 32));
                } else if (packet[8] == kStart) {
                    if (get_u32(packet.data() + 32) != 0 || get_u64(packet.data() + 24) != state_hash) error = kDifferentStart;
                    else if (!p.send_control(kAck)) error = "could not acknowledge the host's initial-state message";
                    else started = true;
                }
            }
            if (error.empty() && !started && lost) error = p.gone();
            if (!error.empty()) {
                p.reset();
                return false;
            }
            if (!started) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (p.delay) way = p.measure_delay();
    }
    p.verified = true;
    if (p.meet) p.meet->stop();  // the room leaves the list
    if (!p.delay) std::fprintf(stderr, "[netplay] initial machine state verified; starting rollback netplay\n");
    else std::fprintf(stderr, "[netplay] initial machine state verified; a button takes %.0f ms to the other player and counts %u frames later\n", way, p.delay);
    return true;
}

void NetplaySession::set_ways(LobbyWays ways) { impl_->ways = std::move(ways); }
std::uint64_t NetplaySession::rtc_epoch() const { return impl_->epoch; }
std::uint32_t NetplaySession::rollback_frames() const { return impl_->window; }
int NetplaySession::local_player() const { return impl_->role == Role::Host ? 1 : 2; }
std::string NetplaySession::local_peer_id() const { return impl_->node ? impl_->node->local_id().to_hex() : std::string{}; }

bool NetplaySession::frame(std::uint64_t frame_number, bool replay, NetplayPad &local, NetplayPad &remote,
                           std::uint64_t &rollback_from, std::string &error) {
    Impl &p = *impl_;
    rollback_from = UINT64_MAX;
    if (!p.verified || p.failed || !p.peer || !p.node) {
        error = "the librats netplay connection is no longer usable";
        return false;
    }
    if (!replay) {
        p.current_frame = frame_number;
        p.receive_inputs();
        if (p.failed || p.overflow) { error = "invalid input history or netplay queue overflow"; return false; }
        p.local_inputs[frame_number] = local;
        if (!p.send_inputs(frame_number)) {
            error = p.gone();
            p.failed = true;
            return false;
        }
    } else {
        const auto saved = p.local_inputs.find(frame_number);
        if (saved == p.local_inputs.end()) {
            error = "local input history does not cover the requested rollback frame";
            return false;
        }
        local = saved->second;
    }
    remote = p.predict_remote(frame_number);
    p.used_remote[frame_number] = remote;
    if (!replay) { rollback_from = p.rollback_pending; p.rollback_pending = UINT64_MAX; }
    p.prune(frame_number);
    return true;
}

bool NetplaySession::confirm(std::uint64_t first, std::uint64_t last, bool &changed, std::string &error) {
    auto &p = *impl_;
    if (!p.verified || !first || last < first || last - first >= p.window || last != p.current_frame) {
        error = "invalid input confirmation window";
        return false;
    }
    if (!p.wait_for([&] {
        for (auto n = first; ; ++n) {
            if (!p.remote_inputs.count(n)) return false;
            if (n == last) return true;
        }
    }, error)) return false;
    changed = p.rollback_pending != UINT64_MAX;
    p.rollback_pending = UINT64_MAX;
    return true;
}

bool NetplaySession::check(std::uint64_t frame, std::uint64_t digest, std::string &error) {
    auto &p = *impl_;
    const auto packet = control_packet(kDigest, p.pal, p.window, frame, digest);
    if (!p.verified || !p.peer || !p.send_to(*p.peer, packet.data(), packet.size())) {
        error = p.gone();
        return false;
    }
    if (!p.wait_for([&] { return p.digests.count(frame); }, error)) return false;
    if (p.digests.extract(frame).mapped() != digest) {
        error = "desync at confirmed frame " + std::to_string(frame) + ": machine hashes differ";
        p.failed = true;
        return false;
    }
    return true;
}

void NetplaySession::set_delay(std::uint32_t frames) { impl_->delay = impl_->own_delay = frames == kAuto ? kAuto : std::min(frames, kMaxDelay); }
std::uint32_t NetplaySession::delay() const { return impl_->delay; }

bool NetplaySession::turn(std::uint64_t frame_number, std::uint64_t digest, NetplayPad &local, NetplayPad &remote, std::string &error) {
    Impl &p = *impl_;
    if (!p.verified || p.failed || !p.peer || !p.node || !p.delay) {
        error = "the librats netplay connection is no longer usable";
        return false;
    }
    if (!p.first_turn) {  // nobody has pressed anything for the first frames
        p.first_turn = frame_number;
        NetplayPad none;
        none.connected = local.connected;
        for (std::uint32_t i = 0; i < p.delay; ++i) p.local_inputs[frame_number + i] = none;
        if (!p.send_inputs(frame_number + p.delay - 1)) { error = p.gone(); p.failed = true; return false; }
    }
    p.current_frame = frame_number + p.delay;  // the newest frame a button was sent for
    p.local_inputs[p.current_frame] = local;
    const auto rate = p.pal ? 50u : 60u;
    p.unsent = p.send_inputs(p.current_frame) ? 0 : p.unsent + 1;
    if (!p.unsent && frame_number % rate == 0) {
        p.own_digests[frame_number] = digest;
        const auto packet = control_packet(kDigest, p.pal, p.window, frame_number, digest);
        p.send_to(*p.peer, packet.data(), packet.size());
    }
    // (a player who has left: this game still plays the frames it has the buttons for)
    if (p.unsent >= kRedundancy && !p.left) { error = p.gone(); p.failed = true; return false; }
    if (!p.wait_for([&] { return p.remote_inputs.count(frame_number) != 0; }, error)) return false;
    for (auto it = p.own_digests.begin(); it != p.own_digests.end();) {
        const auto other = p.digests.find(it->first);
        if (other == p.digests.end()) { ++it; continue; }
        if (other->second != it->second) {
            error = "The two games are no longer the same (found at frame " + std::to_string(it->first) + "). Please start again together.";
            p.failed = true;
            return false;
        }
        p.digests.erase(other);
        it = p.own_digests.erase(it);
    }
    const auto old = frame_number > 10 * rate ? frame_number - 10 * rate : 0;  // one whose counterpart never came
    p.digests.erase(p.digests.begin(), p.digests.lower_bound(old));
    p.own_digests.erase(p.own_digests.begin(), p.own_digests.lower_bound(old));
    local = p.local_inputs.at(frame_number);
    remote = p.remote_inputs.at(frame_number);
    p.prune(frame_number);
    return true;
}

void NetplaySession::close() { if (impl_) impl_->reset(); }

}  // namespace ps2::host
