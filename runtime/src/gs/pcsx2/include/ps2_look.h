// Part of ps2-native-recomp, GPL-3.0-or-later.
// The picture look and the overscan crop at PCSX2's last step (runtime/src/gs/pcsx2/look.hpp).
#pragma once

class GSTexture;
class GSVector4;

// `picture` and the part of it that is shown (0 to 1) for a present that fills `place` in the window; called before the present begins. All
// stay as they are when the player has chosen nothing.
void ps2_gs_look(GSTexture*& picture, GSVector4& uv, GSVector4& place);
