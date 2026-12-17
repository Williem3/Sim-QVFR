// Offline check of the focus shadow's jitter (kShadowShader mode 1, games/ace/replay_shaders.h) on a WARP device. ACE's
// deferredShadows inverseViewProjection is its jittered one; the focus views' depth is drawn with the same pixels' worth
// of jitter, a box x eye size / focus size share of it in the eye's NDC. Mode 1 must leave the remapped matrix with that
// share (ACE's whole jitter, kept, slid the shadow against the depth each frame: focus shadows flickered with DLSS); mode 2
// keeps ACE's jitter, as before; with no jitter (MSAA) both give the same. Built from a rotated, translated camera with
// off-axis projections per eye, with ACE 0.9's and 0.10's normals layouts.
#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

#include "games/ace/replay_shaders.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

using simqvfr::replay_detail::kShadowShader;

constexpr UINT kRows = 256;  // kShadowShader's rows (float4 each)
constexpr UINT kBufferBytes = kRows * 16;
constexpr UINT kParamCount = 12;  // replay_focus.cpp's root constants for it
constexpr double kEyeWidth = 864, kEyeHeight = 694;
constexpr double kFocusWidth = 1382, kFocusHeight = 1110;
constexpr double kBox = 0.25, kBoxY = 0.25;
constexpr double kTolerance = 2e-6;  // float rounding on columns of size ~1

struct Vec4 {
    double x, y, z, w;
};

Vec4 add(Vec4 a, Vec4 b, double s) {
    return {a.x + s * b.x, a.y + s * b.y, a.z + s * b.z, a.w + s * b.w};
}

// One eye's projection, as ACE's (sx, sy scales, cx, cy the off-axis centre, cx/cy + jitter when jittered), reverse-Z.
struct Projection {
    double sx, sy, cx, cy;
};
constexpr double kNearTerm = 0.1, kDepthTerm = 6.6667e-6;  // z row (0, 0, kDepthTerm, kNearTerm), w row (0, 0, 1, 0)

// The inverse projection's columns: view (x, y, z, w) from clip (X, Y, Z, W). x = (X - cx W) / sx, y likewise,
// z = W, w = (Z - kDepthTerm W) / kNearTerm.
void inverse_projection(const Projection& p, double jx, double jy, Vec4 out[4]) {
    out[0] = {1 / p.sx, 0, 0, 0};
    out[1] = {0, 1 / p.sy, 0, 0};
    out[2] = {0, 0, 0, 1 / kNearTerm};
    out[3] = {-(p.cx + jx) / p.sx, -(p.cy + jy) / p.sy, 1, -kDepthTerm / kNearTerm};
}

// World (camera-relative) from view: rotation r (rows) and translation t; inverseViewProjection's columns.
void inverse_view_projection(const double r[3][3], const double t[3], const Vec4 inv[4], Vec4 out[4]) {
    for (int c = 0; c < 4; ++c) {
        const double v[3] = {inv[c].x, inv[c].y, inv[c].z};
        double w[3];
        for (int k = 0; k < 3; ++k) w[k] = r[k][0] * v[0] + r[k][1] * v[1] + r[k][2] * v[2] + t[k] * inv[c].w;
        out[c] = {w[0], w[1], w[2], inv[c].w};
    }
}

void put(float* rows, UINT row, Vec4 v) {
    rows[row * 4 + 0] = static_cast<float>(v.x);
    rows[row * 4 + 1] = static_cast<float>(v.y);
    rows[row * 4 + 2] = static_cast<float>(v.z);
    rows[row * 4 + 3] = static_cast<float>(v.w);
}

bool column_close(const float* rows, UINT row, Vec4 want, double& worst) {
    const double d[4] = {rows[row * 4] - want.x, rows[row * 4 + 1] - want.y, rows[row * 4 + 2] - want.z,
                         rows[row * 4 + 3] - want.w};
    worst = 0;
    for (double e : d) worst = std::fmax(worst, std::fabs(e));
    return worst <= kTolerance;
}

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12Resource> normals, shadow, output, readback;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0;
};

ComPtr<ID3D12Resource> make_buffer(ID3D12Device* device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags,
                                   D3D12_RESOURCE_STATES state) {
    const D3D12_HEAP_PROPERTIES heap{type};
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0,    kBufferBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  flags};
    ComPtr<ID3D12Resource> buffer;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer));
    return buffer;
}

