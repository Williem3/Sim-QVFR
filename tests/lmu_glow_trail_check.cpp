// Hardware check of the lights' glow's trail behind other cars ([dlss] light_glow Low / High; engine/dlss_views.h
// DlssRun::glowMethod): a car driving past over a dark road at night, its tail lights on, DLAA after it as in LMU with
// MSAA off. Not part of the suite (no _test suffix): it needs an NVIDIA RTX GPU, a build with the NGX SDK and a folder
// holding nvngx_dlss.dll.
//
//   sim_qvfr_tests lmu_glow_trail_check <folder with nvngx_dlss.dll> [frames]
//
// The headset report (2026-11-28): Low and High leave a trail with the livery's colour behind other cars' tyres; Off
// none. Per case: the trail (behind the car's rear, the road it uncovered: how far the output is from the road as drawn,
// in percent of the livery's contrast with the road), the same on road the car never covered (DLAA's own error there),
// the car's own error (its livery against how it is drawn) and the tail lights' bloom kept (100% a light drawn steadily).
// SIM_QVFR_GLOW_EYE_W the eye's width (1298, LMU's periphery at 25%); SIM_QVFR_GLOW_MODES=<a|b|..> only the matching
// cases; SIM_QVFR_TRAIL_CYCLE=N the in-game diagnostic cycle (N frames a step) with its log lines.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include "engine/dlss_math.h"
#include "engine/dlss_views.h"
#include "log.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using DirectX::PackedVector::XMConvertHalfToFloat;

namespace {

ComPtr<ID3D11Device> device;
ComPtr<ID3D11DeviceContext> context;

unsigned kW = 1298, kH = 1042;
// The car: a body kCarW x kCarH texels, its tyres below it, at kCarM metres; the road at kRoadM. Tail lights at its rear
// (its left: it drives right). Brightness in the HDR scene's units, at night.
constexpr float kCarW = 64, kCarH = 22, kTyreR = 7;
constexpr double kCarM = 12, kRoadM = 25;
constexpr float kRoad = 0.03f;
constexpr float kLightR = 1.3f, kLightBright = 300;
constexpr float kThreshold = 10;
constexpr int kWindow = 11;  // a tail light's window
// Behind the car: kTrailW texels back from its rear, its body's and tyres' rows.
constexpr int kTrailW = 24;
constexpr float kCarY = 600;  // the body's top (texels)

constexpr char kSceneShader[] = R"(
cbuffer C : register(b0) {
    float4 car;    // the body: left, top, right, bottom (texels, jittered)
    float4 shift;  // x, y: the jitter's move (texels); z: the car's depth, w: the road's (reversed)
    float4 light;  // x: the tail lights' radius, y: their brightness, z: the tyres' radius, w: the road's brightness
    float4 tone;   // x: everything but the lights times this (dusk / day)
};
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
struct Out {
    float4 colour : SV_Target0;
    uint slot : SV_Target1;
    float depth : SV_Depth;
};
float hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }
Out ps(float4 pos : SV_Position) {
    // The road: fixed in the world (the camera stands still), a coarse grain.
    float2 w = pos.xy - shift.xy;
    float3 c = light.w * (0.7 + 0.6 * hash(floor(w / 3))) * float3(1, 1, 1);
    bool onCar = false;
    float2 l = pos.xy - car.xy;  // the car's own place
    float2 size = car.zw - car.xy;
    if (all(l >= 0) && all(l < size)) {  // the body: red, white stripes moving with it
        onCar = true;
        c = frac((l.x + 0.5 * l.y) / 12) < 0.3 ? float3(0.6, 0.6, 0.6) : float3(0.5, 0.04, 0.04);
    }
    float tyreY = car.w + light.z * 0.4;
    for (int k = 0; k < 2; ++k) {  // the tyres: dark, below the body's front and rear
        float tx = k == 0 ? car.x + 1.6 * light.z : car.z - 1.6 * light.z;
        if (distance(pos.xy, float2(tx, tyreY)) <= light.z) {
            onCar = true;
            c = float3(0.012, 0.012, 0.012);
        }
    }
    c *= tone.x;
    for (int j = 0; j < 2; ++j) {  // the tail lights, at the rear
        float2 at = float2(car.x + 1.5, car.y + (j == 0 ? 5 : size.y - 5));
        if (distance(pos.xy, at) <= light.x) {
            onCar = true;
            c = light.y * float3(1, 0.1, 0.1);
        }
    }
    Out o;
    o.colour = float4(c, 1);
    o.slot = onCar ? 1 : 0;
    o.depth = onCar ? shift.z : shift.w;
    return o;
}
)";

