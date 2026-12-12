#include "vectors_service.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "../log.h"
#include "../mod_api/mod.hpp"
#include "context_hooks.h"
#include "d3d11_state_guard.h"
#include "vectors_math.h"

namespace simqvfr::vectors {

namespace {

using Microsoft::WRL::ComPtr;

// One full-screen triangle; each pixel's depth read from the mod's texture at the view's rect and its vector made as
// the DLSS views module's vectors shader makes it (dlss_views_shaders.h kVectorsShader: through this frame's clip as
// drawn, into the frame before's without jitter, less where the pixel is now without jitter), plus the head's box and
// removal.
constexpr char kShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R;   // this frame's clip as drawn -> the frame before's without jitter, through the world
    row_major float4x4 R2;  // the same through the tracking space (the head's motion alone)
    row_major float4x4 T;   // this frame's clip as drawn -> the tracking space
    float4 js;              // this frame's clip shift x, y; the view's width, height
    float4 origin;          // the view's top-left in the depth; z: the head's box on; w: the head's motion taken out
    float4 head;            // the eye's position in the tracking space
    float4 boxMin;          // the box about it: x right, y up, z back
    float4 boxMax;
};
Texture2D<float> depthIn : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float2 to_before(float4 before, float2 ndc) {
    return before.w > 1e-6 ? (before.xy / before.w - (ndc - js.xy)) * float2(0.5 * js.z, -0.5 * js.w) : float2(0, 0);
}
struct Out {
    float depth : SV_Target0;
    float2 motion : SV_Target1;
};
Out ps(float4 pos : SV_Position) {
    int2 p = int2(pos.xy) + int2(origin.xy);
    float d = depthIn.Load(int3(p, 0));
    float2 ndc = float2(pos.x / js.z * 2 - 1, 1 - pos.y / js.w * 2);
    float4 c = float4(ndc, d, 1);
    bool inBox = false;
    if (origin.z > 0) {
        float4 q = mul(c, T);
        if (abs(q.w) > 1e-9) {
            float3 rel = q.xyz / q.w - head.xyz;
            inBox = all(rel > boxMin.xyz) && all(rel < boxMax.xyz);
        }
    }
    float2 v = to_before(mul(c, inBox ? R2 : R), ndc);
    if (origin.w > 0)
        v -= to_before(mul(c, R2), ndc);
    Out o;
    o.depth = d;
    o.motion = v;
    return o;
}
)";

struct Constants {
    float r[16], r2[16], t[16];
    float js[4], origin[4], head[4], boxMin[4], boxMax[4];
};
static_assert(sizeof(Constants) % 16 == 0, "a constant buffer is whole float4s");

// What a head option did this call.
// kStill: the box applied with the head taken as still (no pose for the frame before); kNoBefore: the head's motion
// left in for the same reason. Both pass at the next consecutive frame, so the state line doesn't count them a change.
enum Option { kNotAsked = 0, kApplied, kNoPose, kNoBefore, kShape, kViewSpace, kStill };
int settled(int o) {
    return o == kNoBefore || o == kStill ? kApplied : o;
}
const char* option_text(int o) {
    switch (o) {
        case kNotAsked:
            return "not asked";
        case kApplied:
            return "applied";
        case kNoPose:
            return "asked, no located eye pose yet (off)";
        case kNoBefore:
            return "asked, no pose for this view's frame before (its first call, or after a gap): off this frame";
        case kShape:
            return "asked, the projection isn't w = z or w = -z (off)";
        case kViewSpace:
            return "asked, the game locates its views only in a head-locked (VIEW) space: no head motion known (off)";
        case kStill:
            return "applied, the head taken as still this frame (no pose for its frame before: its first call, or "
                   "after a gap)";
        default:
            return "?";
    }
}

// What a view and purpose's lines last said (a change logs again).
struct Said {
    unsigned w = 0, h = 0, depthW = 0, depthH = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int box = -1, removed = -1;  // the head's options: an Option below
    bool operator==(const Said& o) const {
        return w == o.w && h == o.h && depthW == o.depthW && depthH == o.depthH && format == o.format &&
               settled(box) == settled(o.box) && settled(removed) == settled(o.removed);
    }
};

