// Assetto Corsa's mod, 0.9.14: other cars' own motion through the core's vector helper, as moving volumes
// (mod_cars_live_logic.h says what is learned and how). Built with the SDK alone. On with [mod_ac] ac_cars (ini only;
// unset: on with ac_framegen=1 or ac_upscale=1; 0 turns only this off).
//
// The render thread, eye 0's scene draws only (draw_call_after):
//  - every draw: its mesh (IAGetVertexBuffers, IAGetIndexBuffer, the call's arguments) looked up in what was learned: one
//    hash lookup. A representative body or wheel draw: its world matrix (the bound cbPerObject's first 64 bytes) copied
//    on the GPU into the mod's own buffer (one CopySubresourceRegion) and a record kept. An unknown mesh: once, whether
//    its bound-buffer set marks moving draws (the uncovered count that asks for a learning);
//  - on a learning pair's two frames every draw is recorded and its cbPerObject (with cbCamera) copied into a staging
//    buffer (the census's copy), read back without waiting two or more frames later and analysed (cars_learn);
//  - at eye 0's scene end the records become the frame's volumes, handed to every helper call of the frame (the four
//    views, frame generation's and the upscaler's, the check's): the same input, which the helper shares.
// Nothing of the game's is read on the CPU; nothing runs outside eye 0's scene pass but the read-backs and the lines.
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "mod.hpp"

