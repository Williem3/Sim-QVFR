// The vector helper test's shared part (tests/vectors_service_test/main.cpp, the one file compiled): the cameras'
// pinhole geometry, the WARP rig, the gates and their controls, and the moving volumes' scene (namespace vol).
#pragma once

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
#include "../test_util.h"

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
                  offsetof(SqvfrVectorsView, flowFarM) == 1012 &&
                  offsetof(SqvfrVectorsView, volumeBufferState) == 1016 &&
                  offsetof(SqvfrVectorsView, volumeBufferBeforeState) == 1020 && sizeof(SqvfrVectorsView) == 1024,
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

}  // namespace
