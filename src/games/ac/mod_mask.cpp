// Assetto Corsa's mod, 0.9.5: the focus mask (mod_mask_logic.h says what it does; mod_mask_draw.h draws it). Built with
// the SDK alone: the triangles are the core's (sqvfr::focus_mask_mesh); an older core without them leaves the mask off.
#include "mod_w0.h"

#include <d3d11.h>

#include <algorithm>
#include <cstring>

#include "mod.hpp"

namespace acmod {

namespace {

constexpr uint32_t kMaskCell = 8;       // the check's cells, focus-view texels a side
constexpr size_t kMaskReadsMax = 4;     // reads waiting at once
constexpr uint32_t kMaskMeshSaidMax = 8;

}  // namespace

void W0::mask_set(bool on, const SqvfrFocusArea& area, int32_t marginTexels) {
    std::lock_guard<std::mutex> guard(maskMutex_);
    const bool same = maskOn_ == on && maskMargin_ == marginTexels && std::memcmp(&maskArea_, &area, sizeof(area)) == 0;
    if (same)
        return;
    maskOn_ = on;
    maskArea_ = area;
    maskMargin_ = marginTexels;
    ++maskGen_;
}

void W0::mask_set_visible(const float (&visible)[4]) {
    std::lock_guard<std::mutex> guard(maskMutex_);
    if (std::memcmp(maskVisible_, visible, sizeof(maskVisible_)) == 0)
        return;
    std::memcpy(maskVisible_, visible, sizeof(maskVisible_));
    ++maskGen_;
}

void W0::mask_session_start() {
    maskDraw_.release();
    maskMeshGen_ = UINT64_MAX;
    maskMeshW_ = maskMeshH_ = maskMeshVertices_ = 0;
    maskOutside_.reset();
    maskPlanned_.reset();
    maskOutsideCells_.reset();
    maskPlannedCells_.reset();
    maskPending_[0] = maskPending_[1] = false;
    maskDrawnView_[0] = maskDrawnView_[1] = UINT64_MAX;
    maskSkipSaid_ = maskFirstSaid_ = maskNoServiceSaid_ = false;
    maskMeshSaid_ = 0;
    maskT_ = MaskTally();
    maskT_.offered = sqvfr::focus_mask_mesh_offered(host_);
    {
        std::lock_guard<std::mutex> guard(maskMutex_);
        maskT_.on = maskOn_;
    }
}

void W0::mask_session_end() {
    // (off the render thread maybe: no D3D11 call but releases; the reads still waiting are dropped unjudged)
    for (MaskRead& r : maskReads_)
        if (r.staging) {
            r.staging->Release();
            r.staging = nullptr;
        }
    maskReads_.clear();
    maskDraw_.release();
}

// The mesh for a w x h focus view: made again when the core's shape, margin or switch changed, or the size did.
// `w` x `h` the focus view as drawn; `ow` x `oh` its own size (larger where the upscaler draws it smaller).
bool W0::mask_mesh(ID3D11DeviceContext* context, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) {
    bool on;
    SqvfrFocusArea area;
    int32_t margin;
    uint64_t gen;
    {
        std::lock_guard<std::mutex> guard(maskMutex_);
        on = maskOn_;
        area = mask_area_with_visible(maskArea_, maskVisible_);
        margin = maskMargin_;
        gen = maskGen_;
    }
    if (gen == maskMeshGen_ && w == maskMeshW_ && h == maskMeshH_)
        return maskMeshVertices_ > 0;
    maskMeshGen_ = gen;
    maskMeshW_ = w;
    maskMeshH_ = h;
    maskMeshVertices_ = 0;
    maskT_.on = on;
    if (!maskT_.offered) {
        if (!maskNoServiceSaid_) {
            maskNoServiceSaid_ = true;
            log("mask: this core has no focus_mask_mesh (an older Sim-QVFR): the focus view is drawn whole");
        }
        return false;
    }
    if (!on) {
        maskT_.vertices = 0;
        if (maskMeshSaid_++ < kMaskMeshSaidMax)
            log("mask: off ([quad] focus_mask 0): the focus view is drawn whole");
        return false;
    }
    std::vector<float> mesh, shape;
    double share = 0;
    const uint32_t n = sqvfr::focus_mask_mesh(host_, area, margin, w, h, mesh, &share);
    sqvfr::focus_mask_mesh(host_, area, 0, w, h, shape, nullptr);
    maskT_.vertices = n;
    maskT_.planned = share;
    maskT_.shape = area.points >= 3 ? printf_string("an outline of %d points", area.points)
                   : area.radius > 0 ? printf_string("a box rounded %.0f%%", area.radius * 100.0)
                                     : std::string("the plain box");
    if (n && maskDraw_.tools(device_) && maskDraw_.upload(context, mesh)) {
        maskMeshVertices_ = n;
        maskPlanned_ = std::make_shared<const MaskMap>(mask_map(mesh));
        maskOutside_ = std::make_shared<const MaskMap>(mask_map(shape));
        maskPlannedCells_ = std::make_shared<const MaskCellGrid>(mask_cell_grid(mesh, w, h, kMaskCell));
        maskOutsideCells_ = std::make_shared<const MaskCellGrid>(mask_cell_grid(shape, w, h, kMaskCell));
    } else {
        maskPlanned_.reset();
        maskOutside_.reset();
        maskPlannedCells_.reset();
        maskOutsideCells_.reset();
    }
    if (maskMeshSaid_++ < kMaskMeshSaidMax)
        log(printf_string("mask: %s, margin %d texels, the %ux%u focus view%s: %s", maskT_.shape.c_str(), margin, w, h,
                          w != ow || h != oh ? printf_string(" (drawn at the upscaler's render size, its output %ux%u: "
                                                             "the mesh, its margin and the check's cells at the drawn "
                                                             "size)",
                                                             ow, oh)
                                                   .c_str()
                                             : "",
                          maskMeshVertices_
                              ? printf_string("%u triangles over %.1f%% of it, drawn into each eye's depth "
                                              "before its scene (the core's mesh)",
                                              n / 3, 100.0 * share)
                                    .c_str()
                          : n ? "its shaders or buffer couldn't be made: the focus view drawn whole"
                              : "nothing to mask (the plain box, or a margin past the rounding)"));
    return maskMeshVertices_ > 0;
}

void W0::mask_eye_start(int eye) {
    if (eye < 0 || eye > 1)
        return;
    if (maskPending_[eye])
        ++maskT_.noDraw;  // (the eye before had no depth-tested scene draw into its depth)
    // (0.9.15: the upscaler's cycle's phase J leaves it out, its sizes unchanged)
    maskPending_[eye] = w2Settings_.on && maskT_.offered && (!upStarted_ || upVar_.maskDrawn) &&
                        !fenceVar_.noMask;  // (0.9.17: the fence cycle's phase f)
}

void W0::mask_before_draw(ID3D11DeviceContext* context) {
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || !maskPending_[e])
        return;
    const W2Eye& g = w2Frame_[e];
    if (!g.valid || !depthWide_.widened || !depthResource_)
        return;
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(0, nullptr, &dsv);
    if (!dsv)
        return;
    ID3D11Resource* res = nullptr;
    dsv->GetResource(&res);
    const bool eyeDepth = res == depthResource_;
    if (res)
        res->Release();
    if (!eyeDepth) {
        dsv->Release();
        return;
    }
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dsv->GetDesc(&dd);
    ID3D11DepthStencilState* state = nullptr;
    UINT ref = 0;
    context->OMGetDepthStencilState(&state, &ref);
    D3D11_DEPTH_STENCIL_DESC d = {};
    d.DepthEnable = TRUE;
    d.DepthFunc = D3D11_COMPARISON_LESS;  // the default state's
    if (state) {
        state->GetDesc(&d);
        state->Release();
    }
    const MaskAt at = mask_at(d.DepthEnable != FALSE, (dd.Flags & D3D11_DSV_READ_ONLY_DEPTH) != 0,
                              static_cast<int>(d.DepthFunc));
    if (at == MaskAt::Later) {
        dsv->Release();
        return;
    }
    maskPending_[e] = false;
    if (at == MaskAt::Skip) {
        ++maskT_.skipped;
        if (!maskSkipSaid_) {
            maskSkipSaid_ = true;
            log(printf_string("mask (session %u, frame %llu): eye %d's first depth-tested scene draw compares with %s, not "
                              "LESS or LESS_EQUAL: that pass is drawn unmasked (said once; counted at the session's end)",
                              sessions_, static_cast<unsigned long long>(current_), e,
                              mask_compare_name(static_cast<int>(d.DepthFunc))));
        }
        dsv->Release();
        return;
    }
    const float fv[4] = {g.fv.x, g.fv.y, g.fv.w, g.fv.h};
    long r[4] = {};
    uint32_t dw = 0,
             dh = 0;  // (0.9.13: the drawn size, smaller for the upscaler: the mesh and the check's cells at it)
    mask_drawn_size(fv, dw, dh);
    if (!mask_mesh(context, dw, dh, g.fw, g.fh) || !mask_scissor(fv, depthWide_.askedW, r)) {
        dsv->Release();
        return;
    }
    w1_views_off(context);  // (NVIDIA's two views would reach into the mask's draw)
    const bool drawn = maskDraw_.draw(context, dsv, fv, r);
    dsv->Release();
    if (!drawn)
        return;
    ++maskT_.passes;
    if (g.view >= 0 && g.view <= 1)
        maskDrawnView_[g.view] = current_;
    if (!maskFirstSaid_) {
        maskFirstSaid_ = true;
        log(printf_string("mask (session %u, frame %llu): the first mask drawn: eye %d (view %d), %u vertices into its depth "
                          "at 0 (the nearest) over the focus viewport %g,%g %gx%g, scissor %ld,%ld..%ld,%ld (the eye's part "
                          "ends at x %u), before a draw comparing with %s; the game's state put back",
                          sessions_, static_cast<unsigned long long>(current_), e, g.view, maskDraw_.vertices(), fv[0], fv[1],
                          fv[2], fv[3], r[0], r[1], r[2], r[3], depthWide_.askedW,
                          mask_compare_name(static_cast<int>(d.DepthFunc))));
    }
}

