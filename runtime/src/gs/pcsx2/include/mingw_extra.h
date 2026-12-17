// Part of ps2-native-recomp, GPL-3.0-or-later. Included before the Direct3D files of the library (cmake/pcsx2-gs.cmake).
// Small helpers that Microsoft's Direct3D headers have and mingw-w64's lack.
#pragma once

#include "common/RedtapeWindows.h"

#include <d3d11_4.h>

struct CD3D11_BOX : public D3D11_BOX
{
	CD3D11_BOX() = default;
	constexpr CD3D11_BOX(LONG l, LONG t, LONG f, LONG r, LONG b, LONG bk)
		: D3D11_BOX{static_cast<UINT>(l), static_cast<UINT>(t), static_cast<UINT>(f), static_cast<UINT>(r), static_cast<UINT>(b), static_cast<UINT>(bk)}
	{
	}
};
