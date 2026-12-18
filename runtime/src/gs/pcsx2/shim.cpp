// Part of ps2-native-recomp, GPL-3.0-or-later.
// The functions PCSX2's graphics part calls in the rest of PCSX2, answered for our runner. Our runner has its own menus, window, video recording
// and settings, so most of them do nothing.
#include "gs/pcsx2/pcsx2_gs.hpp"

#include "Config.h"
#include "Counters.h"
#include "GS/GS.h"
#include "GS/GSCapture.h"
#include "GS/GSPng.h"
#include "GS/GSUtil.h"
#include "GS/MultiISA.h"
#include "Host.h"
#include "VMManager.h"
#include "common/Console.h"
#include "common/CrashHandler.h"
#include "common/HostSys.h"
#include "common/Image.h"
#include "common/Threading.h"
#include "common/WindowInfo.h"
#include "placeholder_memory.h"

#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace ps2::gs::pcsx2 {

struct ShaderFile { const char* name; const char* text; };
extern const ShaderFile kShaderFiles[];

static WindowInfo g_window;
static std::string g_serial;
static std::string g_title;
static u32 g_crc = 0;

void set_window(Window type, void* display, void* handle, std::uint32_t width, std::uint32_t height, float scale, float refresh_rate)
{
	constexpr WindowInfo::Type types[] = {WindowInfo::Type::Surfaceless, WindowInfo::Type::Win32, WindowInfo::Type::X11, WindowInfo::Type::Wayland,
		WindowInfo::Type::MacOS};
	g_window = {};
	g_window.type = types[static_cast<int>(type)];
	g_window.display_connection = display;
	g_window.window_handle = handle;
	g_window.surface_width = width;
	g_window.surface_height = height;
	g_window.surface_scale = scale;
	g_window.surface_refresh_rate = refresh_rate;
}

void set_cache_folder(std::string folder)
{
	EmuConfig.GS.DisableShaderCache = folder.empty();
	EmuFolders::Cache = std::move(folder);
}

static int g_log_level = LOGLEVEL_INFO;

void set_log_level(int level) { g_log_level = level; }

static void log_line(LOGLEVEL, ConsoleColors, std::string_view message)
{
	std::fprintf(stderr, "[gs] %.*s\n", static_cast<int>(message.size()), message.data());
}

void set_game(std::string serial, std::uint32_t crc, std::string title)
{
	g_serial = std::move(serial);
	g_title = std::move(title);
	g_crc = crc;
}

}  // namespace ps2::gs::pcsx2

using namespace ps2::gs::pcsx2;

#if !defined(_WIN32) && !defined(__APPLE__)
#include <dlfcn.h>
// The shader compiler of the Vulkan renderer is the system's package; its file has another name on Debian and Ubuntu. The first name that
// loads (VKShaderCache.cpp opens it), null: none.
const char* ps2_shaderc_library()
{
	for (const char* name : {"libshaderc_shared.so.1", "libshaderc.so.1", "libshaderc_shared.so"})
	{
		if (void* library = dlopen(name, RTLD_LAZY))
		{
			dlclose(library);
			return name;
		}
	}
	return nullptr;
}
#endif

static const std::uint8_t* g_registers = nullptr;

extern "C" bool ps2_pcsx2_gs_open(const char* renderer, std::uint8_t* registers)
{
	g_registers = registers;
	Log::SetHostOutputLevel(static_cast<LOGLEVEL>(g_log_level), log_line);
	GSRendererType type = GSRendererType::Auto;
	if (!std::strcmp(renderer, "null"))
		type = GSRendererType::Null;
	else if (!std::strcmp(renderer, "d3d11"))
		type = GSRendererType::DX11;
	else if (!std::strcmp(renderer, "d3d12"))
		type = GSRendererType::DX12;
	else if (!std::strcmp(renderer, "vulkan"))
		type = GSRendererType::VK;
	else if (std::strcmp(renderer, "auto"))
		return false;
	if (EmuFolders::Cache.empty())
		EmuConfig.GS.DisableShaderCache = true;
#ifdef _WIN32
	if (!placeholder_memory())
	{
		std::fprintf(stderr, "[gs] PCSX2's renderer needs Windows 10 version 1803 or newer\n");
		return false;
	}
#endif
	const bool automatic = type == GSRendererType::Auto;
	if (automatic)
		type = GSUtil::GetPreferredRenderer();
#if !defined(_WIN32) && !defined(__APPLE__)
	if (type == GSRendererType::VK && !ps2_shaderc_library())
	{
		std::fprintf(stderr, "[gs] PCSX2's renderer needs the shaderc library, which is not on this system: install the package shaderc (Debian and Ubuntu: libshaderc1, "
							 "Fedora: libshaderc)\n");
		return false;
	}
	// PS2_GS_FETCH=0: shaders read the picture they draw on behind barriers, not with the driver's framebuffer fetch. NVIDIA's and AMD's drivers do
	// not offer that; Mesa's software driver does, and draws God of War wrong with it
	if (const char* fetch = std::getenv("PS2_GS_FETCH"); fetch && !std::strcmp(fetch, "0"))
		EmuConfig.GS.DisableFramebufferFetch = true;
#endif
	EmuConfig.GS.Renderer = type;
	if (GSopen(EmuConfig.GS, type, registers, GSVSyncMode::Disabled, false))
	{
		if (automatic)
			std::fprintf(stderr, "[gs] automatic choice: %s\n", Pcsx2Config::GSOptions::GetRendererName(type));
		return true;
	}
#ifdef _WIN32
	if (automatic && type != GSRendererType::DX11)
	{
		std::fprintf(stderr, "[gs] %s did not open, trying Direct3D 11\n", Pcsx2Config::GSOptions::GetRendererName(type));
		EmuConfig.GS.Renderer = GSRendererType::DX11;
		return GSopen(EmuConfig.GS, GSRendererType::DX11, registers, GSVSyncMode::Disabled, false);
	}
#endif
	return false;
}

