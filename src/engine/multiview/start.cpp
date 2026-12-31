#include "engine/multiview/native_fog.h"
// The pieces (root append, twin shaders), and the start: early hooks, the session, per-frame logs.
#include "engine/multiview/start.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/fog_tail.h"

#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/deferred_submit.h"
#include "engine/multiview/live_mirror.h"
#include "engine/dxil_sky.h"
#include "engine/multiview/sky_eye.h"

namespace simqvfr::mv12 {

// ---- the pieces ----

bool append_root_cbv(const void* blob, size_t size, uint32_t reg, uint32_t space, std::vector<uint8_t>& out,
                     uint32_t& index, std::string& why) {
    uint32_t none = 0;
    return append_root_params(blob, size, reg, space, 0, out, index, none, why);
}

bool append_root_params(const void* blob, size_t size, uint32_t reg, uint32_t space, uint32_t maskSpace,
                        std::vector<uint8_t>& out, uint32_t& index, uint32_t& maskIndex, std::string& why) {
    maskIndex = UINT32_MAX;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
    if (!blob || !size || FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&des)))) {
        why = "not a root signature D3D12 reads";
        return false;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (FAILED(des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) || !v) {
        why = "its 1.1 form unavailable";
        return false;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& d = v->Desc_1_1;
    if (d.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) {
        why = "a local root signature";
        return false;
    }
    uint32_t dwords = 0;
    bool maskSpaceUsed = false;  // (the mask table's space taken by the game: no table, its twins read no masks)
    for (UINT i = 0; i < d.NumParameters; ++i) {
        const D3D12_ROOT_PARAMETER1& p = d.pParameters[i];
        switch (p.ParameterType) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                dwords += 1;
                for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r)
                    maskSpaceUsed = maskSpaceUsed || p.DescriptorTable.pDescriptorRanges[r].RegisterSpace == maskSpace;
                for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r)
                    if (p.DescriptorTable.pDescriptorRanges[r].RegisterSpace == space) {
                        why = "register space " + std::to_string(space) + " already used";
                        return false;
                    }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                dwords += p.Constants.Num32BitValues;
                if (p.Constants.RegisterSpace == space) {
                    why = "register space " + std::to_string(space) + " already used";
                    return false;
                }
                break;
            default:
                dwords += 2;
                if (p.Descriptor.RegisterSpace == space) {
                    why = "register space " + std::to_string(space) + " already used";
                    return false;
                }
                break;
        }
    }
    for (UINT i = 0; i < d.NumStaticSamplers; ++i)
        if (d.pStaticSamplers[i].RegisterSpace == space) {
            why = "register space " + std::to_string(space) + " already used (a static sampler)";
            return false;
        }
    if (dwords + 2 > 64) {
        why = "its 64-DWORD budget full (" + std::to_string(dwords) + " used)";
        return false;
    }
    std::vector<D3D12_ROOT_PARAMETER1> params(d.pParameters, d.pParameters + d.NumParameters);
    D3D12_DESCRIPTOR_RANGE1 privateRange{};
    if (volume_rule_asked()) fog_tail::extend(params.data(), d.NumParameters, privateRange);
    D3D12_ROOT_PARAMETER1 ours{};
    ours.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    ours.Descriptor = {reg, space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
    ours.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params.push_back(ours);
    // Focus screen masks: our table of slice-1 views (8 SRVs, pixel stage), after our CBV; the game's root signature
    // keeps its own parameters as they were.
    const D3D12_DESCRIPTOR_RANGE1 maskRange{
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
        dxil::kMaskSlots,
        0,
        maskSpace,
        D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
        0};
    if (maskSpace && !maskSpaceUsed && dwords + 3 <= 64) {
        for (UINT i = 0; i < d.NumStaticSamplers; ++i)
            maskSpaceUsed = maskSpaceUsed || d.pStaticSamplers[i].RegisterSpace == maskSpace;
        if (!maskSpaceUsed) {
            D3D12_ROOT_PARAMETER1 table{};
            table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            table.DescriptorTable = {1, &maskRange};
            table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            params.push_back(table);
            maskIndex = d.NumParameters + 1;
        }
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy{};
    copy.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    copy.Desc_1_1 = d;
    copy.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
    copy.Desc_1_1.pParameters = params.data();
    ComPtr<ID3DBlob> serialized, errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&copy, &serialized, &errors))) {
        why = errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize())
                     : "serializing failed";
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(serialized->GetBufferPointer());
    out.assign(p, p + serialized->GetBufferSize());
    index = d.NumParameters;
    return true;
}

bool is_stereo_vs(const D3D12_SHADER_BYTECODE& vs) {
    return stereo_signature(vs.pShaderBytecode, vs.BytecodeLength);
}

bool tiles_asked();  // (below)

std::string twin_cache_key(const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps, uint32_t space,
                           uint32_t reg, uint32_t version, bool perEye, bool screenMasks, bool focusFlag,
                           bool mipBias) {
    // The options the twin rewrite runs with (twin_shaders), hashed: a change to them names new files too.
    char options[160];
    std::snprintf(options, sizeof(options),
                  perEye      ? "per-eye-pair flag array view first1 s%u r%u"
                  : focusFlag ? "stereo-quad flag array view first2 s%u r%u"
                              : "stereo-quad doubled array view first2 s%u r%u",
                  space, reg);
    if (screenMasks)  // (the focus screen masks' rules: their own files; without them the names stay as they were)
        std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " masks%u-r3%s live2",
                      dxil::kMaskSpace, perEye ? " producer-live1" : "");  // (r2: each read checks its own index;
    // live1: a producer's eye-size reads x the live share, row 15.zw: only the per-eye twins' files made again;
    // live2: the game's mask reads in a focus view x the live share, row 15.zw)
    if (mipBias)  // (the per-view mip bias: their own files)
        std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " mipbias-r1");
    // (tiles2: the pixel shader twin's screen-tile lookups at the live tile in a focus view, row 14, only where live
    // eyes can happen: a session without them keeps its twins and their files as they were)
    if (tiles_asked()) std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " tiles2");
    // (reads1: the twin's screen reads by an index at the live share in a focus view, row 15.zw; the same sessions)
    // (reads3: clamped from below too, the coarser mip's texel, the indexes named in the sidecar; the share in row
    // 15.xy, ace_multiview_live_read_fix's own)
    if (tiles_asked()) std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " reads3");
    // (sky1: the sky eye fix's samples at the eye's screen UV remapped per eye, rows 10-13; only in a session that asked
    // for it at launch: every other session's twins and files as they were)
    if (sky_eye_rule_asked())
        std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " sky1");
    // (skyown2: the sky's own map per eye, rows 11 and 13, a half-written pair none; only a session that asked)
    if (sky_own_rule_asked())
        std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " skyown2");
    if (volume_rule_asked())
        std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " stereo-volume-2");
    const D3D12_SHADER_BYTECODE o{options, std::strlen(options)};
    return hash_name(vs) + "-" + hash_name(ps) + "-v" + std::to_string(version) + "-" + hash_name(o).substr(0, 8);
}

// Focus screen masks: what a twin's rules did, beside its shaders in the cache (a text file: the reads, the producer's
// bindings), so a cache hit knows it without a rewrite.
std::string masks_text(const TwinShaders& t) {
    std::string out = "reads " + std::to_string(t.maskReads.size()) + "\n";
    for (const dxil::MaskRead& r : t.maskReads)
        out += std::to_string(r.cbSpace) + " " + std::to_string(r.cbReg) + " " + std::to_string(r.reg) + " " +
               std::to_string(r.comp) + " " + std::to_string(r.srvSpace) + " " + std::to_string(r.srvLower) + " " +
               std::to_string(r.slot) + "\n";
    out += "producer " + std::to_string(t.producer ? 1 : 0) + "\nmapped " + std::to_string(t.producerMapped.size());
    for (const uint32_t b : t.producerMapped) out += " " + std::to_string(b);
    out += "\nunmapped " + std::to_string(t.producerUnmapped.size());
    for (const uint32_t b : t.producerUnmapped) out += " " + std::to_string(b);
    return out + "\nwhy " + t.producerWhy + "\n";
}
bool masks_parse(const std::vector<uint8_t>& bytes, TwinShaders& t) {
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string word;
    size_t n = 0;
    if (!(in >> word >> n) || word != "reads" || n > 64) return false;
    t.maskReads.resize(n);
    for (dxil::MaskRead& r : t.maskReads)  // (a damaged file: a rewrite instead)
        if (!(in >> r.cbSpace >> r.cbReg >> r.reg >> r.comp >> r.srvSpace >> r.srvLower >> r.slot) || r.reg < 0 ||
            r.reg >= 4096 || r.comp < 0 || r.comp > 3 || r.slot != dxil::mask_slot(r.cbReg, r.reg, r.comp))
            return false;
    int producer = 0;
    if (!(in >> word >> producer) || word != "producer") return false;
    t.producer = producer != 0;
    for (auto* list : {&t.producerMapped, &t.producerUnmapped}) {
        if (!(in >> word >> n) || n > 64) return false;
        list->resize(n);
        for (uint32_t& b : *list)
            if (!(in >> b)) return false;
    }
    if (!(in >> word) || word != "why") return false;
    std::getline(in, t.producerWhy);
    if (!t.producerWhy.empty() && t.producerWhy[0] == ' ') t.producerWhy.erase(0, 1);
    return !(t.producer && t.producerMapped.empty());
}