// An eye's scene over (its post's first draw): a pass that never masked counted; on the compare frames, the eye's depth
// read back over the focus viewport (the check).
void W0::mask_scene_end(ID3D11DeviceContext* context, int e) {
    if (e < 0 || e > 1)
        return;
    if (maskPending_[e] && mask_active()) {
        maskPending_[e] = false;
        ++maskT_.noDraw;
    }
    maskPending_[e] = false;
    const W2Eye& g = w2Frame_[e];
    if (!w1CompareFrame_ || !g.valid || g.view < 0 || g.view > 1 || maskDrawnView_[g.view] != current_ ||
        maskReads_.size() >= kMaskReadsMax || !maskOutsideCells_ || !maskPlannedCells_)
        return;
    ID3D11ShaderResourceView* depth = own_depth_view();
    if (!depth)
        return;
    MaskRead r;
    const float fv[4] = {g.fv.x, g.fv.y, g.fv.w, g.fv.h};
    r.staging = maskDraw_.count(context, depth, fv, kMaskCell, r.cells);
    if (!r.staging)
        return;
    r.outside = maskOutsideCells_;
    r.planned = maskPlannedCells_;
    r.frame = current_;
    r.eye = e;
    maskReads_.push_back(r);
}

void W0::mask_collect(ID3D11DeviceContext* context) {
    if (quiet_)
        return;  // (the quiet window: read later)
    for (auto it = maskReads_.begin(); it != maskReads_.end();) {
        MaskRead& r = *it;
        if (current_ < r.frame + 2 || !MaskDraw::read(context, r.staging, r.cells, current_ > r.frame + 300)) {
            ++it;
            continue;
        }
        const MaskJudge j = mask_judge(r.cells, *r.outside, *r.planned);
        ++maskT_.reads;
        maskT_.sum.cells += j.cells;
        maskT_.sum.maskedTexels += j.maskedTexels;
        maskT_.sum.texels += j.texels;
        maskT_.sum.inside += j.inside;
        maskT_.sum.lost += j.lost;
        maskT_.sum.misplaced += j.misplaced;
        maskT_.sum.control += j.control;
        log(printf_string("mask check (frame %llu, eye %d): the eye's depth over the %ux%u focus view in %ux%u cells: "
                          "%.1f%% of its texels hold the mask's depth (the core planned %.1f%%); %llu of %llu cells inside "
                          "the shape masked (lost), %llu masked where the mesh isn't (misplaced) -> %s",
                          static_cast<unsigned long long>(r.frame), r.eye, r.cells.fw, r.cells.fh, kMaskCell, kMaskCell,
                          100.0 * j.saved(), 100.0 * maskT_.planned, static_cast<unsigned long long>(j.lost),
                          static_cast<unsigned long long>(j.inside), static_cast<unsigned long long>(j.misplaced),
                          !j.lost && !j.misplaced && j.saved() > 0 ? "PASS" : "FAIL"));
        it = maskReads_.erase(it);
    }
}

}  // namespace acmod
