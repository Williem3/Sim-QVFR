// ACE's command signatures, followed from their creation (recon: ace/amd-device-hung).
// Always on: the CreateCommandSignature hook notes which signatures run compute work (signature_runs_compute), so the
// focus replays leave ACE's indirect dispatches out. Nothing else, no log line per signature.
// Only with [experiment] dred=1 or replay_op_census=1 (amd_diag_on), the "ace amd diag:" lines: each signature's
// layout, the buffers made (their creation hooks are installed only then), what our replay's first ExecuteIndirect
// reads, the regions behind ACE's root 0 / root 1 constant buffer addresses, each compute op left out, the op census of
// the replayed lists (replay_op_census) and their DRED op tables (dred=1).
#include "replay_internal.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <cinttypes>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../engine/code_patch.h"
#include "../../engine/shader_dump.h"
#include "../../log.h"
#include "fingerprint_gate.h"
#include "indirect_kind.h"

extern "C" size_t simqvfr_slot_CreateCommandSignature(void);
extern "C" size_t simqvfr_slot_CreateCommittedResource(void);
extern "C" size_t simqvfr_slot_CreatePlacedResource(void);
extern "C" size_t simqvfr_slot_CreateCommittedResource1(void);
extern "C" size_t simqvfr_slot_CreateCommittedResource2(void);
extern "C" size_t simqvfr_slot_CreatePlacedResource1(void);
extern "C" size_t simqvfr_slot_CreateCommittedResource3(void);
extern "C" size_t simqvfr_slot_CreatePlacedResource2(void);

namespace simqvfr::replay_detail {
namespace {

struct Signature {
    UINT stride = 0, nodeMask = 0;
    ID3D12RootSignature* root = nullptr;  // (identity only: never called)
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> args;
    bool logged = false;
};
SRWLOCK sigLock = SRWLOCK_INIT;
std::unordered_map<ID3D12CommandSignature*, Signature> signatures;
std::atomic<int> signaturesLogged{0};
constexpr int kMaxSignaturesLogged = 32;
std::atomic<int> signaturesMadeLogged{0};
constexpr int kMaxSignaturesMadeLogged = 64;

// The command signatures whose work is compute (ace_indirect::runs_compute): few (ACE's AMD legacy instance dispatch),
// so a short lock-free list each replayed ExecuteIndirect reads. Written under sigLock only.
constexpr int kMaxComputeSignatures = 32;
std::atomic<ID3D12CommandSignature*> computeSignatures[kMaxComputeSignatures] = {};
std::atomic<int> computeSignatureCount{0};

void note_compute_signature(ID3D12CommandSignature* sig, bool compute) {
    const int n = computeSignatureCount.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i)
        if (computeSignatures[i].load(std::memory_order_relaxed) == sig) {
            if (!compute)  // an address made again, now for draws
                computeSignatures[i].store(nullptr, std::memory_order_release);
            return;
        }
    if (!compute)
        return;
    for (int i = 0; i < n; ++i) {
        ID3D12CommandSignature* none = nullptr;
        if (computeSignatures[i].compare_exchange_strong(none, sig, std::memory_order_release))
            return;
    }
    if (n < kMaxComputeSignatures) {
        computeSignatures[n].store(sig, std::memory_order_release);
        computeSignatureCount.store(n + 1, std::memory_order_release);
        return;
    }
    static std::atomic<bool> said{false};
    if (!said.exchange(true))
        logf("replay: more than %d compute command signatures: command signature 0x%p not followed, its indirect "
             "dispatches stay in the focus replays",
             kMaxComputeSignatures, static_cast<void*>(sig));
}

// Buffers as ACE made them, by GPU address. No reference is held: an entry may outlive its buffer, so a lookup takes
// the newest buffer made over the address (a freed one's range is most likely reused by a later creation).
struct Buffer {
    UINT64 width = 0;
    uint64_t seq = 0;
    int heap = 0;  // D3D12_HEAP_TYPE, 0 unknown
    const char* how = "";
};
SRWLOCK bufLock = SRWLOCK_INIT;
std::map<D3D12_GPU_VIRTUAL_ADDRESS, Buffer> buffers;
uint64_t bufferSeq = 0;

using CreateSigFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*,
                                                REFIID, void**);
using CommittedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                const D3D12_CLEAR_VALUE*, REFIID, void**);
using PlacedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
                                             D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using Committed1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID,
                                                 void**);
using Committed2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID,
                                                 void**);
using Placed1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*,
                                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using Committed3Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32,
                                                 const DXGI_FORMAT*, REFIID, void**);
using Placed2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*,
                                              D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, UINT32, const DXGI_FORMAT*,
                                              REFIID, void**);
CreateSigFn createSigOriginal = nullptr;
CommittedFn committedOriginal = nullptr;
PlacedFn placedOriginal = nullptr;
Committed1Fn committed1Original = nullptr;
Committed2Fn committed2Original = nullptr;
Placed1Fn placed1Original = nullptr;
Committed3Fn committed3Original = nullptr;
Placed2Fn placed2Original = nullptr;
bool hooked = false;     // the CreateCommandSignature hook (the fix's): installed
bool diagHooks = false;  // dred=1 or replay_op_census=1 at instance creation: layouts kept, buffers followed

std::string args_text(const std::vector<D3D12_INDIRECT_ARGUMENT_DESC>& args);  // (below)

HRESULT STDMETHODCALLTYPE createSigHook(ID3D12Device* d, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                        ID3D12RootSignature* root, REFIID riid, void** out) {
    const HRESULT hr = createSigOriginal(d, desc, root, riid, out);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12CommandSignature)) {
        const bool compute =
            ace_indirect::runs_compute(desc->pArgumentDescs, desc->pArgumentDescs ? desc->NumArgumentDescs : 0);
        auto* const made = static_cast<ID3D12CommandSignature*>(*out);
        AcquireSRWLockExclusive(&sigLock);
        note_compute_signature(made, compute);
        if (diagHooks) {
            Signature s;
            s.stride = desc->ByteStride;
            s.nodeMask = desc->NodeMask;
            s.root = root;
            if (desc->pArgumentDescs)
                s.args.assign(desc->pArgumentDescs, desc->pArgumentDescs + desc->NumArgumentDescs);
            signatures[made] = std::move(s);  // (an address made again: the new one)
        }
        ReleaseSRWLockExclusive(&sigLock);
        if (diagHooks && signaturesMadeLogged.fetch_add(1, std::memory_order_relaxed) < kMaxSignaturesMadeLogged) {
            const std::vector<D3D12_INDIRECT_ARGUMENT_DESC> args(
                desc->pArgumentDescs, desc->pArgumentDescs + (desc->pArgumentDescs ? desc->NumArgumentDescs : 0));
            logf("ace amd diag: command signature 0x%p made: stride %u, %u args: %s; root signature %s%s", *out,
                 desc->ByteStride, desc->NumArgumentDescs, args_text(args).c_str(), root ? "passed" : "none",
                 compute ? " (compute: left out of the focus replays)" : "");
        }
    }
    return hr;
}

// Desc1 starts with every D3D12_RESOURCE_DESC field: the prefix is read as one.
void note_buffer(const D3D12_RESOURCE_DESC* desc, HRESULT hr, void** out, int heap, const char* how) {
    if (FAILED(hr) || !desc || !out || !*out || desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        return;
    Microsoft::WRL::ComPtr<ID3D12Resource> r;
    if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&r))))
        return;
    const D3D12_GPU_VIRTUAL_ADDRESS va = r->GetGPUVirtualAddress();
    if (!va)
        return;
    AcquireSRWLockExclusive(&bufLock);
    buffers[va] = {desc->Width, ++bufferSeq, heap, how};
    ReleaseSRWLockExclusive(&bufLock);
}
int heap_type(ID3D12Heap* heap) {
    return heap ? static_cast<int>(heap->GetDesc().Properties.Type) : 0;
}