// Screen tiles only where live eyes can happen (Options::liveEyes): elsewhere the twins and their files as before.
bool tiles_asked() {
    return opts.liveEyes;
}
// Screen tiles: a twin's lookups rewritten, left and stray, and a refusal of the rule, beside its shaders ("tiles
// <rewritten> <left> <stray>", "why <text>", "refused <text>").
std::string tiles_text(const TwinShaders& t) {
    return "tiles " + std::to_string(t.tileLookups) + " " + std::to_string(t.tileLeft) + " " +
           std::to_string(t.tileStray) + "\nwhy " + t.tileWhy + "\nrefused " + t.tileRefused + "\n";
}
bool tiles_parse(const std::vector<uint8_t>& bytes, TwinShaders& t) {
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string word;
    if (!(in >> word >> t.tileLookups >> t.tileLeft >> t.tileStray) || word != "tiles" || t.tileLookups < 0 ||
        t.tileLeft < 0 || t.tileStray < 0)
        return false;
    for (std::string* text : {&t.tileWhy, &t.tileRefused}) {
        if (!(in >> word) || word != (text == &t.tileWhy ? "why" : "refused")) return false;
        std::getline(in, *text);
        if (!text->empty() && (*text)[0] == ' ') text->erase(0, 1);
    }
    return true;
}
// Screen reads: a twin's reads rewritten, moved, left, alike, not at the position, why and a refusal, beside its
// shaders ("reads <live> <moved> <left> <alike> <notAtPos>", "why <text>", "refused <text>").
std::string reads_text(const TwinShaders& t) {
    return "reads " + std::to_string(t.readsLive) + " " + std::to_string(t.readsMoved) + " " +
           std::to_string(t.readsLeft) + " " + std::to_string(t.readsAlike) + " " + std::to_string(t.readsNotAtPos) +
           "\nwhy " + t.readsWhy + "\nrefused " + t.readsRefused + "\nat " + std::to_string(t.readsAt.size()) +
           [&] {
               std::string at;
               for (const dxil::MaskRead& m : t.readsAt)
                   at += " " + std::to_string(m.cbReg) + " " + std::to_string(m.reg) + " " + std::to_string(m.comp);
               return at;
           }() +
           "\n";
}
bool reads_parse(const std::vector<uint8_t>& bytes, TwinShaders& t) {
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string word;
    if (!(in >> word >> t.readsLive >> t.readsMoved >> t.readsLeft >> t.readsAlike >> t.readsNotAtPos) ||
        word != "reads" || t.readsLive < 0 || t.readsMoved < 0 || t.readsLeft < 0 || t.readsAlike < 0 ||
        t.readsNotAtPos < 0)
        return false;
    for (std::string* text : {&t.readsWhy, &t.readsRefused}) {
        if (!(in >> word) || word != (text == &t.readsWhy ? "why" : "refused")) return false;
        std::getline(in, *text);
        if (!text->empty() && (*text)[0] == ' ') text->erase(0, 1);
    }
    size_t n = 0;
    if (!(in >> word >> n) || word != "at" || n > 256) return false;
    t.readsAt.resize(n);
    for (dxil::MaskRead& m : t.readsAt)
        if (!(in >> m.cbReg >> m.reg >> m.comp) || m.reg < 0 || m.reg >= 4096 || m.comp < 0 || m.comp > 3) return false;
    return true;
}
// Each pixel shader with screen reads named once a session (one left: a warning), the counts kept for the summary.
std::mutex readsSaidLock;
std::unordered_set<uint64_t> readsSaid;
std::atomic<uint64_t> readShaders{0}, readsMade{0}, readShadersLeft{0}, readsLeftAll{0}, readsAlikeAll{0},
    readsNotAtPosAll{0};
std::map<std::string, uint64_t> readsAtAll;  // under readsSaidLock: "b1 90.z" -> the reads rewritten through it
void note_reads(const TwinShaders& t, const D3D12_SHADER_BYTECODE& ps) {
    if ((!t.readsLive && !t.readsLeft && !t.readsAlike && !t.readsNotAtPos && t.readsRefused.empty()) ||
        !ps.pShaderBytecode)
        return;
    const uint64_t h = live_hash(ps.pShaderBytecode, ps.BytecodeLength);
    {
        std::lock_guard<std::mutex> lock(readsSaidLock);
        if (!readsSaid.insert(h).second) return;
        for (const dxil::MaskRead& m : t.readsAt)
            ++readsAtAll["b" + std::to_string(m.cbReg) + " " + std::to_string(m.reg) + "." + "xyzw"[m.comp & 3]];
    }
    const auto u = [](int v) { return static_cast<uint64_t>(v); };
    readShaders.fetch_add(t.readsLive ? 1 : 0, std::memory_order_relaxed);
    readsMade.fetch_add(u(t.readsLive), std::memory_order_relaxed);
    readsAlikeAll.fetch_add(u(t.readsAlike), std::memory_order_relaxed);
    readsNotAtPosAll.fetch_add(u(t.readsNotAtPos), std::memory_order_relaxed);
    if (t.readsLeft) {
        readShadersLeft.fetch_add(1, std::memory_order_relaxed);
        readsLeftAll.fetch_add(u(t.readsLeft), std::memory_order_relaxed);
        static std::atomic<int> leftSaid{0};
        if (leftSaid.fetch_add(1) < 64)
            logf(
                "d3d12 multiview: live mask fix: WARNING: ps %016llx: %d screen read(s) by an index left as the "
                "game's (%s): read at the launch layout while live (a form the rule doesn't know: a game update?)",
                static_cast<unsigned long long>(h), t.readsLeft, t.readsWhy.c_str());
    }
    if (!t.readsRefused.empty()) {
        static std::atomic<int> refusedSaid{0};
        if (refusedSaid.fetch_add(1) < 64)
            logf(
                "d3d12 multiview: live mask fix: WARNING: ps %016llx: its twin made without the screen-read rule "
                "(%s): its reads by an index at a screen UV read the launch layout while live%s",
                static_cast<unsigned long long>(h), t.readsRefused.c_str(),
                t.fromCache ? " (from the disk cache)" : "");
    }
    if (t.readsAlike && !t.readsLive) {
        static std::atomic<int> alikeSaid{0};
        if (alikeSaid.fetch_add(1) < 8)
            logf(
                "d3d12 multiview: live mask fix: ps %016llx: %d read(s) at a position-derived UV looked alike but "
                "left as they are (%s)",
                static_cast<unsigned long long>(h), t.readsAlike, t.readsWhy.c_str());
    }
    static std::atomic<int> madeSaid{0};
    if (t.readsLive && madeSaid.fetch_add(1) < 12)
        logf(
            "d3d12 multiview: live mask fix: ps %016llx: %d screen read(s) by an index at the live share for the "
            "focus views (%d past pos / size: an offset, a select, a clamp; %d looked alike, %d not at the position, "
            "left as they are)%s",
            static_cast<unsigned long long>(h), t.readsLive, t.readsMoved, t.readsAlike, t.readsNotAtPos,
            t.fromCache ? " (from the disk cache)" : "");
}
void read_counts(uint64_t& shaders, uint64_t& reads, uint64_t& shadersLeft, uint64_t& left, uint64_t& alike,
                 uint64_t& notAtPos, std::string& at) {
    {
        std::lock_guard<std::mutex> lock(readsSaidLock);
        at.clear();
        for (const auto& [where, n] : readsAtAll) at += (at.empty() ? "" : ", ") + where + " x" + std::to_string(n);
    }
    shaders = readShaders.load(std::memory_order_relaxed);
    reads = readsMade.load(std::memory_order_relaxed);
    shadersLeft = readShadersLeft.load(std::memory_order_relaxed);
    left = readsLeftAll.load(std::memory_order_relaxed);
    alike = readsAlikeAll.load(std::memory_order_relaxed);
    notAtPos = readsNotAtPosAll.load(std::memory_order_relaxed);
}

