#pragma once

#include <functional>
#include <string>

#ifdef PS2_NETPLAY
// All three draw in the window, so a player with only a controller (Steam Deck) sees and answers them. Called on the window's thread.
bool approve_netplay(const std::string &message);     // asks and waits for the answer; closing the window says no
void netplay_waits(const std::string &text);          // what the start waits for; "" takes it away
void netplay_ended(const std::string &why);           // why the program is about to end, until a button or for 30 s
#endif

bool open_window(bool fullscreen);
// `first`, if there is one, runs on this thread before the game's threads start and can end the run (not 0); `last` after them.
int run_window(const std::function<int()> &emulate, const std::function<int()> &first = {}, const std::function<void()> &last = {});
// Runs `work` on a helper thread while this thread (the window's) takes the window's messages, for work between open_window and
// run_window that can take long (loading what earlier runs compiled). See window.cpp.
void while_window_answers(const std::function<void()> &work);
// reads SDL's events, the keyboard and the game controllers into the console's two controller ports (once a frame in a window
// run); host/pad_test.cpp calls it without a window
void poll_input();
