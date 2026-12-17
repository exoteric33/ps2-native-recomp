// Part of ps2-native-recomp, GPL-3.0-or-later.
// PCSX2's fixes for single games (the gsHWFixes of its GameIndex.yaml, pcsx2-gs/gs_hw_fixes.inc): finding a game's and setting them.
#pragma once

#include "Config.h"

#include <string>
#include <string_view>

namespace ps2::gs::pcsx2 {

// A serial as the list writes it, from any of our forms: "SCUS_974.81", "scus-97481", "cdrom0:\SCUS_974.81;1" -> "SCUS-97481".
std::string list_serial(std::string_view name);

// The game's entry, "autoFlush=1,halfPixelOffset=5"; empty: it has none.
std::string_view list_entry(std::string_view serial);

struct FixSettings
{
	std::string serial; // of the disc, in any form; empty: not known
	bool list = true;   // PS2_GS_LIST=0: leave the list out
	int blending = -1;  // PS2_GS_BLEND, -1: not set
	std::string own;    // PS2_GS_FIXES, the same form as an entry
};

// Sets the fixes in gs, whose UpscaleMultiplier has to be right already: the list as PCSX2 applies it, then the player's own settings, which
// win. Returns what was done and why, lines for the log.
std::string apply_fixes(Pcsx2Config::GSOptions& gs, const FixSettings& settings);

} // namespace ps2::gs::pcsx2
