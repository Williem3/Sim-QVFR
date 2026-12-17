// Hardware check of the D3D12 multi-view route's focus DLSS (games/ace/focus_images.cpp, probe/focus_ngx.cpp) outside
// any game, with the D3D12 debug layer and GPU-based validation on: ACE's eye atlas as two-slice "room" textures, each
// focus view copied out of slice 1 into plain textures, DLSS (NGX) per focus view, the result handed back into slice 1;
// two "game" DLSS features beside ours (ACE's eyes), an NGX shutdown and re-start (ACE's settings change), and NGX's
// exports detoured while another thread calls them. Not part of the suite (no _test suffix): the NGX steps need an
// NVIDIA RTX GPU and the NGX SDK (CMake: NGX_SDK_DIR).
//
//   sim_qvfr_tests ngx_focus_check <step> [--warp] [--frames N] [--log file] [--dlss-folder dir] [--no-gbv]
//                                  [--no-ours] [--precreate] [--threads 1|2] [--inflight] [--control]
//                                  [--pattern replay|stage3|strict] [--pending]
//
// Steps (each writes its log line and flushes it before it runs, so a machine that stops leaves the last step on disk):
//   copies        D3D12 only (WARP or GPU): the rooms, the copy-outs and hand-backs, no NGX. --control: one barrier
//                 with a wrong "before" state, which the debug layer must report.
//   ngx-min       NGX started, one DLAA feature made, evaluated once, released, NGX shut down.
//   ngx-ace       ACE's pattern: per frame and eye the game's evaluation, then ours (made on the same list the first
//                 frame unless --precreate; --no-ours: the game's alone), --threads 2 records frames on two threads.
//                 --pattern bisects the multi-view route's suspects against the replay route's pattern (proven on
//                 driver 2101): replay (ours on a list of our own after the game's, plain textures, features made
//                 ahead), stage3 (as built: inside the game's evaluation, slice-1 copy-outs and hand-backs; --pending:
//                 each hand-back in the next frame's list), strict (the design: at the game's output copy into its
//                 room, exact states, the hand-back in the same list, our feature made mid-frame on a list of its own
//                 and used only once that list completed, declined until then). `copies --pattern strict` runs the
//                 strict site's copies without NGX; --control gives either pattern one wrong "before" state. Not
//                 emulated: Streamline around ACE's NGX calls, and the multi-view hooks our calls go through when not
//                 under the core's Own.
//   ngx-shutdown  ngx-ace, then NGX shut down with our features alive (dropped, not released, as focus_ngx does), NGX
//                 started again, every feature made again, more frames. --inflight: shut down with a frame on the GPU.
//   ngx-detour    NGX's D3D12 exports detoured with MinHook (focus_ngx's set) while another thread evaluates.
//   deferred      D3D12 only: two game lists recorded in parallel and submitted in one call, ours recorded from the
//                 queue's state book with both applied and submitted right after; --promote (a control): the output
//                 room set to COMMON by a barrier, then written by B's copy with no barrier (promoted to COPY_DEST,
//                 which doesn't decay), ours taking the book's COMMON; --control records ours from the
//                 book with only the first applied (the state before B moved it: must fail).
//
// Every debug layer / GPU-based validation message is written to the log as it arrives. One verdict line per step:
//   ngx_focus_check gate <step>: ... -> PASS   or   -> CHECK (<what failed>)
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <MinHook.h>
#include <nvsdk_ngx.h>

#include "engine/d3d12_multiview_logic.h"

using Microsoft::WRL::ComPtr;

namespace {

// ---- the log: every line written through and flushed to disk before the next step runs ----

HANDLE logFile = INVALID_HANDLE_VALUE;
std::mutex logLock;
void say(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    std::lock_guard<std::mutex> lock(logLock);
    std::printf("%s\n", text);
    std::fflush(stdout);
    if (logFile != INVALID_HANDLE_VALUE) {
        std::string line = text;
        line += "\r\n";
        DWORD written = 0;
        WriteFile(logFile, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        FlushFileBuffers(logFile);
    }
}

// ---- options ----

struct Options {
    std::string step;
    bool warp = false, gbv = true, ours = true, precreate = false, inflight = false, control = false;
    bool pending = false;  // stage3: each hand-back recorded in the next frame's list (the core's pending one)
    bool promote = false;  // deferred, control: a COMMON texture promoted by the game's copy, ours taking COMMON
    std::string pattern = "stage3";  // replay | stage3 | strict (ngx-ace, ngx-shutdown)
    int frames = 120, threads = 1;
    std::wstring dlssFolder;
} opt;

// ---- the device, its debug messages ----

std::atomic<int> dbgError{0}, dbgWarning{0}, dbgCorruption{0}, dbgInfo{0};
void CALLBACK on_message(D3D12_MESSAGE_CATEGORY category, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
                         LPCSTR text, void*) {
    const char* level = "info";
    switch (severity) {
        case D3D12_MESSAGE_SEVERITY_CORRUPTION:
            level = "CORRUPTION";
            ++dbgCorruption;
            break;
        case D3D12_MESSAGE_SEVERITY_ERROR:
            level = "ERROR";
            ++dbgError;
            break;
        case D3D12_MESSAGE_SEVERITY_WARNING:
            level = "warning";
            ++dbgWarning;
            break;
        default:
            ++dbgInfo;
            if (severity == D3D12_MESSAGE_SEVERITY_MESSAGE) return;  // (state creation chatter)
            break;
    }
    say("ngx_focus_check: debug layer %s (category %d, id %d): %s", level, static_cast<int>(category),
        static_cast<int>(id), text ? text : "");
}

ComPtr<ID3D12Device> device;
ComPtr<ID3D12CommandQueue> queue;
ComPtr<ID3D12Fence> fence;
std::atomic<UINT64> fenceValue{0};
HANDLE fenceEvent = nullptr;
DWORD messageCookie = 0;

bool make_device() {
    ComPtr<ID3D12Debug1> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
        debug->SetEnableGPUBasedValidation(opt.gbv ? TRUE : FALSE);
        say("ngx_focus_check: debug layer on, GPU-based validation %s", opt.gbv ? "on" : "off (--no-gbv)");
    } else {
        say("ngx_focus_check: the D3D12 debug layer is not installed (Graphics Tools): no validation messages");
    }
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
        dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    }
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IDXGIAdapter1> adapter;
    if (opt.warp) {
        factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    } else {
        for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                             IID_PPV_ARGS(&adapter)) == S_OK;
             ++i) {
            DXGI_ADAPTER_DESC1 d{};
            adapter->GetDesc1(&d);
            if (d.VendorId == 0x10DE) break;
            adapter.Reset();
        }
    }
    if (!adapter) {
        say("ngx_focus_check: no %s adapter", opt.warp ? "WARP" : "NVIDIA");
        return false;
    }
    DXGI_ADAPTER_DESC1 d{};
    adapter->GetDesc1(&d);
    char name[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name), nullptr, nullptr);
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
        say("ngx_focus_check: D3D12CreateDevice failed on %s", name);
        return false;
    }
    say("ngx_focus_check: device on %s", name);
    ComPtr<ID3D12InfoQueue1> iq1;
    if (SUCCEEDED(device.As(&iq1))) {
        iq1->RegisterMessageCallback(&on_message, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &messageCookie);
        say("ngx_focus_check: debug messages logged as they arrive");
    } else {
        say("ngx_focus_check: no ID3D12InfoQueue1: debug messages not logged");
    }
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return queue && fence;
}

