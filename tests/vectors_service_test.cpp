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
void quat_of(double degrees, float (&q)[4]) {  // the same yaw as a quaternion x, y, z, w
    const double a = degrees * kPi / 180;
    q[0] = 0, q[1] = static_cast<float>(std::sin(a / 2)), q[2] = 0, q[3] = static_cast<float>(std::cos(a / 2));
}
// space -> the game's view space (x right, y up, +z forward), row vectors.
void view_matrix(const Cam& c, double (&m)[16]) {
    const double s[3] = {1, 1, -1};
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
// Tangents kL..kU, depth = a + b / z, w = z.
void projection(double a, double b, double (&m)[16]) {
    for (double& v : m) v = 0;
    m[0] = 2 / (kR - kL);
    m[5] = 2 / (kU - kD);
    m[8] = -(kR + kL) / (kR - kL);
    m[9] = -(kU + kD) / (kU - kD);
    m[10] = a;
    m[11] = 1;
    m[14] = b;
}

// The point drawn at pixel centre (px, py) of the jittered image, `z` metres ahead of camera `c`, in its space.
void point_at(const Cam& c, double px, double py, double jx, double jy, double z, double (&p)[3]) {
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
                         double jy, int purpose = SQVFR_VECTORS_UPSCALER, int view = 0) {
    SqvfrVectorsView in = sqvfr::sized<SqvfrVectorsView>();
    in.view = view;
    in.purpose = purpose;
    in.depth = depth;
    in.rect[0] = kX, in.rect[1] = kY, in.rect[2] = kW, in.rect[3] = kH;
    in.depthTerms[0] = a, in.depthTerms[1] = b;
    view_matrix(now, in.viewMatrix);
    view_matrix(before, in.viewMatrixBefore);
    projection(a, b, in.projection);
    projection(a, b, in.projectionBefore);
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

// One camera case: the vectors against the analytic answer, then the control with the two frames swapped.
void camera_case(Rig& rig, const SqvfrHost& h, const char* rung, double a, double b, const Cam& now, const Cam& before,
                 double jx, double jy) {
    std::vector<float> z(kW * kH);
    for (unsigned row = 0; row < kH; ++row)
        for (unsigned col = 0; col < kW; ++col) z[row * kW + col] = static_cast<float>(depth_z(col, row));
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
    SqvfrVectorsView in = view_in(depth.Get(), a, b, now, before, jx, jy);
    SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
    double largest = 0, err = 1e9;
    if (h.vectors_make(&h, rig.context.Get(), &in, &out) == 1)
        err = max_error(read_vectors(rig, out.motionTexture), expect(now, before), largest);
    gate(rung, err, largest,
         err <= tolerance(largest) && largest > 0.5 && out.width == kW && out.height == kH &&
             out.jitter[0] == static_cast<float>(jx) && out.depthTerms[1] == b);
    // Control: the frame before's matrices swapped with this frame's.
    SqvfrVectorsView swapped = view_in(depth.Get(), a, b, before, now, jx, jy);
    double cl = 0, ce = 0;
    if (h.vectors_make(&h, rig.context.Get(), &swapped, &out) == 1)
        ce = max_error(read_vectors(rig, out.motionTexture), expect(now, before), cl);
    control(rung, ce, largest);
}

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

    // The head: the game's camera fixed in the tracking space (a parked car), the head turned 3 degrees and moved.
    // With the head's motion taken out the still world's vectors are zero; the upscaler's, with the head in, are the
    // camera's.
    {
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
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> good = depth_texture(rig, z, revA, revB);
        in = view_in(good.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 1);
        check(
            h.vectors_make(&h, rig.context.Get(), &in, &out) == 1 && out.width == kW &&
                log_has(log, "vectors: a mod: view 1 (frame generation): 64x48 at 8,4 of a 80x60 depth (R32_TYPELESS)"),
            "vectors control: a readable depth is made, its first line logged");
    }

    // The game's pipeline state put back, its depth bound as the depth target again. Control: a state changed on
    // purpose is seen by the same comparison.
    {
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kTexW, td.Height = kTexH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> colour, other;
        rig.device->CreateTexture2D(&td, nullptr, &colour);
        rig.device->CreateTexture2D(&td, nullptr, &other);
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11DepthStencilView> dsv;
        rig.device->CreateRenderTargetView(colour.Get(), nullptr, &rtv);
        rig.device->CreateShaderResourceView(other.Get(), nullptr, &srv);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D32_FLOAT, dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        rig.device->CreateDepthStencilView(depth.Get(), &dd, &dsv);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 64, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> cb;
        rig.device->CreateBuffer(&bd, nullptr, &cb);
        rig.context->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
        rig.context->PSSetShaderResources(3, 1, srv.GetAddressOf());
        rig.context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        rig.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        const D3D11_VIEWPORT vp{1, 2, 30, 40, 0.25f, 0.75f};
        rig.context->RSSetViewports(1, &vp);
        struct Seen {
            ID3D11RenderTargetView* rtv = nullptr;
            ID3D11DepthStencilView* dsv = nullptr;
            ID3D11ShaderResourceView* srv0 = nullptr;
            ID3D11ShaderResourceView* srv3 = nullptr;
            ID3D11Buffer* cb = nullptr;
            ID3D11PixelShader* ps = nullptr;
            D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
            D3D11_VIEWPORT vp{};
            UINT viewports = 1;
        };
        const auto seen = [&]() {
            Seen s;
            ComPtr<ID3D11RenderTargetView> r;
            ComPtr<ID3D11DepthStencilView> d;
            ComPtr<ID3D11ShaderResourceView> s0, s3;
            ComPtr<ID3D11Buffer> b;
            ComPtr<ID3D11PixelShader> p;
            rig.context->OMGetRenderTargets(1, &r, &d);
            rig.context->PSGetShaderResources(0, 1, &s0);
            rig.context->PSGetShaderResources(3, 1, &s3);
            rig.context->PSGetConstantBuffers(0, 1, &b);
            rig.context->PSGetShader(&p, nullptr, nullptr);
            rig.context->IAGetPrimitiveTopology(&s.topology);
            rig.context->RSGetViewports(&s.viewports, &s.vp);
            s.rtv = r.Get(), s.dsv = d.Get(), s.srv0 = s0.Get(), s.srv3 = s3.Get(), s.cb = b.Get(), s.ps = p.Get();
            return s;
        };
        const auto same = [](const Seen& a, const Seen& b) {
            return a.rtv == b.rtv && a.dsv == b.dsv && a.srv0 == b.srv0 && a.srv3 == b.srv3 && a.cb == b.cb &&
                   a.ps == b.ps && a.topology == b.topology && a.viewports == b.viewports &&
                   std::memcmp(&a.vp, &b.vp, sizeof(a.vp)) == 0;
        };
        const Seen before = seen();
        const Cam c = yaw_cam(0, 0, 1, 0);
        SqvfrVectorsView in = view_in(depth.Get(), revA, revB, c, yaw_cam(1, 0, 1, 0), 0, 0);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        const bool made = h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        const Seen after = seen();
        check(made && before.dsv == dsv.Get() && same(before, after),
              "vectors: the game's pipeline state put back (targets, its depth bound as the depth target, shader "
              "resources, constants, shader, topology, viewport)");
        const D3D11_VIEWPORT moved{0, 0, 30, 40, 0, 1};
        rig.context->RSSetViewports(1, &moved);
        check(!same(before, seen()), "vectors state control: a viewport changed on purpose is seen -> FAIL as it must");
        rig.context->OMSetRenderTargets(0, nullptr, nullptr);
        rig.context->ClearState();
    }
    simqvfr::vectors::session_ended();
    return test_result();
}
