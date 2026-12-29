#include "lobby.hpp"
#include "lobby_list.hpp"
#include "lobby_meet.hpp"
#include "librats_support.hpp"

#include <librats/node/node.h>
#include <librats/subsystems/dht_discovery.h>
#include <librats/subsystems/mdns_discovery.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

namespace ps2::host {
namespace {
constexpr char kProtocol[] = "ps2-native-recomp/netplay/2";
constexpr char kLobbyChannel[] = "ps2-native-recomp/lobby-v1";
constexpr std::array<std::uint8_t, 8> kLobbyMagic{'P', 'S', '2', 'L', 'B', 'R', '0', '2'};
constexpr std::uint8_t kLegacyLobbyVersion = 1;
constexpr std::uint8_t kGlobalLobbyVersion = 2;
constexpr std::uint8_t kQuery = 1;
constexpr std::uint8_t kAdvert = 2;
constexpr std::uint8_t kInProgress = 1;
constexpr std::size_t kHeaderSize = 16;
constexpr std::size_t kMaxText = 120;
constexpr auto kRoomLifetime = std::chrono::seconds(12);
constexpr auto kQueryInterval = std::chrono::seconds(2);
constexpr auto kKeepList = std::chrono::seconds(60);  // an older one is not shown when the page is opened again

std::string safe_text(const std::string &value) {
    std::string out;
    out.reserve(std::min(value.size(), kMaxText));
    for (unsigned char c : value) {
        if (out.size() == kMaxText) break;
        if (c >= 32 && c <= 126) out.push_back(static_cast<char>(c));
    }
    return out;
}
void put_u16(std::uint8_t *out, std::uint16_t value) {
    out[0] = static_cast<std::uint8_t>(value >> 8);
    out[1] = static_cast<std::uint8_t>(value);
}
std::uint16_t get_u16(const std::uint8_t *in) {
    return static_cast<std::uint16_t>((std::uint16_t(in[0]) << 8) | in[1]);
}
std::vector<std::uint8_t> make_legacy_query(const std::string &game_id, bool pal) {
    const std::string game = safe_text(game_id);
    std::vector<std::uint8_t> packet(kHeaderSize + game.size());
    std::copy(kLobbyMagic.begin(), kLobbyMagic.end(), packet.begin());
    packet[8] = kLegacyLobbyVersion;
    packet[9] = kQuery;
    packet[10] = pal ? 1 : 0;
    packet[11] = 8;
    packet[12] = static_cast<std::uint8_t>(game.size());
    packet[13] = 0;
    put_u16(packet.data() + 14, 0);
    if (!game.empty()) std::memcpy(packet.data() + kHeaderSize, game.data(), game.size());
    return packet;
}
std::vector<std::uint8_t> make_global_query() {
    // Version 2 query: zero-length game/title and PAL byte 0xFF mean wildcard.
    // Hosts return their game metadata so this browser can list sessions for every title.
    std::vector<std::uint8_t> packet(kHeaderSize);
    std::copy(kLobbyMagic.begin(), kLobbyMagic.end(), packet.begin());
    packet[8] = kGlobalLobbyVersion;
    packet[9] = kQuery;
    packet[10] = 0xFF;
    packet[11] = 0;
    packet[12] = 0;
    packet[13] = 0;
    put_u16(packet.data() + 14, 0);
    return packet;
}
bool parse_lobby_advert(const std::uint8_t *data, std::size_t size,
                        std::string &game_id, std::string &title, bool &pal,
                        std::uint16_t &port, std::uint32_t &rollback_frames, bool &in_progress, bool &delayed) {
    if (!data || size < kHeaderSize || !std::equal(kLobbyMagic.begin(), kLobbyMagic.end(), data) ||
        data[9] != kAdvert) return false;
    const std::uint8_t version = data[8];
    const std::size_t text_offset = version == kGlobalLobbyVersion ? kHeaderSize + 1 : kHeaderSize;
    if (version != kLegacyLobbyVersion && version != kGlobalLobbyVersion) return false;
    if (size < text_offset) return false;
    const std::size_t game_size = data[12], title_size = data[13];
    if (game_size == 0 || game_size > kMaxText || title_size > kMaxText ||
        size != text_offset + game_size + title_size) return false;
    if (version == kGlobalLobbyVersion && data[kHeaderSize] > kInProgress) return false;
    game_id.assign(reinterpret_cast<const char *>(data + text_offset), game_size);
    title.assign(reinterpret_cast<const char *>(data + text_offset + game_size), title_size);
    pal = (data[10] & 1) != 0;
    delayed = (data[10] & 2) != 0;
    rollback_frames = std::clamp<std::uint32_t>(data[11], 2, 8);
    port = get_u16(data + 14);
    in_progress = version == kGlobalLobbyVersion && data[kHeaderSize] == kInProgress;
    return port != 0;
}

std::unique_ptr<librats::Node> make_lobby_node(bool dht_too) {
    librats::NodeConfig config;
    config.listen_port = 0;
    config.protocol = kProtocol;
    config.data_dir = librats_data_directory();
    config.reactor_threads = 1;
    config.max_peers = 64;

    auto node = std::make_unique<librats::Node>(config);
    if (dht_too) {
        librats::DhtDiscovery::Config dht;
        dht.data_dir = config.data_dir;
        dht.search_interval = std::chrono::seconds(5);
        node->add_subsystem(std::make_unique<librats::DhtDiscovery>(dht));
    }
    if (lan_possible()) node->add_subsystem(std::make_unique<librats::MdnsDiscovery>());
    return node;
}
}  // namespace

struct LobbyBrowser::Impl {
    struct Inbound {
        librats::PeerId peer;
        std::vector<std::uint8_t> bytes;
    };