// Each pixel shader with screen-tile lookups named once a session (the lookups left as the game's: a warning, a form
// the rule doesn't know, likely a game update), the counts kept for the frame's summary line.
std::mutex tilesSaidLock;
std::unordered_set<uint64_t> tilesSaid;
std::atomic<uint64_t> tileShaders{0}, tileLookupsMade{0}, tileShadersLeft{0}, tileLookupsLeft{0}, tileStrays{0};
void note_tiles(const TwinShaders& t, const D3D12_SHADER_BYTECODE& ps) {
    if ((!t.tileLookups && !t.tileLeft && !t.tileStray && t.tileRefused.empty()) || !ps.pShaderBytecode) return;
    const uint64_t h = live_hash(ps.pShaderBytecode, ps.BytecodeLength);
    {
        std::lock_guard<std::mutex> lock(tilesSaidLock);
        if (!tilesSaid.insert(h).second) return;
    }
    tileShaders.fetch_add(1, std::memory_order_relaxed);
    tileLookupsMade.fetch_add(static_cast<uint64_t>(t.tileLookups), std::memory_order_relaxed);
    tileStrays.fetch_add(static_cast<uint64_t>(t.tileStray), std::memory_order_relaxed);
    if (t.tileLeft) {
        tileShadersLeft.fetch_add(1, std::memory_order_relaxed);
        tileLookupsLeft.fetch_add(static_cast<uint64_t>(t.tileLeft), std::memory_order_relaxed);
        static std::atomic<int> leftSaid{0};
        if (leftSaid.fetch_add(1) < 64)
            logf(
                "d3d12 multiview: live tile fix: WARNING: ps %016llx: %d screen-tile lookup(s) left as the game's "
                "(%s): "
                "read at the launch layout's tile while live (a form the rule doesn't know: a game update?)",
                static_cast<unsigned long long>(h), t.tileLeft, t.tileWhy.c_str());
    }
    if (!t.tileRefused.empty()) {
        static std::atomic<int> refusedSaid{0};
        if (refusedSaid.fetch_add(1) < 64)
            logf(
                "d3d12 multiview: live tile fix: WARNING: ps %016llx: its twin made without the tile rule (%s): its "
                "lookups read the launch layout's tile while live%s",
                static_cast<unsigned long long>(h), t.tileRefused.c_str(), t.fromCache ? " (from the disk cache)" : "");
    }
    if (t.tileStray) {
        static std::atomic<int> straySaid{0};
        if (straySaid.fetch_add(1) < 8)
            logf(
                "d3d12 multiview: live tile fix: ps %016llx: %d pixel / 16 value(s) not a tile list's lookup: left as "
                "they are",
                static_cast<unsigned long long>(h), t.tileStray);
    }
    static std::atomic<int> madeSaid{0};
    if (t.tileLookups && madeSaid.fetch_add(1) < 12)
        logf("d3d12 multiview: live tile fix: ps %016llx: %d screen-tile lookup(s) rewritten for the focus views%s",
             static_cast<unsigned long long>(h), t.tileLookups, t.fromCache ? " (from the disk cache)" : "");
}
void tile_counts(uint64_t& shaders, uint64_t& lookups, uint64_t& shadersLeft, uint64_t& lookupsLeft, uint64_t& strays) {
    strays = tileStrays.load(std::memory_order_relaxed);
    shaders = tileShaders.load(std::memory_order_relaxed);
    lookups = tileLookupsMade.load(std::memory_order_relaxed);
    shadersLeft = tileShadersLeft.load(std::memory_order_relaxed);
    lookupsLeft = tileLookupsLeft.load(std::memory_order_relaxed);
}

// The sky eye fix: a twin's remapped samples, why none, and why the rule was refused, beside its shaders.
std::string sky_text(const TwinShaders& t) {
    return "sky " + std::to_string(t.skySamples) + "\nwhy " + t.skyWhy + "\nrefused " + t.skyRefused + "\n" +
           (sky_own_rule_asked() ? "own " + std::to_string(t.skyOwnHandles) + "\n" : std::string()) +
           (volume_rule_asked() ? "volume " + std::to_string(int(t.volumeRead)) + "\n" : std::string());
}
bool sky_parse(const std::vector<uint8_t>& bytes, TwinShaders& t) {
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string word;
    if (!(in >> word >> t.skySamples) || word != "sky" || t.skySamples < 0) return false;
    for (std::string* text : {&t.skyWhy, &t.skyRefused}) {
        if (!(in >> word) || word != (text == &t.skyWhy ? "why" : "refused")) return false;
        std::getline(in, *text);
        if (!text->empty() && (*text)[0] == ' ') text->erase(0, 1);
    }
    if (sky_own_rule_asked() && (!(in >> word >> t.skyOwnHandles) || word != "own" || t.skyOwnHandles < 0))
        return false;
    t.volumeRead = false;
    if (volume_rule_asked()) {
        std::string value;
        if (!(in >> word >> value) || word != "volume" || (value != "0" && value != "1")) return false;
        t.volumeRead = value == "1";
    }
    return true;
}
// One line a pixel shader and twin kind: what the sky rule did in its twin (or why not), when it met a sky.
std::mutex skySaidLock;
std::set<std::pair<uint64_t, bool>> skySaid;
void note_sky(const TwinShaders& t, const D3D12_SHADER_BYTECODE& ps, bool focusFlag) {
    if ((!t.skySamples && t.skyRefused.empty()) || !ps.pShaderBytecode) return;
    const uint64_t h = live_hash(ps.pShaderBytecode, ps.BytecodeLength);
    {
        std::lock_guard<std::mutex> lock(skySaidLock);
        if (skySaid.size() > 64 || !skySaid.insert({h, focusFlag}).second) return;
    }
    if (t.skySamples)
        logf(
            "d3d12 multiview: sky eye fix: ps %016llx: %d sample(s) at its eye's screen UV remapped per eye in its %s "
            "twin (%s)%s",
            static_cast<unsigned long long>(h), t.skySamples, focusFlag ? "focus-flag" : "doubled",
            t.fromCache ? "from the disk cache" : "rewritten",
            sky_own_rule_asked() ? ("; sky own map: " + std::to_string(t.skyOwnHandles) +
                                    " bindless handle(s) look up the right eye's index")
                                       .c_str()
                                 : "");
    else
        logf(
            "d3d12 multiview: sky eye fix: ps %016llx: its %s twin made without the sky rule (refused: %s): the "
            "game's sky reads in all four views",
            static_cast<unsigned long long>(h), focusFlag ? "focus-flag" : "doubled", t.skyRefused.c_str());
}

// Texture detail per view: whether a cached twin's pixel shader carries the bias ("biased <samples>", or "without
// <why>"), beside its shaders.
bool bias_parse(const std::vector<uint8_t>& bytes, TwinShaders& t) {
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string word;
    if (!(in >> word)) return false;
    if (word == "biased") return static_cast<bool>(in >> t.biasedSamples) && (t.biased = true);
    if (word != "without") return false;
    std::getline(in, t.biasWhy);
    if (!t.biasWhy.empty() && t.biasWhy[0] == ' ') t.biasWhy.erase(0, 1);
    return !t.biasWhy.empty();
}

