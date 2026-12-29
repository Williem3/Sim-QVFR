// The service's pure parts: the coverage gate, a vertex shader's signature, and the game's post passes on slice 1. A
// part of d3d12_multiview_logic.h (include that one).
#pragma once

#include "logic_views.h"

namespace simqvfr::mv12 {

// ---- the coverage gate: focus views shown only once the stereo passes are drawn into them whole ----

// Each frame: the stereo passes' draws made twice (drawn into the focus views) and those still waiting for their twin.
// Draws that never get one (not a stereo vertex shader, a refused twin or root signature) don't count: they are the
// game's by design or logged. On after `frames` frames in a row at `share` or more; off at the first frame below it.
// A frame with no stereo draw (a menu, a loading screen) changes nothing.
struct CoverageGate {
    double share = 0.995;
    uint32_t frames = 30;
    bool on = false;
    uint32_t streak = 0;
    double last = 0;  // the last counted frame's coverage
    enum class Step { kSame, kOn, kOff };
    Step step(uint64_t made, uint64_t waiting) {
        if (made + waiting == 0) return Step::kSame;
        last = static_cast<double>(made) / static_cast<double>(made + waiting);
        if (last >= share) {
            streak = streak < UINT32_MAX ? streak + 1 : streak;
            if (!on && streak >= frames) {
                on = true;
                return Step::kOn;
            }
            return Step::kSame;
        }
        streak = 0;
        if (on) {
            on = false;
            return Step::kOff;
        }
        return Step::kSame;
    }
};

// ---- a vertex shader's signature, read from its container's parts (no compiler: runs on the game's threads) ----

// The input and output signature parts (ISG1/OSG1 of DXIL, ISGN/OSGN/OSG5 of DXBC) searched for one system value, by
// its D3D_NAME (8 SV_InstanceID, 5 SV_ViewportArrayIndex) or its semantic name. Bounds-checked: a container that isn't
// one, or a part out of its bounds, answers false.
inline bool read_u32(const uint8_t* p, size_t size, size_t at, uint32_t& out) {
    if (at > size || size - at < 4) return false;
    std::memcpy(&out, p + at, 4);
    return true;
}
inline bool same_name(const uint8_t* p, size_t size, size_t at, const char* name) {
    for (size_t i = 0;; ++i) {
        if (at + i >= size) return false;
        auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        const char a = lower(static_cast<char>(p[at + i])), b = lower(name[i]);  // (HLSL semantics ignore case)
        if (a != b) return false;
        if (!b) return true;
    }
}
inline bool signature_has(const uint8_t* p, size_t size, bool output, uint32_t systemValue, const char* name) {
    uint32_t parts = 0, total = 0;  // (a container cut short of its own size answers no)
    if (size < 32 || std::memcmp(p, "DXBC", 4) != 0 || !read_u32(p, size, 24, total) || total > size ||
        !read_u32(p, size, 28, parts) || parts > 64)
        return false;
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t at = 0, length = 0;
        if (!read_u32(p, size, 32 + 4 * static_cast<size_t>(i), at) ||
            !read_u32(p, size, static_cast<size_t>(at) + 4, length))
            return false;
        const uint8_t* f = p + at;     // (read_u32 checked at + 8 <= size)
        size_t stride = 0, first = 0;  // an element's size; the offset of its name field
        if (std::memcmp(f, output ? "OSG1" : "ISG1", 4) == 0)
            stride = 32, first = 4;
        else if (std::memcmp(f, output ? "OSGN" : "ISGN", 4) == 0)
            stride = 24, first = 0;
        else if (output && std::memcmp(f, "OSG5", 4) == 0)
            stride = 28, first = 4;
        else
            continue;
        const size_t base = static_cast<size_t>(at) + 8;
        if (length > size - base) return false;
        const uint8_t* part = p + base;
        uint32_t count = 0, offset = 0;
        if (!read_u32(part, length, 0, count) || !read_u32(part, length, 4, offset)) return false;
        for (uint32_t e = 0; e < count; ++e) {
            const size_t el = offset + static_cast<size_t>(e) * stride;
            uint32_t nameAt = 0, value = 0;
            if (!read_u32(part, length, el + first, nameAt) || !read_u32(part, length, el + first + 8, value))
                return false;
            if (value == systemValue || same_name(part, length, nameAt, name)) return true;
        }
    }
    return false;
}
// A stereo vertex shader: reads SV_InstanceID, writes SV_ViewportArrayIndex.
inline bool stereo_signature(const void* code, size_t size) {
    const auto* p = static_cast<const uint8_t*>(code);
    return p && signature_has(p, size, false, 8, "SV_InstanceID") &&
           signature_has(p, size, true, 5, "SV_ViewportArrayIndex");
}

// What delayed the first frame, from our hooks' own time and D3D12's pipeline time (both summed over the game's
// threads) against the wall time since the hooks went in: ours past a tenth of it; else the game's pipelines compiled
// in D3D12 (the driver) when they took half of it; else the game's own loading.
enum class LaunchVerdict { kOurs, kPipelinesCompiled, kGameLoading };
inline LaunchVerdict launch_verdict(double oursMs, double pipelinesD3d12Ms, double wallMs) {
    if (oursMs > 0.1 * wallMs) return LaunchVerdict::kOurs;
    if (pipelinesD3d12Ms > 0.5 * wallMs) return LaunchVerdict::kPipelinesCompiled;
    return LaunchVerdict::kGameLoading;
}

// ---- F1b stage 1 (option A): the game's post passes made a second time on slice 1, at the same coordinates ----

