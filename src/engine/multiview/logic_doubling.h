// The service's pure parts: a pipeline stream copied deep, and instance doubling. A part of d3d12_multiview_logic.h
// (include that one).
#pragma once

#include "logic_check.h"

namespace simqvfr::mv12 {

// ---- a pipeline stream, copied deep (the twin is made later, on our worker) ----

// The stream's bytes with every pointer it holds copied into `store` (input layout and its names, stream output,
// view instancing) and the cached blob dropped; the VS / PS subobjects' places noted so the twin's shaders go in.
// False with `why` on a subobject type it doesn't know (its size isn't known: nothing after it can be found).
struct StreamCopy {
    std::vector<uint8_t> bytes;
    std::vector<std::vector<uint8_t>> store;  // the copied arrays and strings (the stream points into them)
    size_t vsAt = SIZE_MAX, psAt = SIZE_MAX, layoutAt = SIZE_MAX, rootAt = SIZE_MAX;
    size_t csAt = SIZE_MAX;  // a compute stream's shader (the copy is refused: only noted, for its numthreads)
    size_t cachedBytes = 0;  // the game's cached blob, as given (the copy drops it)
    std::string why;
};

inline const void* keep(StreamCopy& c, const void* p, size_t size) {
    if (!p || !size) return nullptr;
    c.store.emplace_back(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + size);
    return c.store.back().data();
}

inline bool copy_layout(StreamCopy& c, D3D12_INPUT_LAYOUT_DESC& l) {
    if (!l.NumElements || !l.pInputElementDescs) return true;
    std::vector<D3D12_INPUT_ELEMENT_DESC> e(l.pInputElementDescs, l.pInputElementDescs + l.NumElements);
    for (auto& x : e)
        if (x.SemanticName)
            x.SemanticName = static_cast<const char*>(keep(c, x.SemanticName, std::strlen(x.SemanticName) + 1));
    l.pInputElementDescs = static_cast<const D3D12_INPUT_ELEMENT_DESC*>(keep(c, e.data(), e.size() * sizeof(e[0])));
    return true;
}

inline bool copy_stream(const void* stream, size_t total, StreamCopy& c) {
    c = {};
    if (!stream || !total) {
        c.why = "an empty stream";
        return false;
    }
    c.bytes.assign(static_cast<const uint8_t*>(stream), static_cast<const uint8_t*>(stream) + total);
    // (the store holds every copied array: reserve so no reallocation moves the vector of vectors' heads; each
    // element's own buffer never moves)
    c.store.reserve(256);
    auto up = [](size_t v, size_t a) { return (v + a - 1) / a * a; };
    size_t at = 0;
    uint8_t* p = c.bytes.data();
    while (at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= total) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        std::memcpy(&type, p + at, sizeof(type));
        size_t size = 0, align = 0;
        switch (type) {
#define SQ_SUB(t, T)                              \
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##t: \
        size = sizeof(T);                         \
        align = alignof(T);                       \
        break;
            SQ_SUB(ROOT_SIGNATURE, ID3D12RootSignature*)
            SQ_SUB(VS, D3D12_SHADER_BYTECODE)
            SQ_SUB(PS, D3D12_SHADER_BYTECODE) SQ_SUB(DS, D3D12_SHADER_BYTECODE) SQ_SUB(HS, D3D12_SHADER_BYTECODE)
                SQ_SUB(GS, D3D12_SHADER_BYTECODE) SQ_SUB(CS, D3D12_SHADER_BYTECODE) SQ_SUB(
                    STREAM_OUTPUT, D3D12_STREAM_OUTPUT_DESC) SQ_SUB(BLEND, D3D12_BLEND_DESC) SQ_SUB(SAMPLE_MASK, UINT)
                    SQ_SUB(RASTERIZER, D3D12_RASTERIZER_DESC) SQ_SUB(DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC)
                        SQ_SUB(INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC)
                            SQ_SUB(IB_STRIP_CUT_VALUE, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)
                                SQ_SUB(PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE)
                                    SQ_SUB(RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY)
                                        SQ_SUB(DEPTH_STENCIL_FORMAT, DXGI_FORMAT) SQ_SUB(SAMPLE_DESC, DXGI_SAMPLE_DESC)
                                            SQ_SUB(NODE_MASK, UINT) SQ_SUB(CACHED_PSO, D3D12_CACHED_PIPELINE_STATE)
                                                SQ_SUB(FLAGS, D3D12_PIPELINE_STATE_FLAGS)
                                                    SQ_SUB(DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1)
                                                        SQ_SUB(VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC)
                                                            SQ_SUB(AS, D3D12_SHADER_BYTECODE)
                                                                SQ_SUB(MS, D3D12_SHADER_BYTECODE)
                                                                    SQ_SUB(DEPTH_STENCIL2, D3D12_DEPTH_STENCIL_DESC2)
                                                                        SQ_SUB(RASTERIZER1, D3D12_RASTERIZER_DESC1)
                                                                            SQ_SUB(RASTERIZER2, D3D12_RASTERIZER_DESC2)
#undef SQ_SUB
                                                                                default : c.why =
                "a stream subobject of type " + std::to_string(static_cast<int>(type)) + " this build doesn't know";
            return false;
        }
        const size_t inner = up(at + sizeof(type), align);
        if (inner + size > total) {
            c.why = "a stream cut short";
            return false;
        }
        uint8_t* s = p + inner;
        switch (type) {
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
                c.vsAt = inner;
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
                c.psAt = inner;
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
                c.rootAt = inner;
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
                c.layoutAt = inner;
                D3D12_INPUT_LAYOUT_DESC l;
                std::memcpy(&l, s, sizeof(l));
                copy_layout(c, l);
                std::memcpy(s, &l, sizeof(l));
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
                D3D12_STREAM_OUTPUT_DESC so;
                std::memcpy(&so, s, sizeof(so));
                if (so.NumEntries) {
                    std::vector<D3D12_SO_DECLARATION_ENTRY> e(so.pSODeclaration, so.pSODeclaration + so.NumEntries);
                    for (auto& x : e)
                        if (x.SemanticName)
                            x.SemanticName =
                                static_cast<const char*>(keep(c, x.SemanticName, std::strlen(x.SemanticName) + 1));
                    so.pSODeclaration =
                        static_cast<const D3D12_SO_DECLARATION_ENTRY*>(keep(c, e.data(), e.size() * sizeof(e[0])));
                }
                so.pBufferStrides = static_cast<const UINT*>(keep(c, so.pBufferStrides, so.NumStrides * sizeof(UINT)));
                std::memcpy(s, &so, sizeof(so));
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
                D3D12_VIEW_INSTANCING_DESC vi;
                std::memcpy(&vi, s, sizeof(vi));
                vi.pViewInstanceLocations = static_cast<const D3D12_VIEW_INSTANCE_LOCATION*>(
                    keep(c, vi.pViewInstanceLocations, vi.ViewInstanceCount * sizeof(D3D12_VIEW_INSTANCE_LOCATION)));
                std::memcpy(s, &vi, sizeof(vi));
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: {
                D3D12_CACHED_PIPELINE_STATE given;
                std::memcpy(&given, s, sizeof(given));
                c.cachedBytes = given.CachedBlobSizeInBytes;
                const D3D12_CACHED_PIPELINE_STATE none{};
                std::memcpy(s, &none, sizeof(none));  // the game's cache holds its own pipeline, not the twin
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: {
                D3D12_SHADER_BYTECODE b;
                std::memcpy(&b, s, sizeof(b));
                if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) c.csAt = inner;
                if (b.pShaderBytecode && b.BytecodeLength) {
                    c.why = "a stage other than VS / PS";  // (only the vertex and pixel stages are rewritten)
                    return false;
                }
                break;
            }
            default:
                break;
        }
        at = up(inner + size, sizeof(void*));
    }
    if (c.vsAt == SIZE_MAX) {
        c.why = "no vertex shader";
        return false;
    }
    return true;
}

