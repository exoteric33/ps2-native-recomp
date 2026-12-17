// Part of ps2-native-recomp, GPL-3.0-or-later. See present_capture.hpp. In ps2run only with -DPS2_PRESENT_CAPTURE=ON (tests of our own):
//     PS2_CAPTURE_DIR=<folder> [PS2_CAPTURE_MS=200]   a picture of the window every so many milliseconds, if it is shown anew, as .ppm
#include "present_capture.hpp"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace capture {

std::function<void(const Fetch &)> on_present;

namespace {

template <typename T>
struct Ref {
    T *p = nullptr;
    ~Ref() {
        if (p) p->Release();
    }
    T *operator->() const { return p; }
    void **out() { return reinterpret_cast<void **>(&p); }
};

using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
using ExecuteFn = void(STDMETHODCALLTYPE *)(ID3D12CommandQueue *, UINT, ID3D12CommandList *const *);
PresentFn g_present = nullptr;
Present1Fn g_present1 = nullptr;
ExecuteFn g_execute = nullptr;
ID3D12CommandQueue *g_queue = nullptr;  // the one that drew last: the copy goes behind its work
bool g_inside = false;                  // Present may call Present1

bool take(Picture &to, const void *bits, std::size_t pitch, std::uint32_t w, std::uint32_t h, DXGI_FORMAT format) {
    const bool bgr = format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (!bgr && format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
        std::fprintf(stderr, "[capture] format %d is not known here\n", static_cast<int>(format));
        return false;
    }
    to.width = w;
    to.height = h;
    to.rgba.resize(static_cast<std::size_t>(w) * h);
    for (std::uint32_t y = 0; y < h; ++y) {
        const auto *row = reinterpret_cast<const std::uint32_t *>(static_cast<const std::uint8_t *>(bits) + y * pitch);
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t c = row[x];
            to.rgba[static_cast<std::size_t>(y) * w + x] = 0xFF000000u | (bgr ? (c & 0xFF00u) | (c >> 16 & 0xFFu) | (c & 0xFFu) << 16 : c & 0xFFFFFFu);
        }
    }
    return true;
}

bool fetch11(IDXGISwapChain *chain, ID3D11Device *device, Picture &to) {
    Ref<ID3D11Texture2D> buffer, copy;
    Ref<ID3D11DeviceContext> context;
    if (FAILED(chain->GetBuffer(0, __uuidof(ID3D11Texture2D), buffer.out()))) return false;
    D3D11_TEXTURE2D_DESC desc;
    buffer->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &copy.p))) return false;
    device->GetImmediateContext(&context.p);
    context->CopyResource(copy.p, buffer.p);
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(context->Map(copy.p, 0, D3D11_MAP_READ, 0, &map))) return false;
    const bool ok = take(to, map.pData, map.RowPitch, desc.Width, desc.Height, desc.Format);
    context->Unmap(copy.p, 0);
    return ok;
}

bool fetch12(IDXGISwapChain *chain, ID3D12Device *device, Picture &to) {
    Ref<IDXGISwapChain3> chain3;
    Ref<ID3D12Resource> buffer, copy;
    Ref<ID3D12CommandAllocator> allocator;
    Ref<ID3D12GraphicsCommandList> list;
    Ref<ID3D12Fence> fence;
    if (!g_queue || FAILED(chain->QueryInterface(__uuidof(IDXGISwapChain3), chain3.out()))) return false;
    if (FAILED(chain->GetBuffer(chain3->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), buffer.out()))) return false;
    const D3D12_RESOURCE_DESC desc = buffer->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT place{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &place, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC flat{};
    flat.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    flat.Width = bytes;
    flat.Height = flat.DepthOrArraySize = flat.MipLevels = 1;
    flat.SampleDesc.Count = 1;
    flat.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &flat, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), copy.out())) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), allocator.out())) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.p, nullptr, __uuidof(ID3D12GraphicsCommandList), list.out())) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), fence.out())))
        return false;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {buffer.p, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from{}, into{};
    from.pResource = buffer.p;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    into.pResource = copy.p;
    into.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    into.PlacedFootprint = place;
    list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    list->Close();
    ID3D12CommandList *const lists[] = {list.p};
    g_execute(g_queue, 1, lists);
    g_queue->Signal(fence.p, 1);
    if (FAILED(fence->SetEventOnCompletion(1, nullptr))) return false;  // no event: returns when it is reached
    void *bits = nullptr;
    if (FAILED(copy->Map(0, nullptr, &bits))) return false;
    const bool ok = take(to, bits, place.Footprint.RowPitch, static_cast<std::uint32_t>(desc.Width), desc.Height, desc.Format);
    copy->Unmap(0, nullptr);
    return ok;
}

void tell(IDXGISwapChain *chain) {
    if (!on_present) return;
    on_present([chain](Picture &to) {
        Ref<ID3D11Device> d11;
        if (SUCCEEDED(chain->GetDevice(__uuidof(ID3D11Device), d11.out()))) return fetch11(chain, d11.p, to);
        Ref<ID3D12Device> d12;
        return SUCCEEDED(chain->GetDevice(__uuidof(ID3D12Device), d12.out())) && fetch12(chain, d12.p, to);
    });
}

