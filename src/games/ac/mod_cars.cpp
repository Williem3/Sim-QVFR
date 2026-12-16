// Assetto Corsa's mod, 0.9.11: the cars census (mod_cars_logic.h says what it answers). Log only, with the frame
// generation probe (ac_fg_probe=1): on its frames each scene draw's buffers and mesh are recorded after the draw went on
// (draw_call_after), the game's buffer writes counted (the Unmap observer), and up to 16 per-object buffers and cbCamera
// copied on the GPU and read back frames later (never the game's mapped memory, never waited for). Nothing of the
// game's is changed, and nothing runs outside its frames.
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

}  // namespace

void W0::cars_session_start() {
    cars_session_end();
    cars_ = CarsCensus();
    carsFrame_ = false;
    carsFrameNo_ = -1;
    carsSeen_ = CarsSeen();
    if (fgOn_)
        log(printf_string(
            "ac probe: cars census on (session %u): scene frames %llu/%llu, %llu/%llu, %llu/%llu and "
            "%llu/%llu of the session (pairs), a summary every %llu; eye 0's and eye 1's scene draws "
            "recorded on them (their constant buffers by stage, slot and size, mesh, shaders), up to %u "
            "per-object buffers and cbCamera copied on the GPU; useful with other cars on track near the "
            "player (a race, or a practice with AI)",
            sessions_, static_cast<unsigned long long>(kCarsAt[0]), static_cast<unsigned long long>(kCarsAt[0] + 1),
            static_cast<unsigned long long>(kCarsAt[1]), static_cast<unsigned long long>(kCarsAt[1] + 1),
            static_cast<unsigned long long>(kCarsAt[2]), static_cast<unsigned long long>(kCarsAt[2] + 1),
            static_cast<unsigned long long>(kCarsAt[3]), static_cast<unsigned long long>(kCarsAt[3] + 1),
            static_cast<unsigned long long>(kCarsEvery), kCarsCopiesMax));
}

void W0::cars_session_end() {
    for (CarsCopy& c : carsCopies_) drop(c.staging);
    carsCopies_.clear();
    drop(carsCam_);
    drop(carsCamStaging_);
    carsDraws_[0].clear();
    carsDraws_[1].clear();
    carsFirst_.clear();
    carsCopyKeys_.clear();
    carsMaps_.clear();
    carsFrame_ = false;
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
        if (!second) carsFirst_ = carsDraws_[0];
        ++cars_.frames;
    }
    carsFrame_ = false;
    if (!carsCopies_.empty()) cars_read(context);
    const uint64_t scene = counts_.sceneFrames + 1;
    bool second = false;
    const int no = cars_census_frame(scene, second);
    if (no >= 0 && !quiet_ && (!second || carsFrameNo_ == no)) {
        carsFrame_ = true;
        carsFrameNo_ = no + (second ? 100 : 0);
        carsSceneFrame_ = scene;
        carsDraws_[0].clear();
        carsDraws_[1].clear();
        carsMaps_.clear();
        if (!second) carsCopyKeys_.clear();
        carsQpc_[second ? 1 : 0] = t0.QuadPart;
    }
    if (scene % kCarsEvery == 0 && scene != carsSceneFrame_)
        log(printf_string(
            "ac probe: cars census summary (session %u, scene frame %llu): census frames taken %u of 8; the "
            "last: eye 0 scene draws=%llu car-like=%llu groups=%llu; its CPU %.3f ms a census frame; "
            "census work outside its frames %llu",
            sessions_, static_cast<unsigned long long>(scene), cars_.frames,
            static_cast<unsigned long long>(cars_.lastDraws), static_cast<unsigned long long>(cars_.lastCars),
            static_cast<unsigned long long>(cars_.lastGroups),
            cars_.cpuFrames ? cars_.cpuMs / static_cast<double>(cars_.cpuFrames) : 0.0,
            static_cast<unsigned long long>(cars_.otherFrameWork)));
    if (carsFrame_) {
        cars_.cpuMs += cars_ms_since(t0.QuadPart);
        ++cars_.cpuFrames;
    }
}

