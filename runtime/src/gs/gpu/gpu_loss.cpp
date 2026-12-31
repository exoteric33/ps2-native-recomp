#include "gpu_loss.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#endif

#if !defined(__EMSCRIPTEN__) && !defined(__APPLE__)
#include <setjmp.h>
#include <unwind.h>
#define PS2_WGPU_CATCH 1
#endif

namespace ps2::gs::gpu::loss {

static Device g_device;

#ifdef PS2_WGPU_CATCH
// wgpu-native answers an error it did not expect with a Rust panic, and its functions let none out: Rust ends the program (C0000409). The panic
// is raised through _Unwind_RaiseException, which the linker hands to us first (--wrap, CMakeLists.txt). wgpu-native raises it after wgpu's own
// function has returned with the error, so none of wgpu's locks is held; what the call itself held is leaked, and nothing calls that device again.
// (Windows' longjmp unwinds the frames it leaves, which Rust would stop, unless setjmp was given no frame.)
#ifdef _WIN32
#define PS2_SET(place) _setjmp(place, nullptr)
#define PS2_JUMP(place) longjmp(place, 1)
#else
#define PS2_SET(place) _setjmp(place)
#define PS2_JUMP(place) _longjmp(place, 1)
#endif
struct Catch {
    jmp_buf place;
    bool on = false;
};
static thread_local Catch g_catch;

__attribute__((noinline)) bool protect(void (*fn)(void *), void *arg) {
    Catch &c = g_catch;
    if (c.on) {  // inside another one already, which will catch it
        fn(arg);
        return true;
    }
    c.on = true;
    if (PS2_SET(c.place)) {
        g_catch.on = false;
        return false;
    }
    fn(arg);
    g_catch.on = false;
    return true;
}

__attribute__((noinline)) static void leave_panic(const _Unwind_Exception *e) {
    if (!g_catch.on || std::memcmp(&e->exception_class, "MOZ\0RUST", 8) != 0) return;
    PS2_JUMP(g_catch.place);
}
#else
bool protect(void (*fn)(void *), void *arg) {
    fn(arg);
    return true;
}
#endif

#ifdef _WIN32
static ID3D12Device *g_d3d12 = nullptr;  // wgpu's own, never given back

// Windows keeps one Direct3D 12 device for a graphics chip in a program, so asking for it again gives wgpu's own. Once it is removed Windows hands it
// out no more, so this is done at the start.
static ID3D12Device *same_device() {
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll"), d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!dxgi || !d3d12) return nullptr;
    using CreateFactory = HRESULT(WINAPI *)(REFIID, void **);
    const auto create_factory = reinterpret_cast<CreateFactory>(reinterpret_cast<void *>(GetProcAddress(dxgi, "CreateDXGIFactory1")));
    const auto create_device = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void *>(GetProcAddress(d3d12, "D3D12CreateDevice")));
    IDXGIFactory1 *factory = nullptr;
    if (!create_factory || !create_device || FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory)))) return nullptr;
    ID3D12Device *device = nullptr;
    IDXGIAdapter1 *adapter = nullptr;
    for (UINT i = 0; !device && factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == g_device.vendor && desc.DeviceId == g_device.id &&
            FAILED(create_device(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void **>(&device))))
            device = nullptr;
        adapter->Release();
    }
    factory->Release();
    return device;
}

static const char *reason_name(HRESULT hr) {
    switch (hr) {
    case S_OK: return "no reason: for Windows the device is fine";
    case DXGI_ERROR_DEVICE_HUNG: return "DEVICE_HUNG: the graphics chip took too long or got a wrong command";
    case DXGI_ERROR_DEVICE_REMOVED: return "DEVICE_REMOVED: the graphics chip was taken away or its driver updated";
    case DXGI_ERROR_DEVICE_RESET: return "DEVICE_RESET: a wrong command";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DRIVER_INTERNAL_ERROR: the driver's own fault";
    case DXGI_ERROR_INVALID_CALL: return "INVALID_CALL";
    case E_OUTOFMEMORY: return "out of memory";
    default: return "another reason";
    }
}
#endif