// The stages a mod opts into (SqvfrD3D12MultiViewStart::stages, appended 2026-12-15): none for a mod built before it.
inline constexpr uint32_t kStagePost = 1;    // full-screen draws and dispatches into room textures doubled on slice 1
inline constexpr uint32_t kStagePerEye = 2;  // per-eye draws into room targets drawn a second time into the focus view
inline constexpr uint32_t kStageDlss = 4;    // DLSS per focus view: the mod upscales them (focus_source, focus_copy,
                                             // focus_hand_back), needs kStagePost

// A compute shader's thread group size from its container's PSV0 part (PSVRuntimeInfo2, validator 1.6 on: bytes 36-47
// of the runtime info; its stage byte at 24 says compute). False: no PSV0, an older one, or not a compute shader.
inline bool psv_numthreads(const void* code, size_t size, uint32_t (&out)[3]) {
    const auto* p = static_cast<const uint8_t*>(code);
    uint32_t parts = 0, total = 0;
    if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0 || !read_u32(p, size, 24, total) || total > size ||
        !read_u32(p, size, 28, parts) || parts > 64)
        return false;
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t at = 0, length = 0;
        if (!read_u32(p, size, 32 + 4 * static_cast<size_t>(i), at) ||
            !read_u32(p, size, static_cast<size_t>(at) + 4, length))
            return false;
        if (std::memcmp(p + at, "PSV0", 4) != 0) continue;
        const size_t base = static_cast<size_t>(at) + 8;
        if (length > size - base) return false;
        uint32_t infoSize = 0;
        if (!read_u32(p + base, length, 0, infoSize) || infoSize < 48 || infoSize > length - 4) return false;
        const uint8_t* info = p + base + 4;
        if (info[24] != 5) return false;  // PSVShaderKind::Compute
        for (int k = 0; k < 3; ++k) std::memcpy(&out[k], info + 36 + 4 * k, 4);
        return out[0] && out[1] && out[2];
    }
    return false;
}

// Whether a shader declares a UAV (PSV0's resource bindings: a typed, raw or structured UAV): 1 yes, 0 no, -1 not known
// (no PSV0, a DXBC container, or one cut short). A per-eye draw whose shaders write a UAV is never made again.
inline int psv_declares_uav(const void* code, size_t size) {
    const auto* p = static_cast<const uint8_t*>(code);
    uint32_t parts = 0, total = 0;
    if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0 || !read_u32(p, size, 24, total) || total > size ||
        !read_u32(p, size, 28, parts) || parts > 64)
        return -1;
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t at = 0, length = 0;
        if (!read_u32(p, size, 32 + 4 * static_cast<size_t>(i), at) ||
            !read_u32(p, size, static_cast<size_t>(at) + 4, length))
            return -1;
        if (std::memcmp(p + at, "PSV0", 4) != 0) continue;
        const size_t base = static_cast<size_t>(at) + 8;
        if (length > size - base) return -1;
        const uint8_t* part = p + base;
        uint32_t infoSize = 0, count = 0, entry = 0;
        if (!read_u32(part, length, 0, infoSize) || !read_u32(part, length, 4 + static_cast<size_t>(infoSize), count))
            return -1;
        if (!count) return 0;
        const size_t first = 8 + static_cast<size_t>(infoSize) + 4;
        if (!read_u32(part, length, first - 4, entry) || entry < 16) return -1;
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t type = 0;  // PSVResourceType: 6-9 the UAVs (typed, raw, structured, with a counter)
            if (!read_u32(part, length, first + static_cast<size_t>(k) * entry, type)) return -1;
            if (type >= 6 && type <= 9) return 1;
        }
        return 0;
    }
    return -1;
}

// A dispatch over the eye atlas cut to the focus views' area (0, 0 to areaW x areaH in slice 1): each axis's groups x
// numthreads x k pixels a thread (1, 2, 4, 8 or 16) must cover the atlas once (the game's own dispatch over it); then
// as few groups as cover the area. False with `why`: a dispatch that covers part of the atlas (one eye) or some other
// grid (the focus views would be left half done or read with another eye's constants).
struct DispatchCut {
    uint32_t groups[3] = {};
    uint32_t perThread[2] = {};
    const char* why = nullptr;
};
// The pixels a thread covers when `cover` threads span `extent` once (1-16, a power of two), 0: none.
inline uint32_t per_thread(uint64_t cover, uint32_t threads, uint32_t extent) {
    for (uint32_t f = 1; f <= 16; f *= 2)
        if (cover * f >= extent && cover * f < extent + static_cast<uint64_t>(f) * threads) return f;
    return 0;
}
inline bool dispatch_cut(const uint32_t (&groups)[3], const uint32_t (&threads)[3], uint32_t atlasW, uint32_t atlasH,
                         uint32_t areaW, uint32_t areaH, DispatchCut& out) {
    out = {};
    if (!threads[0] || !threads[1]) {
        out.why = "its numthreads is 0";
        return false;
    }
    const uint64_t cover[2] = {static_cast<uint64_t>(groups[0]) * threads[0],
                               static_cast<uint64_t>(groups[1]) * threads[1]};
    const uint32_t kx = per_thread(cover[0], threads[0], atlasW), ky = per_thread(cover[1], threads[1], atlasH);
    // One eye's width at some k pixels a thread is the atlas's at 2k: the same groups fit both. Taken as the atlas
    // only when its height agrees (the same k each way) and the eye reading doesn't; else kept single.
    const uint32_t keye = per_thread(cover[0], threads[0], atlasW / 2);
    if (keye && !(kx && ky == kx && keye != ky)) {
        out.why = "its groups cover one eye's width (a per-eye dispatch, or not told apart from one: kept single)";
        return false;
    }
    if (!kx) {
        out.why = "its groups don't cover the atlas's width once";
        return false;
    }
    if (!ky) {
        out.why = "its groups don't cover the atlas's height once";
        return false;
    }
    const uint32_t k[2] = {kx, ky}, area[2] = {areaW, areaH};
    for (int a = 0; a < 2; ++a) {
        const uint64_t step = static_cast<uint64_t>(threads[a]) * k[a];
        out.groups[a] = static_cast<uint32_t>(std::min<uint64_t>(groups[a], (area[a] + step - 1) / step));
        out.perThread[a] = k[a];
    }
    out.groups[2] = groups[2];
    return true;
}