std::atomic<uint32_t> twinRuleFaults{0};  // (the tests: twin_rule_faults_for_tests)
void twin_rule_faults_for_tests(uint32_t bits) {
    twinRuleFaults.store(bits);
}
TwinShaders twin_shaders(const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps, uint32_t space, uint32_t reg,
                         const std::wstring& cacheDir, bool perEye, bool screenMasks, bool focusFlag, bool mipBias) {
    TwinShaders t;
    const std::string key =
        twin_cache_key(vs, ps, space, reg, kTwinRewriteVersion, perEye, screenMasks, focusFlag, mipBias);
    const std::filesystem::path dir(cacheDir);
    if (!cacheDir.empty()) {
        std::vector<uint8_t> v, p, mk, bk, tk, rk, sk;
        if (read_file(dir / (key + ".vs.dxil"), v) && read_file(dir / (key + ".ps.dxil"), p) &&
            (!tiles_asked() || (read_file(dir / (key + ".tiles.txt"), tk) && tiles_parse(tk, t))) &&
            (!tiles_asked() || (read_file(dir / (key + ".reads.txt"), rk) && reads_parse(rk, t))) &&
            (!sky_eye_rule_asked() || (read_file(dir / (key + ".sky.txt"), sk) && sky_parse(sk, t))) &&
            dxil::is_dxil_container(v.data(), v.size()) && (p.empty() || dxil::is_dxil_container(p.data(), p.size())) &&
            (!screenMasks || (read_file(dir / (key + ".masks.txt"), mk) && masks_parse(mk, t))) &&
            (!mipBias || (read_file(dir / (key + ".bias.txt"), bk) && bias_parse(bk, t)))) {
            t.vs = std::move(v);
            t.ps = std::move(p);
            t.fromCache = true;
            note_tiles(t, ps);
            note_reads(t, ps);
            note_sky(t, ps, focusFlag);
            return t;
        }
        t = TwinShaders{};  // (a sidecar half read: a rewrite)
    }
    const dxil::DxcStatus& dxc = dxil::dxc_load();
    if (!dxc.compiler) {
        t.why = dxc.error;
        return t;
    }
    dxil::Options o;
    o.transform = perEye ? dxil::Transform::kPerEyeToPair : dxil::Transform::kStereoToQuad;
    // (a stereo twin is drawn with doubled instances: its focus is the instance's bit 0; a focus-flag one, row 6.x)
    o.focusFromFlag = perEye || focusFlag;
    o.arrayIndex = true;
    o.viewOutput = true;  // the view on a row free in both the VS's outputs and the PS's inputs
    int vsIn = 0, vsOut = 0, psIn = 0, psOut = 0;
    dxil::signature_free_rows(static_cast<const uint8_t*>(vs.pShaderBytecode), vs.BytecodeLength, vsIn, vsOut);
    if (ps.pShaderBytecode && ps.BytecodeLength)
        dxil::signature_free_rows(static_cast<const uint8_t*>(ps.pShaderBytecode), ps.BytecodeLength, psIn, psOut);
    o.viewRow = std::max(vsOut, psIn);
    o.space = space;
    o.reg = reg;
    o.hash = dxc.validator ? dxil::Hash::kValidator : dxil::Hash::kBypass;
    t.maskReads.clear();
    t.producerMapped.clear();
    t.producerUnmapped.clear();
    const dxil::Result v = dxil::rewrite(static_cast<const uint8_t*>(vs.pShaderBytecode), vs.BytecodeLength, o);
    if (!v.error.empty()) {
        t.why = "vertex shader: " + v.error;
        return t;
    }
    t.vs = v.container;
    if (ps.pShaderBytecode && ps.BytecodeLength) {
        dxil::Options po = o;
        po.transform = dxil::Transform::kPixelFocusToEye;
        po.firstFocusViewport = perEye ? 1 : 2;
        po.linkedVs = t.vs.data();
        po.linkedVsSize = t.vs.size();
        po.volumeTaps = static_cast<uint8_t>(
            !perEye && volume_rule_asked() ? fog_native::taps(live_hash(ps.pShaderBytecode, ps.BytecodeLength)) : 0);
        po.screenMasks = screenMasks;
        po.maskProducer = screenMasks && perEye;  // (the producer is a per-eye pass)
        po.mipBias = mipBias;
        po.screenTiles = tiles_asked();
        po.screenReads = tiles_asked();
        // The sky eye fix: the linked vertex shader's output that is its eye's screen UV (dxil_sky.h), if any. A per-eye
        // twin draws the focus views only (its eyes the game's pipeline): never there, all four views or none.
        if (!perEye && sky_eye_rule_asked()) {
            const std::string vsIr =
                dxil::disassemble(static_cast<const uint8_t*>(vs.pShaderBytecode), vs.BytecodeLength);
            const dxil::EyeUvShape uv = vsIr.empty() ? dxil::EyeUvShape{} : dxil::eye_uv_shape(vsIr);
            po.skyEye = uv.found;
            po.skyOwnMap = uv.found && sky_own_rule_asked();
            po.skyUvName = uv.name, po.skyUvRow = uv.row, po.skyUvCol = uv.col, po.skyUvX = uv.compX,
            po.skyUvY = uv.compY;
            if (!uv.found) t.skyWhy = "no eye screen UV output: " + uv.why;
        } else {
            t.skyWhy = perEye ? "a per-eye twin (its eyes the game's pipeline)" : "not asked";
        }
        // The twin's rules, newest first, dropped until one rewrite takes: the sky rule, the screen-read rule, the tile
        // rule, both, then each again with the bias off (a shader that had a twin before these rules always gets one).
        // What was dropped keeps the error of the last try that had it.
        const dxil::Options all = po;
        dxil::Result p;
        std::string readsErr, tilesErr, biasErr, skyErr;
        for (int bias = all.mipBias ? 1 : 0; bias >= 0; --bias) {
            for (int drop = 0; drop < 8; ++drop) {
                dxil::Options a = all;
                a.mipBias = bias != 0;
                a.skyEye = all.skyEye && !(drop & 1);
                a.screenReads = all.screenReads && !(drop & 2);
                a.screenTiles = all.screenTiles && !(drop & 4);
                if ((drop & 1) && !all.skyEye) continue;  // (a rule not asked: nothing to drop)
                if ((drop & 2) && !all.screenReads) continue;
                if ((drop & 4) && !all.screenTiles) continue;
                p = dxil::rewrite(static_cast<const uint8_t*>(ps.pShaderBytecode), ps.BytecodeLength, a);
                po = a;
                if (const uint32_t f = twinRuleFaults.load(std::memory_order_relaxed);
                    f && p.error.empty() &&
                    ((f & 1 && a.screenReads) || (f & 2 && a.screenTiles) || (f & 4 && a.mipBias) || (f & 8) ||
                     (f & 16 && a.skyEye && p.skySamples)))
                    p.error = "a fault the tests asked for";
                if (p.error.empty()) break;
                if (a.skyEye) skyErr = p.error;
                if (a.screenReads) readsErr = p.error;
                if (a.screenTiles) tilesErr = p.error;
                if (a.mipBias) biasErr = p.error;
            }
            if (p.error.empty()) break;
        }
        if (p.error.empty()) {
            if (all.skyEye && !po.skyEye) t.skyRefused = skyErr;
            if (all.screenReads && !po.screenReads) t.readsRefused = readsErr;
            if (all.screenTiles && !po.screenTiles) t.tileRefused = tilesErr;
            if (all.mipBias && !po.mipBias) t.biasWhy = biasErr;
        } else if (mipBias) {
            t.biasWhy = biasErr;
        }
        if (!p.error.empty()) {
            t.why = "pixel shader: " + p.error;
            t.vs.clear();
            return t;
        }
        if (p.changed) t.ps = p.container;
        t.maskReads = p.maskReads;
        t.producer = p.producer;
        t.producerMapped = p.producerMapped;
        t.producerUnmapped = p.producerUnmapped;
        t.producerWhy = p.producerWhy;
        t.biasedSamples = p.mipBiased;
        t.tileLookups = p.tileLookups;
        t.tileLeft = p.tileLeft;
        t.tileStray = p.tileStray;
        t.tileWhy = p.tileWhy;
        t.readsLive = p.readsLive;
        t.readsMoved = p.readsMoved;
        t.readsLeft = p.readsLeft;
        t.readsAlike = p.readsAlike;
        t.readsNotAtPos = p.readsNotAtPos;
        t.readsWhy = p.readsWhy;
        t.readsAt = p.readsAt;
        t.volumeRead = p.volumeRead;
        t.skySamples = p.skySamples;
        t.skyOwnHandles = p.skyOwnHandles;
        if (po.skyEye && !p.skyWhy.empty()) t.skyWhy = p.skyWhy;
    } else if (mipBias) {
        t.biasWhy = "no pixel shader";
    }
    t.biased = mipBias && t.biasWhy.empty();
    note_tiles(t, ps);
    note_reads(t, ps);
    note_sky(t, ps, focusFlag);
    if (!cacheDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // The pixel shader first: the vertex shader's file is what says the pair is whole.
        const std::string mk = screenMasks ? masks_text(t) : std::string();
        const std::string bk =
            t.biased ? "biased " + std::to_string(t.biasedSamples) + "\n" : "without " + t.biasWhy + "\n";
        const std::string tk = tiles_text(t), rk = reads_text(t), sk = sky_text(t);
        if ((tiles_asked() && !write_file(dir / (key + ".tiles.txt"), std::vector<uint8_t>(tk.begin(), tk.end()))) ||
            (tiles_asked() && !write_file(dir / (key + ".reads.txt"), std::vector<uint8_t>(rk.begin(), rk.end()))) ||
            (sky_eye_rule_asked() &&
             !write_file(dir / (key + ".sky.txt"), std::vector<uint8_t>(sk.begin(), sk.end()))) ||
            (screenMasks && !write_file(dir / (key + ".masks.txt"), std::vector<uint8_t>(mk.begin(), mk.end()))) ||
            (mipBias && !write_file(dir / (key + ".bias.txt"), std::vector<uint8_t>(bk.begin(), bk.end()))) ||
            !write_file(dir / (key + ".ps.dxil"), t.ps) || !write_file(dir / (key + ".vs.dxil"), t.vs))
            logf("d3d12 multiview: the twin cache %ls isn't writable: twins are rewritten each launch",
                 cacheDir.c_str());
    }
    return t;
}