HRESULT STDMETHODCALLTYPE committedHook(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                        const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                        const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    const HRESULT hr = committedOriginal(d, hp, hf, desc, s, cv, riid, out);
    note_buffer(desc, hr, out, hp ? static_cast<int>(hp->Type) : 0, "committed");
    if (SUCCEEDED(hr) && out) shader_dump_target("committed", *out, desc, nullptr, 0);
    return hr;
}
HRESULT STDMETHODCALLTYPE placedHook(ID3D12Device* d, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
                                     D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    const HRESULT hr = placedOriginal(d, heap, offset, desc, s, cv, riid, out);
    if (SUCCEEDED(hr) && desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        note_buffer(desc, hr, out, heap_type(heap), "placed");
    if (SUCCEEDED(hr) && out) shader_dump_target("placed", *out, desc, heap, offset);
    return hr;
}
HRESULT STDMETHODCALLTYPE committed1Hook(ID3D12Device4* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out) {
    const HRESULT hr = committed1Original(d, hp, hf, desc, s, cv, ps, riid, out);
    note_buffer(desc, hr, out, hp ? static_cast<int>(hp->Type) : 0, "committed");
    if (SUCCEEDED(hr) && out) shader_dump_target("committed1", *out, desc, nullptr, 0);
    return hr;
}
HRESULT STDMETHODCALLTYPE committed2Hook(ID3D12Device8* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out) {
    const HRESULT hr = committed2Original(d, hp, hf, desc, s, cv, ps, riid, out);
    note_buffer(reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), hr, out, hp ? static_cast<int>(hp->Type) : 0,
                "committed");
    if (SUCCEEDED(hr) && out)
        shader_dump_target("committed2", *out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), nullptr, 0);
    return hr;
}
HRESULT STDMETHODCALLTYPE placed1Hook(ID3D12Device8* d, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC1* desc,
                                      D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    const HRESULT hr = placed1Original(d, heap, offset, desc, s, cv, riid, out);
    if (SUCCEEDED(hr) && desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        note_buffer(reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), hr, out, heap_type(heap), "placed");
    if (SUCCEEDED(hr) && out)
        shader_dump_target("placed1", *out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), heap, offset);
    return hr;
}
HRESULT STDMETHODCALLTYPE committed3Hook(ID3D12Device10* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nf,
                                         const DXGI_FORMAT* formats, REFIID riid, void** out) {
    const HRESULT hr = committed3Original(d, hp, hf, desc, layout, cv, ps, nf, formats, riid, out);
    note_buffer(reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), hr, out, hp ? static_cast<int>(hp->Type) : 0,
                "committed");
    if (SUCCEEDED(hr) && out)
        shader_dump_target("committed3", *out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), nullptr, 0);
    return hr;
}
HRESULT STDMETHODCALLTYPE placed2Hook(ID3D12Device10* d, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC1* desc,
                                      D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* cv, UINT32 nf,
                                      const DXGI_FORMAT* formats, REFIID riid, void** out) {
    const HRESULT hr = placed2Original(d, heap, offset, desc, layout, cv, nf, formats, riid, out);
    if (SUCCEEDED(hr) && desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        note_buffer(reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), hr, out, heap_type(heap), "placed");
    if (SUCCEEDED(hr) && out)
        shader_dump_target("placed2", *out, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), heap, offset);
    return hr;
}

