#include "quickmenu.hpp"

#include <cstdio>
#include <string>

int main() {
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
