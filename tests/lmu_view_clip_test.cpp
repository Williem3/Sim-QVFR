// Offline check of LMU MVR's view clip (games/lmu/mvr_pass_view_clip.h, view_clip.h) on a WARP device: an overlay
// drawn into the eye's final after the post has its two viewports moved back by the DLSS jitter, and the focus final
// sits right of the eye's corner, so a move of a few pixels paints the neighbour's edge. With the clip each view's draws
// stay inside its own rectangle, in both directions (the eye's moved right and down, the focus view's left and up), with
// the game's scissor off or on, through the stand-in for single-pass stereo, instancing and after the passes; the
// game's rasterizer state and scissors as it set them after each draw. The control is the clip off (a test hook): the
// bleed shows.
#include "lmu_focus_post_kit.h"

#include "engine/dxbc_patch.h"
#include "games/lmu/view_clip.h"

#include <algorithm>

namespace {

// The overlay: the full-screen triangle in one colour.
constexpr char kSolidPs[] = "float4 main() : SV_Target { return float4(1, 0, 0, 1); }";
// Single-pass stereo's second view, as its twin draws it: the same triangle into viewport 1.
constexpr char kFocusViewVs[] = R"(
struct O { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; };
O main(uint id : SV_VertexID) {
    O o; o.pos = float4(id == 2 ? 3.0 : -1.0, id == 1 ? 3.0 : -1.0, 0, 1); o.vp = 1; return o;
})";

struct Rect {
    unsigned left, top, right, bottom;
    bool has(unsigned x, unsigned y) const { return x >= left && x < right && y >= top && y < bottom; }
};

