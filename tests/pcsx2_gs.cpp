// Part of ps2-native-recomp, GPL-3.0-or-later.
// PCSX2's graphics part without a game: opens a renderer, uploads a texture, draws, shows one picture and reads pixels back.
// Build with -DPS2_GS_PCSX2=ON: ninja ps2pcsx2gstest && ./ps2pcsx2gstest null|d3d11|d3d12|vulkan [--hidden-window] [--scale N] [--cache <folder>]
// It never shows a window: without --hidden-window there is none, with it the window stays invisible and only gets a swap chain.
#include "gs/pcsx2/pcsx2_gs.hpp"

#include "Config.h"
#include "GS/GS.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef HIDDEN_WINDOW
#include "hidden_window.hpp"
#endif

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#endif

namespace {

alignas(64) u8 g_registers[0x2000];
int g_failed = 0;

void reg(u32 offset, u64 value) { std::memcpy(g_registers + offset, &value, 8); }

// A GIF packet of "register address + data" pairs.
struct Packet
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
		data[0] = count | (1ull << 15) | (1ull << 60); // NLOOP, EOP, PACKED, one register
		data[1] = 0xE;
		GSgifTransfer(reinterpret_cast<const u8*>(data), count + 1);
		count = 0;
	}
};

enum : u32 { PRIM = 0x00, RGBAQ = 0x01, UV = 0x03, XYZ2 = 0x05, TEX0_1 = 0x06, XYOFFSET_1 = 0x18, PRMODECONT = 0x1A, TEXFLUSH = 0x3F, SCISSOR_1 = 0x40,
	TEST_1 = 0x47, FRAME_1 = 0x4C, ZBUF_1 = 0x4E, BITBLTBUF = 0x50, TRXPOS = 0x51, TRXREG = 0x52, TRXDIR = 0x53 };

constexpr u64 xyz(int x, int y) { return static_cast<u64>((1728 + x) * 16) | (static_cast<u64>((1824 + y) * 16) << 16) | (1ull << 32); }
constexpr u64 uv(int u, int v) { return static_cast<u64>(u * 16) | (static_cast<u64>(v * 16) << 16); }

// Reads w x h pixels (32 bit) at x, y of the picture at block address bp, as a game does.
std::vector<u32> read_back(u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h)
{
	Packet p;
	p.ad(BITBLTBUF, bp | (static_cast<u64>(bw) << 16));
	p.ad(TRXPOS, x | (static_cast<u64>(y) << 16));
	p.ad(TRXREG, w | (static_cast<u64>(h) << 32));
	p.ad(TRXDIR, 1);
	p.send();
	std::vector<u32> pixels(w * h);
	GSInitAndReadFIFO(reinterpret_cast<u8*>(pixels.data()), w * h / 4);
	return pixels;
}

void expect(const char* what, u32 got, u32 want)
{
	const bool ok = (got & 0xFFFFFF) == (want & 0xFFFFFF);
	std::printf("%s %-28s %06x%s", ok ? "ok  " : "BAD ", what, got & 0xFFFFFF, ok ? "\n" : "");
	if (!ok)
	{
		std::printf(", wanted %06x\n", want & 0xFFFFFF);
		g_failed++;
	}
}