const char* arg_name(D3D12_INDIRECT_ARGUMENT_TYPE t) {
    switch (t) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: return "DRAW";
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: return "DRAW_INDEXED";
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: return "DISPATCH";
    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: return "VERTEX_BUFFER_VIEW";
    case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: return "INDEX_BUFFER_VIEW";
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: return "CONSTANT";
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: return "CONSTANT_BUFFER_VIEW";
    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW: return "SHADER_RESOURCE_VIEW";
    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: return "UNORDERED_ACCESS_VIEW";
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: return "DISPATCH_RAYS";
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: return "DISPATCH_MESH";
    default: return "UNKNOWN";
    }
}
std::string arg_text(const D3D12_INDIRECT_ARGUMENT_DESC& a) {
    char t[160];
    switch (a.Type) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
        std::snprintf(t, sizeof(t), "VERTEX_BUFFER_VIEW slot %u", a.VertexBuffer.Slot);
        break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        std::snprintf(t, sizeof(t), "CONSTANT root %u dest offset %u x%u", a.Constant.RootParameterIndex,
                      a.Constant.DestOffsetIn32BitValues, a.Constant.Num32BitValuesToSet);
        break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
        std::snprintf(t, sizeof(t), "CONSTANT_BUFFER_VIEW root %u", a.ConstantBufferView.RootParameterIndex);
        break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
        std::snprintf(t, sizeof(t), "SHADER_RESOURCE_VIEW root %u", a.ShaderResourceView.RootParameterIndex);
        break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
        std::snprintf(t, sizeof(t), "UNORDERED_ACCESS_VIEW root %u", a.UnorderedAccessView.RootParameterIndex);
        break;
    default:
        std::snprintf(t, sizeof(t), "%s", arg_name(a.Type));
        break;
    }
    return t;
}
std::string args_text(const std::vector<D3D12_INDIRECT_ARGUMENT_DESC>& args) {
    std::string text;
    for (size_t i = 0; i < args.size(); ++i) text += (i ? "; " : "") + arg_text(args[i]);
    return text.empty() ? "none" : text;
}
std::string buffer_text(ID3D12Resource* r) {
    if (!r)
        return "none";
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    char t[256];
    std::snprintf(t, sizeof(t), "'%s' %llu B at 0x%llx", debug_name(r).c_str(), static_cast<unsigned long long>(d.Width),
                  static_cast<unsigned long long>(r->GetGPUVirtualAddress()));
    return t;
}
const char* heap_name(int h) {
    switch (h) {
    case D3D12_HEAP_TYPE_DEFAULT: return "default";
    case D3D12_HEAP_TYPE_UPLOAD: return "upload";
    case D3D12_HEAP_TYPE_READBACK: return "readback";
    case D3D12_HEAP_TYPE_CUSTOM: return "custom";
    case 5: return "GPU upload";  // D3D12_HEAP_TYPE_GPU_UPLOAD (newer SDKs)
    default: return "unknown";
    }
}

// The region behind a root CBV address: the newest buffer made over it, and a game CBV at that address if one was made.
void log_root_region(const char* what, UINT root, D3D12_GPU_VIRTUAL_ADDRESS va, UINT ours, size_t distinct) {
    bool found = false;
    D3D12_GPU_VIRTUAL_ADDRESS start = 0;
    Buffer b;
    AcquireSRWLockShared(&bufLock);
    auto it = buffers.upper_bound(va);
    for (int walked = 0; it != buffers.begin() && walked < 256; ++walked) {
        --it;
        if (va < it->first + it->second.width && (!found || it->second.seq > b.seq)) {
            found = true;
            start = it->first;
            b = it->second;
        }
    }
    const size_t known = buffers.size();
    ReleaseSRWLockShared(&bufLock);
    UINT cbvSize = 0;
    AcquireSRWLockShared(&focus.cbvLock);
    for (const auto& [handle, desc] : focus.cbvInfo)
        if (desc.BufferLocation == va && desc.SizeInBytes > cbvSize)
            cbvSize = desc.SizeInBytes;
    ReleaseSRWLockShared(&focus.cbvLock);
    char cbv[96] = "no game CBV made at that address";
    if (cbvSize)
        std::snprintf(cbv, sizeof(cbv), "a game CBV made at that address is %u B", cbvSize);
    if (!found) {
        logf("ace amd diag: root-%u (%s) at 0x%llx: no buffer made over it since the hook (%zu buffers known); %s; we "
             "copy %u B (%u rows); %zu distinct addresses in this list",
             root, what, static_cast<unsigned long long>(va), known, cbv, ours, ours / 16, distinct);
        return;
    }
    const UINT64 offset = va - start, region = b.width - offset;
    logf("ace amd diag: root-%u (%s) at 0x%llx in a buffer of %llu B (from offset %llu: %llu B to its end; %s heap, "
         "%s); %s; we copy %u B (%u rows)%s; %zu distinct addresses in this list",
         root, what, static_cast<unsigned long long>(va), static_cast<unsigned long long>(b.width),
         static_cast<unsigned long long>(offset), static_cast<unsigned long long>(region), heap_name(b.heap), b.how, cbv,
         ours, ours / 16,
         region > ours ? "; region larger than our copy: rows past it read our slot's leftover"
         : region < ours ? "; region SMALLER than our copy: our copy reads past the buffer's end"
                         : "",
         distinct);
}

}  // namespace

