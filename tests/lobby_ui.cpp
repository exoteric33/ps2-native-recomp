#include "lobby_meet.hpp"
#include "quickmenu.hpp"

#include <librats/node/node.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// the panel as it lies in the window
static void save(const quickmenu::Picture &p, int w, int h, const std::string &file) {
    std::FILE *f = std::fopen(file.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const bool in = x >= p.x && x < p.x + p.width && y >= p.y && y < p.y + p.height;
            const std::uint32_t c = in ? p.rgba[static_cast<std::size_t>(y - p.y) * p.width + (x - p.x)] : 0x505050;
            std::fputc(c & 255, f), std::fputc(c >> 8 & 255, f), std::fputc(c >> 16 & 255, f);
        }
    std::fclose(f);
}

// The question that stands in for a system message box: a controller, the keys and the mouse can answer it, and nothing pressed in passing says yes.
static int question_test(const char *pictures) {
    const auto lit_at = [](const quickmenu::Picture &p, int x, int y) { return p.rgba[static_cast<std::size_t>(y - p.y) * p.width + (x - p.x)]; };
    quickmenu::Question q;
    if (q.is_open() || q.select_at(10, 10)) return 1;
    for (const auto &[w, h] : {std::pair{1280, 800}, std::pair{1920, 1080}, std::pair{640, 448}, std::pair{3840, 2160}}) {
        quickmenu::Picture p;
        q.open("Host this game?\nIt is shown in the public list. Others can see your IP address.\nThe game starts again from the beginning.", "Host", "Back");
        if (!q.is_open() || q.yes_lit()) return 2;  // "no" is lit first
        q.draw(w, h, p);
        if (p.width > w || p.height > h || p.x < 0 || p.y < 0) return 3;
        // both buttons are found by looking for them, "yes" left of "no", and what is lit looks lit
        int yes_x = -1, no_x = -1, yes_y = 0, no_y = 0;
        for (int y = p.y; y < p.y + p.height; ++y)
            for (int x = p.x; x < p.x + p.width; ++x)
                if (q.select_at(x, y)) {
                    if (q.yes_lit() && yes_x < 0) yes_x = x, yes_y = y;
                    if (!q.yes_lit() && no_x < 0) no_x = x, no_y = y;
                }
        if (yes_x < 0 || no_x <= yes_x || yes_y != no_y) return 4;
        q.light(false);
        q.draw(w, h, p);
        const auto dark = lit_at(p, yes_x, yes_y), bright = lit_at(p, no_x, no_y);
        q.light(true);
        q.draw(w, h, p);
        if (dark == bright || lit_at(p, yes_x, yes_y) != bright || lit_at(p, no_x, no_y) != dark || !q.yes_lit()) return 5;
        if (q.select_at(p.x, p.y) || !q.yes_lit()) return 6;  // beside the buttons nothing changes
        if (pictures && w == 1280) save(p, w, h, std::string(pictures) + "/question.ppm");
    }
    q.open("Netplay has ended\n" + std::string(60, 'a') + " " + std::string(60, 'b') + " c", "", "Close the game");
    q.light(true);
    if (q.yes_lit()) return 7;  // a message has one button
    quickmenu::Picture p;
    q.draw(640, 448, p);
    if (p.width > 640) return 8;  // the long line was broken
    q.close();
    return q.is_open() || q.select_at(p.x + p.width / 2, p.y + p.height / 2) ? 9 : 0;
}

using quickmenu::Command;
static quickmenu::Values::LobbyRoom room(int i, const std::string &title = "") {
    quickmenu::Values::LobbyRoom r;
    r.title = title.empty() ? "Room " + std::to_string(i) : title;
    r.address = std::string(60, '0') + std::to_string(1000 + i);
    r.game_id = "SLUS-20312";
    r.age = i * 50;
    r.pal = false;
    return r;
}