// ---- start, session, frames ----

// The queue's ExecuteCommandLists (F1b: our heap-tail slots and probes stamped with our fence as the game submits).
bool hook_queue(ID3D12Device* d) {
    ComPtr<ID3D12CommandQueue> q;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    return SUCCEEDED(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) &&
           vtable_hook(*reinterpret_cast<void***>(q.Get()), simqvfr_slot_ExecuteCommandLists(), &executeHook,
                       &executeOriginal);
}
uint32_t askedStages = 0;  // the stages the mod asked for at early (the tests switch opts.stages after)
bool early(const Options& o) {
    if (hooked.load()) return true;
    opts = o;
    if (!opts.executeHook) opts.ringByFrames = true;  // (no submission seen: slots freed by frames)
    if (opts.postChain && !opts.roomsExtra) {  // (the chain's compute outputs and copy destinations need their slice)
        opts.roomsExtra = true;
        log_line(
            "d3d12 multiview: rooms for UAV and plain atlas textures ON: the post chain needs them "
            "(ace_multiview_post_chain=1 turns ace_multiview_rooms_extra on)");
    }
    askedStages = o.stages;
    fg_early();  // (frame generation's inputs: on or off, and why)
    mipTwins.store(opts.peripheryMip);
    log_line(opts.peripheryMip
                 ? "d3d12 multiview: periphery texture detail: ON (the mod's opt-in): every stereo twin's pixel shader "
                   "adds a per-view mip bias to its implicit-LOD samples (the eyes' live, the focus views' 0); split "
                   "lists draw their eyes by the focus-flag twin; per-eye draws stay the game's"
                 : "d3d12 multiview: periphery texture detail: off (no mod opt-in, or ace_multiview_periphery_mip=0): "
                   "the twins sample as the game");
    // Focus quality's texture detail: the twins that draw focus views below their output size carry the bias.
    mipFocusTwins.store(opts.focusTextures && focusMipKey.load(std::memory_order_relaxed));
    if (mipFocusTwins.load())
        log_line(
            "d3d12 multiview: focus upscale: texture detail: the focus-flag and per-eye twins carry the per-view mip "
            "bias (ace_multiview_focus_mip=1, focus textures on): cache files of their own, rewritten once on the "
            "first launch with it (their lines say \"rewritten\"); 6.z stays 0 at DLAA");
    // Focus screen masks need the heap tail (stage post: our tables live there) and stage per eye (the producer's draw).
    const uint32_t maskStages = kStagePost | kStagePerEye;
    if (opts.screenMasks && ((opts.stages & maskStages) != maskStages || !opts.heapTail)) {
        opts.screenMasks = false;
        log_line(
            "d3d12 multiview: screen masks: OFF: they need stages post and per eye and the heap tail (the focus "
            "views read the eye masks)");
    } else if (opts.screenMasks) {
        log_line(
            "d3d12 multiview: screen masks: ON (focus_screen_masks=1): mask producers made again per eye into the "
            "focus views, the focus twins' mask reads through our table (t0-t7 space998); each index's decision "
            "logged once, a per-second line");
    }
    logf(
        "d3d12 multiview: bisect switches: heap tail %s, heap GetDesc narrowed %s, ExecuteCommandLists hook %s, "
        "rooms for UAV and plain textures %s, slice-1 copies %s",
        o.heapTail ? "on" : "OFF", o.heapGetDesc ? "on" : "OFF", o.executeHook ? "on" : "OFF",
        opts.roomsExtra ? "on" : "OFF (render targets and depth only)", o.sliceCopies ? "on" : "OFF");
    logf("d3d12 multiview: focus textures %s (ace_multiview_focus_textures=%d)%s", o.focusTextures ? "ON" : "off",
         o.focusTextures ? 1 : 0,
         o.focusTextures ? ": a focus size past what the eye holds is drawn at its size in a texture of its own per "
                           "room (every stereo draw split; MSAA rooms stay in slice 1); one that fits stays in slice 1"
                         : ": the focus views in slice 1, a size past the eye scaled down to fit it");
    if (o.vramGuardPercent)
        logf(
            "d3d12 multiview: memory guard %u%% of the process's video memory budget "
            "(ace_multiview_vram_guard_percent; 0 off): %s; over the OS's budget 0.5 s sheds our optional buffers, "
            "the focus views stay on",
            o.vramGuardPercent,
            o.vramGuardRooms ? "a room or a texture of ours past it is made as the game asked or left out "
                               "(ace_multiview_vram_guard_rooms=1); the focus image and its copy are made past it all "
                               "the same"
                             : "past it only our optional buffers (the slice probe, focus culling's, frame "
                               "generation's inputs) are left out; rooms, the focus image and the focus views' "
                               "textures are made past it, logged (ace_multiview_vram_guard_rooms=0)");
    else
        log_line("d3d12 multiview: memory guard OFF (ace_multiview_vram_guard_percent=0)");
    logf("d3d12 multiview: safe validation %s (ace_multiview_validate); heap-tail slots freed by %s",
         o.validate ? "on: each copy, resolve, view and barrier of ours checked against the real desc first, one past "
                      "it refused"
                    : "OFF",
         opts.ringByFrames ? "frames counted (ace_multiview_ring_by_frames=1, or no ExecuteCommandLists hook)"
                           : "a fence of ours on the game's queues");
    logf("d3d12 multiview: post chain %s",
         o.postChain ? "ON (ace_multiview_post_chain=1): every post pass made again on slice 1, the final pass fed "
                       "from that chain"
                     : "off: only the final pass made again, its colour inputs read from the stereo-drawn scene "
                       "colour's slice 1 (the passes between skipped for the focus views; "
                       "ace_multiview_post_chain=1 for the chain)");
    logf(
        "d3d12 multiview: four views by instance doubling: a stereo draw under its twin is one draw of twice the "
        "instances (focus = instance bit 0, the game's id above it; per-instance step rates x2, StartInstanceLocation "
        "as given), an ExecuteIndirect runs from our copy of its arguments with InstanceCount x2; all or none: a "
        "list doubles every stereo draw or none (on after %u clean frames, off with a blocker or a pending twin); "
        "rooms: %s",
        doublingFrames.load(),
        opts.roomsExtra ? "render targets, depth, UAV and plain atlas textures" : "render targets and depth only");
    logf("d3d12 multiview: ExecuteIndirect argument copies %s",
         o.eiBatch ? "batched (ace_multiview_ei_batch=1): one dispatch of ours a run of doubled ExecuteIndirects that "
                     "read the same buffers with no write to them between"
                   : "one dispatch of ours before each doubled ExecuteIndirect (ace_multiview_ei_batch=0)");
    focusCullMode.store(o.focusCull);
    focusCullProofMode.store(o.focusCullProof);
    if (o.focusCull)
        logf("d3d12 multiview: focus cull %u (ace_multiview_focus_cull): %s; margin x%.2f; proof %u (%s)", o.focusCull,
             o.focusCull == 1
                 ? "the game's instance culling run again for the focus boxes into buffers of ours, and every "
                   "stereo draw of a doubling list split (the eyes by the game's pipeline, the focus views by its "
                   "focus-flag twin)"
                 : "every stereo draw of a doubling list split (the eyes by the game's pipeline, the focus views "
                   "by its focus-flag twin), no culling",
             o.focusCullMarginPercent / 100.0, o.focusCullProof,
             o.focusCullProof == 1   ? "the game's frustums kept: our commands must equal the game's"
             : o.focusCullProof == 2 ? "ours must never hold more instances than the game's"
                                     : "off");
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12) d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto create = d3d12 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> d;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)))) {
        log_line("d3d12 multiview: no D3D12 device of our own to reach the runtime's tables: off");
        return false;
    }
    ComPtr<ID3D12Device2> d2;
    ComPtr<ID3D12Device1> d1;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    ComPtr<ID3D12PipelineLibrary> lib;
    if (FAILED(d.As(&d2)) || FAILED(d.As(&d1)) ||
        FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))) ||
        FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l)))) {
        log_line("d3d12 multiview: this D3D12 lacks ID3D12Device2 or a command list: off");
        return false;
    }
    void** dev = *reinterpret_cast<void***>(d.Get());
    void** list = *reinterpret_cast<void***>(l.Get());
    {  // (focus_aa's deferred redraw: the vtables its state hooks go into, now or when the tests ask)
        aaListVtable = list;
        ComPtr<ID3D12GraphicsCommandList1> l1;
        ComPtr<ID3D12GraphicsCommandList2> l2;
        ComPtr<ID3D12GraphicsCommandList5> l5;
        if (SUCCEEDED(l.As(&l1))) aaList1Vtable = *reinterpret_cast<void***>(l1.Get());
        if (SUCCEEDED(l.As(&l2))) aaList2Vtable = *reinterpret_cast<void***>(l2.Get());
        if (SUCCEEDED(l.As(&l5))) aaList5Vtable = *reinterpret_cast<void***>(l5.Get());
        ComPtr<ID3D12GraphicsCommandList3> l3;
        ComPtr<ID3D12GraphicsCommandList4> l4;
        ComPtr<ID3D12GraphicsCommandList6> l6;
        ComPtr<ID3D12GraphicsCommandList8> l8;
        ComPtr<ID3D12GraphicsCommandList9> l9;
        ComPtr<ID3D12GraphicsCommandList10> l10;
        if (SUCCEEDED(l.As(&l3))) grpList3Vtable = *reinterpret_cast<void***>(l3.Get());
        if (SUCCEEDED(l.As(&l4))) grpList4Vtable = *reinterpret_cast<void***>(l4.Get());
        if (SUCCEEDED(l.As(&l6))) grpList6Vtable = *reinterpret_cast<void***>(l6.Get());
        if (SUCCEEDED(l.As(&l8))) grpList8Vtable = *reinterpret_cast<void***>(l8.Get());
        if (SUCCEEDED(l.As(&l9))) grpList9Vtable = *reinterpret_cast<void***>(l9.Get());
        if (SUCCEEDED(l.As(&l10))) grpList10Vtable = *reinterpret_cast<void***>(l10.Get());
    }
    bool ok =
        vtable_hook(dev, simqvfr_slot_CreateCommittedResource(), &committedHook, &committedOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreatePlacedResource(), &placedHook, &placedOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateRootSignature(), &rootHook, &rootOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateGraphicsPipelineState(), &gfxPsoHook, &gfxPsoOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateComputePipelineState(), &computePsoHook, &computePsoOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreatePipelineState(), &streamPsoHook, &streamPsoOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateRenderTargetView(), &rtvHook, &rtvOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateDepthStencilView(), &dsvHook, &dsvOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateShaderResourceView(), &srvHook, &srvOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateUnorderedAccessView(), &uavHook, &uavOriginal) &&
        vtable_hook(dev, simqvfr_slot_CopyDescriptors(), &copyDescriptorsHook, &copyDescriptorsOriginal) &&
        vtable_hook(dev, simqvfr_slot_CopyDescriptorsSimple(), &copySimpleHook, &copySimpleOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateCommandList(), &createListHook, &createListOriginal) &&
        vtable_hook(list, simqvfr_slot_Reset(), &resetHook, &resetOriginal) &&
        vtable_hook(list, simqvfr_slot_Close(), &closeHook, &closeOriginal) &&
        vtable_hook(list, simqvfr_slot_SetPipelineState(), &psoHook, &psoOriginal) &&
        vtable_hook(list, simqvfr_slot_SetGraphicsRootSignature(), &rootSigHook, &rootSigOriginal) &&
        vtable_hook(list, simqvfr_slot_RSSetViewports(), &viewportsHook, &viewportsOriginal) &&
        vtable_hook(list, simqvfr_slot_RSSetScissorRects(), &scissorsHook, &scissorsOriginal) &&
        vtable_hook(list, simqvfr_slot_OMSetRenderTargets(), &omHook, &omOriginal) &&
        vtable_hook(list, simqvfr_slot_ClearRenderTargetView(), &clearRtvHook, &clearRtvOriginal) &&
        vtable_hook(list, simqvfr_slot_ClearDepthStencilView(), &clearDsvHook, &clearDsvOriginal) &&
        vtable_hook(list, simqvfr_slot_DrawInstanced(), &drawHook, &drawOriginal) &&
        vtable_hook(list, simqvfr_slot_DrawIndexedInstanced(), &drawIndexedHook, &drawIndexedOriginal) &&
        vtable_hook(list, simqvfr_slot_ExecuteIndirect(), &indirectHook, &indirectOriginal) &&
        vtable_hook(list, simqvfr_slot_CopyResource(), &copyResourceHook, &copyResourceOriginal) &&
        vtable_hook(list, simqvfr_slot_CopyTextureRegion(), &copyRegionHook, &copyRegionOriginal) &&
        vtable_hook(list, simqvfr_slot_ResourceBarrier(), &barrierHook, &barrierOriginal) &&
        // Instance doubling: command signatures' layouts, the compute arguments our argument copy puts back,
        // and our fence after the game's submissions (the argument ring's blocks freed by it).
        vtable_hook(dev, simqvfr_slot_CreateCommandSignature(), &signatureHook, &signatureOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootSignature(), &computeRootSigHook, &computeRootSigOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootDescriptorTable(), &computeTableHook, &computeTableOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRoot32BitConstant(), &computeConst1Hook, &computeConst1Original) &&
        vtable_hook(list, simqvfr_slot_SetComputeRoot32BitConstants(), &computeConstsHook, &computeConstsOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootConstantBufferView(), &computeCbvHook, &computeCbvOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootShaderResourceView(), &computeSrvHook, &computeSrvOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootUnorderedAccessView(), &computeUavHook, &computeUavOriginal);
    // Our fence after the game's submissions frees our ring slots; without it they're freed by frames counted.
    if (ok && opts.executeHook && !hook_queue(d.Get())) {
        opts.ringByFrames = true;
        log_line(
            "d3d12 multiview: the ExecuteCommandLists hook refused: our ring slots (heap tail, argument ring) freed by "
            "frames counted instead of our fence");
    }
    // Newer entries on the same objects (their methods extend the one vtable): resources, lists, the list's render
    // passes and enhanced barriers; and the pipeline library's loads.
    ComPtr<ID3D12Device4> d4;
    ComPtr<ID3D12Device8> d8;
    ComPtr<ID3D12Device10> d10;
    ComPtr<ID3D12GraphicsCommandList4> l4;
    ComPtr<ID3D12GraphicsCommandList7> l7;
    if (ok && SUCCEEDED(d.As(&d4)))
        ok = vtable_hook(*reinterpret_cast<void***>(d4.Get()), simqvfr_slot_CreateCommittedResource1(), &committed1Hook,
                         &committed1Original) &&
             vtable_hook(*reinterpret_cast<void***>(d4.Get()), simqvfr_slot_CreateCommandList1(), &createList1Hook,
                         &createList1Original);
    if (ok && SUCCEEDED(d.As(&d8)))
        ok = vtable_hook(*reinterpret_cast<void***>(d8.Get()), simqvfr_slot_CreateCommittedResource2(), &committed2Hook,
                         &committed2Original);
    if (ok && SUCCEEDED(d.As(&d10)))
        ok = vtable_hook(*reinterpret_cast<void***>(d10.Get()), simqvfr_slot_CreateCommittedResource3(),
                         &committed3Hook, &committed3Original);
    if (ok && SUCCEEDED(l.As(&l4))) {
        ok = vtable_hook(*reinterpret_cast<void***>(l4.Get()), simqvfr_slot_BeginRenderPass(), &renderPassHook,
                         &renderPassOriginal);
        // (EndRenderPass apart: its refusal turns focus groups off, never the instance)
        endPassVtable = *reinterpret_cast<void***>(l4.Get());
        const bool endOk =
            ok && vtable_hook(endPassVtable, simqvfr_slot_EndRenderPass(), &endPassHook, &endPassOriginal);
        bool groups = true;
        ok = render_pass_hooks(ok, endOk, groups);
        endPassIn = groups;
        if (ok && !endOk)
            log_line(
                "d3d12 multiview: the EndRenderPass hook refused: focus groups off; a list's render pass is taken as "
                "running to its end (our work after one refused as inside it, as without the hook); the rest stays "
                "in");
    }
    if (ok && SUCCEEDED(l.As(&l7)))
        ok = vtable_hook(*reinterpret_cast<void***>(l7.Get()), simqvfr_slot_EnhancedBarrier(), &enhancedBarrierHook,
                         &enhancedBarrierOriginal);
    if (ok && SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib)))) {
        void** lt = *reinterpret_cast<void***>(lib.Get());
        ok = vtable_hook(lt, simqvfr_slot_LoadGraphicsPipeline(), &libGfxHook, &libGfxOriginal) &&
             vtable_hook(lt, simqvfr_slot_LoadComputePipeline(), &libComputeHook, &libComputeOriginal);
        ComPtr<ID3D12PipelineLibrary1> lib1;
        if (ok && SUCCEEDED(lib.As(&lib1)))
            ok = vtable_hook(*reinterpret_cast<void***>(lib1.Get()), simqvfr_slot_LoadPipeline(), &libStreamHook,
                             &libStreamOriginal);
    }
    if (!ok) {
        log_line(
            "d3d12 multiview: a hook refused at instance creation: off (what was hooked passes everything through)");
        failed.store(true);
        return false;
    }
    // The table census's hooks (a diagnostic run) and F1b's stages: dispatches, compute root signatures and arguments,
    // descriptor tables, root UAVs, every CBV/SRV/UAV view and heap recorded. Not for a mod that asks for neither.
    if (opts.census || opts.stages) {
        const bool tablesOk =
            vtable_hook(list, simqvfr_slot_Dispatch(), &dispatchHook, &dispatchOriginal) &&
            vtable_hook(list, simqvfr_slot_SetGraphicsRootDescriptorTable(), &gfxTableHook, &gfxTableOriginal) &&
            vtable_hook(list, simqvfr_slot_SetGraphicsRootUnorderedAccessView(), &gfxUavHook, &gfxUavOriginal) &&
            // (focus_aa's triggers: the deferred redraw's state; focus screen masks: the root CBVs and heaps set)
            // (focus culling: the vertex buffers bound, its focus draws' instances moved to ours)
            // (focus textures: the graphics state their focus groups replay)
            (!(aa_auto() || opts.screenMasks || focusCullMode.load() == 1 || ghostProbeOn.load() ||
               opts.focusTextures) ||
             aa_state_hooks(true)) &&
            vtable_hook(dev, simqvfr_slot_CreateConstantBufferView(), &cbvHook, &cbvOriginal) &&
            vtable_hook(dev, simqvfr_slot_CreateDescriptorHeap(), &heapHook, &heapOriginal) &&
            // (focus culling: copies into the game's culling buffers made into ours; a pass-through while it is off)
            vtable_hook(list, simqvfr_slot_CopyBufferRegion(), &copyBufferHook, &copyBufferOriginal) &&
            (!(opts.stages & kStagePost) ||
             vtable_hook(list, simqvfr_slot_ResolveSubresource(), &resolveHook, &resolveOriginal));
        recording.store(tablesOk);
        logf("d3d12 multiview: tables: %s", tablesOk
                                                ? "their hooks in (dispatches, tables, root arguments, views, heaps)"
                                                : "a hook refused: no census of tables, no F1b stage");
        if (opts.focusTextures) group_said(false);
        if (!tablesOk) opts.stages = 0;
    }
    if (opts.stages)
        logf("d3d12 multiview: stages: post %s, per-eye %s, DLSS %s",
             opts.stages & kStagePost ? "on (full-screen and compute post made again on slice 1)" : "off",
             opts.stages & kStagePerEye ? "on (per-eye draws made again into their eye's focus view)" : "off",
             opts.stages & kStageDlss ? "on (the upscaler's inputs traced to their focus views, its focus outputs "
                                        "handed back into slice 1: the mod upscales)"
                                      : "off");
    hooksTick.store(GetTickCount64());
    hooked.store(true);
    if (!opts.secondDraw || !opts.bind || opts.census)
        logf("d3d12 multiview: switches: second draw %s, room bound %s, census %s",
             opts.secondDraw ? "on" : "OFF (A/B)", opts.bind ? "on" : "OFF (A/B)", opts.census ? "on" : "off");
    logf(
        "d3d12 multiview: on: the eye atlas (%s) gets a second slice; root CBV b%u space%u; twins on a worker (cache "
        "%ls); "
        "debug image %s; enhanced barriers %s, render passes %s on a room texture fail safe",
        opts.eyeW ? (std::to_string(2 * opts.eyeW) + "x" + std::to_string(opts.eyeH)).c_str()
                  : "2 x the eye size offered",
        opts.reg, opts.space, cache_dir().c_str(), opts.debugImage ? "on" : "off",
        l7 ? "followed" : "not in this runtime", l4 ? "followed" : "not in this runtime");
    return true;
}