struct Slot {
    ComPtr<ID3D11Texture2D> motion, depth;
    ComPtr<ID3D11RenderTargetView> motionRtv, depthRtv;
    ComPtr<ID3D11ShaderResourceView> motionSrv, depthSrv;
    unsigned w = 0, h = 0;
    bool said = false;
    Said last;
    std::string refusal;  // the last refusal's reason (a new one logs again)
    unsigned long long refusals = 0, calls = 0;
    // The frame (the core's xrEndFrame count) of the last call, the head view at it (the next frame's frame before's)
    // and the frame before's it used (a second call in the same frame uses it again), with the projection's shape.
    bool called = false;
    unsigned long long frame = 0, gaps = 0;
    dlss::M4 headAtLast = dlss::identity(), beforeAtLast = dlss::identity();
    bool headAtLastValid = false, beforeAtLastValid = false;
    double headZSign = 0;
};

// An eye's head view and view matrix at its last call in this pose sample (a focus view of the same frame follows it).
struct EyeCall {
    unsigned long long serial = 0;
    bool valid = false;
    double zSign = 0;
    dlss::M4 head = dlss::identity(), view = dlss::identity();
};

struct Pose {
    double q[4] = {0, 0, 0, 1}, t[3] = {};
    bool valid = false;
    bool headLocked = false;  // located in a VIEW space: the head's motion isn't in it
};

struct State {
    std::mutex mutex;  // the render thread's calls and the session's end
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11RasterizerState> raster;
    bool shadersFailed = false;
    Slot slots[4][2];
    EyeCall eyes[2];
    std::mutex poseMutex;  // the locate thread's poses
    Pose pose[2];
    unsigned long long poseSerial = 0;
    unsigned long long sceneTick = 0;  // GetTickCount64 at the last pose in a scene space (0: none)
    std::atomic<unsigned long long> frames{0};
    std::atomic<bool> verbose{false};
};

State& st() {
    static State* s = new State;  // never destroyed: no D3D release in the process's exit order
    return *s;
}

const char* purpose_text(int purpose) {
    return purpose == SQVFR_VECTORS_FRAMEGEN   ? "frame generation"
           : purpose == SQVFR_VECTORS_UPSCALER ? "upscaler"
                                               : "?";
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

bool ensure_device(State& s, ID3D11Device* device) {
    if (s.device.Get() == device) return s.vs && s.ps && s.constants && s.raster;
    // Another device (a game that made its device again): everything of the old one let go.
    for (auto& view : s.slots)
        for (Slot& slot : view) slot = Slot();
    for (EyeCall& e : s.eyes) e = EyeCall();
    s.vs.Reset(), s.ps.Reset(), s.constants.Reset(), s.raster.Reset();
    s.device = device;
    s.shadersFailed = false;
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", nullptr, nullptr, "vs", "vs_4_0", flags, 0,
                          &vsCode, &errors)) ||
        FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", nullptr, nullptr, "ps", "ps_4_0", flags, 0,
                          &psCode, &errors)) ||
        FAILED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &s.vs)) ||
        FAILED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &s.ps))) {
        s.shadersFailed = true;
        logf("vectors: the service's shaders couldn't be made on this device%s%s", errors ? ": " : "",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Constants);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(device->CreateBuffer(&bd, nullptr, &s.constants)) ||
        FAILED(device->CreateRasterizerState(&rd, &s.raster))) {
        logf("vectors: the service's constant buffer or rasterizer state couldn't be made");
        s.vs.Reset(), s.ps.Reset(), s.constants.Reset(), s.raster.Reset();
        return false;
    }
    return true;
}