struct SceneConstants {
    float car[4], shift[4], light[4], tone[4];
};

void eye_projection(const XrFovf& fov, float (&projection)[16]) {
    const double l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight), u = std::tan(fov.angleUp),
                 dn = std::tan(fov.angleDown), n = 0.05, fz = 20000;
    for (float& m : projection)
        m = 0;
    projection[0] = static_cast<float>(2 / (r - l));
    projection[5] = static_cast<float>(2 / (u - dn));
    projection[8] = static_cast<float>(-(r + l) / (r - l));
    projection[9] = static_cast<float>(-(u + dn) / (u - dn));
    projection[10] = static_cast<float>(fz / (fz - n));
    projection[11] = 1;
    projection[14] = static_cast<float>(-n * fz / (fz - n));
}

float view[16], projection[16];
bool matrices(int, float (&v)[16], float (&p)[16]) {
    std::memcpy(v, view, sizeof(v));
    std::memcpy(p, projection, sizeof(p));
    return true;
}

struct Mode {
    const char* name;
    int glow;          // [dlss] light_glow: 0, 50, 100
    int method;        // DlssRun::glowMethod
    double knee = 1, slope = 4;
    double speed = 3;  // texels a frame
    double tone = 1;   // 1 night; above: dusk, day
    bool objects = true;  // other cars' motion in the vectors
    double exposure = 0;  // High's exposure scale instead of the default (0), or the knee's (method 1)
    int dilate = 1;       // the bias mask's reach (-1: the whole view masked)
};

struct Result {
    double trail = 0, trailOff = 0, control = 0, car = 0, bloom = 0, bloomSpread = 0;
    // The trail by rows: below the body (the tyres'), the body's away from its tail lights, the tail lights' rows.
    double tyres = 0, body = 0, lights = 0;
};