// Stage 1 reaches slice 1 through views of first slice 1 where the game's shaders declare one layer: proven on WARP and
// NVIDIA. The engine's own default is NVIDIA only (the tests check the lock); the core lifts it for every GPU at a
// mod's start unless [experiment] ace_multiview_post_any_gpu=0 (host_services.cpp mv12_early: post_any_adapter).
void post_adapter(ID3D12Device* d) {
    const LUID luid = d->GetAdapterLuid();
    ComPtr<IDXGIFactory4> f;
    ComPtr<IDXGIAdapter1> a;
    DXGI_ADAPTER_DESC1 desc{};
    const bool known = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) &&
                       SUCCEEDED(f->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a))) && SUCCEEDED(a->GetDesc1(&desc));
    const bool nvidia = known && desc.VendorId == 0x10DE;
    const bool any = post.anyAdapter.load();
    if (!nvidia && !any) post.block.store(1);
    logf("d3d12 multiview: post: adapter %ls (vendor 0x%04x): stage 1 %s", known ? desc.Description : L"unknown",
         known ? desc.VendorId : 0u,
         nvidia ? "on (its slice-1 views proven on NVIDIA)"
         : any  ? "on (every GPU, the default since 2.0.6; its slice-1 views proven on NVIDIA, the slice probe turns "
                  "it off for the session if slice 0 is touched; ace_multiview=0 runs the classic replay)"
                : "OFF on this adapter (ace_multiview_post_any_gpu=0: NVIDIA only; the focus image held, the eyes as "
                  "the game draws them; ace_multiview=0 runs the classic replay)");
}
bool session(ID3D12Device* d, ID3D12CommandQueue* q) {
    if (aa_auto() || opts.focusAa) {  // (focus_aa's objects are a device's: a new session's device makes them again)
        proj_reset_for(d);
        aa_reset_for(d);
    }
    if (opts.screenMasks) masks_reset_for(d);
    if (sky_eye_log_on()) sky_eye_reset_for(d);  // (the sky's measuring: its objects are a device's)
    if (!hooked.load() || !d) return false;
    live_mirror_reset_for(d);  // (the mirror pass's objects are a device's)
    focus_hold_session();      // (the mod's reading of the size to come is a session's)
    if (opts.framegen) fg_makers_stop();  // (a ring maker uses `device`: joined before it changes)
    device = d;
    queue = q;
    if (opts.framegen) fg_session(d);  // (the eyes' scale pass compiled here, at the session: a device's objects)
    if (opts.screenMasks) {  // (the indices' copy compiled here, at the session: never on a game's render thread)
        std::lock_guard<std::mutex> lock(mcap.lock);
        mask_setup();
    }
    {
        auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        DXGI_QUERY_VIDEO_MEMORY_INFO m{};
        if (memory_info(d, m))
            logf("d3d12 multiview: memory guard: at the session the process uses %llu of %llu MB (budget), guard %u%%",
                 u(m.CurrentUsage >> 20), u(m.Budget >> 20), opts.vramGuardPercent);
    }
    AcquireSRWLockExclusive(&viewLock);
    const bool heaps = view_heaps(d);
    ReleaseSRWLockExclusive(&viewLock);
    if (!heaps || !ensure_constants(d)) {
        fail_safe("our view heaps or constants buffer refused at the session");
        return false;
    }
    if (askedStages & kStagePost) post_adapter(d);
    sessionTick.store(GetTickCount64());
    if (opts.gpuProfile) {  // (a diagnostic: off unless mv12_gpu_profile=1; its line says what it does or why not)
        prof::Config c;
        c.stats = opts.gpuProfileStats;
        c.splitPhases = opts.gpuProfileSplitPhases;
        c.maskPhase = opts.gpuProfileMaskPhase && opts.screenMasks;  // (no masks: no phase without them)
        c.settleS = opts.gpuProfileSettleS;
        c.startAfterS = opts.gpuProfileStartS;
        c.phaseS = opts.gpuProfilePhaseS;
        c.cycles = opts.gpuProfileCycles;
        prof::start(d, q, c);
    }
    sessionOk.store(true, std::memory_order_release);
    logf(
        "d3d12 multiview: session: %llu room texture(s), %llu root signature(s) with our constants, %llu twin(s) so "
        "far",
        static_cast<unsigned long long>(count(kRoomTextures)), static_cast<unsigned long long>(count(kRootsAppended)),
        static_cast<unsigned long long>(count(kTwinsMade)));
    return true;
}