void amd_diag_indirect(ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argsOffset,
                       ID3D12Resource* count, UINT64 countOffset, ID3D12RootSignature* root, const Stream& s,
                       const Substitution& sub) {
    if (!amd_diag_on())
        return;
    // The first ExecuteIndirect our replay emits: what it reads.
    static std::atomic<bool> firstSaid{false};
    if (!firstSaid.exchange(true))
        logf("ace amd diag: first ExecuteIndirect of our replay: signature 0x%p, max %u, args %s (+%llu)%s, count %s "
             "(+%llu); root signature 0x%p (%s), in a %s list of %u draws",
             static_cast<void*>(sig), max, buffer_text(args).c_str(), static_cast<unsigned long long>(argsOffset),
             sub.argsTo && args == sub.argsTo ? " (focus culling's, in place of ACE's)" : "", buffer_text(count).c_str(),
             static_cast<unsigned long long>(countOffset), static_cast<void*>(root),
             ace_fingerprint_scene_root(root) ? "ACE's scene one" : "not the scene one", s.stereo ? "stereo" : "per-eye",
             s.draws);
    if (signaturesLogged.load(std::memory_order_relaxed) >= kMaxSignaturesLogged)
        return;
    std::string text;
    bool known = false, rootSig = false;
    ID3D12RootSignature* sigRoot = nullptr;
    AcquireSRWLockExclusive(&sigLock);
    auto it = signatures.find(sig);
    if (it != signatures.end()) {
        known = true;
        if (it->second.logged) {
            ReleaseSRWLockExclusive(&sigLock);
            return;
        }
        it->second.logged = true;
        const Signature& g = it->second;
        sigRoot = g.root;
        rootSig = g.root != nullptr;
        char head[160];
        std::snprintf(head, sizeof(head), "stride %u, node mask %u, %zu args:", g.stride, g.nodeMask, g.args.size());
        text = head;
        for (size_t i = 0; i < g.args.size(); ++i)
            text += " [" + std::to_string(i) + "] " + arg_text(g.args[i]) + (i + 1 < g.args.size() ? ";" : "");
    } else {
        signatures[sig].logged = true;  // (unknown: said once)
    }
    ReleaseSRWLockExclusive(&sigLock);
    signaturesLogged.fetch_add(1, std::memory_order_relaxed);
    if (!known) {
        logf("ace amd diag: command signature 0x%p: unknown (made before the hook); first used by our replay of a %s "
             "list of %u draws",
             static_cast<void*>(sig), s.stereo ? "stereo" : "per-eye", s.draws);
        return;
    }
    logf("ace amd diag: command signature 0x%p %s; root signature %s%s; first used by our replay of a %s list of %u "
         "draws",
         static_cast<void*>(sig), text.c_str(), rootSig ? "passed" : "none",
         rootSig ? (sigRoot == root ? " (the one bound)" : " (NOT the one bound)") : "", s.stereo ? "stereo" : "per-eye",
         s.draws);
}