    std::unique_ptr<librats::Node> node;
    std::string game_id;
    bool pal = true;
    std::string status_text = "Not connected";
    std::vector<LobbyRoom> found, shown;  // what answered itself; that and the list together
    std::map<std::string, std::chrono::steady_clock::time_point> last_seen;
    std::map<std::string, std::chrono::steady_clock::time_point> last_query;
    std::mutex inbox_mutex;
    std::vector<Inbound> inbox;
    std::chrono::steady_clock::time_point started{};
    // the list; it outlives stop(), so that opening the page again and again asks no more often than the server wants
    ListRequest request;
    ListPace pace;
    std::vector<ListedGame> listed;
    std::chrono::steady_clock::time_point next_ask{}, listed_at{};
    std::string list_trouble;   // why there is no new list, "" when all is well
    bool list_known = false, list_down = false, list_useless = false, dht = false;

    void ask_the_list(std::chrono::steady_clock::time_point now) {
        if (const auto answer = request.take()) {
            const int wait = pace.after(*answer);
            next_ask = now + std::chrono::seconds(wait);
            int again = 0;
            std::string refusal;
            if (answer->status == 200 && read_rooms(answer->body, listed, again)) {
                listed_at = now;
                list_known = true;
                list_down = false;
                list_trouble.clear();
            } else if (answer->status == ListRequest::kNoCurl) {
                list_useless = list_down = true;
                list_trouble = "The list needs the program curl, and this PC has none.";
            } else if (answer->status > 0 && !(refusal = read_refusal(answer->body, again)).empty()) {
                list_trouble = refusal;
                list_useless = again < 0;  // a wrong request does not get better
                list_down = list_useless || answer->status == 503;
            } else {
                list_trouble = "The list of games does not answer. Next try in " + std::to_string(wait) + " s.";
                list_down = true;
            }
        }
        if (list_useless || request.running() || now < next_ask) return;
        request.start("/rooms", {}, 15);
        next_ask = now + std::chrono::seconds(3);  // (closing the page gives this request up; opening it again and again must not ask each time)
    }
    // One list out of both: a room that is in both is one row, with the list's name and age.
    void merge(std::chrono::steady_clock::time_point now) {
        shown.clear();
        const std::string serial = list_serial(game_id);
        const long passed = static_cast<long>(std::chrono::duration_cast<std::chrono::seconds>(now - listed_at).count());
        for (const ListedGame &game : listed) {
            LobbyRoom room;
            room.id = game.id;
            room.address = game.peer;
            room.game_id = game.serial;
            room.title = game.name;
            room.pal = game.pal;
            room.age = game.age + passed;
            room.rollback_frames = game.delay ? 0 : 8;
            room.compatible = game.serial == serial && game.pal == pal;
            room.other_version = room.compatible && game.build != g_lobby_start.build && game.build != kUnknownBuild &&
                                 !g_lobby_start.build.empty() && g_lobby_start.build != kUnknownBuild;
            shown.push_back(std::move(room));
        }
        for (const LobbyRoom &room : found) {
            const auto same = std::find_if(shown.begin(), shown.end(), [&](const LobbyRoom &other) { return other.address == room.address; });
            if (same == shown.end()) shown.push_back(room);
            else same->in_progress = room.in_progress;
        }
        std::stable_sort(shown.begin(), shown.end(), [](const LobbyRoom &a, const LobbyRoom &b) {
            const auto rank = [](const LobbyRoom &r) { return !r.compatible ? 2 : r.other_version || r.in_progress ? 1 : 0; };
            return rank(a) < rank(b);
        });
    }

    void queue(const librats::PeerId &peer, librats::ByteView bytes) {
        if (bytes.size() > kHeaderSize + 1 + 2 * kMaxText) return;  // longer than any room's notice
        std::lock_guard<std::mutex> lock(inbox_mutex);
        if (inbox.size() >= 512) inbox.erase(inbox.begin(), inbox.begin() + 128);
        inbox.push_back({peer, bytes.to_bytes()});
    }

