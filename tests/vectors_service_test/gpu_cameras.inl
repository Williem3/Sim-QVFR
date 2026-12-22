// The GPU cameras' rungs (SIM_QVFR_TEST_MAIN in main.cpp calls them): postProjection, the core's own frame
// before's camera, the head with GPU cameras, refusals, the bindings put back, the late probe, a view not affine.
#pragma once

#include "common.h"

namespace {

// The GPU cameras: postProjection through the non-affine view.
void gpu_camera_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log, const double& revA, const double& revB,
                      const auto& apart) {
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
}

}  // namespace
