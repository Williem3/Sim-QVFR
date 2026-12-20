// Hardware check of the upscaler service (engine/upscale_service.h, SqvfrHost::upscale_*) outside any game, with the
// real NGX and FSR: what tests/upscale_service_test.cpp fakes. Not part of the test suite (no _test suffix): it needs
// an NVIDIA RTX GPU for DLSS (and AMD's FSR runtime DLLs beside the layer for FSR), a build with the NGX SDK (CMake:
// NGX_SDK_DIR; FFX_SDK_DIR for FSR) and nvngx_dlss.dll beside the test program or in the folder given.
//
//   sim_qvfr_tests upscale_service_check [folder with nvngx_dlss.dll] [frames]
//
// Through the host table, as a mod calls it: one eye at 512x512 (DLAA) and a focus view drawn at 256x256 upscaled to
// 512x512 (DLSS super resolution, performance), each frame the jitter asked and handed back as drawn; then the same
// with [dlss] upscaler=fsr (AMD FSR on the core's D3D12 device). Inputs: HDR colour (noise), reversed infinite depth,
// zero vectors, each at an offset in a larger texture; the output into a rectangle of a larger texture. Reported: the
// upscaler that ran, evaluations done and failed, whether the output rectangle changed and nothing outside it did, and
// the CPU time per evaluation. The session log (SIM_QVFR_LOG, default %TEMP%\sim-qvfr-upscale-service-check.log) has
// the service's lines.
#include <windows.h>
#include <d3d11.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "engine/upscale_service.h"
#include "mod_api/host_services.h"
#include "mod_api/mod.hpp"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr unsigned kTex = 600, kOut = 512, kFocus = 256, kAt = 20;

ComPtr<ID3D11Texture2D> make(ID3D11Device* d, DXGI_FORMAT f, UINT bind, const void* data, unsigned pitch) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = kTex, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = f, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = bind;
    const D3D11_SUBRESOURCE_DATA init{data, pitch, 0};
    ComPtr<ID3D11Texture2D> t;
    d->CreateTexture2D(&td, data ? &init : nullptr, &t);
    return t;
}

// How many output texels inside and outside the rect (kAt, kAt, kOut, kOut) are not 0.
void count_output(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Texture2D* out, unsigned& inside, unsigned& outside) {
    D3D11_TEXTURE2D_DESC td;
    out->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING, td.BindFlags = 0, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> s;
    inside = outside = 0;
    if (FAILED(d->CreateTexture2D(&td, nullptr, &s))) return;
    c->CopyResource(s.Get(), out);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    for (unsigned y = 0; y < kTex; ++y)
        for (unsigned x = 0; x < kTex; ++x) {
            const auto* p =
                reinterpret_cast<const uint16_t*>(static_cast<const char*>(m.pData) + y * m.RowPitch) + x * 4;
            if (!(p[0] || p[1] || p[2])) continue;
            const bool in = x >= kAt && x < kAt + kOut && y >= kAt && y < kAt + kOut;
            ++(in ? inside : outside);
        }
    c->Unmap(s.Get(), 0);
}

