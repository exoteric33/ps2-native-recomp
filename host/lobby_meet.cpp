#include "lobby_meet.hpp"
#include "lobby_list.hpp"

#include <librats/node/dial_service.h>
#include <librats/node/node.h>
#include <librats/node/node_context.h>
#include <librats/node/reflexive_probe.h>
#include <librats/subsystems/dht_discovery.h>
#include <librats/subsystems/mdns_discovery.h>
#include <librats/util/network_utils.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace ps2::host {
namespace {
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr auto kDialFor = seconds(10), kJoinAgain = seconds(8), kGiveUp = seconds(20);
constexpr auto kDialEvery = milliseconds(2000);  // one punch is eight packets in 1.6 s
constexpr int kHostSeconds = 40, kJoinSeconds = 10;  // the server answers a host after 25 s at the latest, a joining player at once
constexpr std::size_t kMostDials = 16;

constexpr char kNoWay[] = "No connection to the host: one of your two routers does not let the other player through. Joining by address still works: "
                          "the host opens a port on the router (UDP 28960) and gives you the address, and you start the game with --netplay-connect <address>.";

bool switched_off(const char *name) {
    const char *value = std::getenv(name);
    return value && std::string(value) == "0";
}

// The two services of the library that reach its UDP socket. Only a subsystem gets to see them.
class Socket final : public librats::Subsystem {
public:
    void attach(librats::NodeContext &context) override {
        dial = context.services.get<librats::DialService>();
        seen = context.services.get<librats::ReflexiveAddressService>();
    }
    void start() override {}
    void stop() override {}
    librats::DialService *dial = nullptr;
    librats::ReflexiveAddressService *seen = nullptr;
};

// The DHT, silent until it is wanted.
class QuietDht final : public librats::Subsystem {
public:
    explicit QuietDht(const librats::DhtDiscovery::Config &config) : dht_(config) {}
    void attach(librats::NodeContext &context) override { dht_.attach(context); }
    void start() override {
        std::lock_guard<std::mutex> lock(mutex_);
        node_runs_ = true;
        if (wanted_) dht_.start();
    }
    void stop() override {
        std::lock_guard<std::mutex> lock(mutex_);
        node_runs_ = false;
        dht_.stop();
    }
    void want(bool wanted) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (wanted_ == wanted) return;
        wanted_ = wanted;
        std::fprintf(stderr, "[netplay] the search over the public network (DHT) %s\n", wanted ? "starts" : "stops: the list answers");
        if (!node_runs_) return;
        if (wanted) dht_.start();
        else dht_.stop();
    }

private:
    librats::DhtDiscovery dht_;
    std::mutex mutex_;
    bool wanted_ = false, node_runs_ = false;
};

// Asks which port the Internet sees. Cloudflare first: the list is there too, so nobody else learns that somebody plays.
std::vector<std::pair<std::string, std::uint16_t>> stun_servers() {
    const char *other = std::getenv("PS2_NETPLAY_STUN");  // "address:port", several with commas between them, "0" for none
    std::string text = other && *other ? other : "stun.cloudflare.com:3478,stun.l.google.com:19302";
    std::vector<std::pair<std::string, std::uint16_t>> out;
    for (std::size_t from = 0; from <= text.size();) {
        const std::size_t to = std::min(text.find(',', from), text.size());
        const std::string one = text.substr(from, to - from);
        const std::size_t colon = one.rfind(':');
        const long port = colon == std::string::npos ? 0 : std::strtol(one.c_str() + colon + 1, nullptr, 10);
        if (port > 0 && port < 65536) out.emplace_back(one.substr(0, colon), static_cast<std::uint16_t>(port));
        from = to + 1;
    }
    return out;
}

struct Lookup {  // of a name, in a thread of its own: Windows can take many seconds for one, and it cannot be broken off
    std::mutex mutex;
    bool done = false;
    std::string address;
};
}  // namespace

bool dht_possible() { return !switched_off("PS2_NETPLAY_DHT"); }
bool lan_possible() { return !switched_off("PS2_NETPLAY_LAN"); }

struct LobbyMeet::Impl {
    librats::Node &node;
    LobbyWays ways;
    Socket *socket = nullptr;  // both belong to the node
    QuietDht *dht = nullptr;

