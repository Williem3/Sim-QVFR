// Offline check of the focus store (engine/focus_store_logic.h): where d3d12_multiview.cpp finds a room texture's focus
// views. A room's layout gives the subresource indices and views the code used before it asked (slice 1 of a two-slice
// array, D3D12's numbering) for every mip, sample count, format and depth flag; a one-slice layout gives plain 2D views
// of slice 0. Each rung prints its verdict line and a control.
#include <cstdio>
#include <cstring>
#include <string>

#include "engine/d3d12_multiview_logic.h"
#include "engine/focus_store_logic.h"
#include "test_util.h"

namespace mv = simqvfr::mv12;

namespace {

std::string verdict(bool pass, const char* what) {
    return pass ? "PASS" : std::string("CHECK (") + what + ")";
}
const char* control_verdict(bool controlHolds) {
    return controlHolds ? "PASS (CHECK: the control should fail)" : "FAIL as it must";
}
template <typename T>
bool same_bytes(const T& a, const T& b) {
    return std::memcmp(&a, &b, sizeof(T)) == 0;
}

// The views make_views made of slice 1 before it asked the store (its literal descs, copied here).
D3D12_RENDER_TARGET_VIEW_DESC old_rtv(DXGI_FORMAT format, uint32_t samples, UINT mip) {
    D3D12_RENDER_TARGET_VIEW_DESC v{};
    v.Format = format;
    if (samples > 1) {
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
        v.Texture2DMSArray = {1, 1};
    } else {
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray = {mip, 1, 1, 0};
    }
    return v;
}
D3D12_DEPTH_STENCIL_VIEW_DESC old_dsv(DXGI_FORMAT format, uint32_t samples, UINT mip, D3D12_DSV_FLAGS flags) {
    D3D12_DEPTH_STENCIL_VIEW_DESC v{};
    v.Format = format;
    v.Flags = flags;
    if (samples > 1) {
        v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
        v.Texture2DMSArray = {1, 1};
    } else {
        v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray = {mip, 1, 1};
    }
    return v;
}
// The multisampled depth's slice-1 view our depth copies made (R32_FLOAT, one slice from 1).
D3D12_SHADER_RESOURCE_VIEW_DESC old_ms_srv(DXGI_FORMAT format) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = format;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2DMSArray = {1, 1};
    return v;
}

// Every mip of rooms of 1 to 14 mips: the store's index is the old subresource(mip, 1, 0, mips, 2), inside the
// texture, and past slice 0's.
void subresource_checks() {
    uint32_t checked = 0, wrong = 0;
    for (uint32_t mips = 1; mips <= 14; ++mips)
        for (uint32_t mip = 0; mip < mips; ++mip) {
            const uint32_t s = mv::focus_subresource(mv::room_focus_layout(mips), mip);
            ++checked;
            if (s != mv::subresource(mip, 1, 0, mips, 2) || s >= 2 * mips || s < mips) ++wrong;
        }
    const mv::FocusLayout plain{0, 3, 1};
    const bool plainOk = mv::focus_subresource(plain, 0) == 0 && mv::focus_subresource(plain, 2) == 2;
    const bool pass = !wrong && checked == 105 && plainOk;
    std::printf("ace gate focus-store-subresource: checked=%u wrong=%u plain=%d -> %s\n", checked, wrong,
                plainOk ? 1 : 0, verdict(pass, "an index differs from slice 1's").c_str());
    check(pass, "subresource: the store's index is slice 1's for every mip, a plain texture's its mip");
    // Control: slice 0 of a room isn't where the focus views are.
    const bool control = mv::focus_subresource({0, 4, 2}, 2) == mv::subresource(2, 1, 0, 4, 2);
    std::printf("ace gate focus-store-subresource control: slice 0 as the store=%d -> %s\n", control ? 1 : 0,
                control_verdict(control));
    check(!control, "subresource control: slice 0's index is not slice 1's");
}