void run(const SqvfrHost& h, ID3D11Device* d, ID3D11DeviceContext* c, int upscaler, const wchar_t* folder, int frames) {
    namespace up = simqvfr::upscale;
    std::vector<uint16_t> colour(kTex * kTex * 4);
    std::vector<float> depth(kTex * kTex, 0.05f);
    std::vector<uint16_t> vectors(kTex * kTex * 2, 0);
    srand(7);
    for (auto& v : colour) v = DirectX::PackedVector::XMConvertFloatToHalf(static_cast<float>(rand() % 1000) / 100.0f);
    const ComPtr<ID3D11Texture2D> colourT =
        make(d, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, colour.data(), kTex * 8);
    const ComPtr<ID3D11Texture2D> depthT = make(
        d, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, depth.data(), kTex * 4);
    const ComPtr<ID3D11Texture2D> vectorsT =
        make(d, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE, vectors.data(), kTex * 4);
    const ComPtr<ID3D11Texture2D> outT[2] = {
        make(d, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, nullptr, 0),
        make(d, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, nullptr, 0)};
    simqvfr::DlssSettings s;
    s.on = true;
    s.upscaler = upscaler;
    s.focusScale = 50;
    s.folder = folder ? folder : L"";
    up::settings_changed(s);
    up::frame_ended();
    SqvfrUpscaleStart start = sqvfr::sized<SqvfrUpscaleStart>();
    start.views = 0x5;  // the left eye and its focus view
    if (!sqvfr::upscale_start(&h, d, start)) {
        check(false, upscaler ? "upscale_start with [dlss] upscaler=fsr (the log says why)"
                              : "upscale_start with [dlss] upscaler=dlss (the log says why)");
        return;
    }
    SqvfrUpscaleState st = sqvfr::sized<SqvfrUpscaleState>();
    st.view = 2;
    sqvfr::upscale_state(&h, st);
    const unsigned focusRender = sqvfr::upscale_render_size(kOut, st.renderScale);
    int done[2] = {}, failed[2] = {};
    double ms = 0;
    for (int f = 0; f < frames; ++f) {
        for (int i = 0; i < 2; ++i) {
            const int view = i ? 2 : 0;
            const unsigned r = i ? focusRender : kOut;
            SqvfrUpscaleJitter j = sqvfr::sized<SqvfrUpscaleJitter>();
            j.view = view, j.renderWidth = j.renderHeight = r, j.outputWidth = j.outputHeight = kOut;
            sqvfr::upscale_jitter(&h, j);
            SqvfrUpscaleView v = sqvfr::sized<SqvfrUpscaleView>();
            v.view = view;
            v.colour = colourT.Get();
            v.colourRect[0] = v.colourRect[1] = 10, v.colourRect[2] = v.colourRect[3] = static_cast<int32_t>(r);
            v.depth = depthT.Get();
            v.depthOrigin[0] = v.depthOrigin[1] = 30;
            v.motion = vectorsT.Get();
            v.output = outT[i].Get();
            v.outputRect[0] = v.outputRect[1] = kAt, v.outputRect[2] = v.outputRect[3] = kOut;
            v.depthTerms[1] = 0.05;
            v.jitter[0] = j.jitter[0], v.jitter[1] = j.jitter[1];
            v.fovY = 1.6f;
            const auto t0 = std::chrono::steady_clock::now();
            (sqvfr::upscale_evaluate(&h, c, v) ? done : failed)[i]++;
            ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }
        c->Flush();
        up::frame_ended();
    }
    unsigned in[2] = {}, out[2] = {};
    for (int i = 0; i < 2; ++i) count_output(d, c, outT[i].Get(), in[i], out[i]);
    std::printf(
        "%s: upscaler %d, the focus view drawn at %ux%u; eye %d done, %d failed, %u texels set, %u outside; "
        "focus %d done, %d failed, %u texels set, %u outside; %.2f ms CPU per evaluation\n",
        upscaler ? "fsr" : "dlss", st.upscaler, focusRender, focusRender, done[0], failed[0], in[0], out[0], done[1],
        failed[1], in[1], out[1], ms / (2.0 * frames));
    check(done[0] >= frames - 2 && done[1] >= frames - 2 && in[0] > kOut * kOut / 2 && in[1] > kOut * kOut / 2 &&
              out[0] == 0 && out[1] == 0,
          upscaler ? "AMD FSR through the service: both views evaluated, the output rect written, nothing outside"
                   : "DLSS through the service: DLAA and super resolution evaluated, the output rect written, nothing "
                     "outside");
    sqvfr::upscale_stop(&h, c);
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    wchar_t log[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"SIM_QVFR_LOG", log, MAX_PATH))
        SetEnvironmentVariableW(L"SIM_QVFR_LOG", temp_path(L"sim-qvfr-upscale-service-check.log").c_str());
    std::wstring folder;
    if (argc > 1) folder.assign(argv[1], argv[1] + std::strlen(argv[1]));
    const int frames = argc > 2 ? (std::max)(4, std::atoi(argv[2])) : 60;
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> c;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                 nullptr, &c))) {
        check(false, "a hardware D3D11 device");
        return test_result();
    }
    SqvfrHost h = simqvfr::mod_api::host_table();
    h.modId = "upscale-check";
    simqvfr::upscale::testing::settle_ms(0);
    run(h, d.Get(), c.Get(), 0, folder.c_str(), frames);
    run(h, d.Get(), c.Get(), 1, folder.c_str(), frames);
    return test_result();
}
