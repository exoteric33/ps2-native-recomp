// Part of ps2-native-recomp, GPL-3.0-or-later.
// PCSX2 takes this header from Microsoft's DirectX-Headers; llvm-mingw's own does too.
#pragma once

#include <d3d12.h>

// The one thing it lacks: the number of a message of the debug layer.
#define D3D12_MESSAGE_ID_GPU_BASED_VALIDATION_INCOMPATIBLE_TEXTURE_LAYOUT static_cast<D3D12_MESSAGE_ID>(1358)