// A texture the doubled passes read that is the atlas at 1 / 2^k each way (k 1-5: a veil, bloom or blur level of the
// eyes): resampled per focus box into a texture of ours before the doubled pass reads it. 0: not one.
inline uint32_t veil_level(uint64_t w, uint32_t h, uint32_t atlasW, uint32_t atlasH) {
    for (uint32_t k = 1; k <= 5; ++k) {
        const uint64_t lw = atlasW >> k, hw = (atlasW + (1u << k) - 1) >> k;
        const uint32_t lh = atlasH >> k, hh = (atlasH + (1u << k) - 1) >> k;
        if ((w == lw || w == hw) && (h == lh || h == hh) && w && h) return k;
    }
    return 0;
}

// The game's view of a room texture (slice 0: TEXTURE2D or TEXTURE2DMS) as slice 1's (the same mips, format and
// mapping). False: a view of another kind (an array, a buffer: never made of a room texture by a game that sees one
// layer).
inline bool slice_srv(D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    if (v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
        const D3D12_TEX2D_SRV t = v.Texture2D;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray = {t.MostDetailedMip, t.MipLevels, 1, 1, t.PlaneSlice, t.ResourceMinLODClamp};
        return true;
    }
    if (v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
        v.Texture2DMSArray = {1, 1};
        return true;
    }
    return false;
}
// Focus textures: how the game's view of a room (`v`; null: its default view) is made again over the room's focus
// texture (one mip, one slice, single-sample, the room's format). kTop: the view reads the top mip alone, all the focus
// texture holds; kTopIfMip0: it also covers lower mips, right only where every read of it is at mip 0 (the guard's
// same-pixel loads); kRefused: `why` (static text). `ms`: a 2D multisampled view of a single-sample room (an
// MSAA-agnostic shader's), remade as one of the focus texture (its one sample); `plane`: the view's plane. (A 2D array
// view never comes here: the pass's census keeps it single first, as no slice-1 view can be made of it.)
enum class CompViewFit : uint8_t { kRefused, kTop, kTopIfMip0 };
struct CompView {
    CompViewFit fit = CompViewFit::kRefused;
    bool ms = false;
    UINT plane = 0;
    const char* why = nullptr;
};
// `compSamples`: the focus texture's sample count (a multisampled one is made at its room's: recon: ace/multiview-msaa).
inline CompView comp_view_fit(const D3D12_SHADER_RESOURCE_VIEW_DESC* v, bool roomTypeless, uint32_t roomMips,
                              uint32_t roomSamples, uint32_t compSamples = 1) {
    CompView out;
    if (roomSamples > 1 && compSamples != roomSamples)
        return out.why = "a multisampled room (its focus texture is single-sample)", out;
    const uint32_t mips = roomMips ? roomMips : 1;
    UINT most = 0, levels = mips;
    float clamp = 0.0f;
    if (!v) {
        if (roomTypeless) return out.why = "a default view of a typeless room (no format to read it in)", out;
        out.ms = roomSamples > 1;  // (a multisampled room's default view: the whole multisampled texture)
    } else if (v->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
        most = v->Texture2D.MostDetailedMip, levels = v->Texture2D.MipLevels, out.plane = v->Texture2D.PlaneSlice;
        clamp = v->Texture2D.ResourceMinLODClamp;
    } else if (v->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
        if (mips != 1) return out.why = "a multisampled view of a room with several mips", out;
        out.ms = true;
        levels = 1;
    } else {
        return out.why = "a view that is neither a 2D nor a 2D multisampled one (an array, cube, 3D or a buffer)", out;
    }
    if (most != 0) return out.why = "a view whose first mip is past the top (the focus texture has one mip)", out;
    if (levels == 0) return out.why = "a view of no mips", out;
    if (clamp != 0.0f) return out.why = "a view with a minimum LOD clamp", out;
    const uint32_t covered = levels == UINT(-1) || levels > mips ? mips : levels;
    out.fit = covered <= 1 ? CompViewFit::kTop : CompViewFit::kTopIfMip0;
    return out;
}
inline bool slice_uav(D3D12_UNORDERED_ACCESS_VIEW_DESC& v) {
    if (v.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D) return false;
    const D3D12_TEX2D_UAV t = v.Texture2D;
    v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray = {t.MipSlice, 1, 1, t.PlaneSlice};
    return true;
}