void amd_diag_root_cbvs(const Stream& s, UINT passBytes, UINT frameBytes) {
    if (!amd_diag_on())
        return;
    static std::atomic<bool> passSaid{false}, frameSaid{false}, rootSaid{false};
    if (!s.passConstants.empty() && !passSaid.exchange(true))
        log_root_region("pass constants", 1, s.passConstants[0], passBytes, s.passConstants.size());
    if (!s.frameConstants.empty() && !frameSaid.exchange(true))
        log_root_region("frameData", 0, s.frameConstants[0], frameBytes, s.frameConstants.size());
    if (s.cbv1Root && !rootSaid.exchange(true)) {
        const std::string layout = ace_fingerprint_root_text(s.cbv1Root);
        logf("ace amd diag: root signature 0x%p (root 1's, %s):%s", static_cast<void*>(s.cbv1Root),
             ace_fingerprint_scene_root(s.cbv1Root) ? "ACE's scene one" : "not the scene one",
             layout.empty() ? " not read (made before the hook)" : layout.c_str());
    }
}

std::atomic<uint64_t> computeLeftOut{0};

CensusOp signature_census(ID3D12CommandSignature* sig) {
    CensusOp k = kCnIndirectUnknown;
    AcquireSRWLockShared(&sigLock);
    if (const auto it = signatures.find(sig); it != signatures.end() && !it->second.args.empty()) {
        k = kCnKinds;
        for (const D3D12_INDIRECT_ARGUMENT_DESC& a : it->second.args)
            if (a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
                a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS) {
                k = kCnIndirectCompute;
                break;
            } else if (a.Type != D3D12_INDIRECT_ARGUMENT_TYPE_DRAW &&
                       a.Type != D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) {
                k = kCnIndirectState;  // (a dispatch after it still wins)
            }
    }
    ReleaseSRWLockShared(&sigLock);
    return k;
}

std::string signature_text(ID3D12CommandSignature* sig) {
    std::string text = "unknown (made before the hook)";
    AcquireSRWLockShared(&sigLock);
    if (const auto it = signatures.find(sig); it != signatures.end() && !it->second.args.empty())
        text = args_text(it->second.args);
    ReleaseSRWLockShared(&sigLock);
    return text;
}

void amd_diag_left_out(ID3D12CommandSignature* sig, ID3D12Resource* args, const char* listName) {
    if (!amd_diag_on())
        return;
    static SRWLOCK lock = SRWLOCK_INIT;
    static std::vector<std::string> said;  // signature, args buffer and list, as logged (32 at most)
    char key[256];
    std::snprintf(key, sizeof(key), "%p|%p|%s", static_cast<void*>(sig), static_cast<void*>(args),
                  listName ? listName : "");
    AcquireSRWLockExclusive(&lock);
    const bool fresh = said.size() < 32 && std::find(said.begin(), said.end(), key) == said.end();
    if (fresh) said.emplace_back(key);
    ReleaseSRWLockExclusive(&lock);
    if (fresh)
        logf(
            "ace amd diag: compute op left out of a focus replay: ExecuteIndirect, command signature 0x%p (%s), args "
            "buffer %s, in ACE's list '%s'",
            static_cast<void*>(sig), signature_text(sig).c_str(),
            args ? ("'" + debug_name(args) + "'").c_str() : "none", listName ? listName : "unnamed");
}

