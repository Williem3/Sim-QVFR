// Assetto Corsa's mod, 0.9.11: the cars census (mod_cars_logic.h says what it answers). Log only, with the frame
// generation probe (ac_fg_probe=1): on its frames each scene draw's buffers and mesh are recorded after the draw went on
// (draw_call_after), the game's buffer writes counted (the Unmap observer). 0.9.12: on both frames of each pair every
// eye 0 scene draw's per-object buffer (and cbCamera) is copied on the GPU into one staging buffer of the mod's a frame
// and read back frames later (never the game's mapped memory, never waited for); each draw is then classed by its world
// matrix in both frames (mod_cars_logic.h cars_pair). Every pair is taken, the cost window or not (its frames may hitch),
// plus one extra pair the first time three other cars are within 30 m. Nothing of the game's is changed, and nothing
// runs outside its frames.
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

double cars_ms_since(int64_t from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from) * 1000.0 / static_cast<double>(freq.QuadPart);
}

constexpr uint32_t kCarsCopyBytes = kCarsWorldBase + kCarsObjectBytes * kCarsWorldMax;
constexpr uint64_t kCarsReadGiveUp = 60;  // frames a copy may wait

}  // namespace

void W0::cars_session_start() {
    cars_session_end();
    cars_ = CarsCensus();
    carsFrame_ = false;
    carsFrameNo_ = -1;
    carsPairsTaken_ = 0;
    carsExtraAt_ = UINT64_MAX;
    carsMotion_ = CarsMotionTally();
    if (fgOn_)
        log(printf_string(
            "ac probe: cars census on (session %u): scene frames %llu/%llu, %llu/%llu, %llu/%llu and "
            "%llu/%llu of the session (pairs, the cost window or not), plus one pair the first time %u other cars are "
            "within %.0f m (at most %u pairs), a summary every %llu; eye 0's and eye 1's scene draws recorded on them "
            "(their constant buffers by stage, slot and size, mesh, shaders, vertex stride, blend and depth); every "
            "eye "
            "0 scene draw's per-object buffer (up to %u a frame) and cbCamera copied on the GPU and read back without "
            "waiting: each draw classed static, the player's own car, another moving object or unknown; useful with "
            "other cars on track near the player (a race, or a practice with AI)",
            sessions_, static_cast<unsigned long long>(kCarsAt[0]), static_cast<unsigned long long>(kCarsAt[0] + 1),
            static_cast<unsigned long long>(kCarsAt[1]), static_cast<unsigned long long>(kCarsAt[1] + 1),
            static_cast<unsigned long long>(kCarsAt[2]), static_cast<unsigned long long>(kCarsAt[2] + 1),
            static_cast<unsigned long long>(kCarsAt[3]), static_cast<unsigned long long>(kCarsAt[3] + 1),
            kCarsExtraCars, kCarsNearM, kCarsPairsMax, static_cast<unsigned long long>(kCarsEvery), kCarsWorldMax));
}

void W0::cars_copy_drop() {
    for (CarsFrameCopy& c : carsCopy_) {
        drop(c.staging);
        c = CarsFrameCopy();
    }
    carsPair_ = CarsPairIn();
    carsPairWaiting_ = false;
}

void W0::cars_session_end() {
    if (carsMotion_.pairs)
        log(printf_string("ac probe: cars census motion (session %u, at its end): %s", sessions_,
                          carsMotion_.text().c_str()));
    cars_copy_drop();
    carsDraws_[0].clear();
    carsDraws_[1].clear();
    carsFirst_.clear();
    carsMaps_.clear();
    carsFrame_ = false;
    carsMotion_ = CarsMotionTally();
}

void W0::cars_map(void* resource) {
    if (carsMaps_.size() < 65536) ++carsMaps_[resource];
}

