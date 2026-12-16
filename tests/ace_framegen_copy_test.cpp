// Offline check of frame generation's copy rules for ACE (probe/framegen_copy.h): the format of our copies (a typeless
// or depth source as the plain format the warp's view reads; none for a depth with stencil), how a part is copied (a
// depth-stencil source staged whole first: D3D12 copies one only whole; a multisampled one not at all), and ACE's jitter
// as the content's shift (half the reported x, the right eye's y the other way round), the same for the focus views.
#include <string>

#include "probe/framegen_copy.h"
#include "test_util.h"

namespace {

using simqvfr::focus_ngx::framegen_content_jitter;
using simqvfr::focus_ngx::framegen_copy_format;
using simqvfr::focus_ngx::framegen_copy_way;
using simqvfr::focus_ngx::FramegenCopyWay;
using simqvfr::focus_ngx::ace_framegen_mask_of;
using simqvfr::focus_ngx::ace_framegen_mask_name;
using simqvfr::focus_ngx::kAceMaskFlags;
using simqvfr::focus_ngx::kAceMaskGlass;
using simqvfr::focus_ngx::ace_glass_copies_needed;
using simqvfr::focus_ngx::ace_glass_mode_on;
using simqvfr::focus_ngx::kAceReactiveBits;

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    check(framegen_copy_format(DXGI_FORMAT_R32_TYPELESS) == DXGI_FORMAT_R32_FLOAT, "R32 typeless (ACE's depth twins) -> R32 float");
    check(framegen_copy_format(DXGI_FORMAT_D32_FLOAT) == DXGI_FORMAT_R32_FLOAT, "D32 float -> R32 float");
    check(framegen_copy_format(DXGI_FORMAT_R32_FLOAT) == DXGI_FORMAT_R32_FLOAT, "R32 float (depthResolveTarget) kept");
    check(framegen_copy_format(DXGI_FORMAT_R16G16_FLOAT) == DXGI_FORMAT_R16G16_FLOAT, "R16G16 float (velocity) kept");
    check(framegen_copy_format(DXGI_FORMAT_R8_TYPELESS) == DXGI_FORMAT_R8_UNORM &&
              framegen_copy_format(DXGI_FORMAT_R8_UNORM) == DXGI_FORMAT_R8_UNORM &&
              framegen_copy_format(DXGI_FORMAT_R8G8B8A8_TYPELESS) == DXGI_FORMAT_R8G8B8A8_UNORM,
          "a reactive (bias) mask's formats: R8 typeless -> R8 unorm, R8 unorm kept, RGBA8 typeless -> unorm");
    check(framegen_copy_format(DXGI_FORMAT_R16G16B16A16_FLOAT) == DXGI_FORMAT_R16G16B16A16_FLOAT,
          "R16G16B16A16 float (the packing's AA output) kept");
    check(framegen_copy_format(DXGI_FORMAT_R16G16_TYPELESS) == DXGI_FORMAT_R16G16_FLOAT, "R16G16 typeless -> float");
    check(framegen_copy_format(DXGI_FORMAT_R24G8_TYPELESS) == DXGI_FORMAT_UNKNOWN, "a depth with stencil: not copied");
    check(framegen_copy_format(DXGI_FORMAT_D32_FLOAT_S8X24_UINT) == DXGI_FORMAT_UNKNOWN, "D32 with stencil: not copied");

    check(framegen_copy_way(false, 1, DXGI_FORMAT_R16G16_FLOAT) == FramegenCopyWay::direct, "single-sample vectors: copied in part");
    check(framegen_copy_way(false, 1, DXGI_FORMAT_R32_FLOAT) == FramegenCopyWay::direct,
          "our resolved focus depth (not depth-stencil): copied in part");
    check(framegen_copy_way(true, 1, DXGI_FORMAT_R32_TYPELESS) == FramegenCopyWay::staged,
          "a depth-stencil twin: staged whole, then each half");
    check(framegen_copy_way(true, 4, DXGI_FORMAT_R32_TYPELESS) == FramegenCopyWay::none, "a multisampled depth: not copied");
    check(framegen_copy_way(false, 4, DXGI_FORMAT_R16G16_FLOAT) == FramegenCopyWay::none, "multisampled vectors: not copied");
    check(framegen_copy_way(true, 1, DXGI_FORMAT_R24G8_TYPELESS) == FramegenCopyWay::none, "a stencil depth: not copied");

    // ace-a test run's first hand-over: NGX's jitter -0.3750,-0.0556 -> the content's shift 0.1875,0.0556 (eye 0) and
    // 0.1875,-0.0556 (eye 1).
    const float ngx[2] = {-0.375f, -0.0556f};
    float out[2];
    framegen_content_jitter(0, ngx, out);
    check(close_to(out[0], 0.1875, 1e-6) && close_to(out[1], 0.0556, 1e-6), "left eye (and focus view 2): -x/2, -y");
    framegen_content_jitter(1, ngx, out);
    check(close_to(out[0], 0.1875, 1e-6) && close_to(out[1], -0.0556, 1e-6), "right eye (and focus view 3): -x/2, y");

    // ace_framegen_mask: what ACE hands frame generation as the pixels that don't move with its vectors.
    check(ace_framegen_mask_of(L"glass") == kAceMaskGlass && ace_framegen_mask_of(L"Flags") == kAceMaskFlags &&
              ace_framegen_mask_of(L" both") == (kAceMaskGlass | kAceMaskFlags),
          "ace_framegen_mask: glass, flags, both (any case, leading blanks)");
    check(ace_framegen_mask_of(L"") == kAceMaskFlags && ace_framegen_mask_of(nullptr) == kAceMaskFlags &&
              ace_framegen_mask_of(L"smoke") == kAceMaskFlags,
          "ace_framegen_mask: missing or unknown: flags (the default)");
    check(ace_framegen_mask_of(L"2") == kAceMaskFlags && ace_framegen_mask_of(L"3") == 3 && ace_framegen_mask_of(L"1 ; x") == 1 &&
              ace_framegen_mask_of(L"4") == kAceMaskFlags,
          "ace_framegen_mask: 1-3 as its bits, others the default");
    check(std::string(ace_framegen_mask_name(3)) == "both" && std::string(ace_framegen_mask_name(kAceMaskFlags)) == "flags" &&
              std::string(ace_framegen_mask_name(kAceMaskGlass)) == "glass",
          "ace_framegen_mask: its names for the log");

    // The glass inputs' per-frame copies only while something reads them.
    check(!ace_glass_mode_on(nullptr) && !ace_glass_mode_on(L"") && !ace_glass_mode_on(L"0") && !ace_glass_mode_on(L"warp") &&
              !ace_glass_mode_on(L"abc"),
          "glass mode: missing, 0, warp or not a number: no hold");
    check(ace_glass_mode_on(L"1") && ace_glass_mode_on(L" 2") && ace_glass_mode_on(L"hold") && ace_glass_mode_on(L"Layers"),
          "glass mode: 1, 2, hold, layers: the hold asked for");
    check(!ace_glass_copies_needed(kAceMaskFlags, false),
          "glass copies: the defaults (mask flags, glass mode 0): skipped");
    check(ace_glass_copies_needed(kAceMaskGlass, false) && ace_glass_copies_needed(kAceMaskGlass | kAceMaskFlags, false) &&
              ace_glass_copies_needed(kAceMaskFlags, true),
          "glass copies: made when the mask hands them or the glass mode holds the glass");
    check(kAceReactiveBits == 0xff, "ACE's reactive default: any flag held (0xff)");
    return test_result();
}