HRESULT STDMETHODCALLTYPE present(IDXGISwapChain *chain, UINT interval, UINT flags) {
    if (!g_inside && !(flags & DXGI_PRESENT_TEST)) tell(chain);
    g_inside = true;
    const HRESULT result = g_present(chain, interval, flags);
    g_inside = false;
    return result;
}

HRESULT STDMETHODCALLTYPE present1(IDXGISwapChain1 *chain, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS *more) {
    if (!g_inside && !(flags & DXGI_PRESENT_TEST)) tell(chain);
    g_inside = true;
    const HRESULT result = g_present1(chain, interval, flags, more);
    g_inside = false;
    return result;
}

void STDMETHODCALLTYPE execute(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists) {
    if (queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) g_queue = queue;
    g_execute(queue, count, lists);
}

template <typename F>
void replace(void *object, int entry, F with, F &old) {
    void **table = *static_cast<void ***>(object);
    if (table[entry] == reinterpret_cast<void *>(with)) return;
    DWORD protection = 0;
    if (!VirtualProtect(table + entry, sizeof(void *), PAGE_READWRITE, &protection)) return;
    old = reinterpret_cast<F>(table[entry]);
    table[entry] = reinterpret_cast<void *>(with);
    VirtualProtect(table + entry, sizeof(void *), protection, &protection);
}

template <typename F>
F library_function(const wchar_t *library, const char *name) {
    const HMODULE module = LoadLibraryW(library);
    return module ? reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(module, name))) : nullptr;
}

}  // namespace

// All objects of a class share one table of functions, so a throwaway swap chain and queue show where the entries are.
bool install_dxgi() {
    const auto create11 = library_function<HRESULT(WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
                                                             D3D_FEATURE_LEVEL *, ID3D11DeviceContext **)>(L"d3d11.dll", "D3D11CreateDevice");
    const auto create12 = library_function<HRESULT(WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **)>(L"d3d12.dll", "D3D12CreateDevice");
    const auto create_factory = library_function<HRESULT(WINAPI *)(REFIID, void **)>(L"dxgi.dll", "CreateDXGIFactory1");
    Ref<IDXGIFactory2> factory;
    Ref<ID3D11Device> d11;
    Ref<IDXGISwapChain1> chain;
    if (!create11 || !create_factory || FAILED(create_factory(__uuidof(IDXGIFactory2), factory.out())) ||
        FAILED(create11(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11.p, nullptr, nullptr)))
        return false;
    const HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = desc.Height = 16;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const bool ok = SUCCEEDED(factory->CreateSwapChainForHwnd(d11.p, window, &desc, nullptr, nullptr, &chain.p));
    if (ok) {
        replace<PresentFn>(chain.p, 8, present, g_present);
        replace<Present1Fn>(chain.p, 22, present1, g_present1);
    }
    DestroyWindow(window);
    Ref<ID3D12Device> d12;
    Ref<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC direct{};
    if (create12 && SUCCEEDED(create12(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), d12.out())) &&
        SUCCEEDED(d12->CreateCommandQueue(&direct, __uuidof(ID3D12CommandQueue), queue.out())))
        replace<ExecuteFn>(queue.p, 10, execute, g_execute);
    return ok;
}

#ifdef PS2_PRESENT_CAPTURE
namespace {
const bool g_started = [] {
    const char *folder = std::getenv("PS2_CAPTURE_DIR");
    if (!folder || !*folder) return false;
    const char *every = std::getenv("PS2_CAPTURE_MS");
    on_present = [folder = std::string(folder), wait = static_cast<ULONGLONG>(every ? std::atoi(every) : 200)](const Fetch &fetch) {
        static const ULONGLONG start = GetTickCount64();
        static ULONGLONG next = 0;
        static int number = 0;
        const ULONGLONG now = GetTickCount64() - start;
        if (now < next) return;
        next = now + wait;
        Picture p;
        if (!fetch(p)) return;
        const std::string name = folder + "/" + std::to_string(1000 + number++) + "_" + std::to_string(now) + "ms.ppm";
        std::FILE *f = std::fopen(name.c_str(), "wb");
        if (!f) return;
        std::fprintf(f, "P6\n%u %u\n255\n", p.width, p.height);
        std::vector<std::uint8_t> rgb;
        rgb.reserve(p.rgba.size() * 3);
        for (const std::uint32_t c : p.rgba)
            for (int shift = 0; shift < 24; shift += 8) rgb.push_back(static_cast<std::uint8_t>(c >> shift));
        std::fwrite(rgb.data(), 1, rgb.size(), f);
        std::fclose(f);
        std::fprintf(stderr, "[capture] %s\n", name.c_str());
    };
    const bool ok = install_dxgi();
    std::fprintf(stderr, "[capture] the window's pictures go to %s%s\n", folder, ok ? "" : ": not possible here");
    return ok;
}();
}  // namespace
#endif

}  // namespace capture