// Descriptors of ours in the tail of the game's shader-visible heap, a ring freed by the GPU: a slot is taken while
// the list it was recorded into isn't submitted (kPending), stamped at the submission with the fence value our signal
// after it gets on that queue (stamp_of), and free again once that queue's fence has passed it. A list reset without a
// submission gives its slots back (release). False: the slots ahead are still in flight.
struct DescriptorRing {
    static constexpr uint32_t kQueues = 8;            // queues followed (a stamp names its queue)
    static constexpr uint64_t kPending = UINT64_MAX;  // recorded, not submitted yet
    static constexpr uint64_t kValueMask = (1ull << 56) - 1;
    uint32_t size = 0, cursor = 0;
    std::vector<uint64_t> stamp;  // each slot's: 0 free, kPending, or stamp_of(queue, value)
    static uint64_t stamp_of(uint32_t queue, uint64_t value) {
        return (static_cast<uint64_t>(queue + 1) << 56) | (value & kValueMask);
    }
    static bool done(uint64_t s, const uint64_t (&completed)[kQueues]) {
        if (!s) return true;
        if (s == kPending) return false;
        const uint64_t q = (s >> 56) - 1;
        return q < kQueues && (s & kValueMask) <= completed[q];
    }
    void reset(uint32_t n) {
        size = n;
        cursor = 0;
        stamp.assign(n, 0);
    }
    bool alloc(uint32_t n, const uint64_t (&completed)[kQueues], uint32_t& at) {
        if (!n || n > size) return false;
        const uint32_t start = cursor + n > size ? 0 : cursor;
        for (uint32_t i = start; i < start + n; ++i)
            if (!done(stamp[i], completed)) return false;
        for (uint32_t i = start; i < start + n; ++i) stamp[i] = kPending;
        at = start;
        cursor = start + n == size ? 0 : start + n;
        return true;
    }
    void submit(uint32_t at, uint32_t n, uint64_t s) {
        for (uint32_t i = at; i < at + n && i < size; ++i) stamp[i] = s;
    }
    void release(uint32_t at, uint32_t n) {
        for (uint32_t i = at; i < at + n && i < size; ++i)
            if (stamp[i] == kPending) stamp[i] = 0;
    }
    uint32_t busy(const uint64_t (&completed)[kQueues]) const {
        uint32_t b = 0;
        for (const uint64_t s : stamp) b += done(s, completed) ? 0 : 1;
        return b;
    }
};