void fail_safe(const char* why) {
    if (failed.exchange(true)) return;
    bump(kFailSafe);
    logf(
        "d3d12 multiview: off for the rest of the session (fail-safe): %s. Lists record as the game asks from here; "
        "the room "
        "slices stay (the game's views address slice 0)",
        why ? why : "?");
}
bool active() {
    return is_active();
}

// Each second, the debug image's frame: the rectangle each eye's focus view rendered and the one the compositor places
// that image over (offset_focus_tangents, replay_compose's, from the same centres), both in the eye's tangents (left,
// right, up, down). They match when the centres and the FOV agree; a difference is the misplacement in tangents.
void log_rects() {
    Geometry g;
    if (!debug_geometry(g)) return;
    if (!g.tanKnown) {
        if (say(kSayRect, 2)) log_line("d3d12 multiview: rect: no located FOV yet (eye_tangents): rects not compared");
        return;
    }
    float drawn[2][4], placed[2][4], most = 0;
    for (int e = 0; e < 2; ++e) {
        rendered_tangents(g, e, drawn[e]);
        offset_focus_tangents(g.tan[e], g.box, g.boxY > 0 ? g.boxY : g.box, g.given[e], placed[e]);
        for (int i = 0; i < 4; ++i) most = std::max(most, std::fabs(drawn[e][i] - placed[e][i]));
    }
    logf(
        "d3d12 multiview: rect: eye 0 drawn %.4f %.4f %.4f %.4f composed %.4f %.4f %.4f %.4f; eye 1 drawn %.4f %.4f "
        "%.4f %.4f composed %.4f %.4f %.4f %.4f; most apart %.5f (tangents; centres %s %.3f %.3f / %.3f %.3f, box %.3f "
        "x "
        "%.3f)",
        drawn[0][0], drawn[0][1], drawn[0][2], drawn[0][3], placed[0][0], placed[0][1], placed[0][2], placed[0][3],
        drawn[1][0], drawn[1][1], drawn[1][2], drawn[1][3], placed[1][0], placed[1][1], placed[1][2], placed[1][3],
        most, g.offAxis ? "off axis" : "NDC", g.given[0][0], g.given[0][1], g.given[1][0], g.given[1][1], g.box,
        g.boxY > 0 ? g.boxY : g.box);
}
void doubling_frame() {
    static uint64_t lastBlockers = 0;
    const uint64_t b = blockers.load(), nb = b - lastBlockers;
    lastBlockers = b;
    const int64_t pending = std::max<int64_t>(0, stereoPending.load());
    mode.frames = doublingFrames.load();
    switch (mode.step(nb, static_cast<uint64_t>(pending), refusedDrawn.load())) {
        case DoublingMode::Step::kOn:
            doublingOn.store(true, std::memory_order_release);
            logf(
                "d3d12 multiview: doubling on: %u frame(s) in a row with every stereo draw doubleable and no twin "
                "pending: the lists reset from now on draw every stereo draw by its twin (the eyes and the focus "
                "views)",
                mode.frames);
            break;
        case DoublingMode::Step::kOff:
            doublingOn.store(false, std::memory_order_release);
            if (say(kSayMode, 32))
                logf(
                    "d3d12 multiview: doubling off: last frame %llu stereo draw(s) couldn't be doubled, %lld stereo "
                    "twin(s) pending: the lists reset from now on draw every stereo draw by the game's pipeline (eyes "
                    "intact, no focus views) until %u clean frame(s)",
                    static_cast<unsigned long long>(nb), static_cast<long long>(pending), mode.frames);
            break;
        case DoublingMode::Step::kSessionOff: {
            doublingOn.store(false, std::memory_order_release);
            std::lock_guard<std::mutex> lock(refusedLock);
            logf(
                "d3d12 multiview: doubling off for the session: %s (a stereo pipeline drawn into the room targets "
                "without a twin: its eyes would never come from the twins' set); every stereo draw is the game's",
                refusedWhy.c_str());
            break;
        }
        default:
            break;
    }
}
std::atomic<bool> focusOn{false};
void gate_frame() {
    static uint64_t lastMade = 0, lastAll = 0;
    const uint64_t made = doubledAll.load(), all = stereoRoomDraws.load();
    const uint64_t m = made - lastMade, w = (all - lastAll) > m ? (all - lastAll) - m : 0;
    lastMade = made;
    lastAll = all;
    const CoverageGate::Step step = gate.step(m, w);
    if (step == CoverageGate::Step::kSame) return;
    focusOn.store(step == CoverageGate::Step::kOn, std::memory_order_release);
    const ULONGLONG now = GetTickCount64(), f0 = firstFrameTick.load(), s0 = sessionTick.load();
    if (step == CoverageGate::Step::kOn)
        logf(
            "d3d12 multiview: focus views on: coverage %.2f%% (last frame %llu stereo draws doubled, %llu not), %u "
            "frames in a row at %.1f%% or more, %.1f s after the first frame (%.1f s after the session)",
            gate.last * 100, static_cast<unsigned long long>(m), static_cast<unsigned long long>(w), gate.frames,
            gate.share * 100, f0 ? (now - f0) / 1000.0 : -1.0, s0 ? (now - s0) / 1000.0 : -1.0);
    else
        logf(
            "d3d12 multiview: focus views held back: coverage %.2f%% (%llu stereo draws not doubled: doubling off, a "
            "twin pending, an ExecuteIndirect left alone); the eyes go out without focus views until it is %.1f%% "
            "again for %u frames",
            gate.last * 100, static_cast<unsigned long long>(w), gate.share * 100, gate.frames);
}