UINT64 submit(ID3D12GraphicsCommandList* list) {
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    const UINT64 v = ++fenceValue;
    queue->Signal(fence.Get(), v);
    return v;
}
bool wait_for(UINT64 v) {
    if (fence->GetCompletedValue() < v) {
        fence->SetEventOnCompletion(v, fenceEvent);
        if (WaitForSingleObject(fenceEvent, 30000) != WAIT_OBJECT_0) return false;
    }
    return SUCCEEDED(device->GetDeviceRemovedReason());
}
bool removed_report(const char* where) {
    const HRESULT hr = device->GetDeviceRemovedReason();
    if (SUCCEEDED(hr)) return false;
    say("ngx_focus_check: device removed (0x%08lx) %s", static_cast<unsigned long>(hr), where);
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    if (SUCCEEDED(device.As(&dred))) {
        D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf)))
            say("ngx_focus_check: DRED page fault at 0x%llx", static_cast<unsigned long long>(pf.PageFaultVA));
    }
    return true;
}

struct Recorder {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    UINT64 last = 0;
    bool make() {
        return SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
               SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                   IID_PPV_ARGS(&list))) &&
               SUCCEEDED(list->Close());
    }
    bool begin() {
        if (!wait_for(last)) return false;
        allocator->Reset();
        return SUCCEEDED(list->Reset(allocator.Get(), nullptr));
    }
};

// ---- textures ----

constexpr UINT sub(UINT mip, UINT slice, UINT mips) {
    return mip + slice * mips;
}

ComPtr<ID3D12Resource> texture(UINT w, UINT h, UINT slices, UINT mips, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags,
                               D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear = nullptr) {
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                          0,
                          w,
                          h,
                          static_cast<UINT16>(slices),
                          static_cast<UINT16>(mips),
                          f,
                          {1, 0},
                          D3D12_TEXTURE_LAYOUT_UNKNOWN,
                          flags};
    ComPtr<ID3D12Resource> r;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, clear, IID_PPV_ARGS(&r))))
        say("ngx_focus_check: a %ux%u x%u fmt %d texture refused", w, h, slices, static_cast<int>(f));
    return r;
}

void transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, UINT s, D3D12_RESOURCE_STATES from,
                D3D12_RESOURCE_STATES to) {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, s, from, to};
    l->ResourceBarrier(1, &b);
}

