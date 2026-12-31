// Part of ps2-native-recomp, GPL-3.0-or-later.
// The picture look (F2) and the overscan crop with PCSX2's renderer. Included by wire.cpp only.
// PCSX2 has the parts (LinearPresent, CASMode, Crop), but its settings do not fit the menu: "Bilinear (Sharp)" resizes the game's picture itself,
// so it would be in the pictures of a report and would change only with the next vertical blank; PresentCurrentFrame, which shows the picture again
// while the menu is open, leaves the sharpening out; Crop counts in whole pixels of the console and is in the saved pictures too. So those settings
// stay as they are, and this works on a copy between the finished picture and the window, for both kinds of present.
#pragma once

#include "ps2_look.h"

namespace ps2::gs::pcsx2 {
namespace {

GSTexture* g_look_texture = nullptr; // Crisp: the picture enlarged by whole numbers

void look_free()
{
	if (g_look_texture && g_gs_device)
		g_gs_device->Recycle(g_look_texture);
	g_look_texture = nullptr;
}

// An odd bar beside the picture puts it at half a pixel, and the smooth present then mixes every two neighbours: that takes away what a sharp look
// has just made. Soft keeps that place, as it always had it.
void look_whole_place(GSVector4& place)
{
	const float x = std::floor(place.x) - place.x, y = std::floor(place.y) - place.y;
	place = place + GSVector4(x, y, x, y);
}

bool look_sharpens() { return g_gs_device && g_gs_device->Features().cas_sharpening; }

} // namespace
} // namespace ps2::gs::pcsx2

void ps2_gs_look(GSTexture*& picture, GSVector4& uv, GSVector4& place)
{
	using namespace ps2::gs::pcsx2;
	const u32 options = ps2::video_options();
	const u32 look = (options >> ps2::gs::kNewLookShift) & 3, crop = (options >> 8) & 7;
	if (look != ps2::gs::kNewLookCrisp)
		look_free();
	if ((!look && !crop) || !g_gs_device->HasSurface())
		return;

	// The classic renderer's crop (blit.wgsl): that part of the picture goes at every edge, and the rest fills the same place.
	static constexpr float kCrop[] = {0.0f, 0.03f, 0.05f, 0.07f, 0.10f, 0.0f, 0.0f, 0.0f};
	const float cut = kCrop[crop], left = 1.0f - 2.0f * cut;
	const GSVector2i size = picture->GetSize();
	const float width = place.z - place.x, height = place.w - place.y;
	if (width < 1.0f || height < 1.0f)
		return;
	uv = GSVector4(cut, cut, 1.0f - cut, 1.0f - cut);

	if (look == ps2::gs::kNewLookCrisp)
	{
		// PCSX2's "Bilinear (Sharp)" (GSDevice::Resize): every pixel whole times larger, at least as large as the window's picture, and the smooth
		// present makes that a little smaller again: only the borders of the pixels blend.
		int times = 1;
		while (size.x * times * left < width || size.y * times * left < height)
			times++;
		times = std::min(times, static_cast<int>(g_gs_device->GetMaxTextureSize()) / std::max(size.x, size.y));
		if (times < 2 || !g_gs_device->ResizeRenderTarget(&g_look_texture, size.x * times, size.y * times, false, true))
			return;
		g_gs_device->StretchRectAuto(picture, GSVector4(0.0f, 0.0f, 1.0f, 1.0f), g_look_texture,
			GSVector4(0.0f, 0.0f, static_cast<float>(size.x * times), static_cast<float>(size.y * times)), Nearest);
		picture = g_look_texture;
		look_whole_place(place);
	}
	else if (look == ps2::gs::kNewLookSharp && look_sharpens())
	{
		// AMD's contrast adaptive sharpening, enlarging in the same step, or at the picture's own size when that is larger than its place.
		const int x = static_cast<int>(size.x * cut + 0.5f), y = static_cast<int>(size.y * cut + 0.5f);
		GSVector4i part(x, y, size.x - x, size.y - y);
		GSTexture* sharp = picture;
		GSVector4 sharp_uv;
		g_gs_device->CAS(sharp, part, sharp_uv, place, part.width() >= width || part.height() >= height);
		if (sharp != picture)
		{
			picture = sharp;
			uv = sharp_uv;
			look_whole_place(place);
		}
	}
}
