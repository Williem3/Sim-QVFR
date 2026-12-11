// ACC's API route: R2, the cut (the eyes at the live periphery's share, in their targets' corner).

#include "games/acc/api_focus/cut.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>
#include <cstdint>

#include "log.h"
#include "games/acc/api_focus_trace.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"

namespace acc {

namespace api_focus_impl {

// ---- R2: the cut (the eyes at the live periphery's share, in their own targets' corner) ----------------------------
PhaseSet cutSet;

unsigned long long cutDraws = 0, cutDispatches = 0, cutSkipped = 0;

// The cut applies until ACC's DLSS evaluates (it upscales the cut eyes to their output); without ACC's DLSS: never
// (its post chain would need the cut too).
int gap_now() { return cutPhase ? cutGap : kGap; }

bool cut_now() {
    return config.composed && (cutScale < 0.999 || roomScale > 1.001) && cutW > 16 && cutH > 16 && eyes[0].valid && eyes[1].valid &&
           eyeBuffer[0] > 0 && cut_runs() && !postPhase && !cutSuppressed && !cutHeldOff &&
           !(acc_dlss_done(0) && acc_dlss_done(1));
}

// The cut for one eye's pass (-1: a two-eye draw): until that eye's own DLSS (both eyes': until the first).
bool cut_for(int e) { return e < 0 ? !acc_dlss_now() : !acc_dlss_done(e); }

void enter_cut() {
    cutSet.w = cutW;
    cutSet.h = cutH;
    // No flush: the focus views' recorded draws keep their own resources alive and the cut only rewrites the game's
    // own calls (flushing at each one made 11 command lists a frame 235: the cut cost frames, 2026-11-25 analysis).
    swap_set(cutSet, false);
    cutPhase = true;
}

void leave_cut() {
    if (!cutPhase)
        return;
    swap_set(cutSet, false);
    cutPhase = false;
}

// Where eye `e`'s image is in its targets this frame (the cut's corner, or the eye's own rectangle): what resamples
// of the eye's images read from.
void drawn_eye(int e, float (&min)[2], float (&size)[2]) {
    if (config.composed && (cutScale < 0.999 || roomScale > 1.001) && cutW > 16 && cut_runs() && !cutSuppressed &&
        !cutHeldOff) {
        min[0] = static_cast<float>(e == 0 ? 0 : cutW + cutGap);
        min[1] = 0;
        size[0] = static_cast<float>(cutW);
        size[1] = static_cast<float>(cutH);
        return;
    }
    min[0] = eyes[e].eyeRectMin[0];
    min[1] = eyes[e].eyeRectMin[1];
    size[0] = eyes[e].eyeSize[0];
    size[1] = eyes[e].eyeSize[1];
}

// Into the post phase (our DLSS has run this frame), when the views are shown larger than drawn.
void enter_post_phase() {
    if (postPhase || !config.composed || outW == focusW && outH == focusH || !acc_output_eye_size())
        return;
    otherPhase.w = outW;
    otherPhase.h = outH;
    swap_phase();
    if (postPhaseLogged++ < 2)
        simqvfr::logf("acc api focus: the focus views drawn at %dx%d, upscaled to %dx%d by our DLSS; ACC's post chain "
                      "drawn again for them at %dx%d", otherPhase.w, otherPhase.h, focusW, focusH, focusW, focusH);
}

// Back to the scene's set (a frame's start, before anything else).
void leave_post_phase() {
    if (postPhase)
        swap_phase();
}

// Every twin of both sets gone (a new layout, the session's end).
void clear_post_set() {
    otherPhase = PhaseSet{};
}

// Every texture twin and the views on them gone (made again at the next sizes), the capacity with them.
void drop_twins() {
    clear_post_set();
    rtvTwins.clear();
    dsvTwins.clear();
    srvTwins.clear();
    uavTwins.clear();
    twinTextures.clear();
    mipTwinEye.clear();
    fog_volumes_clear();
    eyeDepth.Reset();
    twinDepth.Reset();
    valueMap = ValueMap{};
    capW = capH = capOutW = capOutH = 0;
}

// Eye `e`'s View as the eye is actually drawn (R2's cut and the room: in its targets' corner at the cut's size, not
// where and how large the game's View says): for a focus pass reading the EYE's own textures through it (the deferred
// light's contact-shadow march, add_eye_march's cb12). Without the cut it is the game's View. 2026-11-26 MVR run: the
// right focus view's dark shadow-like patches, the dump's pose check for eye 1 at 0%.
std::unordered_map<ID3D11Buffer*, EyeLayoutView> eyeDrawnViews;

bool eyeDrawnViewOn = true;  // Ctrl+Alt+U (development builds): the game's View instead, for the A/B

unsigned eyeDrawnLogged = 0;

ID3D11Buffer* eye_drawn_view(ID3D11Buffer* b, int e) {
    const auto s = shadows.find(b);
    if (!eyeDrawnViewOn || s == shadows.end() || !shadow_view(s->second) || (e != 0 && e != 1) || !eyes[e].valid)
        return b;
    float dmin[2], dsize[2];
    drawn_eye(e, dmin, dsize);
    const float* gameRect = vec(s->second.floats, fv::kViewSizeAndInvSize);
    if (std::fabs(dsize[0] - gameRect[0]) < 0.5f && std::fabs(dsize[1] - gameRect[1]) < 0.5f &&
        std::fabs(dmin[0] - eyes[e].eyeRectMin[0]) < 0.5f)
        return b;  // drawn where the game's View says
    EyeLayoutView& t = eyeDrawnViews[b];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (t.buffer && t.generation == s->second.generation && t.frame == now && t.eye == e)
        return t.buffer.Get();
    const unsigned bytes = static_cast<unsigned>(s->second.floats.size() * 4);
    if (!t.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
            return b;
    }
    fv::Params p;  // no remap: the eye's own projection, at the drawn rectangle
    p.rectMin[0] = dmin[0];
    p.rectMin[1] = dmin[1];
    p.size[0] = dsize[0];
    p.size[1] = dsize[1];
    p.buffer[0] = eyeBuffer[0];
    p.buffer[1] = eyeBuffer[1];
    std::vector<float> f(s->second.floats.size());
    if (!fv::synthesize(s->second.floats.data(), f.size(), p, f.data()))
        return b;
    std::memcpy(f.data() + fv::kTemporalAAJitter * 4, s->second.floats.data() + fv::kTemporalAAJitter * 4, 16);
    context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, f.data(), 0, 0);
    t.generation = s->second.generation;
    t.frame = now;
    t.eye = e;
    if (eyeDrawnLogged < 4) {
        ++eyeDrawnLogged;
        simqvfr::logf("acc api focus: eye %d's View as drawn: %.0fx%.0f at %.0f,%.0f in %.0fx%.0f (the game's says %.0fx%.0f at "
                      "%.0f,%.0f)", e, dsize[0], dsize[1], dmin[0], dmin[1], eyeBuffer[0], eyeBuffer[1], gameRect[0],
                      gameRect[1], eyes[e].eyeRectMin[0], eyes[e].eyeRectMin[1]);
    }
    return t.buffer.Get();
}

// Development A/Bs for the shadows rendering in and wobbling with the head (2026-11-27 analysis: the contact-shadow
// march's jitter misregistration, and the march itself): Ctrl+Alt+J the eye-layout View's jitter as drawn (default on),
// Ctrl+Alt+H the march twin off (the light pass as ACC drew it, over the focus view's own depth).
bool eyeLayoutJitterDrawn = true;

ID3D11Buffer* eye_layout_view(ID3D11Buffer* b, int e) {
    const auto s = shadows.find(b);
    if (s == shadows.end() || !shadow_view(s->second) || (e != 0 && e != 1) || !eyes[e].valid)
        return nullptr;
    EyeLayoutView& t = eyeLayoutViews[b];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (t.buffer && t.generation == s->second.generation && t.frame == now && t.eye == e)
        return t.buffer.Get();
    const unsigned bytes = static_cast<unsigned>(s->second.floats.size() * 4);
    if (!t.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
            return nullptr;
    }
    const simqvfr::ClipRemap& r = eyes[e].now;
    const double wv = focusW * r.a, hv = focusH * r.c;  // the eye at the focus view's density
    const double left = (0.5 - (1 + r.b) / (2 * r.a)) * wv, top = (0.5 - (1 - r.d) / (2 * r.c)) * hv;  // the focus view in it
    fv::Params p;  // no remap: the eye's own projection
    if (eyeLayoutJitterDrawn) {  // its matrices' jitter the eye's as drawn (the march reads the eye's depth: 2026-11-27)
        float dmin[2], dsize[2];
        drawn_eye(e, dmin, dsize);
        p.jitterSize[0] = dsize[0];
        p.jitterSize[1] = dsize[1];
    }
    p.rectMin[0] = static_cast<float>(focus_x0(e) - left);
    p.rectMin[1] = static_cast<float>(-top);
    p.size[0] = static_cast<float>(wv);
    p.size[1] = static_cast<float>(hv);
    p.buffer[0] = static_cast<float>(pair_buffer_width());
    p.buffer[1] = static_cast<float>(pair_buffer_height());
    eyeLayoutScratch.resize(s->second.floats.size());
    if (!fv::synthesize(s->second.floats.data(), eyeLayoutScratch.size(), p, eyeLayoutScratch.data()))
        return nullptr;
    // Its jitter stays the eye's (synthesize scaled it to the larger rectangle), and reads stay inside the focus view.
    std::memcpy(eyeLayoutScratch.data() + fv::kTemporalAAJitter * 4, s->second.floats.data() + fv::kTemporalAAJitter * 4, 16);
    const double bw = p.buffer[0], bh = p.buffer[1], x0 = focus_x0(e);
    fv::detail::set4(eyeLayoutScratch.data(), fv::kBufferBilinearUVMinMax, (x0 + 0.5) / bw, 0.5 / bh, (x0 + focusW - 0.5) / bw,
                     (focusH - 0.5) / bh);
    if (!ab_no_uploads())
        context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, eyeLayoutScratch.data(), 0, 0);
    t.generation = s->second.generation;
    t.frame = now;
    t.eye = e;
    ++totals.eyeLayoutViews;
    return t.buffer.Get();
}

