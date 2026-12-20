// Assetto Corsa's mod, 0.9.14: other cars' own motion through the core's vector helper, as moving volumes
// (mod_cars_live_logic.h says what is learned and how). Built with the SDK alone. On with [mod_ac] ac_cars (ini only;
// unset: on with frame generation or the upscaler, as the player's switches or their developer keys decide; 0 turns
// only this off).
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
        "%.0f s until a car model is known, at most %u times, and again when %u or more moving-candidate draws of "
        "unknown meshes show in %u frames in a row, at most %u times outside the first minute after a model; never two "
        "within %.0f s); per frame a hash lookup per eye 0 scene draw and a 64-byte "
        "GPU copy per representative body or wheel draw (at most %u), the same volumes for every view and purpose, "
        "paired by nearest within a group (the core's own frame before), the matrices column-major as cbCamera's; the "
        "player's own car never handed; each model's volumes from its own meshes' bounds (read back by the mod: at "
        "most "
        "%u meshes and %llu MB a frame, never on a learning or census frame or in the cost window), else its own hubs, "
        "else none (no axis convention shared between models); while a model seen is incomplete a learning every %.0f "
        "s (free for %.0f s after the first model, then at most %u more); learnings never in the cost window",
        sessions_, carsSettings_.given ? "1" : "unset: on with ac_framegen or ac_upscale",
        static_cast<unsigned long long>(kCarsLearnFirst), kCarsRetryS, kCarsRetryMax, kCarsUncoveredMin,
        kCarsUncoveredFrames, kCarsUncoveredMax, kCarsLearnGapS, kCarsMaxVolumes, kCarsBoundsMeshes,
        static_cast<unsigned long long>(kCarsBoundsBytes >> 20), kCarsCompleteS, kCarsBurstS, kCarsCompleteMax));
}

