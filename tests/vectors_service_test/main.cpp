// Offline check of the vector helper (engine/vectors_service.h, SqvfrHost::vectors_make) through the host table on a
// WARP device. A synthetic depth image (each pixel's distance known by construction, the view at an offset rect of a
// larger texture) and two known cameras; every vector is compared with the analytic answer worked out here by plain
// pinhole geometry (not through the service's matrices): a camera that moves, one that turns, both with jitter, under
// reversed and ordinary depth terms. Then the head: with the camera fixed in the tracking space and the head's own
// motion taken out, the still world's vectors are zero; a point in the head's box moves with the head alone while the
// world outside moves with the car. Refusals (a multisampled depth, one no shader can read, api 1) with their log
// lines; the two purposes kept apart; the game's pipeline state put back. Each numeric check has a control that is
// wrong on purpose and must fail.
// This file: the entry and the volume rungs' caller; the rungs are in the files included below, all one translation
// unit (test_util.h's failure count is per file).
#include "common.h"
#include "gpu_cameras.inl"
#include "head.inl"
#include "refusals_state.inl"
#include "volumes_parents.inl"
#include "volumes_session.inl"
#include "volumes_shapes.inl"

namespace {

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

    volume_shape_tests(rig, h, L, t, bg, four, shapeName);
    volume_frame_tests(rig, h, log, L, t, bg, four);
    volume_session_tests(rig, h, log, L, t, bg, four);
    volume_pairing_tests(rig, h, log, L, t, bg, four);
    volume_parent_tests(rig, h, log, L, t, bg);
    volume_view_size_tests(h, L, t, bg, four);
    simqvfr::vectors::session_ended();

    volume_review_tests(rig, h, log, L, t, bg, four);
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

    gpu_camera_tests(rig, h, log, revA, revB, apart);
    head_tests(rig, h, log, revA, revB, apart);
    refusal_and_state_tests(rig, h, log, revA, revB);
    volume_tests(rig, h, log);
    simqvfr::vectors::session_ended();
    return test_result();
}
