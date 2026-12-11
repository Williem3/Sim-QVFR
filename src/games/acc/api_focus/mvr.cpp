// ACC's API route: NVIDIA's multi-view rendering setup (R2 step 3).

#include "games/acc/api_focus/mvr.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdint>

#include "log.h"
#include "engine/nvapi_stereo.h"
#include "games/acc/room_plan.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/eye_params.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/shader_diag.h"

namespace acc {

namespace api_focus_impl {

// ---- NVIDIA's multi-view rendering (R2 step 3; stage 1, 2026-11-26) -------------------------------------------------
// ACC's two-eye prepass and base pass draws drawn with their focus views in the same draw: each vertex shader's twin
// (dxbc::add_second_view, the remap by instance: each eye's focus projection) writes a second position that NVAPI's
// two views route to viewport 1, the focus pair laid out in the room beside the cut eyes (the room: option B).
// Stage 1 draws it beside the focus views' redraws (which still feed the focus views), so one run compares the two
// (Ctrl+Alt+D dumps both); [experiment] acc_mvr=1, development switch Ctrl+Alt+M.
bool mvrTried = false, mvrReady = false;

// The way the focus views are drawn in the eyes' passes: NVIDIA's multi-view rendering (NVAPI's two views, RTX 20 and
// newer) or Sim-QVFR's own (SMVR: each instance drawn twice, the vertex shader's twin picking the viewport; any D3D11.3
// GPU with D3D11_OPTIONS3 VPAndRTArrayIndexFromAnyShaderFeedingRasterizer). NVIDIA's first; [experiment]
// acc_mvr_software=1 forces SMVR (its test on NVIDIA).
bool mvrInstancing = false, mvrForceSoftware = false;

unsigned long long smvrDraws = 0, smvrNoLayout = 0, smvrLayoutTwins = 0;

struct SmvrLayout {
    bool ok = false;                   // the draw can be doubled with it
    ComPtr<ID3D11InputLayout> twin;    // null: the game's serves as is
};

std::unordered_map<ID3D11InputLayout*, SmvrLayout> smvrLayoutTwin;

ComPtr<ID3D11Buffer> mvrRemapCb;

ComPtr<ID3D11Buffer> mvrVariantCb[4];  // the remap variants the pixel probe tries (0: mvrRemapCb's own)

std::unordered_map<ID3D11VertexShader*, int> mvrVariant;  // a shader's variant the pixel probe chose (1-3), or -1: off

std::unordered_map<ID3D11VertexShader*, ComPtr<ID3D11VertexShader>> mvrTwins;  // null: none can be made

std::unordered_map<uint64_t, ComPtr<ID3D11VertexShader>> mvrTwinByCode;

std::unordered_map<ID3D11VertexShader*, std::vector<uint8_t>> mvrTwinCode;  // the game shader's converted code

std::unordered_map<ID3D11VertexShader*, TwinInfo> mvrTwinInfo;

std::unordered_set<ID3D11VertexShader*> mvrShunned;  // shaders whose view 1 the raster probe found unzoomed

TwinInfo twin_info(const simqvfr::dxbc::SecondView& sv, int nvStatus) {
    TwinInfo t;
    t.position = sv.positionRegister;
    t.right = sv.rightRegister;
    t.mask = sv.maskRegister;
    t.instance = sv.instanceRegister;
    t.writes = sv.positionWrites;
    t.nvStatus = nvStatus;
    if (sv.bytecode.size() > 64) {  // the program's version token and the output signature's element count
        const uint8_t* d = sv.bytecode.data();
        const uint32_t chunks = *reinterpret_cast<const uint32_t*>(d + 28);
        for (uint32_t c = 0; c < chunks; ++c) {
            const uint32_t off = *reinterpret_cast<const uint32_t*>(d + 32 + 4 * c);
            if (off + 16 > sv.bytecode.size())
                break;
            const uint32_t cc = *reinterpret_cast<const uint32_t*>(d + off);
            if (cc == 0x52444853u || cc == 0x58454853u)  // SHDR / SHEX
                t.version = *reinterpret_cast<const uint32_t*>(d + off + 8);
            if (cc == 0x4e47534fu) {  // OSGN
                t.outputs = *reinterpret_cast<const uint32_t*>(d + off + 8);
                const uint32_t n = t.outputs;
                for (uint32_t k = 0; k < n && off + 8 + 8 + 24 * (k + 1) <= sv.bytecode.size(); ++k) {
                    const uint8_t* e = d + off + 8 + 8 + 24 * k;
                    const uint32_t sysValue = *reinterpret_cast<const uint32_t*>(e + 8);
                    t.clipDistance = t.clipDistance || sysValue == 2;  // D3D_NAME_CLIP_DISTANCE
                }
            }
        }
    }
    return t;
}

uint64_t mvrRemapFrame = ~0ull;

unsigned long long mvrDraws = 0, mvrNoTwin = 0, mvrNoCode = 0, mvrRefused = 0, mvrTessellated = 0, mvrGeometry = 0;

// "acc mvr no twin:" (once a window): each vertex shader whose two-eye prepass/base draws had no twin, with its draws
UINT drawCountNow = 0;  // the draw being cut: its index or vertex count (on_draw_before)

std::unordered_map<void*, NoTwinStat> noTwinStats;

void note_no_twin(ID3D11DeviceContext* context, ID3D11VertexShader* vs) {
    if (!vs)
        return;
    NoTwinStat& st = noTwinStats[vs];
    if (st.layoutElems == -2) {  // (once a shader a window: the layout read back)
        ComPtr<ID3D11InputLayout> layout;
        context->IAGetInputLayout(&layout);
        st.layoutElems = 0;
        if (layout) {
            std::lock_guard guard(shaderMutex);
            const auto it = layoutsKept.find(layout.Get());
            st.layoutElems = it != layoutsKept.end() ? static_cast<int>(it->second.elements.size()) : -1;
        }
    }
    ++st.draws;
    ++(gbRtCount >= 3 ? st.base : st.prepass);
    st.minCount = std::min(st.minCount, drawCountNow);
    st.maxCount = std::max(st.maxCount, drawCountNow);
}

// View 1's viewport by eye (the twin's NV_VIEWPORT_MASK): left focus view viewport 1, right viewport 2. Both carry the
// pair's transform; the scissors keep each eye's geometry inside its own focus view (one viewport and one scissor over
// the pair let big cockpit meshes past an eye's box spill into the other eye's focus view: the double images, proven
// 2026-11-26 from the vertex dumps).
constexpr uint32_t kMvrMaskRight = 0x00040001;

void mvr_focus_scissors(int x0, D3D11_RECT* out) {
    for (int e = 0; e < 2; ++e)
        out[e] = {static_cast<LONG>(x0 + focus_x0(e)), 0, static_cast<LONG>(x0 + focus_x0(e) + focusW), static_cast<LONG>(focusH)};
}

bool mvr_ready() {
    if (mvrTried)
        return mvrReady;
    mvrTried = true;
    const simqvfr::nvapi::Support sup = simqvfr::nvapi::query(device.Get());
    D3D11_FEATURE_DATA_D3D11_OPTIONS3 o3{};
    const bool options3 = SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o3, sizeof(o3))) &&
                          o3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer;
    const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const bool nvidia = sup.xyzw && !mvrForceSoftware;
    mvrInstancing = !nvidia && options3;
    mvr_plan_stale();
    mvrReady = (nvidia || mvrInstancing) && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &mvrRemapCb));
    simqvfr::logf("acc api focus: MVR: NVAPI loaded %d, two views with an own position (XYZW) %d (status %d %s); the "
                  "viewport from any shader (D3D11_OPTIONS3) %d%s: %s",
                  sup.loaded, sup.xyzw, sup.status, simqvfr::nvapi::status_name(sup.status), options3 ? 1 : 0,
                  mvrForceSoftware ? ", Sim-QVFR's own forced (acc_mvr_software=1)" : "",
                  !mvrReady ? "NOT available (the focus views' redraws stay)"
                  : mvrInstancing ? "on: multi-view rendering by instancing (SMVR, Sim-QVFR's own)"
                                  : "on: NVIDIA's multi-view rendering (MVR)");
    return mvrReady;
}

