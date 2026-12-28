#include "netplay.hpp"
#include "librats_support.hpp"

#include <librats/node/node.h>
#include <librats/peer/peer_id.h>
#include <librats/subsystems/dht_discovery.h>
#include <librats/subsystems/mdns_discovery.h>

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

}  // namespace

struct NetplaySession::Impl {
    struct Inbound {
        librats::PeerId peer;
        std::vector<std::uint8_t> bytes;
    };

    std::unique_ptr<librats::Node> node;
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
    void reset() {
        advertise_lobby.store(false, std::memory_order_release);
        lobby_advert_ready.store(false, std::memory_order_release);
        lobby_session_in_progress.store(false, std::memory_order_release);
        if (node) {
            if (verified && send_control(kLeave)) std::this_thread::sleep_for(std::chrono::milliseconds(100));  // or the other one waits 30 s
            node->stop();
            node.reset();
        }
        {
            std::lock_guard<std::mutex> lock(inbox_mutex);
            inbox.clear();
            only.reset();
            overflow = false;
        }
        peer.reset();
        requested_peer.reset();
        {
            std::lock_guard<std::mutex> lock(lobby_advert_mutex);
            lobby_advert_legacy.clear();
            lobby_advert_global.clear();
        }
        opened = verified = failed = false;
        digests.clear();
        own_digests.clear();
        first_turn = 0;
        unsent = 0;
        left = false;
        {
            std::lock_guard<std::mutex> lock(ping_mutex);
            round_trips.clear();
        }
        local_inputs.clear();
        remote_inputs.clear();
        used_remote.clear();
        rollback_pending = UINT64_MAX;
        current_frame = 0;
        sequence = 0;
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

constexpr const char *kOtherWay = "One of you plays with --netplay-delay and the other with --netplay-rollback. Both players need the same one.";

NetplaySession::NetplaySession() : impl_(std::make_unique<Impl>()) {}
NetplaySession::~NetplaySession() { close(); }

bool NetplaySession::open(Role role, const std::string &address, std::uint16_t port, bool pal,
                          std::uint32_t rollback_frames, std::uint64_t preferred_epoch, std::string &error,
                          bool wait_for_lobby_peer, const std::function<bool()> &cancel_wait,
                          const std::function<void()> &pump_events, const std::string &game_id,
                          const std::string &room_title, const std::string &data_dir_override,
                          const std::function<bool(const std::string &)> &approve_peer) {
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
    p.window = p.delay ? kMaxDelay : std::clamp<std::uint32_t>(rollback_frames, 2, 8);
    p.game_id = game_id;

    const auto requested_peer = role == Role::Client ? librats::PeerId::from_hex(address) : std::nullopt;
    const bool advertise = role == Role::Host && wait_for_lobby_peer && !game_id.empty();
    const bool use_discovery = advertise || requested_peer.has_value();

    librats::NodeConfig config;
    config.listen_port = role == Role::Host ? port : 0;
    config.protocol = kProtocol;
    config.data_dir = data_dir_override.empty() ? librats_data_directory() : data_dir_override;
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
    // discovered in the public DHT. PeerId joins and hosts use DHT + mDNS.
    if (use_discovery) {
        librats::DhtDiscovery::Config dht;
        dht.data_dir = config.data_dir;
        dht.search_interval = std::chrono::seconds(5);
        p.node->add_subsystem(std::make_unique<librats::DhtDiscovery>(dht));
        p.node->add_subsystem(std::make_unique<librats::MdnsDiscovery>());
    }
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
    if (!p.node->start()) {
        error = "librats could not start its P2P listener on port " + std::to_string(config.listen_port);
        p.reset();
        return false;
    }
    if (advertise) {
        std::lock_guard<std::mutex> lock(p.lobby_advert_mutex);
        const std::string display_title = room_title.empty() ? game_id : room_title;
        p.lobby_advert_legacy = make_lobby_advert(game_id, display_title, pal, p.node->listen_port(),
                                                  p.window, kLegacyLobbyVersion, false, p.delay != 0);
        p.lobby_advert_global = make_lobby_advert(game_id, display_title, pal, p.node->listen_port(),
                                                   p.window, kGlobalLobbyVersion, false, p.delay != 0);
    }
    p.lobby_advert_ready.store(true, std::memory_order_release);

    if (role == Role::Client) {
        p.requested_peer = requested_peer;
        if (!p.requested_peer && !address.empty()) {
            p.node->connect(address, port);
        } else if (!p.requested_peer) {
            error = "the lobby room did not contain a valid librats PeerId";
            p.reset();
            return false;
        }
    }

    const auto deadline = std::chrono::steady_clock::now() +
        (wait_for_lobby_peer && role == Role::Host ? std::chrono::hours(3) : kHandshakeTimeout);
    auto next_retry = std::chrono::steady_clock::time_point{};
    std::string rejected;
    bool connected = false;
    while (std::chrono::steady_clock::now() < deadline && !connected) {
        if (pump_events) pump_events();
        if (cancel_wait && !cancel_wait()) {
            error = role == Role::Host ? "netplay host wait was cancelled" : "netplay connection was cancelled";
            p.reset();
            return false;
        }

        if (role == Role::Host) {
            for (const auto &message : p.take_inbox()) {
                const auto &packet = message.bytes;
                if (packet.size() != kControlSize || !valid_packet(packet.data(), packet.size()) || packet[8] != kHello) continue;
                if ((packet[11] != 0) != pal) {
                    p.send_control_to(message.peer, kReject, 0, 1);
                    continue;
                }
                if (get_u64(packet.data() + 24) != game_id_hash(game_id)) {
                    p.send_control_to(message.peer, kReject, 0, 2);
                    continue;
                }
                if ((packet[10] != 0) != (p.delay != 0)) {
                    p.send_control_to(message.peer, kReject, 0, 4);
                    continue;
                }
                const auto id = message.peer.to_hex();
                if (id == rejected || !approve_peer || !approve_peer(id)) {
                    rejected = id;  // suppress duplicate Hello retries
                    p.send_control_to(message.peer, kReject, 0, 3);
                    continue;
                }
                p.play_with(message.peer);
                p.window = std::min(p.window, std::clamp<std::uint32_t>(get_u32(packet.data() + 12), 2, 8));
                if (p.advertise_lobby.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(p.lobby_advert_mutex);
                    p.lobby_session_in_progress.store(true, std::memory_order_release);
                    p.lobby_advert_global = make_lobby_advert(game_id, room_title.empty() ? game_id : room_title,
                                                               pal, p.node->listen_port(), p.window,
                                                               kGlobalLobbyVersion, true, p.delay != 0);
                }
                if (!p.send_control(kWelcome)) {
                    error = "could not send the librats netplay welcome message";
                    p.reset();
                    return false;
                }
                connected = true;
                break;
            }
        } else {
            if (!p.peer && p.requested_peer && p.node->peer(*p.requested_peer).has_value()) {
                p.play_with(*p.requested_peer);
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
                    error = get_u32(packet.data() + 32) == 4 ? kOtherWay :
                        get_u32(packet.data() + 32) == 3 ? "the host declined the join request" :
                        get_u32(packet.data() + 32) == 1 ?
                        "the host uses a different video region (PAL/NTSC)" :
                        "the host selected a different PS2 game serial";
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
        }
        if (!connected) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!connected) {
        error = role == Role::Host ? "timed out waiting for player 2" : "could not discover/connect to the selected peer";
        p.reset();
        return false;
    }

    p.opened = true;
    std::fprintf(stderr, "[netplay] %s connected through librats; peer %s; rollback window %u frames; shared RTC epoch %llu\n",
                 role == Role::Host ? "player 1" : "player 2", p.peer ? p.peer->short_hex().c_str() : "unknown",
                 p.window, static_cast<unsigned long long>(p.epoch));
    return true;
}

// Shown in the window, so it names what a player can do about it. The memory card is the usual one: each player has saves of their own.
constexpr const char *kDifferentStart = "The two games do not start the same. Both players need the same build of the game, the same settings and a copy of the same memory card file.";

bool NetplaySession::verify_initial_state(std::uint64_t state_hash, std::string &error) {
    Impl &p = *impl_;
    if (!p.opened || !p.peer || !p.node) { error = "librats netplay session is not open"; return false; }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    auto next_send = std::chrono::steady_clock::time_point{};
    bool started = false;
    bool acknowledged = false;
    while (std::chrono::steady_clock::now() < deadline && !(p.role == Role::Host ? acknowledged : started)) {
        if (p.role == Role::Client && std::chrono::steady_clock::now() >= next_send) {
            if (!p.send_control(kReady, state_hash)) {
                error = "could not send the initial-state check through librats";
                p.reset();
                return false;
            }
            next_send = std::chrono::steady_clock::now() + kHandshakeRetry;
        } else if (p.role == Role::Host && std::chrono::steady_clock::now() >= next_send) {
            p.send_control(started ? kStart : kWelcome, started ? state_hash : 0,
                           started ? 0 : 0);
            next_send = std::chrono::steady_clock::now() + kHandshakeRetry;
        }

        for (const auto &message : p.take_inbox()) {
            if (message.peer != *p.peer) continue;
            const auto &packet = message.bytes;
            // The first sample can share the same receive batch as the start ACK.
            if (packet.size() >= kInputHeaderSize && valid_packet(packet.data(), packet.size()) && packet[8] == kInput) {
                p.queue(message.peer, librats::ByteView(packet));
                continue;
            }
            if (packet.size() != kControlSize || !valid_packet(packet.data(), packet.size())) continue;
            if (p.role == Role::Host) {
                if (packet[8] == kHello) {
                    p.send_control(kWelcome);
                } else if (packet[8] == kReady) {
                    const bool same = get_u64(packet.data() + 24) == state_hash;
                    if (!same) {
                        p.send_control(kStart, state_hash, 2);
                        error = kDifferentStart;
                        p.reset();
                        return false;
                    }
                    started = true;
                    p.send_control(kStart, state_hash, 0);
                } else if (packet[8] == kAck && started) {
                    acknowledged = true;
                }
            } else {
                if (packet[8] == kStart) {
                    if (get_u32(packet.data() + 32) != 0 || get_u64(packet.data() + 24) != state_hash) {
                        error = kDifferentStart;
                        p.reset();
                        return false;
                    }
                    started = true;
                    if (!p.send_control(kAck)) {
                        error = "could not acknowledge the host's initial-state message";
                        p.reset();
                        return false;
                    }
                }
            }
        }
        if (!acknowledged && !(p.role == Role::Client && started)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (p.role == Role::Host && !acknowledged) {
        error = "timed out waiting for the peer's initial-state acknowledgement";
        p.reset();
        return false;
    }
    if (p.role == Role::Client && !started) {
        error = "timed out waiting for the host to start netplay";
        p.reset();
        return false;
    }
    p.verified = true;
    if (!p.delay) {
        std::fprintf(stderr, "[netplay] initial machine state verified; starting rollback netplay\n");
        return true;
    }
    // How long a button is on its way: half a round trip of the slower ones, in frames, and one frame for the turn of both games.
    double way = 0;
    for (int i = 0; i < 12; ++i) {
        p.send_control(kPing, clock_us());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (p.pump) p.pump();
    }
    {
        std::lock_guard<std::mutex> lock(p.ping_mutex);
        std::sort(p.round_trips.begin(), p.round_trips.end());
        if (!p.round_trips.empty()) way = p.round_trips[p.round_trips.size() * 3 / 4] / 2;
    }
    if (p.delay == kAuto) p.delay = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::ceil(way / (p.pal ? 20.0 : 1000.0 / 60.0))) + 1, 2, kMaxDelay);
    std::fprintf(stderr, "[netplay] initial machine state verified; a button takes %.0f ms to the other player and counts %u frames later\n", way, p.delay);
    return true;
}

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

void NetplaySession::set_delay(std::uint32_t frames) { impl_->delay = frames == kAuto ? kAuto : std::min(frames, kMaxDelay); }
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
