// Offline check of frame generation's vectors (engine/dlss_views.h DlssRun::framegenVectors, dlss_framegen_vectors) on
// a WARP device, with Sim-QVFR's DLSS off: the module runs the eyes for these vectors alone ("vectors only": no
// upscaler, no NGX). A camera driving forward through a still world (every point 10 m away), each frame both eyes'
// passes as the game's side calls them. Checked: the eyes' slots are made once (an eye preset set, as a player's
// [dlss] eye_preset=K: the framegen3 run made them again every pass, lost their frame before and gave zero vectors);
// the vectors are the submitted frame's and not zero; they point the right way (the world streams outward from the
// centre as the car drives on: towards the frame before, a pixel right of centre was nearer the centre); the view
// centre stands still; the module never evaluates anything.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include "engine/dlss_math.h"
#include "engine/dlss_views.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

float viewMatrix[16], projectionMatrix[16];
bool matrices(int, float (&v)[16], float (&p)[16]) {
    std::memcpy(v, viewMatrix, sizeof(v));
    std::memcpy(p, projectionMatrix, sizeof(p));
    return true;
}

// LMU's projection (the ordinary depth convention, +z ahead) for tangents left, right, up, down.
void projection_for(double l, double r, double u, double dn, float (&m)[16]) {
    const double n = 0.05, fz = 20000;
    for (float& x : m)
        x = 0;
    m[0] = static_cast<float>(2 / (r - l));
    m[5] = static_cast<float>(2 / (u - dn));
    m[8] = static_cast<float>(-(r + l) / (r - l));
    m[9] = static_cast<float>(-(u + dn) / (u - dn));
    m[10] = static_cast<float>(fz / (fz - n));
    m[11] = 1;
    m[14] = static_cast<float>(-n * fz / (fz - n));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring log = temp_path(L"sim-qvfr-framegen-vectors-test.log");
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                                 &context))) {
        check(false, "a WARP device");
        return test_result();
    }
    constexpr unsigned W = 64, H = 32;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W, td.Height = H, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> resolved, depth;
    device->CreateTexture2D(&td, nullptr, &resolved);
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    device->CreateTexture2D(&td, nullptr, &depth);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT, dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> dsv;
    check(resolved && depth && SUCCEEDED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv)), "the scene's stand-ins");
    if (!dsv)
        return test_result();

    const double tan[4] = {-1.0, 1.0, 0.8, -0.8};  // left, right, up, down
    projection_for(tan[0], tan[1], tan[2], tan[3], projectionMatrix);
    // Every point 10 m away: the reversed depth (1 near) the projection's terms give at 10 m.
    const simqvfr::dlss::M4 reversed = simqvfr::dlss::reversed_depth(simqvfr::dlss::from_floats(projectionMatrix));
    const float depth10 = static_cast<float>(reversed[10] + reversed[14] / 10.0);

    simqvfr::DlssRun run;
    run.tag = "framegen vectors test";
    run.views = 0;              // Sim-QVFR's DLSS off
    run.framegenVectors = true;
    run.eyePreset = 11;         // a player's eye_preset=K (the framegen3 run's)
    run.car = false;            // no eye pose here: the vectors as made
    simqvfr::dlss_start(run);
    simqvfr::dlss_set_matrices(&matrices);
    check(simqvfr::dlss_wanted() && simqvfr::dlss_vectors_only(), "DLSS off with frame generation's vectors: vectors only");

    constexpr int kFrames = 6;
    for (int f = 0; f < kFrames; ++f) {
        // The camera drives 0.5 m a frame along +z (its world matrix inverted into the view).
        const simqvfr::dlss::M4 world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 1.2, 0.5 * f, 1};
        simqvfr::dlss::M4 v;
        simqvfr::dlss::invert(world, v);
        for (int i = 0; i < 16; ++i)
            viewMatrix[i] = static_cast<float>(v[i]);
        for (int eye = 0; eye < 2; ++eye) {
            context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, depth10, 0);
            simqvfr::DlssPass pass;
            pass.eye = eye;
            pass.eyeWidth = W, pass.eyeHeight = H;
            simqvfr::dlss_after_resolve(context.Get(), resolved.Get(), dsv.Get(), pass);
        }
        simqvfr::dlss_frame_end(static_cast<unsigned long long>(f + 1));
    }

    simqvfr::FramegenVectors fv;
    const bool have = simqvfr::dlss_framegen_vectors(0, fv);
    check(have && fv.fresh && fv.width == W && fv.height == H && fv.motion && fv.depth,
          "eye 0's vectors: the submitted frame's, at the eye's size");
    check(simqvfr::dlss_evaluations_total() == 0, "nothing evaluated (no upscaler)");
    if (have && fv.motion) {
        ComPtr<ID3D11Resource> resource;
        fv.motion->GetResource(&resource);
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = W, sd.Height = H, sd.MipLevels = sd.ArraySize = 1, sd.SampleDesc.Count = 1;
        sd.Format = DXGI_FORMAT_R16G16_FLOAT, sd.Usage = D3D11_USAGE_STAGING, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        device->CreateTexture2D(&sd, nullptr, &staging);
        context->CopyResource(staging.Get(), resource.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        std::vector<float> x(size_t(W) * H), y(size_t(W) * H);
        if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            for (unsigned r = 0; r < H; ++r) {
                const auto* row = reinterpret_cast<const DirectX::PackedVector::HALF*>(static_cast<const char*>(m.pData) +
                                                                                       size_t(r) * m.RowPitch);
                for (unsigned c = 0; c < W; ++c) {
                    x[size_t(r) * W + c] = DirectX::PackedVector::XMConvertHalfToFloat(row[2 * c]);
                    y[size_t(r) * W + c] = DirectX::PackedVector::XMConvertHalfToFloat(row[2 * c + 1]);
                }
            }
            context->Unmap(staging.Get(), 0);
        }
        double longest = 0;
        for (size_t i = 0; i < x.size(); ++i)
            longest = (std::max)(longest, std::hypot(double(x[i]), double(y[i])));
        const float rightEdge = x[size_t(H / 2) * W + (W - 4)], leftEdge = x[size_t(H / 2) * W + 3];
        const float centre = std::hypot(x[size_t(H / 2) * W + W / 2], y[size_t(H / 2) * W + W / 2]);
        std::printf("     vectors: longest %.3f px; mid row x at the left %.3f, the right %.3f; at the centre %.3f px\n",
                    longest, leftEdge, rightEdge, centre);
        check(longest > 0.5, "the vectors aren't zero (the car drove on): its frame before was kept");
        check(rightEdge < -0.1 && leftEdge > 0.1, "towards the frame before: the world streams out from the centre");
        check(centre < 0.2, "the view's centre stands still");
    }
    // The slots made once per eye: the module's log says so.
    simqvfr::dlss_shutdown();
    const std::string text = read_text(log);
    size_t made = 0;
    for (size_t at = text.find("vectors for frame generation alone"); at != std::string::npos;
         at = text.find("vectors for frame generation alone", at + 1))
        ++made;
    std::printf("     'vectors for frame generation alone' lines: %zu\n", made);
    check(made == 2, "each eye's slot made once (not again at every pass)");
    return test_result();
}