// The twin of vertex shader `vs`, made at its first use from the code kept at its creation. Null: none.
ID3D11VertexShader* mvr_twin(ID3D11VertexShader* vs) {
    if (mvrShunned.count(vs))
        return nullptr;
    if (late_twin_gated(vs))
        return nullptr;  // (acc_mvr_late_twins: made before the session, its twin only while round 4 is on)
    if (const auto it = mvrTwins.find(vs); it != mvrTwins.end())
        return it->second.Get();
    ComPtr<ID3D11VertexShader>& slot = mvrTwins[vs];
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(vs); k != shaderCode.end())
            code = k->second;
    }
    if (code.empty()) {
        ++mvrNoCode;
        return nullptr;
    }
    const uint64_t h = hash_words(code.data(), static_cast<unsigned>(code.size() & ~size_t{3}),
                                  mvrInstancing ? 0x534d5652ull : 0x4d56523ull);
    if (const auto c = mvrTwinByCode.find(h); c != mvrTwinByCode.end()) {
        slot = c->second;
        if (slot) {  // the converted code too (the probe)
            simqvfr::dxbc::SecondViewOptions o2;
            o2.remapByInstance = true;
            o2.maskOdd = kMvrMaskRight;
            const simqvfr::dxbc::SecondView sv2 = simqvfr::dxbc::add_second_view(code.data(), code.size(), o2);
            mvrTwinCode[vs] = sv2.bytecode;
            mvrTwinInfo[vs] = twin_info(sv2, 0);
        }
        return slot.Get();
    }
    if (mvrInstancing) {  // Sim-QVFR's own: the instanced twin, made by D3D11
        simqvfr::dxbc::InstancedViewOptions io;
        io.remapByInstance = true;
        const simqvfr::dxbc::InstancedView iv = simqvfr::dxbc::add_instanced_view(code.data(), code.size(), io);
        ComPtr<ID3D11VertexShader> twin;
        if (iv.bytecode.empty() || !originalCreateVs ||
            FAILED(originalCreateVs(device.Get(), iv.bytecode.data(), iv.bytecode.size(), nullptr,
                                    reinterpret_cast<void**>(twin.GetAddressOf())))) {
            ++mvrRefused;
            static unsigned loggedI = 0;
            if (loggedI++ < 6)
                simqvfr::logf("acc api focus: SMVR: a vertex shader's instanced twin not made: %s",
                              iv.error.empty() ? "D3D11 refused it" : iv.error.c_str());
            twin.Reset();
        }
        mvrTwinByCode[h] = twin;
        slot = twin;
        return slot.Get();
    }
    simqvfr::dxbc::SecondViewOptions o;
    o.remapByInstance = true;
    o.maskOdd = kMvrMaskRight;
    const simqvfr::dxbc::SecondView sv = simqvfr::dxbc::add_second_view(code.data(), code.size(), o);
    ComPtr<ID3D11VertexShader> twin;
    const int status = sv.bytecode.empty() ? -1 : simqvfr::nvapi::create_second_view_shader(device.Get(), sv, &twin);
    if (status != 0 || !twin) {
        ++mvrRefused;
        static unsigned logged = 0;
        if (logged++ < 6)
            simqvfr::logf("acc api focus: MVR: a vertex shader's twin not made: %s (NVAPI %d)",
                          sv.error.empty() ? "created" : sv.error.c_str(), status);
        twin.Reset();
    }
    mvrTwinByCode[h] = twin;
    if (twin)
        mvrTwinCode[vs] = sv.bytecode;
    mvrTwinInfo[vs] = twin_info(sv, status);
    slot = twin;
    return slot.Get();
}

