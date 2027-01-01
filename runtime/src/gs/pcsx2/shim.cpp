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
#include "GS/Renderers/Common/GSDevice.h"
#include "Host.h"
#include "VMManager.h"
#include "common/Assertions.h"
#include "common/Console.h"
#include "common/CrashHandler.h"
#include "common/HostSys.h"
#include "common/Image.h"
#include "common/Threading.h"
#include "common/WindowInfo.h"
#include "placeholder_memory.h"
#include "ps2_loss.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <string>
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

static const char* g_why_not_open = "";
const char* why_not_open() { return g_why_not_open; }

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

// The lost device. All of it runs on the drawing thread, except refuse_loss (the emulation thread, while the drawing thread goes on).
static void (*g_on_loss)(const char* why) = nullptr;
static void (*g_on_closing)() = nullptr;
static std::atomic<bool> g_lost{false}, g_refused{false}, g_dead{false}, g_can_reopen{false};

void set_loss_calls(void (*lost)(const char* why), void (*closing)())
{
	g_on_loss = lost;
	g_on_closing = closing;
}

void device_closing()
{
	if (g_on_closing)
		g_on_closing();
}

bool dead() { return g_dead.load(std::memory_order_relaxed); }

void next_loss_run()
{
	g_lost = false;
	g_refused = false;
	g_dead = false;
	g_can_reopen = false;
}

void refuse_loss(const char* why)
{
	g_refused = true;
	if (dead() && g_can_reopen)
		g_dead = false; // its next present opens a new device
	else if (dead())
		pxFailRel(why); // as without us: the message, then the end
}

// PS2_GS_LOSE=<n>:<way>: at the n-th vertical blank with this renderer the device is lost. For tests only. The ways:
//   report  BeginPresent says so once (PCSX2 opens a new device)
//   twice   and every time after that (its rule of 15 seconds)
//   gone    once, and no new device opens
//   list    Direct3D 12: a wrong command makes it refuse one list
//   lists   every list from then on
//   removed Direct3D 12: the device is really removed (ID3D12Device5::RemoveDevice)
struct TestLoss
{
	u64 at = 0, now = 0;
	std::string way;
	bool done = false;
};

static TestLoss& test_loss()
{
	static TestLoss test = [] {
		TestLoss t;
		const char* spec = std::getenv("PS2_GS_LOSE");
		const char* colon = spec ? std::strchr(spec, ':') : nullptr;
		if (colon)
		{
			t.at = std::strtoull(spec, nullptr, 10);
			t.way = colon + 1;
		}
		return t;
	}();
	return test;
}

void count_vsync() { test_loss().now++; }

}  // namespace ps2::gs::pcsx2

bool ps2_gs_test_loss(const char* way)
{
	using namespace ps2::gs::pcsx2;
	TestLoss& t = test_loss();
	if (t.way.empty() || t.now < t.at || t.way != way)
		return false;
	if (t.done)
		return t.way == "twice" || t.way == "lists";
	t.done = true;
	std::fprintf(stderr, "[gs] test: the device is lost at vertical blank %llu (%s)\n", static_cast<unsigned long long>(t.now), way);
	return true;
}

bool ps2_gs_lost(const char* why)
{
	using namespace ps2::gs::pcsx2;
	if (g_refused || !g_on_loss)
		return false;
	if (!g_lost.exchange(true))
		g_on_loss(why);
	return true;
}

void ps2_gs_dead(bool can_reopen)
{
	using namespace ps2::gs::pcsx2;
	g_can_reopen = can_reopen;
	g_dead = true;
	if (g_refused)
		pxFailRel("The graphics device is lost and the classic renderer could not take over.");
}

bool ps2_gs_check_failed(const char* file, int line, const char* func, const char* msg)
{
	using namespace ps2::gs::pcsx2;
	const bool go_on = g_lost && !g_refused;
	std::fprintf(stderr, "[gs] PCSX2's check failed: %s:%d: %s: %s%s\n", file, line, func, msg, go_on ? " (the graphics device is lost: going on until the classic renderer draws)" : "");
	std::fflush(stderr);
	return go_on;
}

void ps2_gs_copy_cut(const char* what, int left, int top, int right, int bottom, int width, int height, std::uint32_t to_x, std::uint32_t to_y, int to_width, int to_height)
{
	static int told = 0;
	if (told >= 8)
		return;
	told++;
	std::fprintf(stderr, "[gs] D3D12: a %s of %d,%d to %d,%d from %dx%d to %d,%d in %dx%d reaches past an edge, cut to fit%s\n", what, left, top, right, bottom, width, height,
		static_cast<int>(to_x), static_cast<int>(to_y), to_width, to_height, told == 8 ? " (not told again)" : "");
}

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

