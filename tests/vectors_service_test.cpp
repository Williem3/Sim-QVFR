// Offline check of the vector helper (engine/vectors_service.h, SqvfrHost::vectors_make) through the host table on a
// WARP device. A synthetic depth image (each pixel's distance known by construction, the view at an offset rect of a
// larger texture) and two known cameras; every vector is compared with the analytic answer worked out here by plain
// pinhole geometry (not through the service's matrices): a camera that moves, one that turns, both with jitter, under
// reversed and ordinary depth terms. Then the head: with the camera fixed in the tracking space and the head's own
// motion taken out, the still world's vectors are zero; a point in the head's box moves with the head alone while the
// world outside moves with the car. Refusals (a multisampled depth, one no shader can read, api 1) with their log
// lines; the two purposes kept apart; the game's pipeline state put back. Each numeric check has a control that is
// wrong on purpose and must fail.
#include <windows.h>
#include <d3d11.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "engine/dlss_math.h"
#include "engine/vectors_service.h"
#include "engine/vectors_volumes.h"
#include "mod_api/host_services.h"
#include "mod_api/mod.hpp"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

// The ABI's layout (64-bit): the vector helper's structs as released before the volumes, then the volumes' appends.
static_assert(offsetof(SqvfrVectorsView, postProjectionBefore) == 768 && offsetof(SqvfrVectorsView, volumes) == 896,
              "the volumes are appended after the GPU cameras' fields");
static_assert(offsetof(SqvfrVectorsView, volumeCount) == 904 && offsetof(SqvfrVectorsView, volumeFlags) == 908 &&
                  offsetof(SqvfrVectorsView, volumeMaxMove) == 912 && offsetof(SqvfrVectorsView, volumeLayout) == 916 &&
                  offsetof(SqvfrVectorsView, volumeMatrices) == 920 &&
                  offsetof(SqvfrVectorsView, volumeMatricesBefore) == 928 &&
                  offsetof(SqvfrVectorsView, volumeBuffer) == 936 &&
                  offsetof(SqvfrVectorsView, volumeBufferBefore) == 944 &&
                  offsetof(SqvfrVectorsView, volumeOffset) == 952 && offsetof(SqvfrVectorsView, volumeStride) == 956 &&
                  offsetof(SqvfrVectorsView, volumeMatrixCount) == 960 &&
                  offsetof(SqvfrVectorsView, volumeReserved) == 964 &&
                  offsetof(SqvfrVectorsView, depthState) == 968 &&
                  offsetof(SqvfrVectorsView, flowColourState) == 972 &&
                  offsetof(SqvfrVectorsView, flowColour) == 976 &&
                  offsetof(SqvfrVectorsView, flowRect) == 984 &&
                  offsetof(SqvfrVectorsView, flowFlags) == 1000 &&
                  offsetof(SqvfrVectorsView, flowThresholdPx) == 1004 &&
                  offsetof(SqvfrVectorsView, flowNearM) == 1008 &&
                  offsetof(SqvfrVectorsView, flowFarM) == 1012 && sizeof(SqvfrVectorsView) == 1016,
              "SqvfrVectorsView's volume and D3D12 flow fields");
static_assert(offsetof(SqvfrVectorsOut, depthTexture) == 88 && offsetof(SqvfrVectorsOut, volumesTaken) == 96 &&
                  offsetof(SqvfrVectorsOut, volumesSkipped) == 100 &&
                  offsetof(SqvfrVectorsOut, volumesWithBefore) == 104 &&
                  offsetof(SqvfrVectorsOut, volumesPaired) == 108 && offsetof(SqvfrVectorsOut, volumesJumped) == 112 &&
                  offsetof(SqvfrVectorsOut, volumesUnpaired) == 116 &&
                  offsetof(SqvfrVectorsOut, volumesNoInverse) == 120 &&
                  offsetof(SqvfrVectorsOut, volumesLateCalls) == 124 &&
                  offsetof(SqvfrVectorsOut, volumesGeneral) == 128 &&
                  offsetof(SqvfrVectorsOut, volumesThroughParent) == 132 &&
                  offsetof(SqvfrVectorsOut, flowBackend) == 136 &&
                  offsetof(SqvfrVectorsOut, flowActive) == 140 &&
                  offsetof(SqvfrVectorsOut, flowReplacedPct) == 144 &&
                  offsetof(SqvfrVectorsOut, flowReserved) == 148 && sizeof(SqvfrVectorsOut) == 152,
              "SqvfrVectorsOut's volume and D3D12 flow counts");
static_assert(offsetof(SqvfrVectorsVolume, shape) == 4 && offsetof(SqvfrVectorsVolume, group) == 8 &&
                  offsetof(SqvfrVectorsVolume, flags) == 12 && offsetof(SqvfrVectorsVolume, centre) == 16 &&
                  offsetof(SqvfrVectorsVolume, extents) == 28 && offsetof(SqvfrVectorsVolume, axis) == 40 &&
                  offsetof(SqvfrVectorsVolume, matrix) == 52 && offsetof(SqvfrVectorsVolume, parent) == 56 &&
                  sizeof(SqvfrVectorsVolume) == 60,
              "SqvfrVectorsVolume");

namespace {

constexpr unsigned kW = 64, kH = 48;                        // the view's render size
constexpr unsigned kTexW = 80, kTexH = 60;                  // the depth texture
constexpr int kX = 8, kY = 4;                               // the view's rect in it
constexpr double kL = -1.0, kR = 1.2, kU = 0.9, kD = -0.8;  // tangents left, right, up, down (off-axis)
constexpr double kPi = 3.14159265358979323846;

// A camera: its rotation eye -> space (columns the eye's axes; the eye looks down its -z, OpenXR's) and position.
struct Cam {
    double R[3][3];
    double C[3];
};
Cam yaw_cam(double degrees, double x, double y, double z) {
    const double a = degrees * kPi / 180, c = std::cos(a), s = std::sin(a);
    return Cam{{{c, 0, s}, {0, 1, 0}, {-s, 0, c}}, {x, y, z}};
}
void mul3(const double (&a)[3][3], const double (&b)[3][3], double (&out)[3][3]) {
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) out[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
}
// Yaw about y, then pitch about the camera's x, then roll about its z (degrees).
Cam cam(double yaw, double pitch, double roll, double x, double y, double z) {
    Cam c = yaw_cam(yaw, x, y, z);
    const double p = pitch * kPi / 180, r = roll * kPi / 180;
    const double rx[3][3] = {{1, 0, 0}, {0, std::cos(p), -std::sin(p)}, {0, std::sin(p), std::cos(p)}};
    const double rz[3][3] = {{std::cos(r), -std::sin(r), 0}, {std::sin(r), std::cos(r), 0}, {0, 0, 1}};
    double t[3][3];
    mul3(c.R, rx, t);
    mul3(t, rz, c.R);
    return c;
}
// `base` turned by yaw and pitch in its own frame, at its place (a focus camera turned against its eye).
Cam turned(const Cam& base, double yaw, double pitch) {
    const Cam t = cam(yaw, pitch, 0, 0, 0, 0);
    Cam c = base;
    mul3(base.R, t.R, c.R);
    return c;
}
void quat_of(double degrees, float (&q)[4]) {  // the same yaw as a quaternion x, y, z, w
    const double a = degrees * kPi / 180;
    q[0] = 0, q[1] = static_cast<float>(std::sin(a / 2)), q[2] = 0, q[3] = static_cast<float>(std::cos(a / 2));
}
// space -> the game's view space (x right, y up, +z forward; `openxr`: -z forward, the eye's own frame), row vectors.
void view_matrix(const Cam& c, double (&m)[16], bool openxr = false) {
    const double s[3] = {1, 1, openxr ? 1.0 : -1.0};
    for (double& v : m) v = 0;
    for (int j = 0; j < 3; ++j) {
        double t = 0;
        for (int i = 0; i < 3; ++i) {
            m[i * 4 + j] = c.R[i][j] * s[j];
            t += c.R[i][j] * c.C[i];
        }
        m[12 + j] = -s[j] * t;
    }
    m[15] = 1;
}
// Tangents kL..kU, depth = a + b / distance; w = z, or (`openxr`) w = -z for a view space looking down -z.
void projection(double a, double b, double (&m)[16], bool openxr = false) {
    for (double& v : m) v = 0;
    const double f = openxr ? -1.0 : 1.0;
    m[0] = 2 / (kR - kL);
    m[5] = 2 / (kU - kD);
    m[8] = -f * (kR + kL) / (kR - kL);
    m[9] = -f * (kU + kD) / (kU - kD);
    m[10] = f * a;
    m[11] = f;
    m[14] = b;
}

// The point drawn at pixel centre (px, py) of the jittered image, `z` metres ahead of camera `c`, in its space.
void point_at(const Cam& c, double px, double py, double jx, double jy, double z, double (&p)[3]) {
    if (std::isinf(z)) z = 1e7;  // the sky: far enough that a move of metres doesn't show
    const double u = px - jx, v = py - jy;
    const double tx = kL + u / kW * (kR - kL), ty = kU - v / kH * (kU - kD);
    const double eye[3] = {tx * z, ty * z, -z};
    for (int i = 0; i < 3; ++i) p[i] = c.C[i] + c.R[i][0] * eye[0] + c.R[i][1] * eye[1] + c.R[i][2] * eye[2];
}
// Where camera `c` sees point p, in pixels without jitter. False: behind it.
bool pixel_of(const Cam& c, const double (&p)[3], double& bx, double& by) {
    double e[3];
    for (int j = 0; j < 3; ++j)
        e[j] = c.R[0][j] * (p[0] - c.C[0]) + c.R[1][j] * (p[1] - c.C[1]) + c.R[2][j] * (p[2] - c.C[2]);
    const double z = -e[2];
    if (z <= 1e-9) return false;
    bx = (e[0] / z - kL) / (kR - kL) * kW;
    by = (kU - e[1] / z) / (kU - kD) * kH;
    return true;
}

// a x b, 4x4 row-major (row vectors: a first).
void mul4(const double (&a)[16], const double (&b)[16], double (&out)[16]) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            double v = 0;
            for (int k = 0; k < 4; ++k) v += a[i * 4 + k] * b[k * 4 + j];
            out[i * 4 + j] = v;
        }
}

struct Rig {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
};

ComPtr<ID3D11Texture2D> depth_texture(Rig& rig, const std::vector<float>& z, double a, double b) {
    std::vector<float> texels(kTexW * kTexH, 0.0f);
    for (unsigned row = 0; row < kH; ++row)
        for (unsigned col = 0; col < kW; ++col)
            texels[(row + kY) * kTexW + col + kX] = static_cast<float>(a + b / z[row * kW + col]);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kTexW, td.Height = kTexH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32_TYPELESS, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{texels.data(), kTexW * sizeof(float), 0};
    ComPtr<ID3D11Texture2D> t;
    rig.device->CreateTexture2D(&td, &init, &t);
    return t;
}

// The R16G16_FLOAT vectors read back (x, y per pixel).
std::vector<float> read_vectors(Rig& rig, void* texture) {
    auto* src = static_cast<ID3D11Texture2D*>(texture);
    D3D11_TEXTURE2D_DESC td;
    src->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING, td.BindFlags = 0, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ, td.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    std::vector<float> out;
    if (FAILED(rig.device->CreateTexture2D(&td, nullptr, &staging))) return out;
    rig.context->CopyResource(staging.Get(), src);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(rig.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return out;
    out.resize(2 * td.Width * td.Height);
    for (unsigned row = 0; row < td.Height; ++row) {
        const auto* line =
            reinterpret_cast<const DirectX::PackedVector::HALF*>(static_cast<const char*>(m.pData) + row * m.RowPitch);
        for (unsigned i = 0; i < 2 * td.Width; ++i)
            out[row * 2 * td.Width + i] = DirectX::PackedVector::XMConvertHalfToFloat(line[i]);
    }
    rig.context->Unmap(staging.Get(), 0);
    return out;
}

SqvfrVectorsView view_in(ID3D11Texture2D* depth, double a, double b, const Cam& now, const Cam& before, double jx,
                         double jy, int purpose = SQVFR_VECTORS_UPSCALER, int view = 0, bool openxr = false) {
    SqvfrVectorsView in = sqvfr::sized<SqvfrVectorsView>();
    in.view = view;
    in.purpose = purpose;
    in.depth = depth;
    in.rect[0] = kX, in.rect[1] = kY, in.rect[2] = kW, in.rect[3] = kH;
    in.depthTerms[0] = a, in.depthTerms[1] = b;
    view_matrix(now, in.viewMatrix, openxr);
    view_matrix(before, in.viewMatrixBefore, openxr);
    projection(a, b, in.projection, openxr);
    projection(a, b, in.projectionBefore, openxr);
    in.jitter[0] = static_cast<float>(jx), in.jitter[1] = static_cast<float>(jy);
    return in;
}

// The largest difference from the expected vectors (per pixel x, y), over the pixels `use` keeps.
template <class Expect>
double max_error(const std::vector<float>& got, Expect expect, double& largest) {
    double worst = 0;
    largest = 0;
    for (unsigned row = 0; row < kH; ++row)
        for (unsigned col = 0; col < kW; ++col) {
            double ex = 0, ey = 0;
            if (!expect(col, row, ex, ey)) continue;
            const float* g = &got[(row * kW + col) * 2];
            largest = (std::max)(largest, std::hypot(ex, ey));
            worst = (std::max)(worst, std::hypot(g[0] - ex, g[1] - ey));
        }
    return worst;
}

// Tolerance: half floats (about 1/1000 of the value) and float maths in the shader.
double tolerance(double largest) {
    return 0.03 + 0.003 * largest;
}

void gate(const char* rung, double err, double largest, bool pass) {
    char line[256];
    std::snprintf(line, sizeof(line), "vectors gate %s: maxError=%.4f px tol=%.4f largest=%.2f px -> %s", rung, err,
                  tolerance(largest), largest, pass ? "PASS" : "CHECK (vectors off the analytic answer)");
    check(pass, line);
}
void control(const char* rung, double err, double largest) {
    char line[256];
    const bool failed = err > tolerance(largest);
    std::snprintf(line, sizeof(line), "vectors gate %s control: maxError=%.4f px tol=%.4f -> %s", rung, err,
                  tolerance(largest), failed ? "FAIL as it must" : "PASSED (the check can't tell)");
    check(failed, line);
}

double depth_z(unsigned col, unsigned row) {
    return 4.0 + 6.0 * col / kW + 3.0 * row / kH;
}

// A camera as the game keeps it on the GPU: a dynamic constant buffer of `bytes` with the view's 4x4 float matrix at
// `viewOffset` and the projection at `projectionOffset`, stored row-major or (`columnMajor`) transposed.
ComPtr<ID3D11Buffer> camera_buffer(Rig& rig, const double (&view)[16], const double (&proj)[16], bool columnMajor,
                                   unsigned bytes = 320, unsigned viewOffset = 0, unsigned projectionOffset = 64,
                                   UINT bind = D3D11_BIND_CONSTANT_BUFFER) {
    std::vector<float> data(bytes / 4, 0.0f);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            const int at = columnMajor ? j * 4 + i : i * 4 + j;
            data[viewOffset / 4 + at] = static_cast<float>(view[i * 4 + j]);
            data[projectionOffset / 4 + at] = static_cast<float>(proj[i * 4 + j]);
        }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = bytes, bd.Usage = D3D11_USAGE_DYNAMIC, bd.BindFlags = bind;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    const D3D11_SUBRESOURCE_DATA init{data.data(), 0, 0};
    ComPtr<ID3D11Buffer> b;
    rig.device->CreateBuffer(&bd, &init, &b);
    return b;
}

// How a rung hands its cameras: numbers (the CPU path), or buffers (the GPU path): a 320-byte buffer with the view at
// 0 and the projection at 64, or a 512-byte one stored column-major with them at 128 and 256.
enum CameraMode { kNumbers = 0, kBuffers, kBuffersColumnMajor };
const char* mode_suffix(int mode) {
    return mode == kBuffers ? " (GPU cameras)" : mode == kBuffersColumnMajor ? " (GPU cameras, column-major)" : "";
}
struct GpuCameras {
    ComPtr<ID3D11Buffer> now, before;
};
// `in`'s cameras moved into buffers (`mode` not kNumbers); the numbers in the struct set to NaN: they mustn't be read.
// `withBefore` false: no frame before's buffer (the core's own copy).
void to_buffers(Rig& rig, SqvfrVectorsView& in, int mode, GpuCameras& keep, bool withBefore = true) {
    if (mode == kNumbers) return;
    const bool columnMajor = mode == kBuffersColumnMajor;
    const unsigned bytes = columnMajor ? 512 : 320, viewOffset = columnMajor ? 128 : 0,
                   projectionOffset = columnMajor ? 256 : 64;
    keep.now = camera_buffer(rig, in.viewMatrix, in.projection, columnMajor, bytes, viewOffset, projectionOffset);
    keep.before = withBefore ? camera_buffer(rig, in.viewMatrixBefore, in.projectionBefore, columnMajor, bytes,
                                             viewOffset, projectionOffset)
                             : nullptr;
    in.cameraBuffer = keep.now.Get();
    in.cameraBufferBefore = keep.before.Get();
    in.viewOffset = viewOffset, in.projectionOffset = projectionOffset;
    in.cameraLayout = columnMajor ? SQVFR_VECTORS_CAMERA_COLUMN_MAJOR : 0;
    in.projectionForward = in.projection[11] > 0 ? 1 : -1;
    for (double* m : {in.viewMatrix, in.projection, in.viewMatrixBefore, in.projectionBefore})
        for (int i = 0; i < 16; ++i) m[i] = NAN;
}

// One camera case: the vectors against the analytic answer, then the control with the two frames swapped, for each
// way of handing the cameras. `openxr`: the view space looks down -z (w = -z); `sky`: the left quarter is sky (depth 0
// under reversed infinite terms); `zScale`: every distance times it.
void camera_case(Rig& rig, const SqvfrHost& h, const char* rung, double a, double b, const Cam& now, const Cam& before,
                 double jx, double jy, bool openxr = false, bool sky = false, double zScale = 1) {
    std::vector<float> z(kW * kH);
    for (unsigned row = 0; row < kH; ++row)
        for (unsigned col = 0; col < kW; ++col)
            z[row * kW + col] = sky && col < kW / 4 ? INFINITY : static_cast<float>(zScale * depth_z(col, row));
    const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, a, b);
    const auto expect = [&](const Cam& from, const Cam& to) {
        return [&, from, to](unsigned col, unsigned row, double& ex, double& ey) {
            double p[3], bx, by;
            point_at(from, col + 0.5, row + 0.5, jx, jy, z[row * kW + col], p);
            if (!pixel_of(to, p, bx, by)) return false;
            ex = bx - (col + 0.5 - jx);
            ey = by - (row + 0.5 - jy);
            return true;
        };
    };
    for (int mode = kNumbers; mode <= kBuffersColumnMajor; ++mode) {
        char name[160];
        std::snprintf(name, sizeof(name), "%s%s", rung, mode_suffix(mode));
        GpuCameras keep;
        SqvfrVectorsView in = view_in(depth.Get(), a, b, now, before, jx, jy, SQVFR_VECTORS_UPSCALER, 0, openxr);
        to_buffers(rig, in, mode, keep);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        double largest = 0, err = 1e9;
        if (h.vectors_make(&h, rig.context.Get(), &in, &out) == 1)
            err = max_error(read_vectors(rig, out.motionTexture), expect(now, before), largest);
        gate(name, err, largest,
             err <= tolerance(largest) && largest > 0.5 && out.width == kW && out.height == kH &&
                 out.jitter[0] == static_cast<float>(jx) && out.depthTerms[1] == b);
        // Control: the frame before's matrices swapped with this frame's.
        GpuCameras keepSwapped;
        SqvfrVectorsView swapped = view_in(depth.Get(), a, b, before, now, jx, jy, SQVFR_VECTORS_UPSCALER, 0, openxr);
        to_buffers(rig, swapped, mode, keepSwapped);
        double cl = 0, ce = 0;
        if (h.vectors_make(&h, rig.context.Get(), &swapped, &out) == 1)
            ce = max_error(read_vectors(rig, out.motionTexture), expect(now, before), cl);
        control(name, ce, largest);
    }
}

// The real-scale rungs: a focus-like view 2048 x 1024 with a narrow field (tangents -0.36..0.36 across, -0.18..0.18
// up: about 2844 pixels per unit), the first user's projection (ordinary depth, near 0.05 m, far 15000 m), a camera
// about 10 km from the origin, a car at 60 m/s and 72 frames a second (0.833 m a frame) and a head turn of 0.5 degrees
// a frame. Left half: a cockpit 0.3-1 m away; right half: the world 5-50 m away. The GPU path against the numbers path
// given the same float matrices (the game's own: what both paths see), in real pixels.
struct RealScale {
    static constexpr unsigned kW = 2048, kH = 1024;
    static constexpr double kL = -0.36, kR = 0.36, kU = 0.18, kD = -0.18;
    static constexpr double kNear = 0.05, kFar = 15000;
};
void real_projection(double (&m)[16]) {
    using S = RealScale;
    const double a = S::kFar / (S::kFar - S::kNear), b = -S::kNear * S::kFar / (S::kFar - S::kNear);
    for (double& v : m) v = 0;
    m[0] = 2 / (S::kR - S::kL);
    m[5] = 2 / (S::kU - S::kD);
    m[8] = -(S::kR + S::kL) / (S::kR - S::kL);
    m[9] = -(S::kU + S::kD) / (S::kU - S::kD);
    m[10] = a, m[11] = 1, m[14] = b;
}
double real_z(unsigned col, unsigned row) {
    using S = RealScale;
    return col < S::kW / 2 ? 0.3 + 0.7 * col / (S::kW / 2.0) : 5 + 45.0 * row / S::kH;
}
// Both paths' vectors for one real-scale frame pair; `beforeNudge` moves the numbers path's frame before's camera
// (metres, along x: the control).
void real_scale_vectors(Rig& rig, const SqvfrHost& h, const Cam& now, const Cam& before, double beforeNudge,
                        std::vector<float>& numbers, std::vector<float>& gpu) {
    using S = RealScale;
    double p[16];
    real_projection(p);
    const double a = p[10], b = p[14];
    std::vector<float> texels(S::kW * S::kH);
    for (unsigned row = 0; row < S::kH; ++row)
        for (unsigned col = 0; col < S::kW; ++col)
            texels[row * S::kW + col] = static_cast<float>(a + b / real_z(col, row));
    D3D11_TEXTURE2D_DESC td{};
    td.Width = S::kW, td.Height = S::kH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32_TYPELESS, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{texels.data(), S::kW * sizeof(float), 0};
    ComPtr<ID3D11Texture2D> depth;
    rig.device->CreateTexture2D(&td, &init, &depth);
    // The game's matrices are floats: both paths get the same float values.
    const auto floats = [](double (&m)[16]) {
        for (double& v : m) v = static_cast<float>(v);
    };
    SqvfrVectorsView in = sqvfr::sized<SqvfrVectorsView>();
    in.view = 2, in.purpose = SQVFR_VECTORS_UPSCALER, in.depth = depth.Get();
    in.rect[2] = S::kW, in.rect[3] = S::kH;
    in.depthTerms[0] = a, in.depthTerms[1] = b;
    view_matrix(now, in.viewMatrix);
    view_matrix(before, in.viewMatrixBefore);
    std::memcpy(in.projection, p, sizeof(p));
    std::memcpy(in.projectionBefore, p, sizeof(p));
    floats(in.viewMatrix), floats(in.viewMatrixBefore), floats(in.projection), floats(in.projectionBefore);
    SqvfrVectorsView numbersIn = in;
    if (beforeNudge != 0) {
        Cam nudged = before;
        nudged.C[0] += beforeNudge;
        view_matrix(nudged, numbersIn.viewMatrixBefore);
        floats(numbersIn.viewMatrixBefore);
    }
    SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
    numbers.clear(), gpu.clear();
    if (h.vectors_make(&h, rig.context.Get(), &numbersIn, &out) == 1) numbers = read_vectors(rig, out.motionTexture);
    GpuCameras keep;
    keep.now = camera_buffer(rig, in.viewMatrix, in.projection, false);
    keep.before = camera_buffer(rig, in.viewMatrixBefore, in.projectionBefore, false);
    in.purpose = SQVFR_VECTORS_FRAMEGEN;
    in.cameraBuffer = keep.now.Get(), in.cameraBufferBefore = keep.before.Get();
    in.viewOffset = 0, in.projectionOffset = 64, in.projectionForward = 1;
    if (h.vectors_make(&h, rig.context.Get(), &in, &out) == 1) gpu = read_vectors(rig, out.motionTexture);
}
// One half float's step at the value v (the output's own rounding).
double half_step(double v) {
    const double m = std::fabs(v);
    return m < 6.1e-5 ? 6e-8 : std::ldexp(1.0, std::ilogb(m) - 10);
}
// Two real-scale vector sets over one half (`cockpit`: the left): the largest difference beyond each component's own
// half-float step (what the maths adds, in real pixels), the largest raw difference and the largest vector.
double real_apart(const std::vector<float>& a, const std::vector<float>& b, bool cockpit, double& largest,
                  double& raw) {
    using S = RealScale;
    largest = raw = 0;
    if (a.size() != b.size() || a.empty()) return 1e9;
    double worst = 0;
    for (unsigned row = 0; row < S::kH; ++row)
        for (unsigned col = cockpit ? 0 : S::kW / 2; col < (cockpit ? S::kW / 2 : S::kW); ++col) {
            const size_t i = (static_cast<size_t>(row) * S::kW + col) * 2;
            largest = (std::max)(largest, std::hypot(double(a[i]), double(a[i + 1])));
            raw = (std::max)(raw, std::hypot(double(a[i]) - b[i], double(a[i + 1]) - b[i + 1]));
            for (int k = 0; k < 2; ++k) {
                const double d = std::fabs(double(a[i + k]) - b[i + k]);
                worst = (std::max)(worst, d - (std::max)(half_step(a[i + k]), half_step(b[i + k])));
            }
        }
    return (std::max)(0.0, worst);
}
// Real pixels beyond the output's own rounding.
constexpr double kRealTolerance = 0.05;

bool log_has(const std::wstring& log, const char* text) {
    return read_text(log).find(text) != std::string::npos;
}
// A line of the log holding both texts.
bool log_line_has(const std::wstring& log, const char* a, const char* b) {
    const std::string text = read_text(log);
    for (size_t at = text.find(a); at != std::string::npos; at = text.find(a, at + 1)) {
        const size_t end = text.find('\n', at);
        if (text.substr(at, end == std::string::npos ? std::string::npos : end - at).find(b) != std::string::npos)
            return true;
    }
    return false;
}