std::unordered_map<unsigned, std::vector<FreeCb>> cbFree;

size_t cbFreeCount = 0, cbFreeBytes = 0;

constexpr size_t kFreeBound = 8192;

constexpr size_t kFreeByteBound = size_t(16) << 20;  // acc_rt_upload_topup: the free list by bytes

void pool_let_go(PooledCb& p) {
    const size_t bytes = p.data.size() * 4;
    if (!rt_upload_reuse() || !p.buffer ||
        (rt_upload_topup() ? cbFreeBytes + bytes > kFreeByteBound : cbFreeCount >= kFreeBound))
        return;
    cbFree[static_cast<unsigned>(bytes)].push_back({std::move(p.buffer), p.lastFrame});
    ++cbFreeCount;
    cbFreeBytes += bytes;
}

// [experiment] acc_rt_upload_topup: every 8 frames the pool's copies unused for 8 frames go to the free list (a copy
// bound since stays: its lastFrame is recent), so new contents find a buffer of their size to fill again. The pool's
// own bound and pool_reusable's rule (not used this frame or the last, held by the free list alone, in no open list) as
// before: a buffer is filled again only when nothing can read its old contents.
void pool_topup(uint64_t now) {
    if (!rt_upload_topup() || now % 8 != 0)
        return;
    for (auto it = cbPool.begin(); it != cbPool.end();) {
        if (it->second.lastFrame + 8 < now) {
            cbPoolBytes -= std::min(cbPoolBytes, it->second.data.size() * 4);
            pool_let_go(it->second);
            it = cbPool.erase(it);
            ++rtw.topupLetGo;
        } else {
            ++it;
        }
    }
    phase5_use(3);
}

std::unordered_set<ID3D11Buffer*> poolRefilled;  // buffers pool_reuse filled again ("acc rt exact:" names the path)

void trim_pool() {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (rt_age()) {
        if (rt_upload_reuse()) {  // (as evict_older, the buffers kept for reuse)
            for (auto it = cbPool.begin(); it != cbPool.end();) {
                if (it->second.lastFrame + 1 < now) {
                    pool_let_go(it->second);
                    it = cbPool.erase(it);
                    ++rtw.poolEvicted;
                } else {
                    ++it;
                }
            }
        } else {
            rtw.poolEvicted += rt::evict_older(cbPool, now, 1, [](const PooledCb& p) { return p.lastFrame; });
        }
        cbPoolBytes = 0;
        for (const auto& [h, p] : cbPool)
            cbPoolBytes += p.data.size() * 4;
        if (cbPool.size() <= pool_bound() * 3 / 4 && cbPoolBytes <= pool_byte_bound() / 4 * 3)
            return;
    }
    if (rt_upload_reuse())
        for (auto& [h, p] : cbPool)
            pool_let_go(p);
    cbPool.clear();
    cbPoolBytes = 0;
    ++rtw.poolCleared;
}

ReuseCheck reuseChecks[4];

