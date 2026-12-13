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

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "engine/vectors_service.h"
#include "mod_api/host_services.h"
#include "mod_api/mod.hpp"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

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
        const bool apiRefused = h.vectors_make(&h, rig.context.Get(), &in, &out) == 0;
        check(msRefused && log_has(log,
                                   "vectors: a mod: view 1 (frame generation): refused: the depth can't be read: "
                                   "R32_TYPELESS, 4 sample(s)"),
              "vectors: a multisampled depth refused, the log names its format and samples");
        check(unreadableRefused && log_has(log,
                                           "vectors: a mod: view 1 (upscaler): refused: the depth can't be read: "
                                           "D32_FLOAT, 1 sample(s), bind flags 0x40"),
              "vectors: a depth no shader can read refused, the log names its format and bind flags");
        check(apiRefused && log_has(log, "refused: api 1 isn't offered"), "vectors: api 1 refused with its line");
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
    simqvfr::vectors::session_ended();
    return test_result();
}
