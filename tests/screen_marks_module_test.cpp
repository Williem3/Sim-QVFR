// Offline check of the screens' change marks inside the DLSS views module (engine/dlss_views.h DlssPass::objectMarkBit)
// on a WARP device, NGX replaced by its fake (ngx_dlss.h fake_for_tests): an eye pass whose object slot words carry the
// mark bit over part of an object's surface, both DLSS and frame generation's vectors on. What DLSS is handed points far
// off the view exactly at the marked words; frame generation's vectors there keep the true motion; without the mark bit
// (DlssPass::objectMarkBit 0, as before) DLSS gets the true vectors everywhere.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include "engine/dlss_math.h"
#include "engine/dlss_views.h"
#include "engine/screen_changes.h"
#include "engine/ngx_dlss.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

float viewMatrix[16], projectionMatrix[16];
bool matrices(int, float (&v)[16], float (&p)[16]) {
    std::memcpy(v, viewMatrix, sizeof(v));
    std::memcpy(p, projectionMatrix, sizeof(p));
    return true;
}

ComPtr<ID3D11Texture2D> handed;  // the vectors DLSS was handed last (a copy)
unsigned evaluations = 0;
void fake_dlss(ID3D11DeviceContext* context, const simqvfr::ngx::Evaluation& e) {
    ++evaluations;
    if (!e.vectors) return;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    ComPtr<ID3D11Texture2D> v;
    e.vectors->QueryInterface(IID_PPV_ARGS(&v));
    D3D11_TEXTURE2D_DESC d{};
    v->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ, d.MiscFlags = 0;
    handed.Reset();
    device->CreateTexture2D(&d, nullptr, &handed);
    if (handed) context->CopyResource(handed.Get(), v.Get());
}

