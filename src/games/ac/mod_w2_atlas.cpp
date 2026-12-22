// Assetto Corsa's mod: W2's eyes (mod_w2.cpp has the frame): their order, their source, and at xrEndFrame the record
// and the atlas of the four views. Built with the SDK alone.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "mod.hpp"
#include "mod_multi_view.hpp"
#include "mod_w2_internal.h"

namespace acmod {

using namespace w2_impl;

namespace {

constexpr size_t kW2Sources = 8;  // the submitted images whose source W2 keeps (a swapchain of 3 or 4 per eye)

constexpr int32_t kW3Margin = 16;  // eye pixels round the focus rectangle the focus measure's grid takes in (the seam)

// The eye images' family: their typeless format and the UNORM view W2 reads and writes them with (raw stored values:
// the transfer maps into whatever encoding the game's final has). Unknown: DXGI_FORMAT_UNKNOWN.
void eye_family(DXGI_FORMAT f, DXGI_FORMAT& typeless, DXGI_FORMAT& unorm) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            typeless = DXGI_FORMAT_R8G8B8A8_TYPELESS;
            unorm = DXGI_FORMAT_R8G8B8A8_UNORM;
            return;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            typeless = DXGI_FORMAT_B8G8R8A8_TYPELESS;
            unorm = DXGI_FORMAT_B8G8R8A8_UNORM;
            return;
        default: typeless = unorm = DXGI_FORMAT_UNKNOWN;
    }
}

}  // namespace

// ---- The eye order: OpenComposite's copies of the eyes' finals into its swapchain images ----

void W0::w2_note_final(void* resource) {
    const int e = tracker_.eye();
    if (w2Settings_.on && e >= 0 && e <= 1 && resource)
        w2FinalOf_[e] = resource;
}

void W0::w2_note_copy(ID3D11DeviceContext* context, const SqvfrCopyCall& call) {
    void *src = call.src, *dst = call.dst;
    if (!w2Settings_.on || !src || !dst || src == dst)
        return;
    int e = -1;
    if (src == w2FinalOf_[0])
        e = 0;
    else if (src == w2FinalOf_[1])
        e = 1;
    else
        for (const W2Known& k : w2Known_)
            if (k.texture == src && k.frame + 2 >= current_)
                e = k.eye;
    if (e < 0)
        return;
    if (src == w2FinalOf_[e]) {
        // The game's own eye image and where it went: the atlas reads it there at xrEndFrame (w2_eye_read).
        W2Source* s = nullptr;
        for (W2Source& x : w2Sources_)
            if (x.dst == dst) s = &x;
        if (!s) {
            if (w2Sources_.size() >= kW2Sources) {
                drop(w2Sources_.front().src);
                w2Sources_.erase(w2Sources_.begin());
            }
            w2Sources_.push_back(W2Source());
            s = &w2Sources_.back();
            s->dst = dst;
        }
        ID3D11Texture2D* t = nullptr;
        if (FAILED(static_cast<ID3D11Resource*>(src)->QueryInterface(__uuidof(ID3D11Texture2D),
                                                                     reinterpret_cast<void**>(&t))))
            t = nullptr;
        drop(s->src);
        s->src = t;  // (the reference QueryInterface took)
        D3D11_TEXTURE2D_DESC td = {};
        if (t) t->GetDesc(&td);
        s->eye = e;
        s->entry = call.entry;
        s->srcW = td.Width;
        s->srcH = td.Height;
        s->srcFormat = static_cast<uint32_t>(td.Format);
        s->srcSamples = td.SampleDesc.Count;
        const auto* box = call.entry == SQVFR_D3D11_COPY_RESOURCE ? nullptr : static_cast<const D3D11_BOX*>(call.box);
        s->copy = W2EyeCopy();
        s->copy.whole = box == nullptr;
        if (box) {
            s->copy.box[0] = box->left;
            s->copy.box[1] = box->top;
            s->copy.box[2] = box->right;
            s->copy.box[3] = box->bottom;
        }
        if (call.entry != SQVFR_D3D11_COPY_RESOURCE) {
            s->copy.dstX = call.dstX;
            s->copy.dstY = call.dstY;
            s->copy.srcSub = call.srcSub;
            s->copy.dstSub = call.dstSub;
        }
        s->epoch = w2Epoch_;
        s->frame = current_;
        s->rewritten = false;
        s->held = w2HeldMode_ && w2Settings_.eyeSource != 1 && w2_hold(context, *s, box);
    }
    for (W2Known& k : w2Known_)
        if (k.texture == dst) {
            k.eye = e;
            k.frame = current_;
            return;
        }
    if (w2Known_.size() >= 16)
        w2Known_.erase(w2Known_.begin());
    w2Known_.push_back({dst, e, current_});
}