    std::thread thread;
    std::mutex mutex;
    std::condition_variable woken;
    bool stopping = false;
    std::atomic<bool> dht_wanted{false}, dht_asked{false}, dht_allowed{false};
    std::mutex text_mutex;
    std::string text, said, reason;  // reason: joining, why it is over
    Clock::time_point reason_from{};

    // the thread's own
    struct Dial { librats::Address address; Clock::time_point next, until; };
    std::map<std::string, Dial> dials;  // by PeerId
    std::map<std::string, std::string> stun_addresses;
    std::string own_peer, serial, token, other;
    std::string dht_why;  // under text_mutex: why the DHT is asked about
    bool pal = true, delayed = true, listed = false, stun_said = false;

    Impl(librats::Node &n, LobbyWays w) : node(n), ways(std::move(w)) {}

    bool rest(milliseconds time) {  // false: it is over
        std::unique_lock<std::mutex> lock(mutex);
        return !woken.wait_for(lock, time, [this] { return stopping; });
    }
    void show(const std::string &line) {
        std::lock_guard<std::mutex> lock(text_mutex);
        text = line;
    }
    void end(const std::string &why, seconds later = seconds(0)) {
        std::lock_guard<std::mutex> lock(text_mutex);
        if (!reason.empty()) return;
        reason = why;
        reason_from = Clock::now() + later;
    }
    bool connected(const std::string &peer) const {
        const auto id = librats::PeerId::from_hex(peer);
        return id && node.peer(*id).has_value();
    }

    std::string numeric(const std::string &name) {
        if (librats::IpAddress::parse(name)) return name;
        if (const auto known = stun_addresses.find(name); known != stun_addresses.end()) return known->second;
        const auto lookup = std::make_shared<Lookup>();
        std::thread([lookup, name] {
            std::string address = librats::network_utils::resolve_hostname(name);
            std::lock_guard<std::mutex> lock(lookup->mutex);
            lookup->address = std::move(address);
            lookup->done = true;
        }).detach();
        for (const auto until = Clock::now() + seconds(3); Clock::now() < until && rest(milliseconds(10));) {
            std::lock_guard<std::mutex> lock(lookup->mutex);
            if (!lookup->done) continue;
            if (!lookup->address.empty()) stun_addresses[name] = lookup->address;
            return lookup->address;
        }
        return {};
    }
    // The port the Internet sees for the socket the game will use. Asked before every request: that also keeps the router's way open.
    std::uint16_t public_port() {
        for (const auto &[name, port] : stun_servers()) {
            const std::string address = socket->seen ? numeric(name) : std::string();
            const auto ip = librats::IpAddress::parse(address);
            for (int i = 0; ip && i < 3 && rest(milliseconds(0)); ++i)  // half a second each, so that the end of the game never waits longer
                if (const auto seen = socket->seen->udp_endpoint(librats::Address{*ip, port}, milliseconds(500))) {
                    if (!stun_said) std::fprintf(stderr, "[netplay] the way in from outside is found%s\n", seen->port == node.listen_port() ? "" : " (the router uses another port)");
                    stun_said = true;
                    return seen->port;
                }
            stun_addresses.erase(name);
        }
        if (!stun_said) std::fprintf(stderr, "[netplay] nobody answers which port the Internet sees; taking this PC's own\n");
        stun_said = true;
        return node.listen_port();
    }

    void dial(const Meeting &to) {
        const auto address = librats::Address::parse(to.address);
        if (!address || to.peer == own_peer) return;
        const auto now = Clock::now();
        const auto known = dials.find(to.peer);
        if (known != dials.end() && known->second.address == *address && known->second.until > now) {
            known->second.until = now + kDialFor;  // the same player once more: the attempt goes on
            return;
        }
        if (known == dials.end() && dials.size() >= kMostDials) return;
        dials[to.peer] = {*address, now, now + kDialFor};
    }
    void dial_due() {
        const auto now = Clock::now();
        for (auto it = dials.begin(); it != dials.end();) {
            Dial &one = it->second;
            if (now >= one.until || connected(it->first)) { it = dials.erase(it); continue; }
            if (now >= one.next) {
                if (!socket->dial || !socket->dial->dial_direct(one.address, librats::TransportKind::Udp, librats::DialProfile::punch())) node.connect(one.address);
                one.next = now + kDialEvery;
            }
            ++it;
        }
    }

