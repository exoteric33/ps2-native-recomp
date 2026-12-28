#include "quickmenu.hpp"

#include <cstdio>
#include <string>
#include <utility>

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
        if (pictures && w == 1280) {
            if (std::FILE *f = std::fopen(pictures, "wb")) {
                std::fprintf(f, "P6\n%d %d\n255\n", p.width, p.height);
                for (const std::uint32_t c : p.rgba) std::fputc(c & 255, f), std::fputc(c >> 8 & 255, f), std::fputc(c >> 16 & 255, f);
                std::fclose(f);
            }
        }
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

int main(int argc, char **argv) {
    if (const int bad = question_test(argc > 1 ? argv[1] : nullptr)) {
        std::printf("FAIL: the question in the window, check %d\n", bad);
        return 20 + bad;
    }
    quickmenu::Menu menu;
    menu.open();
    menu.move(-5); // Netplay sessions precedes Sound.
    if (menu.choose() != quickmenu::Command::lobby) return 1;

    quickmenu::Values values;
    values.lobby_game_id = "SLUS-20312";
    values.lobby_pal = true;
    for (int i = 0; i < 12; ++i) {
        quickmenu::Values::LobbyRoom room;
        room.title = "Room " + std::to_string(i);
        room.address = "0123456789abcdef";
        room.game_id = "SLUS-20312";
        room.port = 28960;
        room.rollback_frames = 6;
        room.pal = true;
        room.compatible = true;
        values.lobby_rooms.push_back(room);
    }
    values.lobby_rooms[1].game_id = "SLES-99999";
    values.lobby_rooms[1].compatible = false;
    values.lobby_rooms[2].in_progress = true;
    values.lobby_rooms[2].compatible = true;

    menu.set_lobby_rooms(static_cast<int>(values.lobby_rooms.size()));
    quickmenu::Picture picture;
    menu.draw(1280, 800, values, picture);
    if (menu.choose() != quickmenu::Command::lobby_host) return 2;

    menu.move(2); // First discovered room.
    menu.draw(1280, 800, values, picture);
    if (menu.choose() != quickmenu::Command::lobby_join) return 3;

    menu.move(1); // Different game.
    menu.draw(1280, 800, values, picture);
    if (menu.choose() != quickmenu::Command::lobby_incompatible) return 4;

    menu.move(1); // Same game but already full.
    menu.draw(1280, 800, values, picture);
    if (menu.choose() != quickmenu::Command::lobby_full) return 5;

    // Move to the last room. The list must scroll but preserve the absolute room index.
    menu.move(9);
    menu.draw(1280, 800, values, picture);
    if (menu.choose() != quickmenu::Command::lobby_join) return 6;
    menu.move(1); // Back remains the final row after scrolling.
    menu.draw(1280, 800, values, picture);
    if (menu.choose() != quickmenu::Command::lobby_back) return 7;

    menu.move(1); // Sound remains available alongside the lobby.
    if (menu.choose() != quickmenu::Command::sound || !menu.on_sound_page()) return 8;
    menu.move(-1);
    if (menu.choose() != quickmenu::Command::none || menu.on_sound_page()) return 9;
    menu.move(2);
    if (menu.choose() != quickmenu::Command::change_keys || !menu.on_keys_page()) return 10;
    if (!menu.back() || menu.on_keys_page()) return 11;
    menu.move(-3);
    if (menu.choose() != quickmenu::Command::lobby || !menu.on_lobby_page()) return 12;

    std::puts("PASS: lobby UI lists all rooms, classifies compatibility/full state and scrolls without changing selection");
    return 0;
}
