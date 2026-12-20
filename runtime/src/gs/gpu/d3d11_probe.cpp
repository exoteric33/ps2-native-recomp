// Whether Direct3D 11 has a real graphics chip on this PC (Windows only). gs.cpp asks it when the classic renderer would get only a software
// adapter: PCSX2's renderer, when it is built in, also draws with Direct3D 11, which older chips have when they have neither Direct3D 12
// nor Vulkan (a GeForce GT 610 with an old driver, an Intel HD 4000).
//
// The libraries are loaded here at run time, so the program links nothing new and starts on PCs without them as before.

#include "gpu.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

namespace ps2::gs::gpu {

namespace {

std::string utf8(const wchar_t *text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}

// Direct3D's software rasterizer (WARP) shows itself as "Microsoft Basic Render Driver": the flag, or Microsoft's vendor and device number.
bool software(const DXGI_ADAPTER_DESC1 &desc) { return (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c); }

template <typename T> void release(T *&p) {
    if (p) p->Release();
    p = nullptr;
}

}  // namespace

// True when a Direct3D 11 device of feature level 10_0 or better opens on the first adapter (the one PCSX2's renderer takes when none is
// named) and that adapter is a real graphics chip; `adapter` names it either way when known.
// PS2_D3D11_PROBE=warp (tests): the device is made on WARP instead, so the answer is "software" on any PC.
bool hardware_d3d11(std::string &adapter) {
    adapter.clear();
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    using CreateFactory = HRESULT(WINAPI *)(REFIID, void **);
    const auto create_factory = dxgi ? reinterpret_cast<CreateFactory>(reinterpret_cast<void *>(GetProcAddress(dxgi, "CreateDXGIFactory1"))) : nullptr;
    const auto create_device = d3d11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(reinterpret_cast<void *>(GetProcAddress(d3d11, "D3D11CreateDevice"))) : nullptr;
    const bool warp = std::getenv("PS2_D3D11_PROBE") && std::string(std::getenv("PS2_D3D11_PROBE")) == "warp";
    bool hardware = false;
    IDXGIFactory1 *factory = nullptr;
    IDXGIAdapter1 *first = nullptr;
    ID3D11Device *device = nullptr;
    IDXGIDevice *dxgi_device = nullptr;
    IDXGIAdapter *used = nullptr;
    IDXGIAdapter1 *used1 = nullptr;
    if (!create_factory || !create_device) {
        std::fprintf(stderr, "[gpu] Direct3D 11 is not on this PC\n");
    } else if (FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || (!warp && FAILED(factory->EnumAdapters1(0, &first)))) {
        std::fprintf(stderr, "[gpu] Direct3D 11: no adapter\n");
    } else {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};  // as PCSX2's renderer asks
        D3D_FEATURE_LEVEL level{};
        IDXGIAdapter *on = warp ? nullptr : first;
        const D3D_DRIVER_TYPE type = warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN;
        HRESULT hr = create_device(on, type, nullptr, 0, levels, 3, D3D11_SDK_VERSION, &device, &level, nullptr);
        if (hr == E_INVALIDARG)  // a Direct3D 11.0 runtime does not know 11_1
            hr = create_device(on, type, nullptr, 0, levels + 1, 2, D3D11_SDK_VERSION, &device, &level, nullptr);
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(hr) || !device) {
            std::fprintf(stderr, "[gpu] Direct3D 11: no device (%08lX)\n", static_cast<unsigned long>(hr));
        } else if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi_device))) && SUCCEEDED(dxgi_device->GetAdapter(&used)) &&
                   SUCCEEDED(used->QueryInterface(__uuidof(IDXGIAdapter1), reinterpret_cast<void **>(&used1))) && SUCCEEDED(used1->GetDesc1(&desc))) {
            adapter = utf8(desc.Description);
            hardware = !software(desc);
            std::fprintf(stderr, "[gpu] Direct3D 11: %s, feature level %u_%u, %s\n", adapter.c_str(), (static_cast<unsigned>(level) >> 12) & 0xFu, (static_cast<unsigned>(level) >> 8) & 0xFu,
                         hardware ? "a real graphics chip" : "a software adapter");
        }
    }
    release(used1);
    release(used);
    release(dxgi_device);
    release(device);
    release(first);
    release(factory);
    // the libraries stay loaded: PCSX2's renderer loads them right after this anyway
    return hardware;
}

}  // namespace ps2::gs::gpu

#else

namespace ps2::gs::gpu {
bool hardware_d3d11(std::string &adapter) {
    adapter.clear();
    return false;
}
}  // namespace ps2::gs::gpu

#endif