ComPtr<ID3D11Buffer> pool_reuse(unsigned bytes) {
    const auto fl = cbFree.find(bytes);
    if (fl == cbFree.end())
        return nullptr;
    const uint64_t now = frame.load(std::memory_order_relaxed);
    std::vector<FreeCb>& list = fl->second;
    for (int tries = 0; tries < 4 && !list.empty(); ++tries) {
        FreeCb& c = list.back();
        c.buffer->AddRef();
        const ULONG refs = c.buffer->Release();
        const bool inList = batch_reads(c.buffer.Get());
        if (rt::pool_reusable(c.lastFrame, now, refs, inList)) {
            ComPtr<ID3D11Buffer> out = std::move(c.buffer);
            list.pop_back();
            --cbFreeCount;
            cbFreeBytes -= std::min<size_t>(cbFreeBytes, bytes);
            hooks::Bypass through;
            context1->UpdateSubresource(out.Get(), 0, nullptr, cbScratch.data(), 0, 0);
            if (rtExactOn) {
                if (poolRefilled.size() > 65536)
                    poolRefilled.clear();
                poolRefilled.insert(out.Get());
            }
            if (rt_check_now(3))
                for (ReuseCheck& k : reuseChecks)
                    if (!k.pending) {
                        const D3D11_BUFFER_DESC sd = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
                        if (SUCCEEDED(device->CreateBuffer(&sd, nullptr, k.staging.ReleaseAndGetAddressOf()))) {
                            context1->CopyResource(k.staging.Get(), out.Get());
                            k.want = cbScratch;
                            k.frame = now;
                            k.pending = true;
                        }
                        break;
                    }
            return out;
        }
        ++rtw.reuseRefused;
        if (refs != 1) {  // still held by a copy of ours (its holder keeps it): not ours to fill
            list.pop_back();
            --cbFreeCount;
            cbFreeBytes -= std::min<size_t>(cbFreeBytes, bytes);
            continue;
        }
        break;  // (in the open list, or too new: later)
    }
    return nullptr;
}

// acc_rt_check: the refilled buffers' contents read back without waiting (DO_NOT_WAIT), at the frame's end
void pool_reuse_checks() {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    for (ReuseCheck& k : reuseChecks) {
        if (!k.pending || k.frame + 2 > now)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = context1->Map(k.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && k.frame + 30 > now)
            continue;
        bool same = false;
        if (SUCCEEDED(hr)) {
            same = std::memcmp(m.pData, k.want.data(), k.want.size() * 4) == 0;
            context1->Unmap(k.staging.Get(), 0);
        }
        char what[120];
        std::snprintf(what, sizeof(what), "a refilled pool buffer (%zu bytes, frame %llu): %s", k.want.size() * 4,
                      static_cast<unsigned long long>(k.frame), SUCCEEDED(hr) ? "other contents read back" : "not read back");
        rtCheckUpload.note(same, what);
        k.pending = false;
        k.staging.Reset();
    }
}

ID3D11Buffer* pooled_cb(TwinCb& t, bool& rewritten, ID3D11Buffer* game) {
    const uint64_t t0 = rt::ticks();
    uint64_t uploadSpent = 0;
    ++rtw.poolCalls;
    const unsigned bytes = static_cast<unsigned>(cbScratch.size() * 4);
    const uint64_t h = hash_words(cbScratch.data(), bytes, bytes);
    auto found = cbPool.find(h);
    if (found == cbPool.end() && (cbPool.size() > pool_bound() || cbPoolBytes > pool_byte_bound())) {  // bounded
        trim_pool();
        found = cbPool.end();
    }
    PooledCb& p = found != cbPool.end() ? found->second : cbPool[h];
    p.lastFrame = frame.load(std::memory_order_relaxed);
    if (p.buffer && p.data.size() == cbScratch.size() && std::memcmp(p.data.data(), cbScratch.data(), bytes) == 0) {
        ++windowPoolHits;
        ++totals.poolHits;
    } else {
        const uint64_t u0 = rt::ticks();
        p.buffer.Reset();
        if (rt_upload_reuse()) {  // acc_rt_upload_reuse: a let-go buffer of this size filled again
            if (ComPtr<ID3D11Buffer> again = pool_reuse(bytes)) {
                p.buffer = std::move(again);
                cbPoolBytes = cbPoolBytes - p.data.size() * 4 + cbScratch.size() * 4;
                p.data = cbScratch;
                ++windowPoolUploads;
                ++rtw.reuses;
                phase_use(3);
                uploadSpent = rt::ticks() - u0;
                rtw.reuseTicks += uploadSpent;
                t.buffer = p.buffer;
                rewritten = true;
                rtw.poolTicks += rt::ticks() - t0 - uploadSpent;
                return t.buffer.Get();
            }
        }
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {cbScratch.data(), 0, 0};
        if (FAILED(device->CreateBuffer(&d, &init, &p.buffer))) {
            cbPoolBytes -= p.data.size() * 4;
            cbPool.erase(h);
            t.rewritten = false;
            rtw.poolTicks += rt::ticks() - t0;
            return game;
        }
        cbPoolBytes = cbPoolBytes - p.data.size() * 4 + cbScratch.size() * 4;
        p.data = cbScratch;
        ++windowPoolUploads;
        ++rtw.uploads;
        uploadSpent = rt::ticks() - u0;
        rtw.uploadTicks += uploadSpent;
    }
    t.buffer = p.buffer;
    rewritten = true;
    rtw.poolTicks += rt::ticks() - t0 - uploadSpent;  // (the upload counted apart)
    return t.buffer.Get();
}

// One step of the full scan at float `i` (the scan's state is only where its steps start): the floats it took (1, 2 or
// 4: a rule takes its whole pair or rectangle), what it set into `out` from them, whether they were a screen-to-UV rule.
// Each step reads src[i - 2 .. i + 3] and out[i .. i + 3] (still src's there: no step writes past what it takes), so a
// step whose window holds no changed float takes and sets the same again ([experiment] acc_rt_layout_ops).
struct ScanStep {
    const std::vector<float>& src;
    std::vector<float>& out;
    int eye, toClipAt, fromSvAt, rectAt;
    const ValueMap::Filter* filter;
    std::vector<uint32_t>& screens;
    ScanCounts& counts;
    uint64_t tested = 0;
    bool in_box(size_t i) const {
        return (rectAt >= 0 && i >= static_cast<size_t>(rectAt) && i < static_cast<size_t>(rectAt) + 4) ||
               (toClipAt >= 0 && i >= static_cast<size_t>(toClipAt) && i < static_cast<size_t>(toClipAt) + 16) ||
               (fromSvAt >= 0 && i >= static_cast<size_t>(fromSvAt) && i < static_cast<size_t>(fromSvAt) + 16);
    }
    size_t step(size_t i, int& changed, bool& screen);
};

