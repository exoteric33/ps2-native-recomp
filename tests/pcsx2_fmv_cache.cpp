// Part of ps2-native-recomp, GPL-3.0-or-later.
// ninja ps2pcsx2fmvcachetest; ./ps2pcsx2fmvcachetest
#include "GS/Renderers/HW/GSTextureCache.h"

#include <cstdio>

struct TestCache : GSTextureCache
{
	using GSTextureCache::IsVideoTextureSize;
};

GIFRegTEX0 texture(u32 tw, u32 th)
{
	GIFRegTEX0 tex0 = {};
	tex0.TW = tw;
	tex0.TH = th;
	return tex0;
}

int main()
{
	int failed = 0;
	const auto check = [&](const char* name, bool ok) {
		std::printf("%s %s\n", ok ? "ok  " : "BAD ", name);
		failed += !ok;
	};

	check("square movie texture is detected", TestCache::IsVideoTextureSize(texture(10, 10)));
	check("wide movie texture is detected", TestCache::IsVideoTextureSize(texture(9, 8)));
	check("tall movie texture is detected", TestCache::IsVideoTextureSize(texture(8, 9)));
	check("small texture is not classified as video-sized", !TestCache::IsVideoTextureSize(texture(8, 8)));
	check("narrow texture is not classified as video-sized", !TestCache::IsVideoTextureSize(texture(10, 7)));
	return failed ? 1 : 0;
}