int W0::w2_eye_of(void* image) const {
    for (const W2Known& k : w2Known_)
        if (k.texture == image && k.frame + 4 >= current_)
            return k.eye;
    return -1;
}

// ---- The eyes' source: the game's own eye images (mod_w2_logic.h w2_eye_source) ----

// A game eye image copied since the last xrEndFrame and not yet written again.
bool W0::w2_sources_open() const {
    for (const W2Source& s : w2Sources_)
        if (s.src && s.epoch == w2Epoch_ && !s.rewritten) return true;
    return false;
}

void W0::w2_sources_clear() {
    for (W2Source& s : w2Sources_) drop(s.src);
    w2Sources_.clear();
    for (ID3D11Texture2D*& t : w2Held_) drop(t);
}

// The game wrote `resource` (drawn, cleared, copied or resolved into): a copy of it into a submitted image no longer
// matches it.
void W0::w2_note_written(void* resource) {
    if (!resource) return;
    for (W2Source& s : w2Sources_)
        if (s.src == resource && s.epoch == w2Epoch_) s.rewritten = true;
}

void W0::w2_note_targets(uint32_t count, void* const* rtvs) {
    if (!rtvs || !w2_sources_open()) return;
    for (uint32_t i = 0; i < count && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (!rtvs[i]) continue;
        ID3D11Resource* r = nullptr;
        static_cast<ID3D11View*>(rtvs[i])->GetResource(&r);
        w2_note_written(r);
        drop(r);
    }
}

// The final copied into a texture of the mod's at OpenComposite's copy, at the same place (inside an observer: our copy
// goes straight to D3D11, the final as OpenComposite copies it).
bool W0::w2_hold(ID3D11DeviceContext* context, W2Source& s, const D3D11_BOX* box) {
    if (!device_ || !context || !s.src || s.eye < 0 || s.eye > 1 || s.copy.srcSub || s.srcSamples != 1) return false;
    ID3D11Texture2D*& held = w2Held_[s.eye];
    D3D11_TEXTURE2D_DESC hd = {};
    if (held) held->GetDesc(&hd);
    if (!held || hd.Width != s.srcW || hd.Height != s.srcH || static_cast<uint32_t>(hd.Format) != s.srcFormat) {
        drop(held);
        const D3D11_TEXTURE2D_DESC td = {
            s.srcW, s.srcH, 1, 1, static_cast<DXGI_FORMAT>(s.srcFormat), {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &held))) {
            held = nullptr;
            return false;
        }
    }
    context->CopySubresourceRegion(held, 0, box ? box->left : 0, box ? box->top : 0, 0, s.src, 0, box);
    return true;
}

// Where the atlas reads view `v`'s eye this frame, and the one line a session for each kind of read.
W2EyeSource W0::w2_eye_read(int v, void* image, const int32_t (&rect)[4], uint64_t epoch, DXGI_FORMAT typeless,
                            ID3D11Resource*& resource, UINT& sub, D3D11_BOX& box) {
    W2EyeSourceFacts f;
    f.setting = w2Settings_.eyeSource;
    f.heldMode = w2HeldMode_;
    const W2Source* s = nullptr;
    for (const W2Source& x : w2Sources_)
        if (x.dst == image && x.src && x.epoch == epoch && x.frame + 2 >= current_) s = &x;
    uint32_t b[4] = {};
    if (s) {
        f.copySeen = true;
        f.mapped = w2_eye_copy_box(s->copy, s->srcW, s->srcH, rect, b);
        DXGI_FORMAT t = DXGI_FORMAT_UNKNOWN, u = DXGI_FORMAT_UNKNOWN;
        eye_family(static_cast<DXGI_FORMAT>(s->srcFormat), t, u);
        f.formatOk = s->srcSamples == 1 && t != DXGI_FORMAT_UNKNOWN && t == typeless;
        f.rewritten = s->rewritten;
        f.heldReady = s->held && w2Held_[s->eye];
    }
    const W2EyeSourceChoice c = w2_eye_source(f);
    if (s && f.rewritten && f.setting == 0 && !w2HeldMode_) {
        w2HeldMode_ = true;
        log(
            printf_string("W2 (session %u, frame %llu): the game's eye %d image was written after OpenComposite copied "
                          "it, before xrEndFrame: from the next frame the atlas reads a copy of it held at "
                          "OpenComposite's copy (this frame the swapchain image)",
                          sessions_, static_cast<unsigned long long>(current_), s->eye));
    }
    resource = static_cast<ID3D11Resource*>(image);
    sub = 0;
    box = {static_cast<UINT>(rect[0]),           static_cast<UINT>(rect[1]),           0,
           static_cast<UINT>(rect[0] + rect[2]), static_cast<UINT>(rect[1] + rect[3]), 1};
    if (c.source != W2EyeSource::Swapchain) {
        resource = c.source == W2EyeSource::Held ? w2Held_[s->eye] : s->src;
        box = {b[0], b[1], 0, b[2], b[3], 1};
    }
    ++w2c_.eyeReads[static_cast<int>(c.source)];
    ++w2Since_.eyeReads[static_cast<int>(c.source)];
    const uint32_t bit = 1u << static_cast<int>(c.source);
    if (!(w2EyeSourceSaid_ & bit)) {
        w2EyeSourceSaid_ |= bit;
        if (c.source == W2EyeSource::Swapchain)
            log(printf_string("W2: the atlas copied from the swapchain images (%s%s); session %u, frame %llu, view %d",
                              f.setting == 1 ? "" : "the game's eye images not known: ", c.why, sessions_,
                              static_cast<unsigned long long>(current_), v));
        else
            log(printf_string(
                "W2: the atlas copied from the game's own eye images (not the released swapchain images): %s (%s; "
                "OpenComposite's copy: %s of the game's %ux%u format %u%s into %u,%u; read %u,%u %ux%u); session %u, "
                "frame %llu, view %d = the game's eye %d",
                w2_eye_source_name(c.source), c.why,
                s->entry == SQVFR_D3D11_COPY_RESOURCE             ? "CopyResource"
                : s->entry == SQVFR_D3D11_COPY_SUBRESOURCE_REGION ? "CopySubresourceRegion"
                                                                  : "CopySubresourceRegion1",
                s->srcW, s->srcH, s->srcFormat,
                s->copy.whole ? " (whole)"
                              : printf_string(" (box %u,%u-%u,%u)", s->copy.box[0], s->copy.box[1], s->copy.box[2],
                                              s->copy.box[3])
                                    .c_str(),
                s->copy.dstX, s->copy.dstY, b[0], b[1], b[2] - b[0], b[3] - b[1], sessions_,
                static_cast<unsigned long long>(current_), v, s->eye));
    }
    return c.source;
}