    void send_queries(std::chrono::steady_clock::time_point now) {
        if (!node) return;
        const auto query = make_global_query();
        const auto legacy_query = make_legacy_query(game_id, pal);
        for (const auto &peer : node->peers()) {
            const std::string id = peer.id.to_hex();
            auto it = last_query.find(id);
            if (it != last_query.end() && now - it->second < kQueryInterval) continue;
            last_query[id] = now;
            node->send(peer.id, kLobbyChannel, librats::ByteView(query));
            node->send(peer.id, kLobbyChannel, librats::ByteView(legacy_query));
        }
    }
};

LobbyBrowser::LobbyBrowser() : impl_(std::make_unique<Impl>()) {}
LobbyBrowser::~LobbyBrowser() { stop(); }

bool LobbyBrowser::start(const std::string &game_id, bool pal, std::string &error, bool dht) {
    stop();
    Impl &p = *impl_;
    p.game_id = safe_text(game_id);
    if (p.game_id.empty()) { error = "a PS2 game serial is required to search the lobby"; return false; }
    p.pal = pal;
    p.found.clear();
    p.last_seen.clear();
    p.last_query.clear();
    {
        std::lock_guard<std::mutex> lock(p.inbox_mutex);
        p.inbox.clear();
    }

    p.dht = dht && dht_possible();
    if (list_server().empty()) p.list_useless = p.list_down = true, p.list_trouble = "The list of games is turned off.";
    if (std::chrono::steady_clock::now() - p.listed_at > kKeepList) p.listed.clear(), p.list_known = false;
    p.node = make_lobby_node(p.dht);
    p.node->on(kLobbyChannel, [&p](const librats::Peer &peer, librats::ByteView bytes) {
        p.queue(peer.id(), bytes);
    });
    if (!p.node->start()) {
        error = "librats could not start the lobby node";
        p.node.reset();
        return false;
    }
    p.started = std::chrono::steady_clock::now();
    poll();
    return true;
}

void LobbyBrowser::poll() {
    Impl &p = *impl_;
    if (!p.node) return;
    const auto now = std::chrono::steady_clock::now();
    p.send_queries(now);
    p.ask_the_list(now);

    std::vector<Impl::Inbound> incoming;
    {
        std::lock_guard<std::mutex> lock(p.inbox_mutex);
        incoming.swap(p.inbox);
    }
    for (const auto &message : incoming) {
        std::string game, title;
        bool pal = true;
        std::uint16_t port = 0;
        std::uint32_t rollback = 8;
        bool in_progress = false, delayed = false;
        if (!parse_lobby_advert(message.bytes.data(), message.bytes.size(), game, title, pal, port, rollback, in_progress, delayed))
            continue;
        LobbyRoom room;
        room.game_id = std::move(game);
        room.title = title.empty() ? room.game_id : std::move(title);
        room.address = message.peer.to_hex();
        room.port = port;
        room.rollback_frames = delayed ? 0 : rollback;
        room.pal = pal;
        room.compatible = room.game_id == p.game_id && room.pal == p.pal;
        room.in_progress = in_progress;
        p.last_seen[room.address] = now;
        const auto existing = std::find_if(p.found.begin(), p.found.end(), [&](const LobbyRoom &other) {
            return other.address == room.address;
        });
        if (existing == p.found.end()) p.found.push_back(std::move(room));
        else *existing = std::move(room);
    }

    p.found.erase(std::remove_if(p.found.begin(), p.found.end(), [&](const LobbyRoom &room) {
        const auto it = p.last_seen.find(room.address);
        if (it != p.last_seen.end() && now - it->second <= kRoomLifetime) return false;
        p.last_seen.erase(room.address);
        return true;
    }), p.found.end());

    p.merge(now);
    const auto joinable = std::count_if(p.shown.begin(), p.shown.end(), [](const LobbyRoom &room) { return room.compatible && !room.other_version && !room.in_progress; });
    const std::string count = p.shown.empty() ? std::string("No open games at the moment") : std::to_string(p.shown.size()) + (p.shown.size() == 1 ? " open game, " : " open games, ") +
                                                                               std::to_string(joinable) + " to join from here";
    if (p.dht) p.status_text = now - p.started > std::chrono::seconds(8) || !p.shown.empty() ? count + ". Searching the public network (DHT)..." : "Searching the public network (DHT)...";
    else if (!p.list_trouble.empty()) p.status_text = p.list_trouble;
    else p.status_text = !p.list_known ? "Asking for the list of games..." : p.shown.empty() ? count + ". Host one, and others see it here." : count;
}

void LobbyBrowser::stop() {
    if (!impl_) return;
    Impl &p = *impl_;
    p.request.cancel();
    if (p.node) {
        p.node->stop();
        p.node.reset();
    }
    p.found.clear();
    p.shown.clear();
    p.dht = false;
    p.last_seen.clear();
    p.last_query.clear();
    {
        std::lock_guard<std::mutex> lock(p.inbox_mutex);
        p.inbox.clear();
    }
    p.status_text = "Not connected";
}

const std::vector<LobbyRoom> &LobbyBrowser::rooms() const { return impl_->shown; }
const std::string &LobbyBrowser::status() const { return impl_->status_text; }
bool LobbyBrowser::list_fails() const { return impl_->list_down && !impl_->dht && dht_possible(); }
bool LobbyBrowser::searches_dht() const { return impl_->dht; }

}  // namespace ps2::host