float road_at(int x, int y) {  // the road's brightness at a texel's centre, unjittered (the shader's hash, on the CPU)
    const double px = std::floor((x + 0.5) / 3), py = std::floor((y + 0.5) / 3);
    const double h = std::sin(px * 12.9898 + py * 78.233) * 43758.5453;
    return static_cast<float>(kRoad * (0.7 + 0.6 * (h - std::floor(h))));
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::printf("usage: sim_qvfr_tests lmu_glow_trail_check <folder with nvngx_dlss.dll> [frames]\n");
        return 2;
    }
    const std::wstring folder = argv[1];
    if (char eyeText[16] = {}; GetEnvironmentVariableA("SIM_QVFR_GLOW_EYE_W", eyeText, sizeof(eyeText)) && std::atoi(eyeText) >= 600) {
        kH = static_cast<unsigned>(std::lround(kH * std::atoi(eyeText) / static_cast<double>(kW)));
        kW = static_cast<unsigned>(std::atoi(eyeText));
    }
    const int frames = argc > 2 ? (std::max)(120, _wtoi(argv[2])) : 300;
    const std::wstring log = temp_path(L"sim-qvfr-lmu-glow-trail-check.log");
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());

    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        std::printf("no D3D11 hardware device\n");
        return 2;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW, td.Height = kH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> scene, other, depth, slots;
    device->CreateTexture2D(&td, nullptr, &scene);
    device->CreateTexture2D(&td, nullptr, &other);
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    device->CreateTexture2D(&td, nullptr, &depth);
    td.Format = DXGI_FORMAT_R16_UINT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    device->CreateTexture2D(&td, nullptr, &slots);
    ComPtr<ID3D11RenderTargetView> sceneRtv, otherRtv, slotsRtv;
    ComPtr<ID3D11ShaderResourceView> slotsSrv, carMotion;
    ComPtr<ID3D11DepthStencilView> dsv;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT, dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11DepthStencilState> depthAlways;
    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = TRUE, dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL, dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    device->CreateDepthStencilState(&dsd, &depthAlways);
    D3D11_BUFFER_DESC bd{sizeof(SceneConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    const bool made =
        scene && other && depth && slots && SUCCEEDED(device->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv)) &&
        SUCCEEDED(device->CreateRenderTargetView(other.Get(), nullptr, &otherRtv)) &&
        SUCCEEDED(device->CreateRenderTargetView(slots.Get(), nullptr, &slotsRtv)) &&
        SUCCEEDED(device->CreateShaderResourceView(slots.Get(), nullptr, &slotsSrv)) &&
        SUCCEEDED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
        SUCCEEDED(D3DCompile(kSceneShader, sizeof(kSceneShader) - 1, "trail_scene", nullptr, nullptr, "vs", "vs_5_0", 0, 0,
                             &vsCode, &errors)) &&
        SUCCEEDED(D3DCompile(kSceneShader, sizeof(kSceneShader) - 1, "trail_scene", nullptr, nullptr, "ps", "ps_5_0", 0, 0,
                             &psCode, &errors)) &&
        SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)) &&
        SUCCEEDED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) &&
        SUCCEEDED(device->CreateBuffer(&bd, nullptr, &constants));
    if (!made && errors)
        std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
    check(made, "the scene's targets and shaders are made");
    if (!made)
        return test_result();
    // The region about the car read back: from kTrailW + 16 behind it to 8 ahead, its rows and the tyres' and 14 below.
    const unsigned regionW = static_cast<unsigned>(kCarW) + kTrailW + 24, regionH = static_cast<unsigned>(kCarH + 2 * kTyreR) + 18;
    ComPtr<ID3D11Texture2D> staging;
    D3D11_TEXTURE2D_DESC sd{regionW, regionH, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0,
                            D3D11_CPU_ACCESS_READ};
    device->CreateTexture2D(&sd, nullptr, &staging);

    const XrFovf fov{-0.9512f, 0.8814f, 0.8290f, -0.8290f};
    const double tl = std::tan(fov.angleLeft), tr = std::tan(fov.angleRight), tu = std::tan(fov.angleUp);
    std::vector<Mode> modes = {
        {"x0.1", 100, 0, 1, 4, 3, 1, true, 0.1},
        {"x0.03", 100, 0, 1, 4, 3, 1, true, 0.03},
        {"A K0.1 s1", 100, 1, 0.1, 1},
        {"A K0.05 s1", 100, 1, 0.05, 1},
        {"A K0.1 s4", 100, 1, 0.1, 4},
        {"A K1 s4 x0.1", 100, 1, 1, 4, 3, 1, true, 0.1},
        {"A K1 s4 x0.03", 100, 1, 1, 4, 3, 1, true, 0.03},
        {"B mask everywhere", 100, 2, 1, 4, 3, 1, true, 0, -1},
        {"A K1 s4 x0.01", 100, 1, 1, 4, 3, 1, true, 0.01},
        {"A K1 s4 x0.003", 100, 1, 1, 4, 3, 1, true, 0.003},
        {"A K3 s4 x0.003", 100, 1, 3, 4, 3, 1, true, 0.003},
        {"A K10 s2 x0.003", 100, 1, 10, 2, 3, 1, true, 0.003},
        {"A K1 s1 x0.003", 100, 1, 1, 1, 3, 1, true, 0.003},
        {"A K3 s1 x0.01", 100, 1, 3, 1, 3, 1, true, 0.01},
        {"A K3 s1 x0.005", 100, 1, 3, 1, 3, 1, true, 0.005},
        // C, the adaptive glow (method 3, its defaults): night, dusk, day, fast.
        {"C adaptive", 100, 3},
        {"C adaptive fast", 100, 3, 1, 4, 7},
        {"C adaptive dusk", 100, 3, 1, 4, 3, 10},
        {"day: C adaptive", 100, 3, 1, 4, 3, 60},
        {"day: C adaptive fast", 100, 3, 1, 4, 7, 60},
        {"x1 (Off) dusk", 0, 0, 1, 4, 3, 10},
        // Daylight (everything but the lights x60: the road ~1.8, the livery 30-36, as LMU's sunlit HDR scene).
        {"day: x1 (Off)", 0, 0, 1, 4, 3, 60},
        {"day: x0.003 (High)", 100, 0, 1, 4, 3, 60},
        {"day: x0.01 (Low)", 50, 0, 1, 4, 3, 60},
        {"day: A K3 s1 x0.005", 100, 1, 3, 1, 3, 60, true, 0.005},
        {"day: A K3 s1 x0.05", 100, 1, 3, 1, 3, 60, true, 0.05},
        {"day: A K3 s1 x0.2", 100, 1, 3, 1, 3, 60, true, 0.2},
        {"day: A K3 s1 x1", 100, 1, 3, 1, 3, 60, true, 1},
        {"day: A K3 s1 x0.005 fast", 100, 1, 3, 1, 7, 60, true, 0.005},
        {"day: x0.003 (High) fast", 100, 0, 1, 4, 7, 60},
        {"day: x1 (Off) fast", 0, 0, 1, 4, 7, 60},
        {"A K3 s1 x0.05", 100, 1, 3, 1, 3, 1, true, 0.05},
        {"A K3 s1 x0.2", 100, 1, 3, 1, 3, 1, true, 0.2},
        {"A K10 s1 x0.005", 100, 1, 10, 1, 3, 1, true, 0.005},
        {"A K10 s1 x0.01", 100, 1, 10, 1, 3, 1, true, 0.01},
        {"A K3 s1 x0.01 fast", 100, 1, 3, 1, 7, 1, true, 0.01},
        {"A K3 s1 x0.01 dusk", 100, 1, 3, 1, 3, 10, true, 0.01},
        {"A K10 s1 x0.01 fast", 100, 1, 10, 1, 7, 1, true, 0.01},
        {"A K1 s4 x0.003 fast", 100, 1, 1, 4, 7, 1, true, 0.003},
        {"A K3 s4 x0.003 fast", 100, 1, 3, 4, 7, 1, true, 0.003},
        {"A K0.3 s4 x0.03", 100, 1, 0.3, 4, 3, 1, true, 0.03},
        {"A K1 s16 x0.03", 100, 1, 1, 16, 3, 1, true, 0.03},
        {"A K0.5 s8 x0.03", 100, 1, 0.5, 8, 3, 1, true, 0.03},
        {"A K2 s16 x0.02", 100, 1, 2, 16, 3, 1, true, 0.02},
        {"A K1 s4 x0.03 fast", 100, 1, 1, 4, 7, 1, true, 0.03},
        {"A K1 s4 x0.03 dusk", 100, 1, 1, 4, 3, 10, true, 0.03},
        {"A K1 s4 x0.01 fast", 100, 1, 1, 4, 7, 1, true, 0.01},
        {"x0.03 fast", 100, 0, 1, 4, 7, 1, true, 0.03},
        {"x0.01 fast", 100, 0, 1, 4, 7, 1, true, 0.01},
        {"B mask dilate 3", 100, 2, 1, 4, 3, 1, true, 0, 3},
        {"x1 (Off)", 0, 0},
        {"x0.01 (Low)", 50, 0},
        {"x0.003 (High)", 100, 0},
        {"High, no car motion", 100, 0, 1, 4, 3, 1, false},
        {"A knee 1 s4", 100, 1, 1, 4},
        {"A knee 0.5 s4", 100, 1, 0.5, 4},
        {"A knee 1 s16", 100, 1, 1, 16},
        {"A knee 0.25 s16", 100, 1, 0.25, 16},
        {"B High + mask", 100, 2},
        {"x1 (Off) fast", 0, 0, 1, 4, 7},
        {"x0.003 (High) fast", 100, 0, 1, 4, 7},
        {"A knee 1 s4 fast", 100, 1, 1, 4, 7},
        {"A knee 0.5 s4 fast", 100, 1, 0.5, 4, 7},
        {"B High + mask fast", 100, 2, 1, 4, 7},
        {"x1 (Off) dusk", 0, 0, 1, 4, 3, 10},
        {"x0.003 (High) dusk", 100, 0, 1, 4, 3, 10},
        {"A knee 1 s4 dusk", 100, 1, 1, 4, 3, 10},
        {"A knee 0.5 s4 dusk", 100, 1, 0.5, 4, 3, 10},
        {"B High + mask dusk", 100, 2, 1, 4, 3, 10},
    };
    char only[512] = {};
    GetEnvironmentVariableA("SIM_QVFR_GLOW_MODES", only, sizeof(only));
    std::vector<Result> results(modes.size());
    for (size_t mi = 0; mi < modes.size(); ++mi) {
        const Mode& mode = modes[mi];
        if (only[0]) {  // a list, separated by '|': any of them in the name
            bool match = false;
            for (const char* p = only; *p && !match;) {
                const char* end = std::strchr(p, '|');
                const std::string part(p, end ? end : p + std::strlen(p));
                match = !part.empty() && std::strstr(mode.name, part.c_str());
                p = end ? end + 1 : p + std::strlen(p);
            }
            if (!match)
                continue;
        }
        simqvfr::DlssRun run;
        run.tag = "lmu dlss";
        run.views = 2;
        run.dllFolder = folder;
        run.car = false;
        run.lightGlow = mode.glow;
        run.glowMethod = mode.method;
        run.kneeLevel = mode.knee;
        run.kneeSlope = mode.slope;
        run.biasDilate = mode.dilate;
        // SIM_QVFR_TRAIL_CYCLE=N: the in-game cycle instead (DlssRun::glowTrailCycle; its "glow trail:" lines in the log).
        if (char cycle[16] = {}; GetEnvironmentVariableA("SIM_QVFR_TRAIL_CYCLE", cycle, sizeof(cycle)))
            run.glowTrailCycle = std::atoi(cycle);
        if (mode.exposure > 0 && mode.method == 1)
            run.kneeExposure = mode.exposure;
        else if (mode.exposure > 0)
            run.glowScaleHigh = mode.exposure;
        // The car's motion in the world: right by `speed` texels a frame at its depth (where a point was: that far left).
        const double carStepM = mode.speed * (tr - tl) / kW * kCarM;
        {
            const float motion[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, static_cast<float>(-carStepM), 0, 0};
            const D3D11_BUFFER_DESC mb = {sizeof(motion), D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0,
                                          D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(motion)};
            const D3D11_SUBRESOURCE_DATA motionData = {motion, 0, 0};
            ComPtr<ID3D11Buffer> buffer;
            carMotion.Reset();
            if (SUCCEEDED(device->CreateBuffer(&mb, &motionData, &buffer)))
                device->CreateShaderResourceView(buffer.Get(), nullptr, &carMotion);
        }
        simqvfr::dlss_start(run);
        simqvfr::dlss_set_matrices(&matrices);
        for (int i = 0; i < 16; ++i)
            view[i] = i % 5 == 0 ? 1.0f : 0.0f;  // the camera at the origin, still
        double trailSum = 0, trailOffSum = 0, controlSum = 0, carSum = 0, rowSum[3] = {};
        long long trailN = 0, controlN = 0, carN = 0, rowN[3] = {};
        std::vector<double> blooms;
        const double travel = kW - kCarW - 2 * kTrailW - 120;  // the car's run before it starts again at the left
        int sinceWrap = 0;
        double lastStart = 1e9;
        for (int f = 0; f < frames; ++f) {
            const ULONGLONG start = GetTickCount64();
            XrView views[2]{};
            for (XrView& v : views) {
                v.fov = fov;
                v.pose.orientation = {0, 0, 0, 1};
            }
            simqvfr::dlss_jitter_views(views, 2);
            const double left = kTrailW + 60 + std::fmod(mode.speed * f, travel);  // unjittered, texels
            if (left < lastStart)
                sinceWrap = 0;
            lastStart = left;
            ++sinceWrap;
            for (int eye = 0; eye < 2; ++eye) {
                eye_projection(views[eye].fov, projection);
                const double jl = std::tan(views[eye].fov.angleLeft), jr = std::tan(views[eye].fov.angleRight),
                             ju = std::tan(views[eye].fov.angleUp), jd = std::tan(views[eye].fov.angleDown);
                // The jitter's move in texels: where the unjittered origin's tangent lands now.
                const double sx = (tl - jl) / (jr - jl) * kW, sy = (ju - tu) / (ju - jd) * kH;
                SceneConstants sc{};
                sc.car[0] = static_cast<float>(left + sx), sc.car[1] = static_cast<float>(kCarY + sy);
                sc.car[2] = static_cast<float>(left + kCarW + sx), sc.car[3] = static_cast<float>(kCarY + kCarH + sy);
                sc.shift[0] = static_cast<float>(sx), sc.shift[1] = static_cast<float>(sy);
                sc.shift[2] = static_cast<float>(0.05 / kCarM), sc.shift[3] = static_cast<float>(0.05 / kRoadM);
                sc.light[0] = kLightR, sc.light[1] = kLightBright, sc.light[2] = kTyreR, sc.light[3] = kRoad;
                sc.tone[0] = static_cast<float>(mode.tone);
                context->UpdateSubresource(constants.Get(), 0, nullptr, &sc, 0, 0);
                const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
                context->RSSetViewports(1, &vp);
                context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0, 0);
                const UINT zero[4] = {};
                context->ClearRenderTargetView(slotsRtv.Get(), reinterpret_cast<const float*>(zero));
                ID3D11RenderTargetView* sceneTargets[2] = {sceneRtv.Get(), slotsRtv.Get()};
                context->OMSetRenderTargets(2, sceneTargets, dsv.Get());
                context->OMSetDepthStencilState(depthAlways.Get(), 0);
                context->IASetInputLayout(nullptr);
                context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                context->VSSetShader(vs.Get(), nullptr, 0);
                context->PSSetShader(ps.Get(), nullptr, 0);
                context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
                context->Draw(3, 0);
                context->OMSetDepthStencilState(nullptr, 0);
                context->OMSetRenderTargets(1, otherRtv.GetAddressOf(), nullptr);
                simqvfr::DlssPass pass;
                pass.eye = eye;
                pass.eyeWidth = kW, pass.eyeHeight = kH;
                if (carMotion && mode.objects) {
                    pass.objectSlots = slotsSrv.Get();
                    pass.objectMotion = carMotion.Get();
                    pass.objectCount = 1;
                } else if (carMotion) {  // the slots there (the study's mask), not the motion
                    pass.objectSlots = slotsSrv.Get();
                }
                simqvfr::dlss_after_resolve(context.Get(), scene.Get(), dsv.Get(), pass);
                if (eye == 0) {
                    const int rx = static_cast<int>(std::floor(left)) - kTrailW - 16;
                    const int ry = static_cast<int>(kCarY) - 4;
                    const D3D11_BOX box{static_cast<UINT>(rx), static_cast<UINT>(ry), 0, static_cast<UINT>(rx) + regionW,
                                        static_cast<UINT>(ry) + regionH, 1};
                    context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, scene.Get(), 0, &box);
                    D3D11_MAPPED_SUBRESOURCE m;
                    if (f >= frames / 4 && sinceWrap > 20 && SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                        const auto at = [&](int x, int y, int ch) {
                            const auto* row = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(m.pData) +
                                                                                (y - ry) * m.RowPitch);
                            return static_cast<double>(XMConvertHalfToFloat(row[(x - rx) * 4 + ch]));
                        };
                        const double tone = mode.tone;
                        // The livery's contrast with the road (its red and its white, on average).
                        const double contrast = tone * 0.55;
                        const int rear = static_cast<int>(std::ceil(left)), front = static_cast<int>(std::floor(left + kCarW));
                        const int top = static_cast<int>(kCarY), bottom = static_cast<int>(kCarY + kCarH + kTyreR * 1.4);
                        for (int y = top; y < bottom; ++y)
                            for (int x = rear - kTrailW; x < rear - 1; ++x) {  // the road the car uncovered
                                double e = 0;
                                for (int ch = 0; ch < 3; ++ch) {
                                    const double dv = at(x, y, ch) - tone * road_at(x, y);
                                    e += dv * dv;
                                }
                                e = std::sqrt(e) / contrast;
                                trailSum += e, ++trailN;
                                const int ly = y - top, lightLow = static_cast<int>(kCarH) - 5;
                                const int kind = ly >= static_cast<int>(kCarH)                              ? 0
                                                 : std::abs(ly - 5) <= 3 || std::abs(ly - lightLow) <= 3 ? 2
                                                                                                          : 1;
                                rowSum[kind] += e, ++rowN[kind];
                                trailOffSum += e > 0.25 ? 1 : 0;
                            }
                        for (int y = bottom + 4; y < ry + static_cast<int>(regionH); ++y)
                            for (int x = rear - kTrailW; x < rear - 1; ++x) {  // road never covered (DLAA's own error)
                                double e = 0;
                                for (int ch = 0; ch < 3; ++ch) {
                                    const double dv = at(x, y, ch) - tone * road_at(x, y);
                                    e += dv * dv;
                                }
                                controlSum += std::sqrt(e) / contrast, ++controlN;
                            }
                        for (int y = top + 3; y < top + static_cast<int>(kCarH) - 3; ++y)
                            for (int x = rear + 6; x < front - 3; ++x) {  // the car's livery, away from its lights
                                const double lx = x + 0.5 - left, ly = y + 0.5 - kCarY;
                                const bool stripe = std::fmod(lx + 0.5 * ly, 12.0) / 12 < 0.3;
                                const double truth[3] = {stripe ? 0.6 : 0.5, stripe ? 0.6 : 0.04, stripe ? 0.6 : 0.04};
                                double e = 0;
                                for (int ch = 0; ch < 3; ++ch) {
                                    const double dv = at(x, y, ch) - tone * truth[ch];
                                    e += dv * dv;
                                }
                                carSum += std::sqrt(e) / contrast, ++carN;
                            }
                        double bloom = 0;  // the tail lights' bloom (red over the threshold), both windows
                        for (int j = 0; j < 2; ++j) {
                            const int cx = static_cast<int>(std::floor(left + 1.5)),
                                      cy = static_cast<int>(std::floor(kCarY + (j == 0 ? 5 : kCarH - 5)));
                            for (int y = cy - kWindow / 2; y <= cy + kWindow / 2; ++y)
                                for (int x = cx - kWindow / 2; x <= cx + kWindow / 2; ++x)
                                    if (x >= rx && x < rx + static_cast<int>(regionW))
                                        bloom += (std::max)(0.0, at(x, y, 0) - kThreshold);
                        }
                        blooms.push_back(bloom);
                        context->Unmap(staging.Get(), 0);
                    }
                }
            }
            simqvfr::dlss_frame_end(static_cast<unsigned long long>(f + 1));
            const ULONGLONG spent = GetTickCount64() - start;
            if (spent < 11)
                Sleep(static_cast<DWORD>(11 - spent));
        }
        const double lastBrightness = simqvfr::dlss_glow_scene_brightness();
        simqvfr::dlss_shutdown();
        Result& r = results[mi];
        r.trail = trailN ? 100 * trailSum / trailN : 0;
        r.trailOff = trailN ? 100 * trailOffSum / trailN : 0;
        r.control = controlN ? 100 * controlSum / controlN : 0;
        r.car = carN ? 100 * carSum / carN : 0;
        r.tyres = rowN[0] ? 100 * rowSum[0] / rowN[0] : 0;
        r.body = rowN[1] ? 100 * rowSum[1] / rowN[1] : 0;
        r.lights = rowN[2] ? 100 * rowSum[2] / rowN[2] : 0;
        double mean = 0, var = 0;
        for (double b : blooms)
            mean += b;
        mean /= (std::max)(static_cast<size_t>(1), blooms.size());
        for (double b : blooms)
            var += (b - mean) * (b - mean);
        var /= (std::max)(static_cast<size_t>(1), blooms.size());
        const double truth = 2 * 3.14159265 * kLightR * kLightR * (kLightBright - kThreshold);
        r.bloom = 100 * mean / truth;
        r.bloomSpread = mean > 0 ? std::sqrt(var) / mean : 0;
        if (mode.method == 3)
            std::printf("     (the meter's brightness %.4f at the end)\n", lastBrightness);
        std::printf("     %-22s trail %6.1f%% (tyres' rows %5.1f%%, body's %5.1f%%, tail lights' %6.1f%%), road never "
                    "covered %4.1f%%, the car %5.1f%%, tail lights' bloom %4.0f%% / strobe %4.2f\n",
                    mode.name, r.trail, r.tyres, r.body, r.lights, r.control, r.car, r.bloom, r.bloomSpread);
        std::fflush(stdout);
    }
    std::printf("\n     trail: behind the car's rear, the output against the road as drawn (%% of the livery's contrast); "
                "bloom: 100%% a light drawn steadily\n");
    const auto by = [&](const char* name) -> const Result* {
        for (size_t mi = 0; mi < modes.size(); ++mi)
            if (std::strcmp(modes[mi].name, name) == 0)
                return &results[mi];
        return nullptr;
    };
    if (!only[0]) {
        const Result *off = by("x1 (Off)"), *high = by("x0.003 (High)");
        check(off && high && high->trail > off->trail, "High leaves more of a trail behind the car than Off (the report)");
    }
    return test_result();
}
