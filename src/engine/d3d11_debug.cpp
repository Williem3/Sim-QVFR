#include "engine/d3d11_debug.h"

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <d3d11sdklayers.h>
#include <wrl/client.h>
#include <MinHook.h>

#include "engine/code_patch.h"
#include "log.h"

namespace simqvfr::d3d11_debug {
namespace {

using Microsoft::WRL::ComPtr;

using CreateDevice = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                      ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using CreateDeviceAndSwapChain = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*,
                                                  UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**,
                                                  ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
CreateDevice originalCreate = nullptr;
CreateDeviceAndSwapChain originalCreateChain = nullptr;
void* targets[2] = {};
std::string tagText = "d3d11 debug";
std::mutex mutex;
ComPtr<ID3D11Device> debugDevice;
ComPtr<ID3D11InfoQueue> queue;
std::unordered_map<int, unsigned> seen;  // message id -> times written
unsigned lines = 0;
std::atomic<bool> done{false};

void took(HRESULT hr, ID3D11Device* device, UINT flags, const char* how) {
    if (FAILED(hr) || !device)
        return;
    std::lock_guard guard(mutex);
    if (debugDevice)
        return;  // the first device only (UE makes one)
    ComPtr<ID3D11InfoQueue> q;
    if ((flags & D3D11_CREATE_DEVICE_DEBUG) && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&q)))) {
        debugDevice = device;
        queue = q;
        queue->SetMessageCountLimit(4096);
        D3D11_MESSAGE_SEVERITY deny[] = {D3D11_MESSAGE_SEVERITY_INFO, D3D11_MESSAGE_SEVERITY_MESSAGE};
        D3D11_INFO_QUEUE_FILTER filter{};
        filter.DenyList.NumSeverities = 2;
        filter.DenyList.pSeverityList = deny;
        queue->AddStorageFilterEntries(&filter);
        logf("%s: the game's device made with Direct3D's debug layer (%s); its errors and warnings go to this log",
             tagText.c_str(), how);
    }
}

UINT with_debug(UINT flags) {
    if (done.load())
        return flags;
    return flags | D3D11_CREATE_DEVICE_DEBUG;
}

HRESULT WINAPI create(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags, const D3D_FEATURE_LEVEL* levels,
                      UINT count, UINT sdk, ID3D11Device** device, D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    const UINT asked = with_debug(flags);
    HRESULT hr = originalCreate(adapter, type, software, asked, levels, count, sdk, device, level, context);
    if (FAILED(hr) && asked != flags) {  // no debug layer installed: as the game asked
        logf("%s: a device with the debug layer failed (0x%08lx): made as the game asked", tagText.c_str(),
             static_cast<unsigned long>(hr));
        hr = originalCreate(adapter, type, software, flags, levels, count, sdk, device, level, context);
        done = true;
        return hr;
    }
    took(hr, device ? *device : nullptr, asked, "D3D11CreateDevice");
    if (SUCCEEDED(hr) && device && *device)
        done = true;
    return hr;
}

HRESULT WINAPI create_chain(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags,
                            const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk, const DXGI_SWAP_CHAIN_DESC* desc,
                            IDXGISwapChain** chain, ID3D11Device** device, D3D_FEATURE_LEVEL* level,
                            ID3D11DeviceContext** context) {
    const UINT asked = with_debug(flags);
    HRESULT hr = originalCreateChain(adapter, type, software, asked, levels, count, sdk, desc, chain, device, level, context);
    if (FAILED(hr) && asked != flags) {
        logf("%s: a device with the debug layer failed (0x%08lx): made as the game asked", tagText.c_str(),
             static_cast<unsigned long>(hr));
        hr = originalCreateChain(adapter, type, software, flags, levels, count, sdk, desc, chain, device, level, context);
        done = true;
        return hr;
    }
    took(hr, device ? *device : nullptr, asked, "D3D11CreateDeviceAndSwapChain");
    if (SUCCEEDED(hr) && device && *device)
        done = true;
    return hr;
}

const char* severity_name(D3D11_MESSAGE_SEVERITY s) {
    switch (s) {
    case D3D11_MESSAGE_SEVERITY_CORRUPTION: return "CORRUPTION";
    case D3D11_MESSAGE_SEVERITY_ERROR: return "ERROR";
    case D3D11_MESSAGE_SEVERITY_WARNING: return "WARNING";
    default: return "info";
    }
}

}  // namespace

bool install(const char* tag) {
    if (tag)
        tagText = tag;
    if (!minhook_ready(tagText.c_str(), "; off"))
        return false;
    const bool a = MH_CreateHookApiEx(L"d3d11.dll", "D3D11CreateDevice", reinterpret_cast<void*>(&create),
                                      reinterpret_cast<void**>(&originalCreate), &targets[0]) == MH_OK &&
                   MH_EnableHook(targets[0]) == MH_OK;
    const bool b = MH_CreateHookApiEx(L"d3d11.dll", "D3D11CreateDeviceAndSwapChain", reinterpret_cast<void*>(&create_chain),
                                      reinterpret_cast<void**>(&originalCreateChain), &targets[1]) == MH_OK &&
                   MH_EnableHook(targets[1]) == MH_OK;
    logf("%s: device creation detoured (%s, %s): the game's next device gets Direct3D's debug layer", tagText.c_str(),
         a ? "D3D11CreateDevice" : "D3D11CreateDevice FAILED", b ? "D3D11CreateDeviceAndSwapChain" : "D3D11CreateDeviceAndSwapChain FAILED");
    return a || b;
}

ID3D11Device* device() {
    std::lock_guard guard(mutex);
    return debugDevice.Get();
}

unsigned drain() {
    std::lock_guard guard(mutex);
    if (!queue)
        return 0;
    unsigned errors = 0;
    const UINT64 n = queue->GetNumStoredMessages();
    std::vector<char> buffer;
    for (UINT64 i = 0; i < n; ++i) {
        SIZE_T size = 0;
        if (FAILED(queue->GetMessage(i, nullptr, &size)) || !size)
            continue;
        buffer.resize(size);
        auto* m = reinterpret_cast<D3D11_MESSAGE*>(buffer.data());
        if (FAILED(queue->GetMessage(i, m, &size)))
            continue;
        errors += m->Severity <= D3D11_MESSAGE_SEVERITY_ERROR ? 1 : 0;
        unsigned& times = seen[static_cast<int>(m->ID)];
        if (times++ >= 3 || lines >= 400)
            continue;
        ++lines;
        logf("%s: %s %d: %.*s", tagText.c_str(), severity_name(m->Severity), static_cast<int>(m->ID),
             static_cast<int>(m->DescriptionByteLength), m->pDescription);
    }
    queue->ClearStoredMessages();
    return errors;
}

}  // namespace simqvfr::d3d11_debug
