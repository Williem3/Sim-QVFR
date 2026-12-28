// Offline check of the multi-view shader service's screen mark twins (engine/multi_view_shaders.cpp; LMU's dash digits,
// engine/screen_changes.h) on a WARP device, the car slots on ([experiment] lmu_car_vectors=1): until LMU asks for them
// (mvr_probe_screen_mark_twins: off by default, so no other game's slot twins get them) a sampling pixel shader carries
// its slot twin alone; once asked, a game pixel shader that samples a 2D texture carries its slot twin and its screen
// mark twin, with the registers it looks the mask up at (kPsScreenMarkGuid); one that only loads carries the slot twin
// alone.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "engine/multi_view_shaders.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

std::vector<uint8_t> compile(const char* source, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), "t", nullptr, nullptr, "main", target, 0, 0, &code, &errors)))
        return {};
    const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
    return std::vector<uint8_t>(p, p + code->GetBufferSize());
}

bool has(ID3D11PixelShader* ps, const GUID& guid) {
    IUnknown* u = nullptr;
    UINT size = sizeof(u);
    const bool found = SUCCEEDED(ps->GetPrivateData(guid, &size, &u)) && u;
    if (u) u->Release();
    return found;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring ini = temp_path(L"simqvfr-dash-probe-") + std::to_wstring(GetCurrentProcessId()) + L".ini";
    WritePrivateProfileStringW(L"experiment", L"lmu_car_vectors", L"1", ini.c_str());
    check(simqvfr::mvs::mvr_probe_install(ini.c_str(), true), "the probe installed (twins attached, the car slots on)");
    ComPtr<ID3D11Device> device;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, nullptr))) {
        check(false, "a WARP device");
        return test_result();
    }
    const std::vector<uint8_t> sampling = compile(
        "Texture2D a : register(t0); Texture2D b : register(t4); SamplerState s : register(s2);\n"
        "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return a.Sample(s, uv) + "
        "b.SampleLevel(s, uv * 2, 1); }",
        "ps_5_0");
    // Before LMU asks (the default; any other game): a sampling shader's slot twin, no mark twin.
    const std::vector<uint8_t> early = compile(
        "Texture2D a : register(t1); SamplerState s : register(s0);\n"
        "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return a.Sample(s, uv * 3); }",
        "ps_5_0");
    ComPtr<ID3D11PixelShader> e;
    device->CreatePixelShader(early.data(), early.size(), nullptr, &e);
    char what[300];
    std::snprintf(
        what, sizeof(what), "lmu gate dash_probe not asked: slot twin %d, mark twin %d -> %s",
        e && has(e.Get(), simqvfr::mvs::kMvrSlotTwinGuid) ? 1 : 0,
        e && has(e.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid) ? 1 : 0,
        e && has(e.Get(), simqvfr::mvs::kMvrSlotTwinGuid) && !has(e.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid)
            ? "FAIL as it must (none made)"
            : "CHECK");
    check(e && has(e.Get(), simqvfr::mvs::kMvrSlotTwinGuid) && !has(e.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid),
          what);
    simqvfr::mvs::mvr_probe_screen_mark_twins(true);  // LMU's ask (its car slots feed DLSS)
    const std::vector<uint8_t> loading = compile(
        "Texture2D a : register(t0); float4 main(float4 p : SV_Position) : SV_Target { return a.Load(int3(p.xy, 0)); }",
        "ps_5_0");
    ComPtr<ID3D11PixelShader> s, l;
    const bool made = !sampling.empty() && !loading.empty() &&
                      SUCCEEDED(device->CreatePixelShader(sampling.data(), sampling.size(), nullptr, &s)) &&
                      SUCCEEDED(device->CreatePixelShader(loading.data(), loading.size(), nullptr, &l));
    check(made, "the game's pixel shaders created as before");
    if (!made) return test_result();
    simqvfr::mvs::ScreenMarkInfo info;
    UINT size = sizeof(info);
    const bool infoOk =
        SUCCEEDED(s->GetPrivateData(simqvfr::mvs::kPsScreenMarkGuid, &size, &info)) && size == sizeof(info);
    const bool ok = has(s.Get(), simqvfr::mvs::kMvrSlotTwinGuid) &&
                    has(s.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid) && infoOk && info.registers == 0x11 &&
                    info.samplers[0] == 2 && info.samplers[4] == 2 && has(l.Get(), simqvfr::mvs::kMvrSlotTwinGuid) &&
                    !has(l.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid);
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_probe: sampling shader: slot twin %d, mark twin %d, registers 0x%x, samplers t0=s%u "
                  "t4=s%u; loading shader: slot twin %d, mark twin %d -> %s",
                  has(s.Get(), simqvfr::mvs::kMvrSlotTwinGuid) ? 1 : 0,
                  has(s.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid) ? 1 : 0, infoOk ? info.registers : 0,
                  infoOk ? info.samplers[0] : 255u, infoOk ? info.samplers[4] : 255u,
                  has(l.Get(), simqvfr::mvs::kMvrSlotTwinGuid) ? 1 : 0,
                  has(l.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid) ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, what);
    std::snprintf(what, sizeof(what), "lmu gate dash_probe control: the loading shader's mark twin %d -> %s",
                  has(l.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid) ? 1 : 0,
                  !has(l.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid) ? "FAIL as it must" : "CHECK");
    check(!has(l.Get(), simqvfr::mvs::kMvrScreenMarkTwinGuid), what);
    DeleteFileW(ini.c_str());
    return test_result();
}