// A draw after it went on, on a census frame: an eye's scene draw recorded.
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
    drop(vb);
    drop(ib);
    d.count = call->count;
    d.start = call->start;
    d.baseVertex = call->baseVertex;
    d.instances = call->instances;
    d.doubled = carsDoubled_;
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
    ID3D11Buffer* object = nullptr;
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
            if (stage == 0 && bd.ByteWidth == kCarsObjectBytes && !d.object) {
                d.object = c.ptr;
                d.objectMaps = c.maps;
                object = cbs[slot];
                object->AddRef();
            }
            if (e == 0 && stage == 0 && slot == 0 && bd.ByteWidth == kCarsCameraBytes && carsDraws_[0].empty() &&
                device_) {
                // cbCamera on this frame (its position at +192), a GPU copy read back with the objects'.
                CarsCopy cc;
                const D3D11_BUFFER_DESC sd = {kCarsCameraBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
                if (carsCopies_.size() < 4 * kCarsCopiesMax &&
                    SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &cc.staging)) && cc.staging) {
                    context->CopyResource(cc.staging, cbs[slot]);
                    cc.frame = current_;
                    cc.frameNo = carsFrameNo_;
                    cc.group = 0;
                    cc.bytes = kCarsCameraBytes;
                    carsCopies_.push_back(cc);
                }
            }
            drop(cbs[slot]);
        }
    }
    // Eye 0: a large group's per-object buffer copied (the pair's first frame picks, the second copies the same).
    if (e == 0 && object && device_) {
        const uint64_t key = cars_key(d, CarsId::Mesh, 0);
        const bool second = carsFrameNo_ >= 100;
        bool want = false;
        if (second)
            want = std::find(carsCopyKeys_.begin(), carsCopyKeys_.end(), key) != carsCopyKeys_.end();
        else if (d.count >= kCarsBigIndices && carsCopyKeys_.size() < kCarsCopiesMax &&
                 std::find(carsCopyKeys_.begin(), carsCopyKeys_.end(), key) == carsCopyKeys_.end()) {
            carsCopyKeys_.push_back(key);
            want = true;
        }
        bool copiedThisFrame = false;
        for (const CarsCopy& c : carsCopies_)
            copiedThisFrame = copiedThisFrame || (c.frame == current_ && c.group == key);
        if (want && !copiedThisFrame) {
            CarsCopy cc;
            const D3D11_BUFFER_DESC sd = {kCarsObjectBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
            if (SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &cc.staging)) && cc.staging) {
                context->CopyResource(cc.staging, object);
                cc.frame = current_;
                cc.frameNo = carsFrameNo_;
                cc.group = key;
                cc.bytes = kCarsObjectBytes;
                carsCopies_.push_back(cc);
            }
        }
    }
    drop(object);
    carsDraws_[e].push_back(std::move(d));
    cars_.cpuMs += cars_ms_since(t0.QuadPart);
}

