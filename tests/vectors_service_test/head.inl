// The head's rungs (SIM_QVFR_TEST_MAIN in main.cpp calls them): the first user's case, the head's motion taken
// out (combined matrices, w = -z, a turned focus camera, a refusal's gap, VIEW-space poses) and the head's box.
#pragma once

#include "common.h"

namespace {

// The head: the first user's case through the head's box.
void head_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log, const double& revA, const double& revB,
                const auto& apart) {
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
}

}  // namespace