// ---- Moving volumes (SqvfrVectorsView::volumes) ----
// A scene of objects drawn as the shapes themselves (a little smaller than their volumes, or larger for the "just
// outside" rung) in front of a far background, its depth made by casting each pixel's ray here in doubles. The
// expected vector of a pixel is worked out from that depth in doubles through the matrices handed over: its point in
// the world, the smallest volume holding it (in its object's space this frame), that point of the object in the frame
// before, through the frame before's camera; or the world's, outside every volume.
namespace vol {

namespace dlss = simqvfr::dlss;
using dlss::M4;

struct Lens {
    unsigned w, h;
    double l, r, u, d;  // tangents left, right, up, down
};
constexpr unsigned kOX = 4, kOY = 2;  // the view's rect in its depth texture

M4 lens_projection(const Lens& L, double a, double b) {
    M4 m{};
    m[0] = 2 / (L.r - L.l), m[5] = 2 / (L.u - L.d);
    m[8] = -(L.r + L.l) / (L.r - L.l), m[9] = -(L.u + L.d) / (L.u - L.d);
    m[10] = a, m[11] = 1, m[14] = b;
    return m;
}
M4 view_of(const Cam& c) {
    double m[16];
    view_matrix(c, m);
    M4 r;
    for (int i = 0; i < 16; ++i) r[i] = m[i];
    return r;
}
// An object's pose: its axes in the world (columns) and its place.
struct Pose {
    double R[3][3];
    double T[3];
};
Pose pose(double yaw, double pitch, double roll, double x, double y, double z) {
    const Cam c = cam(yaw, pitch, roll, x, y, z);
    Pose p;
    std::memcpy(p.R, c.R, sizeof(p.R));
    std::memcpy(p.T, c.C, sizeof(p.T));
    return p;
}
// `base` turned by `rad` about its own x axis (a wheel's spin).
Pose spun(const Pose& base, double rad) {
    const double rx[3][3] = {{1, 0, 0}, {0, std::cos(rad), -std::sin(rad)}, {0, std::sin(rad), std::cos(rad)}};
    Pose p = base;
    mul3(base.R, rx, p.R);
    return p;
}
M4 world_of(const Pose& p) {
    M4 m{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) m[i * 4 + j] = p.R[j][i];
    for (int j = 0; j < 3; ++j) m[12 + j] = p.T[j];
    m[15] = 1;
    return m;
}
M4 floats(M4 m) {  // a matrix as the game's floats hold it
    for (double& v : m) v = static_cast<float>(v);
    return m;
}
void xform(const M4& m, const double (&p)[3], double (&out)[3]) {
    double r[4];
    for (int j = 0; j < 4; ++j) r[j] = p[0] * m[j] + p[1] * m[4 + j] + p[2] * m[8 + j] + m[12 + j];
    for (int j = 0; j < 3; ++j) out[j] = r[j] / r[3];
}

struct TVol {
    int shape = SQVFR_VOLUME_BOX;
    float c[3] = {}, e[3] = {}, ax[3] = {};
    uint32_t group = 0, flags = 0;
    M4 now = dlss::identity(), before = dlss::identity();
    bool hasBefore = true;  // (the expectation's: whether the core has a frame before for it)
};
TVol volume(int shape, float cx, float cy, float cz, float e0, float e1, float e2, const M4& now, const M4& before) {
    TVol v;
    v.shape = shape;
    v.c[0] = cx, v.c[1] = cy, v.c[2] = cz;
    v.e[0] = e0, v.e[1] = e1, v.e[2] = e2;
    v.ax[0] = 1;  // capsules and cylinders along the object's x
    v.now = now, v.before = before;
    return v;
}
SqvfrVectorsVolume to_sdk(const TVol& t) {
    SqvfrVectorsVolume v = sqvfr::sized<SqvfrVectorsVolume>();
    v.shape = t.shape, v.group = t.group, v.flags = t.flags;
    std::memcpy(v.centre, t.c, sizeof(v.centre));
    std::memcpy(v.extents, t.e, sizeof(v.extents));
    std::memcpy(v.axis, t.ax, sizeof(v.axis));
    return v;
}
// Inside the shape scaled by `s` about its centre (object space), in doubles.
bool inside(const TVol& v, const double (&p)[3], double s = 1) {
    const double x[3] = {p[0] - v.c[0], p[1] - v.c[1], p[2] - v.c[2]};
    const double e[3] = {v.e[0] * s, v.e[1] * s, v.e[2] * s};
    switch (v.shape) {
        case SQVFR_VOLUME_BOX:
            return std::fabs(x[0]) <= e[0] && std::fabs(x[1]) <= e[1] && std::fabs(x[2]) <= e[2];
        case SQVFR_VOLUME_ELLIPSOID:
            return (x[0] / e[0]) * (x[0] / e[0]) + (x[1] / e[1]) * (x[1] / e[1]) + (x[2] / e[2]) * (x[2] / e[2]) <= 1;
        default: {
            const double n =
                std::sqrt(double(v.ax[0]) * v.ax[0] + double(v.ax[1]) * v.ax[1] + double(v.ax[2]) * v.ax[2]);
            const double a[3] = {v.ax[0] / n, v.ax[1] / n, v.ax[2] / n};
            const double t = x[0] * a[0] + x[1] * a[1] + x[2] * a[2];
            const double tc = v.shape == SQVFR_VOLUME_CAPSULE ? (std::max)(-e[1], (std::min)(e[1], t)) : t;
            double r2 = 0;
            for (int i = 0; i < 3; ++i) r2 += (x[i] - tc * a[i]) * (x[i] - tc * a[i]);
            return r2 <= e[0] * e[0] && (v.shape == SQVFR_VOLUME_CAPSULE || std::fabs(t) <= e[1]);
        }
    }
}
double world_volume(const TVol& v) {
    const M4& m = v.now;
    const double det =
        m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
    return simqvfr::vectors::shape_volume(v.shape, v.e) * std::fabs(det);
}

struct TView {
    Lens L;
    M4 V, Vb, P, Pb;
    double a = 0, b = 0.1;  // depth terms
    double jx = 0, jy = 0;
};
M4 drawn(const TView& t) {
    double cx = 0, cy = 0;
    dlss::clip_shift_for(t.jx, t.jy, t.L.w, t.L.h, cx, cy);
    return dlss::mul(dlss::mul(t.V, t.P), dlss::clip_shift(cx, cy));
}
// The point drawn at pixel (col, row) at depth d, in the world.
bool unproject(const TView& t, const M4& inverse, unsigned col, unsigned row, double d, double (&p)[3]) {
    const double nx = (col + 0.5) / t.L.w * 2 - 1, ny = 1 - (row + 0.5) / t.L.h * 2;
    double r[4];
    for (int j = 0; j < 4; ++j) r[j] = nx * inverse[j] + ny * inverse[4 + j] + d * inverse[8 + j] + inverse[12 + j];
    if (std::fabs(r[3]) < 1e-300) return false;
    for (int j = 0; j < 3; ++j) p[j] = r[j] / r[3];
    return true;
}

// The scene's depth: each pixel's nearest surface (each volume's shape scaled by `scale`, at its object's pose now)
// or the background `bgZ` metres ahead.
std::vector<float> render_depth(const TView& t, const std::vector<TVol>& surfaces, double scale, double bgZ) {
    std::vector<float> depth(static_cast<size_t>(t.L.w) * t.L.h);
    M4 inv;
    dlss::invert(drawn(t), inv);
    M4 viewInv;
    dlss::invert(t.V, viewInv);
    const double o[3] = {viewInv[12], viewInv[13], viewInv[14]};
    std::vector<M4> objInv(surfaces.size());
    for (size_t i = 0; i < surfaces.size(); ++i) dlss::invert(surfaces[i].now, objInv[i]);
    // The view-space z of a depth value (w = z): z = b / (d - a).
    const double dAt1 = t.a + t.b / 1.0;
    for (unsigned row = 0; row < t.L.h; ++row)
        for (unsigned col = 0; col < t.L.w; ++col) {
            double p1[3];
            unproject(t, inv, col, row, dAt1, p1);  // the ray's point 1 m ahead (view z 1): t below is view z
            const double dir[3] = {p1[0] - o[0], p1[1] - o[1], p1[2] - o[2]};
            double best = bgZ;
            for (size_t i = 0; i < surfaces.size(); ++i) {
                const TVol& v = surfaces[i];
                double oo[3], pp[3], dd[3];
                xform(objInv[i], o, oo);
                xform(objInv[i], p1, pp);
                for (int k = 0; k < 3; ++k) dd[k] = pp[k] - oo[k];
                const auto at = [&](double s, double (&q)[3]) {
                    for (int k = 0; k < 3; ++k) q[k] = oo[k] + s * dd[k];
                };
                // Bounding sphere about the centre, then a march and a bisection.
                const double e0 = v.e[0] * scale, e1 = v.e[1] * scale, e2 = v.e[2] * scale;
                const double rho = v.shape == SQVFR_VOLUME_BOX         ? std::sqrt(e0 * e0 + e1 * e1 + e2 * e2)
                                   : v.shape == SQVFR_VOLUME_ELLIPSOID ? (std::max)({e0, e1, e2})
                                                                       : e0 + e1;
                double oc[3];
                for (int k = 0; k < 3; ++k) oc[k] = oo[k] - v.c[k];
                const double A = dd[0] * dd[0] + dd[1] * dd[1] + dd[2] * dd[2];
                const double B = 2 * (oc[0] * dd[0] + oc[1] * dd[1] + oc[2] * dd[2]);
                const double C = oc[0] * oc[0] + oc[1] * oc[1] + oc[2] * oc[2] - rho * rho * 1.0001;
                const double disc = B * B - 4 * A * C;
                if (disc < 0) continue;
                const double t0 = (std::max)(0.05, (-B - std::sqrt(disc)) / (2 * A)),
                             t1 = (-B + std::sqrt(disc)) / (2 * A);
                if (t1 <= t0 || t0 >= best) continue;
                const int steps = 600;
                double prev = t0, q[3];
                for (int k = 0; k <= steps; ++k) {
                    const double s = t0 + (t1 - t0) * k / steps;
                    at(s, q);
                    if (inside(v, q, scale)) {
                        double lo = prev, hi = s;
                        for (int it = 0; it < 60 && k > 0; ++it) {
                            const double mid = 0.5 * (lo + hi);
                            at(mid, q);
                            (inside(v, q, scale) ? hi : lo) = mid;
                        }
                        best = (std::min)(best, hi);
                        break;
                    }
                    prev = s;
                }
            }
            depth[row * t.L.w + col] = static_cast<float>(t.a + t.b / best);
        }
    return depth;
}

ComPtr<ID3D11Texture2D> depth_of(Rig& rig, const Lens& L, const std::vector<float>& d) {
    const unsigned tw = L.w + 2 * kOX, th = L.h + 2 * kOY;
    std::vector<float> texels(static_cast<size_t>(tw) * th, 0.0f);
    for (unsigned row = 0; row < L.h; ++row)
        for (unsigned col = 0; col < L.w; ++col) texels[(row + kOY) * tw + col + kOX] = d[row * L.w + col];
    D3D11_TEXTURE2D_DESC td{};
    td.Width = tw, td.Height = th, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32_TYPELESS, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{texels.data(), tw * sizeof(float), 0};
    ComPtr<ID3D11Texture2D> t;
    rig.device->CreateTexture2D(&td, &init, &t);
    return t;
}

// The expected vector at a pixel: `which` the volume that holds its point (-1: the world's).
bool expect(const TView& t, const M4& inv, const std::vector<TVol>& vols, const std::vector<float>& depth, unsigned col,
            unsigned row, double& ex, double& ey, int& which) {
    double p[3];
    if (!unproject(t, inv, col, row, depth[row * t.L.w + col], p)) return false;
    which = -1;
    double best = 1e300, q[3] = {p[0], p[1], p[2]};
    for (size_t i = 0; i < vols.size(); ++i) {
        if (!vols[i].hasBefore) continue;
        M4 objInv;
        dlss::invert(vols[i].now, objInv);
        double po[3];
        xform(objInv, p, po);
        const double wv = world_volume(vols[i]);
        if (inside(vols[i], po) && wv < best) {
            best = wv, which = static_cast<int>(i);
            xform(vols[i].before, po, q);
        }
    }
    const M4 vb = dlss::mul(t.Vb, t.Pb);
    double c[4];
    for (int j = 0; j < 4; ++j) c[j] = q[0] * vb[j] + q[1] * vb[4 + j] + q[2] * vb[8 + j] + vb[12 + j];
    if (c[3] <= 1e-9) return false;
    const double bx = (c[0] / c[3] + 1) * 0.5 * t.L.w, by = (1 - c[1] / c[3]) * 0.5 * t.L.h;
    ex = bx - (col + 0.5 - t.jx), ey = by - (row + 0.5 - t.jy);
    return true;
}

// `v` with its extents grown by `m` units (shrunk for m < 0; for a capsule or cylinder its radius and half length).
TVol grown(TVol v, double m) {
    const int n = v.shape == SQVFR_VOLUME_BOX || v.shape == SQVFR_VOLUME_ELLIPSOID ? 3 : 2;
    for (int i = 0; i < n; ++i) v.e[i] = static_cast<float>((std::max)(1e-6, double(v.e[i]) + m));
    return v;
}
// As expect, and whether the point lies within `margin` units of a volume's boundary (`ambiguous`); then (ax, ay) the
// vector through the other decision for that volume.
bool expect_banded(const TView& t, const M4& inv, const std::vector<TVol>& vols, const std::vector<float>& depth,
                   unsigned col, unsigned row, double margin, double& ex, double& ey, int& which, bool& ambiguous,
                   double& ax, double& ay) {
    ambiguous = false;
    if (!expect(t, inv, vols, depth, col, row, ex, ey, which)) return false;
    double p[3];
    unproject(t, inv, col, row, depth[row * t.L.w + col], p);
    for (size_t i = 0; i < vols.size() && !ambiguous; ++i) {
        if (!vols[i].hasBefore) continue;
        M4 objInv;
        dlss::invert(vols[i].now, objInv);
        double po[3];
        xform(objInv, p, po);
        const bool in = inside(vols[i], po);
        if (inside(grown(vols[i], margin), po) == inside(grown(vols[i], -margin), po)) continue;
        ambiguous = true;
        std::vector<TVol> other = vols;
        other[i] = grown(vols[i], in ? -2 * margin : 2 * margin);  // (the decision flipped for this point)
        int unused;
        if (!expect(t, inv, other, depth, col, row, ax, ay, unused)) ax = ex, ay = ey;
    }
    return true;
}

// The call's view struct for a TView (cameras as numbers) and its volumes (matrices as numbers unless the caller
// moves them to a buffer).
struct Call {
    SqvfrVectorsView in = sqvfr::sized<SqvfrVectorsView>();
    std::vector<SqvfrVectorsVolume> volumes;
    std::vector<double> now, before;
};
void make_call(Call& call, ID3D11Texture2D* depth, const TView& t, const std::vector<TVol>& vols, int purpose, int view,
               bool handBefore) {
    SqvfrVectorsView& in = call.in;
    in = sqvfr::sized<SqvfrVectorsView>();
    in.view = view, in.purpose = purpose, in.depth = depth;
    in.rect[0] = kOX, in.rect[1] = kOY, in.rect[2] = static_cast<int32_t>(t.L.w),
    in.rect[3] = static_cast<int32_t>(t.L.h);
    in.depthTerms[0] = t.a, in.depthTerms[1] = t.b;
    for (int i = 0; i < 16; ++i)
        in.viewMatrix[i] = t.V[i], in.viewMatrixBefore[i] = t.Vb[i], in.projection[i] = t.P[i],
        in.projectionBefore[i] = t.Pb[i];
    in.jitter[0] = static_cast<float>(t.jx), in.jitter[1] = static_cast<float>(t.jy);
    call.volumes.clear(), call.now.clear(), call.before.clear();
    for (const TVol& v : vols) {
        call.volumes.push_back(to_sdk(v));
        call.now.insert(call.now.end(), v.now.begin(), v.now.end());
        M4 b = v.hasBefore ? v.before : M4{};
        call.before.insert(call.before.end(), b.begin(), b.end());
    }
    in.volumes = call.volumes.empty() ? nullptr : call.volumes.data();
    in.volumeCount = static_cast<uint32_t>(vols.size());
    in.volumeMatrices = call.now.empty() ? nullptr : call.now.data();
    in.volumeMatricesBefore = handBefore && !call.before.empty() ? call.before.data() : nullptr;
}

// A buffer holding the matrices as floats: volume i's at offset + i x stride, row-major or transposed.
ComPtr<ID3D11Buffer> matrix_buffer(Rig& rig, const std::vector<double>& m, unsigned offset, unsigned stride,
                                   bool columnMajor, UINT bind = D3D11_BIND_SHADER_RESOURCE, unsigned bytes = 0) {
    const size_t n = m.size() / 16;
    if (!bytes) bytes = static_cast<unsigned>(offset + (n ? (n - 1) * stride + 64 : 64));
    bytes = (bytes + 15) / 16 * 16;
    std::vector<float> data(bytes / 4, 0.0f);
    for (size_t v = 0; v < n; ++v)
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                data[(offset + v * stride) / 4 + (columnMajor ? j * 4 + i : i * 4 + j)] =
                    static_cast<float>(m[v * 16 + i * 4 + j]);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = bytes, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = bind;
    const D3D11_SUBRESOURCE_DATA init{data.data(), 0, 0};
    ComPtr<ID3D11Buffer> b;
    rig.device->CreateBuffer(&bd, &init, &b);
    return b;
}

struct Errors {
    double all = 0, largest = 0;           // every pixel
    double object = 0, objectLargest = 0;  // pixels in a volume
    double world = 0;                      // pixels outside every volume
    double per[8] = {}, perLargest[8] = {};
    int perCount[8] = {}, objectPixels = 0, worldPixels = 0;
};
// The vectors against the expectation; `subtractWorld`: frame generation with the head (here the camera) taken out:
// the expectation less the world's vector at that pixel.
Errors compare(const std::vector<float>& got, const TView& t, const std::vector<TVol>& vols,
               const std::vector<float>& depth, bool subtractWorld = false) {
    Errors r;
    if (got.size() != static_cast<size_t>(t.L.w) * t.L.h * 2) {
        r.all = r.object = r.world = 1e9;
        return r;
    }
    M4 inv;
    dlss::invert(drawn(t), inv);
    for (unsigned row = 0; row < t.L.h; ++row)
        for (unsigned col = 0; col < t.L.w; ++col) {
            double ex, ey;
            int which;
            if (!expect(t, inv, vols, depth, col, row, ex, ey, which)) continue;
            if (subtractWorld) {
                double wx, wy;
                int none;
                if (!expect(t, inv, {}, depth, col, row, wx, wy, none)) continue;
                ex -= wx, ey -= wy;
            }
            const float* g = &got[(static_cast<size_t>(row) * t.L.w + col) * 2];
            const double err = std::hypot(g[0] - ex, g[1] - ey), mag = std::hypot(ex, ey);
            r.all = (std::max)(r.all, err), r.largest = (std::max)(r.largest, mag);
            if (which >= 0) {
                r.object = (std::max)(r.object, err), r.objectLargest = (std::max)(r.objectLargest, mag);
                ++r.objectPixels;
                if (which < 8)
                    r.per[which] = (std::max)(r.per[which], err),
                    r.perLargest[which] = (std::max)(r.perLargest[which], mag), ++r.perCount[which];
            } else {
                r.world = (std::max)(r.world, err);
                ++r.worldPixels;
            }
        }
    return r;
}

std::vector<float> run(Rig& rig, const SqvfrHost& h, Call& call, SqvfrVectorsOut* outCopy = nullptr) {
    SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
    std::vector<float> got;
    if (h.vectors_make(&h, rig.context.Get(), &call.in, &out) == 1) got = read_vectors(rig, out.motionTexture);
    if (outCopy) *outCopy = out;
    return got;
}

void vgate(const char* rung, double err, double largest, bool extra = true, const char* also = "") {
    char line[320];
    const bool pass = extra && err <= tolerance(largest);
    std::snprintf(line, sizeof(line), "vectors gate %s: maxError=%.4f px tol=%.4f largest=%.2f px%s -> %s", rung, err,
                  tolerance(largest), largest, also, pass ? "PASS" : "CHECK (vectors off the analytic answer)");
    check(pass, line);
}

}  // namespace vol

