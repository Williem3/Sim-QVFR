// The volume rungs 30, 29 and 31 (volume_tests in main.cpp calls them, in that order): parents, two view sizes
// under the debug layer, and more of the review's cases.
#pragma once

#include "common.h"

namespace {

// Volume rung 30: parents (a vehicle with wheels of one model).
void volume_parent_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log, const vol::Lens& L, vol::TView& t,
                         const double& bg) {
    using namespace vol;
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
}

// Volume rung 29: two view sizes in one session on a device with the D3D11 debug layer.
void volume_view_size_tests(const SqvfrHost& h, const vol::Lens& L, vol::TView& t, const double& bg, const auto& four) {
    using namespace vol;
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
}

// Volume rung 31: more of the review's cases (a) to (g).
void volume_review_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log, const vol::Lens& L, vol::TView& t,
                         const double& bg, const auto& four) {
    using namespace vol;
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
}

}  // namespace
