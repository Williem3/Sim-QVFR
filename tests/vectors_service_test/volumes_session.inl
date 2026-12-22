// The volume rungs 14-28 (volume_tests in main.cpp calls them): out of step, per-view lists, units, the log's
// pace, cameras, the precision self-tests; then pairing by nearest, GPU cameras, element sizes, matrix indices,
// gaps, the service log, frame generation with the car driving and more buffer refusals.
#pragma once

#include "common.h"

namespace {

// Volume rungs 14-19 (and the head's poses they use): out of step, lists culled per view, units, the log's pace,
// cameras off by a rounding, the precision self-tests.
void volume_session_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log, const vol::Lens& L, vol::TView& t,
                          const double& bg, const auto& four) {
    using namespace vol;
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
}

// Volume rungs 20-28: pairing by nearest, GPU cameras without a frame before, element sizes, matrix indices, a gap
// mid-session, vectors_service_log, unpaired groups, frame generation with the car driving, buffer refusals.
void volume_pairing_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log, const vol::Lens& L, vol::TView& t,
                          const double& bg, const auto& four) {
    using namespace vol;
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
}

}  // namespace