size_t ScanStep::step(size_t i, int& changed, bool& screen) {
    using F = ValueMap::Filter;
    changed = 0;
    screen = false;
    if (in_box(i))  // the draw's own box matrices: taken to the focus view whole, below
        return 1;
    float& f = out[i];
    double m;
    uint32_t u;
    std::memcpy(&u, &f, 4);
    // The sets this float may match (ValueMap::Filter; all of them without the prefilter). `f` is src[i] here (a
    // test that rewrites a float steps past it), so the bits are src[i]'s; `number`: as as_number reads it (a pixel
    // count stored as an integer: its bits' value)
    const uint8_t may = filter ? filter->may(u) : 0xff;
    const uint8_t number = filter && u >= 16 && u <= 65536 ? filter->may(static_cast<float>(u)) : may;
    tested += may != 0 ? 1 : 0;
    // A screen position to UV rule (scale x, -scale y, offset x, offset y with offset = scale: the whole view
    // onto a rectangle from 0, 0) into a texture that is not one of the eye pair's, so has no twin: SSR's
    // previous-frame colour (0.3746, -0.5, 0.3746, 0.5 of the 6928x4168 history) and ACC's own shadow input
    // (0.0739, -0.0988, ...) in the 2026-11-15 11:14 census. The focus view reads the eye's texture where its
    // own screen positions fall in the eye: the rule after the clip remap backwards. Rules into the eye
    // pair's own targets hold values the map knows (W/2BW, H/2BH) and are mapped below instead.
    if ((eye == 0 || eye == 1) && f > 0 && f < 8 && i + 3 < out.size()) {
        const float sy = out[i + 1], ox = out[i + 2], oy = out[i + 3];
        double known;
        // The cut, a call that binds last frame's DLSS output (full size, each eye at its origin of a target the
        // pair's size): a screen-to-UV rule of the full eye over that size (W/2BW, H/2BH, offset = scale) is that
        // texture's and stays as ACC wrote it (the reflections fetched from 60% of their place, 2026-11-25
        // analysis). Values alone can't tell it from the left eye's rule into the pair's own targets (the same
        // numbers), nor HZB rules (their own form, mapped): the bound texture decides.
        if (cutPhase && cutReadsLastOutput && sy < 0 && std::fabs(ox - f) <= 1e-6f * f &&
            std::fabs(oy + sy) <= 1e-6f * -sy && eyeBuffer[0] > 0 &&
            std::fabs(f - eyes[0].eyeSize[0] / (2.0 * eyeBuffer[0])) <= 1e-5 * f &&
            std::fabs(-sy - eyes[0].eyeSize[1] / (2.0 * eyeBuffer[1])) <= 1e-5 * -sy) {
            ++counts.cutRulesKept;
            return 4;
        }
        if (sy < 0 && sy > -8 && std::fabs(ox - f) <= 1e-6f * f && std::fabs(oy + sy) <= 1e-6f * -sy &&
            !((may & F::kEntries) && map_value(valueMap.entries, f, known, 2e-6)) &&
            !map_value(valueMap.entries, sy, known, 2e-6)) {
            screen_rule(src.data(), i, eye, out.data());
            screens.push_back(static_cast<uint32_t>(i));
            changed += 4;
            ++counts.screenRules;
            screen = true;
            return 4;
        }
    }
    if (f > 1 && i + 1 < out.size() && (may & F::kPairs)) {
        bool paired = false;
        for (const ValueMap::Pair& p : valueMap.pairs)
            if (std::fabs(f - p.eye[0]) <= 2e-6 * p.eye[0] && std::fabs(out[i + 1] - p.eye[1]) <= 2e-6 * p.eye[1]) {
                f = static_cast<float>(p.focus[0]);
                out[i + 1] = static_cast<float>(p.focus[1]);
                changed += 2;
                paired = true;
                break;
            }
        if (paired)
            return 2;
    }
    // Outside the cut: an eye float2 with one value too round to map alone (H/BH 0.5 in ACC's room at 200%), both.
    if (!cutPhase && (i & 1) == 0 && i + 1 < src.size() && (number & F::kEyePairs) &&
        map_round_pair(src[i], src[i + 1], out[i], out[i + 1])) {
        changed += 2;
        ++counts.roundPairsMapped;
        return 2;
    }
    // The cut: a width/height pair that is the targets' alone (pair_class) is left as ACC wrote it, both values.
    if (cutPhase && (i & 1) == 0 && i + 1 < src.size() && (number & F::kCutPairs)) {  // (else pair_class is 0)
        const int cls = pair_class(src[i], src[i + 1]);
        if (cls == 1) {
            counts.cutBufferKept += 2;
            return 2;
        }
        double mx, my;
        if (cls == 2 && eye_pair_map(src[i], src[i + 1], mx, my)) {
            set_like(src[i], mx, out[i]);
            set_like(src[i + 1], my, out[i + 1]);
            changed += 2;
            ++counts.cutPairsMapped;
            return 2;
        }
    }
    // acc_cut_uv_rewrite: an eye's rectangle with its edges (cut_edge_rect; not prefiltered: tested at every even float)
    if (cutPhase && valueMap.cutUv && (i & 1) == 0 && cut_edge_rect(src.data(), i, src.size(), eye, out.data())) {
        changed += 4;
        ++counts.cutUvRects;
        return 4;
    }
    // The cut, the right eye: a UV transform of the eye in its target, (scale x, y) one of the targets' pairs then
    // (offset x, 0) with offset x the right eye's start X1/BW (0.5: never mapped alone). UE's HZB build of the right
    // eye read depth from the old right eye's place (x 2076 to the clamp), so the right eye's AO and reflections
    // went dark (2026-11-25 analysis: the right-eye shades).
    if (cutPhase && eye == 1 && (i & 3) == 2 && i + 1 < src.size() && src[i + 1] == 0 && eyeBuffer[0] > 0 &&
        std::fabs(src[i] - eyes[1].eyeRectMin[0] / eyeBuffer[0]) <= 1e-6 &&
        (pair_class(src[i - 2], src[i - 1]) == 1 ||
         (std::fabs(src[i - 2] - eyes[1].eyeSize[0] / eyeBuffer[0]) <= 1e-6 &&
          std::fabs(src[i - 1] - eyes[1].eyeSize[1] / eyeBuffer[1]) <= 1e-6))) {  // (or the eye's W/BW, H/BH)
        out[i] = static_cast<float>((focusW + gap_now()) / static_cast<double>(eyeBuffer[0]));
        ++changed;
        ++counts.cutPairsMapped;
        return 2;
    }
    // The cut: a value that is both one of the targets' own and the eye's is the targets' when its float2 partner
    // is (2/BW beside 2/BH: the AO pass's inverse half-target size, read 1.66x too far when mapped, 2026-11-25).
    if (cutPhase && f != 0 && std::isfinite(f) && (may & F::kBuffers) && (may & F::kEntries) && is_buffer_value(f) &&
        map_value(valueMap.entries, f, m, 2e-6)) {
        const size_t q = (i & 1) ? i - 1 : i + 1;
        if (q < src.size()) {
            double mq;
            const float g = src[q];
            const bool gb = g != 0 && is_buffer_value(g), ge = g != 0 && map_value(valueMap.entries, g, mq, 2e-6);
            if (gb && !ge) {
                ++counts.cutBufferKept;
                return 1;  // left as ACC wrote it
            }
        }
    }
    if (f != 0 && std::isfinite(f) && (may & F::kEntries) && map_value(valueMap.entries, f, m, 2e-6)) {
        f = static_cast<float>(m);
        ++changed;
    } else if (u >= 16 && u <= 65536 && map_value(valueMap.pixels, static_cast<double>(u), m, 1e-9)) {
        const uint32_t n = static_cast<uint32_t>(std::lround(m));  // a pixel count stored as an integer
        std::memcpy(&f, &n, 4);
        ++changed;
    }
    return 1;
}

// A step as the layout entry keeps it (one byte at the float it started at, 0 at the floats it took after it): bits 0-2
// the floats taken, bit 3 a screen-to-UV rule, bits 4-6 the floats it changed
inline uint8_t scan_step_byte(size_t len, bool screen, int changed) {
    return static_cast<uint8_t>(len | (screen ? 8u : 0u) | (static_cast<unsigned>(changed) << 4));
}