// ps2lobbyuitest [a folder for pictures of the page]
// Hosting a disc without a number, with a yes to the DHT: the window must not blame the list, which nobody asked. The node is never started,
// so nothing leaves this PC. 0: as it should be.
static int hosting_without_a_number() {
#ifdef _WIN32
    _putenv_s("PS2_NETPLAY_LAN", "0");
    _putenv_s("PS2_NETPLAY_DHT", "");
#else
    setenv("PS2_NETPLAY_LAN", "0", 1);
    unsetenv("PS2_NETPLAY_DHT");
#endif
    librats::NodeConfig config;
    librats::Node node(config);
    bool asked = false;
    std::string said;
    ps2::host::LobbyWays ways;
    ways.list = true;
    ways.ask_dht = [&] { return asked = true; };
    ways.say = [&](const std::string &text) { said = text; };
    ps2::host::LobbyMeet meet(node, std::string(), ways);
    meet.host(std::string(), false, true);
    for (int i = 0; i < 500 && said.find("(DHT)") == std::string::npos; ++i) {
        meet.look();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    meet.stop();
    if (!asked || said.find("(DHT)") == std::string::npos) return 1;
    if (said.find("no disc number") == std::string::npos || said.find("does not answer") != std::string::npos) {
        std::printf("said: %s\n", said.c_str());
        return 2;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *const pictures = argc > 1 ? argv[1] : nullptr;
    if (const int bad = question_test(pictures)) {
        std::printf("FAIL: the question in the window, check %d\n", bad);
        return 20 + bad;
    }
    if (const int bad = hosting_without_a_number()) {
        std::printf("FAIL: hosting a disc without a number, check %d\n", bad);
        return 50 + bad;
    }
    quickmenu::Menu menu;
    menu.open();
    menu.move(-5); // Netplay sessions precedes Sound.
    if (menu.choose() != Command::lobby) return 1;

    quickmenu::Values values;
    values.lobby_game_id = "SLUS-20312";
    values.lobby_pal = false;
    values.lobby_status = "12 open games, 9 to join from here";
    for (int i = 0; i < 12; ++i) values.lobby_rooms.push_back(room(i));
    values.lobby_rooms[1].compatible = false;
    values.lobby_rooms[1].game_id = "SLES-99999";
    values.lobby_rooms[2].in_progress = true;
    values.lobby_rooms[3].other_version = true;
    quickmenu::Picture picture;
    const auto draw = [&] { menu.draw(1280, 800, values, picture); };
    const auto address = [](int i) { return room(i).address; };
    draw();
    if (menu.choose() != Command::lobby_host || !menu.lobby_room().empty()) return 2;
    menu.move(1);
    if (menu.choose() != Command::lobby_join || menu.lobby_room() != address(0)) return 3;
    for (int i = 1; i <= 3; ++i) {  // another game, full, another version: nothing happens, the line below says why
        menu.move(1);
        if (menu.choose() != Command::none || menu.lobby_room() != address(i)) return 4;
    }
    menu.move(8); // Over the edge of the page: the list scrolls.
    draw();
    if (menu.choose() != Command::lobby_join || menu.lobby_room() != address(11)) return 5;

    // The list changes under the highlight: it stays on its game, and never lands on another one by itself.
    values.lobby_rooms.insert(values.lobby_rooms.begin(), room(50));
    draw();
    if (menu.lobby_room() != address(11)) return 6;
    values.lobby_rooms.erase(values.lobby_rooms.begin() + 5, values.lobby_rooms.begin() + 12);
    draw();
    if (menu.lobby_room() != address(11)) return 7;
    values.lobby_rooms.pop_back();
    draw();
    if (!menu.lobby_room().empty() || menu.choose() != Command::lobby_host) return 8;
    menu.move(-1);  // Back stays Back when games come and the row for the old way appears
    for (int i = 0; i < 9; ++i) values.lobby_rooms.push_back(room(60 + i));
    values.lobby_offer_dht = true;
    draw();
    menu.move(-1);
    if (menu.choose() != Command::lobby_dht) return 9;
    values.lobby_rooms.resize(2);
    draw();
    if (menu.choose() != Command::lobby_dht) return 10;
    values.lobby_offer_dht = false;  // the list answers again: Back, not a game
    draw();
    if (menu.choose() != Command::lobby_back || menu.on_lobby_page()) return 11;

    // The mouse finds every row where it is drawn, and the page fits into every window.
    struct Look { const char *name; int w, h, games; bool dht; };
    for (const Look look : {Look{"deck", 1280, 800, 6, false}, Look{"narrow", 640, 448, 6, true}, Look{"empty", 1280, 800, 0, false}, Look{"gone", 1280, 800, 0, true},
                            Look{"many", 1920, 1080, 40, false}, Look{"small", 512, 384, 40, true}}) {
        if (menu.choose() != Command::lobby) return 30;
        values.lobby_rooms.clear();
        const char *const names[] = {"God of War II", "Final Fantasy X", "Xenosaga Episode III: Also sprach Zarathustra - The Longest Subtitle", "\u771f\u30fb\u4e09\u570b\u7121\u53cc 4 \u731b\u5c06\u4f1d",
                                     "Pok\u00e9mon \uff38\uff39 Champions", "Tekken 5"};
        for (int i = 0; i < look.games; ++i) values.lobby_rooms.push_back(room(i * i * 9, i < 6 ? names[i] : ""));
        if (look.games) values.lobby_rooms[2].other_version = values.lobby_rooms[5].in_progress = true, values.lobby_rooms[3].compatible = values.lobby_rooms[4].compatible = false, values.lobby_rooms[3].game_id = "SLPM-65123";
        if (look.games) values.lobby_rooms[1].age = -1;
        values.lobby_offer_dht = look.dht;
        values.lobby_status = look.dht ? "The list of games is full for today. Joining by address still works." : look.games ? "6 open games, 2 to join from here" : "No open games";
        menu.draw(look.w, look.h, values, picture);
        if (picture.width > look.w || picture.height > look.h) return 31;
        const int rows = look.games + 2 + look.dht;
        std::vector<int> seen;
        for (int y = 0; y < look.h; ++y)
            if (menu.select_at(look.w / 2, y)) {
                quickmenu::Menu copy = menu;  // (choosing Back leaves the page)
                const Command c = copy.choose();
                int at = c == Command::lobby_host ? 0 : c == Command::lobby_back ? rows - 1 : c == Command::lobby_dht ? rows - 2 : -1;
                for (int i = 0; i < look.games; ++i)
                    if (values.lobby_rooms[static_cast<std::size_t>(i)].address == menu.lobby_room()) at = 1 + i;
                if (seen.empty() || seen.back() != at) seen.push_back(at);
                if (at == rows - 1) break;  // Back
            }
        const int shown = static_cast<int>(seen.size()) - 2 - look.dht;
        if (seen.front() != 0 || shown > look.games || shown < std::min(look.games, 3)) return 33;
        for (std::size_t i = 1; i < seen.size(); ++i)
            if (static_cast<int>(i) <= shown && seen[i] != seen[i - 1] + 1) return 34;
        menu.move(1);  // from Back round to Host
        menu.move(look.games ? 3 : 0);
        menu.draw(look.w, look.h, values, picture);
        if (pictures) save(picture, look.w, look.h, std::string(pictures) + "/lobby-" + look.name + ".ppm");
        if (!menu.back()) return 35;
    }

    menu.move(1); // Sound remains available alongside the lobby.
    if (menu.choose() != Command::sound || !menu.on_sound_page()) return 12;
    menu.move(-1);
    if (menu.choose() != Command::none || menu.on_sound_page()) return 13;
    menu.move(2);
    if (menu.choose() != Command::change_keys || !menu.on_keys_page()) return 14;
    if (!menu.back() || menu.on_keys_page()) return 15;
    menu.move(-3);
    if (menu.choose() != Command::lobby || !menu.on_lobby_page()) return 16;

    std::puts("PASS: the page of open games: what can be joined, a highlight that stays on its game, scrolling, the mouse, every size of window");
    return 0;
}