std::vector<float> read_rg16f(ID3D11DeviceContext* context, ID3D11Texture2D* staging, unsigned w, unsigned h) {
    std::vector<float> out(size_t(w) * h * 2);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (!staging || FAILED(context->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return {};
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w * 2; ++x)
            out[size_t(y) * w * 2 + x] = DirectX::PackedVector::XMConvertHalfToFloat(
                reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch)[x]);
    context->Unmap(staging, 0);
    return out;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring log = temp_path(L"sim-qvfr-screen-marks-module-test.log");
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "a WARP device");
        return test_result();
    }
    constexpr unsigned W = 64, H = 32;
    char what[260];
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W, td.Height = H, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> resolved, depth, slots;
    device->CreateTexture2D(&td, nullptr, &resolved);
    // A camera driving forward through a world 10 m away (its vectors stream out from the centre, a few pixels).
    {
        const double n = 0.05, fz = 20000, l = -1, r = 1, u = 0.8, dn = -0.8;
        for (float& x : projectionMatrix) x = 0;
        projectionMatrix[0] = static_cast<float>(2 / (r - l));
        projectionMatrix[5] = static_cast<float>(2 / (u - dn));
        projectionMatrix[10] = static_cast<float>(fz / (fz - n));
        projectionMatrix[11] = 1;
        projectionMatrix[14] = static_cast<float>(-n * fz / (fz - n));
    }
    const simqvfr::dlss::M4 reversed = simqvfr::dlss::reversed_depth(simqvfr::dlss::from_floats(projectionMatrix));
    std::vector<float> depthData(size_t(W) * H, static_cast<float>(reversed[10] + reversed[14] / 10.0));
    std::vector<uint32_t> slotData(size_t(W) * H);
    // The object's surface over columns 30-62; its words marked (a screen's change) over 40-59 x 4-27.
    const auto in_live = [](unsigned c, unsigned r) { return c >= 40 && c < 60 && r >= 4 && r < 28; };
    for (unsigned r = 0; r < H; ++r)
        for (unsigned c = 0; c < W; ++c)
            slotData[size_t(r) * W + c] = (c >= 30 && c < 62 ? 1u : 0u) | (in_live(c, r) ? simqvfr::kSlotWordMark : 0u);
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA di{depthData.data(), W * 4, 0};
    device->CreateTexture2D(&td, &di, &depth);
    td.Format = DXGI_FORMAT_R32_UINT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA si{slotData.data(), W * 4, 0};
    device->CreateTexture2D(&td, &si, &slots);
    ComPtr<ID3D11ShaderResourceView> slotSrv, motionSrv;
    ComPtr<ID3D11Buffer> motionBuffer;
    device->CreateShaderResourceView(slots.Get(), nullptr, &slotSrv);
    {
        const float motion[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};  // the object moves with the world
        D3D11_BUFFER_DESC bd{
            sizeof(motion), D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
            sizeof(motion)};
        const D3D11_SUBRESOURCE_DATA mi{motion, 0, 0};
        device->CreateBuffer(&bd, &mi, &motionBuffer);
        device->CreateShaderResourceView(motionBuffer.Get(), nullptr, &motionSrv);
    }
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT, dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> dsv;
    device->CreateDepthStencilView(depth.Get(), &dd, &dsv);
    check(resolved && depth && slotSrv && motionSrv && dsv, "the scene's stand-ins, slots, motion");

    simqvfr::ngx::fake_for_tests(&fake_dlss);
    simqvfr::DlssRun run;
    run.tag = "screen marks module test";
    run.views = 2;  // DLAA on the eyes (the fake)
    run.framegenVectors = true;
    run.car = false;
    simqvfr::dlss_start(run);
    simqvfr::dlss_set_matrices(&matrices);
    // `flags`: the mark bit handed over or not.
    const auto frames = [&](int count, bool flags, int& frame) {
        for (int f = 0; f < count; ++f, ++frame) {
            const simqvfr::dlss::M4 world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 1.2, 0.5 * frame, 1};
            simqvfr::dlss::M4 v;
            simqvfr::dlss::invert(world, v);
            for (int i = 0; i < 16; ++i) viewMatrix[i] = static_cast<float>(v[i]);
            simqvfr::DlssPass pass;
            pass.eye = 0;
            pass.eyeWidth = W, pass.eyeHeight = H;
            pass.objectSlots = slotSrv.Get();
            pass.objectMotion = motionSrv.Get();
            pass.objectCount = 1;
            pass.objectMarkBit = flags ? simqvfr::kSlotWordMark : 0;
            simqvfr::dlss_after_resolve(context.Get(), resolved.Get(), dsv.Get(), pass);
            simqvfr::dlss_frame_end(static_cast<unsigned long long>(frame + 1));
        }
    };
    const float farX = simqvfr::screen_far_vector(W);
    const auto far_count = [&](const std::vector<float>& v, unsigned w, unsigned h, unsigned& inside, unsigned& outside,
                               double& longestTrue) {
        inside = outside = 0;
        longestTrue = 0;
        for (unsigned r = 0; r < h; ++r)
            for (unsigned c = 0; c < w; ++c) {
                const float x = v[(size_t(r) * w + c) * 2], y = v[(size_t(r) * w + c) * 2 + 1];
                const bool isFar = std::fabs(x - farX) < 0.5f;
                (in_live(c, r) ? inside : outside) += isFar ? 1 : 0;
                if (!isFar) longestTrue = (std::max)(longestTrue, std::hypot(double(x), double(y)));
            }
    };
    int frame = 0;
    frames(4, true, frame);
    const unsigned liveAll = 20 * 24;
    unsigned inside = 0, outside = 0;
    double longest = 0;
    const std::vector<float> got = read_rg16f(context.Get(), handed.Get(), W, H);
    far_count(got, W, H, inside, outside, longest);
    std::snprintf(what, sizeof(what),
                  "screen changes gate module dlss: far=%u/%u at the marked words, %u elsewhere, %u evaluations -> %s",
                  inside, liveAll, outside, evaluations,
                  !got.empty() && inside == liveAll && outside == 0 && evaluations >= 4 ? "PASS" : "CHECK");
    check(!got.empty() && inside == liveAll && outside == 0 && evaluations >= 4, what);
    // Frame generation's vectors of the same frame: the true motion there.
    simqvfr::FramegenVectors fv;
    unsigned fgFar = 0, fgOther = 0;
    double fgLongest = 0;
    bool fgHave = simqvfr::dlss_framegen_vectors(0, fv) && fv.motion && fv.width == W && fv.height == H;
    if (fgHave) {
        ComPtr<ID3D11Resource> r;
        fv.motion->GetResource(&r);
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = W, sd.Height = H, sd.MipLevels = sd.ArraySize = 1, sd.SampleDesc.Count = 1;
        sd.Format = DXGI_FORMAT_R16G16_FLOAT, sd.Usage = D3D11_USAGE_STAGING, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        device->CreateTexture2D(&sd, nullptr, &staging);
        context->CopyResource(staging.Get(), r.Get());
        const std::vector<float> fg = read_rg16f(context.Get(), staging.Get(), W, H);
        far_count(fg, W, H, fgFar, fgOther, fgLongest);
        fgHave = !fg.empty();
    }
    std::snprintf(
        what, sizeof(what),
        "screen changes gate module framegen: far=%u at the marked words, %u elsewhere, longest true %.2f px -> %s",
        fgFar, fgOther, fgLongest, fgHave && fgFar == 0 && fgOther == 0 && fgLongest > 0.1 ? "PASS" : "CHECK");
    check(fgHave && fgFar == 0 && fgOther == 0 && fgLongest > 0.1, what);
    // The flags left out: DLSS gets the true vectors (as before).
    frames(2, false, frame);
    const std::vector<float> plain = read_rg16f(context.Get(), handed.Get(), W, H);
    far_count(plain, W, H, inside, outside, longest);
    std::snprintf(what, sizeof(what), "screen changes gate module control: no mark bit: far=%u -> %s", inside + outside,
                  !plain.empty() && inside + outside == 0 ? "FAIL as it must (as before)" : "CHECK");
    check(!plain.empty() && inside + outside == 0 && longest > 0.1, what);
    simqvfr::dlss_shutdown();
    simqvfr::ngx::fake_for_tests(nullptr);
    return test_result();
}
