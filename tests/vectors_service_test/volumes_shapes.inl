// The volume rungs 1-13 (volume_tests in main.cpp calls them): the four shapes, a spinning wheel, nesting, the
// core's own copy, jumps and pairing in a group; then real scale, both purposes, just outside, the state put back,
// cost, bad input and the late probe's line.
#pragma once

#include "common.h"

namespace {

// Volume rungs 1-6: the shapes, a spinning wheel, nested volumes, the core's own copy, a jump, pairing in a group.
void volume_shape_tests(Rig& rig, const SqvfrHost& h, const vol::Lens& L, vol::TView& t, const double& bg,
                        const auto& four, const char* (&shapeName)[4]) {
    using namespace vol;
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
}

// Volume rungs 7-13: real scale, both purposes with the head, just outside, the caller's state, cost, bad input
// and the late probe's line.
void volume_frame_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log, const vol::Lens& L, vol::TView& t,
                        const double& bg, const auto& four) {
    using namespace vol;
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
}

}  // namespace
