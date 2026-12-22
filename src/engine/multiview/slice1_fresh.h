// What other files use from slice1_fresh.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/screen_masks.h"

namespace simqvfr::mv12 {
namespace impl {

bool closed_state(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out);
std::string pipeline_text(const void* pso);
extern std::unordered_map<uint64_t, uint64_t> chainSaid;
extern std::unordered_set<uint64_t> fillSaid;
bool fresh_read(List* l, ListState& s, ID3D12Resource* r, const PassGraph::Stale& pass);
void note_single(ID3D12PipelineState* pso, ID3D12Resource* output, bool dispatch, const char* why, bool feeds = false);
bool remake_descriptor(const ViewRec& rec, uint32_t id, HeapRec& heap, UINT index, SIZE_T dst, PostVeil* veil,
                       ID3D12Resource* hand, const char*& why, ID3D12Resource* scene = nullptr,
                       ID3D12Resource* sceneInput = nullptr);

struct Lineage {
    ID3D12Resource* room = nullptr;
    int how = 0;
};
extern SRWLOCK lineageLock;
extern std::unordered_map<ID3D12Resource*, Lineage> lineage;
inline void note_lineage(ID3D12Resource* made, ID3D12Resource* room, int how) {
    AcquireSRWLockExclusive(&lineageLock);
    Lineage& l = lineage[made];
    const bool changed = l.room != room || l.how != how;
    l = {room, how};
    ReleaseSRWLockExclusive(&lineageLock);
    if (changed && say(kSayLineage, 16))
        logf("d3d12 multiview: dlss: texture %p traced to room texture %p (%s)", static_cast<void*>(made),
             static_cast<void*>(room), how == 2 ? "copied from it" : "made by a pass that read it");
}

struct HandBack {
    ID3D12Resource* gameOutput = nullptr;  // (identity only)
    int eye = 0;
    ComPtr<ID3D12Resource> ours;
    D3D12_RESOURCE_STATES oursState = D3D12_RESOURCE_STATE_COMMON;
    uint64_t frame = 0;
};
extern std::mutex handLock;
extern std::vector<HandBack> pendingHands;
extern std::atomic<uint32_t> pendingCount;
inline bool hand_pending(ID3D12Resource* output, int eye, HandBack& out) {
    if (!pendingCount.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(handLock);
    for (const HandBack& h : pendingHands)
        if (h.gameOutput == output && h.eye == eye) return out = h, true;
    return false;
}
inline void hand_consumed(ID3D12Resource* output, int eye) {
    std::lock_guard<std::mutex> lock(handLock);
    for (auto it = pendingHands.begin(); it != pendingHands.end();)
        it = it->gameOutput == output && it->eye == eye ? pendingHands.erase(it) : std::next(it);
    pendingCount.store(static_cast<uint32_t>(pendingHands.size()));
}
bool write_focus(List* l, ID3D12Resource* room, D3D12_RESOURCE_STATES roomState, int eye, ID3D12Resource* ours,
                 D3D12_RESOURCE_STATES oursState);
ID3D12Resource* hand_texture(List* l, const HandBack& h, const char*& why);

}  // namespace impl
}  // namespace simqvfr::mv12