// SMVR: the bound input layout's twin with every per-instance step rate doubled (each pair of instances the game's
// one). Returns false when the layout has per-instance data and no twin can be made (made before the session: its
// elements unknown): that draw stays the redraws'. `twin` null: the game's layout serves as is.
bool smvr_layout(ID3D11InputLayout* layout, ID3D11InputLayout** twin) {
    *twin = nullptr;
    if (!layout)
        return true;
    if (const auto it = smvrLayoutTwin.find(layout); it != smvrLayoutTwin.end()) {
        *twin = it->second.twin.Get();
        return it->second.ok;
    }
    KeptLayout k;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto it = layoutsKept.find(layout); it != layoutsKept.end())
            k = it->second;
    }
    SmvrLayout& slot = smvrLayoutTwin[layout];
    if (k.elements.empty())
        return slot.ok = false;  // unknown (made before the session): a per-instance stream may be in it
    if (!k.perInstance)
        return slot.ok = true;
    std::vector<D3D11_INPUT_ELEMENT_DESC> el = k.elements;
    for (size_t i = 0; i < el.size(); ++i) {
        el[i].SemanticName = k.names[i].c_str();
        if (el[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA)
            el[i].InstanceDataStepRate *= 2;
    }
    if (originalCreateLayout && SUCCEEDED(originalCreateLayout(device.Get(), el.data(), static_cast<UINT>(el.size()),
                                                               k.signature.data(), k.signature.size(), &slot.twin)))
        ++smvrLayoutTwins;
    slot.ok = slot.twin != nullptr;
    *twin = slot.twin.Get();
    return slot.ok;
}

