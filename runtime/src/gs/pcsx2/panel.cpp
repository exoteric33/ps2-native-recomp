// Part of ps2-native-recomp, GPL-3.0-or-later.
// Our quick menu and messages over the shown picture. PCSX2's devices draw their own on-screen text with Dear ImGui at the end of every
// present (RenderImGui: textured triangles, alpha blended, in window pixels). Dear ImGui is not here; this file answers in its place with
// one rectangle that carries our panel's picture, so no file of PCSX2 is changed for it.
#include "gs/pcsx2/pcsx2_gs.hpp"

#include "GS/Renderers/Common/GSDevice.h"
#include "ImGui/ImGuiManager.h"
#include "imgui.h"

#include <cstring>
#include <vector>

namespace ps2::gs::pcsx2 {

namespace {

struct Panel
{
	std::vector<std::uint32_t> pixels; // kept, so that a lost graphics device gets the panel back and the same picture is not uploaded twice
	std::uint32_t width = 0, height = 0, x = 0, y = 0;
	GSTexture* texture = nullptr;
	bool on = false;
} g_panel;

void drop_texture()
{
	if (g_panel.texture)
		g_gs_device->Recycle(g_panel.texture);
	g_panel.texture = nullptr;
}

void upload()
{
	const int width = static_cast<int>(g_panel.width), height = static_cast<int>(g_panel.height);
	if (g_panel.texture && (g_panel.texture->GetWidth() != width || g_panel.texture->GetHeight() != height))
		drop_texture();
	if (!g_panel.texture)
		g_panel.texture = g_gs_device->CreateTexture(width, height, 1, GSTexture::Format::Color);
	if (g_panel.texture && !g_panel.texture->Update(GSVector4i(0, 0, width, height), g_panel.pixels.data(), width * 4))
		drop_texture();
}

} // namespace

// Between two presents, on the drawing thread. The picture goes to the graphics card only when it is another one.
void set_panel(const std::uint32_t* rgba, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y)
{
	g_panel.on = rgba && width && height && g_gs_device && !dead() && width <= g_gs_device->GetMaxTextureSize() && height <= g_gs_device->GetMaxTextureSize();
	if (!g_panel.on)
		return;
	g_panel.x = x;
	g_panel.y = y;
	const std::size_t count = static_cast<std::size_t>(width) * height;
	if (g_panel.texture && g_panel.width == width && g_panel.height == height && !std::memcmp(g_panel.pixels.data(), rgba, count * 4))
		return;
	g_panel.pixels.assign(rgba, rgba + count);
	g_panel.width = width;
	g_panel.height = height;
	upload();
}

} // namespace ps2::gs::pcsx2

using namespace ps2::gs::pcsx2;

// Before the device goes: its textures go with it.
void ImGuiManager::Shutdown(bool)
{
	drop_texture();
	device_closing();
}

// In a new device, after the old one was lost while the panel was up.
bool ImGuiManager::Initialize()
{
	if (g_panel.on)
		upload();
	return true;
}

const ImDrawData* ImGui::GetDrawData()
{
	static ImDrawVert corners[4];
	static ImDrawIdx order[6] = {0, 1, 2, 2, 1, 3};
	static ImDrawCmd command;
	static ImDrawList list;
	static ImDrawList* lists[1] = {&list};
	static ImDrawData data;
	data.CmdListsCount = g_panel.on && g_panel.texture ? 1 : 0;
	if (!data.CmdListsCount)
		return &data;
	const float x0 = static_cast<float>(g_panel.x), y0 = static_cast<float>(g_panel.y);
	const float x1 = x0 + static_cast<float>(g_panel.width), y1 = y0 + static_cast<float>(g_panel.height);
	for (int i = 0; i < 4; i++)
		corners[i] = {{i & 1 ? x1 : x0, i & 2 ? y1 : y0}, {i & 1 ? 1.0f : 0.0f, i & 2 ? 1.0f : 0.0f}, 0xFFFFFFFFu};
	command.ClipRect = {x0, y0, x1, y1};
	command.ElemCount = 6;
	command.TextureID = reinterpret_cast<ImTextureID>(g_panel.texture->GetNativeHandle());
	list.CmdBuffer = {1, &command};
	list.IdxBuffer = {6, order};
	list.VtxBuffer = {4, corners};
	data.CmdLists = {1, lists};
	return &data;
}