int scan_floats(const std::vector<float>& src, std::vector<float>& out, int eye, int toClipAt, int fromSvAt, int rectAt,
                std::vector<uint32_t>& screens, ScanCounts& counts, bool prefilter, uint8_t* steps) {
    if (prefilter && !valueMap.filter.built)
        build_scan_filter(valueMap);
    ScanStep s{src, out, eye, toClipAt, fromSvAt, rectAt, prefilter ? &valueMap.filter : nullptr, screens, counts};
    int changed = 0;
    for (size_t i = 0; i < out.size();) {
        int c;
        bool screen;
        const size_t len = s.step(i, c, screen);
        changed += c;
        if (steps) {
            steps[i] = scan_step_byte(len, screen, c);
            for (size_t k = 1; k < len; ++k)
                steps[i + k] = 0;
        }
        i += len;
    }
    counts.floats += out.size();
    counts.tested += s.tested;
    return changed;
}

// [experiment] acc_rt_layout_ops: `src` scanned again from layout entry `L` (made by scan_floats for the same size, eye,
// value map, cut state and box): the steps whose window (src[i - 2 .. i + 3]) holds a float changed since are run again,
// from the last step before the first such window until the scan is back on a step of the last scan with a window that
// holds none; every screen-to-UV rule made again (they follow the gaze). `out` gets the scan's output, `screens` its
// rules, `L` the new scan; returns the floats changed, as scan_floats would. -1 (L untouched): more than a quarter of the
// floats changed (another layout in the same buffer: the full scan is cheaper). `rerun`: the floats the steps run again
// took.
int scan_layout(LayoutScan& L, const std::vector<float>& src, std::vector<float>& out, int eye, int toClipAt, int fromSvAt,
                int rectAt, std::vector<uint32_t>& screens, ScanCounts& counts, bool prefilter, size_t& rerun,
                bool fast) {
    const size_t n = src.size();
    rerun = 0;
    if (L.src.size() != n || L.out.size() != n || L.steps.size() != n)
        return -1;
    L.dirty.clear();
    if (fast) {  // acc_rt_layout_fast: four words at a time, the same indices (rt::dirty_words)
        if (rt::dirty_words(reinterpret_cast<const uint32_t*>(src.data()), reinterpret_cast<const uint32_t*>(L.src.data()), n,
                            n / 4, L.dirty) < 0)
            return -1;
    } else {
        const uint32_t* a = reinterpret_cast<const uint32_t*>(src.data());
        const uint32_t* b = reinterpret_cast<const uint32_t*>(L.src.data());
        const size_t most = n / 4;
        for (size_t i = 0; i < n; ++i)
            if (a[i] != b[i]) {
                if (L.dirty.size() >= most)
                    return -1;
                L.dirty.push_back(static_cast<uint32_t>(i));
            }
    }
    if (!L.dirty.empty()) {
        if (prefilter && !valueMap.filter.built)
            build_scan_filter(valueMap);
        std::vector<uint32_t> ignored;  // (the screens are read from the steps below)
        ScanStep s{src, L.out, eye, toClipAt, fromSvAt, rectAt, prefilter ? &valueMap.filter : nullptr, ignored, counts};
        uint8_t* const st = L.steps.data();
        const std::vector<uint32_t>& d = L.dirty;
        size_t p = 0, k = 0;  // p: a step of both scans
        for (;;) {
            while (k < d.size() && d[k] + 2 < p)  // (changed floats no window from p on holds)
                ++k;
            if (k == d.size())
                break;
            if (d[k] > p + 3) {  // the next window with a changed float: the step that holds float d[k] - 3, or later
                size_t t = d[k] - 3;
                while (st[t] == 0)
                    --t;
                p = t;
            }
            // Run again until on a step of the last scan whose window holds no changed float
            bool more = true;
            while (more) {
                const size_t end = std::min(p + 4, n);
                float kept[4];
                for (size_t q = p; q < end; ++q) {  // the step reads src's at out[p .. p + 3]
                    kept[q - p] = L.out[q];
                    L.out[q] = src[q];
                }
                int c;
                bool screen;
                const size_t len = s.step(p, c, screen);
                for (size_t q = p + len; q < end; ++q)  // the floats after it: the last scan's until a step takes them
                    L.out[q] = kept[q - p];
                st[p] = scan_step_byte(len, screen, c);
                for (size_t q = 1; q < len; ++q)
                    st[p + q] = 0;
                rerun += len;
                p += len;
                if (p >= n)
                    break;
                while (k < d.size() && d[k] + 2 < p)
                    ++k;
                more = (k < d.size() && d[k] <= p + 3) || st[p] == 0;
            }
            if (p >= n)
                break;
        }
        counts.tested += s.tested;
        std::memcpy(L.src.data(), src.data(), n * 4);
        if (rerun) {
            L.screens.clear();
            int changed = 0;
            for (size_t i = 0; i < n; ++i)
                if (st[i]) {
                    changed += st[i] >> 4;
                    if (st[i] & 8)
                        L.screens.push_back(static_cast<uint32_t>(i));
                }
            L.changed = changed;
        }
    }
    for (const uint32_t i : L.screens)  // (through this frame's remap, as the full scan makes them)
        screen_rule(src.data(), i, eye, L.out.data());
    out.assign(L.out.begin(), L.out.end());
    screens = L.screens;
    return L.changed;
}

// The layout entry from a full scan (`steps` filled by it)
void layout_keep(LayoutScan& L, const std::vector<float>& src, const std::vector<float>& out,
                 const std::vector<uint32_t>& screens, int changed, int eye, int toClipAt, int fromSvAt, int rectAt) {
    L.src.assign(src.begin(), src.end());
    L.out.assign(out.begin(), out.end());
    L.screens = screens;
    L.changed = changed;
    L.stamp = valueMap.stamp;
    L.eye = eye;
    L.toClipAt = toClipAt;
    L.fromSvAt = fromSvAt;
    L.rectAt = rectAt;
    L.cutPhase = cutPhase;
    L.cutLast = cutPhase && cutReadsLastOutput;
    L.valid = true;
}

// The entry fits this scan: the same size, eye, value map, cut state and box
bool layout_fits(const LayoutScan& L, size_t n, int eye, int toClipAt, int fromSvAt, int rectAt) {
    return L.valid && L.src.size() == n && L.eye == eye && L.stamp == valueMap.stamp && L.toClipAt == toClipAt &&
           L.fromSvAt == fromSvAt && L.rectAt == rectAt && L.cutPhase == cutPhase &&
           L.cutLast == (cutPhase && cutReadsLastOutput);
}