// The room: the focus pair beside the cut eye pair (aligned to 16 pixels).
int mvr_room_x() { return room_x(cutW, cutGap); }  // (room_plan.h)

// Each eye's remap for its instances, once a frame: UE's instanced stereo squeezes each eye into its share of the pair
// viewport (x_sq = p/2 x + s (1 - p/2) w, s = -1 left, +1 right, p = 2 W / (2 W + gap): the View's width share), and
// so does view 1 into the focus pair's (pf); with the focus remap x_f = a x + b w of the unsqueezed eye clip:
// x_f_sq = (pf/p) a x_sq + (0.5 pf b + s (1 - pf/2) - (pf/p) a s (1 - p/2)) w; y as the focus remap (c, d).
// This frame's focus boxes decided from a two-eye draw's own Views before MVR draws with them (2026-11-27, gaze on:
// MVR's remap was locked at the frame's first MVR draw, before any redraw had called focus_for, so every MVR draw used
// the PREVIOUS frame's box while the redraws, the per-eye passes, our DLSS and the layer used this frame's: the base
// pass failed its depth test against prepass redraws a box-move apart, surfaces vanished while the box slid). True when
// both eyes' boxes are this frame's.
bool decide_boxes(ID3D11Buffer* const* cbs, int n) {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i) {
        const auto s = cbs[i] ? shadows.find(cbs[i]) : shadows.end();
        if (s == shadows.end() || !shadow_view(s->second))
            continue;
        const float* bufferSize = vec(s->second.floats, fv::kBufferSizeAndInvSize);
        const float* viewSize = vec(s->second.floats, fv::kViewSizeAndInvSize);
        // the eye pair's own Views (as the redraws' swap takes them): the eye targets' size, two views across
        if (std::fabs(bufferSize[0] - eyeBuffer[0]) > 0.5f || std::fabs(bufferSize[1] - eyeBuffer[1]) > 0.5f ||
            2 * viewSize[0] + kGap > bufferSize[0] + 4.5f || viewSize[1] > bufferSize[1] + 0.5f)
            continue;
        focus_for(s->second.floats);
    }
    return eyes[0].valid && eyes[1].valid && eyes[0].frame == now && eyes[1].frame == now;
}

unsigned long long mvrBoxesNotReady = 0;

