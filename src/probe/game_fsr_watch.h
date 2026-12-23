// The game FSR watch's pure parts (probe/game_fsr.cpp, [experiment] ace_fsr_watch): AMD's ffx-api descriptions read
// into plain snapshots, which of a game's dispatches are logged (its first ones, a change, its told jitter), the
// per-second counts and every "game fsr:" line's text. No Windows, no ffx headers: the layouts below mirror
// FidelityFX SDK 2.x's ffx_api.h, ffx_api_types.h, dx12/ffx_api_dx12.h and ffx_upscale.h (the test checks them
// against AMD's headers when the SDK is configured). Tested offline (tests/game_fsr_watch_test.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>

namespace simqvfr::game_fsr {

// ---- AMD's layouts (ffx_api.h and friends; only what the watch reads) ----

struct Header {
    uint64_t type;
    const Header* next;
};
struct Dimensions {
    uint32_t width, height;
};
struct Coords {
    float x, y;
};
struct ResourceDescription {
    uint32_t type, format, width, height, depth, mipCount, flags, usage;
};
struct Resource {
    void* resource;
    ResourceDescription description;
    uint32_t state;
};
struct CreateUpscale {
    Header header;
    uint32_t flags;
    Dimensions maxRenderSize, maxUpscaleSize;
    void* fpMessage;
};
struct CreateUpscaleVersion {
    Header header;
    uint32_t version;
};
struct CreateBackendDx12 {
    Header header;
    void* device;
};
struct OverrideVersion {
    Header header;
    uint64_t versionId;
};
struct DispatchUpscale {
    Header header;
    void* commandList;
    Resource color, depth, motionVectors, exposure, reactive, transparencyAndComposition, output;
    Coords jitterOffset, motionVectorScale;
    Dimensions renderSize, upscaleSize;
    bool enableSharpening;
    float sharpness, frameTimeDelta, preExposure;
    bool reset;
    float cameraNear, cameraFar, cameraFovAngleVertical, viewSpaceToMetersFactor;
    uint32_t flags;
};
struct QueryProviderVersion {
    Header header;
    uint64_t versionId;
    const char* versionName;
};
static_assert(sizeof(CreateUpscale) == 48 && offsetof(CreateUpscale, fpMessage) == 40);
static_assert(sizeof(Resource) == 48 && offsetof(DispatchUpscale, jitterOffset) == 360);
static_assert(offsetof(DispatchUpscale, enableSharpening) == 392 && offsetof(DispatchUpscale, reset) == 408);
static_assert(sizeof(DispatchUpscale) == 432);

// The description types (ffx_api.h's FFX_API_*_DESC_TYPE_* values).
constexpr uint64_t kTypeCreateUpscale = 0x00010000u;
constexpr uint64_t kTypeDispatchUpscale = 0x00010001u;
constexpr uint64_t kTypeDispatchReactiveMask = 0x00010006u;
constexpr uint64_t kTypeCreateUpscaleVersion = 0x0001000bu;
constexpr uint64_t kTypeBackendDx12 = 0x00000002u;
constexpr uint64_t kTypeBackendDx12Allocation = 0x00000003u;
constexpr uint64_t kTypeOverrideVersion = 5u;
constexpr uint64_t kTypeQueryProviderVersion = 6u;
constexpr uint64_t kEffectMask = 0x00ff0000u;

// A chain longer than this is cut (a loop in a broken chain ends there too).
constexpr int kMaxChain = 16;
// The told jitter kept for one line, from each context's second dispatch on.
constexpr int kJitterSamples = 16;
// Each context's first dispatches logged in full.
constexpr uint64_t kFirstDispatchesLogged = 3;
// A changed dispatch is logged at most this often per context (the rest counted in the per-second line).
constexpr uint32_t kChangeLinesPerSecond = 2;
constexpr uint32_t kChangeLinesPerContext = 20;
constexpr uint64_t kSummaryPeriodMs = 1000;

// ---- snapshots (plain copies: the .cpp fills them under a fault guard) ----

struct Chain {
    int count = 0;
    bool cut = false;  // longer than kMaxChain
    uint64_t types[kMaxChain] = {};
};

inline void walk(const Header* h, Chain& c) {
    c = {};
    for (; h; h = h->next) {
        if (c.count == kMaxChain) {
            c.cut = true;
            return;
        }
        c.types[c.count++] = h->type;
    }
}

struct CreateSnap {
    Chain chain;
    bool upscale = false;
    uint32_t flags = 0;
    Dimensions maxRender{}, maxUpscale{};
    bool message = false;
    bool versioned = false;
    uint32_t version = 0;
    bool backend = false;
    void* device = nullptr;
    bool overridden = false;
    uint64_t overrideId = 0;
};

inline void snapshot_create(const Header* desc, CreateSnap& s) {
    s = {};
    walk(desc, s.chain);
    int seen = 0;
    for (const Header* h = desc; h && seen < kMaxChain; h = h->next, ++seen) {
        if (h->type == kTypeCreateUpscale) {
            const auto* u = reinterpret_cast<const CreateUpscale*>(h);
            s.upscale = true, s.flags = u->flags, s.maxRender = u->maxRenderSize, s.maxUpscale = u->maxUpscaleSize;
            s.message = u->fpMessage != nullptr;
        } else if (h->type == kTypeCreateUpscaleVersion) {
            s.versioned = true, s.version = reinterpret_cast<const CreateUpscaleVersion*>(h)->version;
        } else if (h->type == kTypeBackendDx12) {
            s.backend = true, s.device = reinterpret_cast<const CreateBackendDx12*>(h)->device;
        } else if (h->type == kTypeOverrideVersion) {
            s.overridden = true, s.overrideId = reinterpret_cast<const OverrideVersion*>(h)->versionId;
        }
    }
}

constexpr int kResources = 7;
inline const char* resource_name(int i) {
    static const char* const names[kResources] = {
        "color", "depth", "motionVectors", "exposure", "reactive", "transparencyAndComposition", "output"};
    return i >= 0 && i < kResources ? names[i] : "?";
}

struct ResourceSnap {
    void* pointer = nullptr;
    uint32_t width = 0, height = 0, format = 0, state = 0;  // as told (format: AMD's FfxApiSurfaceFormat)
    // From the resource itself (.cpp, logged lines only): its DXGI format and size, -1 when not read.
    int dxgi = -1;
    uint32_t realWidth = 0, realHeight = 0;
    bool same(const ResourceSnap& o) const {
        return (pointer != nullptr) == (o.pointer != nullptr) && width == o.width && height == o.height &&
               format == o.format;
    }
};

struct DispatchSnap {
    Chain chain;
    bool upscale = false;
    void* commandList = nullptr;
    int listType = -1;  // D3D12_COMMAND_LIST_TYPE (.cpp, logged lines only), -1 when not read
    ResourceSnap resources[kResources];
    Coords jitter{}, mvScale{};
    Dimensions render{}, upscaleSize{};
    bool sharpen = false;
    float sharpness = 0, frameTimeDelta = 0, preExposure = 0;
    bool reset = false;
    float cameraNear = 0, cameraFar = 0, fov = 0, metersFactor = 0;
    uint32_t flags = 0;
};

inline ResourceSnap resource_of(const Resource& r) {
    ResourceSnap s;
    s.pointer = r.resource;
    s.width = r.description.width, s.height = r.description.height, s.format = r.description.format;
    s.state = r.state;
    return s;
}

inline void snapshot_dispatch(const Header* desc, DispatchSnap& s) {
    s = {};
    walk(desc, s.chain);
    int seen = 0;
    for (const Header* h = desc; h && seen < kMaxChain; h = h->next, ++seen) {
        if (h->type != kTypeDispatchUpscale) continue;
        const auto* d = reinterpret_cast<const DispatchUpscale*>(h);
        s.upscale = true;
        s.commandList = d->commandList;
        const Resource* const r[kResources] = {&d->color,    &d->depth,    &d->motionVectors,
                                               &d->exposure, &d->reactive, &d->transparencyAndComposition,
                                               &d->output};
        for (int i = 0; i < kResources; ++i) s.resources[i] = resource_of(*r[i]);
        s.jitter = d->jitterOffset, s.mvScale = d->motionVectorScale;
        s.render = d->renderSize, s.upscaleSize = d->upscaleSize;
        s.sharpen = d->enableSharpening, s.sharpness = d->sharpness;
        s.frameTimeDelta = d->frameTimeDelta, s.preExposure = d->preExposure, s.reset = d->reset;
        s.cameraNear = d->cameraNear, s.cameraFar = d->cameraFar, s.fov = d->cameraFovAngleVertical;
        s.metersFactor = d->viewSpaceToMetersFactor, s.flags = d->flags;
        return;
    }
}

// ---- names ----

inline std::string hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

inline std::string type_name(uint64_t t) {
    switch (t) {
        case kTypeCreateUpscale:
            return "create upscale";
        case kTypeDispatchUpscale:
            return "dispatch upscale";
        case kTypeDispatchReactiveMask:
            return "dispatch reactive mask";
        case kTypeCreateUpscaleVersion:
            return "upscale version";
        case kTypeBackendDx12:
            return "backend DX12";
        case kTypeBackendDx12Allocation:
            return "backend DX12 allocation callbacks";
        case kTypeOverrideVersion:
            return "override version";
        case kTypeQueryProviderVersion:
            return "query provider version";
        default:
            break;
    }
    return "unknown " + hex(t);  // (by id only: a type these mirrors don't know)
}

inline std::string chain_text(const Chain& c) {
    std::string out;
    for (int i = 0; i < c.count; ++i) out += (i ? ", " : "") + type_name(c.types[i]);
    if (c.cut) out += ", ... (cut at " + std::to_string(kMaxChain) + ")";
    return out.empty() ? "(none)" : out;
}

inline std::string create_flags_text(uint32_t f) {
    static const char* const names[] = {"HDR",
                                        "DISPLAY_RES_MV",
                                        "MV_JITTER_CANCELLATION",
                                        "DEPTH_INVERTED",
                                        "DEPTH_INFINITE",
                                        "AUTO_EXPOSURE",
                                        "DYNAMIC_RESOLUTION",
                                        "DEBUG_CHECKING",
                                        "NON_LINEAR_COLORSPACE",
                                        "DEBUG_VISUALIZATION"};
    std::string out;
    for (uint32_t bit = 0; bit < 32; ++bit) {
        const uint32_t mask = 1u << bit;
        if (!(f & mask)) continue;
        if (!out.empty()) out += "|";
        out += bit < std::size(names) ? std::string(names[bit]) : hex(mask);
    }
    return out.empty() ? "none" : out;
}

inline std::string dispatch_flags_text(uint32_t f) {
    static const char* const names[] = {"DRAW_DEBUG_VIEW", "NON_LINEAR_COLOR_SRGB", "NON_LINEAR_COLOR_PQ"};
    std::string out;
    for (uint32_t bit = 0; bit < 32; ++bit) {
        const uint32_t mask = 1u << bit;
        if (!(f & mask)) continue;
        if (!out.empty()) out += "|";
        out += bit < std::size(names) ? std::string(names[bit]) : hex(mask);
    }
    return out.empty() ? "none" : out;
}

inline const char* list_type_name(int t) {
    switch (t) {
        case 0:
            return "direct";
        case 1:
            return "bundle";
        case 2:
            return "compute";
        case 3:
            return "copy";
        default:
            return t < 0 ? "not read" : "other";
    }
}

// ---- which calls are ours ----

// A module's address range [begin, end).
struct Range {
    uintptr_t begin = 0, end = 0;
};
// A call whose return address lies in one of our modules is ours (the core's own FSR, or this mod's).
inline bool is_ours(uintptr_t returnAddress, const Range* ranges, int count) {
    for (int i = 0; i < count; ++i)
        if (returnAddress >= ranges[i].begin && returnAddress < ranges[i].end) return true;
    return false;
}

// ---- dispatch bookkeeping per game context ----

// What a dispatch's change detection compares: sizes, scales, flags, sharpening and camera, the resources' told size
// and format (not their pointers, the jitter, the frame time, the exposure or the reset: those move every frame or are
// counted per second instead).
inline std::string what_changed(const DispatchSnap& a, const DispatchSnap& b) {
    std::string out;
    const auto add = [&](bool differs, const char* name) {
        if (differs) out += (out.empty() ? "" : ", ") + std::string(name);
    };
    bool chainDiffers = a.chain.count != b.chain.count || a.chain.cut != b.chain.cut;
    for (int i = 0; !chainDiffers && i < a.chain.count; ++i) chainDiffers = a.chain.types[i] != b.chain.types[i];
    add(chainDiffers, "desc types");
    add(a.render.width != b.render.width || a.render.height != b.render.height, "renderSize");
    add(a.upscaleSize.width != b.upscaleSize.width || a.upscaleSize.height != b.upscaleSize.height, "upscaleSize");
    add(a.mvScale.x != b.mvScale.x || a.mvScale.y != b.mvScale.y, "motionVectorScale");
    add(a.flags != b.flags, "flags");
    add(a.sharpen != b.sharpen || a.sharpness != b.sharpness, "sharpening");
    add(a.cameraNear != b.cameraNear || a.cameraFar != b.cameraFar || a.fov != b.fov, "camera");
    add(a.metersFactor != b.metersFactor, "viewSpaceToMetersFactor");
    for (int i = 0; i < kResources; ++i) add(!a.resources[i].same(b.resources[i]), resource_name(i));
    return out;
}

// The shortest period the told jitter repeats with (1..n/2), 0 when none within the samples.
inline int jitter_period(const Coords* seq, int n) {
    for (int p = 1; p <= n / 2; ++p) {
        bool repeats = true;
        for (int i = 0; repeats && i + p < n; ++i) repeats = seq[i].x == seq[i + p].x && seq[i].y == seq[i + p].y;
        if (repeats) return p;
    }
    return 0;
}

struct ContextWatch {
    void* context = nullptr;
    uint64_t dispatches = 0;        // in all
    uint64_t dispatchesSecond = 0;  // this second
    bool haveLast = false;
    DispatchSnap last;  // the last one compared against
    Coords jitter[kJitterSamples] = {};
    int jitterCount = 0;
    bool jitterSaid = false;
    uint32_t changeLines = 0, changeLinesSecond = 0;
    uint64_t changesUnlogged = 0;  // this second
    // Its creation as seen (false: made before the watch was on), for an observer (game_fsr.h set_observer).
    bool createKnown = false;
    Dimensions maxRender{}, maxUpscale{};
    uint32_t createFlags = 0;
};

struct Decision {
    bool log = false;         // a full dispatch line
    std::string why;          // "first 1 of 3", "changed: renderSize, output"
    bool jitterLine = false;  // the kJitterSamples told jitters are complete
};

inline Decision on_dispatch(ContextWatch& w, const DispatchSnap& d) {
    Decision out;
    ++w.dispatches, ++w.dispatchesSecond;
    if (w.dispatches <= kFirstDispatchesLogged) {
        out.log = true;
        out.why = "first " + std::to_string(w.dispatches) + " of " + std::to_string(kFirstDispatchesLogged);
    } else if (w.haveLast) {
        const std::string changed = what_changed(w.last, d);
        if (!changed.empty()) {
            if (w.changeLines < kChangeLinesPerContext && w.changeLinesSecond < kChangeLinesPerSecond) {
                ++w.changeLines, ++w.changeLinesSecond;
                out.log = true;
                out.why = "changed: " + changed;
                if (w.changeLines == kChangeLinesPerContext)
                    out.why += " (the last change line for this context: later ones only counted)";
            } else {
                ++w.changesUnlogged;
            }
        }
    }
    w.last = d, w.haveLast = true;
    if (w.dispatches >= 2 && w.jitterCount < kJitterSamples) {
        w.jitter[w.jitterCount++] = d.jitter;
        if (w.jitterCount == kJitterSamples && !w.jitterSaid) {
            w.jitterSaid = true;
            out.jitterLine = true;
        }
    }
    return out;
}

// ---- the per-second counts ----

constexpr int kMaxContexts = 32;  // tracked game contexts (more: counted, not tracked)

struct Second {
    uint64_t creates = 0, destroys = 0, resets = 0, untracked = 0;
    uint64_t oursCreates = 0, oursDispatches = 0, oursDestroys = 0;
    float lastPreExposure = 0;
    bool any() const {
        return creates || destroys || resets || untracked || oursCreates || oursDispatches || oursDestroys;
    }
};

// ---- lines ----

inline std::string pointer_text(const void* p) {
    char b[24];
    std::snprintf(b, sizeof(b), "%p", p);
    return b;
}

inline std::string create_line(const CreateSnap& s, uint32_t result, const void* context, unsigned long thread,
                               int liveContexts) {
    std::string out = "game fsr: ffxCreateContext by the game: descs [" + chain_text(s.chain) + "]";
    char b[256];
    if (s.upscale) {
        std::snprintf(b, sizeof(b), "; upscale: flags 0x%x (%s), maxRenderSize %ux%u, maxUpscaleSize %ux%u, message %s",
                      s.flags, create_flags_text(s.flags).c_str(), s.maxRender.width, s.maxRender.height,
                      s.maxUpscale.width, s.maxUpscale.height, s.message ? "set" : "null");
        out += b;
    }
    if (s.versioned) {
        std::snprintf(b, sizeof(b), "; upscaler API %u.%u.%u", s.version >> 22, (s.version >> 12) & 0x3ffu,
                      s.version & 0xfffu);
        out += b;
    }
    out += s.backend ? "; backend DX12 device " + pointer_text(s.device) : "; no DX12 backend desc";
    if (s.overridden) out += "; version override " + hex(s.overrideId);
    std::snprintf(b, sizeof(b), "; returned %u, context %p, thread %lu, game contexts live %d", result, context, thread,
                  liveContexts);
    return out + b;
}

inline std::string resource_text(int i, const ResourceSnap& r) {
    if (!r.pointer) return std::string(resource_name(i)) + " null";
    char b[192];
    std::snprintf(b, sizeof(b), "%s %p told %ux%u ffx format %u state 0x%x", resource_name(i), r.pointer, r.width,
                  r.height, r.format, r.state);
    std::string out = b;
    if (r.dxgi >= 0) {
        std::snprintf(b, sizeof(b), ", D3D12 %ux%u DXGI %d", r.realWidth, r.realHeight, r.dxgi);
        out += b;
    }
    return out;
}

inline std::string dispatch_line(const DispatchSnap& d, const void* context, uint64_t number, const std::string& why,
                                 unsigned long thread) {
    char b[512];
    std::snprintf(b, sizeof(b), "game fsr: ffxDispatch ctx %p #%llu (%s): descs [%s]", context,
                  static_cast<unsigned long long>(number), why.c_str(), chain_text(d.chain).c_str());
    std::string out = b;
    if (!d.upscale) return out + "; no upscale dispatch desc; thread " + std::to_string(thread);
    std::snprintf(b, sizeof(b),
                  "; renderSize %ux%u, upscaleSize %ux%u, jitter %.4f,%.4f, motionVectorScale %.3f,%.3f, reset %d, "
                  "preExposure %.4f, frameTimeDelta %.2f ms, camera near %.4f far %.1f fov %.4f rad, flags 0x%x (%s), "
                  "sharpening %d sharpness %.2f, viewSpaceToMetersFactor %.3f",
                  d.render.width, d.render.height, d.upscaleSize.width, d.upscaleSize.height, d.jitter.x, d.jitter.y,
                  d.mvScale.x, d.mvScale.y, d.reset ? 1 : 0, d.preExposure, d.frameTimeDelta, d.cameraNear, d.cameraFar,
                  d.fov, d.flags, dispatch_flags_text(d.flags).c_str(), d.sharpen ? 1 : 0, d.sharpness, d.metersFactor);
    out += b;
    for (int i = 0; i < kResources; ++i) out += "; " + resource_text(i, d.resources[i]);
    std::snprintf(b, sizeof(b), "; command list %p (%s); thread %lu", d.commandList, list_type_name(d.listType),
                  thread);
    return out + b;
}

inline std::string jitter_line(const ContextWatch& w) {
    char b[64];
    std::snprintf(b, sizeof(b), "game fsr: ctx %p told jitter, dispatches 2-%d:", w.context, kJitterSamples + 1);
    std::string out = b;
    for (int i = 0; i < w.jitterCount; ++i) {
        std::snprintf(b, sizeof(b), " %.4f,%.4f", w.jitter[i].x, w.jitter[i].y);
        out += b;
    }
    const int p = jitter_period(w.jitter, w.jitterCount);
    return out + (p ? "; repeats every " + std::to_string(p) + " dispatches"
                    : "; no repeat within " + std::to_string(w.jitterCount));
}

inline std::string summary_line(const Second& s, const ContextWatch* contexts, int count) {
    char b[256];
    std::snprintf(b, sizeof(b), "game fsr: per second: game creates %llu, destroys %llu, resets %llu",
                  static_cast<unsigned long long>(s.creates), static_cast<unsigned long long>(s.destroys),
                  static_cast<unsigned long long>(s.resets));
    std::string out = b;
    std::string perContext;
    uint64_t unlogged = 0;
    for (int i = 0; i < count; ++i) {
        unlogged += contexts[i].changesUnlogged;
        if (!contexts[i].dispatchesSecond) continue;
        std::snprintf(b, sizeof(b), "%s%p: %llu", perContext.empty() ? "" : ", ", contexts[i].context,
                      static_cast<unsigned long long>(contexts[i].dispatchesSecond));
        perContext += b;
    }
    out += ", dispatches [" + (perContext.empty() ? std::string("none") : perContext) + "]";
    std::snprintf(b, sizeof(b),
                  ", changes not logged %llu, untracked calls %llu, last preExposure %.4f; ours skipped %llu (create "
                  "%llu, dispatch %llu, destroy %llu)",
                  static_cast<unsigned long long>(unlogged), static_cast<unsigned long long>(s.untracked),
                  s.lastPreExposure, static_cast<unsigned long long>(s.oursCreates + s.oursDispatches + s.oursDestroys),
                  static_cast<unsigned long long>(s.oursCreates), static_cast<unsigned long long>(s.oursDispatches),
                  static_cast<unsigned long long>(s.oursDestroys));
    return out + b;
}

// The second's counts cleared (after its line).
inline void next_second(Second& s, ContextWatch* contexts, int count) {
    s = {};
    for (int i = 0; i < count; ++i)
        contexts[i].dispatchesSecond = contexts[i].changeLinesSecond = 0, contexts[i].changesUnlogged = 0;
}

}  // namespace simqvfr::game_fsr