ScanStage scan_stage(LayoutScan& layout, bool layoutOn, bool layoutFirst, bool fast, const std::vector<float>& src,
                     std::vector<float>& out, int eye, int toClipAt, int fromSvAt, int rectAt, std::vector<uint32_t>& screens,
                     ScanCounts& sc, bool prefilter) {
    int changed = -1;
    bool fromLayout = false;
    if (layoutOn && (layoutFirst || layout_fits(layout, src.size(), eye, toClipAt, fromSvAt, rectAt))) {
        const uint64_t l0 = rt::ticks();
        size_t rerun = 0;
        changed = scan_layout(layout, src, out, eye, toClipAt, fromSvAt, rectAt, screens, sc, prefilter,
                              rerun, fast);
        if (changed >= 0) {
            fromLayout = true;
            if (layoutFirst) {
                ++rtw.layoutFirstHits;
                phase5_use(4);
            }
            ++rtw.layoutHits;
            rtw.layoutTicks += rt::ticks() - l0;
            rtw.layoutRerun += rerun;
            rtw.layoutFloats += src.size();
        } else {
            ++rtw.layoutFails;
            {  // "acc rt layout verify failures:" why, by size (the share of floats changed since its last scan)
                const size_t n = src.size();
                int reason = 0;
                if (layout.src.size() == n && layout.out.size() == n && layout.steps.size() == n && n) {
                    size_t diff = 0;
                    const uint32_t* a = reinterpret_cast<const uint32_t*>(src.data());
                    const uint32_t* b2 = reinterpret_cast<const uint32_t*>(layout.src.data());
                    for (size_t i = 0; i < n; ++i)
                        diff += a[i] != b2[i] ? 1 : 0;
                    reason = diff * 10 > n * 9 ? 3 : diff * 2 > n ? 2 : 1;
                }
                const size_t bytes = n * 4;
                int cls = 0;
                for (size_t lim = 256; cls < 7 && bytes > lim; lim *= 4)
                    ++cls;
                ++rtw.layoutFailBy[reason][cls];
            }
            out.assign(src.begin(), src.end());  // (untouched; as the full scan starts)
            rtw.layoutTicks += rt::ticks() - l0;
        }
    }
    layout.lastHit = fromLayout;
    if (!fromLayout) {
        if (layoutOn)
            layout.steps.resize(src.size());
        changed = scan_floats(src, out, eye, toClipAt, fromSvAt, rectAt, screens, sc, prefilter,
                              layoutOn ? layout.steps.data() : nullptr);
        if (layoutOn)
            layout_keep(layout, src, out, screens, changed, eye, toClipAt, fromSvAt, rectAt);
        else
            layout.valid = false;
    }
    return {changed, fromLayout};
}

struct RtCbCall {  // a focus_cb call's whole time (rtw.cbTicks)
    const uint64_t t0 = rt::ticks();
    ~RtCbCall() {
        rtw.cbTicks += rt::ticks() - t0;
        ++rtw.cbCalls;
    }
};

std::unordered_map<ID3D11Buffer*, RewriteNote> rewriteNotes[2];  // [0] the focus views', [1] the cut's

void note_rewrite(ID3D11Buffer* b, int eye) {
    if (!focus_trace::cb_dump_now())
        return;
    RewriteNote& n = rewriteNotes[cutPhase ? 1 : 0][b];
    n.frame = fs.frame;
    n.eye = eye;
    n.data = cbScratch;
    const auto sh = shadows.find(b);
    n.generation = sh != shadows.end() ? sh->second.generation : ~0ull;
}

int cbPathNow = kCbPathNone;

// [experiment] acc_rt_same_frame_exact (round 5, item 1's review; not phase-switched): a buffer's copy made earlier in
// the frame for the same contents, eye and box is bound again only for the same value map too. Before, a value map made
// again within the frame (an eye's post geometry after its DLSS: mapEye) still got the copy made with the earlier one.
bool rtSameFrameExactOn = true;

uint64_t sameFrameStampMisses = 0;

