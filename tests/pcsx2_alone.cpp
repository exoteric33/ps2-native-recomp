// Part of ps2-native-recomp, GPL-3.0-or-later.
// What PCSX2's graphics part (libps2pcsx2gs.a) asks of our runtime, for the test programs that link it without the runtime: no texture pack, no picture look.
// Has it learned to ask for more, tests/linux_names.py says so: add it here.
#include "gs/gpu/pack_png.hpp"
#include "ps2/video.hpp"

namespace ps2 {
void set_tex_pack_loaded(bool) {}
bool tex_pack_loaded() { return false; }
bool tex_pack_on() { return true; }
std::uint32_t video_options() { return 0; }  // no picture look, no crop
}

namespace ps2::gs::gpu::pcsx2tex {
bool read_pack_png(const std::string &, std::uint32_t, std::uint32_t &, std::uint32_t &, std::vector<std::uint8_t> &, std::string &why) noexcept {
    why = "no reader in this test";
    return false;
}
}