// ---- xrEndFrame: the record and the atlas ----

bool W0::w2_on_render_thread() {
    if (GetCurrentThreadId() == renderThread_.load())
        return true;
    if (!w2ThreadSaid_) {
        w2ThreadSaid_ = true;
        log(printf_string("W2 (session %u): xrEndFrame comes on thread %lu, not the one the game draws on (%lu): nothing "
                          "composed (W2 works on the game's context only on its own thread)",
                          sessions_, GetCurrentThreadId(), static_cast<unsigned long>(renderThread_.load())));
    }
    return false;
}

void W0::w2_refuse(const char* why) {
    ++w2c_.notComposed;
    ++w2Since_.notComposed;
    if (std::find(w2Refused_.begin(), w2Refused_.end(), std::string(why)) == w2Refused_.end() && w2Refused_.size() < 16) {
        w2Refused_.push_back(why);
        log(printf_string("W2 (session %u, frame %llu): not composed: %s (said once; the headset shows the eyes as "
                          "drawn this frame)",
                          sessions_, static_cast<unsigned long long>(current_), why));
    }
}

bool W0::w2_take_frame(SqvfrViews4Frame& f, bool take) {
    if (!w2Settings_.on || !device_ || gaveUp_.load())
        return false;
    if (!take) {
        if (!w2HaveRecord_)
            return false;
        const uint32_t size = f.size;
        f = w2Record_;
        f.size = size;
        return true;
    }
    w2Pending_ = w2Reuse_ = false;
    if (!w2_on_render_thread())
        return false;
    const W2Snap &s0 = w2Snap_[0], &s1 = w2Snap_[1];
    const bool fresh = s0.done && s1.done && s0.frame == s1.frame && s0.frame + 1 >= current_ &&
                       s0.frame != w2ComposedFrame_;
    if (!fresh) {
        // An A/B frame (no second view): the focus picture of the frame before, with its record.
        if (w1OffFrame_ && w2HaveRecord_ && w2Atlas_ && w2ComposedFrame_ != UINT64_MAX) {
            w2Reuse_ = true;
            const uint32_t size = f.size;
            f = w2Record_;
            f.size = size;
            return true;
        }
        return false;
    }
    SqvfrViews4Frame r = sqvfr::sized<SqvfrViews4Frame>();
    for (int e = 0; e < 2; ++e) {
        const W2Eye& g = w2Snap_[e].g;
        const int v = g.view;
        if (v < 0 || v > 1 || w2Snap_[1 - e].g.view == v)
            return false;
        std::memcpy(r.outerTan[v], g.eyeTan, sizeof(r.outerTan[v]));
        std::memcpy(r.focusTan[v], g.focusTan, sizeof(r.focusTan[v]));
        r.turn[v][3] = 1;
    }
    if (w3Settings_.on) {
        // The record against the box each eye drew with (its remap's edges, this frame's).
        bool same = true;
        for (int e = 0; e < 2; ++e) {
            const int v = w2Snap_[e].g.view;
            same = same && w3DrawnValid_[e] && w3DrawnFrame_[e] == w2Snap_[e].frame;
            for (int i = 0; i < 4 && same; ++i)
                same = std::fabs(w3Drawn_[e][i] - r.focusTan[v][i]) <= 1e-6f;
        }
        ++w3c_.recordChecks;
        if (!same && ++w3c_.recordMismatch <= 4)
            log(printf_string("W3 (session %u, frame %llu): the record's focus box is NOT the box an eye drew with (a "
                              "mismatch: the compositor would place the focus picture off what was drawn)",
                              sessions_, static_cast<unsigned long long>(current_)));
    }
    w2Record_ = r;
    w2HaveRecord_ = true;
    w2Pending_ = true;
    const uint32_t size = f.size;
    f = r;
    f.size = size;
    return true;
}