GSLibraryConfig EmuConfig;

namespace EmuFolders
{
	std::string AppRoot;
	std::string DataRoot;
	std::string Cache;
	std::string Logs;
	std::string Resources;
	std::string Snapshots;
	std::string Textures;
	std::string Videos;
} // namespace EmuFolders

// Windows and Linux files of common/ that hold these two also hold much we do not need (WinMisc.cpp, LnxMisc.cpp).
u64 GetTickFrequency() { return 1000000000; }
u64 GetCPUTicks()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Threading::SleepUntil(u64 ticks)
{
	std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(ticks)));
}

void CrashHandler::WriteDumpForCaller() {}

// Set by PCSX2's IPU while a film plays: some of its games' fixes look at it.
bool FMVstarted = false;

// No libpng, jpeg or webp: no screenshot files from in here.
RGBA8Image::RGBA8Image() = default;
RGBA8Image::RGBA8Image(RGBA8Image&&) = default;
bool RGBA8Image::SaveToFile(const char*, u8) const { return false; }

namespace Host
{
	std::optional<std::string> ReadEmbeddedShader(const char* filename)
	{
		for (const ShaderFile* file = kShaderFiles; file->name; file++)
		{
			if (!std::strcmp(file->name, filename))
				return std::string(file->text);
		}
		Console.ErrorFmt("GS: shader file {} is not in the program", filename);
		return std::nullopt;
	}

	const char* TranslateToCString(const std::string_view, const std::string_view msg) { return msg.data(); }
	std::string_view TranslateToStringView(const std::string_view, const std::string_view msg) { return msg; }
	std::string TranslateToString(const std::string_view, const std::string_view msg) { return std::string(msg); }
	std::string TranslatePluralToString(const char*, const char* msg, const char*, int count)
	{
		std::string text(msg);
		if (const size_t at = text.find("%n"); at != std::string::npos)
			text.replace(at, 2, std::to_string(count));
		return text;
	}

	void AddOSDMessage(std::string message, float) { Console.WriteLnFmt("GS: {}", message); }
	void AddKeyedOSDMessage(std::string, std::string message, float) { Console.WriteLnFmt("GS: {}", message); }
	void AddIconOSDMessage(std::string, const char*, const std::string_view message, float) { Console.WriteLnFmt("GS: {}", message); }
	void ReportErrorAsync(const std::string_view title, const std::string_view message) { Console.ErrorFmt("GS: {}: {}", title, message); }
	void ReportFormattedErrorAsync(const std::string_view title, const char* format, ...)
	{
		char text[1024];
		va_list args;
		va_start(args, format);
		std::vsnprintf(text, sizeof(text), format, args);
		va_end(args);
		ReportErrorAsync(title, text);
	}

	std::string GetStringSettingValue(const char*, const char*, const char* default_value) { return default_value; }
	bool GetBaseBoolSettingValue(const char*, const char*, bool default_value) { return default_value; }

	std::optional<WindowInfo> AcquireRenderWindow(bool) { return g_window; }
	void ReleaseRenderWindow() {}
	void BeginPresentFrame() {}
	bool IsFullscreen() { return false; }
	void SetFullscreen(bool) {}
	void RunOnCPUThread(std::function<void()> function, bool) { function(); }
} // namespace Host

const char* ReportVideoMode()
{
	constexpr const char* names[] = {"Unknown", "NTSC", "PAL", "VESA", "SDTV 480p", "HDTV 720p", "HDTV 1080i"};
	return names[static_cast<int>(GSgetDisplayMode())];
}

const char* ReportInterlaceMode()
{
	const u8 smode2 = g_registers ? g_registers[0x20] : 0;
	return !(smode2 & 1) ? "Progressive" : (smode2 & 2) ? "Interlaced (Frame)" : "Interlaced (Field)";
}

double GetVerticalFrequency() { return GSgetDisplayMode() == GSVideoMode::PAL ? 50.0 : 59.94; }

namespace VMManager
{
	bool HasValidVM() { return true; }
	std::string GetDiscSerial() { return g_serial; }
	u32 GetDiscCRC() { return g_crc; }
	std::string GetTitle(bool) { return g_title; }

	const std::vector<u32>& Internal::GetSoftwareRendererProcessorList()
	{
		static const std::vector<u32> none;
		return none;
	}
} // namespace VMManager

// No video recording.
namespace GSCapture
{
	bool BeginCapture(float, GSVector2i, float, std::string) { return false; }
	bool DeliverVideoFrame(GSTexture*) { return false; }
	void EndCapture() {}
	bool IsCapturing() { return false; }
	bool IsCapturingVideo() { return false; }
	GSVector2i GetSize() { return {}; }
	std::string GetNextCaptureFileName() { return {}; }
	void Flush() {}
} // namespace GSCapture

// No libpng: PCSX2's debug pictures are not written. Our runner saves its own screenshots.
bool GSPng::Save(GSPng::Format, const std::string&, const u8*, int, int, int, int, bool) { return false; }
