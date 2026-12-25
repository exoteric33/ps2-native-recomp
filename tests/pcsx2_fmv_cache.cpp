// Part of ps2-native-recomp, GPL-3.0-or-later.
// Big textures while a film plays (GSTextureCache.cpp, m_fmv_texture): which sizes count, and that the picture is the same whenever the film
// starts and ends. Pieces of a texture are written and drawn in a random order while the sign for a film goes on and off, and every square of the
// picture must show what memory holds.
// ninja ps2pcsx2fmvcachetest; ./ps2pcsx2fmvcachetest [d3d11|d3d12|vulkan [steps]]
// Without a renderer only the sizes are checked.
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "ps2/pace.hpp"

#include "GS/Renderers/HW/GSTextureCache.h"

#include "Config.h"
#include "GS/GS.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

namespace {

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

alignas(64) u8 g_registers[0x2000];

void reg(u32 offset, u64 value) { std::memcpy(g_registers + offset, &value, 8); }

struct Packet // "register address + data" pairs
{
	alignas(16) u64 data[2 * 64] = {};
	u32 count = 0;

	void ad(u32 address, u64 value)
	{
		count++;
		data[count * 2] = value;
		data[count * 2 + 1] = address;
	}
	void send()
	{
		data[0] = count | (1ull << 15) | (1ull << 60);
		data[1] = 0xE;
		GSgifTransfer(reinterpret_cast<const u8*>(data), count + 1);
		count = 0;
	}
};

enum : u32 { PRIM = 0x00, UV = 0x03, XYZ2 = 0x05, TEX0_1 = 0x06, CLAMP_1 = 0x08, TEX1_1 = 0x14, XYOFFSET_1 = 0x18, PRMODECONT = 0x1A, TEXFLUSH = 0x3F, SCISSOR_1 = 0x40,
	TEST_1 = 0x47, FRAME_1 = 0x4C, ZBUF_1 = 0x4E, BITBLTBUF = 0x50, TRXPOS = 0x51, TRXREG = 0x52, TRXDIR = 0x53 };

constexpr u64 xyz(int x, int y) { return static_cast<u64>((1728 + x) * 16) | (static_cast<u64>((1824 + y) * 16) << 16) | (1ull << 32); }
constexpr u64 uv(int u, int v, int sixteenths = 0) { return static_cast<u64>(u * 16 + sixteenths) | (static_cast<u64>(v * 16 + sixteenths) << 16); }

constexpr u32 kTexture = 0x2000; // 2 MB, behind the picture and its depth
constexpr int kCell = 64, kDown = 7; // 448 of the texture's 512 lines are drawn

void upload(int cx, int cy, u32 bw, u32 colour)
{
	Packet p;
	p.ad(BITBLTBUF, (static_cast<u64>(kTexture) << 32) | (static_cast<u64>(bw) << 48));
	p.ad(TRXPOS, (static_cast<u64>(cx * kCell) << 32) | (static_cast<u64>(cy * kCell) << 48));
	p.ad(TRXREG, kCell | (static_cast<u64>(kCell) << 32));
	p.ad(TRXDIR, 0);
	p.send();
	alignas(16) static u32 image[4 + kCell * kCell];
	const u64 tag[2] = {(kCell * kCell / 4) | (1ull << 15) | (2ull << 58), 0};
	std::memcpy(image, tag, 16);
	std::fill(image + 4, image + 4 + kCell * kCell, colour);
	GSgifTransfer(reinterpret_cast<const u8*>(image), 1 + kCell * kCell / 4);
}

// The squares [x0, x1) x [y0, y1) of the texture, one pixel for one. With `region` as Metal Gear Solid 3 draws its film: filtered, from the middle of the
// first texel to the middle of the last, and clamped to a region one texel larger than the texture.
void draw(int x0, int y0, int x1, int y1, u32 bw, bool region)
{
	const int in = region ? 8 : 0;
	Packet p;
	p.ad(CLAMP_1, region ? 2 | (2 << 2) | (512ull << 14) | (512ull << 34) : 0);
	p.ad(TEX1_1, region ? 1 << 5 | 1 << 6 : 0);
	p.ad(TEXFLUSH, 0);
	p.ad(TEX0_1, kTexture | (static_cast<u64>(bw) << 14) | (9ull << 26) | (9ull << 30) | (1ull << 34) | (1ull << 35)); // 512x512, RGBA, decal
	p.ad(PRIM, 6 | (1 << 4) | (1 << 8));
	p.ad(UV, uv(x0 * kCell, y0 * kCell, in));
	p.ad(XYZ2, xyz(x0 * kCell, y0 * kCell));
	p.ad(UV, uv(x1 * kCell, y1 * kCell, -in));
	p.ad(XYZ2, xyz(x1 * kCell, y1 * kCell));
	p.send();
}

u32 pixel(int x, int y)
{
	Packet p;
	p.ad(BITBLTBUF, 10ull << 16);
	p.ad(TRXPOS, x | (static_cast<u64>(y) << 16));
	p.ad(TRXREG, 4 | (1ull << 32));
	p.ad(TRXDIR, 1);
	p.send();
	alignas(16) u32 pixels[4] = {};
	GSInitAndReadFIFO(reinterpret_cast<u8*>(pixels), 1);
	return pixels[0];
}

// Returns how many squares were wrong. bw is the texture's width in memory / 64; only that part is checked. With 4 the
// texture is wider than its memory, which PCSX2 keeps track of in another way (m_repeating).
int play(const char* name, u32 bw, int steps, bool flips, u32 seed, bool region = false)
{
	std::mt19937 random(seed);
	const auto below = [&](int n) { return static_cast<int>(random() % static_cast<u32>(n)); };
	const int across = static_cast<int>(bw);
	std::vector<u32> memory(static_cast<size_t>(across) * 8, 0);
	const auto square = [&](int cx, int cy) -> u32& { return memory[cx + cy * across]; };
	int wrong = 0, checked = 0;
	ps2::pace::film_active = true;
	for (int cy = 0; cy < 8; cy++)
		for (int cx = 0; cx < across; cx++)
			upload(cx, cy, bw, square(cx, cy) = random() | 0x80000000u);
	for (int step = 0; step < steps; step++)
	{
		if (flips && !below(3))
			ps2::pace::film_active = !ps2::pace::film_active;
		for (int n = below(3); n > 0; n--)
		{
			const int cx = below(across), cy = below(kDown);
			upload(cx, cy, bw, square(cx, cy) = random() | 0x80000000u);
		}
		const int x0 = below(across), y0 = below(kDown), x1 = x0 + 1 + below(8 - x0), y1 = y0 + 1 + below(kDown - y0);
		draw(x0, y0, x1, y1, bw, region);
		for (int n = 0; n < 4; n++)
		{
			const int cx = x0 + below(std::min(x1, across) - x0), cy = y0 + below(y1 - y0);
			const u32 got = pixel(cx * kCell + 3 + below(kCell - 6), cy * kCell + 3 + below(kCell - 6)) & 0xFFFFFF, want = square(cx, cy) & 0xFFFFFF;
			checked++;
			if (got != want && !wrong++)
				std::printf("     step %d, square %d,%d: %06x, memory has %06x\n", step, cx, cy, got, want);
		}
		if (!below(4))
			GSvsync(step & 1, true);
	}
	std::printf("%s %s: %d of %d squares wrong\n", wrong ? "BAD " : "ok  ", name, wrong, checked);
	return wrong;
}

} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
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
	if (argc < 2)
		return failed ? 1 : 0;

	const int steps = argc > 2 ? std::atoi(argv[2]) : 1500;
	for (const bool full : {true, false}) // with the hash cache, and without it (a card with little memory)
	{
		EmuConfig.GS.TexturePreloading = full ? TexturePreloadingLevel::Full : TexturePreloadingLevel::Partial;
		reg(0x00, 1 | (1 << 2) | (0xFF << 8)); // a 640x448 NTSC picture at address 0
		reg(0x10, (32 << 3) | (2 << 13));
		reg(0x20, 1);
		reg(0x60, 0x00C7800601A01801ull);
		reg(0x70, 10 << 9);
		reg(0x80, 636 | (50 << 12) | (3 << 23) | (2559ull << 32) | (447ull << 44));
		if (!ps2_pcsx2_gs_open(argv[1], g_registers))
		{
			std::printf("BAD  %s did not open\n", argv[1]);
			return 2;
		}
		std::printf("     %s, hash cache %s\n", argv[1], full ? "on" : "off");
		Packet p;
		p.ad(PRMODECONT, 1);
		p.ad(FRAME_1, 10ull << 16);
		p.ad(ZBUF_1, 140 | (1ull << 24) | (1ull << 32));
		p.ad(SCISSOR_1, (639ull << 16) | (447ull << 48));
		p.ad(XYOFFSET_1, (1728 * 16) | (static_cast<u64>(1824 * 16) << 32));
		p.ad(TEST_1, 0x30000);
		p.send();
		failed += play("a film all the time", 8, steps, false, 1) != 0;
		failed += play("films start and end", 8, steps, true, 2) != 0;
		failed += play("films start and end, texture wider than its memory", 4, steps, true, 3) != 0;
		failed += play("a region one texel wider than the texture", 8, steps, false, 4, true) != 0;
		failed += play("the same, texture wider than its memory", 4, steps, true, 5, true) != 0;
		GSclose();
	}
	std::printf("%s\n", failed ? "FAILED" : "passed");
	return failed ? 1 : 0;
}
