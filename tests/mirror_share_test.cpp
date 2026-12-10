// The clean mirror's D3D12 -> D3D11 sharing (layer/mirror.cpp): the game's D3D12 device makes the shared slots
// (CreateCommittedResource, D3D12_HEAP_FLAG_SHARED, ALLOW_RENDER_TARGET, CreateSharedHandle), the mirror's own D3D11
// device opens them (OpenSharedResource1) and reads them through a typed view. ACE's first headset run (sqvfr-mirror7,
// 2026-12-09) got E_INVALIDARG opening a TYPELESS slot (format 27, shown as 29) on an RTX 5070 Ti. This prints, per
// adapter (the hardware ones, then WARP) and per format (typed and typeless families), whether the slot opens and
// whether its typed view can be made, so the format the game side tries first is known, not guessed. It checks that a
// typed slot opens wherever D3D12 and D3D11 run on one adapter (the mirror's first try on D3D12 since this fix); the
// typeless results are printed, not required (the mirror falls back to them only if the typed one is refused).
#include <cstdio>
#include <utility>
#include <string>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

struct Pair {
    DXGI_FORMAT made, view;
    const char* name;
};

const Pair kPairs[] = {
    {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_UNORM_SRGB (29) typed"},
    {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_TYPELESS (27) shown as 29"},
    {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM (28) typed"},
    {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, "B8G8R8A8_UNORM_SRGB (91) typed"},
    {DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, "B8G8R8A8_TYPELESS (90) shown as 91"},
    {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT (10) typed"},
    {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_TYPELESS (9) shown as 10"},
};

// One slot as the mirror's game side makes it on D3D12, opened as the mirror thread opens it on D3D11. Returns the
// failing call's name, or nullptr when both the open and the typed view work.
const char* try_pair(ID3D12Device* d12, ID3D11Device1* d11, const Pair& p, HRESULT& hr) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 3880;  // the run's crop
    d.Height = 2182;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = p.made;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> r;
    hr = d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      IID_PPV_ARGS(&r));
    if (FAILED(hr))
        return "CreateCommittedResource";
    HANDLE handle = nullptr;
    hr = d12->CreateSharedHandle(r.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(hr))
        return "CreateSharedHandle";
    ComPtr<ID3D11Texture2D> t;
    hr = d11->OpenSharedResource1(handle, IID_PPV_ARGS(&t));
    const char* failed = nullptr;
    if (FAILED(hr)) {
        failed = "OpenSharedResource1";
    } else {
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = p.view;
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> srv;
        hr = d11->CreateShaderResourceView(t.Get(), &v, &srv);
        if (FAILED(hr))
            failed = "CreateShaderResourceView";
    }
    CloseHandle(handle);
    return failed;
}

// The game side's copy on D3D12: the game's image (its resource TYPELESS, as ACE's 27) into a TYPED slot (29), with the
// base copy's barriers. Legal for D3D12 when both are in one typeless group; with the debug layer on, its messages
// would say otherwise. True: ran to the end with no debug error (and the device not removed).
bool copy_typeless_to_typed(ID3D12Device* d12, int& debugErrors) {
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 512;
    d.Height = 256;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    ComPtr<ID3D12Resource> src, dst;
    if (FAILED(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                            IID_PPV_ARGS(&src))))
        return false;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (FAILED(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_PPV_ARGS(&dst))))
        return false;
    D3D12_RESOURCE_BARRIER to[2]{};
    to[0].Type = to[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to[0].Transition = {src.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
    to[1].Transition = {dst.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(2, to);
    D3D12_TEXTURE_COPY_LOCATION a{dst.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, b{src.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    const D3D12_BOX box{10, 20, 0, 10 + 255, 20 + 127, 1};  // an odd-sized region at an offset
    list->CopyTextureRegion(&a, 0, 0, 0, &b, &box);
    std::swap(to[0].Transition.StateBefore, to[0].Transition.StateAfter);
    std::swap(to[1].Transition.StateBefore, to[1].Transition.StateAfter);
    list->ResourceBarrier(2, to);
    if (FAILED(list->Close()))
        return false;
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence.Get(), 1);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, done);
    WaitForSingleObject(done, 10000);
    CloseHandle(done);
    ComPtr<ID3D12InfoQueue> info;
    if (SUCCEEDED(d12->QueryInterface(IID_PPV_ARGS(&info)))) {
        for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
            SIZE_T size = 0;
            info->GetMessage(i, nullptr, &size);
            std::vector<char> bytes(size);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (SUCCEEDED(info->GetMessage(i, m, &size)) &&
                (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)) {
                ++debugErrors;
                std::printf("       debug layer: %s\n", m->pDescription);
            }
        }
    } else {
        debugErrors = -1;  // no debug layer (Graphics Tools not installed): ran, not validated
    }
    return fence->GetCompletedValue() == 1 && SUCCEEDED(d12->GetDeviceRemovedReason());
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // the D3D12 debug layer, when Windows' Graphics Tools are there: validates the typeless -> typed copy below
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
            debug->EnableDebugLayer();
    }
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        check(false, "a DXGI factory");
        return test_result();
    }
    std::vector<ComPtr<IDXGIAdapter1>> adapters;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND)
            break;
        DXGI_ADAPTER_DESC1 desc{};
        a->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            adapters.push_back(a);
    }
    ComPtr<IDXGIAdapter1> warp;
    if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))))
        adapters.push_back(warp);
    int tested = 0;
    for (const auto& a : adapters) {
        DXGI_ADAPTER_DESC1 desc{};
        a->GetDesc1(&desc);
        ComPtr<ID3D12Device> d12;
        ComPtr<ID3D11Device> base;
        if (FAILED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12))) ||
            FAILED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, &base, nullptr, nullptr))) {
            std::printf("     %ls: no D3D12 and D3D11 device pair, skipped\n", desc.Description);
            continue;
        }
        ComPtr<ID3D11Device1> d11;
        if (FAILED(base.As(&d11)))
            continue;
        ++tested;
        std::printf("     %ls:\n", desc.Description);
        bool typedOpen = true;
        for (const Pair& p : kPairs) {
            HRESULT hr = S_OK;
            const char* failed = try_pair(d12.Get(), d11.Get(), p, hr);
            std::printf("       %-40s %s%s (0x%08lx)\n", p.name, failed ? "FAILS at " : "opens, view made",
                        failed ? failed : "", static_cast<unsigned long>(hr));
            if (p.made == p.view)
                typedOpen &= failed == nullptr;
        }
        int debugErrors = 0;
        const bool copied = copy_typeless_to_typed(d12.Get(), debugErrors);
        std::printf("       copy TYPELESS (27) image -> TYPED (29) slot on D3D12: %s, debug layer %s\n",
                    copied ? "ran" : "FAILED", debugErrors < 0 ? "not installed (not validated)"
                                                : debugErrors ? "reported errors" : "on, no errors");
        check(copied && debugErrors <= 0, "D3D12 copy from a typeless image into a typed slot of its group");
        const std::string what = "D3D12 typed shared slots open on D3D11 (" +
                                 std::string(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ? "WARP" : "hardware") + ")";
        check(typedOpen, what.c_str());
    }
    check(tested > 0, "at least one adapter with D3D12 and D3D11");
    return test_result();
}