void copy_box(ID3D12GraphicsCommandList* l, ID3D12Resource* dst, UINT dstSub, UINT x, UINT y, ID3D12Resource* src,
              UINT srcSub, const D3D12_BOX* box) {
    D3D12_TEXTURE_COPY_LOCATION to{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    to.SubresourceIndex = dstSub;
    from.SubresourceIndex = srcSub;
    l->CopyTextureRegion(&to, x, y, 0, &from, box);
}

// A small 2D texture's mip 0 filled with one 4-byte value per texel (formats of 4 bytes) or zeros.
bool fill(ID3D12Resource* r, UINT subresource, uint32_t value, D3D12_RESOURCE_STATES restState) {
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    device->GetCopyableFootprints(&d, subresource, 1, 0, &fp, &rows, &rowBytes, &total);
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> up;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&up))))
        return false;
    uint8_t* p = nullptr;
    up->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < rows; ++y)
        for (UINT64 x = 0; x + 4 <= rowBytes; x += 4)
            std::memcpy(p + fp.Offset + static_cast<UINT64>(y) * fp.Footprint.RowPitch + x, &value, 4);
    up->Unmap(0, nullptr);
    Recorder rec;
    if (!rec.make() || !rec.begin()) return false;
    transition(rec.list.Get(), r, subresource, restState, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION to{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    to.SubresourceIndex = subresource;
    D3D12_TEXTURE_COPY_LOCATION from{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    from.PlacedFootprint = fp;
    rec.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    transition(rec.list.Get(), r, subresource, D3D12_RESOURCE_STATE_COPY_DEST, restState);
    rec.list->Close();
    return wait_for(submit(rec.list.Get()));
}

// ---- the scene: ACE's eye atlas as room textures, its per-view DLSS inputs, our focus textures ----

constexpr UINT kEyeW = 1038, kEyeH = 833;      // ACE's eye (as logged on the bisect's launch 2)
constexpr UINT kFocusW = 1038, kFocusH = 832;  // our focus view (even height)
constexpr UINT kDepthMips = 4;                 // a room with mips: slice 1's subresource index is not 1
constexpr D3D12_RESOURCE_STATES kRead =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr DXGI_FORMAT kColour = DXGI_FORMAT_R11G11B10_FLOAT, kMotion = DXGI_FORMAT_R16G16_FLOAT;

struct Scene {
    // the rooms: 2 slices (slice 1 the focus views, side by side), in their resting states
    ComPtr<ID3D12Resource> colourRoom, motionRoom, depthRoom, outputRoom;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    // the game's per-view DLSS inputs and outputs (ACE 0.10's dlss_*_viewN), plain
    ComPtr<ID3D12Resource> gameColour[2], gameMotion[2], gameDepth[2], gameOutput[2], gameBias[2], exposure;
    // ours, per focus view
    ComPtr<ID3D12Resource> colour[2], motion[2], depth[2], output[2], depthStage;
};
Scene scene;

bool make_scene() {
    Scene& s = scene;
    const UINT aw = 2 * kEyeW;
    D3D12_CLEAR_VALUE cc{kColour, {0.25f, 0.5f, 0.75f, 1.0f}};  // (the clears below use these: the fast path)
    s.colourRoom = texture(aw, kEyeH, 2, 1, kColour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                           D3D12_RESOURCE_STATE_RENDER_TARGET, &cc);
    D3D12_CLEAR_VALUE mc{kMotion, {0.25f, -0.25f, 0, 0}};
    s.motionRoom = texture(aw, kEyeH, 2, 1, kMotion, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                           D3D12_RESOURCE_STATE_RENDER_TARGET, &mc);
    D3D12_CLEAR_VALUE dc{DXGI_FORMAT_D32_FLOAT, {}};
    dc.DepthStencil = {0.5f, 0};
    s.depthRoom = texture(aw, kEyeH, 2, kDepthMips, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc);
    s.outputRoom = texture(aw, kEyeH, 2, 1, kColour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead, &cc);
    const D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    device->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&s.rtvHeap));
    device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&s.dsvHeap));
    if (!s.colourRoom || !s.motionRoom || !s.depthRoom || !s.outputRoom || !s.rtvHeap || !s.dsvHeap) return false;
    const UINT rtvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_RENDER_TARGET_VIEW_DESC rv{};
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    rv.Texture2DArray = {0, 0, 2, 0};
    rv.Format = kColour;
    D3D12_CPU_DESCRIPTOR_HANDLE h = s.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(s.colourRoom.Get(), &rv, h);
    h.ptr += rtvStep;
    rv.Format = kMotion;
    device->CreateRenderTargetView(s.motionRoom.Get(), &rv, h);
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    dv.Texture2DArray = {0, 0, 2};
    device->CreateDepthStencilView(s.depthRoom.Get(), &dv, s.dsvHeap->GetCPUDescriptorHandleForHeapStart());
    for (int e = 0; e < 2; ++e) {
        s.gameColour[e] = texture(kEyeW, kEyeH, 1, 1, kColour, D3D12_RESOURCE_FLAG_NONE, kRead);
        s.gameMotion[e] = texture(kEyeW, kEyeH, 1, 1, kMotion, D3D12_RESOURCE_FLAG_NONE, kRead);
        s.gameDepth[e] = texture(kEyeW, kEyeH, 1, 1, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, kRead);
        s.gameBias[e] = texture(kEyeW, kEyeH, 1, 1, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_NONE, kRead);
        s.gameOutput[e] = texture(kEyeW, kEyeH, 1, 1, kColour, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        s.colour[e] = texture(kFocusW, kFocusH, 1, 1, kColour, D3D12_RESOURCE_FLAG_NONE, kRead);
        s.motion[e] = texture(kFocusW, kFocusH, 1, 1, kMotion, D3D12_RESOURCE_FLAG_NONE, kRead);
        s.depth[e] = texture(kFocusW, kFocusH, 1, 1, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, kRead);
        s.output[e] = texture(kFocusW, kFocusH, 1, 1, kColour, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                              D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (!s.gameColour[e] || !s.gameMotion[e] || !s.gameDepth[e] || !s.gameBias[e] || !s.gameOutput[e] ||
            !s.colour[e] || !s.motion[e] || !s.depth[e] || !s.output[e])
            return false;
        fill(s.gameDepth[e].Get(), 0, 0x3f000000u, kRead);  // 0.5
    }
    s.exposure = texture(1, 1, 1, 1, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, kRead);
    // focus_copy's depth stage: slice 1, mip 0 of the depth room, whole, single slice and mip, no depth flag
    s.depthStage =
        texture(aw, kEyeH, 1, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    return s.exposure && s.depthStage && fill(s.exposure.Get(), 0, 0x3f800000u, kRead);  // exposure 1
}

// The game "draws" both slices (a clear stands in for the doubled draws), then copies its eye out of slice 0 into its
// per-view DLSS inputs, as ACE 0.10 does.
void game_draw(ID3D12GraphicsCommandList* l, int frame) {
    Scene& s = scene;
    (void)frame;
    const float c[4] = {0.25f, 0.5f, 0.75f, 1.0f}, m[4] = {0.25f, -0.25f, 0, 0};
    D3D12_CPU_DESCRIPTOR_HANDLE h = s.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    l->ClearRenderTargetView(h, c, 0, nullptr);
    h.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    l->ClearRenderTargetView(h, m, 0, nullptr);
    l->ClearDepthStencilView(s.dsvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0,
                             nullptr);
}
void game_copy_inputs(ID3D12GraphicsCommandList* l, int eye) {
    Scene& s = scene;
    const D3D12_BOX box{eye * kEyeW, 0, 0, (eye + 1) * kEyeW, kEyeH, 1};
    for (ID3D12Resource* room : {s.colourRoom.Get(), s.motionRoom.Get()})
        transition(l, room, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(l, s.gameColour[eye].Get(), 0, kRead, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(l, s.gameMotion[eye].Get(), 0, kRead, D3D12_RESOURCE_STATE_COPY_DEST);
    copy_box(l, s.gameColour[eye].Get(), 0, 0, 0, s.colourRoom.Get(), sub(0, 0, 1), &box);
    copy_box(l, s.gameMotion[eye].Get(), 0, 0, 0, s.motionRoom.Get(), sub(0, 0, 1), &box);
    transition(l, s.gameColour[eye].Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, kRead);
    transition(l, s.gameMotion[eye].Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, kRead);
    for (ID3D12Resource* room : {s.colourRoom.Get(), s.motionRoom.Get()})
        transition(l, room, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
}

// focus_copy: focus view `eye` out of slice 1 (barriers on slice 1's subresource only), the depth room whole through
// the stage. `wrongState` (the control): the colour room's slice 1 told to be in a state it isn't in.
void focus_copy(ID3D12GraphicsCommandList* l, int eye, bool wrongState) {
    Scene& s = scene;
    const D3D12_BOX box{eye * kFocusW, 0, 0, (eye + 1) * kFocusW, kFocusH, 1};
    struct {
        ID3D12Resource *room, *ours;
        D3D12_RESOURCE_STATES state;
    } plain[2] = {{s.colourRoom.Get(), s.colour[eye].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET},
                  {s.motionRoom.Get(), s.motion[eye].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET}};
    for (const auto& p : plain) {
        const D3D12_RESOURCE_STATES before =
            wrongState && p.room == s.colourRoom.Get() ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : p.state;
        transition(l, p.room, sub(0, 1, 1), before, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(l, p.ours, 0, kRead, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_box(l, p.ours, 0, 0, 0, p.room, sub(0, 1, 1), &box);
        transition(l, p.ours, 0, D3D12_RESOURCE_STATE_COPY_DEST, kRead);
        transition(l, p.room, sub(0, 1, 1), D3D12_RESOURCE_STATE_COPY_SOURCE, before);
    }
    const UINT ds = sub(0, 1, kDepthMips);
    transition(l, s.depthRoom.Get(), ds, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(l, s.depth[eye].Get(), 0, kRead, D3D12_RESOURCE_STATE_COPY_DEST);
    copy_box(l, s.depthStage.Get(), 0, 0, 0, s.depthRoom.Get(), ds, nullptr);
    transition(l, s.depthStage.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy_box(l, s.depth[eye].Get(), 0, 0, 0, s.depthStage.Get(), 0, &box);
    transition(l, s.depthStage.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(l, s.depth[eye].Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, kRead);
    transition(l, s.depthRoom.Get(), ds, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
}

// The game moves its output into slice 0 of the output room; focus_hand_back puts ours into slice 1 at the focus view.
void game_output_to_room(ID3D12GraphicsCommandList* l, int eye) {
    Scene& s = scene;
    transition(l, s.outputRoom.Get(), sub(0, 0, 1), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(l, s.gameOutput[eye].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy_box(l, s.outputRoom.Get(), sub(0, 0, 1), eye * kEyeW, 0, s.gameOutput[eye].Get(), 0, nullptr);
    transition(l, s.gameOutput[eye].Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(l, s.outputRoom.Get(), sub(0, 0, 1), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
}
// (write_focus: ours moved from `fromState` to COPY_SOURCE and back, the room's slice 1 to COPY_DEST and back)
void focus_hand_back(ID3D12GraphicsCommandList* l, int eye, ID3D12Resource* from, D3D12_RESOURCE_STATES fromState) {
    Scene& s = scene;
    transition(l, s.outputRoom.Get(), sub(0, 1, 1), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(l, from, 0, fromState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_BOX box{0, 0, 0, kFocusW, kFocusH, 1};
    copy_box(l, s.outputRoom.Get(), sub(0, 1, 1), eye * kFocusW, 0, from, 0, &box);
    transition(l, from, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, fromState);
    transition(l, s.outputRoom.Get(), sub(0, 1, 1), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
}

// ---- NGX: focus_ngx's parameters, as make() and evaluate() set them ----

constexpr const char* kProjectId = "5b1c0f1e-6a57-4c1b-9d0e-51a0c7f3d2a4";  // engine/ngx_common.h's
constexpr int kAceFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                          NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;  // 0xb, as ACE makes its feature
constexpr unsigned kPresetK = 11;
const char* const kPresetKeys[6] = {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality};

struct Feature {
    NVSDK_NGX_Handle* handle = nullptr;
    NVSDK_NGX_Parameter* bag = nullptr;
};

void NVSDK_CONV ngx_log(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    std::string m = message ? message : "";
    while (!m.empty() && (m.back() == '\n' || m.back() == '\r')) m.pop_back();
    say("  ngx: %s", m.c_str());
}

bool ngx_start() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring folder = exe;
    folder.resize(folder.find_last_of(L"\\/"));
    const std::wstring dll = opt.dlssFolder.empty() ? folder : opt.dlssFolder;
    const wchar_t* paths[1] = {dll.c_str()};
    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    info.LoggingInfo.LoggingCallback = ngx_log;
    info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    info.LoggingInfo.DisableOtherLoggingSinks = true;
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring data = std::wstring(temp) + L"sqvfr-ngx-focus-check";
    CreateDirectoryW(data.c_str(), nullptr);
    char dllA[MAX_PATH] = {};
    WideCharToMultiByte(CP_UTF8, 0, dll.c_str(), -1, dllA, sizeof(dllA), nullptr, nullptr);
    say("ngx_focus_check: NGX starting (project id, nvngx_dlss.dll from %s)", dllA);
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                                                             data.c_str(), device.Get(), &info);
    if (NVSDK_NGX_FAILED(r)) {
        say("ngx_focus_check: NGX didn't start (0x%08x)", static_cast<unsigned>(r));
        return false;
    }
    NVSDK_NGX_Parameter* caps = nullptr;
    int available = 0;
    r = NVSDK_NGX_D3D12_GetCapabilityParameters(&caps);
    if (NVSDK_NGX_SUCCEED(r) && caps) caps->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    if (caps) NVSDK_NGX_D3D12_DestroyParameters(caps);
    say("ngx_focus_check: NGX started; DLSS available %d", available);
    return available != 0;
}

// focus_ngx::make: DLAA at w x h, ACE's flags, preset K in every slot, output subrects on.
bool make_feature(ID3D12GraphicsCommandList* l, unsigned w, unsigned h, Feature& f, const char* whose) {
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_AllocateParameters(&f.bag);
    if (NVSDK_NGX_FAILED(r) || !f.bag) return false;
    NVSDK_NGX_Parameter* b = f.bag;
    b->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    b->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    b->Set(NVSDK_NGX_Parameter_Width, w);
    b->Set(NVSDK_NGX_Parameter_Height, h);
    b->Set(NVSDK_NGX_Parameter_OutWidth, w);
    b->Set(NVSDK_NGX_Parameter_OutHeight, h);
    b->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA));
    b->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, kAceFlags);
    b->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 1);
    for (const char* k : kPresetKeys) b->Set(k, kPresetK);
    r = NVSDK_NGX_D3D12_CreateFeature(l, NVSDK_NGX_Feature_SuperSampling, b, &f.handle);
    say("ngx_focus_check: %s feature %ux%u made: 0x%08x (handle %p)", whose, w, h, static_cast<unsigned>(r),
        static_cast<void*>(f.handle));
    return NVSDK_NGX_SUCCEED(r) && f.handle;
}
void release_feature(Feature& f) {
    if (f.handle) NVSDK_NGX_D3D12_ReleaseFeature(f.handle);
    if (f.bag) NVSDK_NGX_D3D12_DestroyParameters(f.bag);
    f = {};
}

// focus_ngx::evaluate (ours: bases 0, our textures) or ACE's (its per-view textures, its bias mask).
bool evaluate(ID3D12GraphicsCommandList* l, Feature& f, ID3D12Resource* c, ID3D12Resource* d, ID3D12Resource* m,
              ID3D12Resource* o, ID3D12Resource* bias, unsigned w, unsigned h, int frame) {
    NVSDK_NGX_Parameter* b = f.bag;
    b->Set(NVSDK_NGX_Parameter_Color, c);
    b->Set(NVSDK_NGX_Parameter_Output, o);
    b->Set(NVSDK_NGX_Parameter_Depth, d);
    b->Set(NVSDK_NGX_Parameter_MotionVectors, m);
    b->Set(NVSDK_NGX_Parameter_ExposureTexture, scene.exposure.Get());
    if (bias) b->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, bias);
    static const float kJitter[8][2] = {{0.25f, -0.39f},  {-0.375f, -0.056f}, {0.125f, 0.278f},   {-0.125f, -0.167f},
                                        {0.375f, 0.389f}, {-0.25f, 0.056f},   {0.0625f, -0.278f}, {-0.4375f, 0.167f}};
    b->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, kJitter[frame % 8][0]);
    b->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, kJitter[frame % 8][1]);
    b->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
    b->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
    b->Set(NVSDK_NGX_Parameter_Reset, frame == 0 ? 1 : 0);
    for (const char* k :
         {NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X,
          NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X,
          NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y,
          NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y})
        b->Set(k, 0u);
    b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, w);
    b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, h);
    b->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
    b->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
    b->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
    const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_EvaluateFeature(l, f.handle, b, nullptr);
    if (NVSDK_NGX_FAILED(r)) say("ngx_focus_check: evaluation refused 0x%08x", static_cast<unsigned>(r));
    return NVSDK_NGX_SUCCEED(r);
}

// ---- the frames ----

Feature game[2], ours[2];
std::atomic<int> evaluations{0}, refusals{0};

// Our evaluation of focus view `eye` on `l` from our plain inputs (output ours: COPY_SOURCE before and after).
bool our_evaluation(ID3D12GraphicsCommandList* l, int eye, int frame) {
    if (!ours[eye].handle && !make_feature(l, kFocusW, kFocusH, ours[eye], "our focus")) return false;
    transition(l, scene.output[eye].Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!evaluate(l, ours[eye], scene.colour[eye].Get(), scene.depth[eye].Get(), scene.motion[eye].Get(),
                  scene.output[eye].Get(), nullptr, kFocusW, kFocusH, frame))
        ++refusals;
    ++evaluations;
    transition(l, scene.output[eye].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    return true;
}

// The replay route's pattern (proven on driver 2101): our evaluations on a list of our own, submitted after the game's,
// from plain textures of ours (no rooms, no slices), features made ahead on a list of our own.
bool record_ours_replay(ID3D12GraphicsCommandList* l, int frame) {
    for (int eye = 0; eye < 2; ++eye)
        if (!our_evaluation(l, eye, frame)) return false;
    return true;
}

bool pendingHand[2] = {};  // --pending: a hand-back of the frame before, recorded in this frame's list

// strict: our feature made mid-frame on a list of our own (its own submission), used only once that list has completed
// (the fence checked on the CPU, as focus_images.cpp's strict_make); until then that focus view is declined (FSR's).
UINT64 readyAt[2] = {};
bool strict_ready(int eye) {
    if (ours[eye].handle) return fence->GetCompletedValue() >= readyAt[eye];
    static Recorder mk[2];  // (lists of our own: the game's list given stays free of our creation)
    static bool made[2] = {};
    Recorder& r = mk[eye];
    if (!made[eye]) made[eye] = r.make();
    if (!made[eye] || !r.begin() || !make_feature(r.list.Get(), kFocusW, kFocusH, ours[eye], "our focus (strict)"))
        return false;
    if (FAILED(r.list->Close())) return false;
    readyAt[eye] = r.last = submit(r.list.Get());
    say("ngx_focus_check: strict: eye %d's feature submitted on its own list (fence %llu): declined until it completes",
        eye, static_cast<unsigned long long>(readyAt[eye]));
    return false;
}
std::atomic<int> declined{0};

// One frame on one list, as ACE records it: its draws, then per eye its inputs copied, its evaluation, its output into
// the room. Ours: stage3 (the multi-view route's stage 3 as built: inside ACE's evaluation, the feature made on ACE's
// list the first frame unless --precreate, copied out of slice 1, handed back; --pending: in the next frame's list);
// strict (the design: at the game's copy of its output into the room, features made ahead on a list of our own, the
// hand-back in the same list); replay (none here: record_ours_replay).
bool record_frame(ID3D12GraphicsCommandList* l, int frame, bool ngx, bool control) {
    game_draw(l, frame);
    const bool stage3 = opt.pattern == "stage3", strict = opt.pattern == "strict";
    for (int eye = 0; eye < 2; ++eye)
        if (pendingHand[eye]) {
            focus_hand_back(l, eye, scene.output[eye].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            pendingHand[eye] = false;
        }
    for (int eye = 0; eye < 2; ++eye) {
        game_copy_inputs(l, eye);
        if (ngx) {
            if (!evaluate(l, game[eye], scene.gameColour[eye].Get(), scene.gameDepth[eye].Get(),
                          scene.gameMotion[eye].Get(), scene.gameOutput[eye].Get(), scene.gameBias[eye].Get(), kEyeW,
                          kEyeH, frame))
                ++refusals;
            ++evaluations;
        }
        // stage3 (focus_images.cpp): everything here runs in focus_ngx's after-evaluation callback, on ACE's list
        const bool mine = !ngx || (opt.ours && (stage3 || strict));
        const bool wrong = control && frame == 0 && eye == 0;  // (the control: one wrong "before" state)
        if (mine && !strict) {
            focus_copy(l, eye, wrong);
            if (ngx && !our_evaluation(l, eye, frame)) return false;
        }
        game_output_to_room(l, eye);
        if (mine && strict) {  // the core's focus_aa site: the room's state known, the hand-back now
            if (ngx && !strict_ready(eye)) {
                ++declined;
                continue;  // (FSR's that frame in the product)
            }
            focus_copy(l, eye, wrong);
            if (ngx && !our_evaluation(l, eye, frame)) return false;
        }
        if (!mine) continue;
        if (!ngx)  // (the copies step: our copy of the colour handed back, from its resting state)
            focus_hand_back(l, eye, scene.colour[eye].Get(), kRead);
        else if (stage3 && opt.pending)
            pendingHand[eye] = true;
        else
            focus_hand_back(l, eye, scene.output[eye].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    return true;
}

// `frames` frames, two in flight; with --threads 2 frame N is recorded on thread N % 2 (ACE's render threads alternate).
bool run_frames(int first, int frames, bool ngx, bool control, UINT64* lastSubmitted = nullptr) {
    static Recorder rec[2], own[2];  // (own: the replay pattern's lists of our own)
    static bool made = false;
    if (!made) made = rec[0].make() && rec[1].make() && own[0].make() && own[1].make();
    const bool replay = ngx && opt.ours && opt.pattern == "replay";
    for (int i = 0; i < frames; ++i) {
        const int f = first + i;
        Recorder& r = rec[f % 2];
        if (!r.begin()) return !removed_report("waiting for a frame");
        bool ok = false;
        if (opt.threads == 2) {
            std::thread t([&] { ok = record_frame(r.list.Get(), f, ngx, control); });
            t.join();
        } else {
            ok = record_frame(r.list.Get(), f, ngx, control);
        }
        if (FAILED(r.list->Close()) || !ok) {
            say("ngx_focus_check: frame %d not recorded", f);
            return false;
        }
        r.last = submit(r.list.Get());
        if (replay) {  // ours after the game's list, on our own list (the replay's executeOriginal after ACE's lists)
            Recorder& o = own[f % 2];
            if (!o.begin() || !record_ours_replay(o.list.Get(), f) || FAILED(o.list->Close())) {
                say("ngx_focus_check: frame %d: our list not recorded", f);
                return false;
            }
            r.last = o.last = submit(o.list.Get());
        }
        if (lastSubmitted) *lastSubmitted = r.last;
        if (i == 0 || (f + 1) % 60 == 0)
            say("ngx_focus_check: frame %d submitted (%d evaluations so far, debug errors %d)", f, evaluations.load(),
                dbgError.load());
    }
    return true;
}
bool idle() {
    return wait_for(fenceValue.load()) && !removed_report("waiting for the GPU");
}

bool make_game_features(bool precreateOurs) {
    Recorder r;
    if (!r.make() || !r.begin()) return false;
    for (int eye = 0; eye < 2; ++eye)
        if (!make_feature(r.list.Get(), kEyeW, kEyeH, game[eye], "the game's")) return false;
    if (precreateOurs)
        for (int eye = 0; eye < 2; ++eye)
            if (!make_feature(r.list.Get(), kFocusW, kFocusH, ours[eye], "our focus (made on a list of its own)"))
                return false;
    r.list->Close();
    return wait_for(submit(r.list.Get()));
}

// ---- NGX's exports detoured (focus_ngx::install's set) while another thread evaluates ----

std::atomic<int> detourCalls{0};
using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                                 const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                               NVSDK_NGX_Handle**);
EvaluateFn evaluateOriginal = nullptr;
CreateFn createOriginal = nullptr;
NVSDK_NGX_Result NVSDK_CONV evaluate_detour(ID3D12GraphicsCommandList* l, const NVSDK_NGX_Handle* h,
                                            const NVSDK_NGX_Parameter* p, PFN_NVSDK_NGX_ProgressCallback cb) {
    ++detourCalls;
    return evaluateOriginal(l, h, p, cb);
}
NVSDK_NGX_Result NVSDK_CONV create_detour(ID3D12GraphicsCommandList* l, NVSDK_NGX_Feature f, NVSDK_NGX_Parameter* p,
                                          NVSDK_NGX_Handle** h) {
    ++detourCalls;
    return createOriginal(l, f, p, h);
}
void* passOriginals[8] = {};
template <int N>
NVSDK_NGX_Result NVSDK_CONV pass_detour(void* a) {  // (one-argument exports: allocate, release, shutdown1, ...)
    ++detourCalls;
    return reinterpret_cast<NVSDK_NGX_Result(NVSDK_CONV*)(void*)>(passOriginals[N])(a);
}

int detour_exports() {
    HMODULE ngx = GetModuleHandleW(L"_nvngx.dll");
    if (!ngx) {
        say("ngx_focus_check: _nvngx.dll not loaded: nothing to detour");
        return -1;
    }
    if (MH_Initialize() != MH_OK) return -1;
    void* create = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"));
    void* eval = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
    const char* one[] = {"NVSDK_NGX_D3D12_AllocateParameters", "NVSDK_NGX_D3D12_GetCapabilityParameters",
                         "NVSDK_NGX_D3D12_ReleaseFeature", "NVSDK_NGX_D3D12_Shutdown1"};
    void* const detours[] = {reinterpret_cast<void*>(&pass_detour<0>), reinterpret_cast<void*>(&pass_detour<1>),
                             reinterpret_cast<void*>(&pass_detour<2>), reinterpret_cast<void*>(&pass_detour<3>)};
    int hooked = 0;
    if (create &&
        MH_CreateHook(create, reinterpret_cast<void*>(&create_detour), reinterpret_cast<void**>(&createOriginal)) ==
            MH_OK &&
        MH_QueueEnableHook(create) == MH_OK)
        ++hooked;
    if (eval &&
        MH_CreateHook(eval, reinterpret_cast<void*>(&evaluate_detour), reinterpret_cast<void**>(&evaluateOriginal)) ==
            MH_OK &&
        MH_QueueEnableHook(eval) == MH_OK)
        ++hooked;
    for (int i = 0; i < 4; ++i)
        if (void* t = reinterpret_cast<void*>(GetProcAddress(ngx, one[i]));
            t && MH_CreateHook(t, detours[i], &passOriginals[i]) == MH_OK && MH_QueueEnableHook(t) == MH_OK)
            ++hooked;
    const MH_STATUS s = MH_ApplyQueued();  // (MinHook suspends the process's other threads while it writes)
    say("ngx_focus_check: %d of NGX's exports detoured while another thread evaluates: %s", hooked,
        MH_StatusToString(s));
    return s == MH_OK ? hooked : -1;
}

// ---- the steps ----

int verdict(const char* step, bool ran, const char* extra = "") {
    const bool clean = ran && dbgError.load() == 0 && dbgCorruption.load() == 0 && refusals.load() == 0;
    say("ngx_focus_check gate %s: frames_ok=%d evaluations=%d refusals=%d debug_errors=%d debug_corruption=%d "
        "debug_warnings=%d%s -> %s",
        step, ran ? 1 : 0, evaluations.load(), refusals.load(), dbgError.load(), dbgCorruption.load(),
        dbgWarning.load(), extra, clean ? "PASS" : "CHECK (see the lines above)");
    return clean ? 0 : 1;
}

// deferred (no NGX; WARP or the GPU): the core's deferred focus work (d3d12_multiview.cpp aa_deferred) as ACE's
// batches need it. Two game lists recorded on two threads (A draws the scene colour room: SHADER_RESOURCE ->
// RENDER_TARGET; B copies out of it as the game does and leaves it SHADER_RESOURCE) and submitted in one call; ours
// recorded against the queue's book (mv12::StateBook) with both lists' end states applied and submitted right after:
// 0 debug errors. --control: ours from the book with A's alone (the state before B moved it): errors as it must.
int step_deferred() {
    say("ngx_focus_check: step deferred: two game lists recorded in parallel and submitted in one call, ours after%s",
        opt.control ? ", control: ours from the book before B's end states" : "");
    if (!make_scene()) return verdict("deferred", false);
    Scene& sc = scene;
    const D3D12_RESOURCE_STATES srv = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    simqvfr::mv12::StateBook book;  // (the queue's book: what each submitted list's barriers left)
    Recorder setup;
    if (!setup.make() || !setup.begin()) return verdict("deferred", false);
    transition(setup.list.Get(), sc.colourRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
               D3D12_RESOURCE_STATE_RENDER_TARGET, srv);
    if (opt.promote)  // (the barrier that sets COMMON: the last one the book sees for the output room)
        transition(setup.list.Get(), sc.outputRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kRead,
                   D3D12_RESOURCE_STATE_COMMON);
    setup.list->Close();
    if (!wait_for(submit(setup.list.Get()))) return verdict("deferred", false);
    {
        std::map<std::pair<ID3D12Resource*, UINT>, D3D12_RESOURCE_STATES> end;
        end[{sc.colourRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES}] = srv;
        end[{sc.outputRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES}] =
            opt.promote ? D3D12_RESOURCE_STATE_COMMON : kRead;  // (as made, or the control's COMMON)
        book.apply(end);
    }
    bool ok = true;
    for (int round = 0; round < (opt.promote ? 1 : 3) && ok; ++round) {
        Recorder a, b, mine;
        ok = a.make() && b.make() && mine.make() && a.begin() && b.begin() && mine.begin();
        if (!ok) break;
        std::map<std::pair<ID3D12Resource*, UINT>, D3D12_RESOURCE_STATES> endA;
        std::thread ta([&] {  // A: the scene (SHADER_RESOURCE -> RENDER_TARGET, drawn, left there)
            transition(a.list.Get(), sc.colourRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, srv,
                       D3D12_RESOURCE_STATE_RENDER_TARGET);
            game_draw(a.list.Get(), round);
            endA[{sc.colourRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES}] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            a.list->Close();
        });
        std::thread tb([&] {  // B: the trigger's list (the game's copy out, then back to SHADER_RESOURCE for post)
            game_copy_inputs(b.list.Get(), 0);
            if (opt.promote) {  // (a copy into the COMMON room: promoted to COPY_DEST, no barrier for the book)
                const D3D12_BOX pbox{0, 0, 0, kFocusW, kFocusH, 1};
                transition(b.list.Get(), sc.colour[1].Get(), 0, kRead, D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy_box(b.list.Get(), sc.outputRoom.Get(), 1, 0, 0, sc.colour[1].Get(), 0, &pbox);
                transition(b.list.Get(), sc.colour[1].Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, kRead);
            }
            transition(b.list.Get(), sc.colourRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                       D3D12_RESOURCE_STATE_RENDER_TARGET, srv);
            b.list->Close();
        });
        ta.join();
        tb.join();
        // At "submission": the book with A applied gives the room's state at B's start; ours copies focus view 0 out
        // of slice 1 and hands it back into the output room's slice 1, each from the book's state and back.
        simqvfr::mv12::StateBook atB = book;  // (A's end states: the control's book)
        atB.apply(endA);
        simqvfr::mv12::StateBook atEnd = atB;  // (A's and B's: the book after the game's whole call)
        atEnd.apply(std::map<std::pair<ID3D12Resource*, UINT>, D3D12_RESOURCE_STATES>{
            {{sc.colourRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES}, srv}});
        const simqvfr::mv12::StateBook& from = opt.control ? atB : atEnd;
        uint32_t colourState = 0, outputState = 0;
        ok = from.get(sc.colourRoom.Get(), 1, colourState) && from.get(sc.outputRoom.Get(), 1, outputState);
        if (!ok) break;
        ID3D12GraphicsCommandList* l = mine.list.Get();
        const D3D12_BOX box{0, 0, 0, kFocusW, kFocusH, 1};
        transition(l, sc.colourRoom.Get(), 1, static_cast<D3D12_RESOURCE_STATES>(colourState),
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(l, sc.colour[0].Get(), 0, kRead, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_box(l, sc.colour[0].Get(), 0, 0, 0, sc.colourRoom.Get(), 1, &box);
        transition(l, sc.colour[0].Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(l, sc.colourRoom.Get(), 1, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   static_cast<D3D12_RESOURCE_STATES>(colourState));
        transition(l, sc.outputRoom.Get(), 1, static_cast<D3D12_RESOURCE_STATES>(outputState),
                   D3D12_RESOURCE_STATE_COPY_DEST);
        copy_box(l, sc.outputRoom.Get(), 1, 0, 0, sc.colour[0].Get(), 0, &box);
        transition(l, sc.outputRoom.Get(), 1, D3D12_RESOURCE_STATE_COPY_DEST,
                   static_cast<D3D12_RESOURCE_STATES>(outputState));
        transition(l, sc.colour[0].Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, kRead);
        l->Close();
        ID3D12CommandList* gameLists[] = {a.list.Get(), b.list.Get()};
        ID3D12CommandList* ourList[] = {mine.list.Get()};
        queue->ExecuteCommandLists(2, gameLists);     // (the game's whole call, as it made it)
        queue->ExecuteCommandLists(1, ourList);  // (ours right after it)
        const UINT64 v = ++fenceValue;
        queue->Signal(fence.Get(), v);
        ok = wait_for(v) && !removed_report("after the deferred submission");
        book = atEnd;
        say("ngx_focus_check: deferred round %d submitted as [A, B] then ours%s (debug errors so far %d)", round,
            opt.control ? " (from the book before B)" : "", dbgError.load());
    }
    if (opt.promote) {
        const bool caught = dbgError.load() > 0;
        const char* core = simqvfr::mv12::book_refusal(true, true, 0, false, false);
        say("ngx_focus_check gate deferred control: common_promoted_by_copy=1 debug_errors=%d (the core refuses it: "
            "%s) -> %s",
            dbgError.load(), core ? core : "NOT REFUSED",
            caught && core ? "FAIL as it must" : "CHECK (the debug layer did not report it, or the core takes COMMON)");
        return caught && core ? 0 : 1;
    }
    if (opt.control) {
        const bool caught = dbgError.load() > 0;
        say("ngx_focus_check gate deferred control: book_before_B=1 debug_errors=%d -> %s", dbgError.load(),
            caught ? "FAIL as it must" : "CHECK (the debug layer did not report the stale state)");
        return caught ? 0 : 1;
    }
    return verdict("deferred", ok);
}

int step_copies() {
    say("ngx_focus_check: step copies: rooms, copy-outs, hand-backs (no NGX), pattern %s, %d frames%s",
        opt.pattern == "strict" ? "strict (at the game's output copy)" : "stage3 (after the game's evaluation)",
        opt.frames, opt.control ? ", control: one wrong 'before' state" : "");
    if (!make_scene()) return verdict("copies", false);
    const bool ran = run_frames(0, opt.frames, false, opt.control) && idle();
    if (opt.control) {
        const bool caught = dbgError.load() > 0;
        say("ngx_focus_check gate copies control: wrong_state_barrier=1 debug_errors=%d -> %s", dbgError.load(),
            caught ? "FAIL as it must" : "CHECK (the debug layer did not report the wrong state)");
        return caught ? 0 : 1;
    }
    return verdict("copies", ran);
}

int step_ngx_min() {
    say("ngx_focus_check: step ngx-min: NGX start, one DLAA feature, one evaluation, release, shut down");
    if (opt.warp) return say("ngx_focus_check: NGX needs the NVIDIA GPU (no --warp)"), 1;
    if (!make_scene() || !ngx_start()) return verdict("ngx-min", false);
    Recorder r;
    bool ok = r.make() && r.begin();
    say("ngx_focus_check: ngx-min: making the feature");
    ok = ok && make_feature(r.list.Get(), kFocusW, kFocusH, ours[0], "our focus");
    if (ok) {
        transition(r.list.Get(), scene.output[0].Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ok = evaluate(r.list.Get(), ours[0], scene.colour[0].Get(), scene.depth[0].Get(), scene.motion[0].Get(),
                      scene.output[0].Get(), nullptr, kFocusW, kFocusH, 0);
        ++evaluations;
        transition(r.list.Get(), scene.output[0].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    r.list->Close();
    say("ngx_focus_check: ngx-min: submitting the evaluation");
    ok = ok && wait_for(submit(r.list.Get())) && !removed_report("after the evaluation");
    say("ngx_focus_check: ngx-min: releasing, shutting NGX down");
    release_feature(ours[0]);
    NVSDK_NGX_D3D12_Shutdown1(device.Get());
    return verdict("ngx-min", ok);
}

int step_ngx_ace(bool shutdown) {
    const char* name = shutdown ? "ngx-shutdown" : "ngx-ace";
    if (opt.pattern != "stage3" && opt.pattern != "strict" && opt.pattern != "replay")
        return say("ngx_focus_check: unknown --pattern %s (replay, stage3, strict)", opt.pattern.c_str()), 2;
    if (opt.pattern == "replay") opt.precreate = true;  // (the replay makes ours ahead; strict mid-frame, its own list)
    say("ngx_focus_check: pattern %s%s", opt.pattern.c_str(), opt.pending ? ", pending hand-backs" : "");
    say("ngx_focus_check: step %s: two game features + %s, %d frames, %d recording thread(s)%s", name,
        !opt.ours       ? "none of ours (--no-ours)"
        : opt.precreate ? "ours made ahead"
                        : "ours made on the game's list",
        opt.frames, opt.threads,
        shutdown ? (opt.inflight ? ", shut down with a frame in flight" : ", shut down idle") : "");
    if (opt.warp) return say("ngx_focus_check: NGX needs the NVIDIA GPU (no --warp)"), 1;
    if (!make_scene() || !ngx_start() || !make_game_features(opt.ours && opt.precreate)) return verdict(name, false);
    bool ok = run_frames(0, opt.frames, true, opt.control);
    if (ok && shutdown) {
        UINT64 last = 0;
        ok = run_frames(opt.frames, 2, true, false, &last);
        if (!opt.inflight) ok = ok && idle();
        say("ngx_focus_check: %s: NGX shut down (the game's settings change), our features alive, %s", name,
            opt.inflight ? "a frame still on the GPU" : "the GPU idle");
        NVSDK_NGX_D3D12_Shutdown1(device.Get());
        for (Feature& f : ours) f = {};  // (dropped, not released: NGX freed them, as focus_ngx does)
        for (Feature& f : game) f = {};
        ok = ok && idle();
        Sleep(500);
        say("ngx_focus_check: %s: NGX started again, every feature made again", name);
        ok = ok && ngx_start() && make_game_features(opt.ours && opt.precreate) &&
             run_frames(opt.frames + 2, opt.frames, true, false);
    }
    ok = ok && idle();
    for (Feature& f : ours) release_feature(f);
    for (Feature& f : game) release_feature(f);
    NVSDK_NGX_D3D12_Shutdown1(device.Get());
    if (opt.pattern == "strict")
        say("ngx_focus_check: strict: %d focus view(s) declined while our creation ran", declined.load());
    if (opt.control) {
        const bool caught = dbgError.load() > 0;
        say("ngx_focus_check gate %s control: pattern=%s wrong_state_barrier=1 debug_errors=%d -> %s", name,
            opt.pattern.c_str(), dbgError.load(),
            caught ? "FAIL as it must" : "CHECK (the debug layer did not report the wrong state)");
        return caught ? 0 : 1;
    }
    return verdict(name, ok);
}

int step_ngx_detour() {
    say("ngx_focus_check: step ngx-detour: NGX's exports detoured while another thread evaluates");
    if (opt.warp) return say("ngx_focus_check: NGX needs the NVIDIA GPU (no --warp)"), 1;
    if (!make_scene() || !ngx_start() || !make_game_features(false)) return verdict("ngx-detour", false);
    std::atomic<bool> stop{false}, failed{false};
    std::thread evaluator([&] {
        Recorder r;
        if (!r.make()) return failed.store(true);
        for (int f = 0; !stop.load(); ++f) {
            if (!r.begin()) return failed.store(true);
            for (int eye = 0; eye < 2; ++eye) {
                if (!evaluate(r.list.Get(), game[eye], scene.gameColour[eye].Get(), scene.gameDepth[eye].Get(),
                              scene.gameMotion[eye].Get(), scene.gameOutput[eye].Get(), scene.gameBias[eye].Get(),
                              kEyeW, kEyeH, f))
                    ++refusals;
                ++evaluations;
            }
            r.list->Close();
            r.last = submit(r.list.Get());
        }
        wait_for(r.last);
    });
    Sleep(300);
    const int hooked = detour_exports();
    Sleep(1500);
    stop = true;
    evaluator.join();
    const bool ok = !failed.load() && hooked > 0 && idle();
    say("ngx_focus_check: ngx-detour: %d calls went through the detours", detourCalls.load());
    for (Feature& f : game) release_feature(f);
    NVSDK_NGX_D3D12_Shutdown1(device.Get());
    char extra[64];
    std::snprintf(extra, sizeof(extra), " hooked=%d detour_calls=%d", hooked, detourCalls.load());
    return verdict("ngx-detour", ok && detourCalls.load() > 0, extra);
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    std::string logPath = "ngx_focus_check.log";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--warp")
            opt.warp = true;
        else if (a == "--no-gbv")
            opt.gbv = false;
        else if (a == "--no-ours")
            opt.ours = false;
        else if (a == "--precreate")
            opt.precreate = true;
        else if (a == "--inflight")
            opt.inflight = true;
        else if (a == "--control")
            opt.control = true;
        else if (a == "--pending")
            opt.pending = true;
        else if (a == "--promote")
            opt.promote = true;  // (its own control: ours from the whole call's book, as the core's)
        else if (a == "--pattern" && i + 1 < argc)
            opt.pattern = argv[++i];
        else if (a == "--frames" && i + 1 < argc)
            opt.frames = std::max(1, std::atoi(argv[++i]));
        else if (a == "--threads" && i + 1 < argc)
            opt.threads = std::atoi(argv[++i]) == 2 ? 2 : 1;
        else if (a == "--log" && i + 1 < argc)
            logPath = argv[++i];
        else if (a == "--dlss-folder" && i + 1 < argc) {
            const std::string d = argv[++i];
            opt.dlssFolder.assign(d.begin(), d.end());
        } else if (opt.step.empty())
            opt.step = a;
    }
    logFile = CreateFileA(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    say("ngx_focus_check: ---- step %s on %s ----", opt.step.c_str(), opt.warp ? "WARP" : "the NVIDIA GPU");
    if (opt.step.empty()) {
        say("usage: ngx_focus_check <copies|ngx-min|ngx-ace|ngx-shutdown|ngx-detour> [options] (see the file's head)");
        return 2;
    }
    if (!make_device()) return 1;
    int r = 2;
    if (opt.step == "copies")
        r = step_copies();
    else if (opt.step == "deferred")
        r = step_deferred();
    else if (opt.step == "ngx-min")
        r = step_ngx_min();
    else if (opt.step == "ngx-ace")
        r = step_ngx_ace(false);
    else if (opt.step == "ngx-shutdown")
        r = step_ngx_ace(true);
    else if (opt.step == "ngx-detour")
        r = step_ngx_detour();
    else
        say("ngx_focus_check: unknown step %s", opt.step.c_str());
    say("ngx_focus_check: ---- step %s done (%d) ----", opt.step.c_str(), r);
    if (logFile != INVALID_HANDLE_VALUE) CloseHandle(logFile);
    return r;
}
