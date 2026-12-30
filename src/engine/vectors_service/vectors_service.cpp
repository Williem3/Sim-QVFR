// The vector helper's calls (engine/vectors_service.h): a mod's call made whole under the state's lock
// (make_locked), the eyes' poses, the session's end.
#include "engine/vectors_service.h"
#include "engine/d3d12_vectors.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "log.h"
#include "mod_api/mod.hpp"
#include "engine/context_hooks.h"
#include "engine/d3d11_state.h"
#include "engine/vectors_math.h"
#include "engine/vectors_service/state.h"
#include "engine/d3d12_volumes.h"
#include "engine/vectors_volumes.h"

namespace simqvfr::vectors {

using namespace vectors_impl;

namespace {

const char* option_text(int o) {
    switch (o) {
        case kNotAsked:
            return "not asked";
        case kApplied:
            return "applied";
        case kNoPose:
            return "asked, no located eye pose yet (off)";
        case kNoBefore:
            return "asked, no pose for this view's frame before (its first call, after a gap, or out of step): off "
                   "this frame";
        case kShape:
            return "asked, the projection isn't w = z or w = -z (off)";
        case kViewSpace:
            return "asked, the game locates its views only in a head-locked (VIEW) space: no head motion known (off)";
        case kStill:
            return "applied, the head taken as still this frame (no pose for its frame before: its first call, after "
                   "a gap, or out of step)";
        case kShapeBefore:
            return "asked, the frame before's projection isn't w = z or w = -z like this frame's (a view x projection "
                   "handed over as viewMatrixBefore?): off";
        case kNoForward:
            return "asked, cameras on the GPU without projectionForward (+1 for w = z, -1 for w = -z): off";
        default:
            return "?";
    }
}

State& st() {
    static State* s = new State;  // never destroyed: no D3D release in the process's exit order
    return *s;
}

const char* format_text(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
            return "R32_TYPELESS";
        case DXGI_FORMAT_R32_FLOAT:
            return "R32_FLOAT";
        case DXGI_FORMAT_D32_FLOAT:
            return "D32_FLOAT";
        case DXGI_FORMAT_R24G8_TYPELESS:
            return "R24G8_TYPELESS";
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return "D24_UNORM_S8_UINT";
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return "R32G8X24_TYPELESS";
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return "D32_FLOAT_S8X24_UINT";
        case DXGI_FORMAT_R16_TYPELESS:
            return "R16_TYPELESS";
        case DXGI_FORMAT_D16_UNORM:
            return "D16_UNORM";
        default:
            return nullptr;
    }
}

// The shader view format a readable depth takes; UNKNOWN for one the service doesn't read.
DXGI_FORMAT depth_view_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

bool finite(const double* v, int n) {
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(v[i])) return false;
    return true;
}

dlss::M4 m4(const double (&m)[16]) {
    dlss::M4 r;
    for (int i = 0; i < 16; ++i) r[i] = m[i];
    return r;
}

// A post-projection as handed over: all zero reads as identity.
dlss::M4 post_of(const double (&m)[16]) {
    for (double v : m)
        if (v != 0) return m4(m);
    return dlss::identity();
}

// A camera buffer as the GPU path takes it, or why not ("" when it can).
std::string camera_buffer_problem(void* p, const char* which, uint32_t viewOffset, uint32_t projectionOffset,
                                  ComPtr<ID3D11Buffer>& out, D3D11_BUFFER_DESC& desc) {
    char why[256];
    if (FAILED(static_cast<IUnknown*>(p)->QueryInterface(IID_PPV_ARGS(&out)))) {
        std::snprintf(why, sizeof(why), "the %s isn't an ID3D11Buffer", which);
        return why;
    }
    out->GetDesc(&desc);
    if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
        std::snprintf(why, sizeof(why), "the %s isn't a constant buffer (bind flags 0x%x)", which, desc.BindFlags);
        return why;
    }
    if (desc.ByteWidth > kCameraBufferMax) {
        std::snprintf(why, sizeof(why), "the %s is %u bytes (the core copies at most %u bytes a call)", which,
                      desc.ByteWidth, kCameraBufferMax);
        return why;
    }
    if (viewOffset % 16 || projectionOffset % 16 || static_cast<unsigned long long>(viewOffset) + 64 > desc.ByteWidth ||
        static_cast<unsigned long long>(projectionOffset) + 64 > desc.ByteWidth) {
        std::snprintf(why, sizeof(why),
                      "the %s's view offset %u or projection offset %u isn't inside its %u bytes (each a 64-byte "
                      "matrix at a multiple of 16)",
                      which, viewOffset, projectionOffset, desc.ByteWidth);
        return why;
    }
    return "";
}

void to_floats(const dlss::M4& m, float (&out)[16]) {
    for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(m[i]);
}

// The refusal line, once per view and purpose for each new reason (and every 1000th of the same).
void refuse(const char* mod, int view, int purpose, Slot* slot, const std::string& why) {
    if (slot) {
        ++slot->refusals;
        if (slot->refusal == why && slot->refusals % 1000 != 0) return;
        slot->refusal = why;
        logf("vectors: %s: view %d (%s): refused: %s (%llu refused so far)", mod, view, purpose_text(purpose),
             why.c_str(), slot->refusals);
        return;
    }
    static std::atomic<int> lines{0};  // no slot to keep it in (a view or purpose out of range): a few lines
    if (lines.fetch_add(1) < 16)
        logf("vectors: %s: view %d (%s): refused: %s", mod, view, purpose_text(purpose), why.c_str());
}