namespace acmod {

namespace {

template <class T>
void drop(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

int64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double qpc_ms(int64_t from, int64_t to) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return static_cast<double>(to - from) * 1000.0 / static_cast<double>(f.QuadPart);
}

constexpr uint32_t kCarsLearnCopyBytes = kCarsWorldBase + kCarsObjectBytes * kCarsWorldMax;
constexpr uint64_t kCarsLearnGiveUp = 60;  // frames a learning's read-back may wait
constexpr uint32_t kCarsMatrixBytes = 64;

}  // namespace

void W0::cars_live_session_start() {
    cars_live_session_end();
    carsLive_ = carsSettings_.on && (fgenLive_ || upLive_) && device_;
    carsK_ = CarsKnowledge();
    carsTrig_ = CarsTrigger();
    carsT_ = CarsTally();
    carsRecs_.clear();
    carsVols_.clear();
    carsVs_ = CarsVolStats();
    carsPassFrame_ = carsVolsFrame_ = UINT64_MAX;
    carsDrawNo_ = carsUncovered_ = carsUncoveredLast_ = 0;
    carsPassMs_ = 0;
    carsCandidate_.clear();
    carsLearn_ = 0;
    carsLRecMs_ = 0;
    carsContiguousSaid_ = -2;
    carsModeSaid_ = CarsWheelMode::Unknown;
    carsCopyFailSaid_ = false;
    if (!carsLive_) {
        if (carsSettings_.on && (fgenSettings_.on || upSettings_.on))
            fgen_log(
                printf_string("ac cars: off (session %u): neither frame generation's vectors nor the upscaler run "
                              "this session: no volumes",
                              sessions_));
        else if (!carsSettings_.on && carsSettings_.given && (fgenLive_ || upLive_))
            fgen_log(printf_string(
                "ac cars: off (session %u): ac_cars 0 (ini): other cars move with the world's vectors", sessions_));
        return;
    }
    const D3D11_BUFFER_DESC bd = {
        kCarsMatrixBytes * kCarsMaxVolumes, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
    if (FAILED(device_->CreateBuffer(&bd, nullptr, &carsMatrices_))) {
        carsMatrices_ = nullptr;
        carsLive_ = false;
        fgen_log(printf_string("ac cars: off (session %u): the matrices' buffer (%u bytes) couldn't be made", sessions_,
                               kCarsMatrixBytes * kCarsMaxVolumes));
        return;
    }
    fgen_log(printf_string(
        "ac cars: on (session %u, ac_cars %s): other cars' own motion through the helper's moving volumes; learned "
        "from "
        "late read-backs of eye 0's per-object buffers on learning pairs (the first at scene frame %llu, then every "
        "%.0f s until a car model is known, and again when %u or more moving-candidate draws of unknown meshes show "
        "in %u frames in a row; never two within %.0f s); per frame a hash lookup per eye 0 scene draw and a 64-byte "
        "GPU copy per representative body or wheel draw (at most %u), the same volumes for every view and purpose, "
        "paired by nearest within a group (the core's own frame before), the matrices column-major as cbCamera's; the "
        "player's own car never handed",
        sessions_, carsSettings_.given ? "1" : "unset: on with ac_framegen or ac_upscale",
        static_cast<unsigned long long>(kCarsLearnFirst), kCarsRetryS, kCarsUncoveredMin, kCarsUncoveredFrames,
        kCarsLearnGapS, kCarsMaxVolumes));
}

void W0::cars_live_session_end() {
    // (detach may run off the render thread: references let go, nothing drawn)
    drop(carsMatrices_);
    for (CarsFrameCopy& c : carsLCopy_) {
        drop(c.staging);
        c = CarsFrameCopy();
    }
    carsLDraws_[0].clear();
    carsLDraws_[1].clear();
    carsLearn_ = 0;
    carsVols_.clear();
    carsRecs_.clear();
    carsVolsFrame_ = UINT64_MAX;
    carsLive_ = false;
}

// A frame starts: the learning's state moved on, its read-backs taken, a new one started when it should.
void W0::cars_live_frame_begin(ID3D11DeviceContext* context) {
    if (!carsLive_ || gaveUp_.load()) return;
    const uint64_t scene = counts_.sceneFrames + 1;
    const int64_t now = qpc_now();
    const auto start_copy = [&](int k) {
        CarsFrameCopy& c = carsLCopy_[k];
        drop(c.staging);
        c = CarsFrameCopy();
        c.frame = current_;
        const D3D11_BUFFER_DESC sd = {kCarsLearnCopyBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (FAILED(device_->CreateBuffer(&sd, nullptr, &c.staging))) c.staging = nullptr;
        carsLDraws_[k].clear();
        carsLQpc_[k] = now;
        carsLScene_[k] = scene;
    };
    if (carsLearn_ == 1) {
        carsLearn_ = 2;
        start_copy(1);
    } else if (carsLearn_ == 2) {
        carsLearn_ = 3;
    } else if (carsLearn_ == 3) {
        cars_live_read(context);
    }
    if (carsLearn_ == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const double nowS = static_cast<double>(now) / static_cast<double>(f.QuadPart);
        std::string why;
        if (cars_should_learn(carsTrig_, scene, nowS, carsUncoveredLast_, carsK_, false, why)) {
            carsLearn_ = 1;
            carsLWhy_ = why;
            carsLRecMs_ = 0;
            start_copy(0);
        }
    }
    carsT_.framesLearning += carsLearn_ == 1 || carsLearn_ == 2 ? 1 : 0;
    if (scene % kCarsLiveEvery == 0) cars_live_summary();
}

// draw_call_after: eye 0's scene draws.
void W0::on_cars_draw(void* c, const SqvfrDrawCall* call) {
    if (!carsLive_ || !call || tracker_.phase() != Phase::Scene || boundKind_ != BindKind::Scene ||
        tracker_.eye() != 0 || gaveUp_.load())
        return;
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    const int64_t t0 = qpc_now();
    if (carsPassFrame_ != current_) {
        carsPassFrame_ = current_;
        carsRecs_.clear();
        carsSlots_ = 0;
        carsDrawNo_ = 0;
        carsUncovered_ = 0;
        carsPassMs_ = 0;
    }
    const uint32_t drawNo = carsDrawNo_++;
    CarsDraw d;
    ID3D11Buffer* vb = nullptr;
    UINT stride = 0, offset = 0;
    context->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibf = DXGI_FORMAT_UNKNOWN;
    UINT ibo = 0;
    context->IAGetIndexBuffer(&ib, &ibf, &ibo);
    d.vb = reinterpret_cast<uintptr_t>(vb);
    d.ib = reinterpret_cast<uintptr_t>(ib);
    d.stride = stride;
    drop(vb);
    drop(ib);
    d.count = call->count;
    d.start = call->start;
    d.baseVertex = call->baseVertex;
    d.instances = call->instances;
    const bool learning = carsLearn_ == 1 || carsLearn_ == 2;
    if (learning) {  // the learning pair: every draw recorded, its cbPerObject copied (the census's copy)
        CarsFrameCopy& copy = carsLCopy_[carsLearn_ - 1];
        cars_cbs(context, d, copy.staging ? &copy : nullptr);
        carsLDraws_[carsLearn_ - 1].push_back(d);
    }
    const uint64_t key = cars_mesh_key(d);
    ++carsT_.lookups;
    const auto it = carsK_.meshes.find(key);
    if (it == carsK_.meshes.end()) {
        if (!carsK_.cbSets.empty()) {  // (an unknown mesh: once, whether its bound-buffer set marks moving draws)
            auto cand = carsCandidate_.find(key);
            if (cand == carsCandidate_.end()) {
                if (!learning) cars_cbs(context, d, nullptr);
                ++carsT_.ruleChecks;
                if (carsCandidate_.size() > 16384) carsCandidate_.clear();
                cand = carsCandidate_.emplace(key, carsK_.cbSets.count(cars_cbset(d)) != 0).first;
            }
            carsUncovered_ += cand->second ? 1 : 0;
        }
    } else if ((it->second.kind == CarsMeshKind::Body || it->second.kind == CarsMeshKind::Wheel) && carsMatrices_ &&
               carsSlots_ < kCarsMaxVolumes && call->instances <= 1) {
        const CarsMeshInfo& m = it->second;
        const CarsModel* model = m.model && m.model <= carsK_.models.size() ? &carsK_.models[m.model - 1] : nullptr;
        const bool wanted = model && !model->sharedWithOwn &&
                            (m.kind == CarsMeshKind::Wheel
                                 ? carsK_.mode() == CarsWheelMode::Parented || carsK_.mode() == CarsWheelMode::OwnGroups
                                 : model->extents[0] > 0);
        if (wanted) {
            ID3D11Buffer* cb = nullptr;
            context->VSGetConstantBuffers(carsK_.objectSlot, 1, &cb);
            D3D11_BUFFER_DESC bd = {};
            if (cb) cb->GetDesc(&bd);
            if (cb && bd.ByteWidth == kCarsObjectBytes) {
                const PredicateOff np(context);
                const D3D11_BOX box = {0, 0, 0, kCarsMatrixBytes, 1, 1};
                context->CopySubresourceRegion(carsMatrices_, 0, carsSlots_ * kCarsMatrixBytes, 0, 0, cb, 0, &box);
                CarsRec r;
                r.wheel = m.kind == CarsMeshKind::Wheel;
                r.mesh = key;
                r.slot = carsSlots_++;
                r.draw = drawNo;
                carsRecs_.push_back(r);
                ++carsT_.copies;
            } else if (!carsCopyFailSaid_) {
                carsCopyFailSaid_ = true;
                fgen_log(printf_string(
                    "ac cars (session %u, frame %llu): a representative draw has no %u-byte buffer at vertex slot %u "
                    "(%u bytes there): its volume not handed (said once)",
                    sessions_, static_cast<unsigned long long>(current_), kCarsObjectBytes, carsK_.objectSlot,
                    bd.ByteWidth));
            }
            drop(cb);
        }
    }
    const double ms = qpc_ms(t0, qpc_now());
    carsPassMs_ += ms;
    if (learning) carsLRecMs_ += ms;
}

// Eye 0's scene is complete (before the helper's calls): the frame's volumes.
void W0::cars_live_scene_end() {
    if (!carsLive_) return;
    if (carsPassFrame_ != current_) {  // (no eye 0 scene draw seen this frame: nothing handed)
        carsVols_.clear();
        carsVolsFrame_ = UINT64_MAX;
        return;
    }
    carsVs_ = CarsVolStats();
    carsVols_ = cars_volumes(carsRecs_, carsK_, carsVs_);
    carsVolsFrame_ = current_;
    carsUncoveredLast_ = carsUncovered_;
    ++carsT_.framesOn;
    carsT_.volumes.add(static_cast<uint32_t>(carsVols_.size()));
    carsT_.wheels.add(carsVs_.parented);
    carsT_.uncovered.add(carsUncovered_);
    carsT_.cpuMs += carsPassMs_;
    ++carsT_.cpuPasses;
}

void W0::cars_live_in(SqvfrVectorsView& in) const {
    if (!carsLive_ || carsVolsFrame_ != current_ || carsVols_.empty() || !carsMatrices_) return;
    in.volumes = carsVols_.data();
    in.volumeCount = static_cast<uint32_t>(carsVols_.size());
    in.volumeFlags = SQVFR_VECTORS_VOLUMES_PAIR_NEAREST;
    in.volumeMaxMove = 0;  // (the default: 10 times each volume's size a frame)
    // cbPerObject's world matrix as cbCamera's: floats 4j..4j+3 output j's coefficients (the census's read-backs:
    // its translation at floats 3, 7, 11), the helper's row-vector matrix transposed.
    in.volumeLayout = SQVFR_VECTORS_CAMERA_COLUMN_MAJOR;
    in.volumeBuffer = carsMatrices_;
    in.volumeOffset = 0;
    in.volumeStride = kCarsMatrixBytes;
    in.volumeMatrixCount = carsSlots_;
}

void W0::cars_live_out(const SqvfrVectorsView& in, const SqvfrVectorsOut& out) {
    if (!carsLive_) return;
    const int p = in.purpose == SQVFR_VECTORS_UPSCALER ? 1 : 0;
    ++carsT_.calls[p];
    if (!in.volumeCount) return;
    ++carsT_.callsWithVolumes[p];
    if (out.size < offsetof(SqvfrVectorsOut, volumesThroughParent) + sizeof(out.volumesThroughParent)) return;
    carsT_.taken[p] += static_cast<uint64_t>(std::max(0, out.volumesTaken));
    carsT_.skipped[p] += static_cast<uint64_t>(std::max(0, out.volumesSkipped));
    if (in.view == 0 && out.volumesLateCalls >= 0) {  // (one view's late counts: the others' are the same input's)
        ++carsT_.lateCalls;
        carsT_.paired += static_cast<uint64_t>(std::max(0, out.volumesPaired));
        carsT_.jumped += static_cast<uint64_t>(std::max(0, out.volumesJumped));
        carsT_.unpaired += static_cast<uint64_t>(std::max(0, out.volumesUnpaired));
        carsT_.noInverse += static_cast<uint64_t>(std::max(0, out.volumesNoInverse));
        carsT_.throughParent += static_cast<uint64_t>(std::max(0, out.volumesThroughParent));
    }
}

// The learning pair's copies back (never waited for): analysed, said.
void W0::cars_live_read(ID3D11DeviceContext* context) {
    for (CarsFrameCopy& c : carsLCopy_) {
        if (c.done || current_ < c.frame + 2) continue;
        if (!c.staging) {
            c.done = true;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(c.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < c.frame + kCarsLearnGiveUp) continue;
        if (hr == S_OK && m.pData) {
            const auto* f = static_cast<const float*>(m.pData);
            if (c.cam) std::memcpy(c.camPos, f + 48, sizeof(c.camPos));
            c.worlds.resize(c.n);
            for (uint32_t i = 0; i < c.n; ++i) {
                c.worlds[i].ok = true;
                std::memcpy(c.worlds[i].m, f + (kCarsWorldBase + kCarsObjectBytes * i) / 4, sizeof(c.worlds[i].m));
            }
            context->Unmap(c.staging, 0);
            c.ok = true;
        }
        c.done = true;
        drop(c.staging);
    }
    if (!carsLCopy_[0].done || !carsLCopy_[1].done) return;
    const int64_t t0 = qpc_now();
    CarsPairIn in;
    in.a = std::move(carsLDraws_[0]);
    in.b = std::move(carsLDraws_[1]);
    in.wa = std::move(carsLCopy_[0].worlds);
    in.wb = std::move(carsLCopy_[1].worlds);
    std::memcpy(in.camA, carsLCopy_[0].camPos, sizeof(in.camA));
    std::memcpy(in.camB, carsLCopy_[1].camPos, sizeof(in.camB));
    in.camOk = carsLCopy_[0].ok && carsLCopy_[1].ok && carsLCopy_[0].cam && carsLCopy_[1].cam;
    in.capHit = carsLCopy_[0].capHit || carsLCopy_[1].capHit;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    in.dt = static_cast<double>(carsLQpc_[1] - carsLQpc_[0]) / static_cast<double>(f.QuadPart);
    const CarsLearnOut o = cars_learn(in, carsK_);
    // (the bounds census chooses its meshes by these classes)
    for (size_t j = 0; j < in.b.size(); ++j) {
        const auto mi = carsK_.meshes.find(cars_mesh_key(in.b[j]));
        if (mi == carsK_.meshes.end()) continue;
        const CarsMeshKind k = mi->second.kind;
        if (k == CarsMeshKind::Own)
            cars_motion_mesh(mi->first, CarsClass::Own);
        else if (k == CarsMeshKind::Part || k == CarsMeshKind::Body || k == CarsMeshKind::Wheel)
            cars_motion_mesh(mi->first, CarsClass::Other);
    }
    carsCandidate_.clear();
    carsT_.lastCars = o.cars;
    for (CarsFrameCopy& c : carsLCopy_) c = CarsFrameCopy();
    carsLearn_ = 0;
    cars_live_learned(o, qpc_ms(t0, qpc_now()));
}

void W0::cars_live_learned(const CarsLearnOut& o, double analysisMs) {
    const CarsKnowledge& k = carsK_;
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    const char axes[3] = {'x', 'y', 'z'};
    const CarsConvention& cv = k.conv;
    const std::string conv =
        cv.known ? printf_string(
                       "the hubs' centre at %.2f %.2f %.2f in the body's space (up %c%c, forward %c, across "
                       "%c), the ground %.2f m %s the origin on the up axis (from %u cars with a box)",
                       cv.c[0], cv.c[1], cv.c[2], cv.upSign > 0 ? '+' : '-', axes[cv.up], axes[cv.fwd], axes[cv.lat],
                       std::fabs(cv.ground), cv.ground <= 0 ? "below" : "above", cv.n)
                 : std::string("not known yet (no near car with a box from its hubs: far models get no volume)");
    const double rN = o.radiusN ? static_cast<double>(o.radiusN) : 1.0;
    fgen_log(printf_string(
        "ac cars: learning %u (session %u, scene frames %llu/%llu): %u cars, %u models known (%u new), bodies %u "
        "(representative draws), wheels %u (radius %.3f m from %.1f m/s / %.1f rad/s, hubs %.3f m above the ground, "
        "track %.2f m, wheelbase %.2f m, the hub at most %.3f m off a wheel node's origin; %u spinning parts not taken "
        "as wheels), far models %u, near cars %u (%u with a box from their hubs), far cars %u, contiguous %s (%u of %u "
        "cars' draws together, wheels after the body %u, before %u, mixed %u; wheel meshes all different on %u of %u "
        "cars), the origin's convention %s, models drawn by the player's car too (never handed) %u; the draw-time "
        "rule: %llu bound-buffer sets mark %llu of %llu other moving draws (%llu static); cbPerObject at vertex slot "
        "%u; "
        "classes static=%llu own=%llu other=%llu unknown=%llu of %llu draws, %u nodes; asked by: %s; took %.1f ms "
        "(recording %.1f ms over its two frames, the analysis %.1f ms at frame %llu)%s%s",
        k.learnings, sessions_, u(carsLScene_[0]), u(carsLScene_[1]), o.cars, o.modelsKnown, o.modelsNew, o.bodies,
        o.wheels, o.radiusSum / rN, o.speedSum / rN, o.rateSum / rN, o.boxN ? o.hubUpSum / o.boxN : 0.0,
        o.boxN ? o.trackSum / o.boxN : 0.0, o.boxN ? o.baseSum / o.boxN : 0.0, o.hubOffsetMax, o.wheelsRejected,
        o.farModels, o.nearCars, o.boxedCars, o.farCars,
        o.checkedCars ? (o.interleaved == 0 && o.sideMixed == 0 ? "yes" : "no") : "not measured (no car with wheels)",
        o.contiguousCars, o.checkedCars, o.sideAfter, o.sideBefore, o.sideMixed, o.wheelCarsUnique, o.wheelCars,
        conv.c_str(), o.sharedWithOwn, u(o.ruleValues), u(o.ruleOther), u(o.otherDraws), u(o.ruleStatic), o.slot,
        u(o.cls[0]), u(o.cls[1]), u(o.cls[2]), u(o.cls[3]), u(o.draws), o.nodes, carsLWhy_.c_str(),
        carsLRecMs_ + analysisMs, carsLRecMs_, analysisMs, u(current_),
        o.why.empty() ? "" : "; nothing learned: ", o.why.c_str()));
    if (k.contiguous != carsContiguousSaid_ || k.mode() != carsModeSaid_) {
        carsContiguousSaid_ = k.contiguous;
        carsModeSaid_ = k.mode();
        fgen_log(
            printf_string("ac cars: session verdict (session %u, after learning %u): contiguous %s (every learning's "
                          "cars with wheels "
                          "had their draws together, no other car's representative draw among them: %s); wheels %s",
                          sessions_, k.learnings, cars_contiguous_text(k.contiguous),
                          k.contiguous == 1   ? "yes"
                          : k.contiguous == 0 ? "no, at least once"
                                              : "not measured",
                          cars_wheel_mode_name(k.mode())));
    }
}

void W0::cars_live_summary() {
    const CarsTally& t = carsT_;
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    fgen_log(printf_string(
        "ac cars: summary (session %u, scene frame %llu): learnings %u, models %zu, cars at the last learning %u; a "
        "frame: volumes median %u, wheels with a parent median %u, uncovered median %u (last frame: %zu volumes, "
        "%u bodies, %u wheels; dropped: no parent %u, unboxed %u, the cap %u, the player's %u, the wheel mode %u); "
        "calls with volumes: frame generation %llu of %llu, upscaler %llu of %llu; the helper took %llu, skipped %llu; "
        "paired %.1f%% (view 0's late counts: paired %llu, through a parent %llu, jumped %llu, unpaired %llu, no "
        "inverse %llu); eye 0's pass %.3f ms of the mod's CPU a frame (%llu lookups, %llu copies, %llu rule checks); "
        "learning frames %llu",
        sessions_, u(counts_.sceneFrames + 1), carsK_.learnings, carsK_.models.size(), t.lastCars, t.volumes.median(),
        t.wheels.median(), t.uncovered.median(), carsVols_.size(), carsVs_.bodies, carsVs_.wheels,
        carsVs_.droppedNoParent, carsVs_.droppedUnboxed, carsVs_.droppedCap, carsVs_.droppedOwn, carsVs_.droppedMode,
        u(t.callsWithVolumes[0]), u(t.calls[0]), u(t.callsWithVolumes[1]), u(t.calls[1]), u(t.taken[0] + t.taken[1]),
        u(t.skipped[0] + t.skipped[1]), t.pairedPct(), u(t.paired), u(t.throughParent), u(t.jumped), u(t.unpaired),
        u(t.noInverse), t.cpuPasses ? t.cpuMs / static_cast<double>(t.cpuPasses) : 0.0, u(t.lookups), u(t.copies),
        u(t.ruleChecks), u(t.framesLearning)));
}

// The session's end (ac_checks): fg-objects and its control, the object texels' map.
void W0::cars_gate_lines() {
    if (!settings_.checks || !carsSettings_.on) return;
    if (!carsT_.framesOn && !carsK_.learnings) return;  // (a session that drew no eye)
    cars_live_summary();
    bool pass = false, control = false;
    fgen_log(cars_gate_objects(carsK_, carsT_, fgenGate_.fit, pass) + printf_string(" [session %u]", sessions_));
    fgen_log(cars_gate_objects_control(carsK_, carsT_, fgenGate_.fit, control));
    if (fgenGate_.map.reads)
        for (const std::string& line : fgen_map_object_lines(fgenGate_.map)) fgen_log(line);
}

}  // namespace acmod