inline D3D12_SHADER_BYTECODE stream_shader(const StreamCopy& c, size_t at) {
    D3D12_SHADER_BYTECODE b{};
    if (at != SIZE_MAX) std::memcpy(&b, c.bytes.data() + at, sizeof(b));
    return b;
}
inline void set_stream_shader(StreamCopy& c, size_t at, const std::vector<uint8_t>& code) {
    const D3D12_SHADER_BYTECODE b{code.data(), code.size()};
    if (at != SIZE_MAX) std::memcpy(c.bytes.data() + at, &b, sizeof(b));
}

// A graphics desc as a stream (the twin is always made from a stream): the same subobjects.
inline std::vector<uint8_t> stream_of_desc(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
    std::vector<uint8_t> out;
    auto put = [&](D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t, const void* v, size_t size, size_t align) {
        auto up = [](size_t x, size_t a) { return (x + a - 1) / a * a; };
        size_t at = up(out.size(), sizeof(void*));
        const size_t inner = up(at + sizeof(t), align);
        out.resize(up(inner + size, sizeof(void*)), 0);
        std::memcpy(out.data() + at, &t, sizeof(t));
        std::memcpy(out.data() + inner, v, size);
    };
#define SQ_PUT(t, v) put(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##t, &(v), sizeof(v), alignof(decltype(v)))
    ID3D12RootSignature* root = d.pRootSignature;
    SQ_PUT(ROOT_SIGNATURE, root);
    SQ_PUT(VS, d.VS);
    if (d.PS.pShaderBytecode) SQ_PUT(PS, d.PS);
    if (d.DS.pShaderBytecode) SQ_PUT(DS, d.DS);
    if (d.HS.pShaderBytecode) SQ_PUT(HS, d.HS);
    if (d.GS.pShaderBytecode) SQ_PUT(GS, d.GS);
    if (d.StreamOutput.NumEntries) SQ_PUT(STREAM_OUTPUT, d.StreamOutput);
    SQ_PUT(BLEND, d.BlendState);
    SQ_PUT(SAMPLE_MASK, d.SampleMask);
    SQ_PUT(RASTERIZER, d.RasterizerState);
    SQ_PUT(DEPTH_STENCIL, d.DepthStencilState);
    SQ_PUT(INPUT_LAYOUT, d.InputLayout);
    SQ_PUT(IB_STRIP_CUT_VALUE, d.IBStripCutValue);
    SQ_PUT(PRIMITIVE_TOPOLOGY, d.PrimitiveTopologyType);
    D3D12_RT_FORMAT_ARRAY rts{};
    rts.NumRenderTargets = d.NumRenderTargets;
    std::memcpy(rts.RTFormats, d.RTVFormats, sizeof(rts.RTFormats));
    SQ_PUT(RENDER_TARGET_FORMATS, rts);
    SQ_PUT(DEPTH_STENCIL_FORMAT, d.DSVFormat);
    SQ_PUT(SAMPLE_DESC, d.SampleDesc);
    SQ_PUT(NODE_MASK, d.NodeMask);
    SQ_PUT(FLAGS, d.Flags);
#undef SQ_PUT
    return out;
}