// Each root signature's descriptor tables (the table census, F1b's remade tables): per parameter, the descriptors a
// table spans (bounded ranges only), which of them its ranges use and which are UAVs, whether it has an unbounded range
// (bindless) and whether that one holds UAVs, whether it holds samplers (a sampler heap's: never remade) and whether it
// is a root UAV (a buffer the pass writes). directHeap: the shaders may index the heap themselves (SM 6.6
// ResourceDescriptorHeap): what they read and write isn't in the tables.
struct TableShape {
    bool table = false, unbounded = false, sampler = false, rootUav = false;
    bool unboundedUav = false;  // an unbounded range of UAVs (a bindless pass that may write anything)
    uint32_t count = 0;
    uint64_t used = 0;  // a bit per descriptor its ranges name (count <= 64)
    uint64_t uav = 0;   // ... of them UAVs
    bool rootCbv = false;  // a root CBV: its register and space (focus_aa's projection rows)
    uint32_t cbvReg = 0, cbvSpace = 0;
    // The parameter's type (D3D12_ROOT_PARAMETER_TYPE: 0 table, 1 constants, 2 CBV, 3 SRV, 4 UAV) and, for
    // constants, how many (focus_aa's deferred redraw sets each parameter as the game did).
    uint8_t type = 0;
    uint32_t constants = 0;
    // A table's SRV ranges (focus screen masks: a shader register's descriptor in the table, bindless ones too).
    struct SrvRange {
        uint32_t space = 0, base = 0, count = 0, offset = 0;
    };
    std::vector<SrvRange> srvRanges;
    // (focus culling) a table's UAV ranges, and the register and space of root constants or a root SRV/UAV
    std::vector<SrvRange> uavRanges;
    uint32_t reg = 0, space = 0;
    uint8_t visibility = 0;  // D3D12_SHADER_VISIBILITY (0: all)
};
// The descriptor (from the table's start) a table gives SRV register `reg` of `space`; false: not in the table.
inline bool srv_descriptor(const TableShape& t, uint32_t space, uint32_t reg, uint32_t& at) {
    for (const TableShape::SrvRange& r : t.srvRanges)
        if (r.space == space && reg >= r.base && (r.count == UINT_MAX || reg - r.base < r.count)) {
            at = r.offset + (reg - r.base);
            return true;
        }
    return false;
}
struct RootShape {
    std::vector<TableShape> params;
    bool directHeap = false;  // D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
};
inline RootShape root_shape(const D3D12_ROOT_SIGNATURE_DESC1& d) {
    RootShape shape;
    shape.directHeap = (d.Flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) != 0;
    shape.params.resize(d.NumParameters);
    for (UINT i = 0; i < d.NumParameters; ++i) {
        const D3D12_ROOT_PARAMETER1& p = d.pParameters[i];
        TableShape& t = shape.params[i];
        t.type = static_cast<uint8_t>(p.ParameterType);
        t.visibility = static_cast<uint8_t>(p.ShaderVisibility);
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            t.constants = p.Constants.Num32BitValues;
            t.reg = p.Constants.ShaderRegister;
            t.space = p.Constants.RegisterSpace;
        }
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV || p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            t.reg = p.Descriptor.ShaderRegister;
            t.space = p.Descriptor.RegisterSpace;
        }
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) t.rootUav = true;
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            t.rootCbv = true;
            t.cbvReg = p.Descriptor.ShaderRegister;
            t.cbvSpace = p.Descriptor.RegisterSpace;
        }
        if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        t.table = true;
        uint32_t end = 0, at = 0;
        for (UINT k = 0, from = 0; k < p.DescriptorTable.NumDescriptorRanges; ++k) {
            const D3D12_DESCRIPTOR_RANGE1& range = p.DescriptorTable.pDescriptorRanges[k];
            const bool isUav = range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
                t.sampler = true;
                continue;
            }
            // (every range's place, past 64 too: where a register's descriptor is)
            if (range.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                from = range.OffsetInDescriptorsFromTableStart;
            if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
                t.srvRanges.push_back({range.RegisterSpace, range.BaseShaderRegister, range.NumDescriptors, from});
            if (isUav)
                t.uavRanges.push_back({range.RegisterSpace, range.BaseShaderRegister, range.NumDescriptors, from});
            from = range.NumDescriptors == UINT_MAX ? from : from + range.NumDescriptors;
            if (range.NumDescriptors == UINT_MAX) {
                t.unbounded = true;
                t.unboundedUav = t.unboundedUav || isUav;
                continue;
            }
            if (range.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                at = range.OffsetInDescriptorsFromTableStart;
            for (uint32_t n = 0; n < range.NumDescriptors && at + n < 64; ++n) {
                t.used |= 1ull << (at + n);
                if (isUav) t.uav |= 1ull << (at + n);
            }
            if (isUav && at + range.NumDescriptors > 64) t.unboundedUav = true;  // (UAVs past what we read)
            at += range.NumDescriptors;
            end = std::max(end, at);
        }
        // A table past 64 descriptors is a bindless one (ACE's: 131072 SRVs, bounded): not read, counted as such.
        if (end > 64) {
            t.unbounded = true;
            t.used = 0;
            t.uav = 0;
        }
        t.count = end > 64 ? 0 : end;
    }
    return shape;
}
// Where MSAA (b)'s four bindings sit (the multisampled scene, the depth, the history: SRVs of space 0; the output: a
// UAV of space 0): each one's table parameter and descriptor in it, in one table or in several (SRVs in one table and
// UAVs in another, or a table each). Each table must be bounded (64 descriptors or fewer, no bindless range): it is
// remade whole in our heap tail. Null: all four found; else why not.
struct MsaaPlaces {
    int param[4] = {-1, -1, -1, -1};
    uint32_t at[4] = {};
};
inline const char* msaa_places(const RootShape& shape, uint32_t msReg, uint32_t depthReg, uint32_t historyReg,
                               uint32_t uavReg, MsaaPlaces& p) {
    p = MsaaPlaces{};
    const uint32_t srvRegs[3] = {msReg, depthReg, historyReg};
    bool unboundedHas[4] = {};
    for (size_t i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (!ts.table || ts.sampler) continue;
        for (int k = 0; k < 4; ++k) {
            uint32_t at = 0;
            bool found = false;
            if (k < 3) {
                found = srv_descriptor(ts, 0, srvRegs[k], at);
            } else {
                for (const TableShape::SrvRange& u : ts.uavRanges)
                    if (u.space == 0 && uavReg >= u.base && (u.count == UINT_MAX || uavReg - u.base < u.count))
                        at = u.offset + (uavReg - u.base), found = true;
            }
            if (!found || p.param[k] >= 0) continue;
            if (ts.unbounded || !ts.count || ts.count > 64 || at >= ts.count) {
                unboundedHas[k] = true;
                continue;
            }
            p.param[k] = static_cast<int>(i);
            p.at[k] = at;
        }
    }
    static constexpr const char* kNames[4] = {"the multisampled scene's SRV", "the depth's SRV", "the history's SRV",
                                              "the output's UAV"};
    for (int k = 0; k < 4; ++k)
        if (p.param[k] < 0) {
            static thread_local char text[160];
            std::snprintf(text, sizeof(text), "%s is %s", kNames[k],
                          unboundedHas[k] ? "in a table past 64 descriptors or with a bindless range (not remade)"
                                          : "in no table of its root signature");
            return text;
        }
    return nullptr;
}
// The parameters msaa_places found, each once, in order (1 to 4).
inline uint32_t msaa_tables(const MsaaPlaces& p, int (&out)[4]) {
    uint32_t n = 0;
    for (int k = 0; k < 4; ++k)
        if (p.param[k] >= 0 && std::find(out, out + n, p.param[k]) == out + n) out[n++] = p.param[k];
    return n;
}
// A root signature's tables as text (their parameter, ranges and size): what an MSAA (b) refusal names.
inline std::string root_tables_text(const RootShape& shape) {
    std::string t;
    char b[96];
    for (size_t i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (!ts.table) {
            std::snprintf(b, sizeof(b), "%s%zu: type %u", t.empty() ? "" : "; ", i, static_cast<unsigned>(ts.type));
            t += b;
            continue;
        }
        std::snprintf(b, sizeof(b), "%s%zu: table of %u%s%s", t.empty() ? "" : "; ", i, ts.count,
                      ts.unbounded ? " (bindless or past 64)" : "", ts.sampler ? " (samplers)" : "");
        t += b;
        for (int uav = 0; uav < 2; ++uav)
            for (const TableShape::SrvRange& r : uav ? ts.uavRanges : ts.srvRanges) {
                if (r.count == UINT_MAX)
                    std::snprintf(b, sizeof(b), " %c%u.. space%u at %u", uav ? 'u' : 't', r.base, r.space, r.offset);
                else
                    std::snprintf(b, sizeof(b), " %c%u-%u space%u at %u", uav ? 'u' : 't', r.base, r.base + r.count - 1,
                                  r.space, r.offset);
                t += b;
            }
    }
    return t;
}

// Whether a draw under `shape` may write a UAV (its pixel shader: an OIT list, a counter): a UAV range in a bound table
// (bounded or not), a root UAV set, or a heap its shaders index themselves. Such a draw is never made again.
inline bool draw_may_write_uav(const RootShape& shape, const uint64_t* tables /* 64, 0: unbound */,
                               uint64_t rootUavSet) {
    if (rootUavSet || shape.directHeap) return true;
    for (size_t i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& t = shape.params[i];
        if (t.rootUav || (t.table && tables[i] && (t.uav || t.unboundedUav))) return true;
    }
    return false;
}