namespace {
constexpr uint64_t kDiagFrames = 5;
std::atomic<uint64_t> diagFirstFrame{UINT64_MAX};
const char* const kCensusNames[kCnKinds] = {
    "SetComputeRootSignature (not recorded)",
    "SetComputeRoot* arguments (not recorded)",
    "Dispatch (not recorded: never replayed)",
    "DispatchMesh (not recorded)",
    "ExecuteBundle (not recorded)",
    "SetDescriptorHeaps naming other heaps mid-list (recorded; replayed on our mirror)",
    "BeginQuery/EndQuery (not recorded)",
    "ResolveQueryData (not recorded)",
    "ExecuteIndirect of a compute signature (left out of the replays)",
    "ExecuteIndirect whose signature sets root arguments or buffer views (replayed as is)",
    "ExecuteIndirect of a signature made before the hook (replayed as is)",
    "ClearUnorderedAccessView* (not recorded)",
    "ClearRenderTargetView (not recorded)",
    "ClearDepthStencilView (not recorded)",
    "CopyBufferRegion/CopyTextureRegion/CopyResource (not recorded)",
    "ResolveSubresource (not recorded)",
    "ResourceBarrier calls (not recorded: our twins keep their own states)",
    "SetMarker (not recorded)",
    "BeginEvent (not recorded)",
    "SetGraphicsRootUnorderedAccessView (not recorded)",
    "SetPredication (not recorded)"};
}  // namespace

bool amd_diag_first_frames(uint64_t frame) {
    uint64_t first = diagFirstFrame.load(std::memory_order_relaxed);
    if (first == UINT64_MAX) {
        diagFirstFrame.compare_exchange_strong(first, frame);
        first = diagFirstFrame.load();
    }
    return frame >= first && frame < first + kDiagFrames;
}

void amd_diag_census(const Stream& s, const char* listName, bool mono, uint64_t frame) {
    static SRWLOCK lock = SRWLOCK_INIT;
    static std::vector<std::string> said;  // kind|list, as logged
    static int lines = 0;
    for (int k = 0; k < kCnKinds; ++k) {
        if (!s.opCount[k]) continue;
        const std::string key = std::to_string(k) + "|" + (listName ? listName : "");
        AcquireSRWLockExclusive(&lock);
        const bool fresh = lines < 256 && std::find(said.begin(), said.end(), key) == said.end();
        if (fresh) {
            said.push_back(key);
            ++lines;
        }
        ReleaseSRWLockExclusive(&lock);
        if (fresh)
            logf("ace amd diag: op census: '%s' (%s, %u draws, frame %llu): %u x %s", listName ? listName : "unnamed",
                 mono ? "per-eye" : "stereo", s.draws, static_cast<unsigned long long>(frame), s.opCount[k],
                 kCensusNames[k]);
    }
}

void amd_diag_op_table(const char* listName, bool mono, uint64_t frame, List* ours, uint32_t setupMarkers,
                       const std::vector<dred_ops::Entry>& table) {
    static SRWLOCK lock = SRWLOCK_INIT;
    static std::map<std::string, size_t>
        last;  // the list's table as last logged (a hash): an unchanged one isn't again
    static int lines = 0;
    std::vector<std::string> text = dred_ops::table_lines(table, 900, 8);
    size_t hash = std::hash<size_t>{}(setupMarkers);
    for (const std::string& t : text) hash = hash * 31 + std::hash<std::string>{}(t);
    const std::string name = (listName ? listName : "unnamed") + std::string(mono ? " (per-eye)" : "");
    AcquireSRWLockExclusive(&lock);
    const auto it = last.find(name);
    const bool fresh = lines < 400 && (it == last.end() || it->second != hash);
    if (fresh) {
        last[name] = hash;
        lines += static_cast<int>(text.size()) + 1;
    }
    ReleaseSRWLockExclusive(&lock);
    if (!fresh) return;
    logf(
        "ace amd diag: replay ops of '%s' (frame %llu, our list 0x%p 'Sim-QVFR focus replay'): SetMarkers #0-#%u are "
        "our "
        "setup (the step's name, ACE's list name, sky copies; then our constants Dispatches and a ResourceBarrier, no "
        "markers); from #%u each marker is put right before the op it names (%zu items):",
        name.c_str(), static_cast<unsigned long long>(frame), static_cast<void*>(ours),
        setupMarkers ? setupMarkers - 1 : 0, setupMarkers, table.size());
    for (size_t i = 0; i < text.size(); ++i)
        logf("ace amd diag: replay ops of '%s' [%zu/%zu]: %s", name.c_str(), i + 1, text.size(), text[i].c_str());
}