int32_t make_locked(State& s, const char* mod, void* contextPtr, const SqvfrVectorsView* inPtr, SqvfrVectorsOut* out) {
    if (!inPtr || inPtr->size < offsetof(SqvfrVectorsView, jitter)) {
        const bool named = inPtr && inPtr->size >= offsetof(SqvfrVectorsView, depth);
        refuse(mod, named ? inPtr->view : -1, named ? inPtr->purpose : -1, nullptr,
               inPtr ? "the view struct is too short (its size doesn't reach the matrices)" : "no view struct");
        return 0;
    }
    const SqvfrVectorsView in = sqvfr::read_sized(inPtr);  // beyond the mod's size: zero, every option off
    const int view = in.view, purpose = in.purpose;
    if (view < 0 || view > 3 || (purpose != SQVFR_VECTORS_FRAMEGEN && purpose != SQVFR_VECTORS_UPSCALER)) {
        refuse(mod, view, purpose, nullptr, "a view outside 0-3 or a purpose the core doesn't know");
        return 0;
    }
    Slot& slot = s.slots[view][purpose];
    char why[256];
    if (in.api == 1) {  // (the frame and pose sample for the moving volumes' frame before)
        unsigned long long serial = 0;
        {
            std::lock_guard poses(s.poseMutex);
            serial = s.poseSerial;
        }
        // Volumes on D3D12 came with the buffers' states (2026-12-29): a mod built before them gets what it got then,
        // its volumes ignored (counts 0, nothing recorded for them).
        SqvfrVectorsView in12 = in;
        constexpr size_t kD3d12Volumes = offsetof(SqvfrVectorsView, volumeBufferBeforeState) + sizeof(int32_t);
        if (inPtr->size < kD3d12Volumes && in12.volumeCount) {
            static std::atomic<bool> said{false};
            if (!said.exchange(true))
                logf(
                    "vectors: %s: view %d (%s): volumes handed in a view struct of %u bytes, built before the D3D12 "
                    "volumes (%zu bytes): ignored on D3D12, as before (said once)",
                    mod, view, purpose_text(purpose), inPtr->size, kD3d12Volumes);
            in12.volumeCount = 0, in12.volumes = nullptr;
        }
        return d3d12_vectors::make(mod, contextPtr, in12, out, s.frames.load(std::memory_order_relaxed), serial);
    }
    if (in.api != 0) {
        std::snprintf(why, sizeof(why), "api %d isn't offered (0 D3D11 or 1 D3D12 only)", in.api);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }
    if (!contextPtr || !in.depth || !out) {
        refuse(mod, view, purpose, &slot,
               !contextPtr ? "no context"
               : !in.depth ? "no depth texture"
                           : "no out struct");
        return 0;
    }
    auto* context = static_cast<ID3D11DeviceContext*>(contextPtr);
    if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        refuse(mod, view, purpose, &slot, "a deferred context (the game's immediate context only)");
        return 0;
    }
    ComPtr<ID3D11Texture2D> depth;
    if (FAILED(static_cast<IUnknown*>(in.depth)->QueryInterface(IID_PPV_ARGS(&depth)))) {
        refuse(mod, view, purpose, &slot, "the depth isn't an ID3D11Texture2D");
        return 0;
    }
    D3D11_TEXTURE2D_DESC dd;
    depth->GetDesc(&dd);
    const DXGI_FORMAT viewFormat = depth_view_format(dd.Format);
    if (viewFormat == DXGI_FORMAT_UNKNOWN || dd.SampleDesc.Count != 1 || !(dd.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        const char* name = format_text(dd.Format);
        char format[32];
        if (!name) std::snprintf(format, sizeof(format), "format %d", static_cast<int>(dd.Format));
        std::snprintf(why, sizeof(why),
                      "the depth can't be read: %s, %u sample(s), bind flags 0x%x (wanted: one sample, R32_FLOAT or a "
                      "typeless depth format, bound as a shader resource)",
                      name ? name : format, dd.SampleDesc.Count, dd.BindFlags);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }
    const int32_t* r = in.rect;
    if (r[0] < 0 || r[1] < 0 || r[2] < 1 || r[3] < 1 || r[2] > 16384 || r[3] > 16384 ||
        static_cast<long long>(r[0]) + r[2] > dd.Width || static_cast<long long>(r[1]) + r[3] > dd.Height) {
        std::snprintf(why, sizeof(why), "the rect %d,%d %dx%d isn't inside the %ux%u depth", r[0], r[1], r[2], r[3],
                      dd.Width, dd.Height);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }
    const float box[6] = {in.headBox[0], in.headBox[1], in.headBox[2], in.headBox[3], in.headBox[4], in.headBox[5]};
    bool boxFinite = true, boxNegative = false;
    for (float b : box) boxFinite = boxFinite && std::isfinite(b), boxNegative = boxNegative || b < 0;
    // Cameras on the GPU: the matrices aren't read on the CPU (their numbers in the struct are ignored).
    const bool gpu = in.cameraBuffer != nullptr;
    const bool cpuMatricesFinite = finite(in.viewMatrix, 16) && finite(in.projection, 16) &&
                                   finite(in.viewMatrixBefore, 16) && finite(in.projectionBefore, 16);
    if (!finite(in.depthTerms, 2) || (!gpu && !cpuMatricesFinite) || !finite(in.postProjection, 16) ||
        !finite(in.postProjectionBefore, 16) || !std::isfinite(in.jitter[0]) || !std::isfinite(in.jitter[1]) ||
        (in.headBoxOn && !boxFinite)) {
        refuse(mod, view, purpose, &slot,
               "a value that isn't finite (a matrix, the depth terms, the jitter, or the box)");
        return 0;
    }
    if (in.headBoxOn && boxNegative) {
        refuse(mod, view, purpose, &slot,
               "a head box side below 0 (each is a distance from the eye: left, right, down, up, front, back)");
        return 0;
    }
    ComPtr<ID3D11Buffer> camNow, camBefore;
    D3D11_BUFFER_DESC camNowDesc{}, camBeforeDesc{};
    if (gpu) {
        std::string problem = camera_buffer_problem(in.cameraBuffer, "camera buffer", in.viewOffset,
                                                    in.projectionOffset, camNow, camNowDesc);
        if (problem.empty() && in.cameraBufferBefore)
            problem = camera_buffer_problem(in.cameraBufferBefore, "frame before's camera buffer", in.viewOffset,
                                            in.projectionOffset, camBefore, camBeforeDesc);
        if (problem.empty() && (in.cameraLayout & ~1u)) problem = "a camera layout bit the core doesn't know";
        if (!problem.empty()) {
            refuse(mod, view, purpose, &slot, problem);
            return 0;
        }
    }
    const unsigned w = static_cast<unsigned>(r[2]), h = static_cast<unsigned>(r[3]);
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device || !ensure_device(s, device.Get())) {
        refuse(mod, view, purpose, &slot, "the service's shaders couldn't be made on this device");
        return 0;
    }
    // Everything handed over must be the context's device's (another device's resource would fail at the draw).
    {
        const auto other = [&](ID3D11DeviceChild* child) {
            ComPtr<ID3D11Device> d;
            child->GetDevice(&d);
            return d.Get() != device.Get();
        };
        const char* foreign = other(depth.Get())                    ? "the depth texture"
                              : camNow && other(camNow.Get())       ? "the camera buffer"
                              : camBefore && other(camBefore.Get()) ? "the frame before's camera buffer"
                                                                    : nullptr;
        if (foreign) {
            std::snprintf(why, sizeof(why), "%s belongs to another device than the context's", foreign);
            refuse(mod, view, purpose, &slot, why);
            return 0;
        }
    }
    if (!ensure_slot(device.Get(), slot, w, h)) {
        std::snprintf(why, sizeof(why), "its %ux%u textures couldn't be made", w, h);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }
    if (gpu) {
        const int shaders = ensure_gpu_shaders(s, device.Get());
        if (shaders <= 0) {
            refuse(mod, view, purpose, &slot,
                   shaders < 0 ? "the GPU cameras' shaders couldn't be made on this device"
                               : "the GPU cameras' shaders are being made (on a thread of their own, about half a "
                                 "second at the first such call): not made this frame");
            return 0;
        }
    }
    if (gpu && !slot.probeRead) {  // the core's copies (all the size the shader declares) and the probe's target
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = kCameraBufferMax;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_TEXTURE2D_DESC pd{};
        pd.Width = pd.Height = pd.MipLevels = pd.ArraySize = 1, pd.SampleDesc.Count = 1;
        pd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        pd.Usage = D3D11_USAGE_DEFAULT;
        pd.BindFlags = D3D11_BIND_RENDER_TARGET;
        D3D11_TEXTURE2D_DESC rd = pd;
        rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        bool made = true;
        for (auto& b : slot.cameras) made = made && SUCCEEDED(device->CreateBuffer(&cd, nullptr, &b));
        made = made && SUCCEEDED(device->CreateTexture2D(&pd, nullptr, &slot.probeTarget)) &&
               SUCCEEDED(device->CreateRenderTargetView(slot.probeTarget.Get(), nullptr, &slot.probeRtv)) &&
               SUCCEEDED(device->CreateTexture2D(&rd, nullptr, &slot.probeRead));
        slot.cameraNow = slot.cameraBefore = -1;
        if (!made) {
            for (auto& b : slot.cameras) b.Reset();
            slot.probeTarget.Reset(), slot.probeRtv.Reset(), slot.probeRead.Reset();
            refuse(mod, view, purpose, &slot, "its camera copies couldn't be made");
            return 0;
        }
    }
    s.cost = CallCost();
    // Moving volumes: checked on the CPU; whatever is wrong skips volumes (said) and the world's vectors are made.
    VolumeInput vi = volume_input(in, device.Get());
    for (const auto& issue : vi.issues) volume_note(mod, view, purpose, slot, issue.first, issue.second);
    const auto setVolumesAside = [&](const char* key, const char* why) {
        volume_note(mod, view, purpose, slot, key, why);
        vi.skipped += vi.taken, vi.taken = 0, vi.active = false;
    };
    // The volume shaders (and their precision self-test): compiled and made at the first call that hands volumes.
    const int volumeShaders = vi.active ? ensure_volume_shaders(s, device.Get()) : s.psProxy ? 1 : -1;
    ID3D11DepthStencilView* volumeDsv = nullptr;
    if (vi.active) {
        if (volumeShaders < 0)
            setVolumesAside("shaders failed", "the volume shaders couldn't be made on this device: none taken");
        else if (volumeShaders == 0)
            setVolumesAside("shaders being made",
                            "the volume shaders are being made (on a thread of their own, at the first call that hands "
                            "volumes): none taken this frame");
        else if (!ensure_volume_slot(device.Get(), slot) || !(volumeDsv = volume_depth(s, device.Get(), w, h)))
            setVolumesAside("textures", "the volumes' textures couldn't be made: none taken");
    }
    if (volumeShaders == 1) self_test_read(s, context);
    if (gpu) camera_self_test_read(s, context);
    volume_read_late(s, context, mod, view, purpose, slot);
    // A probe asked before: its verdict, if the GPU has it (never waiting).
    if (slot.probePending) {
        context_hooks::Bypass bypass;
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(context->Map(slot.probeRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
            float info[4];
            std::memcpy(info, m.pData, sizeof(info));
            context->Unmap(slot.probeRead.Get(), 0);
            slot.probePending = false;
            const bool viewOk = std::fmod(info[0], 2.0f) > 0.5f, projectionOk = info[1] > 0.5f,
                       general = info[0] > 1.5f;
            if (viewOk && projectionOk)
                logf(
                    "vectors: %s: view %d (%s): cameras on the GPU: the matrices at +%u and +%u invert (determinants "
                    "%.6g and %.6g%s)",
                    mod, view, purpose_text(purpose), slot.probeView, slot.probeProjection, info[2], info[3],
                    general ? "; the view isn't affine: inverted whole, less precise far from the origin" : "");
            else
                logf(
                    "vectors: %s: view %d (%s): cameras on the GPU: the matrix at +%u can't be inverted (all zero? a "
                    "wrong offset?): the vectors are zero until it can",
                    mod, view, purpose_text(purpose), viewOk ? slot.probeProjection : slot.probeView);
        }
    }

    // The head: the eye's located pose, the head view for this view's camera, the one at the last call as the frame
    // before's.
    // The projections as drawn: the game's, then the post-projection (clip' = clip x post; none: identity).
    const dlss::M4 postNow = post_of(in.postProjection), postBefore = post_of(in.postProjectionBefore);
    const dlss::M4 viewNow = m4(in.viewMatrix), projNow = dlss::mul(m4(in.projection), postNow);
    const dlss::M4 viewBefore = m4(in.viewMatrixBefore), projBefore = dlss::mul(m4(in.projectionBefore), postBefore);
    const bool headAsked = in.headBoxOn || in.removeHead;
    int boxOption = in.headBoxOn ? kApplied : kNotAsked, removeOption = in.removeHead ? kApplied : kNotAsked;
    dlss::M4 headNow = dlss::identity();
    bool headNowValid = false;
    double zSign = 0;
    double eyePos[3] = {};
    Pose pose;
    unsigned long long serial = 0;
    {
        std::lock_guard guard(s.poseMutex);
        pose = s.pose[view & 1];
        serial = s.poseSerial;
    }
    // On the GPU the shape can't be read: the mod says it (projectionForward).
    if (gpu) zSign = in.projectionForward == 1 ? 1.0 : in.projectionForward == -1 ? -1.0 : 0.0;
    const bool shape = gpu ? zSign != 0 : vectors::head_projection(projNow, zSign);
    // The head path takes the frame before's projection alone (head view x projectionBefore): it must be a projection
    // of the same shape, not a combined matrix (that gives the world's vectors right and the head's wrong).
    double zSignBefore = 0;
    const bool shapeBefore =
        gpu ? shape : shape && vectors::head_projection(projBefore, zSignBefore) && zSignBefore == zSign;
    bool focusAlone = false;  // a focus view with no call of its eye in this pose sample: it looks where its eye looks
    if (shape && shapeBefore && pose.valid && !pose.headLocked) {
        headNow = vectors::head_view(pose.q, pose.t, zSign);
        for (int i = 0; i < 3; ++i) eyePos[i] = pose.t[i];
        headNowValid = true;
        const EyeCall& eye = s.eyes[view & 1];
        if (view >= 2 && !gpu && eye.valid && eye.serial == serial && eye.zSign == zSign) {
            dlss::M4 focusHead;
            if (vectors::focus_head_view(eye.head, eye.view, viewNow, focusHead)) headNow = focusHead;
        } else if (view >= 2) {
            focusAlone = true;
        }
    }
    // The frame before's head view: the head at this view and purpose's call in the frame before (the core's xrEndFrame
    // counts the frames); a second call in the same frame uses that call's again. After a gap (or at the first call)
    // there is none: the box takes the head as still for this frame, the removal is left out.
    // A call in what the counter calls the same frame that sees a newer pose sample is out of step: the mod's call for
    // the next frame came before the core's xrEndFrame of this one (or the game located the next frame before drawing
    // this one). Its frame before's pose isn't known: treated as after a gap.
    const unsigned long long frame = s.frames.load(std::memory_order_relaxed);
    const bool next = slot.called && frame == slot.frame + 1;
    const bool same = slot.called && frame == slot.frame && serial == slot.serial;
    const bool outOfStep = slot.called && frame == slot.frame && serial != slot.serial;
    const bool gap = slot.called && !next && !same && !outOfStep;
    dlss::M4 headBefore = dlss::identity();
    bool before = false;
    if (headNowValid && slot.headZSign == zSign) {
        if (next && slot.headAtLastValid)
            headBefore = slot.headAtLast, before = true;
        else if (same && slot.beforeAtLastValid)
            headBefore = slot.beforeAtLast, before = true;
    }
    if (headAsked) {
        const int missing = !shape            ? (gpu ? kNoForward : kShape)
                            : !shapeBefore    ? kShapeBefore
                            : !pose.valid     ? kNoPose
                            : pose.headLocked ? kViewSpace
                                              : kApplied;
        if (in.headBoxOn) boxOption = missing == kApplied && !before ? kStill : missing;
        if (in.removeHead) removeOption = missing == kApplied && !before ? kNoBefore : missing;
    }
    // The box without a frame before's head: the head taken as still (better for what's in it than the world's motion).
    const bool boxStill = boxOption == kStill;
    vectors::Matrices mats;
    dlss::M4 headRel = dlss::identity(), headInv = dlss::identity();  // the GPU path's head (its world on the GPU)
    if (gpu) {
        dlss::clip_shift_for(in.jitter[0], in.jitter[1], w, h, mats.clipX, mats.clipY);
        if ((before || boxStill) && dlss::invert(headNow, headInv)) {
            headRel = dlss::mul(headInv, before ? headBefore : headNow);
            mats.headOk = true;
        }
    } else if (!vectors::matrices(viewNow, projNow, viewBefore, projBefore, in.jitter[0], in.jitter[1], w, h,
                                  before || boxStill ? &headNow : nullptr,
                                  before     ? &headBefore
                                  : boxStill ? &headNow
                                             : nullptr,
                                  mats)) {
        refuse(mod, view, purpose, &slot, "this frame's view x projection can't be inverted");
        return 0;
    }
    if (headAsked && (before || boxStill) && !mats.headOk) {
        boxOption = in.headBoxOn ? kShape : kNotAsked;
        removeOption = in.removeHead ? kShape : kNotAsked;
    }
    // The volumes' head path, as the GPU cameras' (either way of handing the cameras).
    dlss::M4 volHeadRel = dlss::identity(), volHeadInv = dlss::identity();
    if ((before || boxStill) && dlss::invert(headNow, volHeadInv))
        volHeadRel = dlss::mul(volHeadInv, before ? headBefore : headNow);
    std::shared_ptr<VolumeSet> volumeSet;
    int withBefore = 0;

    Constants c{};
    to_floats(mats.world, c.r);
    to_floats(mats.head, c.r2);
    to_floats(mats.clipToTracking, c.t);
    c.js[0] = static_cast<float>(mats.clipX);
    c.js[1] = static_cast<float>(mats.clipY);
    c.js[2] = static_cast<float>(w);
    c.js[3] = static_cast<float>(h);
    c.origin[0] = static_cast<float>(r[0]);
    c.origin[1] = static_cast<float>(r[1]);
    c.origin[2] = boxOption == kApplied || boxStill ? 1.0f : 0.0f;
    c.origin[3] = removeOption == kApplied ? 1.0f : 0.0f;
    for (int i = 0; i < 3; ++i) c.head[i] = static_cast<float>(eyePos[i]);
    // The box in the tracking space's axes: x right, y up, z back (forward is -z).
    c.boxMin[0] = -box[0], c.boxMax[0] = box[1];
    c.boxMin[1] = -box[2], c.boxMax[1] = box[3];
    c.boxMin[2] = -box[4], c.boxMax[2] = box[5];
    GpuConstants g{};
    if (gpu) {
        to_floats(postNow, g.post);
        to_floats(postBefore, g.postBefore);
        to_floats(headRel, g.headRel);
        to_floats(headInv, g.headInv);
        g.cam[0] = static_cast<float>(in.viewOffset / 16), g.cam[1] = static_cast<float>(in.projectionOffset / 16);
        g.cam[2] = g.cam[0], g.cam[3] = g.cam[1];
        g.camFlags[0] = (in.cameraLayout & 1u) ? 1.0f : 0.0f;
        std::memcpy(g.js, c.js, sizeof(c.js));
        std::memcpy(g.origin, c.origin, sizeof(c.origin));
        std::memcpy(g.head, c.head, sizeof(c.head));
        std::memcpy(g.boxMin, c.boxMin, sizeof(c.boxMin));
        std::memcpy(g.boxMax, c.boxMax, sizeof(c.boxMax));
    }
    // The GPU path's frame before's camera: the mod's buffer; else the core's copy from this view and purpose's call in
    // the frame before (or, for a second call in the same frame, the one that call used); else none: this frame's own
    // stands for both, as a first frame's matrices do on the CPU path.
    int beforeCopy = -1;
    bool gpuFirst = false;
    if (gpu && !camBefore) {
        if (next && slot.cameraNow >= 0)
            beforeCopy = slot.cameraNow;
        else if (same && slot.cameraBefore >= 0)
            beforeCopy = slot.cameraBefore;
        else if (!same)
            gpuFirst = true;
    }
    int copyTo = 0;  // this call's copy goes where neither the copy it reads nor (next frame) the one kept is
    while (copyTo == beforeCopy || (next && copyTo == slot.cameraNow)) ++copyTo;
    // No camera for the frame before on the GPU: the world's vectors are zero this frame; the volumes would move
    // against a camera taken as still, so they sit it out, but their set is still made: the next frame's frame before.
    bool sitOut = false;
    if (vi.active && gpu && !camBefore && beforeCopy < 0) {
        volume_note(mod, view, purpose, slot, "no camera before",
                    "no camera for the frame before (cameras on the GPU: the first call, after a gap or out of step, "
                    "and no cameraBufferBefore): the world's vectors are zero this frame, the volumes sit it out (kept "
                    "as the next frame's frame before)");
        sitOut = true;
    }
    // The volumes' frame before (the core's own copy), per view and purpose as the cameras': this view and purpose's
    // call in the frame before; a second call with the same input in the frame pairs as the first did; a different
    // input in the same frame, or a call out of step, has none.
    std::shared_ptr<VolumeSet> volumeBefore;
    if (vi.active && !vi.beforeHanded && slot.volNow) {
        if (next)
            volumeBefore = slot.volNow;
        else if (same && slot.volSig == vi.sig)
            volumeBefore = slot.volBefore;
        else if (same)
            volume_note(mod, view, purpose, slot, "second input",
                        "a second, different volume input for this view and purpose in one frame (the next frame's, "
                        "made before the core's xrEndFrame of this one?): no frame before for it");
        else if (outOfStep)
            volume_note(
                mod, view, purpose, slot, "out of step",
                "out of step: a new eye pose since this view and purpose's last call with no xrEndFrame between "
                "(call vectors_make before your xrEndFrame of the frame its views were located for): no frame "
                "before for it");
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = viewFormat;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> depthSrv;  // made per call and let go: no hold on the game's texture after it
    if (FAILED(device->CreateShaderResourceView(depth.Get(), &sd, &depthSrv))) {
        refuse(mod, view, purpose, &slot, "a shader view of the depth couldn't be made");
        return 0;
    }
    // The late probe: at the first GPU call, at each change of the buffer's size, offsets or layout, and every 90
    // calls with vectors_service_log (one at a time).
    const bool probe =
        gpu && !slot.probePending &&
        (!slot.probeAsked || slot.probeBytes != camNowDesc.ByteWidth || slot.probeView != in.viewOffset ||
         slot.probeProjection != in.projectionOffset || slot.probeLayout != in.cameraLayout ||
         (s.verbose.load(std::memory_order_relaxed) && slot.calls % 90 == 0));
    {
        context_hooks::Bypass bypass;  // our calls aren't the game's: the mod's observers don't see them
        // What the draw changes, put back (d3d11_state.h): the game's predicate is set off first (it can't skip the
        // draw and leave stale vectors marked fresh), the output merger's UAVs kept with its targets. Not touched, so
        // left as they are: stream-output targets (no geometry shader draws here). Put back without their class
        // instances: the geometry, hull and domain shaders (set off for the draw).
        d3d11_state::Spec spec;
        spec.parts = d3d11_state::kInputLayout | d3d11_state::kIABuffers | d3d11_state::kVS | d3d11_state::kPS |
                     d3d11_state::kGsHsDs | d3d11_state::kOMUavs | d3d11_state::kBlend | d3d11_state::kDepth |
                     d3d11_state::kRSState | d3d11_state::kViewports | d3d11_state::kPredication;
        spec.vsCb = {0, 3};
        spec.psCb = {0, 1};
        spec.psSrv = {0, 1};
        if (vi.active) {  // the volumes' passes bind more (only then: a call without them puts back what it did)
            spec.psCb = {0, 3};
            spec.vsSrv = {0, 3};
            spec.psSrv = {0, 7};
        }
        spec.unbindFirst = true;
        d3d11_state::Guard<> guard(context, spec);
        ID3D11Buffer* constants = gpu ? s.gpuConstants.Get() : s.constants.Get();
        ID3D11Buffer* cams[3] = {};
        if (gpu) {
            context->UpdateSubresource(constants, 0, nullptr, &g, 0, 0);
            // The game's buffer copied on the GPU into the core's own (never mapped or read back): the camera as it
            // is now, kept as the next frame's frame before's.
            // Into the start of buffers the size the shader declares (nothing bound is smaller than declared).
            const D3D11_BOX nowBox{0, 0, 0, camNowDesc.ByteWidth, 1, 1};
            context->CopySubresourceRegion(slot.cameras[copyTo].Get(), 0, 0, 0, 0, camNow.Get(), 0, &nowBox);
            if (camBefore) {
                const D3D11_BOX beforeBox{0, 0, 0, camBeforeDesc.ByteWidth, 1, 1};
                context->CopySubresourceRegion(slot.cameras[3].Get(), 0, 0, 0, 0, camBefore.Get(), 0, &beforeBox);
            }
            cams[0] = constants, cams[1] = slot.cameras[copyTo].Get();
            cams[2] = camBefore         ? slot.cameras[3].Get()
                      : beforeCopy >= 0 ? slot.cameras[beforeCopy].Get()
                                        : slot.cameras[copyTo].Get();
            context->VSSetConstantBuffers(0, 3, cams);
        } else {
            context->UpdateSubresource(constants, 0, nullptr, &c, 0, 0);
        }
        ID3D11RenderTargetView* targets[2] = {slot.depthRtv.Get(), slot.motionRtv.Get()};
        // First: the depth leaves the game's depth binding (and its output merger UAVs come off).
        context->OMSetRenderTargetsAndUnorderedAccessViews(2, targets, nullptr, 2, 0, nullptr, nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
        context->VSSetShader(gpu ? s.vsGpu.Get() : s.vs.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(gpu ? s.psGpu.Get() : s.ps.Get(), nullptr, 0);
        context->PSSetConstantBuffers(0, 1, &constants);
        context->PSSetShaderResources(0, 1, depthSrv.GetAddressOf());
        context->RSSetState(s.raster.Get());
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        context->RSSetViewports(1, &vp);
        context->Draw(3, 0);
        ++s.cost.draws;
        if (probe) {  // the same vertex shader's verdict into the probe's 1x1 target, copied for a later read
            context->OMSetRenderTargets(1, slot.probeRtv.GetAddressOf(), nullptr);
            const D3D11_VIEWPORT one{0, 0, 1, 1, 0, 1};
            context->RSSetViewports(1, &one);
            context->PSSetShader(s.psProbe.Get(), nullptr, 0);
            context->Draw(3, 0);
            context->CopyResource(slot.probeRead.Get(), slot.probeTarget.Get());
            ++s.cost.draws, ++s.cost.copies;
        }
        if (volumeShaders == 1 && s.selfState == 0) self_test_draw(s, context);
        if (gpu && s.camSelfState == 0) camera_self_test_draw(s, context);
        Pairing* pairing = nullptr;
        if (vi.active) {
            volumeSet = volume_set(s, context, device.Get(), vi, frame, serial);
            if (volumeSet && !sitOut)
                pairing = volume_pairing(s, context, device.Get(), *volumeSet, volumeBefore.get(),
                                         vi.beforeHanded ? 1
                                         : volumeBefore  ? 2
                                                         : 0,
                                         vi.nearest, vi.maxMove);
            if (!volumeSet || (!sitOut && !pairing)) {
                setVolumesAside("set", "the volume set or its pairing couldn't be made (32 sets in use?): none taken");
                volumeSet.reset();
            }
        }
        if (volumeSet && !sitOut) {
            // Had a frame before to pair with (the CPU's count; whether it paired is the GPU's, read back late).
            const VolumeSet* fb = vi.beforeHanded ? volumeSet.get() : volumeBefore.get();
            for (unsigned i = 0; fb && i < volumeSet->count; ++i) {
                if (!volumeSet->records[i].ok) continue;
                bool has = vi.beforeHanded || (!vi.nearest && i < fb->count && fb->records[i].ok);
                if (!has && vi.nearest && !vi.beforeHanded)
                    for (const VolumeRecord& rec : fb->records)
                        has = has || (rec.ok && rec.group == volumeSet->records[i].group);
                withBefore += has ? 1 : 0;
            }
            // This view's prep: per volume K, C, R and its validity; column 256 the view's head path.
            VolConstants k{};
            to_floats(volHeadRel, k.headRel);
            to_floats(volHeadInv, k.headInv);
            if (gpu) {
                to_floats(postNow, k.post);
                to_floats(postBefore, k.postBefore);
                std::memcpy(k.cam, g.cam, sizeof(k.cam));
                std::memcpy(k.camFlags, g.camFlags, sizeof(k.camFlags));
            } else {
                to_floats(dlss::identity(), k.post);
                to_floats(dlss::identity(), k.postBefore);
                for (int i = 0; i < 16; ++i) {
                    split(viewNow[i], k.vHi[i], k.vLo[i]);
                    split(viewBefore[i], k.vbHi[i], k.vbLo[i]);
                }
                to_floats(projNow, k.pNow);
                to_floats(projBefore, k.pBefore);
            }
            std::memcpy(k.js, c.js, sizeof(k.js));
            std::memcpy(k.origin, c.origin, sizeof(k.origin));
            std::memcpy(k.head, c.head, sizeof(k.head));
            std::memcpy(k.boxMin, c.boxMin, sizeof(k.boxMin));
            std::memcpy(k.boxMax, c.boxMax, sizeof(k.boxMax));
            const bool handed = vi.beforeHanded || !volumeBefore;  // (no frame before: the pairing has none to name)
            const VolumeSet& b = handed ? *volumeSet : *volumeBefore;
            k.counts[0] = static_cast<float>(volumeSet->count);
            k.counts[1] = static_cast<float>(b.count);
            k.counts[3] = vi.maxMove;
            std::memcpy(k.nowLayout, volumeSet->layout, sizeof(k.nowLayout));
            std::memcpy(k.beforeLayout, b.layout, sizeof(k.beforeLayout));
            ID3D11Buffer* volConstants = s.volConstants.Get();
            update_buffer(context, volConstants, &k, sizeof(k), s.cost, true);
            context->OMSetRenderTargets(1, slot.prepRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* prepIn[5] = {
                volumeSet->shapesSrv.Get(), b.shapesSrv.Get(), volumeSet->matricesSrv.Get(),
                vi.beforeHanded ? volumeSet->handedSrv.Get() : b.matricesSrv.Get(), pairing->srv.Get()};
            context->PSSetShaderResources(2, 5, prepIn);
            ID3D11Buffer* prepCb[3] = {volConstants, cams[1], cams[2]};
            context->PSSetConstantBuffers(0, gpu ? 3 : 1, prepCb);
            context->VSSetShader(s.vs.Get(), nullptr, 0);
            context->PSSetShader(gpu ? s.psPrepGpu.Get() : s.psPrep.Get(), nullptr, 0);
            context->OMSetDepthStencilState(nullptr, 0);
            const D3D11_VIEWPORT pv{0, 0, static_cast<float>(kPrepWidth), static_cast<float>(kPrepHeight), 0, 1};
            context->RSSetViewports(1, &pv);
            context->Draw(3, 0);
            ++s.cost.draws;
            // The proxies: each volume's rectangle, the smallest volume kept by the depth test.
            context->ClearDepthStencilView(volumeDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
            ++s.cost.clears;
            context->OMSetRenderTargets(1, slot.motionRtv.GetAddressOf(), volumeDsv);
            context->OMSetDepthStencilState(s.volDepthState.Get(), 0);
            ID3D11ShaderResourceView* vsIn[2] = {slot.prepSrv.Get(), volumeSet->shapesSrv.Get()};
            context->VSSetShaderResources(1, 2, vsIn);
            ID3D11ShaderResourceView* psIn[3] = {depthSrv.Get(), slot.prepSrv.Get(), volumeSet->shapesSrv.Get()};
            context->PSSetShaderResources(0, 3, psIn);
            context->VSSetConstantBuffers(0, 1, &volConstants);
            context->PSSetConstantBuffers(0, 1, &volConstants);
            context->VSSetShader(s.vsProxy.Get(), nullptr, 0);
            context->PSSetShader(s.psProxy.Get(), nullptr, 0);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            context->RSSetViewports(1, &vp);
            context->DrawInstanced(4, volumeSet->count, 0, 0);
            ++s.cost.draws;
            s.cost.instances += volumeSet->count;
            if (!slot.volPending) {  // the late probe: the frame's pairing row and this view's validity row
                const D3D11_BOX pairRow{0, 0, 0, kMaxVolumes, 1, 1}, infoRow{0, 12, 0, kMaxVolumes, 13, 1};
                context->CopySubresourceRegion(slot.volRead.Get(), 0, 0, 0, 0, pairing->texture.Get(), 0, &pairRow);
                context->CopySubresourceRegion(slot.volRead.Get(), 0, 0, 1, 0, slot.prep.Get(), 0, &infoRow);
                s.cost.copies += 2;
                slot.volPending = true;
                slot.volCopiedAt = slot.calls;
                slot.volProbeCount = volumeSet->count;
                slot.volProbeMaxMove = vi.maxMove;
                for (unsigned i = 0; i < 8; ++i)
                    slot.volProbeGroups[i] = i < volumeSet->records.size() ? volumeSet->records[i].group : 0;
                slot.volProbeParent.assign(volumeSet->records.size(), 0);
                for (size_t i = 0; i < volumeSet->records.size(); ++i)
                    slot.volProbeParent[i] =
                        vi.nearest && !vi.beforeHanded && volumeSet->records[i].parent >= 0 ? 1 : 0;
            }
        }
    }
    if (probe) {
        slot.probePending = slot.probeAsked = true;
        slot.probeBytes = camNowDesc.ByteWidth, slot.probeView = in.viewOffset;
        slot.probeProjection = in.projectionOffset, slot.probeLayout = in.cameraLayout;
    }

    // Made: the head chain moves on only now (a refused call is a frame without a call). This call's head view is the
    // next frame's frame before's; an eye's is its focus view's in this pose sample.
    if (gap) {  // said at the first gap of a view and purpose and every 1000th; counted in the verbose line
        ++slot.gaps;
        if (headAsked && (slot.gaps == 1 || slot.gaps % 1000 == 0))
            logf(
                "vectors: %s: view %d (%s): a gap of %llu frames since its last call: the head taken as still in the "
                "box and its motion left in for this frame (%llu gaps so far)",
                mod, view, purpose_text(purpose), frame - slot.frame - 1, slot.gaps);
    }
    if (outOfStep) {
        ++slot.outOfStep;
        if (headAsked && (slot.outOfStep == 1 || slot.outOfStep % 1000 == 0))
            logf(
                "vectors: %s: view %d (%s): out of step: a new eye pose arrived since its last call while the core saw "
                "no xrEndFrame between them: the head taken as still in the box and its motion left in for this call "
                "(call vectors_make before your xrEndFrame of the frame its views were located for; %llu so far)",
                mod, view, purpose_text(purpose), slot.outOfStep);
    }
    if (focusAlone && headAsked && !slot.focusAloneSaid && gpu) {
        slot.focusAloneSaid = true;
        logf(
            "vectors: %s: view %d (%s): cameras on the GPU: the focus camera is taken to look where its eye (view %d) "
            "looks (a focus camera turned against its eye needs its matrices as numbers)",
            mod, view, purpose_text(purpose), view & 1);
    }
    if (focusAlone && headAsked && !slot.focusAloneSaid) {
        slot.focusAloneSaid = true;
        logf(
            "vectors: %s: view %d (%s): no call for its eye (view %d) in this pose sample: the focus camera is taken "
            "to "
            "look where its eye looks (call the eye first each frame for a focus camera turned against it)",
            mod, view, purpose_text(purpose), view & 1);
    }
    if (gpu) {
        if (gpuFirst && !slot.gpuFirstSaid) {
            slot.gpuFirstSaid = true;
            logf(
                "vectors: %s: view %d (%s): cameras on the GPU: no camera for the frame before (its first call, after "
                "a gap or out of step, and no cameraBufferBefore): this frame's camera stands for both, as a first "
                "frame's matrices do (said once)",
                mod, view, purpose_text(purpose));
        }
        if (next)
            slot.cameraBefore = slot.cameraNow;
        else if (!same)
            slot.cameraBefore = -1;
        slot.cameraNow = copyTo;
    } else {
        slot.cameraNow = slot.cameraBefore = -1;  // (back to CPU matrices: the copies start again)
    }
    if (!same) {
        slot.beforeAtLast = headBefore;
        slot.beforeAtLastValid = before;
    }
    slot.headAtLast = headNow;
    slot.headAtLastValid = headNowValid;
    slot.headZSign = zSign;
    // The volumes' chain moves on with the cameras': this call's set is the next frame's frame before.
    if (volumeSet) {
        if (!same || slot.volSig != vi.sig) slot.volBefore = volumeBefore;
        slot.volNow = volumeSet;
        slot.volSig = vi.sig;
    } else {
        slot.volNow.reset(), slot.volBefore.reset();
        slot.volSig = 0;
    }
    slot.called = true;
    slot.frame = frame;
    slot.serial = serial;
    if (view < 2) {
        EyeCall& eye = s.eyes[view];
        eye.valid = headNowValid && !gpu;  // (its view matrix is on the GPU: no focus camera can follow it)
        eye.serial = serial;
        eye.zSign = zSign;
        eye.head = headNow;
        eye.view = viewNow;
    }

    ++slot.calls;
    Said now;
    now.w = w, now.h = h, now.depthW = dd.Width, now.depthH = dd.Height, now.format = dd.Format;
    now.box = boxOption, now.removed = removeOption;
    now.gpu = gpu;
    if (gpu) now.viewOffset = in.viewOffset, now.projectionOffset = in.projectionOffset, now.layout = in.cameraLayout;
    if (!slot.said || !(now == slot.last)) {
        const char* name = format_text(dd.Format);
        char camerasText[160] = "";
        if (gpu)
            std::snprintf(camerasText, sizeof(camerasText),
                          "; cameras on the GPU (a %u-byte buffer, view at byte %u, projection at %u%s; the frame "
                          "before's %s)",
                          camNowDesc.ByteWidth, in.viewOffset, in.projectionOffset,
                          (in.cameraLayout & 1u) ? ", column-major" : "",
                          camBefore ? "handed over" : "the core's copy");
        logf(
            "vectors: %s: view %d (%s): %ux%u at %d,%d of a %ux%u depth (%s), depth terms %.6g + %.6g / distance; "
            "head box %s; head's motion taken out: %s%s",
            mod, view, purpose_text(purpose), w, h, r[0], r[1], dd.Width, dd.Height, name ? name : "?",
            in.depthTerms[0], in.depthTerms[1], option_text(boxOption), option_text(removeOption), camerasText);
        // A diagnostic hint, once a view and purpose: depth terms that aren't the projection's.
        double a = 0, b = 0;
        if (!slot.said && shape && !gpu) {
            vectors::projection_depth_terms(projNow, zSign, a, b);
            const double scale = (std::max)(1e-9, std::fabs(a) + std::fabs(b));
            if (std::fabs(a - in.depthTerms[0]) + std::fabs(b - in.depthTerms[1]) > 1e-3 * scale)
                logf(
                    "vectors: %s: view %d (%s): the depth terms handed over (%.6g, %.6g) aren't the projection's "
                    "(%.6g, %.6g): the vectors read the depth through the projection, frame generation through the "
                    "terms",
                    mod, view, purpose_text(purpose), in.depthTerms[0], in.depthTerms[1], a, b);
        }
        slot.said = true;
        slot.last = now;
    }
    if (s.verbose.load(std::memory_order_relaxed) && slot.calls % 90 == 1)
        logf(
            "vectors: %s: view %d (%s): call %llu: jitter %.3f, %.3f px; clip shift %.5f, %.5f; head box %s; head's "
            "motion taken out: %s; %llu refused, %llu gaps, %llu out of step so far",
            mod, view, purpose_text(purpose), slot.calls, in.jitter[0], in.jitter[1], mats.clipX, mats.clipY,
            option_text(boxOption), option_text(removeOption), slot.refusals, slot.gaps, slot.outOfStep);

    SqvfrVectorsOut o = sqvfr::sized<SqvfrVectorsOut>();
    o.motion = slot.motionSrv.Get();
    o.depth = slot.depthSrv.Get();
    o.width = o.viewWidth = w;
    o.height = o.viewHeight = h;
    o.depthTerms[0] = in.depthTerms[0];
    o.depthTerms[1] = in.depthTerms[1];
    o.fresh = 1;
    o.headRemoved = removeOption == kApplied ? 1 : 0;
    o.jitter[0] = in.jitter[0];
    o.jitter[1] = in.jitter[1];
    o.headBox = boxOption == kApplied || boxStill ? 1 : 0;
    o.motionTexture = slot.motion.Get();
    o.depthTexture = slot.depth.Get();
    if (in.volumeCount && (!volumeSet || sitOut) && vi.active) vi.skipped += vi.taken, vi.taken = 0;  // (none drawn)
    o.volumesTaken = volumeSet && !sitOut ? static_cast<int32_t>(vi.taken) : 0;
    o.volumesSkipped = static_cast<int32_t>(vi.skipped);
    o.volumesWithBefore = volumeSet && !sitOut ? withBefore : 0;
    o.volumesPaired = slot.latePaired, o.volumesJumped = slot.lateJumped;
    o.volumesUnpaired = slot.lateUnpaired, o.volumesNoInverse = slot.lateNoInverse;
    o.volumesLateCalls = slot.latePaired < 0 ? -1 : static_cast<int32_t>(slot.calls - slot.lateAt);
    o.volumesGeneral = slot.lateGeneral;
    o.volumesThroughParent = slot.lateParent;
    // The volumes' form, said at the first call that hands them and at each change of how they are handed (the counts
    // are in the line, not in what is compared: a count that changes every frame says nothing new).
    if (in.volumeCount) {
        const std::string key = volume_form_key(vi, vi.buffer != nullptr);
        slot.volProbeForm = key;
        if (key != slot.volForm) {
            slot.volForm = key;
            logf("vectors: %s: view %d (%s): volumes: %u handed, %u taken, %u skipped (%u matrices); %s", mod, view,
                 purpose_text(purpose), vi.handed, volumeSet ? vi.taken : 0u, vi.skipped, vi.matrixCount, key.c_str());
        }
    }
    sqvfr::write_sized(out, o);
    return 1;
}

}  // namespace

void note_eye_poses(const float orientation[2][4], const float position[2][3], bool headLocked) {
    State& s = st();
    const unsigned long long now = GetTickCount64();
    std::lock_guard guard(s.poseMutex);
    // A game that locates in a scene space and in a VIEW space (OpenComposite's eyes-to-head call): the scene's only.
    if (headLocked && s.sceneTick && now - s.sceneTick < 1000) return;
    if (!headLocked) s.sceneTick = now;
    for (int e = 0; e < 2; ++e) {
        const float* q = orientation[e];
        Pose& p = s.pose[e];
        p.valid = std::fabs(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3] - 1.0f) < 0.01f;
        for (int i = 0; i < 4; ++i) p.q[i] = q[i];
        for (int i = 0; i < 3; ++i) p.t[i] = position[e][i];
        p.headLocked = headLocked;
    }
    ++s.poseSerial;
}

void gpu_shaders_hold(bool hold) {
    holdCompile.store(hold);
}

bool gpu_shaders_wait(unsigned ms) {
    return gpu_blobs(st()).wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready;
}

bool volume_shaders_wait(unsigned ms) {
    return vol_blobs(st()).wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready;
}

CallCost last_call_cost() {
    State& s = st();
    std::lock_guard guard(s.mutex);
    return s.cost;
}

void frame_ended() {
    st().frames.fetch_add(1, std::memory_order_relaxed);
    d3d12_volumes::frame_ended();  // (the D3D12 volumes' lifetimes count these frames)
}

int32_t make(const char* modId, void* context, const SqvfrVectorsView* in, SqvfrVectorsOut* out) {
    try {
        State& s = st();
        std::lock_guard guard(s.mutex);
        return make_locked(s, modId && *modId ? modId : "a mod", context, in, out);
    } catch (...) {
        return 0;
    }
}

void set_verbose(bool on) {
    st().verbose.store(on, std::memory_order_relaxed);
    d3d12_volumes::set_verbose(on);
}

void session_ended() {
    d3d12_vectors::session_ended();
    State& s = st();
    {  // the compile task finished before the layer could be unloaded (never at a frame: at the session's end)
        std::shared_future<GpuBlobs> blobs;
        std::shared_future<VolBlobs> volBlobs;
        {
            std::lock_guard guard(s.compileMutex);
            blobs = s.gpuBlobs;
            volBlobs = s.volBlobs;
        }
        if (blobs.valid()) blobs.wait();
        if (volBlobs.valid()) volBlobs.wait();
    }
    {
        std::lock_guard guard(s.mutex);
        reset_volumes(s);
        for (auto& view : s.slots)
            for (Slot& slot : view) slot = Slot();
        for (EyeCall& e : s.eyes) e = EyeCall();
        s.psCamSelf.Reset(), s.camSelfTarget.Reset(), s.camSelfRtv.Reset(), s.camSelfRead.Reset(), s.camSelfState = 0;
        s.vs.Reset(), s.ps.Reset(), s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset(), s.constants.Reset(),
            s.gpuConstants.Reset();
        s.raster.Reset();
        s.device.Reset();
        s.shadersFailed = s.gpuShadersFailed = false;
    }
    std::lock_guard guard(s.poseMutex);
    for (Pose& p : s.pose) p = Pose();
    s.sceneTick = 0;
}

}  // namespace simqvfr::vectors