bool ensure_slot(ID3D11Device* device, Slot& slot, unsigned w, unsigned h) {
    if (slot.motion && slot.w == w && slot.h == h) return true;
    Slot made;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w, td.Height = h, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &made.motion))) return false;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &made.depth)) ||
        FAILED(device->CreateRenderTargetView(made.motion.Get(), nullptr, &made.motionRtv)) ||
        FAILED(device->CreateRenderTargetView(made.depth.Get(), nullptr, &made.depthRtv)) ||
        FAILED(device->CreateShaderResourceView(made.motion.Get(), nullptr, &made.motionSrv)) ||
        FAILED(device->CreateShaderResourceView(made.depth.Get(), nullptr, &made.depthSrv)))
        return false;
    slot.motion = made.motion, slot.depth = made.depth;
    slot.motionRtv = made.motionRtv, slot.depthRtv = made.depthRtv;
    slot.motionSrv = made.motionSrv, slot.depthSrv = made.depthSrv;
    slot.w = w, slot.h = h;
    return true;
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
    if (in.api != 0) {
        std::snprintf(why, sizeof(why), "api %d isn't offered (0, D3D11, only in this version)", in.api);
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
    bool boxFinite = true;
    for (float b : box) boxFinite = boxFinite && std::isfinite(b) && b >= 0;
    if (!finite(in.depthTerms, 2) || !finite(in.viewMatrix, 16) || !finite(in.projection, 16) ||
        !finite(in.viewMatrixBefore, 16) || !finite(in.projectionBefore, 16) || !std::isfinite(in.jitter[0]) ||
        !std::isfinite(in.jitter[1]) || (in.headBoxOn && !boxFinite)) {
        refuse(mod, view, purpose, &slot,
               "a value that isn't finite (a matrix, the depth terms, the jitter, or the box)");
        return 0;
    }
    const unsigned w = static_cast<unsigned>(r[2]), h = static_cast<unsigned>(r[3]);
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device || !ensure_device(s, device.Get())) {
        refuse(mod, view, purpose, &slot, "the service's shaders couldn't be made on this device");
        return 0;
    }
    if (!ensure_slot(device.Get(), slot, w, h)) {
        std::snprintf(why, sizeof(why), "its %ux%u textures couldn't be made", w, h);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }

    // The head: the eye's located pose, the head view for this view's camera, the one at the last call as the frame
    // before's.
    const dlss::M4 viewNow = m4(in.viewMatrix), projNow = m4(in.projection);
    const dlss::M4 viewBefore = m4(in.viewMatrixBefore), projBefore = m4(in.projectionBefore);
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
    const bool shape = vectors::head_projection(projNow, zSign);
    if (shape && pose.valid && !pose.headLocked) {
        headNow = vectors::head_view(pose.q, pose.t, zSign);
        for (int i = 0; i < 3; ++i) eyePos[i] = pose.t[i];
        headNowValid = true;
        const EyeCall& eye = s.eyes[view & 1];
        if (view >= 2 && eye.valid && eye.serial == serial && eye.zSign == zSign) {
            dlss::M4 focusHead;
            if (vectors::focus_head_view(eye.head, eye.view, viewNow, focusHead)) headNow = focusHead;
        }
    }
    // The frame before's head view: the head at this view and purpose's call in the frame before (the core's xrEndFrame
    // counts the frames); a second call in the same frame uses that call's again. After a gap (or at the first call)
    // there is none: the box takes the head as still for this frame, the removal is left out.
    const unsigned long long frame = s.frames.load(std::memory_order_relaxed);
    const bool next = slot.called && frame == slot.frame + 1, same = slot.called && frame == slot.frame;
    const bool gap = slot.called && !next && !same;
    dlss::M4 headBefore = dlss::identity();
    bool before = false;
    if (headNowValid && slot.headZSign == zSign) {
        if (next && slot.headAtLastValid)
            headBefore = slot.headAtLast, before = true;
        else if (same && slot.beforeAtLastValid)
            headBefore = slot.beforeAtLast, before = true;
    }
    if (headAsked) {
        const int missing = !shape ? kShape : !pose.valid ? kNoPose : pose.headLocked ? kViewSpace : kApplied;
        if (in.headBoxOn) boxOption = missing == kApplied && !before ? kStill : missing;
        if (in.removeHead) removeOption = missing == kApplied && !before ? kNoBefore : missing;
    }
    // The box without a frame before's head: the head taken as still (better for what's in it than the world's motion).
    const bool boxStill = boxOption == kStill;
    vectors::Matrices mats;
    if (!vectors::matrices(viewNow, projNow, viewBefore, projBefore, in.jitter[0], in.jitter[1], w, h,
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
    if (gap) {  // said at the first gap of a view and purpose and every 1000th; counted in the verbose line
        ++slot.gaps;
        if (headAsked && (slot.gaps == 1 || slot.gaps % 1000 == 0))
            logf(
                "vectors: %s: view %d (%s): a gap of %llu frames since its last call: the head taken as still in the "
                "box and its motion left in for this frame (%llu gaps so far)",
                mod, view, purpose_text(purpose), frame - slot.frame - 1, slot.gaps);
    }
    // This call's head view: the next frame's frame before's; an eye's: its focus view's in this pose sample.
    if (!same) {
        slot.beforeAtLast = headBefore;
        slot.beforeAtLastValid = before;
    }
    slot.headAtLast = headNow;
    slot.headAtLastValid = headNowValid;
    slot.headZSign = zSign;
    slot.called = true;
    slot.frame = frame;
    if (view < 2) {
        EyeCall& eye = s.eyes[view];
        eye.valid = headNowValid;
        eye.serial = serial;
        eye.zSign = zSign;
        eye.head = headNow;
        eye.view = viewNow;
    }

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

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = viewFormat;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> depthSrv;  // made per call and let go: no hold on the game's texture after it
    if (FAILED(device->CreateShaderResourceView(depth.Get(), &sd, &depthSrv))) {
        refuse(mod, view, purpose, &slot, "a shader view of the depth couldn't be made");
        return 0;
    }
    {
        context_hooks::Bypass bypass;  // our calls aren't the game's: the mod's observers don't see them
        StateGuard guard(context);
        context->UpdateSubresource(s.constants.Get(), 0, nullptr, &c, 0, 0);
        ID3D11RenderTargetView* targets[2] = {slot.depthRtv.Get(), slot.motionRtv.Get()};
        context->OMSetRenderTargets(2, targets, nullptr);  // first: the depth leaves the game's depth binding
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
        context->VSSetShader(s.vs.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(s.ps.Get(), nullptr, 0);
        context->PSSetConstantBuffers(0, 1, s.constants.GetAddressOf());
        context->PSSetShaderResources(0, 1, depthSrv.GetAddressOf());
        context->RSSetState(s.raster.Get());
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        context->RSSetViewports(1, &vp);
        context->Draw(3, 0);
    }

    ++slot.calls;
    Said now;
    now.w = w, now.h = h, now.depthW = dd.Width, now.depthH = dd.Height, now.format = dd.Format;
    now.box = boxOption, now.removed = removeOption;
    if (!slot.said || !(now == slot.last)) {
        const char* name = format_text(dd.Format);
        logf(
            "vectors: %s: view %d (%s): %ux%u at %d,%d of a %ux%u depth (%s), depth terms %.6g + %.6g / distance; "
            "head box %s; head's motion taken out: %s",
            mod, view, purpose_text(purpose), w, h, r[0], r[1], dd.Width, dd.Height, name ? name : "?",
            in.depthTerms[0], in.depthTerms[1], option_text(boxOption), option_text(removeOption));
        // A diagnostic hint, once a view and purpose: depth terms that aren't the projection's.
        double a = 0, b = 0;
        if (!slot.said && shape) {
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
            "motion taken out: %s; %llu refused, %llu gaps so far",
            mod, view, purpose_text(purpose), slot.calls, in.jitter[0], in.jitter[1], mats.clipX, mats.clipY,
            option_text(boxOption), option_text(removeOption), slot.refusals, slot.gaps);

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

void frame_ended() {
    st().frames.fetch_add(1, std::memory_order_relaxed);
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
}

void session_ended() {
    State& s = st();
    {
        std::lock_guard guard(s.mutex);
        for (auto& view : s.slots)
            for (Slot& slot : view) slot = Slot();
        for (EyeCall& e : s.eyes) e = EyeCall();
        s.vs.Reset(), s.ps.Reset(), s.constants.Reset(), s.raster.Reset();
        s.device.Reset();
        s.shadersFailed = false;
    }
    std::lock_guard guard(s.poseMutex);
    for (Pose& p : s.pose) p = Pose();
    s.sceneTick = 0;
}

}  // namespace simqvfr::vectors