bool signature_runs_compute(ID3D12CommandSignature* sig) {
    if (!hooked) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            logf("replay: command signatures not followed (their creation hook is not installed): every indirect call "
                 "is replayed as recorded, a compute one too");
        return false;
    }
    const int n = computeSignatureCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (computeSignatures[i].load(std::memory_order_acquire) == sig)
            return true;
    return false;
}

}  // namespace simqvfr::replay_detail

namespace simqvfr {

void ace_amd_diag_early_hooks(bool diag) {
    using replay_detail::hooked;
    if (hooked)
        return;
    // The loaded one, else only System32's (never a d3d12.dll planted beside the game or on the search path).
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12)
        d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto create = d3d12 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> d;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)))) {
        log_line("replay: no early D3D12 device: command signatures are not followed (ACE's indirect dispatches stay "
                 "in the focus replays)");
        return;
    }
    using namespace replay_detail;
    void** table = *reinterpret_cast<void***>(d.Get());
    // The fix's hook, always: which command signatures run compute work.
    hooked = vtable_hook(table, simqvfr_slot_CreateCommandSignature(), &createSigHook, &createSigOriginal);
    // [experiment] shader_dump's census of render/depth targets rides on the same creation hooks.
    diagHooks = hooked && (diag || shader_dump_on());
    logf("replay: command signature creation hook %s at instance creation (compute signatures left out of the focus "
         "replays)",
         hooked ? "installed" : "FAILED");
    if (!diagHooks)
        return;
    // The diagnostics' buffer hooks (dred=1, replay_op_census=1 or shader_dump=1 only): every buffer ACE makes, by GPU
    // address (and, with shader_dump, every render/depth target).
    bool ok = vtable_hook(table, simqvfr_slot_CreateCommittedResource(), &committedHook, &committedOriginal) &&
              vtable_hook(table, simqvfr_slot_CreatePlacedResource(), &placedHook, &placedOriginal);
    // Newer interfaces on the same object: their methods extend the device's single vtable.
    Microsoft::WRL::ComPtr<ID3D12Device4> d4;
    Microsoft::WRL::ComPtr<ID3D12Device8> d8;
    Microsoft::WRL::ComPtr<ID3D12Device10> d10;
    if (ok && SUCCEEDED(d.As(&d4)))
        ok = vtable_hook(*reinterpret_cast<void***>(d4.Get()), simqvfr_slot_CreateCommittedResource1(), &committed1Hook,
                         &committed1Original);
    if (ok && SUCCEEDED(d.As(&d8)))
        ok = vtable_hook(*reinterpret_cast<void***>(d8.Get()), simqvfr_slot_CreateCommittedResource2(), &committed2Hook,
                         &committed2Original) &&
             vtable_hook(*reinterpret_cast<void***>(d8.Get()), simqvfr_slot_CreatePlacedResource1(), &placed1Hook,
                         &placed1Original);
    if (ok && SUCCEEDED(d.As(&d10)))
        ok = vtable_hook(*reinterpret_cast<void***>(d10.Get()), simqvfr_slot_CreateCommittedResource3(), &committed3Hook,
                         &committed3Original) &&
             vtable_hook(*reinterpret_cast<void***>(d10.Get()), simqvfr_slot_CreatePlacedResource2(), &placed2Hook,
                         &placed2Original);
    logf("ace amd diag: buffer creation hooks %s at instance creation (device4/8/10 %d/%d/%d)",
         ok ? "installed" : "FAILED", d4 ? 1 : 0, d8 ? 1 : 0, d10 ? 1 : 0);
}

}  // namespace simqvfr