void mvr_remap_update() {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (mvrRemapFrame == now)
        return;
    mvrRemapFrame = now;
    const double p = 2.0 * cutW / (2.0 * cutW + kGap), pf = 2.0 * focusW / (2.0 * focusW + kGap);
    float r[8];
    for (int e = 0; e < 2; ++e) {
        const simqvfr::ClipRemap& m = eyes[e].now;
        const double sgn = e == 0 ? -1.0 : 1.0;
        r[4 * e + 0] = static_cast<float>(pf / p * m.a);
        r[4 * e + 1] = static_cast<float>(0.5 * pf * m.b + sgn * (1 - pf / 2) - pf / p * m.a * sgn * (1 - p / 2));
        r[4 * e + 2] = static_cast<float>(m.c);
        r[4 * e + 3] = static_cast<float>(m.d);
        // The jitter (2026-11-26, run 21:19: the double images stayed with the differing shaders off, and the road went
        // black where its prepass came from MVR and its base pass from a redraw): the eye's sub-pixel offset jp pixels
        // is jp x 2 / cutW in the cut eye's clip, so MVR's view 1 carried a x that (1.5 focus pixels for 1 eye pixel),
        // while the focus Views (the redraws, the velocity pass, our DLSS's jitter input) carry jp x 2 / focusW: the
        // two never met, depth tests between them failed (EQUAL on the base pass) and DLSS ghosted the near cockpit.
        // So view 1 gets the focus Views' own: B += pf/2 (jf - a jp 2/cutW), D += jf_y - c jp_y 2/cutH.
        // (this frame's: from the eye's own View bound for this draw, as the focus View will be synthesized from it)
        double jfx = eyes[e].focusJitter[0], jfy = eyes[e].focusJitter[1];
        for (int i = 0; i < kSlots; ++i) {
            ID3D11Buffer* b = gb.cb[0][i];
            const auto sh = b ? shadows.find(b) : shadows.end();
            if (sh == shadows.end() || !shadow_view(sh->second) || eye_of(sh->second.floats) != e)
                continue;
            const float* jit = vec(sh->second.floats, fv::kTemporalAAJitter);
            const float* size = vec(sh->second.floats, fv::kViewSizeAndInvSize);
            if (focusW > 0 && focusH > 0) {
                jfx = jit[0] * size[0] / focusW;
                jfy = jit[1] * size[1] / focusH;
            }
            break;
        }
        if (cutW > 0 && cutH > 0 && focusW > 0 && focusH > 0) {
            const double jex = jfx * focusW / cutW, jey = jfy * focusH / cutH;  // the eye's, in the cut eye's clip
            r[4 * e + 1] += static_cast<float>(0.5 * pf * (jfx - m.a * jex));
            r[4 * e + 3] += static_cast<float>(jfy - m.c * jey);
        }
    }
    context1->UpdateSubresource(mvrRemapCb.Get(), 0, nullptr, r, 0, 0);
    {  // the variants: 1 eyes swapped, 2 the position taken as unsqueezed (A = pf/2 a, B = pf/2 b + s (1 - pf/2)), 3 both
        float v[4][8];
        std::memcpy(v[0], r, sizeof(r));
        for (int e = 0; e < 2; ++e) {
            const simqvfr::ClipRemap& m = eyes[e].now;
            const double sgn = e == 0 ? -1.0 : 1.0;
            v[2][4 * e + 0] = static_cast<float>(pf / 2 * m.a);
            v[2][4 * e + 1] = static_cast<float>(pf / 2 * m.b + sgn * (1 - pf / 2));
            v[2][4 * e + 2] = static_cast<float>(m.c);
            v[2][4 * e + 3] = static_cast<float>(m.d);
        }
        for (int k = 0; k < 4; ++k) {
            v[1][k] = r[4 + k];
            v[1][4 + k] = r[k];
            v[3][k] = v[2][4 + k];
            v[3][4 + k] = v[2][k];
        }
        for (int k = 1; k < 4; ++k) {
            if (!mvrVariantCb[k]) {
                mvr_plan_stale();
                const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                device->CreateBuffer(&bd, nullptr, &mvrVariantCb[k]);
            }
            if (mvrVariantCb[k])
                context1->UpdateSubresource(mvrVariantCb[k].Get(), 0, nullptr, v[k], 0, 0);
        }
        mvrVariantCb[0] = mvrRemapCb;
    }
    static unsigned logged = 0;
    if (logged++ < 2)
        simqvfr::logf("acc api focus: MVR: remaps (p %.5f, pf %.5f): left %g %g %g %g, right %g %g %g %g; room at x %d, "
                      "focus pair %dx%d", p, pf, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], mvr_room_x(), pair_width(),
                      focusH);
}

}  // namespace api_focus_impl

}  // namespace acc