double now()
{
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

int main(int argc, char** argv)
{
	const char* renderer = argc > 1 ? argv[1] : "null";
	bool window = false;
	for (int i = 2; i < argc; i++)
	{
		if (!std::strcmp(argv[i], "--hidden-window"))
			window = true;
		else if (!std::strcmp(argv[i], "--scale") && i + 1 < argc)
			EmuConfig.GS.UpscaleMultiplier = static_cast<float>(std::atof(argv[++i]));
		else if (!std::strcmp(argv[i], "--cache") && i + 1 < argc)
			ps2::gs::pcsx2::set_cache_folder(argv[++i]);
	}

#ifdef _WIN32
	if (window)
	{
		WNDCLASSW wc = {};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"ps2pcsx2gstest";
		RegisterClassW(&wc);
		const HWND handle = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 640, 448, nullptr, nullptr, wc.hInstance, nullptr);
		ps2::gs::pcsx2::set_window(ps2::gs::pcsx2::Window::win32, nullptr, handle, 640, 448);
	}
#else
	if (window)
	{
#ifdef HIDDEN_WINDOW
		static HiddenWindow hidden;
		if (!hidden.open(640, 448))
			return 2;
		if (hidden.wayland)
			ps2::gs::pcsx2::set_window(ps2::gs::pcsx2::Window::wayland, hidden.display, hidden.surface, 640, 448);
		else
			ps2::gs::pcsx2::set_window(ps2::gs::pcsx2::Window::x11, hidden.display, reinterpret_cast<void*>(static_cast<std::uintptr_t>(hidden.window)), 640, 448);
#else
		std::printf("--hidden-window: built without SDL2, going on without one\n");
#endif
	}
#endif

	// A 640x448 NTSC picture at address 0.
	reg(0x00, 1 | (1 << 2) | (0xFF << 8));                                       // PMODE: circuit 1
	reg(0x10, (32 << 3) | (2 << 13));                                            // SMODE1: NTSC
	reg(0x20, 1);                                                                // SMODE2: interlaced, every field shows every second line
	reg(0x60, 0x00C7800601A01801ull);                                            // SYNCV
	reg(0x70, 10 << 9);                                                          // DISPFB1: 640 wide
	reg(0x80, 636 | (50 << 12) | (3 << 23) | (2559ull << 32) | (447ull << 44)); // DISPLAY1

	double t = now();
	if (!ps2_pcsx2_gs_open(renderer, g_registers))
	{
		std::printf("BAD  %s did not open\n", renderer);
		return 2;
	}
	std::printf("ok   %s opened in %.0f ms\n", renderer, now() - t);

	// A 64x64 texture of four colours at 2 MB.
	constexpr u32 kTexture = 0x2000;
	constexpr u32 kColours[4] = {0x80FF8000, 0x8000FF80, 0x808000FF, 0x80C0C0C0};
	t = now();
	Packet p;
	p.ad(BITBLTBUF, (static_cast<u64>(kTexture) << 32) | (1ull << 48));
	p.ad(TRXPOS, 0);
	p.ad(TRXREG, 64 | (64ull << 32));
	p.ad(TRXDIR, 0);
	p.send();
	std::vector<u32> image(4 + 64 * 64);
	const u64 tag[2] = {(64 * 64 / 4) | (1ull << 15) | (2ull << 58), 0}; // IMAGE
	std::memcpy(image.data(), tag, 16);
	for (u32 y = 0; y < 64; y++)
		for (u32 x = 0; x < 64; x++)
			image[4 + y * 64 + x] = kColours[(y / 32) * 2 + x / 32];
	GSgifTransfer(reinterpret_cast<const u8*>(image.data()), static_cast<u32>(image.size() / 4));

	p.ad(PRMODECONT, 1);
	p.ad(FRAME_1, 10ull << 16);
	p.ad(ZBUF_1, 140 | (1ull << 24) | (1ull << 32));
	p.ad(SCISSOR_1, (639ull << 16) | (447ull << 48));
	p.ad(XYOFFSET_1, (1728 * 16) | (static_cast<u64>(1824 * 16) << 32));
	p.ad(TEST_1, 0x30000);
	p.ad(PRIM, 6); // a sprite over everything: the clear
	p.ad(RGBAQ, 0x80402010);
	p.ad(XYZ2, xyz(0, 0));
	p.ad(XYZ2, xyz(640, 448));
	p.ad(PRIM, 3); // a triangle
	p.ad(RGBAQ, 0x800000FF);
	p.ad(XYZ2, xyz(100, 100));
	p.ad(XYZ2, xyz(300, 100));
	p.ad(XYZ2, xyz(100, 300));
	p.ad(TEXFLUSH, 0);
	p.ad(TEX0_1, kTexture | (1ull << 14) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35)); // 64x64, RGBA, decal
	p.ad(PRIM, 6 | (1 << 4) | (1 << 8)); // a textured sprite, twice as large
	p.ad(UV, uv(0, 0));
	p.ad(XYZ2, xyz(400, 200));
	p.ad(UV, uv(64, 64));
	p.ad(XYZ2, xyz(528, 328));
	p.send();

	GSvsync(1, true);
	std::printf("ok   first picture in %.0f ms\n", now() - t);

	// The texture never left the GS's memory, so every renderer, the null one too, must return it.
	const std::vector<u32> texture = read_back(kTexture, 1, 0, 0, 64, 64);
	for (u32 i = 0; i < 4; i++)
	{
		char name[32];
		std::snprintf(name, sizeof(name), "texture part %u", i);
		expect(name, texture[(i / 2 * 32 + 16) * 64 + i % 2 * 32 + 16], kColours[i]);
	}

	if (std::strcmp(renderer, "null"))
	{
		const std::vector<u32> frame = read_back(0, 10, 0, 0, 640, 448);
		const auto at = [&](u32 x, u32 y) { return frame[y * 640 + x]; };
		expect("clear, top left", at(0, 0), 0x402010);
		expect("clear, bottom right", at(639, 447), 0x402010);
		expect("triangle, inside", at(150, 150), 0x0000FF);
		expect("triangle, outside its edge", at(250, 250), 0x402010);
		expect("sprite, first colour", at(420, 220), kColours[0]);
		expect("sprite, second colour", at(500, 220), kColours[1]);
		expect("sprite, third colour", at(420, 300), kColours[2]);
		expect("sprite, fourth colour", at(500, 300), kColours[3]);

		// The picture as it is shown, after PCSX2's own merging of the two display circuits.
		u32 width = 0, height = 0;
		std::vector<u32> shown;
		if (GSSaveSnapshotToMemory(640, 448, false, false, &width, &height, &shown) && width && height)
		{
			std::printf("ok   shown picture is %ux%u\n", width, height);
			expect("shown: triangle", shown[(150 * height / 448) * width + 150 * width / 640], 0x0000FF);
			expect("shown: sprite", shown[(300 * height / 448) * width + 420 * width / 640], kColours[2]);
		}
		else
		{
			std::printf("BAD  no shown picture\n");
			g_failed++;
		}
	}

	// A save state: size, save, load, and the texture is still there.
	freezeData state = {};
	if (GSfreeze(FreezeAction::Size, &state) == 0 && state.size > 0)
	{
		std::vector<u8> bytes(state.size);
		state.data = bytes.data();
		const bool saved = GSfreeze(FreezeAction::Save, &state) == 0 && GSfreeze(FreezeAction::Load, &state) == 0;
		std::printf("%s save state of %d bytes\n", saved ? "ok  " : "BAD ", state.size);
		g_failed += !saved;
		expect("texture after loading", read_back(kTexture, 1, 0, 0, 64, 64)[16 * 64 + 16], kColours[0]);
	}
	else
	{
		std::printf("BAD  no save state\n");
		g_failed++;
	}

	for (int i = 0; i < 3; i++)
		GSvsync(i & 1, true);
	GSclose();
	std::printf("%s: %s\n", renderer, g_failed ? "FAILED" : "passed");
	return g_failed ? 1 : 0;
}
