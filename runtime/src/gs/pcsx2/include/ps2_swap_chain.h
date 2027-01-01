// Part of ps2-native-recomp, GPL-3.0-or-later.
// PCSX2's Direct3D devices ask for the window's swap chain again while Windows refuses it (gs/swap_chain.hpp).
#pragma once

#include "gs/swap_chain.hpp"

#include <chrono>
#include <cstdio>
#include <thread>

// `hr` is the answer to the first try, `again` tries once more, `drop` throws away a swap chain that a test refuses. The last answer.
template <typename Again, typename Drop>
long ps2_gs_swap_chain(const char* name, const char* who, long hr, Again&& again, Drop&& drop)
{
	using namespace ps2::gs::swap_chain;
	for (int i = 1;; i++)
	{
		if (hr >= 0 && test_refuses(who))
		{
			drop();
			hr = static_cast<long>(0x80070005); // E_ACCESSDENIED, what Windows says when the window has one already
		}
		if (hr >= 0)
		{
			if (i > 1)
				std::fprintf(stderr, "[gs] %s: the window's swap chain came at try %d\n", name, i);
			return hr;
		}
		if (i == 1)
			std::fprintf(stderr, "[gs] %s: the window's swap chain was refused: 0x%08lX, asking again\n", name, static_cast<unsigned long>(hr));
		if (i == kTries)
			return hr;
		std::this_thread::sleep_for(std::chrono::milliseconds(kWaitMs));
		hr = again();
	}
}
