// What other files use from resource_guard.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"

namespace simqvfr::mv12 {
namespace impl {

struct DescClass {
    ObjectVtable vtable;
    GetDescFn getDesc = nullptr;  // this class's own entries
    GetDesc1Fn getDesc1 = nullptr;
};
extern DescClass descClasses[4];
extern SRWLOCK descLock;
extern std::unordered_map<HMODULE, bool> callerIsRuntime;
bool runtime_module(void* address, bool logIt);
void report_one_slice(ID3D12Resource* r);

// The resource's own desc (two layers for a room texture), past our narrowing.
inline D3D12_RESOURCE_DESC real_desc(ID3D12Resource* r) {
    wantRealDesc = true;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    wantRealDesc = false;
    return d;
}

enum Site {
    kSiteSliceCopy,     // copyRegionHook: the game's copy between room textures made for slice 1
    kSiteSliceResolve,  // resolveHook: ... its resolve
    kSiteNarrowCopy,    // copyResourceHook: CopyResource between a room texture and another, per mip of slice 0
    kSiteDebugCopy,     // debug_copy: slice 1's focus views into our raw copy (copy or resolve)
    kSiteVeil,          // resample_veil: its SRV / UAV of the veil and ours, its barriers
    kSiteRemake,        // remake_descriptor: a view of the game's remade in our heap tail
    kSiteHandBack,      // write_focus: our upscaled focus view into slice 1
    kSiteHandTexture,   // hand_texture: ours into the texture standing for the game's output
    kSiteProbe,         // probe_before / probe_after: slice copies into our buffers
    kSiteFocusCopy,     // focus_copy: a focus view out of slice 1 (through our depth stage)
    kSiteMirror,        // barrierHook: a transition mirrored to slice 1
    kSiteSliceFill,     // fill_slice1: a stale slice 1 filled from its lineage's (copy or resolve)
    kSiteLiveMirror,    // live_mirror_copy: the live region stretched into the game's mirror copy
    kSites
};
const char* const kSiteNames[kSites] = {
    "slice copy", "slice resolve",     "narrowed CopyResource", "debug copy", "veil resample",    "remade view",
    "hand-back",  "hand-back texture", "slice probe",           "focus copy", "mirrored barrier", "slice fill",
    "live mirror"};
// (the ghost probe's audit of our slice-0 writes: the sites above, then our clears that write a room whole on purpose)
enum AuditSite : int { kAuditRectWhole = kSites, kAuditDsvWhole, kAuditUavWhole, kAuditWholeClear, kAuditSites };
const char* const kAuditNames[static_cast<int>(kAuditSites) - static_cast<int>(kSites)] = {
    "the game's rect clear of a flags room made whole", "a flags depth room's rect clear made whole (the fix key)",
    "a flags room's UAV rect clear made whole (the fix key)", "a flags room's whole clear (the fix key)"};
extern std::atomic<bool> siteSaid[kSites];
extern std::atomic<uint64_t> validateTicks, validated, validateRefused;
bool is_typeless(DXGI_FORMAT f);
inline bool refused(Site site, const char* why, const char* what) {
    validated.fetch_add(1, std::memory_order_relaxed);
    if (!why) return false;
    validateRefused.fetch_add(1, std::memory_order_relaxed);
    if (!siteSaid[site].exchange(true))
        logf("d3d12 multiview: validate: %s refused (%s): %s; not issued (later refusals here counted, not logged)",
             kSiteNames[site], why, what);
    return true;
}
// The ghost probe's audit of our writes to slice 0 of a room (each copy, resolve and UAV view of ours passes here before
// it is issued; below): `sub` the subresource written, UINT_MAX a UAV view (`array`, `first`, `n`: its slices).
extern std::atomic<bool> ghostProbeOn;
void slice0_audit(int site, ID3D12Resource* r, UINT sub, bool viewHasDesc = false, bool array = false, UINT first = 0,
                  UINT n = 0);
bool safe_copy(Site site, const D3D12_TEXTURE_COPY_LOCATION& dst, UINT x, UINT y, UINT z,
               const D3D12_TEXTURE_COPY_LOCATION& src, const D3D12_BOX* box);
bool safe_resolve(Site site, ID3D12Resource* dst, UINT dstSub, ID3D12Resource* src, UINT srcSub, DXGI_FORMAT f);
bool safe_srv(Site site, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v);
bool safe_uav(Site site, ID3D12Resource* r, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v);
bool safe_barriers(Site site, const D3D12_RESOURCE_BARRIER* b, size_t n);
extern SRWLOCK memoryLock;
extern ComPtr<IDXGIAdapter3> memoryAdapter;
extern HANDLE budgetEvent;
extern std::atomic<uint64_t> vramTestUsage, vramTestBudget;
extern std::atomic<uint64_t> vramRefused;
extern std::atomic<uint64_t> vramMade[16];
extern VramGuard vramGuard;
extern double vramRestoreMs;

enum VramWhat : uint32_t {
    kVramRoom,
    kVramVeil,
    kVramHand,
    kVramProbe,
    kVramDebugRaw,
    kVramDebugImage,
    kVramDepthStage,
    kVramTail,
    kVramFinal,
    kVramArgRing,
    kVramAa,
    kVramMask,
    kVramDisplayTail,
    kVramCull,
    kVramFramegen,
    kVramLiveMirror
};
constexpr const char* kVramNames[] = {"a room texture's second slice",
                                      "a veil texture",
                                      "a hand-back texture",
                                      "the slice probe's buffers",
                                      "the focus image's copy",
                                      "the focus image",
                                      "a depth stage (DLSS copy)",
                                      "the heap tail",
                                      "the final pass's texture",
                                      "the ExecuteIndirect argument ring",
                                      "a focus AA texture",
                                      "a focus screen mask texture",
                                      "a display tail texture",
                                      "focus culling's buffers",
                                      "a frame generation input texture",
                                      "the live mirror's textures"};

// Bytes of ours let go (or a creation that failed): out of the count, never below 0 (what was made with the guard off
// was never counted).
inline void vram_unmade(uint32_t what, uint64_t bytes) {
    uint64_t have = vramMade[what].load(std::memory_order_relaxed);
    while (!vramMade[what].compare_exchange_weak(have, vram_less(have, bytes), std::memory_order_relaxed)) {
    }
}
bool memory_info(ID3D12Device* d, DXGI_QUERY_VIDEO_MEMORY_INFO& local);
// A texture of ours that vram_room_for booked `bytes` of `what` for: counted while it is alive (D3D12 releases an object
// of ours held in its private data when it destroys it, which takes the bytes out), however it is let go (buried,
// reset, replaced, the session's end). Null (not made): the booking taken out now.
void vram_alive(ID3D12Resource* r, VramWhat what, uint64_t bytes);
// Tests: the bytes counted for `what` now.
uint64_t vram_counted(VramWhat what);

// The bytes `desc` takes on `d` (0 when the device can't size it: D3D12 then decides).
inline uint64_t alloc_bytes(ID3D12Device* d, const D3D12_RESOURCE_DESC& desc) {
    const uint64_t b = d ? d->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes : 0;
    return b == UINT64_MAX ? 0 : b;
}
extern std::atomic<uint64_t> vramPast;
extern std::atomic<bool> vramShedAsked;
uint64_t cull_shed(bool on);             // (below)
extern std::atomic<bool> focusImageOldRule;
bool vram_room_for(ID3D12Device* d, uint64_t extra, VramWhat what, bool* past = nullptr);

}  // namespace impl
}  // namespace simqvfr::mv12