// ---- instance doubling: one stereo draw fills all four views ----

// The twin's input layout: each per-instance element's step rate doubled, so the twin's instance id' (2 x the game's id
// + focus) fetches what the game's instance fetched: StartInstanceLocation + id' / (2 x rate) = Start + id / rate (D3D11.3
// functional spec 8.4.1: per-instance fetch starts at StartInstanceLocation and steps once every rate instances; 8.18:
// SV_InstanceID starts at 0, Start not in it). Rate 0 (never stepped) stays 0. False with `why`: a rate past UINT_MAX/2.
inline bool double_instance_steps(StreamCopy& c, uint32_t& doubled, std::string& why) {
    doubled = 0;
    if (c.layoutAt == SIZE_MAX) return true;
    D3D12_INPUT_LAYOUT_DESC l;
    std::memcpy(&l, c.bytes.data() + c.layoutAt, sizeof(l));
    if (!l.NumElements || !l.pInputElementDescs) return true;
    std::vector<D3D12_INPUT_ELEMENT_DESC> e(l.pInputElementDescs, l.pInputElementDescs + l.NumElements);
    for (D3D12_INPUT_ELEMENT_DESC& x : e) {
        if (x.InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA || !x.InstanceDataStepRate) continue;
        if (x.InstanceDataStepRate > UINT_MAX / 2) {
            why = "a per-instance element's step rate " + std::to_string(x.InstanceDataStepRate) + " can't be doubled";
            return false;
        }
        x.InstanceDataStepRate *= 2;
        ++doubled;
    }
    if (!doubled) return true;
    // (the names stay where copy_layout kept them: only the element array is copied again)
    l.pInputElementDescs = static_cast<const D3D12_INPUT_ELEMENT_DESC*>(keep(c, e.data(), e.size() * sizeof(e[0])));
    std::memcpy(c.bytes.data() + c.layoutAt, &l, sizeof(l));
    return true;
}