// The volume rungs (each numeric one with a control that must fail).
void volume_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log) {
    using namespace vol;
    simqvfr::vectors::session_ended();
    check(simqvfr::vectors::volume_shaders_wait(30000) && simqvfr::vectors::gpu_shaders_wait(30000),
          "vectors: the volume shaders compiled");
    const Lens L{160, 120, -0.8, 0.8, 0.6, -0.6};
    TView t{L, view_of(cam(2, 1, 0, 0.1, 1.2, -0.3)), view_of(cam(0, 0, 0, 0, 1.2, 0.1)), lens_projection(L, 0, 0.1),
            lens_projection(L, 0, 0.1)};
    t.jx = 0.3, t.jy = -0.2;
    const double bg = 60;
    // Four objects, one shape each, each moving and turning; the camera moving and turning.
    const auto four = [&]() {
        std::vector<TVol> v;
        v.push_back(volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.8f, 0.5f, 1.2f, world_of(pose(10, 0, 0, -2.2, 1.0, -7)),
                           world_of(pose(5, 0, 0, -2.0, 1.0, -7.5))));
        v.push_back(volume(SQVFR_VOLUME_ELLIPSOID, 0.1f, 0, 0, 0.9f, 0.6f, 0.7f, world_of(pose(0, 20, 0, 0.0, 2.2, -8)),
                           world_of(pose(0, 12, 5, 0.2, 2.1, -8.3))));
        v.push_back(volume(SQVFR_VOLUME_CAPSULE, 0, 0, 0, 0.4f, 0.6f, 0, world_of(pose(30, 0, 10, 2.0, 1.0, -6)),
                           world_of(pose(20, 0, 0, 2.3, 1.1, -6.2))));
        v.push_back(volume(SQVFR_VOLUME_CYLINDER, 0, 0, 0, 0.45f, 0.3f, 0, world_of(pose(-20, 0, 0, 0.3, 0.3, -5.5)),
                           world_of(pose(-15, 10, 0, 0.1, 0.3, -5.6))));
        return v;
    };
    const char* shapeName[4] = {"box", "ellipsoid", "capsule", "cylinder"};

    // 1. The four shapes, just inside their volumes (the drawn shapes 97% of the volumes), the frame before handed:
    // as numbers, in a plain buffer (offset 16, stride 80) with the cameras on the GPU, and in a constant buffer
    // stored column-major. Each shape against the analytic vector; the background seen past each silhouette keeps the
    // world's. Control: the same call without volumes (the world's vectors on the objects).
    {
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        for (int mode = 0; mode < 3; ++mode) {
            Call call;
            make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
            ComPtr<ID3D11Buffer> now, before;
            GpuCameras keep;
            const char* modeName = mode == 0   ? "numbers"
                                   : mode == 1 ? "buffer, GPU cameras"
                                               : "constant buffer, column-major";
            if (mode > 0) {
                const bool column = mode == 2;
                const UINT bind = column ? D3D11_BIND_CONSTANT_BUFFER : D3D11_BIND_SHADER_RESOURCE;
                const unsigned offset = column ? 0 : 16, stride = column ? 64 : 80;
                now = matrix_buffer(rig, call.now, offset, stride, column, bind);
                before = matrix_buffer(rig, call.before, offset, stride, column, bind);
                call.in.volumeMatrices = call.in.volumeMatricesBefore = nullptr;
                call.in.volumeBuffer = now.Get(), call.in.volumeBufferBefore = before.Get();
                call.in.volumeOffset = offset, call.in.volumeStride = stride;
                call.in.volumeLayout = column ? SQVFR_VECTORS_CAMERA_COLUMN_MAJOR : 0;
                if (mode == 1) to_buffers(rig, call.in, kBuffers, keep);
            }
            SqvfrVectorsOut out{};
            const Errors e = compare(run(rig, h, call, &out), t, vols, depth);
            for (int s = 0; s < 4; ++s) {
                char rung[160], also[64];
                std::snprintf(rung, sizeof(rung), "volumes: a moving %s, the camera moving (%s)", shapeName[s],
                              modeName);
                std::snprintf(also, sizeof(also), " pixels=%d", e.perCount[s]);
                vgate(rung, e.per[s], e.perLargest[s], e.perCount[s] > 20 && e.perLargest[s] > 1, also);
            }
            char rung[160];
            std::snprintf(rung, sizeof(rung), "volumes: depth edges, the background past each silhouette (%s)",
                          modeName);
            vgate(rung, e.world, e.largest, e.worldPixels > 1000);
            check(out.volumesTaken == 4 && out.volumesSkipped == 0 && out.volumesWithBefore == 4,
                  "vectors: volumes out: 4 taken, 0 skipped, 4 with a frame before");
            if (mode == 0) {
                Call none = call;
                none.in.volumeCount = 0;
                const Errors c = compare(run(rig, h, none), t, vols, depth);
                control("volumes: the shapes without their volumes", c.object, e.objectLargest);
            }
        }
    }

    // 2. A spinning wheel: a cylinder of radius 0.3 m spinning at 80 rad/s at 72 frames a second (1.11 rad a frame),
    // rolling 0.33 m. Control: the frame before not spun (the wheel moving with a body only).
    {
        const double spin = 80.0 / 72.0;
        const Pose at = pose(70, 0, 0, 0.6, 0.3, -4.0), was = pose(70, 0, 0, 0.27, 0.3, -4.0);
        std::vector<TVol> vols = {volume(SQVFR_VOLUME_CYLINDER, 0, 0, 0, 0.3f, 0.12f, 0, world_of(spun(at, 0.4 + spin)),
                                         world_of(spun(was, 0.4)))};
        const std::vector<float> depth = render_depth(t, vols, 0.95, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        Call call;
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 1, true);
        const Errors e = compare(run(rig, h, call), t, vols, depth);
        char also[64];
        std::snprintf(also, sizeof(also), " pixels=%d", e.objectPixels);
        vgate("volumes: a spinning wheel (80 rad/s, 0.3 m, 72 frames a second)", e.object, e.objectLargest,
              e.objectPixels > 100 && e.objectLargest > 5, also);
        std::vector<TVol> unspun = vols;
        unspun[0].before = world_of(spun(was, 0.4 + spin));
        make_call(call, tex.Get(), t, unspun, SQVFR_VECTORS_UPSCALER, 1, true);
        control("volumes: a spinning wheel", compare(run(rig, h, call), t, vols, depth).object, e.objectLargest);
    }

    // 3. Nested: a wheel (spinning) sticking out of a body's volume; where both hold a point the wheel (smaller) wins.
    // Control: the wheel's volume left out (its pixels take the body's motion).
    {
        const Pose bodyNow = pose(15, 0, 0, -0.5, 0.6, -7), bodyWas = pose(12, 0, 0, -0.2, 0.6, -7.4);
        const auto onBody = [](const Pose& body, double angle) {  // the wheel at the body's right side, front
            Pose w = spun(body, angle);
            const double local[3] = {1.0, -0.25, -1.2};
            for (int i = 0; i < 3; ++i)
                w.T[i] = body.T[i] + body.R[i][0] * local[0] + body.R[i][1] * local[1] + body.R[i][2] * local[2];
            return w;
        };
        TVol body = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 1.15f, 0.6f, 2.1f, world_of(bodyNow), world_of(bodyWas));
        TVol wheel = volume(SQVFR_VOLUME_CYLINDER, 0, 0, 0, 0.33f, 0.13f, 0, world_of(onBody(bodyNow, 1.6)),
                            world_of(onBody(bodyWas, 0.5)));
        TVol bodySurface = body;
        bodySurface.e[0] = 1.0f, bodySurface.e[1] = 0.5f, bodySurface.e[2] = 2.0f;
        TVol wheelSurface = wheel;
        wheelSurface.e[0] = 0.31f, wheelSurface.e[1] = 0.12f;
        TView side = t;
        side.V = view_of(cam(40, -5, 0, 2.5, 1.5, -2.5)), side.Vb = view_of(cam(39, -5, 0, 2.5, 1.5, -2.4));
        const std::vector<float> depth = render_depth(side, {bodySurface, wheelSurface}, 1.0, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const std::vector<TVol> vols = {body, wheel};
        Call call;
        make_call(call, tex.Get(), side, vols, SQVFR_VECTORS_UPSCALER, 2, true);
        const Errors e = compare(run(rig, h, call), side, vols, depth);
        char also[96];
        std::snprintf(also, sizeof(also), " wheel pixels=%d body pixels=%d", e.perCount[1], e.perCount[0]);
        vgate("volumes: nested, a wheel in a body's volume (the smaller wins)", (std::max)(e.per[0], e.per[1]),
              (std::max)(e.perLargest[0], e.perLargest[1]), e.perCount[1] > 30 && e.perCount[0] > 200, also);
        make_call(call, tex.Get(), side, {body}, SQVFR_VECTORS_UPSCALER, 2, true);
        control("volumes: nested", compare(run(rig, h, call), side, vols, depth).per[1], e.perLargest[1]);
    }

    // 4. The core's own copy: the first frame has no frame before (the world's vectors on the objects); the next
    // frame pairs with the first's copy and matches the call that handed the frame before. Numbers, then buffers.
    for (int mode = 0; mode < 2; ++mode) {
        simqvfr::vectors::session_ended();
        std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        std::vector<TVol> first = vols;
        for (TVol& v : first) v.now = v.before;
        std::vector<ComPtr<ID3D11Buffer>> keepBuffers;
        const auto as_buffers = [&](Call& call, bool before) {
            if (mode == 0) return;
            keepBuffers.push_back(matrix_buffer(rig, call.now, 0, 64, false));
            call.in.volumeBuffer = keepBuffers.back().Get();
            if (before) keepBuffers.push_back(matrix_buffer(rig, call.before, 0, 64, false));
            call.in.volumeBufferBefore = before ? keepBuffers.back().Get() : nullptr;
            call.in.volumeMatrices = call.in.volumeMatricesBefore = nullptr;
            call.in.volumeOffset = 0, call.in.volumeStride = 64;
        };
        const char* modeName = mode == 0 ? "numbers" : "buffers";
        simqvfr::vectors::frame_ended();
        Call call;
        make_call(call, tex.Get(), t, first, SQVFR_VECTORS_UPSCALER, 0, false);
        as_buffers(call, false);
        SqvfrVectorsOut out{};
        std::vector<TVol> none = vols;
        for (TVol& v : none) v.hasBefore = false;
        const Errors e1 = compare(run(rig, h, call, &out), t, none, depth);
        char rung[160];
        std::snprintf(rung, sizeof(rung), "volumes: no frame before (the first call; %s): the world's vectors",
                      modeName);
        vgate(rung, e1.all, e1.largest, out.volumesTaken == 4 && out.volumesWithBefore == 0);
        std::snprintf(rung, sizeof(rung), "volumes: no frame before (%s)", modeName);
        control(rung, compare(run(rig, h, call), t, vols, depth).object, e1.largest);
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, false);
        as_buffers(call, false);
        const std::vector<float> own = run(rig, h, call, &out);
        const Errors e2 = compare(own, t, vols, depth);
        std::snprintf(rung, sizeof(rung), "volumes: the core's own copy of the frame before (%s)", modeName);
        vgate(rung, e2.object, e2.objectLargest, out.volumesWithBefore == 4 && e2.objectPixels > 500);
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 1, true);  // (another view: the same frame)
        as_buffers(call, true);
        const std::vector<float> handed = run(rig, h, call);
        double largest = 0;
        double apart = 0;
        for (size_t i = 0; i + 1 < own.size() && i + 1 < handed.size(); i += 2)
            apart = (std::max)(apart, std::hypot(double(own[i]) - handed[i], double(own[i + 1]) - handed[i + 1])),
            largest = (std::max)(largest, std::hypot(double(own[i]), double(own[i + 1])));
        std::snprintf(rung, sizeof(rung), "volumes: the core's copy against the frame before handed over (%s)",
                      modeName);
        vgate(rung, own.size() == handed.size() ? apart : 1e9, largest, largest > 1);
    }

    // 5. An implausible jump: the frame before 30 units away, more than the default (10 times the box's size: 15 units):
    // the world's vectors, and the late count says so. Control: volumeMaxMove 40 pairs it (the object's vectors).
    for (int pass = 0; pass < 2; ++pass) {
        simqvfr::vectors::session_ended();
        std::vector<TVol> vols = {volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.8f, 0.5f, 1.2f,
                                         world_of(pose(10, 0, 0, -1.0, 1.0, -7)),
                                         world_of(pose(10, 0, 0, -31.0, 1.0, -7)))};
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        std::vector<TVol> first = vols;
        first[0].now = first[0].before;
        Call call;
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, first, SQVFR_VECTORS_UPSCALER, 3, false);
        if (pass) call.in.volumeMaxMove = 40;
        run(rig, h, call);
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 3, false);
        if (pass) call.in.volumeMaxMove = 40;
        SqvfrVectorsOut out{};
        std::vector<float> got;
        for (int i = 0; i < 6; ++i) {  // (the late counts: a few calls in the frame, each read back without waiting)
            got = run(rig, h, call, &out);
            rig.context->Flush();
        }
        std::vector<TVol> jumped = vols;
        jumped[0].hasBefore = pass == 1;
        const Errors e = compare(got, t, jumped, depth);
        if (pass == 0) {
            char also[96];
            std::snprintf(also, sizeof(also), " late: jumped=%d paired=%d (%d calls late)", out.volumesJumped,
                          out.volumesPaired, out.volumesLateCalls);
            vgate("volumes: an implausible jump (30 units in a frame for a 1.5-unit box): the world's vectors", e.all,
                  e.largest, out.volumesJumped == 1 && out.volumesPaired == 0, also);
        } else {
            vgate("volumes: volumeMaxMove 40 pairs the same 30-unit move (the object's vectors)", e.object,
                  e.objectLargest, out.volumesPaired == 1 && e.objectPixels > 300);
            std::vector<TVol> wrong = vols;
            wrong[0].hasBefore = false;
            control("volumes: an implausible jump, volumeMaxMove 40 pairs it", compare(got, t, wrong, depth).all,
                    e.objectLargest);
        }
    }

    // 6. Pairing within a group: two identical objects (one group) swap places in the list between frames, both well
    // under the move limit. By nearest: each pairs with itself. Control: by index each takes the other's frame before,
    // and the late counts say both paired (so the control fails on the wrong pair, not on a jump).
    for (int pass = 0; pass < 2; ++pass) {
        simqvfr::vectors::session_ended();
        const bool nearest = pass == 0;
        TVol a = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.8f, 0.5f, 1.0f, world_of(pose(5, 0, 0, -1.5, 1.0, -6.6)),
                        world_of(pose(0, 0, 0, -1.5, 1.0, -7.0)));
        TVol b = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.8f, 0.5f, 1.0f, world_of(pose(-8, 0, 0, 1.6, 1.2, -7.5)),
                        world_of(pose(0, 0, 0, 1.5, 1.0, -7.0)));
        a.group = b.group = 7;
        const std::vector<TVol> vols = {b, a};  // this frame's order: swapped
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        std::vector<TVol> first = {a, b};
        for (TVol& v : first) v.now = v.before;
        Call call;
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, first, SQVFR_VECTORS_UPSCALER, 0, false);
        call.in.volumeFlags = nearest ? SQVFR_VECTORS_VOLUMES_PAIR_NEAREST : 0;
        run(rig, h, call);
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, false);
        call.in.volumeFlags = nearest ? SQVFR_VECTORS_VOLUMES_PAIR_NEAREST : 0;
        SqvfrVectorsOut out{};
        std::vector<float> got;
        for (int i = 0; i < 4; ++i) got = run(rig, h, call, &out), rig.context->Flush();
        const Errors e = compare(got, t, vols, depth);
        static double largest = 0;
        if (nearest) {
            largest = e.objectLargest;
            vgate("volumes: two of one model swap places in the list, paired by nearest", e.object, e.objectLargest,
                  e.objectPixels > 500 && out.volumesPaired == 2);
        } else {
            control("volumes: two of one model swap places, paired by index", e.object, largest);
            check(out.volumesPaired == 2 && out.volumesJumped == 0,
                  "vectors: the swap control's pairs are made (2 paired, 0 jumped): it fails on the wrong pair");
        }
    }

    // 7. Real scale: a 2048-pixel view with a narrow field (as the cameras' real-scale rungs), ordinary depth (0.05 m to
    // 15 km), 10 km from the origin; the camera at 60 m/s with a head turn of 0.5 degrees a frame, another car 12 m
    // ahead at 60 m/s on a heading 8 degrees off, its wheel spinning at 80 rad/s; every matrix the game's floats. The
    // volumes as numbers and from a GPU buffer (cameras as numbers and on the GPU) against the analytic answer worked
    // out in doubles from the same float matrices, beyond the half floats' own step. Control: the analytic answer
    // with the car's frame before 2 mm off.
    {
        simqvfr::vectors::session_ended();
        using S = RealScale;
        const Lens R{S::kW, S::kH, S::kL, S::kR, S::kU, S::kD};
        double pr[16];
        real_projection(pr);
        M4 P;
        for (int i = 0; i < 16; ++i) P[i] = pr[i];
        const double yaw = 30, rad = yaw * kPi / 180, step = 60.0 / 72.0;
        const double fwd[3] = {-std::sin(rad), 0, -std::cos(rad)};  // the camera's -z: its heading
        const double cx = 7000, cz = -7000;
        TView rt{R, floats(view_of(yaw_cam(yaw, cx, 20, cz))),
                 floats(view_of(yaw_cam(yaw - 0.5, cx - step * fwd[0], 20, cz - step * fwd[2]))), floats(P), floats(P)};
        rt.a = P[10], rt.b = P[14];
        const double carYaw = yaw + 8, carRad = carYaw * kPi / 180;
        const double carFwd[3] = {-std::sin(carRad), 0, -std::cos(carRad)};
        const double ax = cx + 12 * fwd[0] + 1.2, az = cz + 12 * fwd[2];
        const Pose carNow = pose(carYaw, 0, 0, ax, 19.6, az);
        const Pose carWas = pose(carYaw, 0, 0, ax - step * carFwd[0], 19.6, az - step * carFwd[2]);
        const auto wheelOn = [](const Pose& body, double angle) {
            Pose w = spun(body, angle);
            const double local[3] = {-0.95, -0.25, -1.3};
            for (int i = 0; i < 3; ++i)
                w.T[i] = body.T[i] + body.R[i][0] * local[0] + body.R[i][1] * local[1] + body.R[i][2] * local[2];
            return w;
        };
        const double spin = 80.0 / 72.0;
        TVol body =
            volume(SQVFR_VOLUME_BOX, 0, 0, 0, 1.0f, 0.65f, 2.3f, floats(world_of(carNow)), floats(world_of(carWas)));
        TVol wheel = volume(SQVFR_VOLUME_CYLINDER, 0, 0, 0, 0.36f, 0.16f, 0,
                            floats(world_of(wheelOn(carNow, 2.0 + spin))), floats(world_of(wheelOn(carWas, 2.0))));
        TVol bodySurface = body, wheelSurface = wheel;
        bodySurface.e[0] = 0.9f, bodySurface.e[1] = 0.55f, bodySurface.e[2] = 2.2f;
        wheelSurface.e[0] = 0.33f, wheelSurface.e[1] = 0.14f;
        const std::vector<float> depth = render_depth(rt, {bodySurface, wheelSurface}, 1.0, 300);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, R, depth);
        const std::vector<TVol> vols = {body, wheel};
        std::vector<TVol> nudged = vols;
        nudged[0].before[12] += 0.002;
        // Beyond the half step against the analytic answer, over every pixel. A point within the band its own depth's
        // precision leaves of a volume's boundary (3 x (the distance one float step of the depth spans along the ray +
        // 2e-6 x the distance), a fraction of a millimetre here) may honestly be decided either way: there the vector
        // through the other decision is accepted too, and counted (`otherWay`); any other mismatch is an error.
        int band = 0, otherWay = 0;
        const auto beyond = [&](const std::vector<float>& got, const std::vector<TVol>& truth, double& largest,
                                int& pixels) {
            largest = 0, pixels = 0, band = 0, otherWay = 0;
            if (got.size() != static_cast<size_t>(R.w) * R.h * 2) return 1e9;
            M4 inv;
            dlss::invert(drawn(rt), inv);
            double worst = 0;
            for (unsigned row = 0; row < R.h; ++row)
                for (unsigned col = 0; col < R.w; ++col) {
                    double ex, ey, ax = 0, ay = 0;
                    int which;
                    const float d = depth[row * R.w + col];
                    const double z = rt.b / (double(d) - rt.a);
                    const double step = std::ldexp(1.0, std::ilogb(double(d)) - 23);
                    const double margin =
                        3 * (std::fabs(rt.b) / ((double(d) - rt.a) * (double(d) - rt.a)) * step + 2e-6 * z);
                    bool ambiguous = false;
                    if (!expect_banded(rt, inv, truth, depth, col, row, margin, ex, ey, which, ambiguous, ax, ay))
                        continue;
                    if (which < 0 && !ambiguous) continue;  // (the world's: the world's own rungs check those)
                    const float* g = &got[(static_cast<size_t>(row) * R.w + col) * 2];
                    ++pixels;
                    largest = (std::max)(largest, std::hypot(ex, ey));
                    double e = (std::max)(std::fabs(g[0] - ex) - half_step(ex), std::fabs(g[1] - ey) - half_step(ey));
                    if (ambiguous) {
                        ++band;
                        const double a =
                            (std::max)(std::fabs(g[0] - ax) - half_step(ax), std::fabs(g[1] - ay) - half_step(ay));
                        if (a < e) e = a, ++otherWay;
                    }
                    worst = (std::max)(worst, e);
                }
            return (std::max)(0.0, worst);
        };
        std::vector<float> results[3];
        for (int mode = 0; mode < 3; ++mode) {  // numbers; a buffer; a buffer with the cameras on the GPU
            Call call;
            make_call(call, tex.Get(), rt, vols, SQVFR_VECTORS_UPSCALER, 2, true);
            ComPtr<ID3D11Buffer> now, before;
            GpuCameras keep;
            if (mode > 0) {
                now = matrix_buffer(rig, call.now, 0, 80, false);
                before = matrix_buffer(rig, call.before, 0, 80, false);
                call.in.volumeMatrices = call.in.volumeMatricesBefore = nullptr;
                call.in.volumeBuffer = now.Get(), call.in.volumeBufferBefore = before.Get();
                call.in.volumeStride = 80;
            }
            if (mode == 2) {
                keep.now = camera_buffer(rig, call.in.viewMatrix, call.in.projection, false);
                keep.before = camera_buffer(rig, call.in.viewMatrixBefore, call.in.projectionBefore, false);
                call.in.cameraBuffer = keep.now.Get(), call.in.cameraBufferBefore = keep.before.Get();
                call.in.viewOffset = 0, call.in.projectionOffset = 64, call.in.projectionForward = 1;
            }
            results[mode] = run(rig, h, call);
            double largest = 0;
            int pixels = 0;
            const double err = beyond(results[mode], vols, largest, pixels);
            const int bandPixels = band, otherPixels = otherWay;
            double cl = 0;
            int cp = 0;
            const double ctl = beyond(results[mode], nudged, cl, cp);
            const char* name = mode == 0 ? "numbers" : mode == 1 ? "a GPU buffer" : "a GPU buffer, GPU cameras";
            char line[360];
            std::snprintf(
                line, sizeof(line),
                "vectors gate real scale, volumes from %s (2048 px, 10 km out, 60 m/s, a wheel at 80 rad/s, "
                "against doubles): beyond the half step %.4f px tol=%.2f largest=%.1f px pixels=%d (%d within the "
                "depth's precision of a boundary, %d of them decided the other way) -> %s",
                name, err, kRealTolerance, largest, pixels, bandPixels, otherPixels,
                err <= kRealTolerance && pixels > 20000 && largest > 5 ? "PASS" : "CHECK (off the analytic answer)");
            check(err <= kRealTolerance && pixels > 20000 && largest > 5, line);
            std::snprintf(line, sizeof(line),
                          "vectors gate real scale, volumes from %s control (the car's frame before 2 mm off): beyond "
                          "the half step %.4f px tol=%.2f -> %s",
                          name, ctl, kRealTolerance,
                          ctl > kRealTolerance ? "FAIL as it must" : "PASSED (the check can't tell)");
            check(ctl > kRealTolerance, line);
        }
        double largest = 0, apart = 0;
        for (size_t i = 0; i + 1 < results[0].size() && i + 1 < results[1].size(); i += 2)
            apart = (std::max)(apart, std::hypot(double(results[0][i]) - results[1][i],
                                                 double(results[0][i + 1]) - results[1][i + 1])),
            largest = (std::max)(largest, std::hypot(double(results[0][i]), double(results[0][i + 1])));
        char line[256];
        const bool same = results[0].size() == results[1].size() && !results[0].empty() && apart <= 1e-3;
        std::snprintf(line, sizeof(line),
                      "vectors gate real scale, volumes: a GPU buffer against the same matrices as numbers: "
                      "maxApart=%.5f px tol=0.001 largest=%.1f px -> %s",
                      apart, largest, same ? "PASS" : "CHECK (the two inputs differ)");
        check(same, line);
    }

    // 8. Both purposes, with the head: the camera is the head (a parked car), the head turns and moves, two objects
    // move. The upscaler's vectors are the objects' whole motion; frame generation's (the head's motion taken out)
    // are the objects' less the world's. Then the head box: a small object 0.8 m ahead lies in the box: the box wins
    // (its pixels move with the head alone: here the world's) unless the volume says SQVFR_VOLUME_OVER_HEAD_BOX.
    {
        simqvfr::vectors::session_ended();
        const Cam headWas = yaw_cam(0, 0, 1.2, 0), headIs = yaw_cam(3, 0.02, 1.21, -0.01);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(3, qn[0]), quat_of(3, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.02f, 1.21f, -0.01f}, {0.084f, 1.21f, -0.01f}};
        TView ht{L, view_of(headIs), view_of(headWas), lens_projection(L, 0, 0.1), lens_projection(L, 0, 0.1)};
        TVol nearOne = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.12f, 0.12f, 0.12f,
                              world_of(pose(20, 0, 0, 0.12, 1.15, -0.8)), world_of(pose(5, 0, 0, 0.0, 1.1, -0.8)));
        TVol farOne = volume(SQVFR_VOLUME_ELLIPSOID, 0, 0, 0, 0.9f, 0.6f, 0.7f, world_of(pose(0, 20, 0, -1.5, 1.4, -6)),
                             world_of(pose(0, 12, 5, -1.2, 1.3, -6.3)));
        const std::vector<TVol> vols = {nearOne, farOne};
        const std::vector<float> depth = render_depth(ht, vols, 0.95, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const float box[6] = {1, 1, 1, 1, 1.5f, 1};
        const auto frames = [&](int purpose, bool remove, bool boxOn, uint32_t nearFlags, SqvfrVectorsOut& out) {
            std::vector<TVol> v = vols;
            v[0].flags = nearFlags;
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(qb, tb);
            TView first = ht;
            first.V = first.Vb;
            Call call;
            make_call(call, tex.Get(), first, v, purpose, 0, true);
            call.in.removeHead = remove, call.in.headBoxOn = boxOn;
            std::memcpy(call.in.headBox, box, sizeof(box));
            run(rig, h, call);
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(qn, tn);
            make_call(call, tex.Get(), ht, v, purpose, 0, true);
            call.in.removeHead = remove, call.in.headBoxOn = boxOn;
            std::memcpy(call.in.headBox, box, sizeof(box));
            return run(rig, h, call, &out);
        };
        SqvfrVectorsOut out{};
        std::vector<TVol> farOnly = vols;
        farOnly[0].hasBefore = false;  // (the near one is in the box: the world's motion)
        const std::vector<float> fg = frames(SQVFR_VECTORS_FRAMEGEN, true, false, 0, out);
        const Errors e = compare(fg, ht, vols, depth, true);
        vgate("volumes: frame generation, the head's motion taken out (object less the world's)", e.all,
              (std::max)(e.largest, e.objectLargest), out.headRemoved == 1 && e.objectPixels > 300);
        control("volumes: frame generation, the head left in", compare(fg, ht, vols, depth, false).object,
                e.objectLargest);
        const std::vector<float> up = frames(SQVFR_VECTORS_UPSCALER, false, false, 0, out);
        const Errors u = compare(up, ht, vols, depth);
        vgate("volumes: the upscaler, the head's motion left in", u.all, u.largest, out.headRemoved == 0);
        const std::vector<float> boxed = frames(SQVFR_VECTORS_UPSCALER, false, true, 0, out);
        const Errors b = compare(boxed, ht, farOnly, depth);
        char also[64];
        std::snprintf(also, sizeof(also), " near pixels=%d", u.perCount[0]);
        vgate("volumes: the head box wins over a volume in it", b.all, b.largest,
              out.headBox == 1 && u.perCount[0] > 100, also);
        const std::vector<float> over = frames(SQVFR_VECTORS_UPSCALER, false, true, SQVFR_VOLUME_OVER_HEAD_BOX, out);
        const Errors o = compare(over, ht, vols, depth);
        vgate("volumes: a volume with SQVFR_VOLUME_OVER_HEAD_BOX wins over the head box", o.all, o.largest,
              out.headBox == 1);
        control("volumes: the head box", compare(boxed, ht, vols, depth).per[0], u.perLargest[0]);
    }

    // 9. Just outside: each shape drawn 3% larger than its volume: every pixel keeps the world's vector. Control: the
    // expectation as if they were inside.
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 1.03, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        Call call;
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 1, true);
        const std::vector<float> got = run(rig, h, call);
        const Errors e = compare(got, t, vols, depth);  // (no point of the drawn shapes is in a volume)
        vgate("volumes: just outside each shape (drawn 3% larger): the world's vectors", e.all, e.largest,
              e.objectPixels == 0);
        std::vector<TVol> grown = vols;
        for (TVol& v : grown) v.e[0] *= 1.06f, v.e[1] *= 1.06f, v.e[2] *= 1.06f;
        const Errors c = compare(got, t, grown, depth);
        control("volumes: just outside", c.object, c.objectLargest);
    }

    // 10. The caller's state is put back, the volumes' extra bindings included (vertex shader resources 1-2, pixel
    // shader resources 0-6, pixel shader constants 0-2, the depth target, depth state, topology). Control: a slot
    // changed on purpose is seen.
    {
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = td.Height = 8, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM, td.Usage = D3D11_USAGE_DEFAULT,
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> tx;
        rig.device->CreateTexture2D(&td, nullptr, &tx);
        ComPtr<ID3D11ShaderResourceView> srv[7];
        for (auto& s : srv) rig.device->CreateShaderResourceView(tx.Get(), nullptr, &s);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 64, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> cb[3];
        for (auto& b : cb) rig.device->CreateBuffer(&bd, nullptr, &b);
        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = TRUE, dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO, dd.DepthFunc = D3D11_COMPARISON_GREATER;
        ComPtr<ID3D11DepthStencilState> ds;
        rig.device->CreateDepthStencilState(&dd, &ds);
        ID3D11ShaderResourceView* raw[7];
        for (int i = 0; i < 7; ++i) raw[i] = srv[i].Get();
        rig.context->PSSetShaderResources(0, 7, raw);
        rig.context->VSSetShaderResources(1, 2, raw);
        ID3D11Buffer* cbs[3] = {cb[0].Get(), cb[1].Get(), cb[2].Get()};
        rig.context->PSSetConstantBuffers(0, 3, cbs);
        rig.context->OMSetDepthStencilState(ds.Get(), 3);
        rig.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
        const auto snapshot = [&]() {
            std::vector<void*> s;
            ID3D11ShaderResourceView* ps[7] = {};
            ID3D11ShaderResourceView* vs[2] = {};
            ID3D11Buffer* pc[3] = {};
            ID3D11DepthStencilState* d = nullptr;
            UINT ref = 0;
            D3D11_PRIMITIVE_TOPOLOGY topo{};
            rig.context->PSGetShaderResources(0, 7, ps);
            rig.context->VSGetShaderResources(1, 2, vs);
            rig.context->PSGetConstantBuffers(0, 3, pc);
            rig.context->OMGetDepthStencilState(&d, &ref);
            rig.context->IAGetPrimitiveTopology(&topo);
            for (auto* p : ps) s.push_back(p), p ? p->Release() : 0;
            for (auto* p : vs) s.push_back(p), p ? p->Release() : 0;
            for (auto* p : pc) s.push_back(p), p ? p->Release() : 0;
            s.push_back(d), d ? d->Release() : 0;
            s.push_back(reinterpret_cast<void*>(static_cast<uintptr_t>(ref)));
            s.push_back(reinterpret_cast<void*>(static_cast<uintptr_t>(topo)));
            return s;
        };
        const std::vector<void*> beforeState = snapshot();
        Call call;
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 2, true);
        SqvfrVectorsOut out{};
        run(rig, h, call, &out);
        const std::vector<void*> afterState = snapshot();
        check(out.volumesTaken == 4 && beforeState == afterState,
              "vectors: the caller's state put back after a call with volumes (shader resources, constants, depth "
              "state, topology)");
        rig.context->PSSetShaderResources(4, 1, srv[0].GetAddressOf());
        check(snapshot() != beforeState,
              "vectors volumes state control: a slot changed on purpose is seen -> FAIL as it must");
        rig.context->ClearState();
    }

    // 11. Cost: what one view's call puts on the context with 64 and 256 volumes, after a first frame (the volume
    // shaders' self-test drawn then): the first call of a frame (its set and pairing made) and a second view in the same
    // frame with the same input (shared).
    for (unsigned n : {64u, 256u}) {
        simqvfr::vectors::session_ended();
        std::vector<TVol> many;
        for (unsigned i = 0; i < n; ++i) {
            const double x = -6 + 12.0 * (i % 16) / 15, z = -8 - 0.5 * (i / 16);
            many.push_back(volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.3f, 0.3f, 0.3f, world_of(pose(0, 0, 0, x, 1, z)),
                                  world_of(pose(0, 0, 0, x + 0.1, 1, z))));
        }
        const std::vector<float> depth = render_depth(t, {}, 1.0, 8.5);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        Call call;
        make_call(call, tex.Get(), t, many, SQVFR_VECTORS_UPSCALER, 0, true);
        simqvfr::vectors::frame_ended();
        call.in.view = 0, run(rig, h, call);
        call.in.view = 1, run(rig, h, call);
        simqvfr::vectors::frame_ended();
        call.in.view = 0;
        run(rig, h, call);
        const simqvfr::vectors::CallCost first = simqvfr::vectors::last_call_cost();
        call.in.view = 1;
        run(rig, h, call);
        const simqvfr::vectors::CallCost second = simqvfr::vectors::last_call_cost();
        char line[320];
        const bool pass = first.draws == 4 && second.draws == 3 && first.instances == n && second.instances == n &&
                          second.updates == 1 && first.clears == 1 && second.clears == 1;
        std::snprintf(line, sizeof(line),
                      "vectors gate volumes cost, %u volumes: first view of a frame draws=%u instances=%u copies=%u "
                      "updates=%u clears=%u; another view draws=%u instances=%u copies=%u updates=%u -> %s",
                      n, first.draws, first.instances, first.copies, first.updates, first.clears, second.draws,
                      second.instances, second.copies, second.updates,
                      pass ? "PASS" : "CHECK (more work than designed)");
        check(pass, line);
    }

    // 12. Bad input never fails the call: a shape out of range (that volume skipped, counted), more than 256, a count
    // with no array, a stride too small, a buffer of another device, a capsule's axis of length 0: each said once,
    // the world's vectors made. Control: the good volumes of the same call are taken.
    {
        simqvfr::vectors::session_ended();
        std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        SqvfrVectorsOut out{};
        Call call;
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
        call.volumes[1].shape = 9;
        call.volumes[2].axis[0] = 0;
        const bool made = !run(rig, h, call, &out).empty();
        check(made && out.volumesTaken == 2 && out.volumesSkipped == 2 &&
                  log_has(
                      log,
                      "vectors: a mod: view 0 (upscaler): volumes: a volume skipped: a shape the core doesn't know") &&
                  log_has(log, "volumes: a volume skipped: a capsule's or cylinder's axis of length 0"),
              "vectors: volumes with a shape out of range or an axis of length 0 skipped and counted, the rest taken");
        std::vector<TVol> lots(300, vols[0]);
        make_call(call, tex.Get(), t, lots, SQVFR_VECTORS_UPSCALER, 1, true);
        check(!run(rig, h, call, &out).empty() && out.volumesTaken == 256 && out.volumesSkipped == 44 &&
                  log_has(log, "volumes: volumeCount 300 is over the 256 the core takes: the first 256 taken"),
              "vectors: 300 volumes: the first 256 taken, 44 skipped, said");
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 2, true);
        call.in.volumes = nullptr;
        check(!run(rig, h, call, &out).empty() && out.volumesTaken == 0 && out.volumesSkipped == 4 &&
                  log_has(log, "volumes: volumeCount 4 but no volumes array: none taken"),
              "vectors: a volume count without an array: none taken, the world's vectors made, said");
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 3, true);
        const ComPtr<ID3D11Buffer> narrow = matrix_buffer(rig, call.now, 0, 64, false);
        call.in.volumeMatrices = call.in.volumeMatricesBefore = nullptr;
        call.in.volumeBuffer = narrow.Get(), call.in.volumeStride = 32;
        const std::vector<float> world = run(rig, h, call, &out);
        std::vector<TVol> none = vols;
        for (TVol& v : none) v.hasBefore = false;
        const Errors e = compare(world, t, none, depth);
        vgate("volumes: a stride too small: none taken, the world's vectors", e.all, e.largest,
              out.volumesTaken == 0 &&
                  log_has(log,
                          "volumes: the volume buffer's offset 0 or stride 32 isn't usable (multiples of 16, the "
                          "stride at least 64): none taken"));
        ComPtr<ID3D11Device> other;
        ComPtr<ID3D11DeviceContext> otherContext;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &other, nullptr,
                          &otherContext);
        Rig otherRig{other, otherContext};
        const ComPtr<ID3D11Buffer> foreign = other ? matrix_buffer(otherRig, call.now, 0, 64, false) : nullptr;
        call.in.volumeBuffer = foreign.Get(), call.in.volumeStride = 64;
        check(foreign && !run(rig, h, call, &out).empty() && out.volumesTaken == 0 &&
                  log_has(log, "volumes: the volume buffer belongs to another device than the context's: none taken"),
              "vectors: a volume buffer of another device: none taken, the world's vectors made, said");
        const ComPtr<ID3D11Buffer> good = matrix_buffer(rig, call.now, 0, 64, false);
        call.in.volumeBuffer = good.Get();
        check(!run(rig, h, call, &out).empty() && out.volumesTaken == 4,
              "vectors volumes control: the same call with a good buffer takes the 4 volumes");
    }

    // 13. The late probe's line: the volumes' distances and speeds against the world and the camera, their world
    // matrices' scale; and the form line.
    {
        bool said = false;
        for (int i = 0; i < 40 && !said; ++i) {
            simqvfr::vectors::frame_ended();
            const std::vector<TVol> vols = four();
            const std::vector<float> depth(static_cast<size_t>(L.w) * L.h, 0.001f);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            Call call;
            make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_FRAMEGEN, 2, false);
            run(rig, h, call);
            rig.context->Flush();
            said = log_line_has(log, "vectors: a mod: view 2 (frame generation): volumes (read back",
                                "units a frame against the world, ");
        }
        check(said &&
                  log_line_has(log, "view 2 (frame generation): volumes (read back",
                               "against the camera, world matrix scale 1.000") &&
                  log_has(
                      log,
                      "vectors: a mod: view 2 (frame generation): volumes: 4 handed, 4 taken, 0 skipped (4 matrices); "
                      "matrices as numbers; the frame before's the core's copy (this view and purpose's last call); "
                      "paired by index; at most 10 times each volume's size a frame"),
              "vectors: the volumes' form line and the late probe's line (distances, speeds, scale)");
    }

    // Poses for the rungs that need the head's pose sample (a still head).
    float qStill[2][4], qTurn[2][4];
    quat_of(0, qStill[0]), quat_of(0, qStill[1]), quat_of(3, qTurn[0]), quat_of(3, qTurn[1]);
    const float tStill[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}};
    const float tTurn[2][3] = {{0.02f, 1.21f, -0.01f}, {0.084f, 1.21f, -0.01f}};

    // 14. Out of step: a call for the next frame made before the core's xrEndFrame of this one (a new eye pose, no
    // xrEndFrame between) has no frame before: the world's vectors, said once; it is never paired with the frame before
    // last. And a second, different input for the same view and purpose in one frame (no new pose) has none either.
    // Controls: the vectors the pair with the frame before last would have given.
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        std::vector<TVol> first = vols, ahead = vols;
        for (TVol& v : first) v.now = v.before;
        for (size_t i = 0; i < ahead.size(); ++i) {  // the next frame: each moved on as much again
            M4 back;
            dlss::invert(vols[i].before, back);
            ahead[i].now = dlss::mul(dlss::mul(vols[i].now, back), vols[i].now);
        }
        Call call;
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qStill, tStill);
        make_call(call, tex.Get(), t, first, SQVFR_VECTORS_UPSCALER, 0, false);
        run(rig, h, call);
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qStill, tStill);
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, false);
        const Errors inStep = compare(run(rig, h, call), t, vols, depth);
        vgate("volumes: in step, the frame before paired", inStep.object, inStep.objectLargest,
              inStep.objectPixels > 500);
        simqvfr::vectors::note_eye_poses(qStill, tStill);  // the next frame located; no xrEndFrame yet
        std::vector<TVol> early = ahead;
        make_call(call, tex.Get(), t, early, SQVFR_VECTORS_UPSCALER, 0, false);
        SqvfrVectorsOut out{};
        const std::vector<float> got = run(rig, h, call, &out);
        for (TVol& v : early) v.hasBefore = false;
        const Errors e = compare(got, t, early, depth);
        vgate("volumes: out of step: no frame before, the world's vectors", e.all, e.largest,
              out.volumesWithBefore == 0 &&
                  log_has(log,
                          "vectors: a mod: view 0 (upscaler): volumes: out of step: a new eye pose since this "
                          "view and purpose's last call with no xrEndFrame between"));
        std::vector<TVol> twoFrames = ahead;  // paired with the frame before last: two frames of motion
        for (size_t i = 0; i < twoFrames.size(); ++i) twoFrames[i].before = first[i].now;
        control("volumes: out of step", compare(got, t, twoFrames, depth).object, inStep.objectLargest);
        // A second, different input in one frame for the same view and purpose (no new pose).
        simqvfr::vectors::session_ended();
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, first, SQVFR_VECTORS_UPSCALER, 1, false);
        run(rig, h, call);
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 1, false);
        run(rig, h, call);
        make_call(call, tex.Get(), t, ahead, SQVFR_VECTORS_UPSCALER, 1, false);
        const std::vector<float> second = run(rig, h, call, &out);
        std::vector<TVol> none = ahead;
        for (TVol& v : none) v.hasBefore = false;
        const Errors s = compare(second, t, none, depth);
        vgate("volumes: a second, different input in one frame: no frame before", s.all, s.largest,
              out.volumesWithBefore == 0 &&
                  log_has(log, "volumes: a second, different volume input for this view and purpose in one frame"));
        control("volumes: a second, different input", compare(second, t, twoFrames, depth).object,
                inStep.objectLargest);
    }

    // 15. Lists culled per view: view 0 hands three objects, view 1 the last two of them (its own frame before is its
    // own last call's, so index pairing stays right). Control: view 1 paired against view 0's list by index.
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> all = four();
        const std::vector<TVol> three = {all[0], all[1], all[2]}, two = {all[1], all[2]};
        const std::vector<float> depth = render_depth(t, three, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const auto firsts = [](std::vector<TVol> v) {
            for (TVol& x : v) x.now = x.before;
            return v;
        };
        Call c0, c1;
        simqvfr::vectors::frame_ended();
        make_call(c0, tex.Get(), t, firsts(three), SQVFR_VECTORS_UPSCALER, 0, false);
        make_call(c1, tex.Get(), t, firsts(two), SQVFR_VECTORS_UPSCALER, 1, false);
        run(rig, h, c0), run(rig, h, c1);
        simqvfr::vectors::frame_ended();
        make_call(c0, tex.Get(), t, three, SQVFR_VECTORS_UPSCALER, 0, false);
        make_call(c1, tex.Get(), t, two, SQVFR_VECTORS_UPSCALER, 1, false);
        const Errors e0 = compare(run(rig, h, c0), t, three, depth);
        const std::vector<float> got1 = run(rig, h, c1);
        const Errors e1 = compare(got1, t, two, depth);
        vgate("volumes: lists culled per view (view 0: three, view 1: two of them), view 0", e0.object,
              e0.objectLargest, e0.objectPixels > 300);
        vgate("volumes: lists culled per view, view 1", e1.object, e1.objectLargest, e1.objectPixels > 200);
        std::vector<TVol> crossed = two;  // view 1's volumes paired with view 0's list by index
        crossed[0].before = three[0].before, crossed[1].before = three[1].before;
        control("volumes: lists culled per view", compare(got1, t, crossed, depth).object, e1.objectLargest);
    }

    // 16. Units: a scene in centimetres (the depth terms and every matrix in cm): a body with a spinning wheel; the
    // wheel (smaller) wins where both hold a point, and the default move limit (relative to each volume's size) keeps
    // the 45 cm move. Then a fast object: 300 units a second at 45 calls a second (6.7 units a frame) for a car-sized
    // box is paired by default. Controls: the wheel's volume left out; volumeMaxMove 3 for the fast one.
    {
        simqvfr::vectors::session_ended();
        TView cm = t;
        cm.V = view_of(cam(2, 1, 0, 10, 120, -30)), cm.Vb = view_of(cam(0, 0, 0, 0, 120, 10));
        cm.P = cm.Pb = lens_projection(L, 0, 10), cm.a = 0, cm.b = 10;
        const Pose bodyNow = pose(15, 0, 0, -50, 60, -700), bodyWas = pose(12, 0, 0, -20, 60, -740);
        const auto onBody = [](const Pose& body, double angle) {
            Pose w = spun(body, angle);
            const double local[3] = {100, -25, -120};
            for (int i = 0; i < 3; ++i)
                w.T[i] = body.T[i] + body.R[i][0] * local[0] + body.R[i][1] * local[1] + body.R[i][2] * local[2];
            return w;
        };
        TVol body = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 115, 60, 210, world_of(bodyNow), world_of(bodyWas));
        TVol wheel = volume(SQVFR_VOLUME_CYLINDER, 0, 0, 0, 33, 13, 0, world_of(onBody(bodyNow, 1.6)),
                            world_of(onBody(bodyWas, 0.5)));
        TVol bodySurface = body, wheelSurface = wheel;
        bodySurface.e[0] = 100, bodySurface.e[1] = 50, bodySurface.e[2] = 200;
        wheelSurface.e[0] = 31, wheelSurface.e[1] = 12;
        TView side = cm;
        side.V = view_of(cam(40, -5, 0, 250, 150, -250)), side.Vb = view_of(cam(39, -5, 0, 250, 150, -240));
        const std::vector<float> depth = render_depth(side, {bodySurface, wheelSurface}, 1.0, 6000);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const std::vector<TVol> vols = {body, wheel};
        Call call;
        std::vector<TVol> first = vols;
        for (TVol& v : first) v.now = v.before;
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), side, first, SQVFR_VECTORS_UPSCALER, 2, false);
        run(rig, h, call);
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), side, vols, SQVFR_VECTORS_UPSCALER, 2, false);
        const std::vector<float> got = run(rig, h, call);
        const Errors e = compare(got, side, vols, depth);
        char also[96];
        std::snprintf(also, sizeof(also), " wheel pixels=%d body pixels=%d", e.perCount[1], e.perCount[0]);
        vgate("volumes: centimetres: a wheel in a body's volume (the smaller wins), the core's copy, default move",
              (std::max)(e.per[0], e.per[1]), (std::max)(e.perLargest[0], e.perLargest[1]),
              e.perCount[1] > 30 && e.perCount[0] > 200, also);
        std::vector<TVol> noWheel = vols;
        noWheel[1].hasBefore = false;  // (its pixels take the body's motion)
        control("volumes: centimetres, the wheel left out", compare(got, side, noWheel, depth).all, e.perLargest[1]);

        simqvfr::vectors::session_ended();
        const double step = 300.0 / 45.0;
        TVol fast = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 2.2f, 0.7f, 1.0f, world_of(pose(90, 0, 0, -1.5, 1.0, -9)),
                           world_of(pose(90, 0, 0, -1.5 - step, 1.0, -9)));
        const std::vector<float> fdepth = render_depth(t, {fast}, 0.97, bg);
        const ComPtr<ID3D11Texture2D> ftex = depth_of(rig, L, fdepth);
        std::vector<TVol> fFirst = {fast};
        fFirst[0].now = fFirst[0].before;
        SqvfrVectorsOut out{};
        std::vector<float> fgot;
        for (int pass = 0; pass < 2; ++pass) {
            simqvfr::vectors::session_ended();
            simqvfr::vectors::frame_ended();
            make_call(call, ftex.Get(), t, fFirst, SQVFR_VECTORS_UPSCALER, 3, false);
            if (pass) call.in.volumeMaxMove = 3;
            run(rig, h, call);
            simqvfr::vectors::frame_ended();
            make_call(call, ftex.Get(), t, {fast}, SQVFR_VECTORS_UPSCALER, 3, false);
            if (pass) call.in.volumeMaxMove = 3;
            for (int i = 0; i < 4; ++i) fgot = run(rig, h, call, &out), rig.context->Flush();
            const Errors f = compare(fgot, t, {fast}, fdepth);
            static double fastLargest = 0;
            if (!pass) {
                fastLargest = f.objectLargest;
                char a2[64];
                std::snprintf(a2, sizeof(a2), " late: paired=%d jumped=%d", out.volumesPaired, out.volumesJumped);
                vgate("volumes: a fast object (300 units a second at 45 calls a second) paired by default", f.object,
                      f.objectLargest, out.volumesPaired == 1 && f.objectPixels > 300, a2);
            } else {
                control("volumes: the fast object with volumeMaxMove 3", f.object, fastLargest);
            }
        }
    }

    // 17. The log doesn't flood when counts change: a volume count over the limit that changes every frame is said once
    // (its key has no numbers) while every call skips the extra volumes; a count under the limit that changes every
    // frame (objects entering and leaving) says its form line once and the late probe line only at its changes of kind.
    {
        simqvfr::vectors::session_ended();
        const size_t start = read_text(log).size();
        const std::vector<float> depth = render_depth(t, {}, 1.0, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const std::vector<TVol> base = four();
        bool everySkipped = true;
        for (unsigned frame = 0; frame < 20; ++frame) {
            simqvfr::vectors::frame_ended();
            std::vector<TVol> lots(260 + frame, base[0]);
            Call call;
            make_call(call, tex.Get(), t, lots, SQVFR_VECTORS_UPSCALER, 3, true);
            SqvfrVectorsOut out{};
            run(rig, h, call, &out);
            everySkipped = everySkipped && out.volumesSkipped == static_cast<int32_t>(4 + frame);
            std::vector<TVol> some(2 + (frame * 7) % 11, base[1]);
            Call varying;
            make_call(varying, tex.Get(), t, some, SQVFR_VECTORS_UPSCALER, 2, true);
            run(rig, h, varying);
            rig.context->Flush();
        }
        const std::string text = read_text(log).substr(start);
        const auto count = [&](const char* a, const char* b) {
            size_t n = 0;
            for (size_t at = text.find(a); at != std::string::npos; at = text.find(a, at + 1)) {
                const size_t end = text.find('\n', at);
                n += text.substr(at, end - at).find(b) != std::string::npos ? 1 : 0;
            }
            return n;
        };
        const size_t issues = count("view 3 (upscaler): volumes: volumeCount ", "");
        const size_t forms3 = count("view 3 (upscaler): volumes: ", " handed, ");
        const size_t forms2 = count("view 2 (upscaler): volumes: ", " handed, ");
        const size_t probes2 = count("view 2 (upscaler): volumes (read back", "");
        char line[300];
        std::snprintf(line, sizeof(line),
                      "vectors: counts changing every frame (20 frames): the over-the-limit issue said %zu time(s) "
                      "(skipped every call: %s), form lines %zu and %zu, probe lines %zu",
                      issues, everySkipped ? "yes" : "no", forms3, forms2, probes2);
        check(issues == 1 && everySkipped && forms3 == 1 && forms2 == 1 && probes2 <= 2, line);
    }

    // 18. Cameras: a view whose last column is off by a float's rounding, and one that isn't affine at all (the
    // view x projection handed as the view, an identity projection): both take the general inverse, as the world's pass
    // does (one view, one path in both passes), right at this scale; the late count and the probe line say so. Control:
    // the world's vectors on the objects.
    {
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        for (int pass = 0; pass < 2; ++pass) {
            simqvfr::vectors::session_ended();
            Call call;
            make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
            if (pass == 0) {
                call.in.viewMatrix[15] = 1 + 1e-7, call.in.viewMatrix[3] = 1e-9;
                call.in.viewMatrixBefore[15] = 1 - 1e-7;
            } else {
                const M4 vp = dlss::mul(t.V, t.P), vpb = dlss::mul(t.Vb, t.Pb);
                for (int i = 0; i < 16; ++i)
                    call.in.viewMatrix[i] = vp[i], call.in.viewMatrixBefore[i] = vpb[i],
                    call.in.projection[i] = call.in.projectionBefore[i] = (i % 5 == 0) ? 1 : 0;
            }
            SqvfrVectorsOut out{};
            std::vector<float> got;
            for (int i = 0; i < 4; ++i) got = run(rig, h, call, &out), rig.context->Flush();
            const Errors e = compare(got, t, vols, depth);
            char also[64];
            std::snprintf(also, sizeof(also), " late: paired=%d general=%d", out.volumesPaired, out.volumesGeneral);
            if (pass == 0) {
                vgate(
                    "volumes: a view off affine by a float's rounding takes the general inverse, as the world's pass "
                    "does",
                    e.object, e.objectLargest, out.volumesPaired == 4 && out.volumesGeneral == 4, also);
            } else {
                vgate("volumes: a view that isn't affine takes the general inverse", e.object, e.objectLargest,
                      out.volumesPaired == 4 && out.volumesGeneral == 4 &&
                          log_has(log, "4 paired (0 through a parent, 4 through the general inverse)"),
                      also);
                std::vector<TVol> none = vols;
                for (TVol& v : none) v.hasBefore = false;
                control("volumes: the view that isn't affine", compare(got, t, none, depth).all, e.objectLargest);
            }
        }
    }

    // 19. The precision self-tests: their lines say the volumes' and the GPU cameras' precise arithmetic holds on this
    // device. The same volume self-test shader compiled now with `precise` holds; compiled with it defined away (the
    // compiler free to reassociate, as a driver ignoring it would be) it doesn't: the GPU test can fail. Control too:
    // the check fed what naive float arithmetic gives.
    {
        const simqvfr::vectors::SelfTest st = simqvfr::vectors::self_test();
        float naive[16] = {};
        naive[0] = st.in[0] + st.in[1], naive[1] = 0;  // (reassociated: (a - (s - (s - a))) + ... folds to 0)
        naive[2] = st.in[2] * st.in[3], naive[3] = 0;
        for (int j = 0; j < 3; ++j) {
            float s = st.in[32 + j];
            for (int i = 0; i < 3; ++i) s += st.in[28 + i] * st.in[16 + i * 4 + j];
            naive[4 + j] = s;
        }
        double worst = 0;
        const bool naiveHolds = simqvfr::vectors::self_test_holds(naive, st, worst);
        check(log_has(log, "vectors: the volume shaders' precise arithmetic holds on this device") &&
                  log_has(log, "vectors: the GPU cameras' precise arithmetic holds on this device"),
              "vectors: the volume shaders' and the GPU cameras' self-tests say the precise arithmetic holds here");
        char line[240];
        std::snprintf(line, sizeof(line), "vectors self-test control: naive float arithmetic is %.3g units off -> %s",
                      worst, naiveHolds ? "PASSED (the check can't tell)" : "FAIL as it must");
        check(!naiveHolds, line);
        float with[16] = {}, without[16] = {};
        double wWorst = 0, woWorst = 0;
        const bool ranWith = simqvfr::vectors::self_test_compiled(rig.context.Get(), true, with);
        const bool ranWithout = simqvfr::vectors::self_test_compiled(rig.context.Get(), false, without);
        const bool holdsWith = ranWith && simqvfr::vectors::self_test_holds(with, st, wWorst);
        const bool holdsWithout = ranWithout && simqvfr::vectors::self_test_holds(without, st, woWorst);
        std::snprintf(line, sizeof(line),
                      "vectors self-test on the GPU: with precise %s (%.3g units off, the sum's error %g); without it "
                      "%s (%.3g units off, the sum's error %g) -> %s",
                      holdsWith ? "holds" : "fails", wWorst, with[1], holdsWithout ? "holds" : "fails", woWorst,
                      without[1], holdsWith && ranWithout && !holdsWithout ? "PASS" : "CHECK");
        check(holdsWith && ranWithout && !holdsWithout, line);
        // The cameras' check: the answer of a relative translation computed in floats the plain way fails it.
        const simqvfr::vectors::CameraSelfTest ct = simqvfr::vectors::camera_self_test();
        float plain[4] = {0, 0, 0, 1};
        for (int j = 0; j < 3; ++j) {  // tb - t x (I + D) in floats: the kilometres meet first
            float tId = 0;
            for (int i = 0; i < 3; ++i) {
                float m = 0;
                for (int k = 0; k < 3; ++k)
                    m += ct.in[k * 4 + i] * ct.in[16 + k * 4 + j];  // (A^T = A^-1 for a rotation)
                tId += ct.in[12 + i] * m;
            }
            plain[j] = ct.in[28 + j] - tId;
        }
        double cWorst = 0;
        const bool plainHolds = simqvfr::vectors::camera_self_test_holds(plain, ct, cWorst);
        std::snprintf(line, sizeof(line), "vectors cameras' self-test control: plain floats are %.3g units off -> %s",
                      cWorst, plainHolds ? "PASSED (the check can't tell)" : "FAIL as it must");
        check(!plainHolds, line);
    }

    // 20. Pairing by nearest skips volumes it can't use in both directions: a singular volume of this frame nearer to
    // A's frame before than A (it must not claim it), and a singular one of the frame before nearer to A than A's own
    // (it must not be picked). A pairs. Control: A's pixels against the world's vectors.
    {
        simqvfr::vectors::session_ended();
        TVol a = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.8f, 0.5f, 1.0f, world_of(pose(5, 0, 0, -1.0, 1.0, -7.0)),
                        world_of(pose(0, 0, 0, -1.3, 1.0, -7.0)));
        a.group = 5;
        TVol x = a, y = a;  // singular (all scale gone), placed nearest
        x.now = world_of(pose(0, 0, 0, -1.29, 1.0, -7.0)), y.now = world_of(pose(0, 0, 0, -1.01, 1.0, -7.0));
        for (int i : {0, 1, 2, 4, 5, 6, 8, 9, 10}) x.now[i] = 0, y.now[i] = 0;
        const std::vector<float> depth = render_depth(t, {a}, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        // The frame before: A's and Y (singular, near A now); this frame: A and X (singular, near A's frame before).
        TVol aWas = a, yWas = y;
        aWas.now = a.before, yWas.now = y.now;
        Call call;
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, {yWas, aWas}, SQVFR_VECTORS_UPSCALER, 0, false);
        call.in.volumeFlags = SQVFR_VECTORS_VOLUMES_PAIR_NEAREST;
        run(rig, h, call);
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, {x, a}, SQVFR_VECTORS_UPSCALER, 0, false);
        call.in.volumeFlags = SQVFR_VECTORS_VOLUMES_PAIR_NEAREST;
        SqvfrVectorsOut out{};
        std::vector<float> got;
        for (int i = 0; i < 4; ++i) got = run(rig, h, call, &out), rig.context->Flush();
        std::vector<TVol> truth = {x, a};
        truth[0].hasBefore = false;
        const Errors e = compare(got, t, truth, depth);
        char also[80];
        std::snprintf(also, sizeof(also), " late: paired=%d unusable=%d", out.volumesPaired, out.volumesNoInverse);
        vgate("volumes: pairing by nearest skips singular volumes both ways", e.object, e.objectLargest,
              out.volumesPaired == 1 && e.objectPixels > 300, also);
        std::vector<TVol> none = truth;
        none[1].hasBefore = false;
        control("volumes: pairing past singular volumes", compare(got, t, none, depth).all, e.objectLargest);
    }

    // 21. Cameras on the GPU without a camera for the frame before (the first call, no cameraBufferBefore): the world's
    // vectors are zero that frame and the volumes sit it out, said; their set is still kept, so the next frame (the
    // camera's copy and the volumes' own) pairs them: right vectors. Control: the next frame against the world's.
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        std::vector<TVol> first = vols;
        for (TVol& v : first) v.now = v.before;
        SqvfrVectorsOut out{}, next{};
        std::vector<float> got;
        for (int frame = 0; frame < 2; ++frame) {
            simqvfr::vectors::frame_ended();
            Call call;
            TView cams = t;
            if (frame == 0) cams.V = t.Vb;
            make_call(call, tex.Get(), cams, frame ? vols : first, SQVFR_VECTORS_UPSCALER, 1, false);
            GpuCameras keep;
            keep.now = camera_buffer(rig, call.in.viewMatrix, call.in.projection, false);
            call.in.cameraBuffer = keep.now.Get(), call.in.viewOffset = 0, call.in.projectionOffset = 64;
            got = run(rig, h, call, frame ? &next : &out);
        }
        check(out.volumesTaken == 0 && out.volumesSkipped == 4 &&
                  log_has(log, "volumes: no camera for the frame before (cameras on the GPU"),
              "vectors: GPU cameras without a frame before's camera: the volumes sit it out, said");
        const Errors e = compare(got, t, vols, depth);
        vgate("volumes: the frame after the cameras' first pairs with the volumes kept then", e.object, e.objectLargest,
              next.volumesTaken == 4 && next.volumesWithBefore == 4 && e.objectPixels > 500);
        std::vector<TVol> none = vols;
        for (TVol& v : none) v.hasBefore = false;
        control("volumes: the frame after the cameras' first", compare(got, t, none, depth).all, e.objectLargest);
    }

    // 22. Element sizes: a 40-byte element (up to `extents`: a box taken, a cylinder skipped for its missing axis) and
    // an 80-byte one (a future, larger element: garbage past ours ignored) make the same vectors as ours. Control: the
    // 40-byte array read with our size would be another array.
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        Call ours;
        make_call(ours, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 2, true);
        const std::vector<float> reference = run(rig, h, ours);
        std::vector<unsigned char> big(vols.size() * 80, 0xEE), small40(vols.size() * 40, 0);
        for (size_t i = 0; i < vols.size(); ++i) {
            SqvfrVectorsVolume v = to_sdk(vols[i]);
            v.size = 80;
            std::memcpy(&big[i * 80], &v, sizeof(v));
            v.size = 40;
            std::memcpy(&small40[i * 40], &v, 40);
        }
        Call wide = ours;
        wide.in.volumes = reinterpret_cast<const SqvfrVectorsVolume*>(big.data());
        const std::vector<float> wideGot = run(rig, h, wide);
        Call narrow40 = ours;
        narrow40.in.volumes = reinterpret_cast<const SqvfrVectorsVolume*>(small40.data());
        SqvfrVectorsOut out{};
        const std::vector<float> narrowGot = run(rig, h, narrow40, &out);
        std::vector<TVol> boxesOnly = vols;
        boxesOnly[2].hasBefore = boxesOnly[3].hasBefore = false;  // (capsule, cylinder: no axis, skipped)
        const Errors n = compare(narrowGot, t, boxesOnly, depth);
        check(!reference.empty() && wideGot == reference,
              "vectors: an 80-byte volume element (garbage past ours) makes the same vectors as ours");
        vgate("volumes: a 40-byte element: the box and ellipsoid taken, the capsule and cylinder skipped", n.all,
              n.largest, out.volumesTaken == 2 && out.volumesSkipped == 2);
        control("volumes: a 40-byte element", compare(narrowGot, t, vols, depth).object, n.largest);
    }

    // 23. Matrix indices: a body of three boxes sharing one matrix and a wheel with its own (two matrices for four
    // volumes) makes byte for byte the vectors of the same with each volume's matrix repeated, and the analytic ones; a
    // matrix index past the matrices skips that volume, said. Control: the wheel pointed at the body's matrix.
    {
        simqvfr::vectors::session_ended();
        const Pose bodyNow = pose(15, 0, 0, -0.5, 0.6, -7), bodyWas = pose(12, 0, 0, -0.2, 0.6, -7.4);
        const auto onBody = [](const Pose& body, double angle) {
            Pose w = spun(body, angle);
            const double local[3] = {1.0, -0.25, -1.2};
            for (int i = 0; i < 3; ++i)
                w.T[i] = body.T[i] + body.R[i][0] * local[0] + body.R[i][1] * local[1] + body.R[i][2] * local[2];
            return w;
        };
        const M4 bn = world_of(bodyNow), bw = world_of(bodyWas);
        std::vector<TVol> vols = {volume(SQVFR_VOLUME_BOX, 0, 0, -1.4f, 1.15f, 0.6f, 0.7f, bn, bw),
                                  volume(SQVFR_VOLUME_BOX, 0, 0, 0, 1.15f, 0.6f, 0.7f, bn, bw),
                                  volume(SQVFR_VOLUME_BOX, 0, 0, 1.4f, 1.15f, 0.6f, 0.7f, bn, bw),
                                  volume(SQVFR_VOLUME_CYLINDER, 0, 0, 0, 0.33f, 0.13f, 0,
                                         world_of(onBody(bodyNow, 1.6)), world_of(onBody(bodyWas, 0.5)))};
        TVol bodySurface = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 1.0f, 0.5f, 2.0f, bn, bw);
        TVol wheelSurface = vols[3];
        wheelSurface.e[0] = 0.31f, wheelSurface.e[1] = 0.12f;
        TView side = t;
        side.V = view_of(cam(40, -5, 0, 2.5, 1.5, -2.5)), side.Vb = view_of(cam(39, -5, 0, 2.5, 1.5, -2.4));
        const std::vector<float> depth = render_depth(side, {bodySurface, wheelSurface}, 1.0, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        Call repeated;
        make_call(repeated, tex.Get(), side, vols, SQVFR_VECTORS_UPSCALER, 0, true);
        const std::vector<float> reference = run(rig, h, repeated);
        Call shared = repeated;
        for (int i = 0; i < 3; ++i) shared.volumes[i].matrix = 1;
        shared.volumes[3].matrix = 2;
        std::vector<double> nowM(bn.begin(), bn.end()), wasM(bw.begin(), bw.end());
        nowM.insert(nowM.end(), vols[3].now.begin(), vols[3].now.end());
        wasM.insert(wasM.end(), vols[3].before.begin(), vols[3].before.end());
        shared.in.volumes = shared.volumes.data();
        shared.in.volumeMatrices = nowM.data(), shared.in.volumeMatricesBefore = wasM.data();
        shared.in.volumeMatrixCount = 2;
        const std::vector<float> got = run(rig, h, shared);
        const Errors e = compare(got, side, vols, depth);
        check(!reference.empty() && got == reference,
              "vectors: four volumes on two matrices (three sharing the body's) make byte for byte the vectors of "
              "each volume's own copy");
        vgate("volumes: volumes sharing a matrix (a body of three boxes, a wheel)", e.object, e.objectLargest,
              e.objectPixels > 500);
        Call wrong = shared;
        wrong.volumes[3].matrix = 1;
        wrong.in.volumes = wrong.volumes.data();
        control("volumes: the wheel on the body's matrix", compare(run(rig, h, wrong), side, vols, depth).per[3],
                e.perLargest[3]);
        Call past = shared;
        past.volumes[3].matrix = 5;
        past.in.volumes = past.volumes.data();
        SqvfrVectorsOut out{};
        run(rig, h, past, &out);
        check(out.volumesTaken == 3 && out.volumesSkipped == 1 &&
                  log_has(log, "volumes: a volume skipped: a matrix index past the matrices handed"),
              "vectors: a matrix index past the matrices skips that volume, said");
    }

    // 24. A gap mid-session: paired, then a frame without a call, then a call with no frame before (the world's), then
    // paired again. Control: the gap call's vectors against the paired answer.
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        std::vector<TVol> first = vols, none = vols;
        for (TVol& v : first) v.now = v.before;
        for (TVol& v : none) v.hasBefore = false;
        Call call;
        const auto frame = [&](const std::vector<TVol>& v) {
            simqvfr::vectors::frame_ended();
            make_call(call, tex.Get(), t, v, SQVFR_VECTORS_UPSCALER, 3, false);
            return run(rig, h, call);
        };
        frame(first);
        const Errors paired = compare(frame(vols), t, vols, depth);
        frame(first);
        simqvfr::vectors::frame_ended();                   // (a frame without a call)
        const std::vector<float> afterGap = frame(first);  // (the next one then moves on from here, to `vols`)
        const Errors gap = compare(afterGap, t, none, depth);
        const Errors again = compare(frame(vols), t, vols, depth);
        vgate("volumes: before a gap, paired", paired.object, paired.objectLargest, paired.objectPixels > 500);
        vgate("volumes: after a gap, no frame before (the world's)", gap.all, gap.largest);
        vgate("volumes: the frame after the gap, paired again", again.object, again.objectLargest,
              again.objectPixels > 500);
        control("volumes: after a gap", compare(afterGap, t, vols, depth).object, paired.objectLargest);
    }

    // 25. vectors_service_log: the late probe's line again every 90 calls. Control: without it, only its changes.
    {
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        size_t counts[2] = {};
        for (int verbose = 1; verbose >= 0; --verbose) {
            simqvfr::vectors::session_ended();
            simqvfr::vectors::set_verbose(verbose == 1);
            const size_t before = read_text(log).size();
            for (int frame = 0; frame < 200; ++frame) {
                simqvfr::vectors::frame_ended();
                Call call;
                make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_FRAMEGEN, 1, true);
                run(rig, h, call);
                rig.context->Flush();
            }
            const std::string text = read_text(log).substr(before);
            for (size_t at = text.find("view 1 (frame generation): volumes (read back"); at != std::string::npos;
                 at = text.find("view 1 (frame generation): volumes (read back", at + 1))
                ++counts[verbose];
        }
        simqvfr::vectors::set_verbose(false);
        char line[200];
        std::snprintf(line, sizeof(line),
                      "vectors: the late probe's line over 200 calls: %zu with vectors_service_log, %zu without",
                      counts[1], counts[0]);
        check(counts[1] >= counts[0] + 2 && counts[0] >= 1, line);
    }

    // 26. Pairing by nearest: a volume whose group has none in the frame before (unpaired, the world's) beside a
    // paired one; a group whose count changes (three, then two: both paired right); three of a group in a tight bunch
    // (1.2 units apart) moving 0.2 (all right) and 0.7 (more than half their spacing: what mutual nearest decides, as
    // the rule worked out here on the CPU says, and no other).
    {
        const auto box = [](double x, double was, uint32_t group) {
            TVol v = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.4f, 0.4f, 0.4f, world_of(pose(0, 0, 0, x, 1.0, -6)),
                            world_of(pose(0, 0, 0, was, 1.0, -6)));
            v.group = group;
            return v;
        };
        const auto twoFrames = [&](const std::vector<TVol>& before, const std::vector<TVol>& now,
                                   const std::vector<float>& depth, ID3D11Texture2D* tex) {
            simqvfr::vectors::session_ended();
            Call call;
            simqvfr::vectors::frame_ended();
            make_call(call, tex, t, before, SQVFR_VECTORS_UPSCALER, 0, false);
            call.in.volumeFlags = SQVFR_VECTORS_VOLUMES_PAIR_NEAREST;
            run(rig, h, call);
            simqvfr::vectors::frame_ended();
            make_call(call, tex, t, now, SQVFR_VECTORS_UPSCALER, 0, false);
            call.in.volumeFlags = SQVFR_VECTORS_VOLUMES_PAIR_NEAREST;
            std::vector<float> got;
            for (int i = 0; i < 3; ++i) got = run(rig, h, call), rig.context->Flush();
            (void)depth;
            return got;
        };
        const auto at_was = [](std::vector<TVol> v) {
            for (TVol& x : v) x.now = x.before;
            return v;
        };
        {  // an empty group beside a paired one
            const std::vector<TVol> now = {box(-1.5, -1.6, 1), box(1.5, 1.4, 2)};
            const std::vector<TVol> was = {at_was(now)[0]};
            const std::vector<float> depth = render_depth(t, now, 0.97, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            const std::vector<float> got = twoFrames(was, now, depth, tex.Get());
            std::vector<TVol> truth = now;
            truth[1].hasBefore = false;
            const Errors e = compare(got, t, truth, depth);
            vgate("volumes: by nearest, a group with none in the frame before (the world's) beside a paired one", e.all,
                  e.largest, e.perCount[0] > 100);
            control("volumes: by nearest, an empty group", compare(got, t, now, depth).per[1], e.largest);
        }
        {  // a changing count
            const std::vector<TVol> now = {box(-1.9, -2.0, 3), box(2.1, 2.0, 3)};
            const std::vector<TVol> was = {at_was({box(-2.0, -2.0, 3)})[0], at_was({box(0, 0, 3)})[0],
                                           at_was({box(2.0, 2.0, 3)})[0]};
            const std::vector<float> depth = render_depth(t, now, 0.97, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            const std::vector<float> got = twoFrames(was, now, depth, tex.Get());
            const Errors e = compare(got, t, now, depth);
            vgate("volumes: by nearest, three of a group then two: both paired right", e.object, e.objectLargest,
                  e.objectPixels > 200);
            std::vector<TVol> wrong = now;  // (paired with the middle one instead)
            wrong[0].before = wrong[1].before = world_of(pose(0, 0, 0, 0, 1.0, -6));
            control("volumes: by nearest, a changing count", compare(got, t, wrong, depth).object, e.objectLargest);
        }
        for (const double move : {0.2, 0.7}) {  // a tight bunch
            std::vector<TVol> now;
            for (int i = 0; i < 3; ++i) now.push_back(box(-1.2 + 1.2 * i + move, -1.2 + 1.2 * i, 4));
            const std::vector<TVol> was = at_was(now);
            const std::vector<float> depth = render_depth(t, now, 0.97, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            const std::vector<float> got = twoFrames(was, now, depth, tex.Get());
            // Mutual nearest on the CPU (ties to the lower index), as the shader's rule.
            std::vector<TVol> truth = now;
            int paired = 0;
            for (int i = 0; i < 3; ++i) {
                const auto dist = [&](int a, int b) { return std::fabs(now[a].now[12] - was[b].now[12]); };
                int j = 0;
                for (int k = 1; k < 3; ++k)
                    if (dist(i, k) < dist(i, j)) j = k;
                int back = 0;
                for (int k = 1; k < 3; ++k)
                    if (dist(k, j) < dist(back, j)) back = k;
                if (back == i) {
                    truth[i].before = was[j].now, ++paired;
                } else {
                    truth[i].hasBefore = false;
                }
            }
            const Errors e = compare(got, t, truth, depth);
            char rung[160], also[48];
            std::snprintf(rung, sizeof(rung),
                          "volumes: by nearest, three in a tight bunch (1.2 apart) moving %.1f: as mutual nearest "
                          "decides",
                          move);
            std::snprintf(also, sizeof(also), " paired by the rule=%d", paired);
            vgate(rung, e.all, e.largest, e.perCount[0] + e.perCount[1] + e.perCount[2] > 0 || paired == 0, also);
        }
    }

    // 27. Frame generation with the car driving, the head moving in it and objects moving: the head's motion (a point
    // fixed in the car) taken out of the objects' vectors. Control: the head left in.
    {
        simqvfr::vectors::session_ended();
        const Cam headWas = yaw_cam(0, 0, 1.2, 0), headIs = yaw_cam(2, 0.01, 1.2, -0.02);
        const double carNow = -0.5;  // the car (the tracking space) moved 0.5 forward in the world
        TView world{L, view_of(yaw_cam(2, 0.01, 1.2, -0.02 + carNow)), view_of(yaw_cam(0, 0, 1.2, 0)),
                    lens_projection(L, 0, 0.1), lens_projection(L, 0, 0.1)};
        TView tracking = world;
        tracking.V = view_of(headIs), tracking.Vb = view_of(headWas);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(2, qn[0]), quat_of(2, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.01f, 1.2f, -0.02f}, {0.074f, 1.2f, -0.02f}};
        std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(world, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        Call call;
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qb, tb);
        TView first = world;
        first.V = first.Vb;
        make_call(call, tex.Get(), first, vols, SQVFR_VECTORS_FRAMEGEN, 0, true);
        call.in.removeHead = 1;
        run(rig, h, call);
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qn, tn);
        make_call(call, tex.Get(), world, vols, SQVFR_VECTORS_FRAMEGEN, 0, true);
        call.in.removeHead = 1;
        SqvfrVectorsOut out{};
        const std::vector<float> got = run(rig, h, call, &out);
        // Expected: the object's (or the world's) vector less what a point fixed in the car does.
        M4 inv, hinv;
        dlss::invert(drawn(world), inv);
        dlss::invert(drawn(tracking), hinv);
        double worst = 0, largest = 0, headLeft = 0;
        for (unsigned row = 0; row < L.h; ++row)
            for (unsigned col = 0; col < L.w; ++col) {
                double ex, ey, hx = 0, hy = 0;
                int which, unused;
                if (!expect(world, inv, vols, depth, col, row, ex, ey, which) ||
                    !expect(tracking, hinv, {}, depth, col, row, hx, hy, unused))
                    continue;
                const float* g = &got[(static_cast<size_t>(row) * L.w + col) * 2];
                worst = (std::max)(worst, std::hypot(g[0] - (ex - hx), g[1] - (ey - hy)));
                largest = (std::max)(largest, std::hypot(ex - hx, ey - hy));
                if (which >= 0) headLeft = (std::max)(headLeft, std::hypot(g[0] - ex, g[1] - ey));
            }
        vgate("volumes: frame generation, the car driving, the head moving, objects moving: the head taken out", worst,
              largest, out.headRemoved == 1 && got.size() == static_cast<size_t>(L.w) * L.h * 2);
        control("volumes: frame generation with the car driving, the head left in", headLeft, largest);
    }

    // 28. More refusals of a buffer, each said, the world's vectors made: a frame before's buffer of another device
    // (the core's own copy used instead), a structured buffer, an offset that runs past the buffer's end. Control: the
    // same call with a good buffer takes the volumes.
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        Call call;
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
        const ComPtr<ID3D11Buffer> good = matrix_buffer(rig, call.now, 0, 64, false);
        call.in.volumeMatrices = call.in.volumeMatricesBefore = nullptr;
        call.in.volumeBuffer = good.Get(), call.in.volumeStride = 64;
        ComPtr<ID3D11Device> other;
        ComPtr<ID3D11DeviceContext> otherContext;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &other, nullptr,
                          &otherContext);
        Rig otherRig{other, otherContext};
        const ComPtr<ID3D11Buffer> foreign = other ? matrix_buffer(otherRig, call.before, 0, 64, false) : nullptr;
        call.in.volumeBufferBefore = foreign.Get();
        SqvfrVectorsOut out{};
        check(foreign && !run(rig, h, call, &out).empty() && out.volumesTaken == 4 &&
                  log_has(log,
                          "volumes: the frame before's volume buffer belongs to another device than the "
                          "context's: the core's own copy used instead"),
              "vectors: a frame before's volume buffer of another device: the core's own copy used instead, said");
        call.in.volumeBufferBefore = nullptr;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 64 * 4, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, bd.StructureByteStride = 64;
        ComPtr<ID3D11Buffer> structured;
        rig.device->CreateBuffer(&bd, nullptr, &structured);
        call.in.volumeBuffer = structured.Get();
        check(structured && !run(rig, h, call, &out).empty() && out.volumesTaken == 0 &&
                  log_has(log,
                          "volumes: the volume buffer is a structured buffer (the core copies from a plain one): "
                          "none taken"),
              "vectors: a structured volume buffer: none taken, said, the world's vectors made");
        call.in.volumeBuffer = good.Get(), call.in.volumeOffset = 16;
        check(!run(rig, h, call, &out).empty() && out.volumesTaken == 0 &&
                  log_has(log,
                          "volumes: the volume buffer is 256 bytes: 4 matrices from byte 16 every 64 bytes don't "
                          "fit: none taken"),
              "vectors: a volume buffer offset that runs past its end: none taken, said");
        call.in.volumeOffset = 0;
        check(!run(rig, h, call, &out).empty() && out.volumesTaken == 4,
              "vectors volumes control: the same call with a good buffer takes the 4 volumes");
    }

    // 30. Parents. A vehicle moving 1.67 units a frame (60 m/s at 36 real frames a second) with two wheels of one model
    // (one group) 2.7 apart along the motion: by nearest in the world the rear wheel now is nearer to the front wheel's
    // place before (1.03) than to its own (1.67), a mutual and wrong pair under any sane move limit (the control); with
    // the body as their parent each wheel pairs in the body's space, right. Then three such vehicles in a line (their
    // bodies paired by nearest, their wheels through them); a wheel whose parent is skipped or can't be used (no pair:
    // the world's); a parent index past the volumes and a loop (those volumes skipped, said, the rest taken); and an
    // older element without the parent field (60 bytes cut to 56) behaving as before, byte for byte.
    {
        const double step = 1.67;
        struct Vehicle {
            TVol body, front, rear;
        };
        const auto vehicle = [&](double x) {  // its body at x now (x - step before), wheels on the camera's side
            Vehicle v;
            const Pose now = pose(0, 0, 0, x, 0.6, -7), was = pose(0, 0, 0, x - step, 0.6, -7);
            v.body = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 2.3f, 0.7f, 1.0f, world_of(now), world_of(was));
            v.body.group = 10;
            const auto wheel = [&](double lx) {
                TVol w = volume(SQVFR_VOLUME_CYLINDER, static_cast<float>(lx), -0.35f, 0.95f, 0.34f, 0.13f, 0,
                                world_of(now), world_of(was));
                w.ax[0] = 0, w.ax[2] = 1;  // (the axle across the car)
                w.group = 20;
                return w;
            };
            v.front = wheel(1.35), v.rear = wheel(-1.35);
            return v;
        };
        const auto surfaces = [](const std::vector<Vehicle>& vs) {
            std::vector<TVol> out;
            for (const Vehicle& v : vs) {
                TVol b = v.body, f = v.front, r = v.rear;
                b.e[0] = 2.2f, b.e[1] = 0.6f, b.e[2] = 0.85f;
                f.e[0] = r.e[0] = 0.31f, f.e[1] = r.e[1] = 0.11f;
                out.push_back(b), out.push_back(f), out.push_back(r);
            }
            return out;
        };
        // The list: per vehicle body, front, rear; `parents` the wheels' parent (their body).
        const auto list = [](const std::vector<Vehicle>& vs, bool atBefore) {
            std::vector<TVol> out;
            for (const Vehicle& v : vs)
                for (TVol x : {v.body, v.front, v.rear}) {
                    if (atBefore) x.now = x.before;
                    out.push_back(x);
                }
            return out;
        };
        const auto withParents = [](Call& call, size_t vehicles) {
            for (size_t i = 0; i < vehicles; ++i)
                call.volumes[i * 3 + 1].parent = call.volumes[i * 3 + 2].parent = static_cast<uint32_t>(i * 3 + 1);
            call.in.volumes = call.volumes.data();
        };
        const auto twoFrames = [&](const std::vector<Vehicle>& vs, bool parents, const std::vector<float>& depth,
                                   ID3D11Texture2D* tex, SqvfrVectorsOut& out, uint32_t elementSize = 0,
                                   const std::function<void(Call&)>& edit = nullptr) {
            simqvfr::vectors::session_ended();
            std::vector<float> got;
            std::vector<std::vector<unsigned char>> keep;
            for (int frame = 0; frame < 2; ++frame) {
                simqvfr::vectors::frame_ended();
                Call call;
                make_call(call, tex, t, list(vs, frame == 0), SQVFR_VECTORS_UPSCALER, 0, false);
                call.in.volumeFlags = SQVFR_VECTORS_VOLUMES_PAIR_NEAREST;
                if (parents) withParents(call, vs.size());
                if (edit) edit(call);
                if (elementSize) {  // the same volumes as an array of another element size
                    keep.emplace_back(call.volumes.size() * elementSize, static_cast<unsigned char>(0));
                    for (size_t i = 0; i < call.volumes.size(); ++i) {
                        SqvfrVectorsVolume v = call.volumes[i];
                        v.size = elementSize;
                        std::memcpy(&keep.back()[i * elementSize], &v, (std::min)(size_t(elementSize), sizeof(v)));
                    }
                    call.in.volumes = reinterpret_cast<const SqvfrVectorsVolume*>(keep.back().data());
                }
                for (int i = 0; i < (frame ? 4 : 1); ++i) got = run(rig, h, call, &out), rig.context->Flush();
            }
            (void)depth;
            return got;
        };
        double pairedLargest = 0;  // (the wheels' largest vector when paired: the controls below measure against it)
        // One vehicle: wrong without a parent (the control), right with one.
        {
            const std::vector<Vehicle> one = {vehicle(0.5)};
            const std::vector<float> depth = render_depth(t, surfaces(one), 1.0, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            const std::vector<TVol> truth = list(one, false);
            SqvfrVectorsOut out{};
            const std::vector<float> withP = twoFrames(one, true, depth, tex.Get(), out);
            const Errors e = compare(withP, t, truth, depth);
            pairedLargest = (std::max)(e.perLargest[1], e.perLargest[2]);
            char also[96];
            std::snprintf(also, sizeof(also), " wheel pixels=%d,%d late: paired=%d through a parent=%d", e.perCount[1],
                          e.perCount[2], out.volumesPaired, out.volumesThroughParent);
            vgate(
                "volumes: parents: two wheels of one model 2.7 apart along a 1.67-a-frame motion, paired in the "
                "body's space",
                (std::max)(e.per[1], e.per[2]), (std::max)(e.perLargest[1], e.perLargest[2]),
                e.perCount[1] > 30 && e.perCount[2] > 30 && out.volumesPaired == 3 && out.volumesThroughParent == 2,
                also);
            const std::vector<float> without = twoFrames(one, false, depth, tex.Get(), out);
            const Errors c = compare(without, t, truth, depth);
            control("volumes: parents: the same wheels by nearest in the world (no parent)",
                    (std::max)(c.per[1], c.per[2]), (std::max)(e.perLargest[1], e.perLargest[2]));
            check(out.volumesPaired == 2 && out.volumesJumped == 0 && out.volumesUnpaired == 1,
                  "vectors: without parents the rear wheel pairs with the front wheel's place (1.03 apart, under the "
                  "move "
                  "limit) and the front one is left without a pair: 2 paired (body, rear wheel: wrong), 0 jumped");
            // An older element (56 bytes: no parent field), the parents set past it: as without parents.
            const std::vector<float> older = twoFrames(one, true, depth, tex.Get(), out, 56);
            check(!older.empty() && older == without,
                  "vectors: an element cut before `parent` (56 bytes) behaves as before parents, byte for byte");
        }
        // Three vehicles in a line, 6 apart: bodies by nearest, wheels through them.
        {
            const std::vector<Vehicle> three = {vehicle(-6), vehicle(0), vehicle(6)};
            const std::vector<float> depth = render_depth(t, surfaces(three), 1.0, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            SqvfrVectorsOut out{};
            const std::vector<float> got = twoFrames(three, true, depth, tex.Get(), out);
            const std::vector<TVol> truth = list(three, false);
            const Errors e = compare(got, t, truth, depth);
            char also[80];
            std::snprintf(also, sizeof(also), " late: paired=%d through a parent=%d", out.volumesPaired,
                          out.volumesThroughParent);
            vgate("volumes: parents: three vehicles of one model in a line, bodies by nearest, wheels through them",
                  e.object, e.objectLargest, out.volumesPaired == 9 && out.volumesThroughParent == 6, also);
            const Errors c = compare(twoFrames(three, false, depth, tex.Get(), out), t, truth, depth);
            control("volumes: parents: the three vehicles' wheels without parents", c.object, e.objectLargest);
        }
        // A wheel whose parent is skipped (a shape out of range), and one whose parent can't be used (singular).
        for (int kind = 0; kind < 2; ++kind) {
            const std::vector<Vehicle> one = {vehicle(0.5)};
            const std::vector<float> depth = render_depth(t, surfaces(one), 1.0, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            std::vector<double> singular;
            SqvfrVectorsOut out{};
            const std::vector<float> got = twoFrames(one, true, depth, tex.Get(), out, 0, [&](Call& call) {
                if (kind == 0) {
                    call.volumes[0].shape = 9;
                } else {
                    for (int i : {0, 1, 2, 4, 5, 6, 8, 9, 10}) call.now[i] = 0;  // (the body's matrix: no scale)
                    call.in.volumeMatrices = call.now.data();
                }
                call.in.volumes = call.volumes.data();
            });
            std::vector<TVol> truth = list(one, false);
            for (TVol& v : truth) v.hasBefore = false;  // (body unusable; wheels without a parent's pair)
            const Errors e = compare(got, t, truth, depth);
            char rung[160], also[64];
            std::snprintf(rung, sizeof(rung), "volumes: parents: wheels whose parent is %s have no pair (the world's)",
                          kind == 0 ? "skipped" : "singular");
            std::snprintf(also, sizeof(also), " late: paired=%d unpaired=%d", out.volumesPaired, out.volumesUnpaired);
            vgate(rung, e.all, e.largest, out.volumesPaired == 0 && out.volumesUnpaired == 2, also);
            control(rung, compare(got, t, list(one, false), depth).object, pairedLargest);
        }
        // A parent index past the volumes and a loop: those volumes skipped, said, the rest taken.
        {
            const std::vector<Vehicle> one = {vehicle(0.5)};
            const std::vector<float> depth = render_depth(t, surfaces(one), 1.0, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            SqvfrVectorsOut out{};
            twoFrames(one, false, depth, tex.Get(), out, 0, [](Call& call) {
                call.volumes[1].parent = 99;  // past the volumes
                call.volumes.push_back(call.volumes[2]), call.volumes.push_back(call.volumes[2]);
                call.volumes[3].parent = 5, call.volumes[4].parent = 4;  // a loop
                call.now.insert(call.now.end(), call.now.begin() + 32, call.now.begin() + 48);
                call.now.insert(call.now.end(), call.now.begin() + 32, call.now.begin() + 48);
                call.in.volumes = call.volumes.data(), call.in.volumeCount = 5;
                call.in.volumeMatrices = call.now.data();
            });
            check(out.volumesTaken == 2 && out.volumesSkipped == 3 &&
                      log_has(log, "volumes: a volume skipped: a parent index past the volumes, or its own") &&
                      log_has(log, "volumes: a volume skipped: a parent chain that loops or runs deeper than 4"),
                  "vectors: a parent index past the volumes and a loop skip those volumes, said; the rest taken");
        }
        // A skipped volume's own parent index is range-checked too (an ok volume names the skipped one as its parent
        // and the walk follows the skipped one's parent): a body with a shape out of range and parent 100, its wheels
        // naming it; and a wheel naming parent 0x80000000. No access past the volumes: the call is made, the wheels
        // without a pair, the bad parent's wheel skipped, said.
        {
            const std::vector<Vehicle> one = {vehicle(0.5)};
            const std::vector<float> depth = render_depth(t, surfaces(one), 1.0, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            SqvfrVectorsOut out{};
            const std::vector<float> got = twoFrames(one, true, depth, tex.Get(), out, 0, [](Call& call) {
                call.volumes[0].shape = 9, call.volumes[0].parent = 100;
                call.in.volumes = call.volumes.data();
            });
            const std::vector<float> got2 = twoFrames(one, true, depth, tex.Get(), out, 0, [](Call& call) {
                call.volumes[2].parent = 0x80000000u;
                call.in.volumes = call.volumes.data();
            });
            check(!got.empty() && !got2.empty() && out.volumesTaken == 2 && out.volumesSkipped == 1 &&
                      log_has(log, "volumes: a volume skipped: a parent index past the volumes, or its own"),
                  "vectors: a skipped volume's parent 100 named through by its parts, and a parent 0x80000000: made, "
                  "no access past the volumes, the bad one skipped and said");
        }
        // A chain exactly 4 deep is taken (five passes of pairing), one 5 deep refused, said.
        {
            const std::vector<Vehicle> one = {vehicle(0.5)};
            const std::vector<float> depth = render_depth(t, surfaces(one), 1.0, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            SqvfrVectorsOut out{};
            twoFrames(one, false, depth, tex.Get(), out, 0, [](Call& call) {
                call.volumes.resize(1), call.now.resize(16);  // (the body alone, then its chain)
                SqvfrVectorsVolume part = call.volumes[0];
                part.extents[0] = part.extents[1] = part.extents[2] = 0.1f;
                std::vector<double> m(call.now.begin(), call.now.begin() + 16);
                for (uint32_t level = 1; level <= 5; ++level) {
                    part.group = 100 + level, part.parent = level == 1 ? 1 : static_cast<uint32_t>(call.volumes.size());
                    call.volumes.push_back(part);
                    call.now.insert(call.now.end(), m.begin(), m.end());
                }
                call.in.volumes = call.volumes.data(), call.in.volumeCount = static_cast<uint32_t>(call.volumes.size());
                call.in.volumeMatrices = call.now.data();
            });
            char line[200];
            std::snprintf(line, sizeof(line),
                          "vectors: a parent chain 4 deep taken and paired, 5 deep refused: taken=%d skipped=%d late "
                          "paired=%d through a parent=%d",
                          out.volumesTaken, out.volumesSkipped, out.volumesPaired, out.volumesThroughParent);
            check(out.volumesTaken == 5 && out.volumesSkipped == 1 && out.volumesPaired == 5 &&
                      out.volumesThroughParent == 4 &&
                      log_has(log, "volumes: a volume skipped: a parent chain that loops or runs deeper than 4"),
                  line);
        }
        // Parents with the frame before handed over (pairs by index: none through a parent), and with pairing by
        // nearest off (index pairing; parents ignored): right vectors, none counted through a parent.
        for (int kind = 0; kind < 2; ++kind) {
            const std::vector<Vehicle> one = {vehicle(0.5)};
            const std::vector<float> depth = render_depth(t, surfaces(one), 1.0, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            SqvfrVectorsOut out{};
            const std::vector<float> got = twoFrames(one, true, depth, tex.Get(), out, 0, [&](Call& call) {
                if (kind == 0)
                    call.in.volumeMatricesBefore = call.before.data();
                else
                    call.in.volumeFlags = 0;
            });
            const Errors e = compare(got, t, list(one, false), depth);
            char rung[160], also[64];
            std::snprintf(rung, sizeof(rung), "volumes: parents with %s: by index, none through a parent",
                          kind == 0 ? "the frame before handed over" : "pairing by nearest off");
            std::snprintf(also, sizeof(also), " late: paired=%d through a parent=%d", out.volumesPaired,
                          out.volumesThroughParent);
            vgate(rung, e.object, e.objectLargest, out.volumesPaired == 3 && out.volumesThroughParent == 0, also);
        }
        // A body paired whose wheels aren't (the frame before had the body alone): the wheels' pixels inside the
        // body's volume take the body's motion. Control: the wheels' own (wrongly assumed) motion.
        {
            simqvfr::vectors::session_ended();
            std::vector<Vehicle> one = {vehicle(0.5)};
            one[0].body.e[2] = 1.2f;  // (the body's volume reaches over the wheels' faces)
            const std::vector<float> depth = render_depth(t, surfaces(one), 1.0, bg);
            const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
            SqvfrVectorsOut out{};
            std::vector<float> got;
            for (int frame = 0; frame < 2; ++frame) {
                simqvfr::vectors::frame_ended();
                Call call;
                std::vector<TVol> vols = list(one, frame == 0);
                if (frame == 0) vols.resize(1);
                make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, false);
                call.in.volumeFlags = SQVFR_VECTORS_VOLUMES_PAIR_NEAREST;
                if (frame) withParents(call, 1);
                for (int i = 0; i < (frame ? 4 : 1); ++i) got = run(rig, h, call, &out), rig.context->Flush();
            }
            std::vector<TVol> truth = list(one, false);
            truth[1].hasBefore = truth[2].hasBefore = false;
            const Errors e = compare(got, t, truth, depth);
            char also[64];
            std::snprintf(also, sizeof(also), " late: paired=%d unpaired=%d", out.volumesPaired, out.volumesUnpaired);
            vgate("volumes: parents: wheels without a pair under a paired body take the body's motion", e.all,
                  e.largest, out.volumesPaired == 1 && out.volumesUnpaired == 2 && e.perCount[0] > 100, also);
            std::vector<TVol> none = truth;
            for (TVol& v : none) v.hasBefore = false;
            control("volumes: wheels under a paired body", compare(got, t, none, depth).all, pairedLargest);
        }
    }

    // 29. Two view sizes in one session (an eye and a smaller focus view) on a device with the D3D11 debug layer: the
    // proxy pass's depth target always matches its render target (no debug-layer error). Control: a depth target of
    // another size bound with a render target on the same device is reported.
    {
        Rig dbg;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_DEBUG, nullptr, 0,
                                     D3D11_SDK_VERSION, &dbg.device, nullptr, &dbg.context))) {
            check(true, "vectors: two view sizes under the debug layer: skipped (no D3D11 debug layer here)");
        } else {
            simqvfr::vectors::session_ended();
            ComPtr<ID3D11InfoQueue> q;
            dbg.device.As(&q);
            const auto errors = [&]() {
                UINT64 n = 0;
                if (!q) return n;
                for (UINT64 i = 0; i < q->GetNumStoredMessages(); ++i) {
                    SIZE_T len = 0;
                    q->GetMessage(i, nullptr, &len);
                    std::vector<char> b(len);
                    auto* m = reinterpret_cast<D3D11_MESSAGE*>(b.data());
                    q->GetMessage(i, m, &len);
                    if (m->Severity <= D3D11_MESSAGE_SEVERITY_ERROR) ++n;
                }
                return n;
            };
            const Lens little{96, 72, -0.8, 0.8, 0.6, -0.6};
            const std::vector<TVol> vols = four();
            TView ts = t;
            ts.L = little;
            const std::vector<float> d0 = render_depth(t, vols, 0.97, bg), d2 = render_depth(ts, vols, 0.97, bg);
            const ComPtr<ID3D11Texture2D> eye = depth_of(dbg, L, d0), focus = depth_of(dbg, little, d2);
            SqvfrVectorsOut out0 = sqvfr::sized<SqvfrVectorsOut>(), out2 = sqvfr::sized<SqvfrVectorsOut>();
            for (int frame = 0; frame < 3; ++frame) {
                simqvfr::vectors::frame_ended();
                Call c0, c2;
                make_call(c0, eye.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
                make_call(c2, focus.Get(), ts, vols, SQVFR_VECTORS_UPSCALER, 2, true);
                dbg.device->GetImmediateContext(&dbg.context);
                SqvfrVectorsOut o{};
                h.vectors_make(&h, dbg.context.Get(), &c0.in, &out0);
                h.vectors_make(&h, dbg.context.Get(), &c2.in, &out2);
                (void)o;
            }
            const UINT64 made = errors();
            char line[200];
            std::snprintf(
                line, sizeof(line),
                "vectors: two view sizes (160x120, 96x72) with volumes under the debug layer: %llu errors, %d "
                "and %d volumes taken",
                static_cast<unsigned long long>(made), out0.volumesTaken, out2.volumesTaken);
            check(made == 0 && out0.volumesTaken == 4 && out2.volumesTaken == 4, line);
            // Control: a 96x72 depth target with a 160x120 render target.
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 160, td.Height = 120, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM, td.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> colour, ds;
            dbg.device->CreateTexture2D(&td, nullptr, &colour);
            td.Width = 96, td.Height = 72, td.Format = DXGI_FORMAT_D32_FLOAT, td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
            dbg.device->CreateTexture2D(&td, nullptr, &ds);
            ComPtr<ID3D11RenderTargetView> rtv;
            ComPtr<ID3D11DepthStencilView> dsv;
            dbg.device->CreateRenderTargetView(colour.Get(), nullptr, &rtv);
            dbg.device->CreateDepthStencilView(ds.Get(), nullptr, &dsv);
            dbg.context->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
            check(errors() > made,
                  "vectors debug-layer control: a depth target of another size is reported -> FAIL as it must");
            dbg.context->ClearState();
            simqvfr::vectors::session_ended();
        }
    }
    simqvfr::vectors::session_ended();

    // 31. More of the review's cases. (a) A world matrix that isn't affine is not paired (the world's vectors on it,
    // counted, said in the probe line); control: the object's motion expected there. (b) volumeReserved not 0: ignored,
    // said, the volumes taken. (c) The volume buffer's and the frame before's buffer's issues have keys of their own:
    // both said. (d) GPU cameras without volumes don't make the volume shaders; the cameras' own self-test runs.
    // (e) More than 32 sets in use in one frame: the next one set aside, said; the next frame recovers. (f) Sets reused
    // across 10 frames by 4 views and 2 purposes with per-view lists: every call right. (g) Five view sizes in a row
    // and back under the debug layer: no error (the depth targets' cache of 4 lets one go and makes it again).
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        {  // (a)
            Call call;
            make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
            call.now[3] = 0.01;  // (volume 0's world matrix: a w term)
            SqvfrVectorsOut out{};
            std::vector<float> got;
            for (int i = 0; i < 4; ++i) got = run(rig, h, call, &out), rig.context->Flush();
            std::vector<TVol> truth = vols;
            truth[0].hasBefore = false;
            const Errors e = compare(got, t, truth, depth);
            char also[64];
            std::snprintf(also, sizeof(also), " late: paired=%d no inverse=%d", out.volumesPaired,
                          out.volumesNoInverse);
            vgate("volumes: a world matrix that isn't affine is not paired (the world's vectors on it)", e.all,
                  e.largest,
                  out.volumesPaired == 3 && out.volumesNoInverse == 1 &&
                      log_has(log, "its world matrix can't be inverted or isn't affine"),
                  also);
            control("volumes: a world matrix that isn't affine", compare(got, t, vols, depth).per[0], e.objectLargest);
        }
        {  // (b)
            Call call;
            make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 1, true);
            call.in.volumeReserved = 7;
            SqvfrVectorsOut out{};
            run(rig, h, call, &out);
            check(out.volumesTaken == 4 && log_has(log, "volumes: volumeReserved is 7, not 0: ignored"),
                  "vectors: volumeReserved not 0: ignored and said, the volumes taken");
        }
        {  // (c)
            Call call;
            make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 2, true);
            const ComPtr<ID3D11Buffer> good = matrix_buffer(rig, call.now, 0, 64, false);
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 64 * 4, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, bd.StructureByteStride = 64;
            ComPtr<ID3D11Buffer> structured;
            rig.device->CreateBuffer(&bd, nullptr, &structured);
            call.in.volumeMatrices = call.in.volumeMatricesBefore = nullptr;
            call.in.volumeBuffer = good.Get(), call.in.volumeBufferBefore = structured.Get(), call.in.volumeStride = 64;
            run(rig, h, call);
            call.in.volumeBuffer = structured.Get(), call.in.volumeBufferBefore = nullptr;
            run(rig, h, call);
            check(
                log_line_has(log, "view 2 (upscaler): volumes: the frame before's volume buffer is a structured buffer",
                             "the core's own copy used instead") &&
                    log_line_has(log, "view 2 (upscaler): volumes: the volume buffer is a structured buffer",
                                 "none taken"),
                "vectors: the volume buffer's and the frame before's buffer's issues are each said (keys of their "
                "own)");
        }
        {  // (d)
            simqvfr::vectors::session_ended();
            const size_t start = read_text(log).size();
            for (int frame = 0; frame < 4; ++frame) {
                simqvfr::vectors::frame_ended();
                Call call;
                make_call(call, tex.Get(), t, {}, SQVFR_VECTORS_UPSCALER, 1, false);
                GpuCameras keep;
                to_buffers(rig, call.in, kBuffers, keep);
                run(rig, h, call);
                rig.context->Flush();
            }
            const std::string text = read_text(log).substr(start);
            check(
                text.find("the volume shaders") == std::string::npos &&
                    text.find("vectors: the GPU cameras' precise arithmetic holds on this device") != std::string::npos,
                "vectors: GPU cameras without volumes: no volume shaders made, the cameras' self-test said");
        }
        {  // (e)
            simqvfr::vectors::session_ended();
            simqvfr::vectors::frame_ended();
            SqvfrVectorsOut out{};
            int made = 0;
            for (int i = 0; i < 34; ++i) {
                std::vector<TVol> v = vols;
                v[0].now[12] += 0.001 * i;  // (another input each call)
                Call call;
                make_call(call, tex.Get(), t, v, SQVFR_VECTORS_UPSCALER, 0, true);
                run(rig, h, call, &out);
                made += out.volumesTaken == 4 ? 1 : 0;
            }
            const bool refused = out.volumesTaken == 0 && log_has(log,
                                                                  "the volume set or its pairing couldn't be made "
                                                                  "(32 sets in use?): none taken");
            simqvfr::vectors::frame_ended();
            Call call;
            make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
            run(rig, h, call, &out);
            char line[200];
            std::snprintf(line, sizeof(line),
                          "vectors: 34 inputs in one frame: %d made before the pool's 32 ran out, the next set aside "
                          "(%s); the next frame takes them: %s",
                          made, refused ? "said" : "not said", out.volumesTaken == 4 ? "yes" : "no");
            check(made == 32 && refused && out.volumesTaken == 4, line);
        }
        {  // (f)
            simqvfr::vectors::session_ended();
            const auto at = [&](int frame) {  // the objects moved on by `frame` steps
                std::vector<TVol> v = vols;
                for (TVol& x : v) {
                    const double d[3] = {0.05 * frame, 0.0, -0.08 * frame};
                    x.before = x.now;  // (the frame before's is what was handed then: one step back)
                    for (int j = 0; j < 3; ++j)
                        x.now[12 + j] += d[j], x.before[12 + j] += d[j] - (j == 0 ? 0.05 : j == 2 ? -0.08 : 0);
                }
                return v;
            };
            double worst = 0, largest = 0;
            int checked = 0;
            for (int frame = 0; frame < 10; ++frame) {
                simqvfr::vectors::frame_ended();
                const std::vector<TVol> now = at(frame);
                const std::vector<float> d = render_depth(t, now, 0.97, bg);
                const ComPtr<ID3D11Texture2D> ft = depth_of(rig, L, d);
                for (int view = 0; view < 4; ++view)
                    for (int purpose = 0; purpose < 2; ++purpose) {
                        std::vector<TVol> list = now;
                        list.erase(list.begin() + view);  // (each view its own list)
                        Call call;
                        make_call(call, ft.Get(), t, list, purpose, view, false);
                        const std::vector<float> got = run(rig, h, call);
                        if (frame == 0) continue;
                        const Errors e = compare(got, t, list, d);
                        worst = (std::max)(worst, e.object), largest = (std::max)(largest, e.objectLargest);
                        ++checked;
                    }
            }
            char also[48];
            std::snprintf(also, sizeof(also), " calls=%d", checked);
            vgate("volumes: sets reused over 10 frames by 4 views and 2 purposes, each view its own list", worst,
                  largest, checked == 72 && largest > 1, also);
        }
        {  // (g)
            Rig dbg;
            if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_DEBUG, nullptr,
                                            0, D3D11_SDK_VERSION, &dbg.device, nullptr, &dbg.context))) {
                simqvfr::vectors::session_ended();
                ComPtr<ID3D11InfoQueue> q;
                dbg.device.As(&q);
                const unsigned sizes[6][2] = {{160, 120}, {144, 108}, {128, 96}, {112, 84}, {96, 72}, {160, 120}};
                int taken = 0;
                for (int i = 0; i < 6; ++i) {
                    simqvfr::vectors::frame_ended();
                    TView ts = t;
                    ts.L.w = sizes[i][0], ts.L.h = sizes[i][1];
                    const std::vector<float> d = render_depth(ts, vols, 0.97, bg);
                    const ComPtr<ID3D11Texture2D> dt = depth_of(dbg, ts.L, d);
                    Call call;
                    make_call(call, dt.Get(), ts, vols, SQVFR_VECTORS_UPSCALER, 0, true);
                    SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
                    h.vectors_make(&h, dbg.context.Get(), &call.in, &out);
                    taken += out.volumesTaken == 4 ? 1 : 0;
                }
                UINT64 errors = 0;
                for (UINT64 i = 0; q && i < q->GetNumStoredMessages(); ++i) {
                    SIZE_T len = 0;
                    q->GetMessage(i, nullptr, &len);
                    std::vector<char> b(len);
                    auto* m = reinterpret_cast<D3D11_MESSAGE*>(b.data());
                    q->GetMessage(i, m, &len);
                    errors += m->Severity <= D3D11_MESSAGE_SEVERITY_ERROR ? 1 : 0;
                }
                char line[160];
                std::snprintf(
                    line, sizeof(line),
                    "vectors: six calls over five view sizes and back under the debug layer: %llu errors, %d of "
                    "6 took their volumes",
                    static_cast<unsigned long long>(errors), taken);
                check(errors == 0 && taken == 6, line);
                dbg.context->ClearState();
                simqvfr::vectors::session_ended();
            } else {
                check(true, "vectors: five view sizes under the debug layer: skipped (no D3D11 debug layer here)");
            }
        }
    }
    simqvfr::vectors::session_ended();
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring log = temp_path(L"sim-qvfr-vectors-service-test.log");
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());
    simqvfr::vectors::session_ended();
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    Rig rig;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &rig.device,
                                 nullptr, &rig.context))) {
        check(false, "a WARP device");
        return test_result();
    }
    // The GPU cameras' bytecode is compiled on a thread of its own: a call before it is done is refused, said.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, 0, 0.1);
        const Cam c = yaw_cam(0, 0, 1, 0);
        GpuCameras keep;
        SqvfrVectorsView in = view_in(depth.Get(), 0, 0.1, c, c, 0, 0, SQVFR_VECTORS_UPSCALER, 1);
        to_buffers(rig, in, kBuffers, keep);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        // The compile held back: the first call with buffers starts it and is refused; a call with numbers isn't
        // held (control: the refusal is the GPU path's alone).
        simqvfr::vectors::gpu_shaders_hold(true);
        const bool early = h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        SqvfrVectorsView numbers = view_in(depth.Get(), 0, 0.1, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 1);
        const bool numbersMade = h.vectors_make(&h, rig.context.Get(), &numbers, &out) == 1;
        simqvfr::vectors::gpu_shaders_hold(false);
        const bool ready = simqvfr::vectors::gpu_shaders_wait(20000);
        const bool after = h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        check(!early && ready && after &&
                  log_has(log,
                          "vectors: a mod: view 1 (upscaler): refused: the GPU cameras' shaders are being made (on "
                          "a thread of their own, about half a second at the first such call): not made this "
                          "frame (1 refused so far)"),
              "vectors: GPU cameras before their shaders are compiled: refused, said; made once they are");
        check(numbersMade, "vectors compile control: a call with numbers during the compile is made");
    }
    const double nearM = 0.1, farM = 1000;
    const double revA = 0, revB = nearM;  // reversed infinite: 1 near, 0 far
    const double ordA = farM / (farM - nearM), ordB = -nearM * farM / (farM - nearM);  // ordinary: 0 near, 1 far

    // The camera: moved forward 0.5 m (it was 0.5 m behind), turned 5 degrees, both with jitter.
    const Cam still = yaw_cam(0, 0, 1, 0);
    camera_case(rig, h, "translate reversed", revA, revB, still, yaw_cam(0, 0, 1, 0.5), 0, 0);
    camera_case(rig, h, "translate ordinary", ordA, ordB, still, yaw_cam(0, 0, 1, 0.5), 0, 0);
    camera_case(rig, h, "rotate reversed", revA, revB, still, yaw_cam(5, 0, 1, 0), 0, 0);
    camera_case(rig, h, "both jittered reversed", revA, revB, yaw_cam(2, 0.1, 1, -0.2), yaw_cam(-3, 0.3, 1.05, 0.4),
                0.3, -0.2);
    camera_case(rig, h, "both jittered ordinary", ordA, ordB, yaw_cam(2, 0.1, 1, -0.2), yaw_cam(-3, 0.3, 1.05, 0.4),
                -0.4, 0.25);
    // Pitch and roll; the OpenXR-style view space (w = -z) under both depth conventions; sky pixels (depth 0).
    camera_case(rig, h, "pitch and roll reversed", revA, revB, cam(1, 3, 2, 0, 1, 0), cam(-1, -2, -1, 0.1, 1, 0.3), 0.2,
                0.1);
    camera_case(rig, h, "w = -z both jittered reversed", revA, revB, yaw_cam(2, 0.1, 1, -0.2),
                yaw_cam(-3, 0.3, 1.05, 0.4), 0.3, -0.2, true);
    camera_case(rig, h, "w = -z pitch and roll ordinary", ordA, ordB, cam(1, 3, 2, 0, 1, 0),
                cam(-1, -2, -1, 0.1, 1, 0.3), -0.2, 0.3, true);
    camera_case(rig, h, "sky reversed infinite", revA, revB, yaw_cam(2, 0, 1, -0.2), yaw_cam(-2, 0, 1, 0.3), 0.1, 0.2,
                false, true);

    // Real scale (RealScale above): the GPU path against the numbers path, the cockpit and the world, in real pixels
    // beyond the half floats' own step; a car at speed with a head turn, and the head alone (a turn of 0.5 degrees and
    // 5 mm: small vectors, where the float maths shows). Control: the numbers path's frame before's camera 2 mm off.
    {
        simqvfr::vectors::gpu_shaders_wait(20000);
        const double yaw = 30, rad = yaw * kPi / 180;
        const Cam now = yaw_cam(yaw, 7000, 20, -7000);
        struct Case {
            const char* name;
            Cam before;
        };
        const Case cases[2] = {
            // The car 0.833 m behind along its heading (forward is the camera's -z), the head 0.5 degrees back.
            {"60 m/s", yaw_cam(yaw - 0.5, 7000 + 0.833 * std::sin(rad), 20, -7000 + 0.833 * std::cos(rad))},
            {"head only", yaw_cam(yaw - 0.5, 7000.005, 20, -7000)},
        };
        for (const Case& c : cases) {
            std::vector<float> numbers, gpu, nudged, unused;
            real_scale_vectors(rig, h, now, c.before, 0, numbers, gpu);
            real_scale_vectors(rig, h, now, c.before, 0.002, nudged, unused);
            for (int half = 0; half < 2; ++half) {
                const bool cockpit = half == 0;
                double largest = 0, raw = 0, cl = 0, craw = 0;
                const double diff = real_apart(numbers, gpu, cockpit, largest, raw);
                const double control = real_apart(nudged, gpu, cockpit, cl, craw);
                char line[360];
                const bool pass = diff <= kRealTolerance && largest > 1;
                std::snprintf(line, sizeof(line),
                              "vectors gate real scale, %s, %s (2048 px, 10 km out, GPU against numbers): beyond the "
                              "half step %.4f px (raw %.4f) tol=%.2f largest=%.1f px -> %s",
                              c.name, cockpit ? "cockpit 0.3-1 m" : "world 5-50 m", diff, raw, kRealTolerance, largest,
                              pass ? "PASS" : "CHECK (the GPU path off the numbers path)");
                check(pass, line);
                std::snprintf(line, sizeof(line),
                              "vectors gate real scale, %s, %s control (the numbers' camera 2 mm off): beyond the half "
                              "step %.4f px tol=%.2f -> %s",
                              c.name, cockpit ? "cockpit" : "world", control, kRealTolerance,
                              control > kRealTolerance ? "FAIL as it must" : "PASSED (the check can't tell)");
                check(control > kRealTolerance, line);
            }
        }
    }

    // Precision: far from the origin (the world's translations 3 and 4 km: large in the buffer's floats) and a far
    // scene (600-2000 m under ordinary depth with a 10 km far plane), each way of handing the cameras, the same
    // tolerances.
    camera_case(rig, h, "far from the origin reversed", revA, revB, yaw_cam(2, 3000, 50, -4000),
                yaw_cam(1, 3000.3, 50, -3999.6), 0.2, -0.1);
    {
        const double farScene = 10000, oA = farScene / (farScene - nearM), oB = -nearM * farScene / (farScene - nearM);
        camera_case(rig, h, "far scene ordinary", oA, oB, yaw_cam(2, 0, 1, 0), yaw_cam(-1, 0.2, 1, 0.5), 0.2, 0.1,
                    false, false, 150);
    }

    // The largest difference between two sets of vectors, and the largest vector of the first.
    const auto apart = [](const std::vector<float>& a, const std::vector<float>& b, double& largest) {
        double worst = a.size() == b.size() && !a.empty() ? 0 : 1e9;
        largest = 0;
        for (size_t i = 0; i + 1 < a.size() && i + 1 < b.size(); i += 2) {
            largest = (std::max)(largest, std::hypot(double(a[i]), double(a[i + 1])));
            worst = (std::max)(worst, std::hypot(double(a[i]) - b[i], double(a[i + 1]) - b[i + 1]));
        }
        return worst;
    };

    // postProjection: a focus view drawn through a remap of its eye's clip (x' = 2 x - 0.5 w, y' = 2.5 y + 0.3 w),
    // the cameras on the GPU with the remap as postProjection, against the CPU path given the remapped projections.
    // Control: the GPU path without the remap.
    {
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam now = yaw_cam(2, 0.1, 1, -0.2), before = yaw_cam(-3, 0.3, 1.05, 0.4);
        double remap[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        remap[0] = 2, remap[12] = -0.5, remap[5] = 2.5, remap[13] = 0.3;
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        SqvfrVectorsView cpu = view_in(depth.Get(), revA, revB, now, before, 0.3, -0.2, SQVFR_VECTORS_UPSCALER, 2);
        double pr[16];
        mul4(cpu.projection, remap, pr);
        std::memcpy(cpu.projection, pr, sizeof(pr));
        mul4(cpu.projectionBefore, remap, pr);
        std::memcpy(cpu.projectionBefore, pr, sizeof(pr));
        std::vector<float> cpuVectors, gpuVectors, plainVectors;
        if (h.vectors_make(&h, rig.context.Get(), &cpu, &out) == 1) cpuVectors = read_vectors(rig, out.motionTexture);
        GpuCameras keep, keepPlain;
        SqvfrVectorsView gpuIn = view_in(depth.Get(), revA, revB, now, before, 0.3, -0.2, SQVFR_VECTORS_UPSCALER, 2);
        std::memcpy(gpuIn.postProjection, remap, sizeof(remap));
        std::memcpy(gpuIn.postProjectionBefore, remap, sizeof(remap));
        to_buffers(rig, gpuIn, kBuffers, keep);
        if (h.vectors_make(&h, rig.context.Get(), &gpuIn, &out) == 1) gpuVectors = read_vectors(rig, out.motionTexture);
        SqvfrVectorsView plain = view_in(depth.Get(), revA, revB, now, before, 0.3, -0.2, SQVFR_VECTORS_UPSCALER, 2);
        to_buffers(rig, plain, kBuffers, keepPlain);
        if (h.vectors_make(&h, rig.context.Get(), &plain, &out) == 1)
            plainVectors = read_vectors(rig, out.motionTexture);
        double largest = 0;
        const double diff = apart(cpuVectors, gpuVectors, largest);
        gate("postProjection remap: GPU cameras against the CPU path's remapped projection", diff, largest,
             diff <= tolerance(largest) && largest > 0.5);
        double unused = 0;
        control("postProjection remap", apart(cpuVectors, plainVectors, unused), largest);
    }

    // The core's own frame before's camera (no cameraBufferBefore): the first call has none (this frame's camera stands
    // for both: zero vectors, said once), the next frame's call uses the copy taken at the first, a gap of two frames
    // starts again, the frame after it uses the copy from the call after the gap. Each frame a new buffer, as a game
    // rewriting its camera. Control: the second frame's vectors against zero.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam a = yaw_cam(0, 0, 1, 0), b = yaw_cam(3, 0.1, 1, -0.3), c = yaw_cam(-2, 0.3, 1, -0.9),
                  d = yaw_cam(1, 0.2, 1.05, -1.3);
        const auto zero = [](unsigned, unsigned, double& ex, double& ey) { return ex = ey = 0, true; };
        const auto motion = [&](const Cam& from, const Cam& to) {
            return [&, from, to](unsigned col, unsigned row, double& ex, double& ey) {
                double p[3], bx, by;
                point_at(from, col + 0.5, row + 0.5, 0, 0, z[row * kW + col], p);
                if (!pixel_of(to, p, bx, by)) return false;
                ex = bx - (col + 0.5), ey = by - (row + 0.5);
                return true;
            };
        };
        GpuCameras keep[4];
        std::vector<float> got[4];
        const auto frame = [&](int n, const Cam& cam) {
            simqvfr::vectors::frame_ended();
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, cam, cam, 0, 0, SQVFR_VECTORS_UPSCALER, 1);
            to_buffers(rig, in, kBuffers, keep[n], false);
            SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
            if (h.vectors_make(&h, rig.context.Get(), &in, &out) == 1) got[n] = read_vectors(rig, out.motionTexture);
        };
        frame(0, a);
        frame(1, b);
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::frame_ended();
        frame(2, c);
        frame(3, d);
        double largest = 0, err = 1e9, first = 1e9, afterGap = 1e9, unused = 0;
        if (!got[0].empty()) first = max_error(got[0], zero, unused);
        if (!got[1].empty()) err = max_error(got[1], motion(b, a), largest);
        if (!got[2].empty()) afterGap = max_error(got[2], zero, unused);
        double gapErr = 1e9, gapLargest = 0;
        if (!got[3].empty()) gapErr = max_error(got[3], motion(d, c), gapLargest);
        gate("own copy: the first call, this frame's camera for both", first, largest,
             first <= tolerance(largest) &&
                 log_has(log, "vectors: a mod: view 1 (upscaler): cameras on the GPU: no camera for the frame before"));
        gate("own copy: the next frame against the first's copy", err, largest,
             err <= tolerance(largest) && largest > 1);
        gate("own copy: after a gap, this frame's camera for both", afterGap, largest, afterGap <= tolerance(largest));
        gate("own copy: the frame after the gap", gapErr, gapLargest,
             gapErr <= tolerance(gapLargest) && gapLargest > 1);
        double control2 = 0;
        if (!got[1].empty()) control2 = max_error(got[1], zero, unused);
        control("own copy", control2, largest);
    }

    // The head with GPU cameras: projectionForward 1 takes the head out (the head-fixed still world zero); 0 leaves the
    // head's options off with the line. Control: the next frame with the head standing still: not zero.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam headBefore = yaw_cam(0, 0, 1.2, 0), headNow = yaw_cam(3, 0.02, 1.21, -0.01);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(3, qn[0]), quat_of(3, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.02f, 1.21f, -0.01f}, {0.084f, 1.21f, -0.01f}};
        const auto zero = [](unsigned, unsigned, double& ex, double& ey) { return ex = ey = 0, true; };
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        GpuCameras keep;
        const auto frame = [&](const float (&q)[2][4], const float (&t)[2][3], const Cam& now, const Cam& before,
                               int forward, int purpose) {
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(q, t);
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, now, before, 0, 0, purpose);
            in.removeHead = 1;
            to_buffers(rig, in, kBuffers, keep);
            in.projectionForward = forward;
            return h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        };
        double err = 1e9, largest = 0;
        const double worldLargest = 3.7;
        const bool made = frame(qb, tb, headBefore, headBefore, 1, SQVFR_VECTORS_FRAMEGEN) &&
                          frame(qn, tn, headNow, headBefore, 1, SQVFR_VECTORS_FRAMEGEN) && out.headRemoved == 1;
        if (made) err = max_error(read_vectors(rig, out.motionTexture), zero, largest);
        gate("head removed (GPU cameras)", err, worldLargest, made && err <= tolerance(worldLargest));
        double ce = 0;
        if (frame(qn, tn, headNow, headBefore, 1, SQVFR_VECTORS_FRAMEGEN))
            ce = max_error(read_vectors(rig, out.motionTexture), zero, largest);
        control("head removed (GPU cameras)", ce, worldLargest);
        const bool off = frame(qb, tb, headBefore, headBefore, 0, SQVFR_VECTORS_UPSCALER) &&
                         frame(qn, tn, headNow, headBefore, 0, SQVFR_VECTORS_UPSCALER) && out.headRemoved == 0;
        check(off && log_has(log, "head's motion taken out: asked, cameras on the GPU without projectionForward"),
              "vectors: GPU cameras without projectionForward: the head's options off, the line says why");
    }

    // GPU cameras refused, each with its line: not a constant buffer, an offset past the buffer, an offset not a
    // multiple of 16, a buffer larger than the core copies, an unknown layout bit. Control: the same view made.
    {
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam c = yaw_cam(0, 0, 1, 0);
        const auto attempt = [&](ID3D11Buffer* buffer, unsigned viewOffset, unsigned projectionOffset,
                                 unsigned layout) {
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 3);
            in.cameraBuffer = buffer;
            in.viewOffset = viewOffset, in.projectionOffset = projectionOffset, in.cameraLayout = layout;
            SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
            return h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        };
        double v[16], p[16];
        view_matrix(c, v);
        projection(revA, revB, p);
        const ComPtr<ID3D11Buffer> vertices = camera_buffer(rig, v, p, false, 320, 0, 64, D3D11_BIND_VERTEX_BUFFER);
        const ComPtr<ID3D11Buffer> good = camera_buffer(rig, v, p, false);
        const ComPtr<ID3D11Buffer> large = camera_buffer(rig, v, p, false, 32768);
        check(!attempt(vertices.Get(), 0, 64, 0) &&
                  log_has(log,
                          "view 3 (frame generation): refused: the camera buffer isn't a constant buffer (bind "
                          "flags 0x1)"),
              "vectors: a camera buffer that isn't a constant buffer refused with its line");
        check(!attempt(good.Get(), 0, 320, 0) &&
                  log_has(log,
                          "refused: the camera buffer's view offset 0 or projection offset 320 isn't inside its "
                          "320 bytes"),
              "vectors: a camera offset past the buffer refused with its line");
        check(
            !attempt(good.Get(), 8, 64, 0) && log_has(log, "the camera buffer's view offset 8 or projection offset 64"),
            "vectors: a camera offset not a multiple of 16 refused with its line");
        check(
            !attempt(large.Get(), 0, 64, 0) &&
                log_has(log, "refused: the camera buffer is 32768 bytes (the core copies at most 16384 bytes a call)"),
            "vectors: a camera buffer larger than the core copies refused with its line");
        check(!attempt(good.Get(), 0, 64, 2) && log_has(log, "refused: a camera layout bit the core doesn't know"),
              "vectors: an unknown camera layout bit refused with its line");
        check(
            attempt(good.Get(), 0, 64, 0) &&
                log_has(log,
                        "; cameras on the GPU (a 320-byte buffer, view at byte 0, projection at 64; the frame "
                        "before's the core's copy)"),
            "vectors control: the same view with a good camera buffer is made, its state line says cameras on the GPU");
    }

    // The game's constant buffer bindings put back around a GPU-camera call: the vertex shader's slots 0-2 (the core
    // binds its constants and both cameras there) and the pixel shader's slot 0. Control: a slot changed on purpose is
    // seen.
    {
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 64, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> game[4];
        for (auto& b : game) rig.device->CreateBuffer(&bd, nullptr, &b);
        ID3D11Buffer* vsSlots[3] = {game[0].Get(), game[1].Get(), game[2].Get()};
        rig.context->VSSetConstantBuffers(0, 3, vsSlots);
        rig.context->PSSetConstantBuffers(0, 1, game[3].GetAddressOf());
        const auto bound = [&](ID3D11Buffer*(&vsOut)[3], ID3D11Buffer*& psOut) {
            ComPtr<ID3D11Buffer> v[3], p;
            ID3D11Buffer* raw[3] = {};
            rig.context->VSGetConstantBuffers(0, 3, raw);
            for (int i = 0; i < 3; ++i) v[i].Attach(raw[i]), vsOut[i] = raw[i];
            rig.context->PSGetConstantBuffers(0, 1, &p);
            psOut = p.Get();
        };
        GpuCameras keep;
        SqvfrVectorsView in = view_in(depth.Get(), revA, revB, yaw_cam(1, 0, 1, 0), yaw_cam(0, 0, 1, 0), 0, 0);
        to_buffers(rig, in, kBuffers, keep);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        const bool made = h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        ID3D11Buffer* vsAfter[3] = {};
        ID3D11Buffer* psAfter = nullptr;
        bound(vsAfter, psAfter);
        check(made && vsAfter[0] == game[0].Get() && vsAfter[1] == game[1].Get() && vsAfter[2] == game[2].Get() &&
                  psAfter == game[3].Get(),
              "vectors: the game's constant buffers put back after a GPU-camera call (vertex slots 0-2, pixel slot 0)");
        rig.context->VSSetConstantBuffers(1, 1, game[3].GetAddressOf());
        bound(vsAfter, psAfter);
        check(vsAfter[1] != game[1].Get(),
              "vectors constant buffer control: a slot changed on purpose is seen -> FAIL as it must");
        rig.context->ClearState();
    }

    // The late probe: a good camera buffer says its matrices invert; a wrong view offset (pointing at zeros) says the
    // matrix there can't be inverted and the vectors are zero. Each line comes a few calls later (never waiting).
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const auto until = [&](int view, unsigned viewOffset, const char* line, std::vector<float>& last) {
            for (int call = 0; call < 40; ++call) {
                simqvfr::vectors::frame_ended();
                GpuCameras keep;
                SqvfrVectorsView in = view_in(depth.Get(), revA, revB, yaw_cam(2, 0, 1, 0), yaw_cam(0, 0, 1, 0.2), 0, 0,
                                              SQVFR_VECTORS_UPSCALER, view);
                to_buffers(rig, in, kBuffers, keep);
                in.viewOffset = viewOffset;
                SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
                if (h.vectors_make(&h, rig.context.Get(), &in, &out) != 1) return false;
                last = read_vectors(rig, out.motionTexture);
                if (log_has(log, line)) return true;
            }
            return false;
        };
        std::vector<float> good, bad;
        const bool goodSaid = until(
            2, 0, "vectors: a mod: view 2 (upscaler): cameras on the GPU: the matrices at +0 and +64 invert", good);
        const bool badSaid = until(3, 128,
                                   "vectors: a mod: view 3 (upscaler): cameras on the GPU: the matrix at +128 can't be "
                                   "inverted (all zero? a wrong offset?): the vectors are zero until it can",
                                   bad);
        double unused = 0, badLargest = 0, goodLargest = 0;
        const auto zero = [](unsigned, unsigned, double& ex, double& ey) { return ex = ey = 0, true; };
        const double badErr = bad.empty() ? 1e9 : max_error(bad, zero, unused);
        const double goodErr = good.empty() ? 0 : max_error(good, zero, goodLargest);
        (void)badLargest;
        check(goodSaid, "vectors: the late probe says a good camera buffer's matrices invert");
        check(badSaid && badErr == 0,
              "vectors: the late probe says a wrong offset's matrix can't be inverted, and the vectors are zero");
        check(goodErr > tolerance(0),
              "vectors probe control: the good buffer's vectors aren't zero -> FAIL as it must");
    }

    // A view that isn't affine (the view x projection handed as the view, an identity projection): the general inverse,
    // the same vectors, and the probe says so.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam now = yaw_cam(2, 0.1, 1, -0.2), before = yaw_cam(-3, 0.3, 1.05, 0.4);
        const auto expect = [&](unsigned col, unsigned row, double& ex, double& ey) {
            double p[3], bx, by;
            point_at(now, col + 0.5, row + 0.5, 0, 0, z[row * kW + col], p);
            if (!pixel_of(before, p, bx, by)) return false;
            ex = bx - (col + 0.5), ey = by - (row + 0.5);
            return true;
        };
        std::vector<float> got;
        bool said = false;
        for (int call = 0; call < 40 && !said; ++call) {
            simqvfr::vectors::frame_ended();
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, now, before, 0, 0, SQVFR_VECTORS_UPSCALER, 1);
            const double identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            double vp[16];
            mul4(in.viewMatrix, in.projection, vp);
            std::memcpy(in.viewMatrix, vp, sizeof(vp));
            std::memcpy(in.projection, identity, sizeof(identity));
            mul4(in.viewMatrixBefore, in.projectionBefore, vp);
            std::memcpy(in.viewMatrixBefore, vp, sizeof(vp));
            std::memcpy(in.projectionBefore, identity, sizeof(identity));
            GpuCameras keep;
            to_buffers(rig, in, kBuffers, keep);
            SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
            if (h.vectors_make(&h, rig.context.Get(), &in, &out) == 1) got = read_vectors(rig, out.motionTexture);
            said = log_has(log, "the view isn't affine: inverted whole, less precise far from the origin");
        }
        double largest = 0;
        const double err = got.empty() ? 1e9 : max_error(got, expect, largest);
        gate("not affine (GPU cameras): the general inverse", err, largest,
             said && err <= tolerance(largest) && largest > 0.5);
    }

    // The first user's case: focus views 2 and 3 drawn as clip remaps of their eyes (each its own remap in
    // postProjection, this frame and the frame before), the head box and the head's motion taken out, cameras on the
    // GPU, against the numbers path given the remapped projections; the car driving, the head turning, no eye call
    // (a remap's head is its eye's either way). Control: view 2's GPU vectors against view 3's numbers (another remap).
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = col < kW / 2 ? 0.6f : 20.0f;
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(2, qn[0]), quat_of(2, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.01f, 1.2f, -0.02f}, {0.074f, 1.2f, -0.02f}};
        const double remaps[2][4] = {{2, -0.5, 2.5, 0.3}, {2, 0.4, 2.5, 0.3}};  // x' = a x + b w, y' = c y + d w
        std::vector<float> gpuVectors[2], numberVectors[2];
        int removed = 0, boxed = 0;
        for (int frame = 0; frame < 2; ++frame) {
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(frame ? qn : qb, frame ? tn : tb);
            for (int e = 0; e < 2; ++e) {
                const double carNow = frame ? -0.5 : 0, ex = 0.064 * e;
                const Cam worldBefore = yaw_cam(0, ex, 1.2, 0);
                const Cam worldNow = frame ? yaw_cam(2, 0.01 + ex, 1.2, -0.02 + carNow) : worldBefore;
                double remap[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                remap[0] = remaps[e][0], remap[12] = remaps[e][1], remap[5] = remaps[e][2], remap[13] = remaps[e][3];
                const float box[6] = {1, 1, 1, 1, 1.5f, 1};
                SqvfrVectorsView numbers =
                    view_in(depth.Get(), revA, revB, worldNow, worldBefore, 0, 0, SQVFR_VECTORS_UPSCALER, 2 + e);
                double pr[16];
                mul4(numbers.projection, remap, pr);
                std::memcpy(numbers.projection, pr, sizeof(pr));
                mul4(numbers.projectionBefore, remap, pr);
                std::memcpy(numbers.projectionBefore, pr, sizeof(pr));
                numbers.removeHead = numbers.headBoxOn = 1;
                std::memcpy(numbers.headBox, box, sizeof(box));
                SqvfrVectorsView gpuIn =
                    view_in(depth.Get(), revA, revB, worldNow, worldBefore, 0, 0, SQVFR_VECTORS_FRAMEGEN, 2 + e);
                std::memcpy(gpuIn.postProjection, remap, sizeof(remap));
                std::memcpy(gpuIn.postProjectionBefore, remap, sizeof(remap));
                gpuIn.removeHead = gpuIn.headBoxOn = 1;
                std::memcpy(gpuIn.headBox, box, sizeof(box));
                GpuCameras keep;
                to_buffers(rig, gpuIn, kBuffers, keep);
                SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
                if (h.vectors_make(&h, rig.context.Get(), &numbers, &out) == 1 && frame)
                    numberVectors[e] = read_vectors(rig, out.motionTexture);
                if (h.vectors_make(&h, rig.context.Get(), &gpuIn, &out) == 1 && frame) {
                    gpuVectors[e] = read_vectors(rig, out.motionTexture);
                    removed += out.headRemoved, boxed += out.headBox;
                }
            }
        }
        for (int e = 0; e < 2; ++e) {
            double largest = 0;
            const double diff = apart(numberVectors[e], gpuVectors[e], largest);
            char name[160];
            std::snprintf(name, sizeof(name),
                          "first user's case, view %d (remap, head box, head removed; GPU against numbers)", 2 + e);
            gate(name, diff, largest, removed == 2 && boxed == 2 && diff <= tolerance(largest) && largest > 0.5);
        }
        double cl = 0;
        control("first user's case", apart(numberVectors[1], gpuVectors[0], cl), cl);
    }

    // The head: the game's camera fixed in the tracking space (a parked car), the head turned 3 degrees and moved.
    // (A session of its own: its first gap is the one this block says.)
    // With the head's motion taken out the still world's vectors are zero; the upscaler's, with the head in, are the
    // camera's.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam headBefore = yaw_cam(0, 0, 1.2, 0), headNow = yaw_cam(3, 0.02, 1.21, -0.01);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(3, qn[0]), quat_of(3, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.02f, 1.21f, -0.01f}, {0.084f, 1.21f, -0.01f}};
        const auto zero = [](unsigned, unsigned, double& ex, double& ey) { return ex = ey = 0, true; };
        const auto world = [&](unsigned col, unsigned row, double& ex, double& ey) {
            double p[3], bx, by;
            point_at(headNow, col + 0.5, row + 0.5, 0, 0, z[row * kW + col], p);
            if (!pixel_of(headBefore, p, bx, by)) return false;
            ex = bx - (col + 0.5), ey = by - (row + 0.5);
            return true;
        };
        double largest = 0, worldLargest = 0;
        max_error(std::vector<float>(kW * kH * 2, 0.0f), world, worldLargest);  // (the head's own motion in pixels)
        // Frame 1 (the frame before), then frame 2 for both purposes.
        simqvfr::vectors::note_eye_poses(qb, tb);
        SqvfrVectorsView fg = view_in(depth.Get(), revA, revB, headBefore, headBefore, 0, 0, SQVFR_VECTORS_FRAMEGEN);
        fg.removeHead = 1;
        SqvfrVectorsView up = view_in(depth.Get(), revA, revB, headBefore, headBefore, 0, 0, SQVFR_VECTORS_UPSCALER);
        SqvfrVectorsOut fgOut = sqvfr::sized<SqvfrVectorsOut>(), upOut = sqvfr::sized<SqvfrVectorsOut>();
        const bool first = h.vectors_make(&h, rig.context.Get(), &fg, &fgOut) == 1 && fgOut.headRemoved == 0 &&
                           h.vectors_make(&h, rig.context.Get(), &up, &upOut) == 1;
        check(first, "vectors: the head's first frame: made, the head left in (no frame before's pose yet)");
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qn, tn);
        fg = view_in(depth.Get(), revA, revB, headNow, headBefore, 0, 0, SQVFR_VECTORS_FRAMEGEN);
        fg.removeHead = 1;
        up = view_in(depth.Get(), revA, revB, headNow, headBefore, 0, 0, SQVFR_VECTORS_UPSCALER);
        double err = 1e9, upErr = 1e9, upLargest = 0;
        const bool made = h.vectors_make(&h, rig.context.Get(), &fg, &fgOut) == 1 &&
                          h.vectors_make(&h, rig.context.Get(), &up, &upOut) == 1;
        if (made) {
            // The frame generation result read after the upscaler's call: the two purposes kept apart.
            err = max_error(read_vectors(rig, fgOut.motionTexture), zero, largest);
            upErr = max_error(read_vectors(rig, upOut.motionTexture), world, upLargest);
        }
        gate("head removed", err, worldLargest,
             made && fgOut.headRemoved == 1 && err <= tolerance(worldLargest) && worldLargest > 1);
        gate("head left in (upscaler)", upErr, upLargest,
             made && upOut.headRemoved == 0 && upErr <= tolerance(upLargest) && upLargest > 1);
        check(made && fgOut.motionTexture != upOut.motionTexture && fgOut.motion != upOut.motion,
              "vectors: the two purposes' results are separate textures");
        // Two calls in one frame (no new pose between): the second uses the first's frame before again.
        double twiceErr = 1e9, twiceLargest = 0;
        const bool twice = h.vectors_make(&h, rig.context.Get(), &fg, &fgOut) == 1 && fgOut.headRemoved == 1;
        if (twice) twiceErr = max_error(read_vectors(rig, fgOut.motionTexture), zero, twiceLargest);
        gate("two calls in one frame", twiceErr, worldLargest, twice && twiceErr <= tolerance(worldLargest));
        // Out of step: a new pose sample arrives and the mod calls again with no xrEndFrame between (its call for the
        // next frame before the xrEndFrame of this one). The frame before's pose isn't known: the head is left in, and
        // the line says so.
        simqvfr::vectors::note_eye_poses(qn, tn);
        double stepErr = 1e9, stepLargest = 0;
        const bool stepped = h.vectors_make(&h, rig.context.Get(), &fg, &fgOut) == 1 && fgOut.headRemoved == 0;
        if (stepped) stepErr = max_error(read_vectors(rig, fgOut.motionTexture), world, stepLargest);
        gate("out of step: the head left in", stepErr, stepLargest,
             stepped && stepErr <= tolerance(stepLargest) &&
                 log_has(log,
                         "vectors: a mod: view 0 (frame generation): out of step: a new eye pose arrived since "
                         "its last call while the core saw no xrEndFrame between them"));
        // Control: had the core used the frame before's pose as it does in step, the head would have come out (zero).
        double stepControl = 0, stepUnused = 0;
        if (stepped) stepControl = max_error(read_vectors(rig, fgOut.motionTexture), zero, stepUnused);
        control("out of step", stepControl, worldLargest);
        // Control: the core told the head didn't move (the frame before's pose again): the vectors aren't zero.
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qb, tb);
        (void)h.vectors_make(&h, rig.context.Get(), &fg, &fgOut);  // (this call's pose is the next one's frame before)
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qb, tb);
        double ce = 0;
        if (h.vectors_make(&h, rig.context.Get(), &fg, &fgOut) == 1)
            ce = max_error(read_vectors(rig, fgOut.motionTexture), zero, largest);
        control("head removed", ce, worldLargest);

        // A gap: three frames with no call for this view and purpose. The first call after it has no frame before's
        // pose: the head's motion is left in (headRemoved 0) and its vectors are the camera's whole motion; the next
        // consecutive frame takes the head out again. The first gap is said once.
        for (int skipped = 0; skipped < 3; ++skipped) {
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(qn, tn);  // (the head moves on while the mod doesn't call)
        }
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qn, tn);
        fg = view_in(depth.Get(), revA, revB, headNow, headBefore, 0, 0, SQVFR_VECTORS_FRAMEGEN);
        fg.removeHead = 1;
        double gapErr = 1e9, gapLargest = 0;
        std::vector<float> gapVectors;
        const bool afterGap = h.vectors_make(&h, rig.context.Get(), &fg, &fgOut) == 1 && fgOut.headRemoved == 0;
        if (afterGap) {
            gapVectors = read_vectors(rig, fgOut.motionTexture);
            gapErr = max_error(gapVectors, world, gapLargest);
        }
        gate("after a gap: the head left in", gapErr, gapLargest,
             afterGap && gapErr <= tolerance(gapLargest) &&
                 log_has(log, "vectors: a mod: view 0 (frame generation): a gap of 3 frames since its last call"));
        // The next frame, consecutive: the frame before's pose is the gap call's (qn); the head now at qb again, the
        // camera with it: removed, the still world is zero.
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qb, tb);
        fg = view_in(depth.Get(), revA, revB, headBefore, headNow, 0, 0, SQVFR_VECTORS_FRAMEGEN);
        fg.removeHead = 1;
        double nextErr = 1e9, nextLargest = 0;
        const bool resumed = h.vectors_make(&h, rig.context.Get(), &fg, &fgOut) == 1 && fgOut.headRemoved == 1;
        if (resumed) nextErr = max_error(read_vectors(rig, fgOut.motionTexture), zero, nextLargest);
        gate("after a gap, the next frame: the head out again", nextErr, worldLargest,
             resumed && nextErr <= tolerance(worldLargest));
        // Control: the gap call's vectors against what a consecutive frame gives (the head out: zero): they differ.
        double gapControl = 0, unused = 0;
        if (!gapVectors.empty()) gapControl = max_error(gapVectors, zero, unused);
        control("after a gap", gapControl, worldLargest);
    }

    // The head's options with a combined matrix for the frame before (its view x projection in viewMatrixBefore, an
    // identity projectionBefore): the world's vectors are right, the head's options are off for that call and the line
    // says why. Control: the same scene with the real projections takes the head out (zero), which the world's answer
    // doesn't match.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam headBefore = yaw_cam(0, 0, 1.2, 0), headNow = yaw_cam(3, 0.02, 1.21, -0.01);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(3, qn[0]), quat_of(3, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.02f, 1.21f, -0.01f}, {0.084f, 1.21f, -0.01f}};
        const auto zero = [](unsigned, unsigned, double& ex, double& ey) { return ex = ey = 0, true; };
        const auto world = [&](unsigned col, unsigned row, double& ex, double& ey) {
            double p[3], bx, by;
            point_at(headNow, col + 0.5, row + 0.5, 0, 0, z[row * kW + col], p);
            if (!pixel_of(headBefore, p, bx, by)) return false;
            ex = bx - (col + 0.5), ey = by - (row + 0.5);
            return true;
        };
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        const auto frame = [&](const float (&q)[2][4], const float (&t)[2][3], const Cam& now, const Cam& before,
                               bool combined) {
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(q, t);
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, now, before, 0, 0, SQVFR_VECTORS_FRAMEGEN);
            in.removeHead = 1;
            if (combined) {
                double vp[16];
                mul4(in.viewMatrixBefore, in.projectionBefore, vp);
                std::memcpy(in.viewMatrixBefore, vp, sizeof(vp));
                const double identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                std::memcpy(in.projectionBefore, identity, sizeof(identity));
            }
            return h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        };
        double err = 1e9, largest = 0;
        const bool combined = frame(qb, tb, headBefore, headBefore, false) &&
                              frame(qn, tn, headNow, headBefore, true) && out.headRemoved == 0;
        if (combined) err = max_error(read_vectors(rig, out.motionTexture), world, largest);
        gate("combined matrix before: the world right, the head's options off", err, largest,
             combined && err <= tolerance(largest) && largest > 1 &&
                 log_has(log,
                         "head's motion taken out: asked, the frame before's projection isn't w = z or w = -z "
                         "like this frame's"));
        double ce = 0, cl = 0;
        if (frame(qb, tb, headBefore, headNow, false) && frame(qn, tn, headNow, headBefore, false) &&
            out.headRemoved == 1)
            ce = max_error(read_vectors(rig, out.motionTexture), world, cl);
        control("combined matrix before", ce, largest);
        (void)zero;
    }

    // The OpenXR-style view space (w = -z) with the head's motion taken out: the head-fixed camera's still world is
    // zero. Control: the next frame with the head standing still while the camera's matrices still move: not zero.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam headBefore = yaw_cam(0, 0, 1.2, 0), headNow = yaw_cam(3, 0.02, 1.21, -0.01);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(3, qn[0]), quat_of(3, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.02f, 1.21f, -0.01f}, {0.084f, 1.21f, -0.01f}};
        const auto zero = [](unsigned, unsigned, double& ex, double& ey) { return ex = ey = 0, true; };
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        const auto frame = [&](const float (&q)[2][4], const float (&t)[2][3], const Cam& now, const Cam& before) {
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(q, t);
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, now, before, 0, 0, SQVFR_VECTORS_FRAMEGEN, 0, true);
            in.removeHead = 1;
            return h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        };
        double err = 1e9, largest = 0, worldLargest = 3.7;
        const bool made =
            frame(qb, tb, headBefore, headBefore) && frame(qn, tn, headNow, headBefore) && out.headRemoved == 1;
        if (made) err = max_error(read_vectors(rig, out.motionTexture), zero, largest);
        gate("w = -z head removed", err, worldLargest, made && err <= tolerance(worldLargest));
        double ce = 0;
        if (frame(qn, tn, headNow, headBefore)) ce = max_error(read_vectors(rig, out.motionTexture), zero, largest);
        control("w = -z head removed", ce, worldLargest);
    }

    // A focus camera turned against its eye (25 degrees across, 20 down), the head's motion taken out, each frame the
    // eye called first: the head-fixed still world is zero in the focus view. Control: a frame with the focus view
    // called alone (no eye call in that pose sample): it is taken to look where its eye looks, which a turned camera
    // doesn't, and the line says so once.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(1.5 + 2.5 * col / kW);
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam eyeBefore = yaw_cam(0, 0, 1.2, 0), eyeNow = yaw_cam(4, 0.03, 1.2, -0.03);
        const Cam focusBefore = turned(eyeBefore, 25, -20), focusNow = turned(eyeNow, 25, -20);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(4, qn[0]), quat_of(4, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.03f, 1.2f, -0.03f}, {0.094f, 1.2f, -0.03f}};
        const auto zero = [](unsigned, unsigned, double& ex, double& ey) { return ex = ey = 0, true; };
        SqvfrVectorsOut eyeOut = sqvfr::sized<SqvfrVectorsOut>(), focusOut = sqvfr::sized<SqvfrVectorsOut>();
        const auto call = [&](int view, const Cam& now, const Cam& before, SqvfrVectorsOut& out) {
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, now, before, 0, 0, SQVFR_VECTORS_FRAMEGEN, view);
            in.removeHead = 1;
            return h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        };
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qb, tb);
        bool made = call(0, eyeBefore, eyeBefore, eyeOut) && call(2, focusBefore, focusBefore, focusOut);
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qn, tn);
        made = made && call(0, eyeNow, eyeBefore, eyeOut) && call(2, focusNow, focusBefore, focusOut) &&
               focusOut.headRemoved == 1;
        double err = 1e9, largest = 0;
        const double focusLargest = 5.0;  // (its world motion is several pixels: 4 degrees and 4 cm at 1.5-4 m)
        if (made) err = max_error(read_vectors(rig, focusOut.motionTexture), zero, largest);
        gate("focus turned against its eye, head removed", err, focusLargest,
             made && err <= tolerance(focusLargest) && !log_has(log, "view 2 (frame generation): no call for its eye"));
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(qb, tb);
        double ce = 0;
        if (call(2, focusBefore, focusNow, focusOut))
            ce = max_error(read_vectors(rig, focusOut.motionTexture), zero, largest);
        control("focus turned against its eye", ce, focusLargest);
        check(log_has(log,
                      "vectors: a mod: view 2 (frame generation): no call for its eye (view 0) in this pose "
                      "sample: the focus camera is taken to look where its eye looks"),
              "vectors: a focus view called without its eye: the line says it looks where its eye looks");
    }

    // A refusal between two good frames counts as a frame without a call: the next good frame has no frame before's
    // pose (a gap of one frame, said), the one after takes the head out again.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kTexW, td.Height = kTexH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 4;
        td.Format = DXGI_FORMAT_R32_TYPELESS, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> ms;
        rig.device->CreateTexture2D(&td, nullptr, &ms);
        const Cam headBefore = yaw_cam(0, 0, 1.2, 0), headNow = yaw_cam(3, 0.02, 1.21, -0.01);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(3, qn[0]), quat_of(3, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.02f, 1.21f, -0.01f}, {0.084f, 1.21f, -0.01f}};
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        const auto frame = [&](const float (&q)[2][4], const float (&t)[2][3], ID3D11Texture2D* d, const Cam& now,
                               const Cam& before) {
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(q, t);
            SqvfrVectorsView in = view_in(d, revA, revB, now, before, 0, 0, SQVFR_VECTORS_FRAMEGEN);
            in.removeHead = 1;
            return h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        };
        const bool first = frame(qb, tb, depth.Get(), headBefore, headBefore);
        const bool refused = !frame(qn, tn, ms.Get(), headNow, headBefore);
        const bool afterRefusal = frame(qb, tb, depth.Get(), headBefore, headNow) && out.headRemoved == 0;
        const bool resumed = frame(qn, tn, depth.Get(), headNow, headBefore) && out.headRemoved == 1;
        check(
            first && refused && afterRefusal && resumed &&
                log_has(log, "vectors: a mod: view 0 (frame generation): a gap of 1 frames since its last call"),
            "vectors: a refused call is a frame without a call: the next good frame has no frame before's pose (a gap "
            "of 1, said), the one after takes the head out again");
    }

    // A game that locates its views only in a head-locked (VIEW) space: the head's options stay off and the line says
    // why. A VIEW-space pose while scene-space poses came in the last second is ignored (the scene's kept).
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const Cam c = yaw_cam(0, 0, 0, 0);
        const float q[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}}, t[2][3] = {{0, 0, 0}, {0.064f, 0, 0}};
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        bool made = true;
        for (int frame = 0; frame < 2 && made; ++frame) {
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(q, t, true);
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 2);
            in.removeHead = 1;
            made = h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        }
        check(made && out.headRemoved == 0 &&
                  log_has(log,
                          "head's motion taken out: asked, the game locates its views only in a head-locked "
                          "(VIEW) space"),
              "vectors: poses located only in a VIEW space: the head's options off, the line says why");
        // Scene-space poses first, then a VIEW-space one within the second: the scene's stay (the head is known).
        simqvfr::vectors::session_ended();
        simqvfr::vectors::note_eye_poses(q, t, false);
        simqvfr::vectors::note_eye_poses(q, t, true);
        for (int frame = 0; frame < 2 && made; ++frame) {
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(q, t, true);
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 3);
            in.removeHead = 1;
            made = h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        }
        check(made && out.headRemoved == 1,
              "vectors: a VIEW-space pose beside recent scene-space ones is ignored (the head's motion taken out)");
    }

    // The head's box: the car drives 0.5 m forward (tracking -z), the head turns 2 degrees and moves. The left half is
    // the cockpit 0.6 m ahead (in a box 1 m each way, 1.5 m to the front): it moves with the head alone; the right half
    // is the world 20 m ahead: it moves with the car and the head.
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH);
        for (unsigned row = 0; row < kH; ++row)
            for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = col < kW / 2 ? 0.6f : 20.0f;
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        const double carNow = -0.5, carBefore = 0;  // the car's place in the world along z
        const Cam headBefore = yaw_cam(0, 0, 1.2, 0), headNow = yaw_cam(2, 0.01, 1.2, -0.02);
        const Cam worldBefore = yaw_cam(0, 0, 1.2, carBefore), worldNow = yaw_cam(2, 0.01, 1.2, -0.02 + carNow);
        float qb[2][4], qn[2][4];
        quat_of(0, qb[0]), quat_of(0, qb[1]), quat_of(2, qn[0]), quat_of(2, qn[1]);
        const float tb[2][3] = {{0, 1.2f, 0}, {0.064f, 1.2f, 0}},
                    tn[2][3] = {{0.01f, 1.2f, -0.02f}, {0.074f, 1.2f, -0.02f}};
        const auto expect = [&](bool removed) {
            return [&, removed](unsigned col, unsigned row, double& ex, double& ey) {
                const bool cockpit = col < kW / 2;
                double p[3], bx, by;
                const Cam& from = cockpit ? headNow : worldNow;
                const Cam& to = cockpit ? headBefore : worldBefore;
                point_at(from, col + 0.5, row + 0.5, 0, 0, z[row * kW + col], p);
                if (!pixel_of(to, p, bx, by)) return false;
                ex = bx - (col + 0.5), ey = by - (row + 0.5);
                if (removed) {  // less the head's own motion: what a point fixed in the tracking space would do
                    double q[3], hx, hy;
                    point_at(headNow, col + 0.5, row + 0.5, 0, 0, z[row * kW + col], q);
                    if (!pixel_of(headBefore, q, hx, hy)) return false;
                    ex -= hx - (col + 0.5), ey -= hy - (row + 0.5);
                }
                return true;
            };
        };
        const auto run = [&](bool boxOn, bool remove, int purpose, std::vector<float>& got) {
            SqvfrVectorsView in = view_in(depth.Get(), revA, revB, worldBefore, worldBefore, 0, 0, purpose);
            in.headBoxOn = boxOn ? 1 : 0;
            in.removeHead = remove ? 1 : 0;
            const float box[6] = {1, 1, 1, 1, 1.5f, 1};
            std::memcpy(in.headBox, box, sizeof(box));
            SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(qb, tb);
            if (h.vectors_make(&h, rig.context.Get(), &in, &out) != 1) return false;
            in = view_in(depth.Get(), revA, revB, worldNow, worldBefore, 0, 0, purpose);
            in.headBoxOn = boxOn ? 1 : 0;
            in.removeHead = remove ? 1 : 0;
            std::memcpy(in.headBox, box, sizeof(box));
            simqvfr::vectors::frame_ended();
            simqvfr::vectors::note_eye_poses(qn, tn);
            if (h.vectors_make(&h, rig.context.Get(), &in, &out) != 1 || out.headBox != (boxOn ? 1 : 0)) return false;
            got = read_vectors(rig, out.motionTexture);
            return true;
        };
        std::vector<float> got;
        double largest = 0, err = 1e9;
        if (run(true, false, SQVFR_VECTORS_UPSCALER, got)) err = max_error(got, expect(false), largest);
        gate("head box", err, largest, err <= tolerance(largest) && largest > 0.5);
        double cl = 0, ce = 0;
        if (run(false, false, SQVFR_VECTORS_UPSCALER,
                got))  // control: the box off, the cockpit takes the world's motion
            ce = max_error(got, expect(false), cl);
        control("head box", ce, largest);
        double rl = 0, re = 1e9, cockpit = 1e9, cockpitLargest = 0;
        if (run(true, true, SQVFR_VECTORS_FRAMEGEN, got)) {
            re = max_error(got, expect(true), rl);
            const auto zeroLeft = [](unsigned col, unsigned, double& ex, double& ey) {
                return ex = ey = 0, col < kW / 2;
            };
            cockpit = max_error(got, zeroLeft, cockpitLargest);
        }
        gate("head box removed", re, rl, re <= tolerance(rl) && cockpit <= tolerance(0));
    }

    // Refusals, each with its line: a multisampled depth, a depth no shader can read, api 1. Control: a readable one is
    // made.
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kTexW, td.Height = kTexH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 4;
        td.Format = DXGI_FORMAT_R32_TYPELESS, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> ms, unreadable;
        rig.device->CreateTexture2D(&td, nullptr, &ms);
        td.SampleDesc.Count = 1, td.Format = DXGI_FORMAT_D32_FLOAT, td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        rig.device->CreateTexture2D(&td, nullptr, &unreadable);
        const Cam c = yaw_cam(0, 0, 1, 0);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        out.width = 4242;
        SqvfrVectorsView in = view_in(ms.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 1);
        const bool msRefused = ms && h.vectors_make(&h, rig.context.Get(), &in, &out) == 0 && out.width == 4242;
        in = view_in(unreadable.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_UPSCALER, 1);
        const bool unreadableRefused = unreadable && h.vectors_make(&h, rig.context.Get(), &in, &out) == 0;
        in.api = 1;
        const bool d3d11OnD3d12Refused = h.vectors_make(&h, rig.context.Get(), &in, &out) == 0;
        in.api = 2;
        const bool apiRefused = h.vectors_make(&h, rig.context.Get(), &in, &out) == 0;
        check(msRefused && log_has(log,
                                   "vectors: a mod: view 1 (frame generation): refused: the depth can't be read: "
                                   "R32_TYPELESS, 4 sample(s)"),
              "vectors: a multisampled depth refused, the log names its format and samples");
        check(unreadableRefused && log_has(log,
                                           "vectors: a mod: view 1 (upscaler): refused: the depth can't be read: "
                                           "D32_FLOAT, 1 sample(s), bind flags 0x40"),
              "vectors: a depth no shader can read refused, the log names its format and bind flags");
        check(d3d11OnD3d12Refused && apiRefused && log_has(log, "refused: api 2 isn't offered"),
              "vectors: api 1 with D3D11 context refused cleanly, and api 2 refused with its line");
        std::vector<float> zBox(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> boxDepth = depth_texture(rig, zBox, revA, revB);
        in = view_in(boxDepth.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_UPSCALER, 3);
        in.headBoxOn = 1;
        const float negative[6] = {1, 1, 1, -0.5f, 1, 1};
        std::memcpy(in.headBox, negative, sizeof(negative));
        check(h.vectors_make(&h, rig.context.Get(), &in, &out) == 0 &&
                  log_has(log, "vectors: a mod: view 3 (upscaler): refused: a head box side below 0"),
              "vectors: a head box side below 0 refused with its own reason");
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> good = depth_texture(rig, z, revA, revB);
        in = view_in(good.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 1);
        check(
            h.vectors_make(&h, rig.context.Get(), &in, &out) == 1 && out.width == kW &&
                log_has(log, "vectors: a mod: view 1 (frame generation): 64x48 at 8,4 of a 80x60 depth (R32_TYPELESS)"),
            "vectors control: a readable depth is made, its first line logged");
    }

    // The game's pipeline state put back: its depth bound as the depth target again, an output-merger UAV, and a
    // predicate that would skip every draw. The vectors are read back and checked while the game's depth stays bound
    // as the depth target (a depth not unbound first reads as nothing) and the predicate is set (a draw it skipped
    // would leave the call before's vectors). Controls: a state changed on purpose is seen by the same comparison; a
    // clear under the predicate is skipped (the predicate does skip work on this device).
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kTexW, td.Height = kTexH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> colour, other, probe;
        rig.device->CreateTexture2D(&td, nullptr, &colour);
        rig.device->CreateTexture2D(&td, nullptr, &other);
        rig.device->CreateTexture2D(&td, nullptr, &probe);
        td.Format = DXGI_FORMAT_R32_FLOAT, td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        ComPtr<ID3D11Texture2D> uavTexture;
        rig.device->CreateTexture2D(&td, nullptr, &uavTexture);
        ComPtr<ID3D11RenderTargetView> rtv, probeRtv;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11DepthStencilView> dsv;
        ComPtr<ID3D11UnorderedAccessView> uav;
        rig.device->CreateRenderTargetView(colour.Get(), nullptr, &rtv);
        rig.device->CreateRenderTargetView(probe.Get(), nullptr, &probeRtv);
        rig.device->CreateShaderResourceView(other.Get(), nullptr, &srv);
        rig.device->CreateUnorderedAccessView(uavTexture.Get(), nullptr, &uav);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D32_FLOAT, dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        rig.device->CreateDepthStencilView(depth.Get(), &dd, &dsv);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 64, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> cb;
        rig.device->CreateBuffer(&bd, nullptr, &cb);
        // A predicate whose result is false (nothing drawn between its begin and end), set to skip work while false.
        D3D11_QUERY_DESC qd{D3D11_QUERY_OCCLUSION_PREDICATE, 0};
        ComPtr<ID3D11Predicate> predicate;
        rig.device->CreatePredicate(&qd, &predicate);
        rig.context->Begin(predicate.Get());
        rig.context->End(predicate.Get());
        BOOL passed = TRUE;
        for (int spin = 0; spin < 100000 && rig.context->GetData(predicate.Get(), &passed, sizeof(passed), 0) != S_OK;
             ++spin) {
        }
        // The first call: the camera still (zero vectors), before the predicate is set.
        const Cam c = yaw_cam(0, 0, 1, 0), turnedCam = yaw_cam(4, 0, 1, 0);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        SqvfrVectorsView standing = view_in(depth.Get(), revA, revB, c, c, 0, 0);
        const bool first = h.vectors_make(&h, rig.context.Get(), &standing, &out) == 1;
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        ID3D11UnorderedAccessView* uavs[1] = {uav.Get()};
        rig.context->OMSetRenderTargetsAndUnorderedAccessViews(1, rtvs, dsv.Get(), 1, 1, uavs, nullptr);
        rig.context->PSSetShaderResources(3, 1, srv.GetAddressOf());
        rig.context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        rig.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        const D3D11_VIEWPORT vp{1, 2, 30, 40, 0.25f, 0.75f};
        rig.context->RSSetViewports(1, &vp);
        const float zeroColour[4] = {};
        rig.context->ClearRenderTargetView(probeRtv.Get(), zeroColour);  // (before the predicate: done)
        rig.context->SetPredication(predicate.Get(), FALSE);
        struct Seen {
            ID3D11RenderTargetView* rtv = nullptr;
            ID3D11DepthStencilView* dsv = nullptr;
            ID3D11UnorderedAccessView* uav = nullptr;
            ID3D11ShaderResourceView* srv0 = nullptr;
            ID3D11ShaderResourceView* srv3 = nullptr;
            ID3D11Buffer* cb = nullptr;
            ID3D11PixelShader* ps = nullptr;
            ID3D11Predicate* predicate = nullptr;
            BOOL predicateValue = TRUE;
            D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
            D3D11_VIEWPORT vp{};
            UINT viewports = 1;
        };
        const auto seen = [&]() {
            Seen s;
            ComPtr<ID3D11RenderTargetView> r;
            ComPtr<ID3D11DepthStencilView> d;
            ComPtr<ID3D11UnorderedAccessView> u;
            ComPtr<ID3D11ShaderResourceView> s0, s3;
            ComPtr<ID3D11Buffer> b;
            ComPtr<ID3D11PixelShader> p;
            ComPtr<ID3D11Predicate> q;
            rig.context->OMGetRenderTargetsAndUnorderedAccessViews(1, &r, &d, 1, 1, &u);
            rig.context->PSGetShaderResources(0, 1, &s0);
            rig.context->PSGetShaderResources(3, 1, &s3);
            rig.context->PSGetConstantBuffers(0, 1, &b);
            rig.context->PSGetShader(&p, nullptr, nullptr);
            rig.context->GetPredication(&q, &s.predicateValue);
            rig.context->IAGetPrimitiveTopology(&s.topology);
            rig.context->RSGetViewports(&s.viewports, &s.vp);
            s.rtv = r.Get(), s.dsv = d.Get(), s.uav = u.Get(), s.srv0 = s0.Get(), s.srv3 = s3.Get(), s.cb = b.Get();
            s.ps = p.Get(), s.predicate = q.Get();
            return s;
        };
        const auto same = [](const Seen& a, const Seen& b) {
            return a.rtv == b.rtv && a.dsv == b.dsv && a.uav == b.uav && a.srv0 == b.srv0 && a.srv3 == b.srv3 &&
                   a.cb == b.cb && a.ps == b.ps && a.predicate == b.predicate && a.predicateValue == b.predicateValue &&
                   a.topology == b.topology && a.viewports == b.viewports &&
                   std::memcmp(&a.vp, &b.vp, sizeof(a.vp)) == 0;
        };
        const Seen before = seen();
        // The second call: the camera turned, under the game's predicate, with its depth bound as the depth target.
        SqvfrVectorsView in = view_in(depth.Get(), revA, revB, turnedCam, c, 0, 0);
        const bool made = first && h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        const Seen after = seen();
        check(made && before.dsv == dsv.Get() && before.uav == uav.Get() && before.predicate == predicate.Get() &&
                  same(before, after),
              "vectors: the game's pipeline state put back (targets, its depth bound as the depth target, the output "
              "merger's UAV, shader resources, constants, shader, topology, viewport, the predicate)");
        // Control for the predicate: a clear under it is skipped (the probe stays as it was: 0).
        const float one[4] = {1, 1, 1, 1};
        rig.context->ClearRenderTargetView(probeRtv.Get(), one);
        const D3D11_VIEWPORT moved{0, 0, 30, 40, 0, 1};
        rig.context->RSSetViewports(1, &moved);
        check(!same(before, seen()), "vectors state control: a viewport changed on purpose is seen -> FAIL as it must");
        rig.context->SetPredication(nullptr, FALSE);
        rig.context->OMSetRenderTargets(0, nullptr, nullptr);
        // The probe read back: 0 where the clear under the predicate was skipped.
        D3D11_TEXTURE2D_DESC sdesc{};
        probe->GetDesc(&sdesc);
        sdesc.Usage = D3D11_USAGE_STAGING, sdesc.BindFlags = 0, sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        unsigned probeTexel = 0xffffffffu;
        if (SUCCEEDED(rig.device->CreateTexture2D(&sdesc, nullptr, &staging))) {
            rig.context->CopyResource(staging.Get(), probe.Get());
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(rig.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                std::memcpy(&probeTexel, m.pData, sizeof(probeTexel));
                rig.context->Unmap(staging.Get(), 0);
            }
        }
        check(passed == FALSE && probeTexel == 0,
              "vectors predicate control: a clear under the game's predicate is skipped -> FAIL as it must");
        // The vectors made under the predicate and with the depth bound as the depth target: the turned camera's.
        const auto expect = [&](unsigned col, unsigned row, double& ex, double& ey) {
            double p[3], bx, by;
            point_at(turnedCam, col + 0.5, row + 0.5, 0, 0, z[row * kW + col], p);
            if (!pixel_of(c, p, bx, by)) return false;
            ex = bx - (col + 0.5), ey = by - (row + 0.5);
            return true;
        };
        double err = 1e9, largest = 0;
        if (made) err = max_error(read_vectors(rig, out.motionTexture), expect, largest);
        gate("under the game's predicate, its depth still bound as the depth target", err, largest,
             made && err <= tolerance(largest) && largest > 1);
        rig.context->ClearState();
    }
    volume_tests(rig, h, log);
    simqvfr::vectors::session_ended();
    return test_result();
}