ID3D11Buffer* focus_cb_fast(ID3D11Buffer* b, bool& rewritten, int eye, bool eyeLayout, bool eyeParameters) {
    const RtCbCall call;
    rewritten = false;
    cbPathNow = kCbPathNone;
    if (!b)
        return nullptr;
    const auto s = shadows.find(b);
    if (s == shadows.end() || s->second.floats.size() * 4 != buffer_bytes(b))
        return b;
    if (shadow_view(s->second)) {
        ID3D11Buffer* t = eyeLayout ? eye_layout_view(b, eye) : nullptr;
        if (!t)
            t = twin_view(b);
        return t ? t : b;
    }
    if (eyeParameters)  // the pass works in the eye's screen: its own parameters as the game wrote them
        return b;
    TwinCb& t = twinCbs[b];
    const bool boxEye = eye == 0 || eye == 1;
    const int toClipAt = boxEye && drawBox.toClip == b ? drawBox.toClipAt : -1;
    const int fromSvAt = boxEye && drawBox.fromSv == b ? drawBox.fromSvAt : -1;
    const int rectAt = boxEye && drawBox.rect == b && drawBox.rectAt >= 0 &&
                               static_cast<size_t>(drawBox.rectAt) + 6 <= s->second.floats.size()
                           ? drawBox.rectAt
                           : -1;
    const bool inBox = toClipAt >= 0 || fromSvAt >= 0 || rectAt >= 0;
    const uint64_t now = frame.load(std::memory_order_relaxed);
    const bool sameStamp = !rtSameFrameExactOn || t.stamp == valueMap.stamp;
    if (t.generation == s->second.generation && t.frame == now && t.eye == eye && t.toClipAt == toClipAt &&
        t.fromSvAt == fromSvAt && t.rectAt == rectAt && !sameStamp)
        ++sameFrameStampMisses;
    if (t.generation == s->second.generation && t.frame == now && t.eye == eye && t.toClipAt == toClipAt &&
        t.fromSvAt == fromSvAt && t.rectAt == rectAt && sameStamp) {
        cbPathNow = kCbPathSame;
        rewritten = t.rewritten;
        if (eye == 0 || eye == 1)
            if (const auto g = cbGrids[eye].find(b); g != cbGrids[eye].end() && g->second.found)
                drawGrid = g->second;
        ++rtw.sameFrame;
        return t.rewritten ? t.buffer.Get() : b;
    }
    t.generation = s->second.generation;
    t.frame = now;
    t.stamp = valueMap.stamp;
    t.eye = eye;
    t.toClipAt = toClipAt;
    t.fromSvAt = fromSvAt;
    t.rectAt = rectAt;
    // [experiment] acc_rt_cb_memo: these contents (the shadow's generation: unique over the session), for this eye, box,
    // value map (its stamp) and cut state, made from the ops cache's entry that is still there (its key and number:
    // the very entry the replay below would use): the replay would make that same copy again, so it is bound as it is.
    // Only copies that are a function of the contents and that entry alone are kept: none with box matrices (they follow the box), none with a screen-to-UV rule outside the cut
    // (it follows the gaze's remap; in the cut it is the identity's). The grid it came with goes where the replay puts it.
    const int memoAt = eye == 0 ? 0 : eye == 1 ? 1 : 2;
    TwinCb::Memo& memo = t.memo[memoAt];
    const bool cutLast = cutPhase && cutReadsLastOutput;
    const uint64_t m0 = rt::ticks();
    const auto memoEntry =
        rt_memo() && memo.valid && memo.generation == s->second.generation && memo.stamp == valueMap.stamp &&
                memo.toClipAt == toClipAt && memo.fromSvAt == fromSvAt && memo.rectAt == rectAt &&
                memo.cutPhase == cutPhase && memo.cutLast == cutLast
            ? rewriteCache.find(memo.key)
            : rewriteCache.end();
    // (its entry gone, or made again since: the replay or the scan below, as without the memo)
    if (memoEntry != rewriteCache.end() && memoEntry->second.id == memo.opsId) {
        memoEntry->second.lastFrame = now;  // (used: kept by the age bound, as a replay keeps it)
        if (memo.grid.found)
            drawGrid = memo.grid;
        if (eye == 0 || eye == 1)
            cbGrids[eye][b] = memo.grid;
        t.rewritten = memo.rewritten;
        if (memo.rewritten)
            t.buffer = memo.out;
        rewritten = memo.rewritten;
        cbPathNow = kCbPathMemo;
        ++rtw.memoHits;
        rtw.memoTicks += rt::ticks() - m0;
        return memo.rewritten ? memo.out.Get() : b;
    }
    const unsigned memoBytes = static_cast<unsigned>(s->second.floats.size() * 4);
    rt::PlainStreak& plain = t.plain[memoAt];
    const bool skipWould = plain.would_skip(memoBytes, now);
    const uint64_t scanT0 = rt::ticks();
    // The copy made below kept for the memo (after the pool gave it)
    // (`wanted`: the scan or replay rewrote something; the copy is then the pool's, unless it couldn't be made: kept for
    // nothing, the next call tries again as before)
    const auto keep = [&](ID3D11Buffer* out, bool memoable, bool wanted, const LightGrid& grid, uint64_t key,
                          uint64_t opsId) {
        plain.scanned(memoBytes, now, wanted, skipWould);
        ++rtw.plainScans;
        if (skipWould) {
            ++rtw.skipScans;
            rtw.skipTicks += rt::ticks() - scanT0;
            rtw.skipWrong += wanted ? 1 : 0;
        }
        memo.valid = memoable && (!wanted || (t.rewritten && out != b));
        if (!memo.valid) {
            memo.out.Reset();
            return out;
        }
        memo.out = t.rewritten ? t.buffer : nullptr;
        memo.generation = s->second.generation;
        memo.stamp = valueMap.stamp;
        memo.key = key;
        memo.opsId = opsId;
        memo.toClipAt = toClipAt;
        memo.fromSvAt = fromSvAt;
        memo.rectAt = rectAt;
        memo.cutPhase = cutPhase;
        memo.cutLast = cutLast;
        memo.rewritten = t.rewritten;
        memo.grid = grid;
        return out;
    };
    rt::Laps laps;
    // (acc_rt_trims: the lean counter, by the window's measured scale, when it has one; the time is the log's only)
    const bool rewriteLean = rtTrimsOn && rtScale.msPerTick > 0;
    const uint64_t rewriteK0 = rewriteLean ? rt::ticks() : 0;
    const double rewriteT0 = rewriteLean ? 0.0 : qpc_ms();
    const auto rewrite_ms = [&] { return rewriteLean ? rtScale.ms(rt::ticks() - rewriteK0) : qpc_ms() - rewriteT0; };
    const std::vector<float>& src = s->second.floats;
    // [experiment] acc_rt_layout_ops: the last scan of this buffer for this eye, size, value map, cut state and box, run
    // again only near the floats changed since (scan_layout: the full scan's output); its copy isn't memoed (no ops
    // cache entry stands for it)
    LayoutScan& layout = t.layout[memoAt];
    const bool layoutOn = rt_layout() && src.size() <= 16384;
    // [experiment] acc_rt_layout_fast: the layout entry answered this buffer's last scan for this eye (its contents change
    // each time: the ops cache misses) and still fits: it goes first, without the key's hash and the scratch copy (the
    // same output: a layout scan is the full scan's, bit for bit; the ops entry it would have found is the same too)
    const bool layoutFirst =
        layoutOn && rt_layout_fast() && layout.lastHit && layout_fits(layout, src.size(), eye, toClipAt, fromSvAt, rectAt);
    const auto key_of = [&] {
        return hash_words(src.data(), src.size() * 4,
                          (static_cast<uint64_t>(eye + 2) << 48) ^ valueMap.stamp ^
                              (cutPhase && cutReadsLastOutput ? 0x5bd1e995ull << 20 : 0) ^
                              (static_cast<uint64_t>(toClipAt + 1) * 0x9E3779B97F4A7C15ull) ^
                              (static_cast<uint64_t>(fromSvAt + 1) * 0xC2B2AE3D27D4EB4Full) ^
                              (static_cast<uint64_t>(rectAt + 1) * 0x165667B19E3779F9ull));
    };
    uint64_t key = layoutFirst ? 0 : key_of();
    const auto in_box = [&](size_t i) {
        return (rectAt >= 0 && i >= static_cast<size_t>(rectAt) && i < static_cast<size_t>(rectAt) + 4) ||
               (toClipAt >= 0 && i >= static_cast<size_t>(toClipAt) && i < static_cast<size_t>(toClipAt) + 16) ||
               (fromSvAt >= 0 && i >= static_cast<size_t>(fromSvAt) && i < static_cast<size_t>(fromSvAt) + 16);
    };
    if (!layoutFirst) {
        laps.lap(rtw.hashTicks);
        rtw.hashBytes += src.size() * 4;
        cbScratch.assign(src.begin(), src.end());
    }
    if (const auto hit = layoutFirst ? rewriteCache.end() : rewriteCache.find(key); hit != rewriteCache.end()) {
        cbPathNow = kCbPathOps;
        layout.lastHit = false;
        ++windowRewriteHits;
        ++totals.rewriteHits;
        hit->second.lastFrame = now;
        if (hit->second.grid.found)
            drawGrid = hit->second.grid;
        if (eye == 0 || eye == 1)
            cbGrids[eye][b] = hit->second.grid;
        for (const auto& [i, bits] : hit->second.sets)
            std::memcpy(&cbScratch[i], &bits, 4);
        for (const uint32_t i : hit->second.screens) {
            screen_rule(src.data(), i, eye, cbScratch.data());
            ++totals.screenRules;
        }
        if (inBox) {  // made again each time, like the screen rules: they follow the box and the jitter
            apply_box_matrices(src.data(), cbScratch.data(), eye, toClipAt, fromSvAt);
            if (rectAt >= 0)
                set_rect_rule(src.data(), cbScratch.data(), rectAt);
        }
        windowRewriteMs += rewrite_ms();
        t.rewritten = inBox || !hit->second.sets.empty() || !hit->second.screens.empty();
        laps.lap(rtw.hitTicks);
        const bool memoable = !inBox && (cutPhase || hit->second.screens.empty());
        const bool wanted = t.rewritten;
        note_rewrite(b, eye);
        if (!t.rewritten)
            return keep(b, memoable, wanted, hit->second.grid, key, hit->second.id);
        ID3D11Buffer* out = pooled_cb(t, rewritten, b);
        return keep(out, memoable, wanted, hit->second.grid, key, hit->second.id);
    }
    RewriteOps ops;
    ScanCounts sc;
    const ScanStage stage = scan_stage(layout, layoutOn, layoutFirst, rt_layout_fast(), src, cbScratch, eye, toClipAt,
                                       fromSvAt, rectAt, ops.screens, sc, rt_prefilter());
    int changed = stage.changed;
    const bool fromLayout = stage.fromLayout;
    cbPathNow = fromLayout ? kCbPathLayout : kCbPathFull;
    if (!fromLayout) {
        if (layoutFirst) {  // (the entry didn't hold: the key for the ops cache's entry made below)
            key = key_of();
            ++rtw.layoutFirstFails;
        }
        ++windowRewriteMisses;
        ++totals.rewriteMisses;
    }
    totals.screenRules += sc.screenRules;
    totals.cutRulesKept += sc.cutRulesKept;
    totals.cutBufferKept += sc.cutBufferKept;
    totals.cutPairsMapped += sc.cutPairsMapped;
    totals.roundPairsMapped += sc.roundPairsMapped;
    totals.cutUvRects += sc.cutUvRects;
    rtw.scanFloats += sc.floats;
    rtw.scanTested += sc.tested;
    // UE's light grid in it: the focus view's cells (after the value map, which leaves these integers alone).
    if (eye == 0 || eye == 1)
        cbGrids[eye][b] = LightGrid{};
    const bool gridPatched = patch_light_grid(src, cbScratch, eye, ops.grid);
    if (gridPatched) {
        drawGrid = ops.grid;
        if (eye == 0 || eye == 1)
            cbGrids[eye][b] = ops.grid;
        ++changed;
        static unsigned foundLogged = 0;
        if (foundLogged++ < 2)
            simqvfr::logf("acc api focus: eye %d: a light grid %ux%ux%u (cells of %u px) in a parameter buffer; the focus "
                          "view's %ux%u (cells of %u px)", eye, ops.grid.eye[0], ops.grid.eye[1], ops.grid.eye[2],
                          1u << ops.grid.shift, ops.grid.focus[0], ops.grid.focus[1], 1u << ops.grid.focusShift);
    }
    // UE's FVolumetricFogGlobalData in it (GridSizeInt, GridSize, GridZParams, SVPosToVolumeUV ...): its SVPosToVolumeUV
    // the focus view's (1 / its size: the twin volume over the focus view), set here rather than by the value map, whose
    // 1 / (froxels x 8) can equal 1 / the eye buffer's height (2026-11-26 dump 3812: 1/2920 both, the focus views got
    // 1/912, their buffer's, not 1/899).
    if (!cutPhase && fogGrid[0] && fogGrid[1] && focusW && focusH)
        for (size_t i = 0; i + 16 <= src.size(); i += 4) {
            uint32_t gi[3];
            std::memcpy(gi, &src[i], sizeof(gi));
            if (gi[0] != fogGrid[0] || gi[1] != fogGrid[1] || src[i + 4] != static_cast<float>(fogGrid[0]) ||
                src[i + 5] != static_cast<float>(fogGrid[1]))
                continue;
            const double ux = 1.0 / (8.0 * fogGrid[0]), uy = 1.0 / (8.0 * fogGrid[1]);
            if (std::fabs(src[i + 12] - ux) > 1e-6 * ux || std::fabs(src[i + 13] - uy) > 1e-6 * uy)
                continue;
            cbScratch[i + 12] = 1.0f / static_cast<float>(focusW);
            cbScratch[i + 13] = 1.0f / static_cast<float>(focusH);
            ++changed;
        }
    if (fromLayout) {  // (no ops cache entry: the next contents differ again)
        if (inBox) {
            apply_box_matrices(src.data(), cbScratch.data(), eye, toClipAt, fromSvAt);
            if (rectAt >= 0)
                set_rect_rule(src.data(), cbScratch.data(), rectAt);
            changed += 16;
        }
        windowRewriteMs += rewrite_ms();
        t.rewritten = changed > 0;
        laps.lap(rtw.layoutLapTicks);
        const LightGrid grid = gridPatched ? ops.grid : LightGrid{};
        note_rewrite(b, eye);
        if (!t.rewritten)
            return keep(b, false, false, grid, 0, 0);
        ID3D11Buffer* out = pooled_cb(t, rewritten, b);
        return keep(out, false, true, grid, 0, 0);
    }
    // What it set, for the next buffer with this content (the screen rules' spans aside: they follow the box).
    {
        size_t span = 0;
        std::sort(ops.screens.begin(), ops.screens.end());
        for (size_t i = 0; i < cbScratch.size(); ++i) {
            while (span < ops.screens.size() && ops.screens[span] + 3 < i)
                ++span;
            if ((span < ops.screens.size() && i >= ops.screens[span] && i <= ops.screens[span] + 3) || in_box(i))
                continue;
            uint32_t a, b2;
            std::memcpy(&a, &cbScratch[i], 4);
            std::memcpy(&b2, &src[i], 4);
            if (a != b2)
                ops.sets.push_back({static_cast<uint32_t>(i), a});
        }
    }
    if (rewriteCache.size() > ops_bound()) {
        // acc_rt_cache_age: what wasn't used this frame or the last goes (all of it when that isn't enough); the ops of
        // a content are the same whenever worked out again (the key holds every input), so only time changes
        // (acc_rt_cache_size: 32768, else 8192)
        if (rt_age())
            rtw.opsEvicted += rt::evict_older(rewriteCache, now, 1, [](const RewriteOps& o) { return o.lastFrame; });
        if (!rt_age() || rewriteCache.size() > ops_bound() * 3 / 4) {
            rewriteCache.clear();
            ++rtw.opsCleared;
        }
    }
    const bool memoable = !inBox && (cutPhase || ops.screens.empty());
    const LightGrid memoGrid = gridPatched ? ops.grid : LightGrid{};
    ops.lastFrame = now;
    const uint64_t opsId = ops.id = ++rewriteIds;
    rewriteCache.emplace(key, std::move(ops));
    if (inBox) {
        apply_box_matrices(src.data(), cbScratch.data(), eye, toClipAt, fromSvAt);
        if (rectAt >= 0)
            set_rect_rule(src.data(), cbScratch.data(), rectAt);
        changed += 16;
    }
    windowRewriteMs += rewrite_ms();
    t.rewritten = changed > 0;
    rtw.missBytes += src.size() * 4;
    laps.lap(rtw.missTicks);
    const bool wanted = t.rewritten;
    note_rewrite(b, eye);
    if (!t.rewritten)
        return keep(b, memoable, wanted, memoGrid, key, opsId);
    ID3D11Buffer* out = pooled_cb(t, rewritten, b);
    return keep(out, memoable, wanted, memoGrid, key, opsId);
}

}  // namespace api_focus_impl

}  // namespace acc