void* W0::w2_atlas(void* const (&eyes)[2], const int32_t (&rects)[2][4], float (&uv)[4][4]) {
    uiAtlasAt_ = UINT64_MAX;  // (0.9.9: the UI mask's layout: set below for a fresh frame)
    const uint64_t epoch = w2Epoch_++;                  // (the eyes' copies since the last xrEndFrame are this frame's)
    if (!w2Settings_.on || !device_ || gaveUp_.load())  // (0.9.0: given up: the eyes as drawn)
        return nullptr;
    const bool reuse = w2Reuse_;
    if (!w2Pending_ && !reuse) {
        if (sceneWide_.widened && w2Capable_ && w2Fits_)
            w2_refuse("no record this frame (an eye's scene part not seen whole, or xrEndFrame for a frame already "
                      "composed)");
        return nullptr;
    }
    w2Pending_ = w2Reuse_ = false;
    if (!w2_on_render_thread())
        return nullptr;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    auto* context = context_;
    w1_views_off(context);
    if (!eyes[0] || !eyes[1] || !w2_tools()) {
        w2_refuse("no eye images, or W2's tools couldn't be made");
        return nullptr;
    }
    // The eye order: which of the game's eyes each submitted image is.
    const int seen[2] = {w2_eye_of(eyes[0]), w2_eye_of(eyes[1])};
    if (seen[0] >= 0 && seen[1] >= 0 && seen[0] != seen[1]) {
        const bool changed = w2ViewOfEye_[seen[0]] != 0 || !w2OrderSeen_;
        if (changed || !w2OrderSaid_) {
            w2OrderSaid_ = true;
            log(printf_string("W2 (session %u): the eye order seen in OpenComposite's copies of the eyes' finals: view 0 "
                              "(left) is the game's eye %d (drawn %s), view 1 its eye %d%s",
                              sessions_, seen[0], seen[0] == 0 ? "first" : "second", seen[1],
                              w2ViewOfEye_[seen[0]] != 0 ? " (it was assumed the other way: this frame refused, the next "
                                                           "drawn with it)"
                                                         : ""));
        }
        w2OrderSeen_ = true;
        if (w2ViewOfEye_[seen[0]] != 0) {
            w2ViewOfEye_[seen[0]] = 0;
            w2ViewOfEye_[seen[1]] = 1;
            w2_refuse("the eye order learned this frame differs from the one the frame was drawn with");
            return nullptr;
        }
    } else if (!w2OrderSeen_ && !w2OrderSaid_) {
        w2OrderSaid_ = true;
        log(printf_string("W2 (session %u): no copy of an eye's final into the submitted images seen yet: the eye order "
                          "ASSUMED (the game's first eye the left view) until one is",
                          sessions_));
    }
    int eyeOf[2];
    for (int e = 0; e < 2; ++e)
        eyeOf[w2Snap_[e].g.view] = e;
    if (!reuse && (w2Snap_[eyeOf[0]].g.view != 0 || w2Snap_[eyeOf[1]].g.view != 1)) {
        w2_refuse("the snapshots don't name both views");
        return nullptr;
    }
    // The atlas: the eye images' family.
    D3D11_TEXTURE2D_DESC ed[2] = {};
    static_cast<ID3D11Texture2D*>(eyes[0])->GetDesc(&ed[0]);
    static_cast<ID3D11Texture2D*>(eyes[1])->GetDesc(&ed[1]);
    DXGI_FORMAT typeless, unorm, t1, u1;
    eye_family(ed[0].Format, typeless, unorm);
    eye_family(ed[1].Format, t1, u1);
    if (typeless == DXGI_FORMAT_UNKNOWN || t1 != typeless || ed[0].SampleDesc.Count != 1 || ed[1].SampleDesc.Count != 1) {
        if (!w2FormatSaid_) {
            w2FormatSaid_ = true;
            log(printf_string("W2: the submitted eye images are format %u / %u x%u: W2 handles the 8-bit RGBA and BGRA "
                              "families only",
                              static_cast<unsigned>(ed[0].Format), static_cast<unsigned>(ed[1].Format),
                              ed[0].SampleDesc.Count));
        }
        w2_refuse("the eye images' format isn't one W2 handles");
        return nullptr;
    }
    const uint32_t eyeW[2] = {static_cast<uint32_t>(rects[0][2]), static_cast<uint32_t>(rects[1][2])},
                   eyeH[2] = {static_cast<uint32_t>(rects[0][3]), static_cast<uint32_t>(rects[1][3])};
    // The focus pictures' size: the frame's (both eyes drew at one size; a reused A/B frame keeps the atlas it had).
    const uint32_t fw = reuse && w2AtlasDesc_.w ? w2FocusFinal_[0].w : w2Snap_[0].g.fw,
                   fh = reuse && w2AtlasDesc_.w ? w2FocusFinal_[0].h : w2Snap_[0].g.fh;
    // The cell held at the largest focus view the launch can draw (0.9.1): one atlas size for the session, whatever the
    // live focus size (the core's focus_layer sizes its swapchain from it, qvfr_target_sizes). Within 8192 a cell.
    const uint32_t cellW = std::min<uint32_t>(w3Settings_.on ? w3Room_.maxFocusW : room_.focusW, 8192),
                   cellH = std::min<uint32_t>(w3Settings_.on ? w3Room_.maxFocusH : room_.focusH, 8192);
    const W2Atlas layout = w2_atlas_layout(eyeW, eyeH, fw, fh, cellW, cellH);
    if (!w2Atlas_ || w2AtlasDesc_.w != layout.w || w2AtlasDesc_.h != layout.h || w2AtlasFormat_ != static_cast<uint32_t>(typeless)) {
        drop(w2AtlasPostSrv_);
        drop(w2Atlas_);
        D3D11_TEXTURE2D_DESC td = {layout.w, layout.h, 1, 1, typeless, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = unorm;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &w2Atlas_)) ||
            FAILED(device_->CreateShaderResourceView(w2Atlas_, &sd, &w2AtlasPostSrv_))) {
            drop(w2AtlasPostSrv_);
            drop(w2Atlas_);
            w2_refuse("the atlas couldn't be made");
            return nullptr;
        }
        w2AtlasDesc_ = layout;
        w2AtlasCell_[0] = static_cast<int32_t>(layout.cw);
        w2AtlasCell_[1] = static_cast<int32_t>(layout.ch);
        w2AtlasFormat_ = static_cast<uint32_t>(typeless);
        log(printf_string("W2: the core composes from an atlas of W2's %ux%u (format %u): the eyes %ux%u / %ux%u on its "
                          "top row, their focus pictures %ux%u under them",
                          layout.w, layout.h, static_cast<unsigned>(typeless), eyeW[0], eyeH[0], eyeW[1], eyeH[1], fw, fh));
    }
    if (!reuse)
        for (int v = 0; v < 2; ++v)
            if (!w2_texture(w2FocusFinal_[v], fw, fh, unorm, true)) {
                w2_refuse("the focus pictures' textures couldn't be made");
                return nullptr;
            }
    w1_stamp(context, 8);
    ID3D11DeviceContext* d = deferred_;
    for (int v = 0; v < 2; ++v) {
        // Each eye from the game's own image: the submitted one is already released (Varjo's reads back black).
        ID3D11Resource* from = nullptr;
        UINT sub = 0;
        D3D11_BOX box = {};
        w2_eye_read(v, eyes[v], rects[v], epoch, typeless, from, sub, box);
        d->CopySubresourceRegion(w2Atlas_, 0, v * layout.cw, 0, 0, from, sub, &box);
    }
    bool compare = false, save = false;
    if (!reuse) {
        const UINT zeros[4] = {0, 0, 0, 0};
        uint32_t residual = w2Settings_.residualPercent;
        if (w3Settings_.on) {
            std::lock_guard<std::mutex> guard(w2Mutex_);
            residual = w3Residual_;
        }
        const float strength = static_cast<float>(residual) / 100.0f;
        for (int v = 0; v < 2; ++v) {
            const int e = eyeOf[v];
            const W2Eye& g = w2Snap_[e].g;
            compare = compare || g.compare;
            save = save || g.save;
            W2K k = {};
            k.src[0] = static_cast<int32_t>(v * layout.cw + g.fit[0]);
            k.src[1] = static_cast<int32_t>(g.fit[1]);
            k.region[0] = static_cast<int32_t>(g.fit[2]);
            k.region[1] = static_cast<int32_t>(g.fit[3]);
            // A focus pixel p: on the eye at f.xy + p * f.wh / (fw, fh) (0.9.12: the focus picture's size, not the
            // room's drawn one, which is smaller for the upscaler); its grid coordinate over the fit's rectangle.
            k.grid[0] = g.f.w / static_cast<float>(g.fw) / static_cast<float>(g.fit[2]) * kW2Grid;
            k.grid[1] = g.f.h / static_cast<float>(g.fh) / static_cast<float>(g.fit[3]) * kW2Grid;
            k.grid[2] = (g.f.x - static_cast<float>(g.fit[0])) / static_cast<float>(g.fit[2]) * kW2Grid - 0.5f;
            k.grid[3] = (g.f.y - static_cast<float>(g.fit[1])) / static_cast<float>(g.fit[3]) * kW2Grid - 0.5f;
            k.misc[0] = strength;
            k.misc[1] = w2Settings_.monotone ? 1.0f : 0.0f;
            // W4: the focus picture by the game's own post, replayed in the eye's post this frame (else the transfer).
            const bool replayed = w4_compose(d, v, e, g);
            ID3D11ShaderResourceView* none[4] = {};
            ID3D11UnorderedAccessView* noUav = nullptr;
            if (!replayed) {
            d->UpdateSubresource(w2K_, 0, nullptr, &k, 0, 0);
            // The fit: the eye's "before" against its final over the focus rectangle.
            d->ClearUnorderedAccessViewUint(w2AccUav_, zeros);
            const bool quantile = w2Settings_.lowQuantile && w2QuantileOk_;
            d->CSSetShader(quantile ? w2FitQCs_ : w2FitCs_, nullptr, 0);
            d->CSSetConstantBuffers(0, 1, &w2K_);
            ID3D11ShaderResourceView* fitIn[2] = {w2EyePre_[e].srv, w2AtlasPostSrv_};
            d->CSSetShaderResources(0, 2, fitIn);
            d->CSSetUnorderedAccessViews(0, 1, &w2AccUav_, nullptr);
            if (quantile)  // (64 x 64 pixels a group)
                d->Dispatch((g.fit[2] + 63) / 64, (g.fit[3] + 63) / 64, 1);
            else
                d->Dispatch((g.fit[2] + 15) / 16, (g.fit[3] + 15) / 16, 1);
            d->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            d->CSSetShaderResources(0, 4, none);
            // The curve.
            d->CSSetShader(quantile ? w2CurveQCs_ : w2CurveCs_, nullptr, 0);
            d->CSSetShaderResources(0, 1, &w2AccSrv_);
            d->CSSetUnorderedAccessViews(0, 1, &w2CurveUav_, nullptr);
            d->Dispatch(3, 1, 1);
            d->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            d->CSSetShaderResources(0, 4, none);
            // The residual.
            d->CSSetShader(w2ResidualCs_, nullptr, 0);
            ID3D11ShaderResourceView* resIn[3] = {w2EyePre_[e].srv, w2AtlasPostSrv_, w2CurveSrv_};
            d->CSSetShaderResources(0, 3, resIn);
            d->CSSetUnorderedAccessViews(0, 1, &w2ResidUav_, nullptr);
            d->Dispatch(kW2Grid, kW2Grid, 1);
            d->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            d->CSSetShaderResources(0, 4, none);
            d->CSSetShader(nullptr, nullptr, 0);
            // The focus picture: the room's colour through the curve and the residual.
            k.region[0] = static_cast<int32_t>(fw);
            k.region[1] = static_cast<int32_t>(fh);
            d->UpdateSubresource(w2K_, 0, nullptr, &k, 0, 0);
            d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            d->VSSetShader(w2Vs_, nullptr, 0);
            d->PSSetShader(w2ApplyPs_, nullptr, 0);
            d->PSSetConstantBuffers(0, 1, &w2K_);
            // (0.9.12: the focus colour the upscaler made at the eye's resolve, the one W4 reads too)
            ID3D11ShaderResourceView* focusIn = up_focus_picture(d, e, fw, fh, w2Snap_[e].frame);
            ID3D11ShaderResourceView* applyIn[4] = {focusIn ? focusIn : w2FocusPre_[e].srv, nullptr, w2CurveSrv_,
                                                    w2ResidSrv_};
            d->PSSetShaderResources(0, 4, applyIn);
            const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(fw), static_cast<float>(fh), 0, 1};
            d->RSSetViewports(1, &vp);
            d->OMSetRenderTargets(1, &w2FocusFinal_[v].rtv, nullptr);
            d->Draw(3, 0);
            d->OMSetRenderTargets(0, nullptr, nullptr);
            d->PSSetShaderResources(0, 4, none);
            }
            fence_focus_marker(d, v, e, fw, fh);  // (0.9.17: the fence cycle's marker, before the atlas takes it)
            d->CopySubresourceRegion(w2Atlas_, 0, v * layout.cw, layout.ch, 0, w2FocusFinal_[v].tex, 0, nullptr);
            // The eye's final over the focus rectangle, for the check and the pictures.
            if ((g.compare || g.save) && w2_texture(w2EyeCrop_[v], g.fit[2], g.fit[3], unorm, false)) {
                const D3D11_BOX box = {static_cast<UINT>(v * layout.cw + g.fit[0]), g.fit[1], 0,
                                       static_cast<UINT>(v * layout.cw + g.fit[0] + g.fit[2]), g.fit[1] + g.fit[3], 1};
                d->CopySubresourceRegion(w2EyeCrop_[v].tex, 0, 0, 0, 0, w2Atlas_, 0, &box);
            }
            if (w3Settings_.on && g.compare) {
                // W3's focus compare: the eye's final (A, in the atlas's cell v) against the focus picture (B) over the
                // focus rectangle and kW3Margin eye pixels round it (the seam).
                const int32_t shift[2] = {static_cast<int32_t>(v * layout.cw), 0};
                const int32_t bounds[4] = {0, 0, static_cast<int32_t>(eyeW[v]), static_cast<int32_t>(eyeH[v])};
                const int32_t x0 = static_cast<int32_t>(std::floor(g.f.x)) - kW3Margin,
                              y0 = static_cast<int32_t>(std::floor(g.f.y)) - kW3Margin;
                const int32_t region[4] = {x0, y0, static_cast<int32_t>(std::ceil(g.f.w)) + 2 * kW3Margin + 1,
                                           static_cast<int32_t>(std::ceil(g.f.h)) + 2 * kW3Margin + 1};
                if (W3Read* r = w3_measure(d, true, v, w2AtlasPostSrv_, shift, bounds, w2FocusFinal_[v].srv, g, region))
                    r->eye = e;
            }
            // W4's replay check: the post replayed on the eye's own scene over the focus rectangle vs its final (with the
            // self-checks, or alone to prove a chain found by structure).
            if (w3Settings_.on && (g.compare || g.proof))
                w4_check_measure(d, v, e, g, w2AtlasPostSrv_, v * layout.cw);
        }
    }
    ID3D11CommandList* list = nullptr;
    if (FAILED(d->FinishCommandList(FALSE, &list)) || !list) {
        w2_refuse("W2's command list couldn't be made");
        return nullptr;
    }
    context->ExecuteCommandList(list, TRUE);
    list->Release();
    w1_stamp(context, 9);
    if (!reuse && fenceOn_)  // (0.9.17: eye 0's focus picture into the fence measure)
        fence_focus_final(context, w2Snap_[0].g.view, w2Snap_[0].frame);
    if (!reuse) {
        w2ComposedFrame_ = w2Snap_[0].frame;
        for (int v = 0; v < 2 && compare; ++v) {
            const W2Eye& g = w2Snap_[eyeOf[v]].g;
            if (!g.compare || !w2EyeCrop_[v].tex)
                continue;
            // A: the eye's final over the fit's rectangle; B: the focus picture's matching part.
            // A: the eye's final's whole pixels inside the focus rectangle (in the crop of the fit's rectangle); B: the
            // focus picture's matching part.
            int32_t a[4], b[4];
            if (!w2_compare_rects(g.f, g.fv, offeredW_.load(), offeredH_.load(), 0, 0, a, b))
                continue;
            a[0] -= static_cast<int32_t>(g.fit[0]);
            a[1] -= static_cast<int32_t>(g.fit[1]);
            if (sqvfr::compare_regions(host_, context, w2EyeCrop_[v].tex, a, w2FocusFinal_[v].tex, b, kFocusTag[v]))
                log(printf_string("W2 compare queued (frame %llu, view %d = the game's eye %d): the focus picture (the "
                                  "transfer of the room) against the eye's final over the focus rectangle (%u,%u %ux%u): "
                                  "expected brightness and cell median 1.00 within %.2f, differing cells at most %.0f%%, "
                                  "alignment 0,0",
                                  static_cast<unsigned long long>(current_), v, eyeOf[v], g.fit[0], g.fit[1], g.fit[2],
                                  g.fit[3], kW2FocusBrightness, kW2FocusDiffering));
        }
        if (save)
            w2_save(context, eyeOf, layout);
    } else {
        ++w2c_.reused;
        ++w2Since_.reused;
    }
    std::memcpy(uv, layout.uv, sizeof(layout.uv));
    if (!reuse) {  // (0.9.9: the UI mask laid out as this atlas)
        uiAtlas_ = layout;
        uiAtlasEyeOf_[0] = eyeOf[0];
        uiAtlasEyeOf_[1] = eyeOf[1];
        uiAtlasAt_ = current_;
    }
    ++w2c_.composed;
    ++w2Since_.composed;
    if (w2c_.composed == 1)
        log(printf_string("W2 (session %u, frame %llu): the first four views handed to the core's compositor (views 0-1 "
                          "the eyes as submitted, 2-3 W2's focus pictures)",
                          sessions_, static_cast<unsigned long long>(current_)));
    const double ms = w2_ms_since(t0);
    w2c_.cpuMs += ms;
    w2Since_.cpuMs += ms;
    return w2Atlas_;
}