    void other_way(const std::string &why) {  // the list cannot be used at the moment
        if (!dht_possible()) {
            show("Waiting for player 2\n" + why + "\nOnly your own network finds this game now.");
            return;
        }
        if (dht_allowed) {
            dht->want(true);
            show("Waiting for player 2\n" + why + "\nThe game is on the public network (DHT) instead.");
            return;
        }
        if (!dht_asked && ways.ask_dht) {
            {
                std::lock_guard<std::mutex> lock(text_mutex);
                dht_why = why;  // said again after a yes
            }
            dht_wanted = true;  // look() asks
        }
        show("Waiting for player 2\n" + why + "\nOnly your own network finds this game now.");
    }

    void host_loop() {
        ListRequest request;
        ListPace pace;
        auto next = Clock::now(), asked = next;
        bool useless = false;  // a request that will never be good
        int bad = 0;           // answers in a row that did not help. One alone says nothing: the server may just have been restarted
        if (serial.empty()) {
            useless = true;
            other_way("This game has no disc number, so it cannot be in the list.");
        }
        while (rest(milliseconds(20))) {
            if (const auto answer = request.take()) {
                const int wait = pace.after(*answer);
                std::vector<Meeting> joiners;
                int again = -1;
                if (answer->status == 200 && read_joiners(answer->body, joiners)) {
                    in_list();
                    bad = 0;
                    dht->want(false);
                    for (const Meeting &joiner : joiners) {
                        std::fprintf(stderr, "[netplay] a player from the list comes (%s)\n", joiner.peer.substr(0, 8).c_str());
                        dial(joiner);
                    }
                    next = Clock::now() + seconds(wait);
                } else {
                    const std::string refusal = answer->status > 0 ? read_refusal(answer->body, again) : std::string();
                    listed = false;
                    next = Clock::now() + seconds(wait);
                    if (answer->status == ListRequest::kNoCurl) {
                        useless = true;
                        other_way("The list of games needs the program curl, and this PC has none.");
                    } else if (answer->status == 409) {
                        next = Clock::now() + seconds(30);  // a newer request of ours holds the room
                    } else if (refusal.empty()) {
                        std::fprintf(stderr, "[netplay] the list of games does not answer (%d); the next try in %d s\n", answer->status, wait);
                        if (++bad >= 2) other_way("The list of games does not answer.");
                    } else {
                        std::fprintf(stderr, "[netplay] the list of games refuses (%d): %s\n", answer->status, refusal.c_str());
                        useless = again < 0;
                        if (useless || (answer->status == 503 && (++bad >= 2 || again > 60))) other_way(refusal);
                        else show("Waiting for player 2\n" + refusal);
                    }
                }
            }
            dial_due();
            if (!useless && !request.running() && Clock::now() >= next) {
                const std::uint16_t port = public_port();
                if (!rest(milliseconds(0))) break;
                request.start("/host", host_body(token, own_peer, serial, pal, delayed, ways.build, port), kHostSeconds);
                asked = Clock::now();
            }
            // Whether the server has taken the room is only known with its answer, but by now the connection stands: curl gives up after 10 s.
            if (request.running() && !listed && Clock::now() - asked > seconds(11)) in_list();
            if (useless && dht_allowed) dht->want(true);
        }
    }
    void in_list() {
        if (!listed) show("Waiting for player 2\nThe game is in the public list.");
        listed = true;
    }

