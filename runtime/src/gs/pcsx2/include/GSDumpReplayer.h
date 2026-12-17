// Part of ps2-native-recomp, GPL-3.0-or-later. Stands in for the PCSX2 header of the same name: only what its graphics part uses.
#pragma once

namespace GSDumpReplayer
{
	inline bool IsReplayingDump() { return false; }
	inline bool IsRunner() { return false; }
	inline void RenderUI() {}
} // namespace GSDumpReplayer