void W0::cars_live_session_end() {
    // (detach may run off the render thread: references let go, nothing drawn)
    cars_bounds_drop();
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
    cars_bounds_read(context);  // (0.9.15: the meshes' bounds back, never waited for)
    if (carsLearn_ == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const double nowS = static_cast<double>(now) / static_cast<double>(f.QuadPart);
        std::string why;
        // (0.9.15: never in the cost window: a learning's frames may hitch)
        if (cars_should_learn(carsTrig_, scene, nowS, carsUncoveredLast_, carsK_, quiet_ || cost_window_within(3),
                              why)) {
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
        carsNoVol_ = carsBodies_ = carsModeSkips_ = 0;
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
    if (it != carsK_.meshes.end()) {
        CarsMeshInfo& m = it->second;
        CarsModel* model = m.model && m.model <= carsK_.models.size() ? &carsK_.models[m.model - 1] : nullptr;
        // 0.9.15: a wanted mesh drawn: a candidate for the bounds reader (never on a learning or census frame, never
        // in the cost window; its buffers held until the pass's end)
        if (m.bounds == CarsBoundsState::Wanted && model && vb && !learning && !carsFrame_ && !quiet_ &&
            carsBCands_.size() < kCarsBoundsCandMax && call->instances <= 1 && stride) {
            bool dupe = false;
            for (const CarsBoundsCandRec& r : carsBCands_) dupe = dupe || r.c.mesh == key;
            if (!dupe) {
                CarsBoundsCandRec r;
                r.c.mesh = key;
                r.c.vb = d.vb;
                D3D11_BUFFER_DESC vd = {};
                vb->GetDesc(&vd);
                r.c.vbBytes = vd.ByteWidth;
                r.indexed =
                    (call->entry == SQVFR_D3D11_DRAW_INDEXED || call->entry == SQVFR_D3D11_DRAW_INDEXED_INSTANCED) &&
                    ib;
                r.index32 = ibf == DXGI_FORMAT_R32_UINT;
                r.c.ibBytes = r.indexed ? static_cast<uint64_t>(call->count) * (r.index32 ? 4 : 2) : 0;
                r.c.modelDrawn = model->drawn;
                r.c.indices = cars_indices(d);
                r.stride = stride;
                r.vbOffset = offset;
                r.ibOffset = ibo;
                r.start = call->start;
                r.count = call->count;
                r.baseVertex = call->baseVertex;
                r.model = m.model;
                r.vb = vb;
                vb->AddRef();
                if (r.indexed) {
                    r.ib = ib;
                    ib->AddRef();
                }
                carsBCands_.push_back(r);
            }
        }
        if (model && m.kind == CarsMeshKind::Body) {
            ++model->drawn;
            if (model->source == CarsVolSource::None && !model->sharedWithOwn) ++carsNoVol_;
        }
        // an incomplete model's part counts as uncovered (asks for a learning), a few learnings long
        if (model && m.kind == CarsMeshKind::Part && !model->complete && model->learnings < kCarsPartTriggerMax)
            ++carsUncovered_;
    }
    drop(vb);
    drop(ib);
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
        const bool modeOk = m.kind != CarsMeshKind::Wheel || carsK_.mode() == CarsWheelMode::Parented ||
                            carsK_.mode() == CarsWheelMode::OwnGroups;
        const bool wanted =
            model && !model->sharedWithOwn && modeOk && (m.kind == CarsMeshKind::Wheel || model->extents[0] > 0);
        carsModeSkips_ += model && !model->sharedWithOwn && !modeOk ? 1 : 0;  // (0.9.16: the summary's wheel mode)
        if (wanted) {
            ID3D11Buffer* cb = nullptr;
            context->VSGetConstantBuffers(carsK_.objectSlot, 1, &cb);
            D3D11_BUFFER_DESC bd = {};
            if (cb) cb->GetDesc(&bd);
            if (cb && bd.ByteWidth == kCarsObjectBytes) {
                carsBodies_ += m.kind == CarsMeshKind::Body ? 1 : 0;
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
    carsVs_.droppedMode += carsModeSkips_;  // (wheel draws not copied while the wheel mode isn't measured)
    carsVolsFrame_ = current_;
    carsUncoveredLast_ = carsUncovered_;
    ++carsT_.framesOn;
    carsT_.volumes.add(static_cast<uint32_t>(carsVols_.size()));
    carsT_.wheels.add(carsVs_.parented);
    carsT_.wheelVolumes.add(carsVs_.wheels);
    carsT_.uncovered.add(carsUncovered_);
    {  // 0.9.15: cars drawn without a volume, from kCarsNoVolumeAfterS after the first model was found
        LARGE_INTEGER q, f;
        QueryPerformanceCounter(&q);
        QueryPerformanceFrequency(&f);
        const double nowS = static_cast<double>(q.QuadPart) / static_cast<double>(f.QuadPart);
        if (carsTrig_.firstModelS >= 0 && nowS >= carsTrig_.firstModelS + kCarsNoVolumeAfterS) {
            carsT_.carsSeen.add(carsBodies_ + carsNoVol_);
            carsT_.noVolume.add(carsNoVol_);
        }
    }
    cars_bounds_scene_end(context_);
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
    const StallScope ss(stall_, "cars_live_read (a learning's read-back and analysis)");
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
            if (c.cam) {
                std::memcpy(c.camPos, f + 48, sizeof(c.camPos));
                std::memcpy(c.camUp, f + 4, sizeof(c.camUp));  // (the view's row 1: the camera's up in the world)
            }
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
    std::memcpy(in.camUpB, carsLCopy_[1].camUp, sizeof(in.camUpB));
    in.camUpOk = in.camOk;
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
    const double rN = o.radiusN ? static_cast<double>(o.radiusN) : 1.0;
    fgen_log(printf_string(
        "ac cars: learning %u (session %u, scene frames %llu/%llu): %u cars, %u models known (%u new), bodies %u "
        "(representative draws), wheels %u (radius %.3f m from %.1f m/s / %.1f rad/s, track %.2f m, wheelbase %.2f m, "
        "the hub at most %.3f m off a wheel node's origin; %u spinning parts not taken as wheels (why: no travel %u, "
        "spin past %.1f rad unresolved %u, the body not level %u, the axle up %u, the hub at the centre line %u, the "
        "radius out of range %u), %u off the other hubs' height; taken %u with the spin read directly, %u unwrapped "
        "from the rolling sense), far models %u, near cars %u (%u with a box from their hubs), far cars %u, contiguous "
        "%s (%u of %u "
        "cars' draws together, wheels after the body %u, before %u, mixed %u; wheel meshes all different on %u of %u "
        "cars; cars whose wheels only their known wheel meshes showed %u); models complete %u of %u, bodies with mesh "
        "bounds %u, with hub boxes %u, without a volume %u; wheels "
        "by "
        "spin %u, by shape %u; ordinal agreement %.1f%% (%llu of %llu wheel draws on the k-th body of their model; "
        "session %.1f%%, logged only); world up +y (the camera's up %s from it, the hubs' planes %s); models drawn by "
        "the player's car too (never handed) %u; the draw-time "
        "rule: %llu bound-buffer sets mark %llu of %llu other moving draws (%llu static); cbPerObject at vertex slot "
        "%u; "
        "classes static=%llu own=%llu other=%llu unknown=%llu of %llu draws, %u nodes; asked by: %s; took %.1f ms "
        "(recording %.1f ms over its two frames, the analysis %.1f ms at frame %llu)%s%s",
        k.learnings, sessions_, u(carsLScene_[0]), u(carsLScene_[1]), o.cars, o.modelsKnown, o.modelsNew, o.bodies,
        o.wheels, o.radiusSum / rN, o.speedSum / rN, o.rateSum / rN, o.boxN ? o.trackSum / o.boxN : 0.0,
        o.boxN ? o.baseSum / o.boxN : 0.0, o.hubOffsetMax, o.wheelsRejected, o.rejNoTravel, kCarsSpinMaxRad, o.rejFast,
        o.rejNotLevel, o.rejAxleUp, o.rejCentre, o.rejRadius, o.wheelsOffHeight, o.wheelsDirect, o.wheelsUnwrapped,
        o.farModels, o.nearCars, o.boxedCars, o.farCars,
        o.checkedCars ? (o.interleaved == 0 && o.sideMixed == 0 ? "yes" : "no") : "not measured (no car with wheels)",
        o.contiguousCars, o.checkedCars, o.sideAfter, o.sideBefore, o.sideMixed, o.wheelCarsUnique, o.wheelCars,
        o.shapeWheelCars, o.modelsComplete, o.modelsKnown, o.withMeshes, o.withHubs, o.withoutVolume, o.bySpin,
        o.byShape, o.ordAll ? 100.0 * static_cast<double>(o.ordAgree) / static_cast<double>(o.ordAll) : 0.0,
        u(o.ordAgree), u(o.ordAll),
        k.ordAll ? 100.0 * static_cast<double>(k.ordAgree) / static_cast<double>(k.ordAll) : 0.0,
        o.camUpDeg >= 0 ? printf_string("%.1f deg", o.camUpDeg).c_str() : "not read",
        o.hubPlaneDeg >= 0 ? printf_string("%.1f deg (median)", o.hubPlaneDeg).c_str() : "not measured",
        o.sharedWithOwn, u(o.ruleValues), u(o.ruleOther), u(o.otherDraws), u(o.ruleStatic), o.slot, u(o.cls[0]),
        u(o.cls[1]), u(o.cls[2]), u(o.cls[3]), u(o.draws), o.nodes, carsLWhy_.c_str(), carsLRecMs_ + analysisMs,
        carsLRecMs_, analysisMs, u(current_), o.why.empty() ? "" : "; nothing learned: ", o.why.c_str()));
    cars_models_said();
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
        "learning frames %llu; bounds reader: %llu meshes copied in %llu batches (%llu bytes, %.3f ms of CPU), %llu "
        "read, "
        "failed %llu past %.0f m of their node's origin (or not a float3 at byte 0), %llu a point, %llu too large for "
        "a frame's %llu MB, %llu not back; frames without a copy for a learning, census or the cost window %llu; "
        "cars a frame median %u, without a volume median %u (from %.0f s after the first model); models complete %u "
        "of %zu (from meshes %u, from hubs %u, none %u)",
        sessions_, u(counts_.sceneFrames + 1), carsK_.learnings, carsK_.models.size(), t.lastCars, t.volumes.median(),
        t.wheels.median(), t.uncovered.median(), carsVols_.size(), carsVs_.bodies, carsVs_.wheels,
        carsVs_.droppedNoParent, carsVs_.droppedUnboxed, carsVs_.droppedCap, carsVs_.droppedOwn, carsVs_.droppedMode,
        u(t.callsWithVolumes[0]), u(t.calls[0]), u(t.callsWithVolumes[1]), u(t.calls[1]), u(t.taken[0] + t.taken[1]),
        u(t.skipped[0] + t.skipped[1]), t.pairedPct(), u(t.paired), u(t.throughParent), u(t.jumped), u(t.unpaired),
        u(t.noInverse), t.cpuPasses ? t.cpuMs / static_cast<double>(t.cpuPasses) : 0.0, u(t.lookups), u(t.copies),
        u(t.ruleChecks), u(t.framesLearning), u(t.boundsCopied), u(t.boundsBatches), u(t.boundsBytes), t.boundsMs,
        u(t.boundsOk), u(t.boundsFailedRange), kCarsPartMaxM, u(t.boundsFailedPoint), u(t.boundsTooLarge),
        u(kCarsBoundsBytes >> 20), u(t.boundsNotBack), u(t.boundsSkippedFrames), t.carsSeen.median(),
        t.noVolume.median(), kCarsNoVolumeAfterS, cars_complete_count(carsK_), carsK_.models.size(),
        static_cast<unsigned>(std::count_if(carsK_.models.begin(), carsK_.models.end(),
                                            [](const CarsModel& m) { return m.source == CarsVolSource::Meshes; })),
        static_cast<unsigned>(std::count_if(carsK_.models.begin(), carsK_.models.end(),
                                            [](const CarsModel& m) { return m.source == CarsVolSource::Hubs; })),
        static_cast<unsigned>(std::count_if(carsK_.models.begin(), carsK_.models.end(),
                                            [](const CarsModel& m) { return m.source == CarsVolSource::None; }))));
}

// 0.9.15: a line per model whose volumes changed source or wheels since it was last said.
void W0::cars_models_said() {
    for (size_t i = 0; i < carsK_.models.size(); ++i) {
        CarsModel& m = carsK_.models[i];
        const std::string key =
            printf_string("%d/%u/%u", static_cast<int>(m.source), m.wheel_count(), m.complete ? 1u : 0u);
        if (key == m.said) continue;
        const std::string was =
            m.said.empty()
                ? std::string("nothing (new)")
                : printf_string("source %s, %s wheels", cars_source_name(static_cast<CarsVolSource>(m.said[0] - '0')),
                                m.said.substr(2, m.said.find('/', 2) - 2).c_str());
        m.said = key;
        fgen_log(printf_string("ac cars: model %zu (group %u): %s; %s; was: %s", i + 1, m.group,
                               cars_model_text(carsK_, m).c_str(), m.complete ? "complete" : "incomplete",
                               was.c_str()));
    }
}

// 0.9.15: the pass is over: the chosen candidates' buffers copied to staging (read back later), the game's let go.
void W0::cars_bounds_scene_end(ID3D11DeviceContext* context) {
    const StallScope ss(stall_, "cars_bounds_scene_end (the bounds reader's copies)");
    if (carsBCands_.empty()) {
        if ((carsLearn_ == 1 || carsLearn_ == 2 || carsFrame_ || quiet_) && carsLive_) ++carsT_.boundsSkippedFrames;
        return;
    }
    const int64_t t0 = qpc_now();
    std::vector<CarsBoundsCand> cands;
    for (const CarsBoundsCandRec& r : carsBCands_) cands.push_back(r.c);
    const bool allowed = context && device_ && carsBBatches_.size() < kCarsBoundsBatches;
    for (CarsBoundsCandRec& r : carsBCands_)
        if (r.c.vbBytes + r.c.ibBytes > kCarsBoundsBytes) {  // (never fits a frame: failed)
            CarsMeshInfo& m = carsK_.meshes[r.c.mesh];
            m.bounds = CarsBoundsState::Failed;
            ++carsT_.boundsTooLarge;
        }
    uint64_t bytes = 0;
    const std::vector<size_t> pick = cars_bounds_pick(cands, allowed, &bytes);
    if (!pick.empty()) {
        CarsBoundsBatch batch;
        batch.frame = current_;
        std::vector<uintptr_t> vbs;
        const PredicateOff np(context);
        for (size_t i : pick) {
            CarsBoundsCandRec& r = carsBCands_[i];
            CarsMeshInfo& info = carsK_.meshes[r.c.mesh];
            if (info.bounds != CarsBoundsState::Wanted) continue;
            const double scale = r.model && r.model <= carsK_.models.size() ? carsK_.models[r.model - 1].scale() : 1.0;
            CarsBoundsJob j;
            j.mesh = r.c.mesh;
            j.vbBytes = static_cast<uint32_t>(r.c.vbBytes);
            j.ibBytes = static_cast<uint32_t>(r.c.ibBytes);
            j.vbOffset = r.vbOffset;
            j.stride = r.stride;
            j.start = r.start;
            j.count = r.count;
            j.baseVertex = r.baseVertex;
            j.indexed = r.indexed;
            j.index32 = r.index32;
            j.maxM = kCarsPartMaxM / (scale > 1e-6 ? scale : 1.0);
            const auto at = std::find(vbs.begin(), vbs.end(), r.c.vb);
            if (at == vbs.end()) {
                const D3D11_BUFFER_DESC sd = {j.vbBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
                ID3D11Buffer* st = nullptr;
                if (FAILED(device_->CreateBuffer(&sd, nullptr, &st)) || !st) {
                    info.bounds = CarsBoundsState::Failed;
                    ++carsT_.boundsFailedCopy;
                    continue;
                }
                context->CopyResource(st, r.vb);
                vbs.push_back(r.c.vb);
                batch.vbCopies.push_back(st);
                j.vbCopy = batch.vbCopies.size() - 1;
            } else {
                j.vbCopy = static_cast<size_t>(at - vbs.begin());
            }
            if (j.indexed) {
                D3D11_BUFFER_DESC id = {};
                r.ib->GetDesc(&id);
                const uint64_t left =
                    static_cast<uint64_t>(r.ibOffset) + static_cast<uint64_t>(r.start) * (j.index32 ? 4 : 2);
                const D3D11_BUFFER_DESC sd = {
                    std::max<uint32_t>(j.ibBytes, 16), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
                if (left + j.ibBytes > id.ByteWidth || FAILED(device_->CreateBuffer(&sd, nullptr, &j.ibCopy))) {
                    j.ibCopy = nullptr;
                    info.bounds = CarsBoundsState::Failed;
                    ++carsT_.boundsFailedCopy;
                    continue;
                }
                const D3D11_BOX box = {static_cast<UINT>(left), 0, 0, static_cast<UINT>(left + j.ibBytes), 1, 1};
                context->CopySubresourceRegion(j.ibCopy, 0, 0, 0, 0, r.ib, 0, &box);
            }
            info.bounds = CarsBoundsState::InFlight;
            batch.jobs.push_back(j);
            ++carsT_.boundsCopied;
        }
        if (!batch.jobs.empty()) {
            carsT_.boundsBytes += bytes;
            ++carsT_.boundsBatches;
            carsBBatches_.push_back(std::move(batch));
        } else {
            for (ID3D11Buffer*& b : batch.vbCopies) drop(b);
        }
    }
    for (CarsBoundsCandRec& r : carsBCands_) {  // (nothing of the game's held past the pass)
        drop(r.vb);
        drop(r.ib);
    }
    carsBCands_.clear();
    carsT_.boundsMs += qpc_ms(t0, qpc_now());
}

// The batches back (two frames on at the least, never waited for): each mesh's bounds, then the models again.
void W0::cars_bounds_read(ID3D11DeviceContext* context) {
    const StallScope ss(stall_, "cars_bounds_read (the bounds reader's maps)");
    bool any = false;
    const int64_t t0 = qpc_now();
    for (auto it = carsBBatches_.begin(); it != carsBBatches_.end();) {
        CarsBoundsBatch& b = *it;
        if (current_ < b.frame + 2) {
            ++it;
            continue;
        }
        std::vector<D3D11_MAPPED_SUBRESOURCE> maps(b.vbCopies.size());
        std::vector<bool> mapped(b.vbCopies.size(), false);
        bool waiting = false;
        for (size_t i = 0; i < b.vbCopies.size() && !waiting; ++i) {
            const HRESULT hr = context->Map(b.vbCopies[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &maps[i]);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < b.frame + kCarsLearnGiveUp)
                waiting = true;
            else
                mapped[i] = hr == S_OK && maps[i].pData;
        }
        if (waiting) {
            for (size_t i = 0; i < b.vbCopies.size(); ++i)
                if (mapped[i]) context->Unmap(b.vbCopies[i], 0);
            ++it;
            continue;
        }
        for (CarsBoundsJob& j : b.jobs) {
            CarsMeshInfo& info = carsK_.meshes[j.mesh];
            D3D11_MAPPED_SUBRESOURCE mi = {};
            const bool ibOk = !j.ibCopy || context->Map(j.ibCopy, 0, D3D11_MAP_READ, 0, &mi) == S_OK;
            if (!mapped[j.vbCopy] || !ibOk) {
                info.bounds = CarsBoundsState::Failed;
                ++carsT_.boundsNotBack;
            } else {
                const CarsBounds cb =
                    cars_mesh_bounds(static_cast<const uint8_t*>(maps[j.vbCopy].pData), j.vbBytes, j.vbOffset, j.stride,
                                     0, j.ibCopy ? static_cast<const uint8_t*>(mi.pData) : nullptr, j.ibBytes,
                                     j.index32, j.baseVertex, j.start, j.count, j.maxM);
                if (cars_bounds_plausible(cb)) {
                    carsK_.bounds[j.mesh] = cb;
                    info.bounds = CarsBoundsState::Ok;
                    ++carsT_.boundsOk;
                } else {
                    info.bounds = CarsBoundsState::Failed;
                    ++(cb.ok ? carsT_.boundsFailedPoint : carsT_.boundsFailedRange);
                }
            }
            if (j.ibCopy && ibOk) context->Unmap(j.ibCopy, 0);
            drop(j.ibCopy);
        }
        for (size_t i = 0; i < b.vbCopies.size(); ++i) {
            if (mapped[i]) context->Unmap(b.vbCopies[i], 0);
            drop(b.vbCopies[i]);
        }
        it = carsBBatches_.erase(it);
        any = true;
    }
    if (any) {
        for (CarsModel& m : carsK_.models) cars_model_refresh(carsK_, m);
        cars_models_said();
    }
    carsT_.boundsMs += qpc_ms(t0, qpc_now());
}

void W0::cars_bounds_drop() {
    for (CarsBoundsCandRec& r : carsBCands_) {
        drop(r.vb);
        drop(r.ib);
    }
    carsBCands_.clear();
    for (CarsBoundsBatch& b : carsBBatches_) {
        for (CarsBoundsJob& j : b.jobs) drop(j.ibCopy);
        for (ID3D11Buffer*& v : b.vbCopies) drop(v);
    }
    carsBBatches_.clear();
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
