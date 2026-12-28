// What other files use from display_tail.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"

namespace simqvfr::mv12 {
namespace impl {

struct TailOurs {
    ComPtr<ID3D12Resource> tex;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;  // (written once when made: a list recording elsewhere may bind it)
    D3D12_RESOURCE_DESC made{};
    DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;  // the RTV's format
    uint64_t bytes = 0;
};
extern std::mutex tailOursLock;
extern std::unordered_map<const void*, TailOurs> tailOurs;
extern std::vector<std::pair<uint64_t, ComPtr<ID3D12DescriptorHeap>>> tailHeapGrave;
constexpr D3D12_RESOURCE_STATES kTailOursRest =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
ID3D12Resource* tail_ours_for(const Geometry& g, ID3D12Resource* game, DXGI_FORMAT rtvFormat,
                              D3D12_CPU_DESCRIPTOR_HANDLE* rtv, const char*& why);
// Ours for the game's texture `game` when one was made (a reader's swap), else null.
inline ID3D12Resource* tail_ours_of(const void* game) {
    std::lock_guard<std::mutex> lock(tailOursLock);
    const auto it = tailOurs.find(game);
    return it != tailOurs.end() ? it->second.tex.Get() : nullptr;
}
extern std::atomic<bool> tailOursOff;
const char* final_tail(ID3D12Resource* const* reads, const DXGI_FORMAT* formats, uint32_t n, bool& liveOut);
void note_path(ID3D12PipelineState* pso);
// Whether a draw into `targets` is a pass of the display tail (made again on slice 1 with the chain off).
inline bool tail_pass(ID3D12Resource* const* targets, uint32_t n) {
    std::lock_guard<std::mutex> lock(post.tailLock);
    if (post.tailRooms.empty() || post.tailFrame + 2 < frames.load(std::memory_order_relaxed)) return false;
    for (uint32_t i = 0; i < n; ++i)
        if (std::find(post.tailRooms.begin(), post.tailRooms.end(), targets[i]) != post.tailRooms.end()) return true;
    return false;
}
// Whether the display tail holds anything now (a dispatch is then looked at for a write of one).
inline bool tail_any() {
    std::lock_guard<std::mutex> lock(post.tailLock);
    return !post.tailRooms.empty() && post.tailFrame + 2 >= frames.load(std::memory_order_relaxed);
}
inline void tail_drawn(ID3D12Resource* const* targets, uint32_t n) {
    std::lock_guard<std::mutex> lock(post.tailLock);
    for (uint32_t i = 0; i < n; ++i)
        if (std::find(post.tailRooms.begin(), post.tailRooms.end(), targets[i]) != post.tailRooms.end())
            post.tailDrawn[targets[i]] = frames.load(std::memory_order_relaxed);
}
bool post_setup();
bool probe_setup();

inline bool uav_storable(DXGI_FORMAT f) {  // (under post.lock)
    if (const auto it = post.uavStore.find(static_cast<int>(f)); it != post.uavStore.end()) return it->second;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{f};
    const bool ok = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
                    (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    post.uavStore[static_cast<int>(f)] = ok;
    return ok;
}
void restore_compute(List* l, const ListState& s);

}  // namespace impl
}  // namespace simqvfr::mv12
