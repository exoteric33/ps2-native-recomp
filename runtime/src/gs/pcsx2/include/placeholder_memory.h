// Part of ps2-native-recomp, GPL-3.0-or-later.
// The three memory functions PCSX2's graphics part calls that came with Windows 10 1803 (April 2018). Looked up when they are called: imported the
// usual way, they would keep the whole program from starting on an older Windows, also with the other renderer.
#pragma once

#ifdef _WIN32

#include "common/RedtapeWindows.h"

namespace ps2::gs::pcsx2 {

struct PlaceholderMemory
{
	decltype(&::VirtualAlloc2) alloc = nullptr;
	decltype(&::MapViewOfFile3) map = nullptr;
	decltype(&::UnmapViewOfFile2) unmap = nullptr;
	explicit operator bool() const { return alloc && map && unmap; }
};

inline const PlaceholderMemory& placeholder_memory()
{
	static const PlaceholderMemory functions = [] {
		PlaceholderMemory f;
		if (const HMODULE base = GetModuleHandleW(L"kernelbase.dll"))
		{
			f.alloc = reinterpret_cast<decltype(f.alloc)>(reinterpret_cast<void*>(GetProcAddress(base, "VirtualAlloc2")));
			f.map = reinterpret_cast<decltype(f.map)>(reinterpret_cast<void*>(GetProcAddress(base, "MapViewOfFile3")));
			f.unmap = reinterpret_cast<decltype(f.unmap)>(reinterpret_cast<void*>(GetProcAddress(base, "UnmapViewOfFile2")));
		}
		return f;
	}();
	return functions;
}

} // namespace ps2::gs::pcsx2

// ps2_pcsx2_gs_open refuses before any of them is called on a Windows without them.
#define VirtualAlloc2 ps2::gs::pcsx2::placeholder_memory().alloc
#define MapViewOfFile3 ps2::gs::pcsx2::placeholder_memory().map
#define UnmapViewOfFile2 ps2::gs::pcsx2::placeholder_memory().unmap

#endif