// The views: equal byte for byte to the old ones for colour (typed and typeless formats), multisampled, depth (with
// and without read-only flags) at several mips.
void view_checks() {
    const DXGI_FORMAT colours[] = {DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                   DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                                   DXGI_FORMAT_R16G16_FLOAT};
    const DXGI_FORMAT depths[] = {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D24_UNORM_S8_UINT,
                                  DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
    const D3D12_DSV_FLAGS flags[] = {D3D12_DSV_FLAG_NONE, D3D12_DSV_FLAG_READ_ONLY_DEPTH,
                                     D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL};
    uint32_t checked = 0, wrong = 0;
    for (uint32_t samples : {1u, 2u, 4u, 8u})
        for (UINT mip : {0u, 1u, 5u}) {
            if (samples > 1 && mip) continue;  // (a multisampled texture has one mip)
            const mv::FocusLayout p = mv::room_focus_layout(samples > 1 ? 1 : 6);
            for (DXGI_FORMAT f : colours) {
                ++checked;
                if (!same_bytes(mv::focus_rtv(p, f, samples, mip), old_rtv(f, samples, mip))) ++wrong;
            }
            for (DXGI_FORMAT f : depths)
                for (D3D12_DSV_FLAGS fl : flags) {
                    ++checked;
                    if (!same_bytes(mv::focus_dsv(p, f, samples, mip, fl), old_dsv(f, samples, mip, fl))) ++wrong;
                }
        }
    for (DXGI_FORMAT f : {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        ++checked;
        if (!same_bytes(mv::focus_ms_srv(mv::room_focus_layout(1), f), old_ms_srv(f))) ++wrong;
    }
    std::printf("ace gate focus-store-views: checked=%u wrong=%u -> %s\n", checked, wrong,
                verdict(!wrong && checked == 86, "a view differs from slice 1's").c_str());
    check(!wrong && checked == 86, "views: the store's views of a room are the old slice-1 ones");
    // Control: a view of slice 0 (the game's layer) is not the focus views'.
    const bool control = same_bytes(mv::focus_rtv({0, 1, 2}, DXGI_FORMAT_R11G11B10_FLOAT, 1, 0),
                                    old_rtv(DXGI_FORMAT_R11G11B10_FLOAT, 1, 0));
    std::printf("ace gate focus-store-views control: slice 0's view as slice 1's=%d -> %s\n", control ? 1 : 0,
                control_verdict(control));
    check(!control, "views control: slice 0's view differs from slice 1's");
}

// A one-slice layout (a texture of the focus views' own): plain 2D views, the mip kept, the format and flags as given.
void plain_checks() {
    const mv::FocusLayout p{0, 3, 1};
    const D3D12_RENDER_TARGET_VIEW_DESC r = mv::focus_rtv(p, DXGI_FORMAT_R11G11B10_FLOAT, 1, 2);
    const D3D12_RENDER_TARGET_VIEW_DESC rm = mv::focus_rtv(p, DXGI_FORMAT_R11G11B10_FLOAT, 4, 0);
    const D3D12_DEPTH_STENCIL_VIEW_DESC d =
        mv::focus_dsv(p, DXGI_FORMAT_D32_FLOAT, 1, 1, D3D12_DSV_FLAG_READ_ONLY_DEPTH);
    const D3D12_DEPTH_STENCIL_VIEW_DESC dm = mv::focus_dsv(p, DXGI_FORMAT_D32_FLOAT, 4, 0, D3D12_DSV_FLAG_NONE);
    const D3D12_SHADER_RESOURCE_VIEW_DESC s = mv::focus_ms_srv(p, DXGI_FORMAT_R32_FLOAT);
    const bool pass = r.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && r.Texture2D.MipSlice == 2 &&
                      r.Format == DXGI_FORMAT_R11G11B10_FLOAT && rm.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS &&
                      d.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D && d.Texture2D.MipSlice == 1 &&
                      d.Flags == D3D12_DSV_FLAG_READ_ONLY_DEPTH &&
                      dm.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS &&
                      s.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS && s.Format == DXGI_FORMAT_R32_FLOAT;
    std::printf("ace gate focus-store-plain: rtv=%d/%d dsv=%d/%d srv=%d -> %s\n", static_cast<int>(r.ViewDimension),
                static_cast<int>(rm.ViewDimension), static_cast<int>(d.ViewDimension),
                static_cast<int>(dm.ViewDimension), static_cast<int>(s.ViewDimension),
                verdict(pass, "a one-slice layout's views aren't plain 2D ones").c_str());
    check(pass, "plain: a one-slice layout gets plain 2D views");
    // Control: a room's layout never gives a plain 2D view (the game's view of slice 0 would be one).
    const bool control = mv::focus_rtv(mv::room_focus_layout(3), DXGI_FORMAT_R11G11B10_FLOAT, 1, 2).ViewDimension ==
                         D3D12_RTV_DIMENSION_TEXTURE2D;
    std::printf("ace gate focus-store-plain control: a room's view plain 2D=%d -> %s\n", control ? 1 : 0,
                control_verdict(control));
    check(!control, "plain control: a room's focus view is an array view");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    subresource_checks();
    view_checks();
    plain_checks();
    return test_result();
}