// ac_save on the ac_probe_at frames: view 0's eye final whole, its focus picture, and the focus picture beside the eye's
// final over the focus rectangle upscaled to the focus picture's size.
void W0::w2_save(ID3D11DeviceContext* context, const int (&eyeOf)[2], const W2Atlas& layout) {
    const W2Eye& g = w2Snap_[eyeOf[0]].g;
    const uint32_t fw = g.fw, fh = g.fh;
    const DXGI_FORMAT unorm = w2FocusFinal_[0].format;
    const auto n = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    if (!w2EyeCrop_[0].tex || !w2_texture(w2Composite_, 2 * fw, fh, unorm, true) ||
        !w2_texture(w2EyeFull_, layout.cw, layout.ch, unorm, false))
        return;
    ID3D11DeviceContext* d = deferred_;
    const D3D11_BOX eyeBox = {0, 0, 0, layout.cw, layout.ch, 1};
    d->CopySubresourceRegion(w2EyeFull_.tex, 0, 0, 0, 0, w2Atlas_, 0, &eyeBox);
    d->CopySubresourceRegion(w2Composite_.tex, 0, 0, 0, 0, w2FocusFinal_[0].tex, 0, nullptr);
    W2K k = {};
    k.misc[0] = static_cast<float>(fw);
    k.misc[1] = 0;
    k.misc[2] = static_cast<float>(fw);
    k.misc[3] = static_cast<float>(fh);
    d->UpdateSubresource(w2K_, 0, nullptr, &k, 0, 0);
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->VSSetShader(w2Vs_, nullptr, 0);
    d->PSSetShader(w2UpscalePs_, nullptr, 0);
    d->PSSetConstantBuffers(0, 1, &w2K_);
    d->PSSetShaderResources(0, 1, &w2EyeCrop_[0].srv);
    d->PSSetSamplers(0, 1, &w2Sampler_);
    const D3D11_VIEWPORT vp = {static_cast<float>(fw), 0, static_cast<float>(fw), static_cast<float>(fh), 0, 1};
    d->RSSetViewports(1, &vp);
    d->OMSetRenderTargets(1, &w2Composite_.rtv, nullptr);
    d->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    if (FAILED(d->FinishCommandList(FALSE, &list)) || !list)
        return;
    context->ExecuteCommandList(list, TRUE);
    list->Release();
    const int32_t eyeRect[4] = {0, 0, static_cast<int32_t>(offeredW_.load()), static_cast<int32_t>(offeredH_.load())};
    const int32_t focusRect[4] = {0, 0, static_cast<int32_t>(fw), static_cast<int32_t>(fh)};
    const int32_t pairRect[4] = {0, 0, static_cast<int32_t>(2 * fw), static_cast<int32_t>(fh)};
    // (the side-by-side first: at most 4 saves wait at once)
    const bool c = sqvfr::save_region(
        host_, context, w2Composite_.tex, pairRect,
        printf_string("ac-W2-focus-final-and-eye-crop-upscaled-view0-scene-frame%llu", n).c_str());
    const bool b = sqvfr::save_region(host_, context, w2FocusFinal_[0].tex, focusRect,
                                      printf_string("ac-W2-focus-final-view0-scene-frame%llu", n).c_str());
    const bool a = sqvfr::save_region(host_, context, w2EyeFull_.tex, eyeRect,
                                      printf_string("ac-W2-eye-final-view0-scene-frame%llu", n).c_str());
    log(printf_string("ac_save (scene frame %llu): view 0's eye final %s, its focus picture %s, and the focus picture "
                      "(left) beside the eye's final over the focus rectangle %u,%u %ux%u upscaled to %ux%u (right) %s "
                      "(the \"save\" lines name the files)",
                      n, a ? "queued" : "NOT queued", b ? "queued" : "NOT queued", g.fit[0], g.fit[1], g.fit[2], g.fit[3],
                      fw, fh, c ? "queued" : "NOT queued"));
}

}  // namespace acmod