    void join_loop() {
        ListRequest request;
        ListPace pace;
        const auto from = Clock::now();
        auto next = from, first = from;
        int asked = 0;
        bool found = false;
        while (rest(milliseconds(20))) {
            if (connected(other)) return;
            if (const auto answer = request.take()) {
                Meeting host;
                int again = -1;
                const int wait = pace.after(*answer);
                if (answer->status == 200 && read_host(answer->body, host) && host.peer == other) {
                    found = true;
                    dial(host);
                } else if (!found) {
                    const std::string refusal = answer->status > 0 ? read_refusal(answer->body, again) : std::string();
                    std::fprintf(stderr, "[netplay] the list of games does not give the host's address (%d) %s\n", answer->status, refusal.c_str());
                    if (answer->status == ListRequest::kNoCurl) end("The list of games needs the program curl, and this PC has none.", seconds(2));
                    else if (!refusal.empty() && (again < 0 || Clock::now() + seconds(wait) > from + kGiveUp - seconds(3))) end(refusal, seconds(2));  // (the local network may still find it)
                    else asked = 0, next = Clock::now() + seconds(wait);
                }
            }
            dial_due();
            const auto now = Clock::now();
            if (now - from >= kGiveUp) {
                end(found ? kNoWay : "The list of games does not answer, so the host's address is not known. Please try again later.");
                return;
            }
            if (request.running() || asked == 2 || now < next || (asked == 1 && now - first < kJoinAgain)) continue;
            const std::uint16_t port = public_port();
            if (!rest(milliseconds(0))) return;
            if (++asked == 1) first = Clock::now();
            request.start("/join", join_body(ways.room, own_peer, port), kJoinSeconds);
        }
    }
};

LobbyMeet::LobbyMeet(librats::Node &node, const std::string &data_dir, LobbyWays ways) : impl_(std::make_unique<Impl>(node, std::move(ways))) {
    Impl &p = *impl_;
    if (list_server().empty()) p.ways.list = false;
    if (list_build(p.ways.build) != p.ways.build) p.ways.build = kUnknownBuild;
    librats::DhtDiscovery::Config dht;
    dht.data_dir = data_dir;
    dht.search_interval = seconds(5);
    for (const auto &[name, port] : stun_servers()) dht.stun_servers.emplace_back(name, port);
    auto socket = std::make_unique<Socket>();
    auto quiet = std::make_unique<QuietDht>(dht);
    p.socket = socket.get();
    p.dht = quiet.get();
    p.dht_allowed = p.ways.dht && dht_possible();
    if (!p.ways.list && p.dht_allowed) p.dht->want(true);
    node.add_subsystem(std::move(socket));
    node.add_subsystem(std::move(quiet));
    if (lan_possible()) node.add_subsystem(std::make_unique<librats::MdnsDiscovery>());
}

LobbyMeet::~LobbyMeet() { stop(); }

void LobbyMeet::host(const std::string &game_id, bool pal, bool delayed) {
    Impl &p = *impl_;
    if (!p.ways.list) return;
    p.own_peer = p.node.local_id().to_hex();
    p.serial = list_serial(game_id);
    p.pal = pal;
    p.delayed = delayed;
    p.token = list_token();
    p.thread = std::thread([&p] { p.host_loop(); });
}

void LobbyMeet::join(const std::string &host_peer) {
    Impl &p = *impl_;
    if (!p.ways.list || !is_room_id(p.ways.room)) return;
    p.own_peer = p.node.local_id().to_hex();
    p.other = host_peer;
    p.thread = std::thread([&p] { p.join_loop(); });
}

void LobbyMeet::look() {
    Impl &p = *impl_;
    if (p.dht_wanted && !p.dht_asked) {
        p.dht_asked = true;
        p.dht_wanted = false;
        const bool yes = p.ways.ask_dht();
        p.dht_allowed = yes;
        std::string why;
        {
            std::lock_guard<std::mutex> lock(p.text_mutex);
            why = p.dht_why;
        }
        if (yes) p.other_way(why);
    }
    std::string line;
    {
        std::lock_guard<std::mutex> lock(p.text_mutex);
        if (p.text == p.said) return;
        line = p.said = p.text;
    }
    if (p.ways.say) p.ways.say(line);
}

std::string LobbyMeet::over() const {
    std::lock_guard<std::mutex> lock(impl_->text_mutex);
    return Clock::now() >= impl_->reason_from ? impl_->reason : std::string();
}

void LobbyMeet::stop() {
    Impl &p = *impl_;
    if (!p.thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(p.mutex);
        p.stopping = true;
    }
    p.woken.notify_all();
    p.thread.join();
    if (!p.token.empty() && !p.serial.empty()) ListRequest::send_off("/leave", leave_body(p.token));
}

}  // namespace ps2::host