// How finished pictures reach the screen, the same choice as the classic renderer's (gpu.cpp): Mailbox, the newest picture at each refresh of the
// screen, so none is swapped halfway down the screen (tearing) and the game never waits for the screen. With the speed limit off (PS2_NO_LIMIT, a
// measuring run) pictures go out at once. PS2_PRESENT_MODE=fifo, mailbox or immediate asks for one of them.
static GSVSyncMode present_mode()
{
	const char* no_limit = std::getenv("PS2_NO_LIMIT");
	GSVSyncMode mode = no_limit && *no_limit && std::strcmp(no_limit, "0") ? GSVSyncMode::Disabled : GSVSyncMode::Mailbox;
	if (const char* asked = std::getenv("PS2_PRESENT_MODE"); asked && *asked)
	{
		std::string want = asked;
		for (char& c : want)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (want == "fifo")
			mode = GSVSyncMode::FIFO;
		else if (want == "mailbox")
			mode = GSVSyncMode::Mailbox;
		else if (want == "immediate")
			mode = GSVSyncMode::Disabled;
		else
			std::fprintf(stderr, "[gs] PS2_PRESENT_MODE=%s is not fifo, mailbox or immediate: ignored\n", asked);
	}
	return mode;
}

static bool open_renderer(GSRendererType type, std::uint8_t* registers)
{
	const GSVSyncMode wanted = present_mode();
	if (!GSopen(EmuConfig.GS, type, registers, wanted, false))
		return false;
	// A Vulkan driver without Mailbox: PCSX2 takes FIFO, and then the game waits for a screen that is slower than it. The classic renderer takes
	// Immediate there (FIFO only when there is nothing else), and so does this one.
	if (wanted == GSVSyncMode::Mailbox && g_gs_device->GetVSyncMode() == GSVSyncMode::FIFO)
		GSSetVSyncMode(GSVSyncMode::Disabled, false);
	constexpr const char* names[] = {"Immediate", "Fifo", "Mailbox"};
	std::fprintf(stderr, "[gs] presenting with %s\n", names[static_cast<int>(g_gs_device->GetVSyncMode())]);
	return true;
}

extern "C" bool ps2_pcsx2_gs_open(const char* renderer, std::uint8_t* registers)
{
	g_registers = registers;
	g_why_not_open = "";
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
		g_why_not_open = "The new renderer needs Windows 10 version 1803 or newer.";
		std::fprintf(stderr, "[gs] PCSX2's renderer needs Windows 10 version 1803 or newer\n");
		return false;
	}
#endif
	const bool automatic = type == GSRendererType::Auto;
	if (automatic)
		type = GSUtil::GetPreferredRenderer();
	// PS2_TEST_AUTO_API=d3d12, for tests only: the automatic choice of an NVIDIA or AMD card, on any chip
	if (const char* chosen = std::getenv("PS2_TEST_AUTO_API"); automatic && chosen && !std::strcmp(chosen, "d3d12"))
		type = GSRendererType::DX12;
#if !defined(_WIN32) && !defined(__APPLE__)
	if (type == GSRendererType::VK && !ps2_shaderc_library())
	{
		std::fprintf(stderr, "[gs] PCSX2's renderer needs the shaderc library, which is not on this system: install the package shaderc (Debian and Ubuntu: libshaderc1, "
							 "Fedora: libshaderc)\n");
		g_why_not_open = "The new renderer needs the package shaderc (Debian and Ubuntu: libshaderc1, Fedora: libshaderc).";
		return false;
	}
	// PS2_GS_FETCH=0: shaders read the picture they draw on behind barriers, not with the driver's framebuffer fetch. NVIDIA's and AMD's drivers do
	// not offer that; Mesa's software driver does, and draws God of War wrong with it
	if (const char* fetch = std::getenv("PS2_GS_FETCH"); fetch && !std::strcmp(fetch, "0"))
		EmuConfig.GS.DisableFramebufferFetch = true;
#endif
	EmuConfig.GS.Renderer = type;
	if (open_renderer(type, registers))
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
		return open_renderer(GSRendererType::DX11, registers);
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

	std::optional<WindowInfo> AcquireRenderWindow(bool)
	{
		if (test_loss().way == "gone" && test_loss().done && g_lost)
			return std::nullopt;
		return g_window;
	}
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
