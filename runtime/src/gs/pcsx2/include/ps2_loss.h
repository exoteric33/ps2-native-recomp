// Part of ps2-native-recomp, GPL-3.0-or-later.
// What pcsx2-gs tells our runner when the graphics device is lost, so that the game goes on with the classic renderer.
// Answered in runtime/src/gs/pcsx2/shim.cpp.
#pragma once

#include <cstdint>

// The device, or a list of its commands, is lost. True: the runner was told and goes over to its own renderer within a few frames. False: it
// cannot (nobody listens, or the classic renderer did not start), so PCSX2 does what it always does.
bool ps2_gs_lost(const char* why);

// The device is beyond help until the runner has changed over: nothing may call PCSX2's renderer any more, except to take its state and close it.
// can_reopen: PCSX2 did not try yet, and may when the classic renderer cannot take over (a removed Direct3D 12 device: whatever is asked of it fails).
void ps2_gs_dead(bool can_reopen = false);

// Every failed check goes to the log first. True: go on, as with "Ignore" in PCSX2's dialog: the device is lost and the change is on its way.
bool ps2_gs_check_failed(const char* file, int line, const char* func, const char* msg);

// A copy that reached past a texture's edge and was cut to fit. Told a few times only.
void ps2_gs_copy_cut(const char* what, int left, int top, int right, int bottom, int width, int height, std::uint32_t to_x, std::uint32_t to_y, int to_width, int to_height);

// The runner wants this picture made but not shown (fast forward).
bool ps2_gs_leave_out();

// PS2_GS_LOSE=<frame>:<way>, for tests only: is this way of losing the device due now? (shim.cpp lists them)
bool ps2_gs_test_loss(const char* way);