// WARP, the root signature replay_focus.cpp gives kShadowShader (b0, b1 root CBVs, b2 12 constants, u0 root UAV).
bool make_gpu(Gpu& g) {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.device))))
        return false;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue));
    g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator));
    g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator.Get(), nullptr, IID_PPV_ARGS(&g.list));
    g.list->Close();
    g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    D3D12_ROOT_PARAMETER p[4] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].Descriptor = {1, 0};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[2].Constants = {2, 0, kParamCount};
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[3].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(
            g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root))))
        return false;
    g.normals = make_buffer(g.device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                            D3D12_RESOURCE_STATE_GENERIC_READ);
    g.shadow = make_buffer(g.device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ);
    g.output = make_buffer(g.device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.readback =
        make_buffer(g.device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    return g.normals && g.shadow && g.output && g.readback;
}

ComPtr<ID3D12PipelineState> make_pso(Gpu& g, bool ace010) {
    const D3D_SHADER_MACRO macros[] = {{"ACE_010", ace010 ? "1" : "0"}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShadowShader, sizeof(kShadowShader) - 1, "focus-shadow", macros, nullptr, "main", "cs_5_0",
                          0, 0, &code, &errors))) {
        std::printf("     %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "(no message)");
        return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pso;
    g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    return pso;
}

void upload(ID3D12Resource* buffer, const float* rows) {
    void* m = nullptr;
    if (SUCCEEDED(buffer->Map(0, nullptr, &m))) {
        std::memcpy(m, rows, kBufferBytes);
        buffer->Unmap(0, nullptr);
    }
}

// One dispatch as focus_shadow_record makes it; `out` the rows it wrote.
void run(Gpu& g, ID3D12PipelineState* pso, uint32_t mode, uint32_t eye, const float gaze[4], float* out) {
    uint32_t p[kParamCount] = {};
    const float box = static_cast<float>(kBox), boxY = static_cast<float>(kBoxY);
    const float fw = static_cast<float>(kFocusWidth), fh = static_cast<float>(kFocusHeight);
    std::memcpy(&p[0], &box, 4);
    p[1] = mode;
    p[2] = eye;
    std::memcpy(&p[3], &fw, 4);
    std::memcpy(&p[4], &fh, 4);
    std::memcpy(&p[5], &boxY, 4);
    std::memcpy(&p[8], gaze, 16);
    g.allocator->Reset();
    g.list->Reset(g.allocator.Get(), pso);
    g.list->SetComputeRootSignature(g.root.Get());
    g.list->SetComputeRootConstantBufferView(0, g.normals->GetGPUVirtualAddress());
    g.list->SetComputeRootConstantBufferView(1, g.shadow->GetGPUVirtualAddress());
    g.list->SetComputeRoot32BitConstants(2, kParamCount, p, 0);
    g.list->SetComputeRootUnorderedAccessView(3, g.output->GetGPUVirtualAddress());
    g.list->Dispatch(4, 1, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {g.output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    g.list->ResourceBarrier(1, &b);
    g.list->CopyResource(g.readback.Get(), g.output.Get());
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g.list->ResourceBarrier(1, &b);
    g.list->Close();
    ID3D12CommandList* lists[] = {g.list.Get()};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence.Get(), ++g.fenceValue);
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g.fence->SetEventOnCompletion(g.fenceValue, event);
    WaitForSingleObject(event, 10000);
    CloseHandle(event);
    void* m = nullptr;
    const D3D12_RANGE all{0, kBufferBytes};
    if (SUCCEEDED(g.readback->Map(0, &all, &m))) {
        std::memcpy(out, m, kBufferBytes);
        g.readback->Unmap(0, nullptr);
    } else {
        std::memset(out, 0, kBufferBytes);
    }
}

// One ACE layout, one jitter: each eye's mode 1 and mode 2 against the matrices worked out here.
void check_layout(Gpu& g, ID3D12PipelineState* pso, bool ace010, double jitterX, double jitterY) {
    char what[200];
    const Projection eyes[2] = {{1.02, 1.28, 0.137, -0.041}, {1.02, 1.28, -0.152, -0.038}};
    const double yaw = 0.6, pitch = -0.2;  // a camera looking off-axis: R = yaw x pitch
    const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
    const double rotation[3][3] = {{cy, sy * sp, sy * cp}, {0, cp, -sp}, {-sy, cy * sp, cy * cp}};
    const double translation[3] = {0.031, -0.012, 0.045};  // camera-relative (ACE's: ~5 cm)
    const float gaze[4] = {0.05f, -0.03f, -0.04f, 0.02f};

    float normals[kRows * 4] = {};
    const UINT leftInv = ace010 ? 16 : 4, rightInv = ace010 ? 20 : 12;
    for (int e = 0; e < 2; ++e) {
        Vec4 inv[4];
        inverse_projection(eyes[e], 0, 0, inv);  // the normals' carry no jitter
        for (UINT c = 0; c < 4; ++c) put(normals, (e == 0 ? leftInv : rightInv) + c, inv[c]);
    }
    const double w = kEyeWidth, h = kEyeHeight;
    if (ace010) {
        put(normals, 32, {2 * w, h, 1 / (2 * w), 1 / h});
        put(normals, 33, {0, w, 2 * w, 2 * w});
    } else {
        put(normals, 16, {2 * w, h, 1 / (2 * w), 1 / h});
        put(normals, 17, {0, 0, w, 1 / w});
    }
    upload(g.normals.Get(), normals);

    const char* layout = ace010 ? "0.10" : "0.9";
    for (uint32_t e = 0; e < 2; ++e) {
        Vec4 invJ[4], invU[4], m[4], mu[4];
        inverse_projection(eyes[e], jitterX, jitterY, invJ);
        inverse_projection(eyes[e], 0, 0, invU);
        inverse_view_projection(rotation, translation, invJ, m);
        inverse_view_projection(rotation, translation, invU, mu);
        float shadow[kRows * 4] = {};
        for (UINT c = 0; c < 4; ++c) put(shadow, c, m[c]);
        for (UINT r = 4; r < kRows; ++r) put(shadow, r, {r * 0.5, r * -0.25, 1.0 / r, r * 2.0});
        upload(g.shadow.Get(), shadow);

        const double ox = -eyes[e].cx - gaze[e * 2], oy = -eyes[e].cy - gaze[e * 2 + 1];
        const double focusShareX = kBox * kEyeWidth / kFocusWidth, focusShareY = kBoxY * kEyeHeight / kFocusHeight;
        // the focus views' jitter: the unjittered matrix remapped, less the focus depth's share of J
        const Vec4 fixed =
            add(add(add(add(mu[3], m[0], -ox), m[1], -oy), m[0], -focusShareX * jitterX), m[1], -focusShareY * jitterY);
        const Vec4 kept = add(add(m[3], m[0], -ox), m[1], -oy);  // ACE's jitter, as before

        float out[kRows * 4];
        double worst = 0;
        run(g, pso, 1, e, gaze, out);
        const bool focusJitter = column_close(out, 3, fixed, worst);
        std::snprintf(what, sizeof(what), "%s eye %u mode 1, J (%.2g, %.2g): column 3 has the focus jitter (off %.2g)",
                      layout, e, jitterX, jitterY, worst);
        check(focusJitter, what);
        double worst0 = 0, worst1 = 0;
        const bool scaled =
            column_close(out, 0, {kBox * m[0].x, kBox * m[0].y, kBox * m[0].z, kBox * m[0].w}, worst0) &&
            column_close(out, 1, {kBoxY * m[1].x, kBoxY * m[1].y, kBoxY * m[1].z, kBoxY * m[1].w}, worst1);
        const bool untouched = std::memcmp(out + 2 * 4, shadow + 2 * 4, 16) == 0 &&
                               std::memcmp(out + 4 * 4, shadow + 4 * 4, (kRows - 4) * 16) == 0;
        std::snprintf(what, sizeof(what), "%s eye %u mode 1: columns 0 / 1 scaled by the box, the other rows ACE's",
                      layout, e);
        check(scaled && untouched, what);

        run(g, pso, 2, e, gaze, out);
        const bool aceJitter = column_close(out, 3, kept, worst);
        std::snprintf(what, sizeof(what), "%s eye %u mode 2: column 3 keeps ACE's jitter (off %.2g)", layout, e, worst);
        check(aceJitter, what);
    }
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    Gpu g;
    if (!make_gpu(g)) {
        std::puts("no WARP D3D12 device");
        return 2;
    }
    // DLSS's jitter: half an eye pixel each way (the dumps' J was ~(-0.29, -0.48) e-3, a quarter of a pixel); MSAA: none.
    const double halfPixelX = 1 / kEyeWidth, halfPixelY = 1 / kEyeHeight;
    for (bool ace010 : {false, true}) {
        const ComPtr<ID3D12PipelineState> pso = make_pso(g, ace010);
        check(pso != nullptr, ace010 ? "kShadowShader compiles with ACE 0.10's layout"
                                     : "kShadowShader compiles with ACE 0.9's layout");
        if (!pso) continue;
        check_layout(g, pso.Get(), ace010, -halfPixelX, halfPixelY);
        check_layout(g, pso.Get(), ace010, 0, 0);
    }
    return test_result();
}