// Pixels changed outside `own` (the view's rectangle) and their bounds, and red ones inside `red` (where it must have
// drawn).
struct Bleed {
    unsigned outside = 0, redInside = 0, redWanted = 0;
    unsigned x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;  // inclusive
};
Bleed bleed(const std::vector<uint8_t>& before, const std::vector<uint8_t>& after, unsigned w, unsigned h, Rect own,
            Rect red) {
    Bleed b;
    for (unsigned y = 0; y < h && before.size() == after.size() && !before.empty(); ++y)
        for (unsigned x = 0; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 4;
            const bool changed = std::memcmp(&before[i], &after[i], 4) != 0;
            const bool isRed = after[i] == 255 && after[i + 1] == 0 && after[i + 2] == 0;
            if (!own.has(x, y) && changed) {
                ++b.outside;
                b.x0 = std::min(b.x0, x);
                b.y0 = std::min(b.y0, y);
                b.x1 = std::max(b.x1, x);
                b.y1 = std::max(b.y1, y);
            }
            if (red.has(x, y)) {
                ++b.redWanted;
                b.redInside += isRed ? 1 : 0;
            }
        }
    return b;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::string folder;  // no YEBIS shaders of a capture here
    char what[320];
#include "lmu_focus_post_rig.h"

    {  // The pure math: the pixels a viewport covers by D3D's rules, and the intersection.
        const lmu::ClipRect a = lmu::viewport_pixels(100, 0, 60, 50), b = lmu::viewport_pixels(99.4f, 0, 60, 50),
                            c = lmu::viewport_pixels(99.6f, 0.5f, 60, 50), e = lmu::clip_intersect(a, {0, 0, 50, 10});
        check(
            a.left == 100 && a.right == 160 && a.bottom == 50 && b.left == 99 && b.right == 159 && c.left == 100 &&
                c.top == 0 && c.bottom == 50 && e.right == e.left && e.left == 100,
            "view clip math: whole pixels by their centres (99.4 -> 99, 99.6 -> 100, 0.5 -> 0), an empty intersection "
            "stays empty");
        // Two views side by side at any fractional edge: the eye's last pixel and the focus view's first abut, no gap,
        // no overlap (each pixel in exactly one), on either axis.
        bool tile = true;
        for (const float edge : {100.0f, 100.3f, 100.5f, 100.7f, 99.4f, 37.25f}) {
            const lmu::ClipRect left = lmu::viewport_pixels(0, 0, edge, edge),
                                right = lmu::viewport_pixels(edge, edge, 60.6f, 33.3f);
            tile = tile && left.right == right.left && left.bottom == right.top &&
                   left.right == static_cast<long>(std::ceil(edge - 0.5f));
        }
        check(tile,
              "view clip math: two views' rectangles tile at fractional edges (100, 100.3, 100.5, 100.7, 99.4, 37.25)");
        const double none[2][2] = {}, some[2][2] = {{0, 0}, {0, 1e-6}};
        check(!lmu::views_moved(none) && lmu::views_moved(some), "view clip math: any view's shift counts as moved");
    }

    ComPtr<ID3D11PixelShader> solid = ps(device.Get(), kSolidPs);
    ComPtr<ID3D11VertexShader> toFocus = vs(device.Get(), kFocusViewVs), focusTwinned = vs(device.Get(), kPlainVs);
    if (focusTwinned && toFocus) focusTwinned->SetPrivateDataInterface(simqvfr::mvs::kMvrTwinGuid, toFocus.Get());
    check(solid && toFocus && focusTwinned, "the overlay's shaders compiled (a twin into viewport 1 among them)");
    lmu::mvr_twins_changed();

    // The jitter's move: the eye's viewport 3 px right and 2 down, the focus view's 3 left and 2 up (unshifted:
    // x -= s0 w / 2, y += s1 h / 2).
    lmu::MvrPassView moved = view;
    moved.overlayShift[0][0] = -6.0 / eyeW;
    moved.overlayShift[0][1] = 4.0 / eyeH;
    moved.overlayShift[1][0] = 6.0 / focusW;
    moved.overlayShift[1][1] = -4.0 / focusH;
    const Rect eyeOwn{0, 0, eyeW, eyeH}, focusOwn{eyeW, 0, eyeW + focusW, focusH};
    const Rect eyeDrawn{3, 2, eyeW, eyeH}, focusDrawn{eyeW, 0, eyeW + focusW - 3, focusH - 2};

    D3D11_RASTERIZER_DESC rd = CD3D11_RASTERIZER_DESC(CD3D11_DEFAULT());
    rd.CullMode = D3D11_CULL_NONE;
    ComPtr<ID3D11RasterizerState> scissorOff, scissorOn;
    device->CreateRasterizerState(&rd, &scissorOff);
    rd.ScissorEnable = TRUE;
    device->CreateRasterizerState(&rd, &scissorOn);

    // The overlay drawn with DrawInstancedIndirect (one instance of 3 vertices) instead of Draw while set.
    bool drawIndirect = false;
    ComPtr<ID3D11Buffer> indirectArgs;
    {
        const UINT args[4] = {3, 1, 0, 0};
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = sizeof(args);
        bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        const D3D11_SUBRESOURCE_DATA init = {args, 0, 0};
        device->CreateBuffer(&bd, &init, &indirectArgs);
    }
    check(indirectArgs != nullptr, "the indirect draw's arguments buffer");

    // One eye pass with `v`, then the overlay into the eye's final with `game` (its twin drawing view 0, view 1 or both),
    // the game's rasterizer state `rs` and scissor `sc` (null: none set). The game's state checked after the draw.
    // Outside: the overlay after the pass (double_outside) instead. The eye's final before and after; cleared first, so
    // an earlier case's overlay can't hide a bleed.
    const auto overlay = [&](const lmu::MvrPassView& v, ID3D11VertexShader* game, ID3D11RasterizerState* rs,
                             const D3D11_RECT* sc, bool outside, std::vector<uint8_t>& before,
                             std::vector<uint8_t>& after, const char* label) {
        const float black[4] = {0, 0, 0, 1};
        context->ClearRenderTargetView(eyeFinalRtv.Get(), black);
        lmu::mvr_pass_begin(0, &v, false);
        eye_pass(0, &v, false, standIn, false, true);
        if (outside) lmu::mvr_pass_end(0);
        before = read_rgba8(device.Get(), context.Get(), eyeFinal.Get(), W, H);
        context->OMSetRenderTargets(1, eyeFinalRtv.GetAddressOf(), nullptr);
        context->VSSetShader(game, nullptr, 0);
        context->PSSetShader(solid.Get(), nullptr, 0);
        context->RSSetState(rs);
        if (sc) context->RSSetScissorRects(1, sc);
        const D3D11_VIEWPORT whole = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        context->RSSetViewports(1, &whole);
        D3D11_RECT scBefore[16];
        UINT scnBefore = 16;
        context->RSGetScissorRects(&scnBefore, scBefore);
        if (drawIndirect)
            context->DrawInstancedIndirect(indirectArgs.Get(), 0);
        else
            context->Draw(3, 0);
        ID3D11RasterizerState* rsAfter = nullptr;
        context->RSGetState(&rsAfter);
        if (rsAfter) rsAfter->Release();
        D3D11_RECT scAfter[16];
        UINT scnAfter = 16;
        context->RSGetScissorRects(&scnAfter, scAfter);
        std::snprintf(what, sizeof(what), "%s: the game's rasterizer state and its %u scissors as before the draw",
                      label, scnBefore);
        check(rsAfter == rs && scnAfter == scnBefore &&
                  std::memcmp(scAfter, scBefore, scnBefore * sizeof(D3D11_RECT)) == 0,
              what);
        if (!outside) lmu::mvr_pass_end(0);
        context->RSSetState(nullptr);
        context->RSSetScissorRects(0, nullptr);
        after = read_rgba8(device.Get(), context.Get(), eyeFinal.Get(), W, H);
    };

    // One case, with the clip on and (the control) off; `controlBleeds`: without the clip the view paints its
    // neighbour, or not (the game's own scissor keeps it in, or d3d11 rounds the move away). `bleedAt`: the control's
    // bleed must be exactly that rectangle. `v`: the pass's view (its jitter and remap).
    const auto clip_case = [&](const char* label, const lmu::MvrPassView& v, ID3D11VertexShader* game,
                               ID3D11RasterizerState* rs, const D3D11_RECT* sc, bool outside, Rect own, Rect drawn,
                               bool controlBleeds = true, const Rect* bleedAt = nullptr) {
        for (int on = 1; on >= 0; --on) {
            lmu::mvr_test_view_clip(on != 0);
            const uint64_t clippedBefore = lmu::mvr_pass_stats().clippedDraws;
            std::vector<uint8_t> before, after;
            overlay(v, game, rs, sc, outside, before, after, label);
            const uint64_t clipped = lmu::mvr_pass_stats().clippedDraws - clippedBefore;
            const Bleed b = bleed(before, after, W, H, own, drawn);
            const bool nothingWanted = drawn.right <= drawn.left;  // the view draws nothing (as without the clip)
            const bool pass =
                b.outside == 0 && b.redInside == b.redWanted && (b.redWanted > 0 || nothingWanted) && clipped == 1;
            const bool exact =
                !bleedAt || (b.outside == (bleedAt->right - bleedAt->left) * (bleedAt->bottom - bleedAt->top) &&
                             b.x0 == bleedAt->left && b.y0 == bleedAt->top && b.x1 + 1 == bleedAt->right &&
                             b.y1 + 1 == bleedAt->bottom);
            const bool control = clipped == 0 && (controlBleeds ? b.outside > 0 && exact : b.outside == 0);
            std::snprintf(
                what, sizeof(what), "lmu gate view_clip %s%s: outside=%u at=%d,%d-%d,%d red=%u/%u clipped=%llu -> %s",
                label, on ? "" : " control (clip off)", b.outside, b.outside ? static_cast<int>(b.x0) : -1,
                b.outside ? static_cast<int>(b.y0) : -1, b.outside ? static_cast<int>(b.x1) : -1,
                b.outside ? static_cast<int>(b.y1) : -1, b.redInside, b.redWanted,
                static_cast<unsigned long long>(clipped),
                on        ? (pass ? "PASS" : "CHECK (a view painted outside its rectangle)")
                : control ? (controlBleeds ? "FAIL as it must" : "PASS (nothing past the view without the clip either)")
                          : "CHECK (the control didn't behave as without the clip)");
            check(on ? pass : control, what);
        }
        lmu::mvr_test_view_clip(true);
    };

    clip_case("eye view (moved right and down), game scissor off", moved, twinned.Get(), scissorOff.Get(), nullptr,
              false, eyeOwn, eyeDrawn);
    clip_case("focus view (moved left and up), game scissor off", moved, focusTwinned.Get(), scissorOff.Get(), nullptr,
              false, focusOwn, focusDrawn);
    clip_case("eye view, no rasterizer state bound (the default)", moved, twinned.Get(), nullptr, nullptr, false,
              eyeOwn, eyeDrawn);
    {  // The game's scissor on over the whole target: its mapping for the focus view (apply_scissors) kept inside.
        const D3D11_RECT whole = {0, 0, static_cast<LONG>(W), static_cast<LONG>(H)};
        clip_case("eye view, game scissor on (whole target)", moved, twinned.Get(), scissorOn.Get(), &whole, false,
                  eyeOwn, eyeDrawn);
        clip_case("focus view, game scissor on (whole target)", moved, focusTwinned.Get(), scissorOn.Get(), &whole,
                  false, focusOwn, focusDrawn, false);  // (its mapped scissor starts at the focus view's left edge)
        // A small scissor of the game's: nothing drawn outside it either (10,10-50,40 inside the eye's moved part).
        const D3D11_RECT tight = {10, 10, 50, 40};
        clip_case("eye view, game scissor on (10,10-50,40)", moved, twinned.Get(), scissorOn.Get(), &tight, false,
                  Rect{10, 10, 50, 40}, Rect{10, 10, 50, 40}, false);
    }
    clip_case("after the passes (the VR UI), eye view", moved, twinned.Get(), scissorOff.Get(), nullptr, true, eyeOwn,
              eyeDrawn);
    clip_case("after the passes (the VR UI), focus view", moved, focusTwinned.Get(), scissorOff.Get(), nullptr, true,
              focusOwn, focusDrawn);
    {  // After the passes with the game's scissor on and one rectangle of its own: view 0 inside it; view 1 has no
        // rectangle of the game's, and d3d11 draws nothing there (the control shows it): the clip keeps that.
        const D3D11_RECT tight = {10, 10, 50, 40};
        clip_case("after the passes, eye view, game scissor on (one rectangle)", moved, twinned.Get(), scissorOn.Get(),
                  &tight, true, Rect{10, 10, 50, 40}, Rect{10, 10, 50, 40}, false);
        clip_case("after the passes, focus view, game scissor on (one rectangle)", moved, focusTwinned.Get(),
                  scissorOn.Get(), &tight, true, Rect{0, 0, 0, 0}, Rect{0, 0, 0, 0}, false);  // (nothing anywhere)
    }
    // Moves of part of a pixel across the shared edge (x = eyeW), inside each view's rectangle with the clip at each.
    // Without it: the focus view moved left paints the periphery's last column (x = eyeW - 1, its pixel centre on the
    // moved left edge from half a pixel on: the column players saw); the eye moved right paints the focus view's first
    // column only from a whole pixel on (d3d11's viewport bounds keep a fractional right edge's last pixel out).
    for (const double px : {0.3, 0.5, 0.7, 1.3}) {
        lmu::MvrPassView sub = view;
        sub.overlayShift[0][0] = -2 * px / eyeW;
        sub.overlayShift[1][0] = 2 * px / focusW;
        char label[128];
        const Rect eyeBleed{eyeW, 0, eyeW + 1, eyeH}, periBleed{eyeW - 1, 0, eyeW, focusH};
        std::snprintf(label, sizeof(label), "eye view moved %.1f px right (the focus view's first column)", px);
        clip_case(label, sub, twinned.Get(), scissorOff.Get(), nullptr, false, eyeOwn, Rect{2, 0, eyeW, eyeH},
                  px >= 1.0, &eyeBleed);
        std::snprintf(label, sizeof(label), "focus view moved %.1f px left (the periphery's last column)", px);
        clip_case(label, sub, focusTwinned.Get(), scissorOff.Get(), nullptr, false, focusOwn,
                  Rect{eyeW, 0, eyeW + focusW - (px >= 1.0 ? 2 : 1), focusH}, px >= 0.5, &periBleed);
    }

    {  // Instancing: the twin draws both views, instance 0 into the eye's viewport, 1 into the focus view's through the
        // remap. Each view checked alone: the other's triangle put off screen (the eye's by the game's shader 10 to the
        // right, the remap bringing the focus view's back; or the remap moving the focus view's away).
        constexpr char kOffVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    return float4((id == 2 ? 3.0 : -1.0) + 10.0, id == 1 ? 3.0 : -1.0, 0, 1);
})";
        ComPtr<ID3D11VertexShader> games[2], twins[2];
        const char* sources[2] = {kPlainVs, kOffVs};
        for (int k = 0; k < 2; ++k)
            if (ComPtr<ID3DBlob> code = compile(sources[k], "vs_5_0")) {
                const simqvfr::dxbc::InstancedView iv = simqvfr::dxbc::add_instanced_view(
                    static_cast<const uint8_t*>(code->GetBufferPointer()), code->GetBufferSize());
                device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &games[k]);
                if (!iv.bytecode.empty())
                    device->CreateVertexShader(iv.bytecode.data(), iv.bytecode.size(), nullptr, &twins[k]);
                if (games[k] && twins[k]) {
                    games[k]->SetPrivateDataInterface(simqvfr::mvs::kMvrTwinGuid, twins[k].Get());
                    games[k]->SetPrivateDataInterface(simqvfr::mvs::kMvrInstancedTwinGuid, twins[k].Get());
                }
            }
        check(games[0] && twins[0] && games[1] && twins[1],
              "instancing: the overlay's shaders and their instanced twins");
        if (games[0] && twins[0] && games[1] && twins[1]) {
            lmu::mvr_twins_changed();
            // The rig's scene shader needs its instanced twin too (as the probe gives every game shader both): without it
            // the pass draws no focus view, so no focus final, and the overlay is rightly left as the game's own.
            twinned->SetPrivateDataInterface(simqvfr::mvs::kMvrInstancedTwinGuid, twins[0].Get());
            lmu::mvr_twins_changed();
            lmu::mvr_use_instanced(true);
            lmu::MvrPassView eyeOnly = moved, focusOnly = moved;
            eyeOnly.remap[1] = 10;     // the focus view's triangle off screen
            focusOnly.remap[1] = -10;  // the focus view's back from the eye's off-screen one
            const D3D11_RECT whole = {0, 0, static_cast<LONG>(W), static_cast<LONG>(H)};
            clip_case("instancing, eye view", eyeOnly, games[0].Get(), scissorOff.Get(), nullptr, false, eyeOwn,
                      eyeDrawn);
            clip_case("instancing, focus view", focusOnly, games[1].Get(), scissorOff.Get(), nullptr, false, focusOwn,
                      focusDrawn);
            clip_case("instancing, eye view, game scissor on", eyeOnly, games[0].Get(), scissorOn.Get(), &whole, false,
                      eyeOwn, eyeDrawn);
            // An indirect draw: instancing can't double it, the game's own shader draws it into the eye alone.
            drawIndirect = true;
            clip_case("instancing, eye view, DrawInstancedIndirect", eyeOnly, games[0].Get(), scissorOff.Get(), nullptr,
                      false, eyeOwn, eyeDrawn);
            // Single-pass stereo (the stand-in), instancing only its fallback: the indirect draw's twin draws its view.
            lmu::mvr_use_instanced(false, true);
            clip_case("single-pass stereo, eye view, DrawInstancedIndirect", moved, twinned.Get(), scissorOff.Get(),
                      nullptr, false, eyeOwn, eyeDrawn);
            clip_case("single-pass stereo, focus view, DrawInstancedIndirect", moved, focusTwinned.Get(),
                      scissorOff.Get(), nullptr, false, focusOwn, focusDrawn);
            drawIndirect = false;
            lmu::mvr_use_instanced(false, false);
        }
    }

    {  // The same game state over frames: its twin made once, found again in its private data after the frame's end.
        const lmu::MvrPassStats s0 = lmu::mvr_pass_stats();
        for (unsigned long long f = 1001; f <= 1003; ++f) {
            std::vector<uint8_t> before, after;
            overlay(moved, twinned.Get(), scissorOff.Get(), nullptr, false, before, after, "repeated state");
            lmu::mvr_frame_end(f);
        }
        const lmu::MvrPassStats s1 = lmu::mvr_pass_stats();
        std::snprintf(what, sizeof(what),
                      "lmu gate view_clip twins: made=%llu then %llu over 3 frames, clipped +%llu -> %s",
                      static_cast<unsigned long long>(s0.clipTwins), static_cast<unsigned long long>(s1.clipTwins),
                      static_cast<unsigned long long>(s1.clippedDraws - s0.clippedDraws),
                      s0.clipTwins > 0 && s1.clipTwins == s0.clipTwins && s1.clippedDraws - s0.clippedDraws == 3
                          ? "PASS"
                          : "CHECK (a twin made again for a state that has one)");
        check(s0.clipTwins > 0 && s1.clipTwins == s0.clipTwins && s1.clippedDraws - s0.clippedDraws == 3, what);
    }

    {  // No jitter: nothing armed, nothing clipped (the draws as before).
        const uint64_t clippedBefore = lmu::mvr_pass_stats().clippedDraws;
        std::vector<uint8_t> before, after;
        overlay(view, twinned.Get(), scissorOff.Get(), nullptr, false, before, after, "no jitter");
        check(lmu::mvr_pass_stats().clippedDraws == clippedBefore, "no jitter: no overlay clipped (as before)");
    }
    return test_result();
}
