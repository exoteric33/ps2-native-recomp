// Part of ps2-native-recomp, GPL-3.0-or-later.
// What each fix sets follows GameEntry::applyGSHardwareFixes in PCSX2 v2.8.2's pcsx2/GameDatabase.cpp (Copyright 2002-2026 PCSX2 Dev Team, GPL-3.0+).
#include "gs/pcsx2/game_list.hpp"

#include "GS/GS.h"

#include <algorithm>
#include <charconv>
#include <optional>
#include <vector>

namespace ps2::gs::pcsx2 {

namespace {

struct Entry
{
	std::string_view fixes, serials;
};

constexpr Entry kList[] = {
#include "gs_hw_fixes.inc"
};

using Options = Pcsx2Config::GSOptions;

enum class Result
{
	set,
	hint,    // PCSX2 only shows a message for it
	unknown, // no such fix, or no such function in the renderer
	value,   // PCSX2 ignores a value out of range too
};

// PCSX2 takes these back at 1x (GSOptions::MaskUpscalingHacks); here only for the log.
constexpr std::string_view kAboveNative[] = {"alignSprite", "mergeSprite", "forceEvenSpritePosition", "bilinearUpscale", "nativePaletteDraw", "halfPixelOffset",
	"roundSprite", "nativeScaling"};

template <typename T>
Result ranged(T& field, int value, T last)
{
	if (value < 0 || value > static_cast<int>(last))
		return Result::value;
	field = static_cast<T>(value);
	return Result::set;
}

template <typename T>
constexpr T before(T count)
{
	return static_cast<T>(static_cast<int>(count) - 1);
}

// own: the player's, not the list's. The list only fills in what is still "automatic" or lowers it; the player's value counts as it is.
Result set_fix(Options& gs, std::string_view name, std::string_view text, bool own)
{
	// Functions of the renderer, by name. By hand, 0 takes the list's one out.
	const auto function = [&](s16& field, s16 (*lookup)(std::string_view)) {
		const s16 id = lookup(text);
		if (id < 0 && !(own && text == "0"))
			return Result::unknown;
		field = id;
		return Result::set;
	};
	if (name == "getSkipCount")
		return function(gs.GetSkipCountFunctionId, GSLookupGetSkipCountFunctionId);
	if (name == "beforeDraw")
		return function(gs.BeforeDrawFunctionId, GSLookupBeforeDrawFunctionId);
	if (name == "moveHandler")
		return function(gs.MoveHandlerFunctionId, GSLookupMoveHandlerFunctionId);

	int value = 1;
	if (!text.empty())
	{
		const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
		if (error != std::errc() || end != text.data() + text.size())
			return Result::value;
	}

#define PS2_SWITCH(fix, field) \
	if (name == fix) \
	{ \
		gs.field = value > 0; \
		return Result::set; \
	}
	PS2_SWITCH("cpuFramebufferConversion", UserHacks_CPUFBConversion)
	PS2_SWITCH("readTCOnClose", UserHacks_ReadTCOnClose)
	PS2_SWITCH("disableDepthSupport", UserHacks_DisableDepthSupport)
	PS2_SWITCH("preloadFrameData", PreloadFrameWithGSData)
	PS2_SWITCH("disablePartialInvalidation", UserHacks_DisablePartialInvalidation)
	PS2_SWITCH("alignSprite", UserHacks_AlignSpriteX)
	PS2_SWITCH("mergeSprite", UserHacks_MergePPSprite)
	PS2_SWITCH("forceEvenSpritePosition", UserHacks_ForceEvenSpritePosition)
	PS2_SWITCH("nativePaletteDraw", UserHacks_NativePaletteDraw)
	PS2_SWITCH("estimateTextureRegion", UserHacks_EstimateTextureRegion)
	PS2_SWITCH("drawBuffering", UserHacks_DrawBuffering)
	PS2_SWITCH("PCRTCOffsets", PCRTCOffsets)
	PS2_SWITCH("PCRTCOverscan", PCRTCOverscan)
	PS2_SWITCH("mipmap", HWMipmap)
	PS2_SWITCH("accurateAlphaTest", HWAccurateAlphaTest)
#undef PS2_SWITCH

	if (name == "autoFlush")
		return ranged(gs.UserHacks_AutoFlush, value, GSHWAutoFlushLevel::Enabled);
	if (name == "textureInsideRT")
		return ranged(gs.UserHacks_TextureInsideRt, value, GSTextureInRtMode::MergeTargets);
	if (name == "limit24BitDepth")
		return ranged(gs.UserHacks_Limit24BitDepth, value, GSLimit24BitDepth::PrioritizeLower);
	if (name == "bilinearUpscale")
		return ranged(gs.UserHacks_BilinearHack, value, before(GSBilinearDirtyMode::MaxCount));
	if (name == "halfPixelOffset")
		return ranged(gs.UserHacks_HalfPixelOffset, value, before(GSHalfPixelOffset::MaxCount));
	if (name == "nativeScaling")
		return ranged(gs.UserHacks_NativeScaling, value, before(GSNativeScaling::MaxCount));
	if (name == "gpuTargetCLUT")
		return ranged(gs.UserHacks_GPUTargetCLUTMode, value, GSGPUTargetCLUTMode::InsideTarget);

	if (name == "skipDrawStart" || name == "skipDrawEnd" || name == "roundSprite" || name == "cpuSpriteRenderBW" || name == "cpuSpriteRenderLevel" || name == "cpuCLUTRender")
	{
		if (value < 0)
			return Result::value;
		if (name == "skipDrawStart")
			gs.SkipDrawStart = value;
		else if (name == "skipDrawEnd")
			gs.SkipDrawEnd = value;
		else if (name == "roundSprite")
			gs.UserHacks_RoundSprite = static_cast<s8>(value);
		else if (name == "cpuSpriteRenderBW")
			gs.UserHacks_CPUSpriteRenderBW = static_cast<u8>(value);
		else if (name == "cpuSpriteRenderLevel")
			gs.UserHacks_CPUSpriteRenderLevel = static_cast<u8>(value);
		else
			gs.UserHacks_CPUCLUTRender = static_cast<u8>(value);
		return Result::set;
	}

	if (name == "trilinearFiltering")
	{
		TriFiltering wanted;
		const Result result = ranged(wanted, value, TriFiltering::Forced);
		if (result == Result::set && (own || gs.TriFilter == TriFiltering::Automatic))
			gs.TriFilter = wanted;
		return result;
	}
	if (name == "deinterlace")
	{
		GSInterlaceMode wanted;
		const Result result = ranged(wanted, value, before(GSInterlaceMode::Count));
		if (result == Result::set && (own || gs.InterlaceMode == GSInterlaceMode::Automatic))
			gs.InterlaceMode = wanted;
		return result;
	}
	if (name == "texturePreloading")
	{
		TexturePreloadingLevel wanted;
		const Result result = ranged(wanted, value, TexturePreloadingLevel::Full);
		if (result == Result::set)
			gs.TexturePreloading = own ? wanted : std::min(gs.TexturePreloading, wanted);
		return result;
	}
	if (name == "gpuPaletteConversion")
	{
		// 2: on if whole textures are preloaded, else as it was
		if (value <= 1)
			gs.GPUPaletteConversion = value != 0;
		else if (gs.TexturePreloading == TexturePreloadingLevel::Full)
			gs.GPUPaletteConversion = true;
		return Result::set;
	}
	if (name == "minimumBlendingLevel" || name == "maximumBlendingLevel")
	{
		AccBlendLevel limit;
		const Result result = ranged(limit, value, AccBlendLevel::Maximum);
		if (result == Result::set)
			gs.AccurateBlendingUnit = name[1] == 'i' ? std::max(gs.AccurateBlendingUnit, limit) : std::min(gs.AccurateBlendingUnit, limit);
		return result;
	}
	if (name == "recommendedBlendingLevel" || name == "recommendedAccurateAlphaTest" || name == "recommendedHWAA1")
		return Result::hint;
	return Result::unknown;
}

struct Fix
{
	std::string_view name, value;
	std::string text() const { return std::string(name) + "=" + std::string(value.empty() ? "1" : value); }
};

std::vector<Fix> split(std::string_view entry)
{
	std::vector<Fix> fixes;
	while (!entry.empty())
	{
		const std::size_t end = std::min(entry.find(','), entry.size());
		std::string_view item = entry.substr(0, end);
		entry.remove_prefix(std::min(end + 1, entry.size()));
		while (!item.empty() && item.front() == ' ')
			item.remove_prefix(1);
		while (!item.empty() && item.back() == ' ')
			item.remove_suffix(1);
		if (item.empty())
			continue;
		const std::size_t equals = std::min(item.find('='), item.size());
		fixes.push_back({item.substr(0, equals), item.substr(std::min(equals + 1, item.size()))});
	}
	return fixes;
}

void add(std::string& list, const std::string& item) { list += (list.empty() ? "" : ", ") + item; }

// The hints PCSX2 shows on the screen: what the list would rather have and the settings do not give.
std::string hints(const Options& gs, const std::vector<Fix>& fixes)
{
	std::string text;
	for (const Fix& fix : fixes)
	{
		const int value = std::atoi(std::string(fix.value).c_str());
		if (fix.name == "recommendedBlendingLevel" && static_cast<int>(gs.AccurateBlendingUnit) < value)
			add(text, "blending level " + std::to_string(value) + " (PS2_GS_BLEND=" + std::to_string(value) + "; now " +
						  std::to_string(static_cast<int>(gs.AccurateBlendingUnit)) + ")");
		else if (fix.name == "recommendedAccurateAlphaTest" && static_cast<int>(gs.HWAccurateAlphaTest) < value)
			add(text, "the accurate alpha test (PS2_GS_FIXES=accurateAlphaTest=1)");
		else if (fix.name == "recommendedHWAA1" && static_cast<int>(gs.HWAA1) < value)
			add(text, "smoothed edges, AA1 (there is no switch for it here)");
	}
	return text;
}

} // namespace

std::string list_serial(std::string_view name)
{
	if (const std::size_t folder = name.find_last_of("/\\:"); folder != std::string_view::npos)
		name.remove_prefix(folder + 1);
	name = name.substr(0, name.find(';'));
	std::string serial;
	for (const char c : name)
		if (c != '.' && c != ' ')
			serial += c == '_' ? '-' : c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
	return serial;
}

std::string_view list_entry(std::string_view serial)
{
	const std::string wanted = list_serial(serial);
	if (wanted.empty())
		return {};
	for (const Entry& entry : kList)
		for (std::size_t at = 0; (at = entry.serials.find(wanted, at)) != std::string_view::npos; at += wanted.size())
		{
			const std::size_t end = at + wanted.size();
			if ((at == 0 || entry.serials[at - 1] == ' ') && (end == entry.serials.size() || entry.serials[end] == ' '))
				return entry.fixes;
		}
	return {};
}

std::string apply_fixes(Options& gs, const FixSettings& settings)
{
	std::string log;
	const std::string serial = list_serial(settings.serial);
	const std::vector<Fix> fixes = split(settings.list ? list_entry(serial) : std::string_view());

	std::string set, later, missing;
	for (const Fix& fix : fixes)
	{
		const Result result = set_fix(gs, fix.name, fix.value, false);
		if (result == Result::unknown || result == Result::value)
			add(missing, fix.text());
		else if (result == Result::set)
			add(gs.UpscaleMultiplier <= 1.0f && std::find(std::begin(kAboveNative), std::end(kAboveNative), fix.name) != std::end(kAboveNative) ? later : set, fix.text());
	}
	gs.SkipDrawEnd = std::max(gs.SkipDrawStart, gs.SkipDrawEnd);
	gs.MaskUpscalingHacks();

	if (!settings.list)
		log += "the game list is left out (PS2_GS_LIST=0)\n";
	else if (serial.empty())
		log += "no fixes from PCSX2's game list: the disc's serial is not known\n";
	else if (fixes.empty())
		log += "no fixes for " + serial + " in PCSX2's game list\n";
	else
		log += "fixes for " + serial + " from PCSX2's game list: " + (set.empty() ? "none" : set) + (later.empty() ? "" : " (only above 1x: " + later + ")") + "\n";
	if (!missing.empty())
		log += "not possible here, left out of " + serial + "'s fixes: " + missing + "\n";

	// The player's own settings: as they are, at 1x too.
	std::string own;
	missing.clear();
	if (settings.blending >= 0)
	{
		gs.AccurateBlendingUnit = static_cast<AccBlendLevel>(std::min(settings.blending, static_cast<int>(AccBlendLevel::Maximum)));
		add(own, "PS2_GS_BLEND=" + std::to_string(static_cast<int>(gs.AccurateBlendingUnit)));
	}
	for (const Fix& fix : split(settings.own))
		add(set_fix(gs, fix.name, fix.value, true) == Result::set ? own : missing, fix.text());
	gs.SkipDrawEnd = std::max(gs.SkipDrawStart, gs.SkipDrawEnd);
	if (!own.empty())
		log += "set by hand, wins over the list: " + own + "\n";
	if (!missing.empty())
		log += "PS2_GS_FIXES: not known: " + missing + "\n";
	if (const std::string wishes = hints(gs, fixes); !wishes.empty())
		log += "PCSX2's list recommends for " + serial + ": " + wishes + "\n";
	return log;
}

} // namespace ps2::gs::pcsx2