// A frame starts: the census frame before it finished (its lines), this one armed or not; the copies read back.
void W0::cars_frame_begin(ID3D11DeviceContext* context) {
    if (!fgOn_) return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    if (carsFrame_) {
        const bool second = carsFrameNo_ >= 100;
        const int no = carsFrameNo_ % 100;
        cars_lines(no, second);
        if (!second) {
            carsFirst_ = carsDraws_[0];
        } else {
            // The pair complete: classed once both frames' copies are back.
            carsPair_.a = carsFirst_;
            carsPair_.b = carsDraws_[0];
            carsPair_.eye1 = carsDraws_[1];
            LARGE_INTEGER freq;
            QueryPerformanceFrequency(&freq);
            carsPair_.dt = static_cast<double>(carsQpc_[1] - carsQpc_[0]) / static_cast<double>(freq.QuadPart);
            carsPairWaiting_ = true;
            carsPairNo_ = no;
        }
        ++cars_.frames;
    }
    carsFrame_ = false;
    cars_read(context);
    const uint64_t scene = counts_.sceneFrames + 1;
    bool second = false;
    int no = cars_census_frame(scene, second);
    if (no < 0 && carsExtraAt_ != UINT64_MAX && (scene == carsExtraAt_ || scene == carsExtraAt_ + 1)) {
        no = 4;
        second = scene == carsExtraAt_ + 1;
    }
    // (a pair's first frame only while its copies aren't still awaited and under the session's pairs; the second only
    // right after its first)
    const bool armFirst = !second && carsPairsTaken_ < kCarsPairsMax && !carsPairWaiting_;
    const bool armSecond = second && carsFrameNo_ == no && carsCopy_[0].frame + 1 == current_;
    if (no >= 0 && (armFirst || armSecond)) {
        carsFrame_ = true;
        carsFrameNo_ = no + (second ? 100 : 0);
        carsSceneFrame_ = scene;
        carsDraws_[0].clear();
        carsDraws_[1].clear();
        carsMaps_.clear();
        carsQpc_[second ? 1 : 0] = t0.QuadPart;
        if (!second) {
            cars_copy_drop();
            ++carsPairsTaken_;
        }
        CarsFrameCopy& c = carsCopy_[second ? 1 : 0];
        drop(c.staging);
        c = CarsFrameCopy();
        c.frame = current_;
        const D3D11_BUFFER_DESC sd = {kCarsCopyBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (!device_ || FAILED(device_->CreateBuffer(&sd, nullptr, &c.staging))) c.staging = nullptr;
    } else if (no >= 0 && !second && !armFirst) {
        log(printf_string(
            "ac probe: cars census %d skipped (session %u, scene frame %llu): %s", no + 1, sessions_,
            static_cast<unsigned long long>(scene),
            carsPairWaiting_ ? "the pair before's copies not read back yet" : "the session's census pairs all taken"));
    }
    if (scene % kCarsEvery == 0 && scene != carsSceneFrame_)
        log(printf_string(
            "ac probe: cars census summary (session %u, scene frame %llu): census frames taken %u; the last: eye 0 "
            "scene draws=%llu car-like=%llu groups=%llu; its CPU %.3f ms a census frame; census work outside its "
            "frames %llu; motion: %s",
            sessions_, static_cast<unsigned long long>(scene), cars_.frames,
            static_cast<unsigned long long>(cars_.lastDraws), static_cast<unsigned long long>(cars_.lastCars),
            static_cast<unsigned long long>(cars_.lastGroups),
            cars_.cpuFrames ? cars_.cpuMs / static_cast<double>(cars_.cpuFrames) : 0.0,
            static_cast<unsigned long long>(cars_.otherFrameWork), carsMotion_.text().c_str()));
    if (carsFrame_) {
        cars_.cpuMs += cars_ms_since(t0.QuadPart);
        ++cars_.cpuFrames;
    }
}

// A draw after it went on, on a census frame: an eye's scene draw recorded; eye 0's per-object buffer copied.
void W0::cars_draw(ID3D11DeviceContext* context, const SqvfrDrawCall* call) {
    if (!carsFrame_) {
        ++cars_.otherFrameWork;
        return;
    }
    if (!call || tracker_.phase() != Phase::Scene || boundKind_ != BindKind::Scene) return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1) return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    CarsFrameCopy& copy = carsCopy_[carsFrameNo_ >= 100 ? 1 : 0];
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
    d.doubled = carsDoubled_;
    {  // blend (target 0) and depth, as a draw-time rule could read them
        ID3D11BlendState* bs = nullptr;
        float factor[4];
        UINT mask = 0;
        context->OMGetBlendState(&bs, factor, &mask);
        if (bs) {
            D3D11_BLEND_DESC bd = {};
            bs->GetDesc(&bd);
            d.om |= bd.RenderTarget[0].BlendEnable ? 1u : 0u;
            drop(bs);
        }
        ID3D11DepthStencilState* ds = nullptr;
        UINT ref = 0;
        context->OMGetDepthStencilState(&ds, &ref);
        if (ds) {
            D3D11_DEPTH_STENCIL_DESC dd = {};
            ds->GetDesc(&dd);
            d.om |= (dd.DepthEnable ? 2u : 0u) | (dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL ? 4u : 0u);
            drop(ds);
        } else {
            d.om |= 2u | 4u;  // (the default state: depth on, written)
        }
    }
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    if (vs) {
        const VsInfo& i = vs_info(vs);
        d.vs = i.identified ? i.hash : reinterpret_cast<uintptr_t>(vs);
        drop(vs);
    }
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (ps) {
        const PsInfo& i = ps_info(ps);
        d.ps = i.identified ? i.hash : reinterpret_cast<uintptr_t>(ps);
        drop(ps);
    }
    for (int stage = 0; stage < 2; ++stage) {
        ID3D11Buffer* cbs[14] = {};
        if (stage == 0)
            context->VSGetConstantBuffers(0, 14, cbs);
        else
            context->PSGetConstantBuffers(0, 14, cbs);
        for (uint32_t slot = 0; slot < 14; ++slot) {
            if (!cbs[slot]) continue;
            D3D11_BUFFER_DESC bd = {};
            cbs[slot]->GetDesc(&bd);
            CarsCb c;
            c.stage = stage;
            c.slot = slot;
            c.bytes = bd.ByteWidth;
            c.ptr = reinterpret_cast<uintptr_t>(cbs[slot]);
            const auto it = carsMaps_.find(cbs[slot]);
            c.maps = it == carsMaps_.end() ? 0 : it->second;
            d.cbs.push_back(c);
            if (e == 0 && copy.staging) {
                // cbCamera (its position at +192) at the copy's start, the draw's cbPerObject after it (whole: 80 bytes).
                if (stage == 0 && slot == 0 && bd.ByteWidth == kCarsCameraBytes && !copy.cam) {
                    const D3D11_BOX box = {0, 0, 0, kCarsCameraBytes, 1, 1};
                    context->CopySubresourceRegion(copy.staging, 0, 0, 0, 0, cbs[slot], 0, &box);
                    copy.cam = true;
                }
                if (stage == 0 && bd.ByteWidth == kCarsObjectBytes && !d.object) {
                    d.object = c.ptr;
                    d.objectMaps = c.maps;
                    if (copy.n < kCarsWorldMax) {
                        const D3D11_BOX box = {0, 0, 0, kCarsObjectBytes, 1, 1};
                        context->CopySubresourceRegion(copy.staging, 0, kCarsWorldBase + kCarsObjectBytes * copy.n, 0,
                                                       0, cbs[slot], 0, &box);
                        d.world = static_cast<int32_t>(copy.n++);
                    } else {
                        copy.capHit = true;
                    }
                }
            } else if (stage == 0 && bd.ByteWidth == kCarsObjectBytes && !d.object) {
                d.object = c.ptr;
                d.objectMaps = c.maps;
            }
            drop(cbs[slot]);
        }
    }
    carsDraws_[e].push_back(std::move(d));
    cars_.cpuMs += cars_ms_since(t0.QuadPart);
}