// The census's sample frames: one every kCensusEvery ms; the last one's cost logged when it ends.
void census_frame(uint64_t n) {
    static ULONGLONG lastSample = 0;
    const uint64_t was = censusFrame.load();
    if (was && was + 1 == n)
        logf(
            "d3d12 multiview: census: sample frame %llu took %.2f ms of ours (%u pass(es) scanned, %u seen before, %u "
            "skipped: %s)",
            static_cast<unsigned long long>(was), ms(censusTicks.load()), censusScanned.exchange(0),
            censusRepeats.exchange(0), censusSkipped.exchange(0),
            censusSpent.load() ? "its budget used up" : "within its budget");
    const ULONGLONG now = GetTickCount64();
    if (now - lastSample >= kCensusEvery) {
        lastSample = now;
        censusTicks.store(0);
        censusSpent.store(false);
        censusSample.fetch_add(1);
        censusFrame.store(n);  // (the frame recorded from now on: frames reads n until the next xrEndFrame)
    }
}

// The launch cost of our hooks (HookClock), at the first frame: what they took on the game's threads, and what took the
// time instead.
void log_hook_times() {
    const HookTime p = hook_time(kHookPipelines), r = hook_time(kHookRoots), res = hook_time(kHookResources),
                   v = hook_time(kHookViews), l = hook_time(kHookLists);
    const double ours = p.oursMs + r.oursMs + res.oursMs + v.oursMs + l.oursMs;
    const ULONGLONG t0 = hooksTick.load();
    const double wall = t0 ? static_cast<double>(GetTickCount64() - t0) : 0.0;
    const LaunchVerdict verdict = launch_verdict(ours, p.d3d12Ms, wall);
    const HookTime* most = &p;
    const char* mostName = "pipelines";
    for (const auto& [t, name] : {std::pair{&r, "root signatures"}, std::pair{&res, "resources"},
                                  std::pair{&v, "views"}, std::pair{&l, "command lists"}})
        if (t->oursMs > most->oursMs) most = t, mostName = name;
    std::string why;
    switch (verdict) {
        case LaunchVerdict::kOurs:
            why = std::string("ours delay it, ") + mostName + " the most";
            break;
        case LaunchVerdict::kPipelinesCompiled:
            why = "not ours: the game's pipelines compiled in D3D12 (the driver)";
            break;
        default:
            why = "not ours: the game's own loading";
            break;
    }
    logf(
        "d3d12 multiview: hooks before the first frame (%.1f s after they went in): ours at most %.0f ms on the game's "
        "threads (%s); pipelines %llu on %llu thread(s), ours %.1f ms (slowest %.2f ms), D3D12's %.0f ms; root "
        "signatures %llu, ours %.1f ms, D3D12's %.0f ms; resources %llu, ours %.1f ms, D3D12's %.0f ms; views %llu, "
        "%.1f ms with D3D12's own; command lists %llu calls, %.1f ms with D3D12's own (times summed over threads)",
        wall / 1000.0, ours, why.c_str(), static_cast<unsigned long long>(p.calls),
        static_cast<unsigned long long>(p.threads), p.oursMs, p.slowestMs, p.d3d12Ms,
        static_cast<unsigned long long>(r.calls), r.oursMs, r.d3d12Ms, static_cast<unsigned long long>(res.calls),
        res.oursMs, res.d3d12Ms, static_cast<unsigned long long>(v.calls), v.oursMs,
        static_cast<unsigned long long>(l.calls), l.oursMs);
}

}  // namespace simqvfr::mv12