// A command signature's layout, as an ExecuteIndirect under a twin needs it: where each command's draw arguments are
// (DRAW and DRAW_INDEXED both keep InstanceCount at +4; StartInstanceLocation stays the game's), the bytes the command's
// arguments take and the stride between commands. kind 0: no draw argument (a dispatch, or a signature not seen).
// One binding a command signature's commands set before their draw (or dispatch): D3D12 leaves it reset after the
// ExecuteIndirect (a null view or buffer, constants 0), whatever the commands set.
enum IndirectSetWhat : uint8_t { kSetVb = 1, kSetIb, kSetConsts, kSetCbv, kSetSrv, kSetUav };
struct IndirectSet {
    uint8_t what = 0;   // IndirectSetWhat
    uint8_t index = 0;  // the root parameter, or the vertex buffer slot
    uint8_t first = 0;  // (constants) the first 32-bit value set, and how many
    uint8_t n = 0;
};
constexpr uint32_t kIndirectMostSets = 16;
struct IndirectLayout {
    int kind = 0;  // 0 none, 1 DRAW, 2 DRAW_INDEXED, 3 something else (a dispatch, mesh, rays): left alone
    uint32_t stride = 0, commandBytes = 0, instanceOffset = 0;
    uint32_t before = 0;  // root constants, views and buffer views set before the draw argument (logged)
    // What its commands set (graphics bindings unless `compute`); `setsCut`: more than kIndirectMostSets, or one not
    // known (an incrementing constant past what we follow), so what it leaves isn't all known.
    uint8_t setN = 0;
    bool setsCut = false, compute = false;
    IndirectSet sets[kIndirectMostSets];
    const void* root = nullptr;  // the root signature it was made with (null: it changes no root argument)
};
inline IndirectLayout indirect_layout(const D3D12_COMMAND_SIGNATURE_DESC& d) {
    IndirectLayout out;
    out.stride = d.ByteStride;
    uint32_t at = 0;
    const auto note = [&](uint8_t what, UINT index, UINT first, UINT n) {
        if (out.setN >= kIndirectMostSets || index > 255 || first > 255 || n > 255) {
            out.setsCut = true;
            return;
        }
        out.sets[out.setN++] = {what, static_cast<uint8_t>(index), static_cast<uint8_t>(first),
                                static_cast<uint8_t>(n)};
    };
    for (UINT i = 0; i < d.NumArgumentDescs && d.pArgumentDescs; ++i) {
        const D3D12_INDIRECT_ARGUMENT_DESC& a = d.pArgumentDescs[i];
        uint32_t size = 0;
        switch (a.Type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
                out.kind = 1;
                out.instanceOffset = at + 4;
                size = sizeof(D3D12_DRAW_ARGUMENTS);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                out.kind = 2;
                out.instanceOffset = at + 4;
                size = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                out.kind = 3;
                out.compute = true;
                size = sizeof(D3D12_DISPATCH_ARGUMENTS);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                size = sizeof(D3D12_VERTEX_BUFFER_VIEW);
                ++out.before;
                note(kSetVb, a.VertexBuffer.Slot, 0, 1);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                size = sizeof(D3D12_INDEX_BUFFER_VIEW);
                ++out.before;
                note(kSetIb, 0, 0, 0);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                size = a.Constant.Num32BitValuesToSet * 4;
                ++out.before;
                note(kSetConsts, a.Constant.RootParameterIndex, a.Constant.DestOffsetIn32BitValues,
                     a.Constant.Num32BitValuesToSet);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                size = sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
                ++out.before;
                // (the three share the one RootParameterIndex at the union's start)
                note(a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW   ? kSetCbv
                     : a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW ? kSetSrv
                                                                                   : kSetUav,
                     a.ConstantBufferView.RootParameterIndex, 0, 0);
                break;
            default:  // (rays, mesh, incremental constants: nothing the stereo twins draw)
                out.kind = 3;
                if (a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS) out.compute = true;
                // (an incrementing constant sets a root constant too, and more may follow: not all known)
                if (a.Type != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS &&
                    a.Type != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)
                    out.setsCut = true;
                return out;
        }
        at += size;
    }
    out.commandBytes = at;
    if (out.kind == 3 || out.commandBytes > out.stride || (out.stride & 3)) out.kind = out.kind ? 3 : 0;
    return out;
}