void watch(const Device &device) {
    g_device = device;
#ifdef _WIN32
    if (device.d3d12) g_d3d12 = same_device();
#endif
}

bool check() {
    if (dead()) return true;
#ifdef _WIN32
    if (g_d3d12 && g_d3d12->GetDeviceRemovedReason() != S_OK) {
        constexpr char text[] = "it was removed";
        lost("noticed by asking Windows", text, sizeof text - 1);
        return true;
    }
#endif
    return false;
}

bool remove_device() {
#ifdef _WIN32
    ID3D12Device5 *device = nullptr;
    if (!g_d3d12 || FAILED(g_d3d12->QueryInterface(__uuidof(ID3D12Device5), reinterpret_cast<void **>(&device)))) return false;
    device->RemoveDevice();
    device->Release();
    return true;
#else
    return false;
#endif
}

void lost(const char *where, const char *message, std::size_t length) {
    if (g_dead.exchange(true)) return;
    std::fprintf(stderr, "[gpu] the graphics device is lost (%s): %.*s\n", where, static_cast<int>(length), message);
#ifdef _WIN32
    if (g_d3d12) {
        const HRESULT reason = g_d3d12->GetDeviceRemovedReason();
        std::fprintf(stderr, "[gpu] Windows' reason: %08lX, %s\n", static_cast<unsigned long>(reason), reason_name(reason));
    }
#endif
    char work[768] = "";
    describe(work, sizeof work);
    std::fprintf(stderr, "[gpu] lost on %s, %s\n", g_device.api, work);
    std::fflush(stderr);
}

bool on_d3d12() { return g_device.d3d12; }

namespace {
struct Test {
    std::uint64_t from = 0;
    bool on = false, removed = false;
    At place = At::frame;
};
const Test &test() {
    static const Test t = [] {
        Test t;
        const char *spec = std::getenv("PS2_GPU_LOSE");
        const char *colon = spec ? std::strchr(spec, ':') : nullptr;
        if (!colon) return t;
        t.from = std::strtoull(spec, nullptr, 10);
        std::string way = colon + 1, place = "frame";
        if (const std::size_t at = way.find(':'); at != std::string::npos) place = way.substr(at + 1), way.resize(at);
        t.removed = way == "removed";
        t.on = t.removed || way == "destroy";
        static const char *const names[] = {"frame", "again", "held", "show", "read", "save", "close"};
        bool known = false;
        for (int i = 0; i < 7; ++i)
            if (place == names[i]) t.place = static_cast<At>(i), known = true;
        if (!t.on || !known) std::fprintf(stderr, "[gpu] PS2_GPU_LOSE=%s is not <n>:<destroy|removed>[:<place>]: ignored\n", spec);
        t.on = t.on && known;
        return t;
    }();
    return t;
}
}

bool test_removes() { return test().removed; }

bool test_due(At place) {
    const Test &t = test();
    static std::atomic<std::uint64_t> blanks{0};
    if (place == At::frame) ++blanks;
    if (!t.on || t.place != place || blanks < t.from) return false;
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return false;
    std::fprintf(stderr, "[gpu] test: the device is lost on purpose (%s)\n", std::getenv("PS2_GPU_LOSE"));
    return true;
}

}

#ifdef PS2_WGPU_CATCH
extern "C" _Unwind_Reason_Code __real__Unwind_RaiseException(_Unwind_Exception *e);
extern "C" _Unwind_Reason_Code __wrap__Unwind_RaiseException(_Unwind_Exception *e);
extern "C" _Unwind_Reason_Code __wrap__Unwind_RaiseException(_Unwind_Exception *e) {
    ps2::gs::gpu::loss::leave_panic(e);
#if defined(__clang__) && defined(__x86_64__)
    [[clang::musttail]]
#endif
    return __real__Unwind_RaiseException(e);
}
#endif
