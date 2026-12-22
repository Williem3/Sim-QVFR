// Two D3D11 devices that share textures: see shared_devices.h.
//
// Ported from AMS2 QVFR (src/proxy/framegen_share.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "layer/framegen_paced/shared_devices.h"

#include <dxgi1_2.h>

#include <cwchar>

namespace simqvfr::layer::framegen_paced {

using Microsoft::WRL::ComPtr;

namespace {

uint32_t texel_bytes(DXGI_FORMAT format) {
    switch (typeless_of(format)) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return 8;
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM:
            return 2;
        default:
            return 4;
    }
}

// The same texture on the other device. Cards differ in which of the two kinds of handle they share a format by.
bool share(ID3D11Device* from, ID3D11Device* to, D3D11_TEXTURE2D_DESC d, ComPtr<ID3D11Texture2D>& a,
           ComPtr<ID3D11Texture2D>& b) {
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    if (SUCCEEDED(from->CreateTexture2D(&d, nullptr, &a))) {
        ComPtr<IDXGIResource> r;
        HANDLE h = nullptr;
        if (SUCCEEDED(a.As(&r)) && SUCCEEDED(r->GetSharedHandle(&h)) && h &&
            SUCCEEDED(to->OpenSharedResource(h, IID_PPV_ARGS(&b))))
            return true;
    }
    a.Reset();
    b.Reset();
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    if (FAILED(from->CreateTexture2D(&d, nullptr, &a))) return false;
    ComPtr<IDXGIResource1> r;
    ComPtr<ID3D11Device1> to1;
    HANDLE h = nullptr;
    bool ok =
        SUCCEEDED(a.As(&r)) && SUCCEEDED(to->QueryInterface(IID_PPV_ARGS(&to1))) &&
        SUCCEEDED(r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h));
    ok = ok && SUCCEEDED(to1->OpenSharedResource1(h, IID_PPV_ARGS(&b)));
    if (h) CloseHandle(h);
    if (!ok) {
        a.Reset();
        b.Reset();
    }
    return ok;
}

// Windows' own D3D11CreateDevice: a d3d11.dll in the game's folder (ReShade) has no business with this device.
PFN_D3D11_CREATE_DEVICE system_create_device() {
    wchar_t path[MAX_PATH + 16];
    const UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n >= MAX_PATH) return nullptr;
    wcscat_s(path, L"\\d3d11.dll");
    const HMODULE dll = LoadLibraryW(path);  // kept loaded
    return dll ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(dll, "D3D11CreateDevice")) : nullptr;
}

}  // namespace

DXGI_FORMAT typeless_of(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8X8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        default:
            return format;
    }
}

bool Devices::open(ID3D11Device* game, const char*& why) {
    close();
    auto fail = [&](const char* text) {
        why = text;
        close();
        return false;
    };
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    if (!game || FAILED(game->QueryInterface(IID_PPV_ARGS(&game_)))) return fail("Windows has no Direct3D 11.4");
    if (FAILED(game->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)))
        return fail("no graphics adapter");
    // A WARP device (the tests) does not come from its adapter.
    DXGI_ADAPTER_DESC desc{};
    adapter->GetDesc(&desc);
    const bool warp = desc.VendorId == 0x1414 && desc.DeviceId == 0x8c;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const PFN_D3D11_CREATE_DEVICE create = system_create_device();
    if (!create ||
        FAILED(create(warp ? nullptr : adapter.Get(), warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                      D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION, &ours_, nullptr, &oursContext_)))
        return fail("no second Direct3D 11 device");
    // The runtime may use the context on the game's thread while a swapchain is made.
    ComPtr<ID3D11Multithread> threads;
    if (SUCCEEDED(oursContext_.As(&threads))) threads->SetMultithreadProtected(TRUE);
    // A frame due in milliseconds goes before the game's, which has a refresh or two.
    ComPtr<IDXGIDevice> oursDxgi;
    if (SUCCEEDED(ours_.As(&oursDxgi))) oursDxgi->SetGPUThreadPriority(7);

    ComPtr<ID3D11DeviceContext> immediate;
    game->GetImmediateContext(&immediate);
    ComPtr<ID3D11Device5> ours5;
    HANDLE h = nullptr;
    if (FAILED(immediate.As(&gameContext_)) || FAILED(oursContext_.As(&oursContext4_)) || FAILED(ours_.As(&ours5)) ||
        FAILED(game_->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&gameFence_))) ||
        FAILED(ours5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&oursFence_))) ||
        FAILED(oursFence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h)))
        return fail("the graphics driver has no shared fences");
    const HRESULT hr = game_->OpenSharedFence(h, IID_PPV_ARGS(&oursFenceInGame_));
    CloseHandle(h);
    if (FAILED(hr)) return fail("the graphics driver has no shared fences");
    Texture probe;
    if (!make(64, 64, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true, probe) ||
        !make(64, 64, 2, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true, probe) ||
        !make(64, 64, 1, DXGI_FORMAT_R16G16_FLOAT, false, probe))
        return fail("the graphics driver does not share textures");
    return true;
}

void Devices::close() {
    if (oursContext_) {
        oursContext_->ClearState();
        oursContext_->Flush();
    }
    gameFence_.Reset();
    oursFence_.Reset();
    oursFenceInGame_.Reset();
    oursContext4_.Reset();
    oursContext_.Reset();
    ours_.Reset();
    gameContext_.Reset();
    game_.Reset();
    gameValue_ = oursValue_ = 0;
}

bool Devices::make(uint32_t w, uint32_t h, uint32_t slices, DXGI_FORMAT format, bool typeless, Texture& out,
                   bool writes) {
    out = Texture{};
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = slices;
    d.Format = typeless ? typeless_of(format) : format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | (writes ? D3D11_BIND_UNORDERED_ACCESS : 0);
    if (!share(game_.Get(), ours_.Get(), d, out.game, out.ours)) {
        if (d.Format == format) return false;
        d.Format = format;
        if (!share(game_.Get(), ours_.Get(), d, out.game, out.ours)) return false;
    }
    if (!typeless && FAILED(ours_->CreateShaderResourceView(out.ours.Get(), nullptr, &out.srv))) {
        out = Texture{};
        return false;
    }
    out.w = w;
    out.h = h;
    out.slices = slices;
    out.format = format;
    out.bytes = (uint64_t)w * h * slices * texel_bytes(format);
    return true;
}

uint64_t Devices::game_signal() {
    gameContext_->Signal(gameFence_.Get(), ++gameValue_);
    gameContext_->Flush();
    return gameValue_;
}

void Devices::game_waits(uint64_t ours) {
    if (ours && oursFenceInGame_->GetCompletedValue() < ours) gameContext_->Wait(oursFenceInGame_.Get(), ours);
}

uint64_t Devices::game_done() const {
    return gameFence_->GetCompletedValue();
}

bool Devices::game_event(uint64_t value, HANDLE event) {
    return SUCCEEDED(gameFence_->SetEventOnCompletion(value, event));
}

uint64_t Devices::ours_signal() {
    oursContext4_->Signal(oursFence_.Get(), ++oursValue_);
    oursContext_->Flush();
    return oursValue_;
}

}  // namespace simqvfr::layer::framegen_paced
