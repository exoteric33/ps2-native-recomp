// Part of ps2-native-recomp, GPL-3.0-or-later. Stands in for the PCSX2 header of the same name: only what its graphics part uses.
#pragma once

#include <cstddef>

// The types the devices' RenderImGui() needs. What it draws is our own panel, one rectangle (gs/pcsx2/panel.cpp).
using ImTextureID = unsigned long long;
using ImDrawIdx = unsigned short;
constexpr ImTextureID ImTextureID_Invalid = 0;

enum ImTextureStatus { ImTextureStatus_OK, ImTextureStatus_Destroyed, ImTextureStatus_WantCreate, ImTextureStatus_WantUpdates, ImTextureStatus_WantDestroy };

struct ImVec2 { float x, y; };
struct ImVec4 { float x, y, z, w; };
struct ImDrawVert { ImVec2 pos; ImVec2 uv; unsigned col; };

template <typename T>
struct ImVector
{
	int Size = 0;
	T* Data = nullptr;
	T& operator[](int i) const { return Data[i]; }
	T* begin() const { return Data; }
	T* end() const { return Data + Size; }
};

struct ImTextureRect { unsigned short x, y, w, h; };

struct ImTextureData
{
	ImTextureStatus Status = ImTextureStatus_Destroyed;
	void* BackendUserData = nullptr;
	int Width = 0, Height = 0, BytesPerPixel = 4, RefCount = 0;
	unsigned char* Pixels = nullptr;
	ImTextureRect UpdateRect{};
	void SetTexID(ImTextureID) {}
	void* GetPixelsAt(int x, int y) const { return Pixels + (static_cast<size_t>(y) * Width + x) * BytesPerPixel; }
};

struct ImDrawList;
struct ImDrawCmd
{
	ImVec4 ClipRect{};
	unsigned VtxOffset = 0, IdxOffset = 0, ElemCount = 0;
	void (*UserCallback)(const ImDrawList*, const ImDrawCmd*) = nullptr;
	ImTextureID TextureID = ImTextureID_Invalid;
	ImTextureID GetTexID() const { return TextureID; }
};

struct ImDrawList
{
	ImVector<ImDrawCmd> CmdBuffer;
	ImVector<ImDrawIdx> IdxBuffer;
	ImVector<ImDrawVert> VtxBuffer;
};

struct ImDrawData
{
	int CmdListsCount = 0;
	ImVector<ImDrawList*> CmdLists;
};

struct ImGuiPlatformIO { ImVector<ImTextureData*> Textures; };

namespace ImGui
{
	inline ImGuiPlatformIO& GetPlatformIO() { static ImGuiPlatformIO io; return io; }
	inline void* GetCurrentContext() { return nullptr; }
	inline void Render() {}
	const ImDrawData* GetDrawData();
} // namespace ImGui