// What a pass outside a stereo pass reads and writes, as its root arguments, tables and targets name them.
struct PassTally {
    uint32_t roomSrv = 0, roomUav = 0, otherUav = 0, veils = 0, otherSrv = 0;
    uint32_t hands = 0;        // a pending hand-back's game output read (stage 3): read as our upscaled focus view
    uint32_t unrecorded = 0;   // a table slot whose view we never saw made (or saw only in a heap we can't follow)
    uint32_t unbounded = 0;    // a bound table past 64 descriptors (bindless): not read
    uint32_t badView = 0;      // a room view of a kind we can't make slice 1's of
    uint32_t noTail = 0;       // a table to remake in a heap without our tail (a library's own: NGX's, a UI's)
    uint32_t unboundedUav = 0;  // a bound table with an unbounded range of UAVs (may write anything)
    uint32_t atlasOther = 0;    // an atlas-size texture that isn't a room texture read (eye layout: wrong in slice 1)
    uint32_t dummyUav = 0;      // ... of the other UAVs: null views or 1x1 textures (a dummy binding)
    const void* otherUavRes = nullptr;  // the first other UAV's resource and size (the log names it)
    uint64_t otherUavW = 0;
    uint32_t otherUavH = 0;
    bool directHeap = false;    // its root signature lets the shaders index the heap themselves
    bool rootUav = false;      // a root UAV (a buffer written)
    bool otherTarget = false;  // a render target or depth that isn't a room texture
    bool roomTarget = false;   // a room render target bound (draws)
    bool roomDepth = false;    // a room depth bound (draws)
    uint32_t uavMipLo = UINT32_MAX, uavMipHi = 0;  // the room UAVs' mips (a mip chain's dispatch: the log names them)
};
enum class PostVerdict {
    kDouble,
    kNoRoomOutput,  // writes no room texture
    kOtherOutput,   // writes a texture or buffer that isn't a room texture (a histogram, a tile list, a swapchain)
    kRootUav,       // a root UAV
    kUnrecorded,    // a table slot we can't remake
    kBadView,       // a room view that isn't a TEXTURE2D(MS) one
    kNoRoomRead,    // reads no room texture and no veil through its tables (a bindless pass: per-eye territory)
    kDepthBound,    // a room depth bound: a scene draw, not a post (stage 2's)
    kNoTail,        // a table to remake in a heap without our tail: its room outputs' slice 1 stays as it was
    kUnboundedUav,  // a bound table with an unbounded UAV range: what it writes isn't known
    kDirectHeap,    // a root signature whose shaders index the heap themselves: what it reads and writes isn't known
};
inline PostVerdict post_verdict(const PassTally& t, bool dispatch) {
    if (t.directHeap) return PostVerdict::kDirectHeap;
    if (t.rootUav) return PostVerdict::kRootUav;
    if (t.unboundedUav) return PostVerdict::kUnboundedUav;
    if (t.otherUav || t.otherTarget) return PostVerdict::kOtherOutput;
    if (!dispatch && t.roomDepth) return PostVerdict::kDepthBound;
    if (dispatch ? !t.roomUav : !t.roomTarget) return PostVerdict::kNoRoomOutput;
    if (t.unrecorded) return PostVerdict::kUnrecorded;
    if (t.noTail) return PostVerdict::kNoTail;
    if (t.badView) return PostVerdict::kBadView;
    if (!t.roomSrv && !t.veils && !t.hands && !(dispatch && t.roomUav)) return PostVerdict::kNoRoomRead;
    return PostVerdict::kDouble;
}
inline const char* post_verdict_name(PostVerdict v) {
    switch (v) {
        case PostVerdict::kDouble:
            return "doubled on slice 1";
        case PostVerdict::kNoRoomOutput:
            return "writes no room texture";
        case PostVerdict::kOtherOutput:
            return "writes a non-room output (never doubled)";
        case PostVerdict::kRootUav:
            return "writes a root UAV (never doubled)";
        case PostVerdict::kUnrecorded:
            return "a table slot whose view wasn't seen made (kept single)";
        case PostVerdict::kBadView:
            return "a room view that isn't a 2D one (kept single)";
        case PostVerdict::kNoRoomRead:
            return "reads no room texture through its tables (kept single)";
        case PostVerdict::kDepthBound:
            return "a room depth bound: a scene draw, not a post (stage 2's)";
        case PostVerdict::kNoTail:
            return "its tables are in a heap without our tail (a library's own, e.g. NGX's): kept single, its room "
                   "outputs' slice 1 stays as it was";
        case PostVerdict::kUnboundedUav:
            return "a bound table with an unbounded UAV range (may write anything: never doubled)";
        case PostVerdict::kDirectHeap:
            return "its root signature lets the shaders index the heap themselves (what it touches isn't known: never "
                   "doubled)";
    }
    return "?";
}
// A full-screen draw kept single by stage 1 that stage 2 may still make again (a scene draw, not a post: it reads no
// room texture or binds room depth). Any other refusal keeps it single for both stages.
inline bool per_eye_may_take(PostVerdict v) {
    return v == PostVerdict::kDepthBound || v == PostVerdict::kNoRoomRead;
}
// A format the display reads as it is (8- or 10-bit UNORM): the game's final output, not an HDR intermediate.
inline bool display_referred(DXGI_FORMAT f) {
    const int r = colour_rank(f);
    return r == 1 || r == 2;
}
// The final pass (F1b stage 1): the draw (or copy, or resolve) that writes the image the game submits to OpenXR (a
// swap chain image named by a projection view at xrEndFrame), traced back from that image, whatever pass it is (the
// tonemap, FXAA, an upscaler's output path, the menu's). A draw is made again into a texture of ours of the atlas's size.
// The submitted views of one swap chain image: each view's rect on it (`on` false: that view is on another chain).
struct SubmittedLayout {
    bool on[2] = {};
    int32_t x[2] = {}, y[2] = {}, w[2] = {}, h[2] = {};
};
// The game's viewport over the image (its pixels) to the atlas viewport the room's slice 1 is laid out in: over both
// views side by side (left then right, equal sizes), the whole atlas; over one view (or the whole image when that view
// is the only one on it), that eye. False with why: another viewport, or views laid out otherwise.
inline const char* final_viewport(const Geometry& g, const SubmittedLayout& lay, const D3D12_VIEWPORT& vp,
                                  uint64_t imageW, uint32_t imageH, D3D12_VIEWPORT& atlas) {
    auto about = [](double a, double b) { return std::fabs(a - b) < 1.0; };
    auto over = [&](double x, double y, double w, double h) {
        return about(vp.TopLeftX, x) && about(vp.TopLeftY, y) && about(vp.Width, w) && about(vp.Height, h);
    };
    if (!g.eyeW || !g.eyeH) return "no eye size yet";
    atlas = {0, 0, static_cast<float>(2 * g.eyeW), static_cast<float>(g.eyeH), vp.MinDepth, vp.MaxDepth};
    if (lay.on[0] && lay.on[1]) {
        const bool sideBySide =
            lay.x[1] == lay.x[0] + lay.w[0] && lay.y[0] == lay.y[1] && lay.w[0] == lay.w[1] && lay.h[0] == lay.h[1];
        if (sideBySide && over(lay.x[0], lay.y[0], 2.0 * lay.w[0], lay.h[0])) return nullptr;
        for (int e = 0; e < 2; ++e)
            if (over(lay.x[e], lay.y[e], lay.w[e], lay.h[e])) {
                atlas.TopLeftX = static_cast<float>(e * g.eyeW);
                atlas.Width = static_cast<float>(g.eyeW);
                return sideBySide ? nullptr : "its views aren't side by side on the image (one eye drawn: kept single)";
            }
        return "its viewport isn't over the submitted views";
    }
    for (int e = 0; e < 2; ++e)
        if (lay.on[e] && (over(lay.x[e], lay.y[e], lay.w[e], lay.h[e]) || over(0, 0, double(imageW), imageH))) {
            atlas.TopLeftX = static_cast<float>(e * g.eyeW);
            atlas.Width = static_cast<float>(g.eyeW);
            return nullptr;
        }
    return lay.on[0] || lay.on[1] ? "its viewport isn't over the submitted view" : "not a submitted image";
}
inline const char* final_target_why(uint32_t samples, DXGI_FORMAT view) {
    if (samples != 1) return "its target is multisampled (our texture is single-sample)";
    if (!colour_rank(view)) return "its target isn't a colour format we copy";
    return nullptr;
}
// Our final-pass texture's format (typeless where the family has one: the game's own view format, sRGB or not, made
// on it) and the copy's (the same bytes, read as they are: never decoded from sRGB on the way to the focus image).
inline void final_formats(DXGI_FORMAT view, DXGI_FORMAT& ours, DXGI_FORMAT& copy) {
    switch (view) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            ours = DXGI_FORMAT_R8G8B8A8_TYPELESS;
            copy = DXGI_FORMAT_R8G8B8A8_UNORM;
            return;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            ours = DXGI_FORMAT_B8G8R8A8_TYPELESS;
            copy = DXGI_FORMAT_B8G8R8A8_UNORM;
            return;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            ours = DXGI_FORMAT_R10G10B10A2_TYPELESS;
            copy = DXGI_FORMAT_R10G10B10A2_UNORM;
            return;
        default:
            ours = copy = view;
    }
}
// The focus image is made in the submitted swap chain image's own format (the compositor then reads it by the rule it
// reads the eyes by). Here: that format's copy group (its typeless format: a byte copy between members is allowed) and
// a member a UAV can write (the debug view's stage). False: a format of no group of ours (unknown, depth): group and
// write R8G8B8A8_UNORM.
inline bool focus_image_formats(DXGI_FORMAT submitted, DXGI_FORMAT& image, DXGI_FORMAT& write) {
    switch (submitted) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            image = DXGI_FORMAT_R8G8B8A8_TYPELESS;
            write = DXGI_FORMAT_R8G8B8A8_UNORM;
            return true;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            image = DXGI_FORMAT_B8G8R8A8_TYPELESS;
            write = DXGI_FORMAT_B8G8R8A8_UNORM;
            return true;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            image = DXGI_FORMAT_R10G10B10A2_TYPELESS;
            write = DXGI_FORMAT_R10G10B10A2_UNORM;
            return true;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            image = DXGI_FORMAT_R16G16B16A16_TYPELESS;
            write = DXGI_FORMAT_R16G16B16A16_FLOAT;
            return true;
        default:
            image = write = DXGI_FORMAT_R8G8B8A8_UNORM;
            return false;
    }
}