// The copies back (a few frames on, never waited for); a pair whose both frames came back classed and said.
void W0::cars_read(ID3D11DeviceContext* context) {
    for (int k = 0; k < 2; ++k) {
        CarsFrameCopy& c = carsCopy_[k];
        if (c.done || current_ < c.frame + 2) continue;
        if (!c.staging) {  // (its staging buffer couldn't be made: nothing to read)
            c.done = true;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(c.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < c.frame + kCarsReadGiveUp) continue;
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
    if (!carsPairWaiting_ || !carsCopy_[0].done || !carsCopy_[1].done) return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    CarsPairIn& in = carsPair_;
    in.wa = carsCopy_[0].worlds;
    in.wb = carsCopy_[1].worlds;
    std::memcpy(in.camA, carsCopy_[0].camPos, sizeof(in.camA));
    std::memcpy(in.camB, carsCopy_[1].camPos, sizeof(in.camB));
    in.camOk = carsCopy_[0].ok && carsCopy_[1].ok && carsCopy_[0].cam && carsCopy_[1].cam;
    in.capHit = carsCopy_[0].capHit || carsCopy_[1].capHit;
    const CarsPairOut o = cars_pair(in);
    ++carsMotion_.pairs;
    carsMotion_.extras += carsPairNo_ >= 4 ? 1 : 0;
    carsMotion_.otherDraws.push_back(o.cls[static_cast<int>(CarsClass::Other)]);
    cars_pair_lines(carsPairNo_, in, o);
    // The extra pair: the first time kCarsExtraCars other cars are within kCarsNearM after the first census.
    if (!carsMotion_.extraTaken && o.nearCars >= kCarsExtraCars && carsPairsTaken_ < kCarsPairsMax &&
        counts_.sceneFrames >= kCarsAt[0]) {
        carsMotion_.extraTaken = true;
        carsExtraAt_ = counts_.sceneFrames + 2;
        log(printf_string(
            "ac probe: cars census extra pair (session %u): %llu other cars within %.0f m in census "
            "%d: one more pair at scene frames %llu/%llu",
            sessions_, static_cast<unsigned long long>(o.nearCars), kCarsNearM, carsPairNo_ + 1,
            static_cast<unsigned long long>(carsExtraAt_), static_cast<unsigned long long>(carsExtraAt_ + 1)));
    }
    cars_copy_drop();
    cars_.cpuMs += cars_ms_since(t0.QuadPart);
}

// A pair classed: its lines (what moves, what tells the other cars apart at draw time, the cars, the cost).
void W0::cars_pair_lines(int no, const CarsPairIn& in, const CarsPairOut& o) {
    const int n = no + 1;
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    const auto pct = [](uint64_t a, uint64_t b) {
        return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0;
    };
    const uint64_t st = o.cls[0], own = o.cls[1], other = o.cls[2], unk = o.cls[3];
    log(printf_string(
        "ac probe: cars census %d motion (session %u, %s, %.1f ms apart): eye 0 scene draws=%llu, their per-object "
        "buffers copied in both frames %llu (cap %u a frame %s; cbCamera %s); followed by mesh + draw order %llu, mesh "
        "alone %llu, the k-th draw of its mesh %llu, not followed %llu; classes: static=%llu own=%llu other=%llu "
        "unknown=%llu (static: the world matrix the same within %.0f mm; own: moved, within %.0f m of the camera and "
        "within %.0f cm of where it was against it; other: moved against the camera; unknown: not followed or no copy)",
        n, sessions_, no >= 4 ? "the extra pair" : "a fixed pair", in.dt * 1000, u(o.draws), u(o.copied), kCarsWorldMax,
        in.capHit ? "HIT: draws beyond it unknown" : "not hit", in.camOk ? "read" : "NOT read: every draw unknown",
        u(o.by[0]), u(o.by[1]), u(o.by[2]), u(o.by[3]), u(st), u(own), u(other), u(unk), kCarsStillM * 1000,
        kCarsOwnReachM, kCarsOwnSteadyM * 100));
    // The draw-time rule: per kind, the values only moving draws have, and what they mark.
    std::string rules;
    for (const CarsRule& r : o.rules)
        if (!r.loose)
            rules += printf_string("%s%s: %llu values mark %llu/%llu other (%.1f%%), %llu/%llu own, %llu static",
                                   rules.empty() ? "" : "; ", cars_kind_name(r.kind), u(r.values), u(r.otherCovered),
                                   u(other), pct(r.otherCovered, other), u(r.ownCovered), u(own), u(r.staticCovered));
    std::string loose;
    for (const CarsRule& r : o.rules)
        if (r.loose)
            loose += printf_string("%s%s: %llu values mark %llu/%llu other (%.1f%%), %llu static",
                                   loose.empty() ? "" : "; ", cars_kind_name(r.kind), u(r.values), u(r.otherCovered),
                                   u(other), pct(r.otherCovered, other), u(r.staticCovered));
    const CarsRule* best = cars_best_rule(o, false);
    const CarsRule* bestLoose = cars_best_rule(o, true);
    const bool found = best && other && pct(best->otherCovered, other) >= kCarsRulePct;
    const bool foundLoose = bestLoose && other && pct(bestLoose->otherCovered, other) >= kCarsRulePct;
    log(printf_string(
        "ac probe: cars census %d rule (session %u): values only moving draws have, by kind: %s. Allowing a value's "
        "static draws up to 5%% of its other draws: %s. -> %s",
        n, sessions_, rules.empty() ? "none" : rules.c_str(), loose.empty() ? "none" : loose.c_str(),
        !other  ? "NO OTHER MOVING DRAW this pair (no other car near?)"
        : found ? printf_string("RULE FOUND: %s (%llu values) marks %.1f%% of the other cars' draws with %llu static",
                                cars_kind_name(best->kind), u(best->values), pct(best->otherCovered, other),
                                u(best->staticCovered))
                      .c_str()
        : foundLoose
            ? printf_string("RULE FOUND (loose): %s (%llu values) marks %.1f%% of the other cars' draws with %llu "
                            "static",
                            cars_kind_name(bestLoose->kind), u(bestLoose->values), pct(bestLoose->otherCovered, other),
                            u(bestLoose->staticCovered))
                  .c_str()
            : printf_string("NO RULE: the best (%s) marks %.1f%% of the other cars' draws, %.0f%% wanted",
                            best ? cars_kind_name(best->kind) : "none", best ? pct(best->otherCovered, other) : 0.0,
                            kCarsRulePct)
                  .c_str()));
    // The values themselves: those only moving draws have (by other draws), and those shared with static ones.
    std::vector<CarsValue> only, shared;
    for (const CarsValue& v : o.values) {
        if (!v.n[2] && !v.n[1]) continue;
        (v.n[0] ? shared : only).push_back(v);
    }
    const auto by_other = [](const CarsValue& a, const CarsValue& b) { return a.n[2] > b.n[2]; };
    std::sort(only.begin(), only.end(), by_other);
    std::sort(shared.begin(), shared.end(), by_other);
    std::string onlyText, sharedText;
    for (size_t i = 0; i < only.size() && i < 16; ++i)
        onlyText +=
            printf_string("%s%s other=%llu own=%llu", onlyText.empty() ? "" : "; ",
                          cars_value_text(only[i].kind, only[i].value).c_str(), u(only[i].n[2]), u(only[i].n[1]));
    for (size_t i = 0; i < shared.size() && i < 12; ++i)
        sharedText += printf_string("%s%s other=%llu own=%llu static=%llu", sharedText.empty() ? "" : "; ",
                                    cars_value_text(shared[i].kind, shared[i].value).c_str(), u(shared[i].n[2]),
                                    u(shared[i].n[1]), u(shared[i].n[0]));
    log(printf_string(
        "ac probe: cars census %d values (the most other draws first): only in moving draws: %s; shared "
        "with static draws: %s",
        n, onlyText.empty() ? "none" : onlyText.c_str(), sharedText.empty() ? "none" : sharedText.c_str()));
    // The other cars.
    std::string cars;
    for (size_t i = 0; i < o.cars.size() && i < 12; ++i) {
        const CarsCar& c = o.cars[i];
        cars += printf_string(
            "%s#%zu %.1f m %.1f m/s draws=%llu indices=%llu matrices=%u parts_rotating=%u "
            "fastest=%.1f rad/s",
            cars.empty() ? "" : "; ", i, c.dist, c.speed, u(c.draws), u(c.indices), c.matrices, c.rotating, c.maxRate);
    }
    double maxRate = 0;
    uint64_t rotating = 0;
    for (const CarsCar& c : o.cars) {
        maxRate = std::max(maxRate, c.maxRate);
        rotating += c.rotating;
    }
    log(printf_string(
        "ac probe: cars census %d cars: %zu other moving objects clustered (parts within %.0f m and %.0f m/s of each "
        "other); near (within %.0f m) %llu with %.1f draws each, far %llu with %.1f draws each (levels of detail); "
        "parts with their own rotation %llu, the fastest %.1f rad/s against its body (%s); nearest first: %s",
        n, o.cars.size(), kCarsPartM, kCarsPartMps, kCarsNearM, u(o.nearCars),
        o.nearCars ? static_cast<double>(o.nearDraws) / static_cast<double>(o.nearCars) : 0.0, u(o.farCars),
        o.farCars ? static_cast<double>(o.farDraws) / static_cast<double>(o.farCars) : 0.0, u(rotating), maxRate,
        maxRate > 1.0 ? "wheels spin through the world matrix" : "no part spins through the world matrix",
        cars.empty() ? "none" : cars.c_str()));
    std::string skins;
    for (const CarsSkin& s : o.skins)
        skins += printf_string("%s%s (%llu matrix blocks) own=%llu other=%llu", skins.empty() ? "" : "; ",
                               cars_value_text(CarsKind::Cb, s.value).c_str(), u((s.value & 0xffffffffu) / 64),
                               u(s.own), u(s.other));
    log(
        printf_string("ac probe: cars census %d skinned or flexed: buffers moving draws bind with matrix-sized blocks "
                      "besides the world matrix (not cbCamera's 320 or cbPerObject's 80 bytes): %s",
                      n, skins.empty() ? "none" : skins.c_str()));
    log(printf_string(
        "ac probe: cars census %d cost (eye 0's pass): other moving draws %llu, their indices %llu, distinct "
        "per-object contents %llu (one copy each a frame); eye 1: %llu draws, the same mesh at the same place for "
        "%llu of the %llu other moving draws; the focus view: drawn by the same call %llu of %llu; census CPU %.3f ms "
        "over %u census frames so far (it may hitch on its frames), copies %llu",
        n, u(other), u(o.otherIndices), u(o.otherContents), u(o.eye1Draws), u(o.otherEye1Same), u(other),
        u(o.otherDoubled), u(other), cars_.cpuMs, cars_.frames, u(o.copied)));
}

// A census frame over: its lines (the second frame of a pair adds the follow and the eyes' order).
void W0::cars_lines(int no, bool second) {
    const std::vector<CarsDraw>& d0 = carsDraws_[0];
    const std::vector<CarsSignature> sig = cars_signatures(d0);
    uint64_t cars = 0, doubled = 0, objectMaps = 0;
    for (const CarsDraw& d : d0) {
        cars += cars_is_car(d, sig, d0.size());
        doubled += d.doubled;
    }
    // The per-object buffers' Maps this frame (both eyes' passes): the buffers bound as the 80-byte VS one.
    std::vector<uintptr_t> objects;
    for (const CarsDraw& d : d0)
        if (d.object && std::find(objects.begin(), objects.end(), d.object) == objects.end())
            objects.push_back(d.object);
    for (uintptr_t o : objects) {
        const auto it = carsMaps_.find(reinterpret_cast<const void*>(o));
        objectMaps += it == carsMaps_.end() ? 0 : it->second;
    }
    std::vector<CarsGroup> groups = cars_groups(d0, CarsId::Mesh);
    uint64_t carGroups = 0, maxDraws = 0;
    for (const CarsGroup& g : groups) {
        carGroups += g.car;
        maxDraws = std::max(maxDraws, g.draws);
    }
    std::string marks;
    for (const CarsSignature& s : sig)
        if (cars_marker(s, d0.size()))
            marks += printf_string("%s%s b%u %uB x%llu", marks.empty() ? "" : ", ", s.stage ? "ps" : "vs", s.slot,
                                   s.bytes, static_cast<unsigned long long>(s.draws));
    cars_.lastDraws = d0.size();
    cars_.lastCars = cars;
    cars_.lastGroups = groups.size();
    const char* which = second ? "the pair's second" : "the pair's first";
    log(printf_string(
        "ac probe: cars census %d%s (session %u, frame %llu, scene frame %llu, %s): eye 0 scene draws=%zu "
        "car_like=%llu "
        "(binding a buffer that marks cars: %s) groups=%zu car_groups=%llu draws_per_group=%.2f max=%llu; per-object "
        "buffers (80-byte VS cbPerObject, ksWorld at +0 by the 0.9.4 census, no reflection here) %zu distinct, Mapped "
        "%llu times this frame (both eyes): keeping each car draw's on the GPU is one copy a Map; doubled into the "
        "focus "
        "view by the same call %llu of %zu",
        no + 1, second ? "b" : "a", sessions_, static_cast<unsigned long long>(current_ - 1),
        static_cast<unsigned long long>(carsSceneFrame_), which, d0.size(), static_cast<unsigned long long>(cars),
        marks.empty() ? "none" : marks.c_str(), groups.size(), static_cast<unsigned long long>(carGroups),
        groups.empty() ? 0.0 : static_cast<double>(d0.size()) / static_cast<double>(groups.size()),
        static_cast<unsigned long long>(maxDraws), objects.size(), static_cast<unsigned long long>(objectMaps),
        static_cast<unsigned long long>(doubled), d0.size()));
    // The buffers by stage, slot and size (16 most bound): markers and multi-matrix ones (wheels, drivers, flex).
    std::string bufs;
    for (size_t i = 0; i < sig.size() && i < 16; ++i) {
        const CarsSignature& s = sig[i];
        bufs += printf_string(
            "%s%s b%u %uB x%llu%s%s", bufs.empty() ? "" : "; ", s.stage ? "ps" : "vs", s.slot, s.bytes,
            static_cast<unsigned long long>(s.draws), cars_marker(s, d0.size()) ? " marker" : "",
            s.bytes >= 128 && s.bytes != kCarsCameraBytes ? printf_string(" (%u matrices fit)", s.bytes / 64).c_str()
                                                          : "");
    }
    log(printf_string(
        "ac probe: cars census %d%s buffers (stage, slot, size, draws binding it; marker: bound by under half "
        "of the draws, not cbCamera's or cbPerObject's size; N matrices fit: more than one 64-byte block): %s",
        no + 1, second ? "b" : "a", bufs.empty() ? "none" : bufs.c_str()));
    if (!second) return;
    // The second frame: following the first's groups, by each identity; the eyes' order.
    for (int k = 0; k < static_cast<int>(CarsId::Count); ++k) {
        const CarsFollow all = cars_follow(carsFirst_, d0, static_cast<CarsId>(k), false);
        log(printf_string(
            "ac probe: cars census %d follow by %s: all groups found=%llu ambiguous=%llu lost=%llu of %llu", no + 1,
            cars_id_name(static_cast<CarsId>(k)), static_cast<unsigned long long>(all.found),
            static_cast<unsigned long long>(all.ambiguous), static_cast<unsigned long long>(all.lost),
            static_cast<unsigned long long>(all.groups)));
    }
    log(printf_string(
        "ac probe: cars census %d eyes: eye 1's scene draws %zu, the same mesh at the same place in eye 0's "
        "and eye 1's passes %llu of %zu (the focus views' are the same calls doubled: %llu of eye 0's); "
        "census CPU %.3f ms over %llu census frames so far; census work outside its frames %llu",
        no + 1, carsDraws_[1].size(), static_cast<unsigned long long>(cars_same_order(d0, carsDraws_[1])),
        std::max(d0.size(), carsDraws_[1].size()), static_cast<unsigned long long>(doubled), cars_.cpuMs,
        static_cast<unsigned long long>(cars_.frames + 1), static_cast<unsigned long long>(cars_.otherFrameWork)));
}

}  // namespace acmod
