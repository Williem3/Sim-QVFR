// What other files use from instance_doubling.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/post_chain.h"

namespace simqvfr::mv12 {
namespace impl {

using SignatureFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*,
                                                ID3D12RootSignature*, REFIID, void**);
extern SignatureFn signatureOriginal;
extern std::unordered_map<ID3D12CommandSignature*, IndirectLayout> signatures;
HRESULT STDMETHODCALLTYPE signatureHook(ID3D12Device* d, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                        ID3D12RootSignature* root, REFIID riid, void** out);

// Our argument ring (a buffer of ours in 256-byte blocks, freed by our fence as the heap tail's slots are) and the
// compute pass that copies a game's arguments into it with each InstanceCount doubled (kArgDoubleCs).
struct ArgRing {
    std::mutex setupLock;
    std::atomic<bool> ready{false};
    bool tried = false;       // (the pass: made once)
    uint64_t guardFrame = 0;  // (the buffer: the memory guard asked again 120 frames after a refusal)
    ComPtr<ID3D12Resource> buffer;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    std::shared_ptr<HeapRec> ring;  // (only its DescriptorRing: one slot a block)
};
extern ArgRing argRing;
constexpr uint32_t kArgBlocks = 262144;               // 64 MB: the stereo ExecuteIndirects of the frames in flight
// Our ring back in COMMON as a list closes (the next list, maybe in the same submission, starts from COMMON).
inline void arg_ring_close(List* l, ListState& s) {
    if (s.argRingState == D3D12_RESOURCE_STATE_COMMON || !argRing.buffer) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {argRing.buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s.argRingState,
                    D3D12_RESOURCE_STATE_COMMON};
    barrierOriginal(l, 1, &b);
    s.argRingState = D3D12_RESOURCE_STATE_COMMON;
}

// The batched copy (Options::eiBatch): its table ring (an upload buffer of ours, mapped, in 256-byte blocks freed as
// the argument ring's are), its pass (kArgBatchCs) and the command signature of its indirect dispatch.
struct ArgBatchPass {
    std::mutex setupLock;
    std::atomic<bool> ready{false};
    bool tried = false;
    ComPtr<ID3D12Resource> table;
    uint8_t* mapped = nullptr;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandSignature> dispatch;
    std::shared_ptr<HeapRec> ring;
};
extern ArgBatchPass argBatch;
bool resample_veil(List* l, ListState& s, const ViewRec& rec, const Geometry& g, const std::shared_ptr<HeapRec>& heap,
                   PostVeil*& out, const char*& why, int& transient);
void note_post(ID3D12PipelineState* pso, bool dispatch, const char* why, const PassTally& t, const UINT (&groups)[3]);
extern std::unordered_set<uint64_t> refitSaid;
bool room_slice_view(const ViewRec& rec, D3D12_SHADER_RESOURCE_VIEW_DESC& v);

}  // namespace impl
}  // namespace simqvfr::mv12