// The post's focus image source after a frame (post_frame): the final pass's texture of ours when one was drawn (it
// reads the room's last outputs: the latest display image), else the last doubled room output in a display format,
// else, after `fallbackAfter` frames in a row with neither, the debug source (the scene colour's slice 1, tonemapped by
// us) until a post source comes back.
// kDebugFallback: only the debug mode's (Options::debugImage); the post path never switches to it.
enum class FocusFrom { kNone, kRoomOutput, kFinalPass, kDebugFallback };
// The shown source changes only once this frame's candidate has been the same for `holdMs` (a frame's gap or a phase
// that comes and goes never flips it; no source for `holdMs` shows the periphery alone). True when `shown` changed.
struct SourceGate {
    FocusFrom shown = FocusFrom::kNone, want = FocusFrom::kNone;
    uint64_t since = 0;  // when `want` became the candidate (ms)
    bool started = false;
};
inline bool source_step(SourceGate& g, FocusFrom candidate, uint64_t nowMs, uint64_t holdMs) {
    if (!g.started || candidate != g.want) {
        g.want = candidate;
        g.since = nowMs;
        g.started = true;
    }
    if (g.want == g.shown || nowMs - g.since < holdMs) return false;
    g.shown = g.want;
    return true;
}
// A frame's candidate: the final pass while one was drawn again within the last `grace` frames (a frame between two
// isn't an absence), else a doubled room output (the post chain), else none.
inline FocusFrom source_candidate(uint32_t framesSinceFinal, bool roomOutput, bool held, uint32_t grace = 2) {
    if (held) return FocusFrom::kNone;
    if (framesSinceFinal <= grace) return FocusFrom::kFinalPass;
    return roomOutput ? FocusFrom::kRoomOutput : FocusFrom::kNone;
}

