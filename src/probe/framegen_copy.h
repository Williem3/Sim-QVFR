// Frame generation's copies of ACE's vectors and depth (focus_ngx.h FramegenCopy): the pure rules, tested offline
// (tests/ace_framegen_copy_test.cpp). No D3D12 objects here.
#pragma once

#include <dxgiformat.h>

#include <cwchar>

namespace simqvfr::focus_ngx {

// The format of our copy of a texture of format `f`: a typeless one as the plain format the warp reads (its D3D11 view
// needs one); depth formats as their colour twin. DXGI_FORMAT_UNKNOWN: not copied (a depth with stencil: its planes
// can't be copied as one channel).
constexpr DXGI_FORMAT framegen_copy_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:  // (a reactive mask's)
        return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_UNKNOWN:
        return DXGI_FORMAT_UNKNOWN;
    default:
        return f;
    }
}

// How a part of a texture (one eye's half of a side-by-side one) is copied out. D3D12 copies a depth-stencil or
// multisampled resource only whole (CopyTextureRegion: no box, at 0,0), so a depth-stencil one is first copied whole
// into a stage of ours (its own format, no depth-stencil flag), each half then copied from the stage.
enum class FramegenCopyWay { direct, staged, none };
constexpr FramegenCopyWay framegen_copy_way(bool depthStencil, unsigned samples, DXGI_FORMAT f) {
    if (samples != 1 || framegen_copy_format(f) == DXGI_FORMAT_UNKNOWN)
        return FramegenCopyWay::none;
    return depthStencil ? FramegenCopyWay::staged : FramegenCopyWay::direct;
}

// ACE's jitter as the content's shift in a view's texels (games/adapter.h FramegenView::jitter: the unjittered point at
// q is drawn at q + jitter), from the jitter of the game's NGX evaluation for that eye (eye 0 left, 1 right). NGX's
// offset is the sample's, so the content moves the other way; ACE's single-pass stereo draws half the horizontal jitter
// it reports, and the right eye's vertical jitter the other way round. The focus views jitter by the same pixels as
// their eyes (the replay's patched projection): the same rule, in their own texels.
inline void framegen_content_jitter(int eye, const float (&ngx)[2], float (&out)[2]) {
    out[0] = -0.5f * ngx[0];
    out[1] = eye == 1 ? ngx[1] : -ngx[1];
}

// [experiment] ace_framegen_mask (live): what ACE hands frame generation as the pixels that don't move with its vectors.
// Bits: 1 the glass inputs (the scene before and after its translucent layers: FramegenGlass), 2 its DLSS bias mask
// post_process_flags as the reactive mask (FramegenReactive: in the framegen4 run, the dash screens, side cameras and
// mirror). "glass", "flags" (the default, also for a missing or unknown value), "both"; a number 1-3 as these bits.
// Flags by default: the glass hold (framegen_glass_mode) is off by default, so the glass inputs would go unused.
inline constexpr int kAceMaskGlass = 1, kAceMaskFlags = 2;
inline int ace_framegen_mask_of(const wchar_t* text) {
    if (!text)
        return kAceMaskFlags;
    while (*text == L' ' || *text == L'	')
        ++text;
    if (_wcsnicmp(text, L"glass", 5) == 0)
        return kAceMaskGlass;
    if (_wcsnicmp(text, L"flags", 5) == 0)
        return kAceMaskFlags;
    if (_wcsnicmp(text, L"both", 4) == 0)
        return kAceMaskGlass | kAceMaskFlags;
    if (*text >= L'1' && *text <= L'3' && (text[1] == 0 || text[1] == L' ' || text[1] == L'	' || text[1] == L';'))
        return *text - L'0';
    return kAceMaskFlags;
}
inline const char* ace_framegen_mask_name(int mask) {
    return mask == (kAceMaskGlass | kAceMaskFlags) ? "both" : mask == kAceMaskFlags ? "flags" : "glass";
}

// ACE's default reading of its bias mask (games/adapter.h FramegenView::reactiveBits; framegen_reactive_bits in the ini
// overrides it): any flag held (its dash screens, side cameras and mirror). The core's own default is the mask off.
inline constexpr int kAceReactiveBits = 0xff;

// framegen_glass_mode's text (as layer/framegen_warp.h warp_glass_mode_of reads it) asking for a glass hold: "hold",
// "layers", or a number 1 or more. Missing, "0" or "warp": no.
inline bool ace_glass_mode_on(const wchar_t* text) {
    if (!text)
        return false;
    while (*text == L' ' || *text == L'	')
        ++text;
    if (_wcsnicmp(text, L"hold", 4) == 0 || _wcsnicmp(text, L"layer", 5) == 0)
        return true;
    wchar_t* end = nullptr;
    const long v = std::wcstol(text, &end, 10);
    return end != text && v > 0;
}
// The glass inputs' per-frame copies (focus_ngx set_framegen_glass: the eyes' after ACE's DLSS, the focus views' after
// ours) only when something reads them: ace_framegen_mask hands them over (glass or both), or framegen_glass_mode asks
// for the hold. Otherwise (the defaults: flags, glass mode 0) the two copies per view a frame are skipped.
inline bool ace_glass_copies_needed(int mask, bool glassModeOn) { return (mask & kAceMaskGlass) != 0 || glassModeOn; }

}  // namespace simqvfr::focus_ngx