// The copies back (a few frames on, never waited for): each object's world translation and the camera's position.
void W0::cars_read(ID3D11DeviceContext* context) {
    for (auto it = carsCopies_.begin(); it != carsCopies_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(it->staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < it->frame + 60) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            const auto* f = static_cast<const float*>(m.pData);
            const int no = it->frameNo % 100;
            if (carsSeen_.frameNo != no) {
                carsSeen_ = CarsSeen();
                carsSeen_.frameNo = no;
            }
            CarsObject o;
            o.group = it->group;
            o.second = it->frameNo >= 100;
            if (it->group == 0) {
                // The camera: stamped into every object of its frame (read in order: the camera copy comes first).
                for (CarsObject& x : carsSeen_.objects)
                    if (x.second == o.second && x.group != 0) std::memcpy(x.cam, f + 48, sizeof(x.cam));
                o.cam[0] = f[48];
                o.cam[1] = f[49];
                o.cam[2] = f[50];
            } else {
                o.t[0] = f[3];
                o.t[1] = f[7];
                o.t[2] = f[11];
                for (const CarsObject& x : carsSeen_.objects)
                    if (x.group == 0 && x.second == o.second) std::memcpy(o.cam, x.cam, sizeof(o.cam));
            }
            carsSeen_.objects.push_back(o);
            context->Unmap(it->staging, 0);
        }
        drop(it->staging);
        it = carsCopies_.erase(it);
    }
    // Both frames of a pair read: each object's distance and speed.
    if (carsSeen_.frameNo >= 0 && !carsSeen_.objects.empty() && carsCopies_.empty()) {
        std::vector<CarsObject> objs;
        for (const CarsObject& o : carsSeen_.objects)
            if (o.group) objs.push_back(o);
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        const double dt = static_cast<double>(carsQpc_[1] - carsQpc_[0]) / static_cast<double>(freq.QuadPart);
        const std::vector<CarsSpeed> sp = cars_speeds(objs, dt);
        int k = 0;
        for (const CarsSpeed& s : sp)
            log(printf_string(
                "ac probe: cars census %d object %d: group %016llx, distance %.2f m from the camera, speed "
                "%.1f m/s (%.1f km/h), %.1f m/s against the camera over %.1f ms -> %s",
                carsSeen_.frameNo + 1, k++, static_cast<unsigned long long>(s.group), s.distance, s.speed,
                s.speed * 3.6, s.relSpeed, dt * 1000,
                s.own           ? "the player's own car (within 3 m, moving with the camera)"
                : s.speed < 0.5 ? "still (scenery, or a parked car)"
                                : "another moving object (another car?)"));
        if (sp.empty())
            log(printf_string(
                "ac probe: cars census %d objects: %zu per-object buffers read back, none in both frames of "
                "the pair (no group with %u or more indices kept its mesh identity)",
                carsSeen_.frameNo + 1, objs.size(), kCarsBigIndices));
        carsSeen_ = CarsSeen();
    }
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
        "ac probe: cars census %d/4%s (session %u, frame %llu, scene frame %llu, %s): eye 0 scene draws=%zu "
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
    std::sort(groups.begin(), groups.end(),
              [](const CarsGroup& a, const CarsGroup& b) { return a.car != b.car ? a.car : a.indices > b.indices; });
    for (size_t i = 0; i < groups.size() && i < kCarsGroupsShown; ++i) {
        const CarsGroup& g = groups[i];
        log(printf_string(
            "ac probe: cars census %d%s group %zu: %016llx car=%d draws=%llu indices=%llu vb=%llx ib=%llx "
            "vs=%016llx ps=%016llx object_rewritten=%llu (%s) first_draw=%llu",
            no + 1, second ? "b" : "a", i, static_cast<unsigned long long>(g.key), g.car ? 1 : 0,
            static_cast<unsigned long long>(g.draws), static_cast<unsigned long long>(g.indices),
            static_cast<unsigned long long>(g.vb), static_cast<unsigned long long>(g.ib),
            static_cast<unsigned long long>(g.vs), static_cast<unsigned long long>(g.ps),
            static_cast<unsigned long long>(g.rewrites),
            g.draws < 2  ? "one draw"
            : g.rewrites ? "Mapped again between its draws"
                         : "once for the group",
            static_cast<unsigned long long>(g.firstIndex)));
    }
    if (!second) return;
    // The second frame: following the first's groups, by each identity; the eyes' order.
    for (int k = 0; k < static_cast<int>(CarsId::Count); ++k) {
        const CarsFollow all = cars_follow(carsFirst_, d0, static_cast<CarsId>(k), false),
                         car = cars_follow(carsFirst_, d0, static_cast<CarsId>(k), true);
        log(printf_string(
            "ac probe: cars census %d follow by %s: all groups found=%llu ambiguous=%llu lost=%llu of %llu; "
            "car groups found=%llu ambiguous=%llu lost=%llu of %llu",
            no + 1, cars_id_name(static_cast<CarsId>(k)), static_cast<unsigned long long>(all.found),
            static_cast<unsigned long long>(all.ambiguous), static_cast<unsigned long long>(all.lost),
            static_cast<unsigned long long>(all.groups), static_cast<unsigned long long>(car.found),
            static_cast<unsigned long long>(car.ambiguous), static_cast<unsigned long long>(car.lost),
            static_cast<unsigned long long>(car.groups)));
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