// The scene colour the final pass is fed from: a colour render target the stereo passes drew this frame or last (the
// lit scene, by D3D12's bindings: their tally of focus draws). The one the final pass's input descends from in the pass
// graph (`ancestor`) when it is such a target (how 1); else the one of the most colour-like format class, then the most
// focus draws (how 2); none: how 0.
struct SceneCandidate {
    const void* room = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t draws = 0;
};
inline const void* pick_scene(const std::vector<SceneCandidate>& c, const void* ancestor, int& how) {
    how = 0;
    if (ancestor)
        for (const SceneCandidate& s : c)
            if (s.room == ancestor && colour_rank(s.format) > 0) return how = 1, ancestor;
    const SceneCandidate* best = nullptr;
    for (const SceneCandidate& s : c) {
        const int rk = colour_rank(s.format);
        if (rk <= 0) continue;
        if (!best || rk > colour_rank(best->format) || (rk == colour_rank(best->format) && s.draws > best->draws))
            best = &s;
    }
    if (best) how = 2;
    return best ? best->room : nullptr;
}
inline const char* focus_from_name(FocusFrom f) {
    switch (f) {
        case FocusFrom::kNone:
            return "none (held)";
        case FocusFrom::kRoomOutput:
            return "the last doubled room output in a display format (its slice 1)";
        case FocusFrom::kFinalPass:
            return "the final pass drawn again into our texture";
        case FocusFrom::kDebugFallback:
            return "the debug source (the scene colour's slice 1, tonemapped by us): no post source";
    }
    return "?";
}

// A full-screen draw's place in slice 1: over the whole atlas (one viewport), scissored to both focus views; over one
// eye, its viewport moved over that eye's focus view (x = eye x focusW) and scissored to it, so a pass that reads by
// SV_Position reads its own focus view with its own eye's constants. False: another viewport (part of an eye).
inline bool post_draw_area(const Geometry& g, const D3D12_VIEWPORT& vp, D3D12_VIEWPORT& outVp, D3D12_RECT& scissor) {
    auto about = [](float a, double b) { return std::fabs(a - b) < 1.0; };
    outVp = vp;
    if (!about(vp.TopLeftY, 0) || !about(vp.Height, g.eyeH) || !g.focusW || !g.focusH) return false;
    if (about(vp.TopLeftX, 0) && about(vp.Width, 2.0 * g.eyeW)) {
        scissor = {0, 0, static_cast<LONG>(2 * g.focusW), static_cast<LONG>(g.focusH)};
        return true;
    }
    for (int e = 0; e < 2; ++e)
        if (about(vp.TopLeftX, e * static_cast<double>(g.eyeW)) && about(vp.Width, g.eyeW)) {
            outVp.TopLeftX = static_cast<float>(e * g.focusW);
            scissor = {static_cast<LONG>(e * g.focusW), 0, static_cast<LONG>((e + 1) * g.focusW),
                       static_cast<LONG>(g.focusH)};
            return true;
        }
    return false;
}

// Focus textures (a texture of the focus views' own size, 2 x focusW by focusH): a full-screen draw over the whole atlas
// drawn over the whole focus texture instead (a UV over the viewport then spans the focus views as it spans the eyes in
// the atlas), its depth range kept. False: another viewport (one eye, a part).
inline bool comp_draw_area(const Geometry& g, const D3D12_VIEWPORT& vp, D3D12_VIEWPORT& outVp, D3D12_RECT& scissor) {
    auto about = [](float a, double b) { return std::fabs(a - b) < 1.0; };
    if (!g.focusW || !g.focusH || !about(vp.TopLeftX, 0) || !about(vp.TopLeftY, 0) || !about(vp.Width, 2.0 * g.eyeW) ||
        !about(vp.Height, g.eyeH))
        return false;
    outVp = {0, 0, static_cast<float>(2 * g.focusW), static_cast<float>(g.focusH), vp.MinDepth, vp.MaxDepth};
    scissor = {0, 0, static_cast<LONG>(2 * g.focusW), static_cast<LONG>(g.focusH)};
    return true;
}

// A full-screen draw: a few vertices, one instance (a triangle or a quad over the viewport).
inline bool full_screen_draw(uint32_t vertices, uint32_t instances) {
    return instances == 1 && vertices >= 3 && vertices <= 6;
}

// The veil's resample: atlas UV (u, v) of slice 1 to the eye UV its focus view shows there (remap_rows' pixel map);
// false outside both focus views (the veil there is read as it is).
inline bool veil_eye_uv(const Geometry& g, double u, double v, double& eu, double& ev) {
    const double ax = u * 2.0 * g.eyeW, ay = v * g.eyeH;
    eu = u;
    ev = v;
    if (!g.focusW || !g.focusH || ay >= g.focusH || ax >= 2.0 * g.focusW || ax < 0 || ay < 0) return false;
    float rows[kRows * 4];
    remap_rows(g, true, rows);
    const int e = ax >= g.focusW ? 1 : 0;
    const float* m = rows + 8 + 8 * e;
    eu = (m[2] + (ax - m[0]) * m[4]) / (2.0 * g.eyeW);
    ev = (m[3] + (ay - m[1]) * m[5]) / g.eyeH;
    return true;
}

}  // namespace simqvfr::mv12
