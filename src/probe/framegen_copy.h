// Frame generation's copies of ACE's vectors and depth (focus_ngx.h FramegenCopy): the pure rules, tested offline
// (tests/ace_framegen_copy_test.cpp). No D3D12 objects here.
#pragma once

#include <dxgiformat.h>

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

}  // namespace simqvfr::focus_ngx
