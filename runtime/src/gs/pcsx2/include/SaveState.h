// Part of ps2-native-recomp, GPL-3.0-or-later. Stands in for the PCSX2 header of the same name: only what its graphics part uses.
#pragma once

#include "common/Pcsx2Defs.h"
#include "common/Assertions.h"

#include <memory>
#include <string>
#include <vector>

enum class FreezeAction { Load, Save, Size };

struct freezeData
{
	int size;
	u8* data;
};