// The bytes an ExecuteIndirect of `maxCommands` reads from its argument buffer (the last command's arguments only, not
// its stride's padding); 0 for none, or past `limit`.
inline uint64_t indirect_bytes(const IndirectLayout& l, uint32_t maxCommands, uint64_t limit = UINT64_MAX) {
    if (!maxCommands || l.kind < 1 || l.kind > 2) return 0;
    const uint64_t n = uint64_t(maxCommands - 1) * l.stride + l.commandBytes;
    return n > limit ? 0 : n;
}

// The argument copy before a doubled ExecuteIndirect (our compute pass): each command's argument dwords copied from
// the game's buffer (t0, at its ArgumentBufferOffset) into our ring (u0) at the same layout, its InstanceCount doubled
// (capped below 2^32). One thread a dword; the commands past the game's count (t1, when it gives a count buffer) aren't
// copied (the ExecuteIndirect never reads them). b0: commands at most, stride bytes, argument dwords, the
// InstanceCount's dword, 1 when t1 holds the count.
inline constexpr char kArgDoubleCs[] = R"(
ByteAddressBuffer src : register(t0);
ByteAddressBuffer cnt : register(t1);
RWByteAddressBuffer dst : register(u0);
cbuffer K : register(b0) { uint commands; uint stride; uint dwords; uint instanceDword; uint counted; };
[numthreads(64, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {
    const uint n = counted != 0 ? min(cnt.Load(0), commands) : commands;
    if (t.x >= n * dwords) return;
    const uint c = t.x / dwords, k = t.x % dwords;
    const uint at = c * stride + k * 4;
    uint v = src.Load(at);
    if (k == instanceDword) v = min(v, 0x7fffffffu) * 2;
    dst.Store(at, v);
}
)";
inline constexpr uint32_t kArgDoubleGroup = 64;

// The batched argument copy (ace_multiview_ei_batch, on by default): one dispatch of ours, recorded at the first doubled
// ExecuteIndirect of a run, copies the arguments of every ExecuteIndirect of that run (the same argument and count
// buffers, nothing written to them between: ei_batch_cut). Its table (an upload buffer of ours) grows as the run's
// ExecuteIndirects are recorded, and the dispatch's group count is read from it (an indirect dispatch), so both are final
// when the list is submitted. Table: a header (uint4: groups, 1, 1, entries; also the indirect dispatch's arguments),
// then one 32-byte entry per ExecuteIndirect: its first thread, commands at most, stride, argument dwords, the
// InstanceCount's dword, its argument offset in t0, its copy's offset in u0, its count's offset in t1 (~0: no count).
// One thread a command (wide groups); an entry's commands past the game's count aren't copied.
inline constexpr char kArgBatchCs[] = R"(
ByteAddressBuffer src : register(t0);
ByteAddressBuffer cnt : register(t1);
ByteAddressBuffer tab : register(t2);
RWByteAddressBuffer dst : register(u0);
[numthreads(256, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {
    const uint n = tab.Load(12);
    if (n == 0) return;
    uint lo = 0, hi = n;
    while (hi - lo > 1) {
        const uint mid = (lo + hi) / 2;
        if (tab.Load(16 + mid * 32) <= t.x) lo = mid; else hi = mid;
    }
    const uint4 a = tab.Load4(16 + lo * 32), b = tab.Load4(32 + lo * 32);
    const uint c = t.x - a.x;
    if (c >= a.y) return;
    // (HLSL's && doesn't short-circuit: with no count buffer t1 is the argument buffer, read at 0, never at ~0)
    const bool counted = b.w != 0xffffffffu;
    if (counted && c >= cnt.Load(counted ? b.w : 0)) return;
    const uint from = b.y + c * a.z, to = b.z + c * a.z;
    for (uint k = 0; k < a.w; ++k) {
        uint v = src.Load(from + k * 4);
        if (k == b.x) v = min(v, 0x7fffffffu) * 2;
        dst.Store(to + k * 4, v);
    }
}
)";
inline constexpr uint32_t kArgBatchGroup = 256;
inline constexpr uint32_t kArgBatchHeader = 16, kArgBatchEntry = 32;
inline constexpr uint32_t kArgBatchMost = 255;  // entries a batch at most (its table: 8 KB)
inline constexpr uint32_t kArgBatchBytes = kArgBatchHeader + kArgBatchMost * kArgBatchEntry;
inline constexpr uint64_t kArgBatchThreads = uint64_t(65535) * kArgBatchGroup;  // (one dimension of groups)
struct ArgBatchEntry {
    uint32_t firstThread, commands, stride, dwords, instanceDword, argOffset, copyOffset, countOffset;
};
static_assert(sizeof(ArgBatchEntry) == kArgBatchEntry, "the shader's entry layout");

// Why a run of batched ExecuteIndirects ends (the per-second line counts them).
enum EiCut : int {
    kEiCutBarrier,  // a game barrier that may make written arguments readable (or a UAV, aliasing or enhanced one)
    kEiCutWrite,    // a game dispatch or copy (it may write them)
    kEiCutOtherEi,  // a game ExecuteIndirect we didn't batch (it may write UAVs)
    kEiCutBuffers,  // another argument or count buffer
    kEiCutFull,     // the table's entries or the dispatch's threads full
    kEiCuts
};
// Whether a game barrier ends the run reading `args` and `count`: a write to them that a later ExecuteIndirect reads
// needs a transition into a read state after it (INDIRECT_ARGUMENT in it), or names them; a UAV or aliasing barrier
// (a write's sync, or memory taking another resource's) ends it too.
inline bool ei_batch_cut(const D3D12_RESOURCE_BARRIER& b, const void* args, const void* count) {
    if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) return true;
    const void* r = b.Transition.pResource;
    return r == args || (count && r == count) || (b.Transition.StateAfter & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
}
// The groups of a batch of `threads` commands.
inline uint32_t ei_batch_groups(uint64_t threads) {
    return static_cast<uint32_t>((threads + kArgBatchGroup - 1) / kArgBatchGroup);
}

// A state an argument buffer may be read in by our copy pass: read-only (a write state stays as it is: never a
// UAV | NON_PIXEL_SHADER_RESOURCE).
inline bool read_only_state(D3D12_RESOURCE_STATES s) {
    return (s & ~D3D12_RESOURCE_STATE_GENERIC_READ) == 0;
}

// All or none (instance doubling): the twins draw the eyes, so a frame either doubles every stereo draw into the room
// targets (every eye from the twins) or none (every eye from the game's pipelines): never a depth prepass of one set
// tested EQUAL by the other. Decided at xrEndFrame for the lists reset from then on. On after `frames` frames in a row
// with no blocker (a stereo draw or ExecuteIndirect that couldn't be doubled) and no stereo twin pending; off at once
// with either; off for the session when a stereo pipeline drawn into the room targets has its twin refused.
struct DoublingMode {
    uint32_t frames = 30;
    bool on = false, sessionOff = false;
    uint32_t streak = 0;
    enum class Step { kSame, kOn, kOff, kSessionOff };
    Step step(uint64_t blockers, uint64_t pending, bool refused) {
        if (sessionOff) return Step::kSame;
        if (refused) {
            sessionOff = true;
            on = false;
            return Step::kSessionOff;
        }
        if (blockers || pending) {
            streak = 0;
            if (!on) return Step::kSame;
            on = false;
            return Step::kOff;
        }
        streak = streak < UINT32_MAX ? streak + 1 : streak;
        if (on || streak < frames) return Step::kSame;
        on = true;
        return Step::kOn;
    }
};

// Whether a draw in a stereo pass is doubled, else why it is left as the game made it.
enum class DoubleVerdict { kDouble, kTargetsNotRooms, kSwitchOff, kTooManyInstances };
inline DoubleVerdict double_verdict(bool roomTargets, bool secondDraw, uint32_t instances) {
    if (!roomTargets) return DoubleVerdict::kTargetsNotRooms;
    if (!secondDraw) return DoubleVerdict::kSwitchOff;
    if (instances > UINT32_MAX / 2) return DoubleVerdict::kTooManyInstances;  // (2 x instances must not wrap)
    return DoubleVerdict::kDouble;
}

}  // namespace simqvfr::mv12
