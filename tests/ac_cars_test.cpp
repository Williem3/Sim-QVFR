// Assetto Corsa's mod 0.9.14, other cars' volumes, the pure parts (src/games/ac/mod_cars_live_logic.h), each with a
// control that must fail or differ:
//  - learning from fake read-backs of a pair of frames: three cars of one model in a line (drawn in another order in the
//    second frame: identical cars swap places in the pass), a second model, two far one-matrix cars, the player's own
//    car moving with the camera, static draws (one mesh drawn at three places); each near car's four wheels spinning
//    through their own world matrices: the classes, the cars, the models (keyed by the body's representative mesh), the
//    wheels' radius from speed over spin, their axle and hub, the boxes from the hubs, the origin's convention and the
//    far models' generic box from it; the draw-time rule (the bound-buffer sets of moving draws);
//  - contiguous and interleaved draw orders: the verdict and the wheel mode (parented; own groups when each wheel has its
//    own mesh; none when wheel meshes repeat on a car);
//  - the frame's volumes from a frame's representative draws: bodies first, wheels with their own car's body as parent,
//    groups, matrix slots, the cap at 256; a wheel whose body wasn't drawn left out;
//  - when to learn: not before the first scene frames, the retries while no model is known, never within 2 s, again on
//    sustained unknown moving-candidate draws;
//  - the fg-objects gate and its control, and a session without other cars;
//  - 0.9.15: models of their own axis conventions (y up z forward, z up y forward, one scaled 0.959): each body's box from
//    its own meshes covers its length (the control: the old generic box by another model's convention leaves its ends
//    out), the floor above the ground; wheels by spin merged over two learnings; a locked wheel by shape; a brake disc
//    and a steering wheel not taken; no bounds and no hubs: no volume; the bounds reader's budget; ordinal agreement.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "games/ac/mod_cars_live_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

struct M3 {
    double r[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
};
M3 rx(double a) {
    M3 m;
    const double c = std::cos(a), s = std::sin(a);
    const double r[9] = {1, 0, 0, 0, c, -s, 0, s, c};
    std::copy(r, r + 9, m.r);
    return m;
}
M3 ry(double a) {
    M3 m;
    const double c = std::cos(a), s = std::sin(a);
    const double r[9] = {c, 0, s, 0, 1, 0, -s, 0, c};
    std::copy(r, r + 9, m.r);
    return m;
}
// A world matrix as the census reads it (floats 4j..4j+3 output j's coefficients) from an affine (R, t).
CarsWorld world(const CarsAff& a) {
    CarsWorld w;
    w.ok = true;
    for (int j = 0; j < 3; ++j) {
        for (int k = 0; k < 3; ++k) w.m[4 * j + k] = static_cast<float>(a.r[3 * j + k]);
        w.m[4 * j + 3] = static_cast<float>(a.t[j]);
    }
    w.m[15] = 1;
    return w;
}
CarsAff aff(const M3& r, double x, double y, double z) {
    CarsAff a;
    std::copy(r.r, r.r + 9, a.r);
    a.t[0] = x, a.t[1] = y, a.t[2] = z;
    return a;
}

// A model: the body's meshes (the representative first, the largest), its wheels' (rim and tyre per wheel), the hubs in
// the body's space (x across, y up, z forward; the origin 0.30 above the ground), the radius.
struct Model {
    uintptr_t body = 0;
    uintptr_t rim[4] = {}, tyre[4] = {};
    double hubs[4][3] = {};
    double radius = 0.33;
};
Model model_a() {
    Model m;
    m.body = 100;
    for (int i = 0; i < 4; ++i) {
        m.rim[i] = 110 + i;
        m.tyre[i] = 120 + i;
    }
    const double h[4][3] = {{-0.8, 0.03, 1.35}, {0.8, 0.03, 1.35}, {-0.8, 0.03, -1.35}, {0.8, 0.03, -1.35}};
    std::copy(&h[0][0], &h[0][0] + 12, &m.hubs[0][0]);
    return m;
}
Model model_b() {
    Model m;
    m.body = 200;
    for (int i = 0; i < 4; ++i) {
        m.rim[i] = 210 + i;
        m.tyre[i] = 220 + i;
    }
    const double h[4][3] = {{-0.85, 0.06, 1.45}, {0.85, 0.06, 1.45}, {-0.85, 0.06, -1.45}, {0.85, 0.06, -1.45}};
    std::copy(&h[0][0], &h[0][0] + 12, &m.hubs[0][0]);
    m.radius = 0.36;
    return m;
}

struct Frame {
    std::vector<CarsDraw> d;
    std::vector<CarsWorld> w;
};
// A draw: the mesh `vb` (its index buffer vb + 1000), `count` indices, at world `a`; a car's draws bind one more buffer
// (PS b6 304 bytes, as the census found), static ones don't.
void draw(Frame& f, uintptr_t vb, uint32_t count, const CarsAff& a, bool car) {
    CarsDraw d;
    d.vb = vb;
    d.ib = vb + 1000;
    d.count = count;
    d.world = static_cast<int32_t>(f.w.size());
    CarsCb c0, c1, c6;
    c0.stage = 0, c0.slot = 0, c0.bytes = 320;
    c1.stage = 0, c1.slot = 1, c1.bytes = 80;
    c6.stage = 1, c6.slot = 6, c6.bytes = 304;
    d.cbs = {c0, c1};
    if (car) d.cbs.push_back(c6);
    f.w.push_back(world(a));
    f.d.push_back(d);
}
// A car of model `m` at (x, z) along world z by `travel` metres from its start (yaw 0), its wheels turned by
// travel / radius about their axle (x); `order` 0 body then wheels, 1 wheels then body, 2 the body's draws split around the
// wheels. Returns its draws' indices span.
void car(Frame& f, const Model& m, double x, double z, double travel, int order = 0, bool sharedWheels = false) {
    const CarsAff body = aff(ry(0), x, 0.30, z + travel);
    const auto body_draws = [&](int part) {
        if (part != 2) draw(f, m.body, 30000, body, true);
        if (part != 1) {
            draw(f, m.body + 1, 5000, body, true);
            draw(f, m.body + 2, 1200, body, true);
        }
    };
    const auto wheels = [&]() {
        for (int i = 0; i < 4; ++i) {
            const CarsAff hub = aff(rx(-travel / m.radius), m.hubs[i][0], m.hubs[i][1], m.hubs[i][2]);
            const CarsAff w = cars_aff_mul(body, hub);
            const uintptr_t rim = sharedWheels ? m.rim[i % 2] : m.rim[i];
            draw(f, rim, 3000, w, true);
            draw(f, m.tyre[i], 2000, w, true);
        }
    };
    if (order == 0) {
        body_draws(0);
        wheels();
    } else if (order == 1) {
        wheels();
        body_draws(0);
    } else {
        body_draws(1);
        wheels();
        body_draws(2);
    }
}

// The scene of a frame: static draws, the player's car (with the camera), cars of A in a line, one of B, two far cars.
// `t` 0 the first frame, 1 the second; `swap` draws the A cars in another order; `interleave` puts car A1's body between
// car A0's draws.
Frame scene(int t, bool swap, bool interleave, bool sharedWheels, double step = 0.3333) {
    Frame f;
    const double travel = 5 + step * t;
    for (int i = 0; i < 3; ++i) draw(f, 400, 600, aff(ry(0), -6 + 6 * i, 0, 40), false);  // (one mesh, three places)
    draw(f, 401, 9000, aff(ry(0.3), 0, 0, 0), false);
    // The player's car: 0.5 m ahead of the camera, both moving 0.2 m a frame.
    draw(f, 500, 40000, aff(ry(0), 0, 0.3, 0.5 + 0.2 * t), false);
    const Model a = model_a(), b = model_b();
    const int orderA[3] = {0, 1, 2}, swapped[3] = {2, 0, 1};
    if (interleave) {
        // car A0's body draws, A1's body, A0's wheels, A1's wheels, A2 as usual
        Frame tmp;
        car(tmp, a, -3, 10, travel, 0, sharedWheels);
        Frame tmp1;
        car(tmp1, a, 3, 10, travel, 0, sharedWheels);
        const auto copy = [&](const Frame& src, size_t from, size_t to) {
            for (size_t i = from; i < to; ++i) {
                CarsDraw d = src.d[i];
                d.world = static_cast<int32_t>(f.w.size());
                f.w.push_back(src.w[i]);
                f.d.push_back(d);
            }
        };
        copy(tmp, 0, 3);
        copy(tmp1, 0, 3);
        copy(tmp, 3, tmp.d.size());
        copy(tmp1, 3, tmp1.d.size());
        car(f, a, 0, 26, travel, 0, sharedWheels);
    } else {
        for (int k = 0; k < 3; ++k) {
            const int i = swap ? swapped[k] : orderA[k];
            car(f, a, 0, 10 + 8.0 * i, travel, 0, sharedWheels);
        }
    }
    car(f, model_b(), 6, 14, travel, 0, false);
    (void)b;
    // Two far cars of one model: one matrix, two draws each, moving 0.4 m a frame.
    for (int k = 0; k < 2; ++k) {
        const CarsAff far = aff(ry(0.1), -20 + 10 * k, 0.30, 80 + 0.4 * t + 7 * k);
        draw(f, 300, 3000, far, true);
        draw(f, 301, 900, far, true);
    }
    return f;
}

CarsPairIn pair(bool swap, bool interleave, bool sharedWheels, double step = 0.3333) {
    const Frame a = scene(0, false, interleave, sharedWheels, step), b = scene(1, swap, interleave, sharedWheels, step);
    CarsPairIn in;
    in.a = a.d;
    in.b = b.d;
    in.wa = a.w;
    in.wb = b.w;
    in.camA[0] = 0, in.camA[1] = 1.2f, in.camA[2] = 0;
    in.camB[0] = 0, in.camB[1] = 1.2f, in.camB[2] = 0.2f;
    in.camOk = true;
    in.dt = 1.0 / 90;
    return in;
}

const CarsMeshInfo* info(const CarsKnowledge& k, uintptr_t vb, uint32_t count) {
    CarsDraw d;
    d.vb = vb;
    d.ib = vb + 1000;
    d.count = count;
    const auto it = k.meshes.find(cars_mesh_key(d));
    return it == k.meshes.end() ? nullptr : &it->second;
}
uint64_t key_of(uintptr_t vb, uint32_t count) {
    CarsDraw d;
    d.vb = vb;
    d.ib = vb + 1000;
    d.count = count;
    return cars_mesh_key(d);
}

void learning() {
    CarsKnowledge k;
    const CarsPairIn in = pair(true, false, false);
    const CarsLearnOut o = cars_learn(in, k);
    char what[600];
    std::snprintf(
        what, sizeof(what),
        "learning: classes static=%llu own=%llu other=%llu unknown=%llu; %u nodes, %u cars (%u near, %u far), "
        "%zu models (%u new), %u bodies, %u wheels (%u rejected), slot %u, rule %llu sets mark %llu of %llu "
        "(%llu static)",
        static_cast<unsigned long long>(o.cls[0]), static_cast<unsigned long long>(o.cls[1]),
        static_cast<unsigned long long>(o.cls[2]), static_cast<unsigned long long>(o.cls[3]), o.nodes, o.cars,
        o.nearCars, o.farCars, k.models.size(), o.modelsNew, o.bodies, o.wheels, o.wheelsRejected, o.slot,
        static_cast<unsigned long long>(o.ruleValues), static_cast<unsigned long long>(o.ruleOther),
        static_cast<unsigned long long>(o.otherDraws), static_cast<unsigned long long>(o.ruleStatic));
    // 4 statics + the player's car; 4 near cars x 11 draws + 2 far x 2 = 48 others.
    check(o.cls[0] == 4 && o.cls[1] == 1 && o.cls[2] == 48 && o.cls[3] == 0 && o.cars == 6 && o.nearCars == 4 &&
              o.farCars == 2 && k.models.size() == 3 && o.modelsNew == 3 && o.bodies == 6 && o.wheels == 16 &&
              o.slot == 1 && o.ruleOther == 48 && o.ruleStatic == 0,
          what);
    // The models: A (three cars), B, the far one; keyed by their bodies' representative meshes.
    const CarsMeshInfo *ab = info(k, 100, 30000), *bb = info(k, 200, 30000), *fb = info(k, 300, 3000),
                       *ap = info(k, 101, 5000), *aw = info(k, 110, 3000), *bw = info(k, 213, 3000),
                       *own = info(k, 500, 40000), *st = info(k, 400, 600);
    check(ab && ab->kind == CarsMeshKind::Body && bb && bb->kind == CarsMeshKind::Body && fb &&
              fb->kind == CarsMeshKind::Body && ap && ap->kind == CarsMeshKind::Part && aw &&
              aw->kind == CarsMeshKind::Wheel && bw && bw->kind == CarsMeshKind::Wheel && own &&
              own->kind == CarsMeshKind::Own && st && st->kind == CarsMeshKind::Static && ab->model != bb->model &&
              ab->group != bb->group && aw->group != bw->group && aw->group != ab->group,
          "the meshes: bodies' and wheels' representatives (the largest of their node, drawn once), the rest of a "
          "car a part, the player's car own, the scenery static; a group per model and per wheel mesh");
    // The wheels: radius from speed over spin (0.33 / 0.36), the axle the wheel's x, the hub at its origin.
    std::snprintf(what, sizeof(what),
                  "wheels: A's radius %.4f (0.33), B's %.4f (0.36), axle %.3f %.3f %.3f (x), hub off its origin %.4f; "
                  "the learning's mean speed %.1f m/s, spin %.1f rad/s",
                  aw ? aw->radius : -1, bw ? bw->radius : -1, aw ? aw->axis[0] : 0, aw ? aw->axis[1] : 0,
                  aw ? aw->axis[2] : 0, aw ? aw->hubOffset : -1, o.speedSum / o.radiusN, o.rateSum / o.radiusN);
    check(aw && bw && close_to(aw->radius, 0.33, 1e-3) && close_to(bw->radius, 0.36, 1e-3) &&
              close_to(std::fabs(aw->axis[0]), 1, 1e-3) && aw->hubOffset < 1e-3 &&
              close_to(o.speedSum / o.radiusN, 30, 0.1),
          what);
    // The boxes from the hubs: A x +-1.1 (track 1.6 + 0.3 each side), z +-2.45 (wheelbase 2.7 + 1.1 each end), y from the
    // ground (0.03 - 0.33 = -0.30) + 0.04 to + 1.5.
    const CarsModel& A = k.models[ab->model - 1];
    const CarsModel& F = k.models[fb->model - 1];
    std::snprintf(
        what, sizeof(what),
        "A's box (from its hubs: %d) centre %.3f %.3f %.3f half %.3f %.3f %.3f; side %d, span %u, %u learnings",
        A.boxed ? 1 : 0, A.centre[0], A.centre[1], A.centre[2], A.extents[0], A.extents[1], A.extents[2], A.side(),
        A.span, A.learnings);
    check(A.boxed && close_to(A.centre[0], 0, 1e-3) && close_to(A.extents[0], 1.1, 1e-3) &&
              close_to(A.centre[2], 0, 1e-3) && close_to(A.extents[2], 2.45, 1e-3) &&
              close_to(A.centre[1] - A.extents[1], -0.26, 1e-3) && close_to(A.centre[1] + A.extents[1], 1.2, 1e-3) &&
              A.side() == 1 && A.span == 11 && A.learnings == 1 && A.source == CarsVolSource::Hubs,
          what);
    // 0.9.15: no convention carried between models: the far model (one matrix, no wheels, no bounds read) has no
    // volume; A's up axis +y from its own world matrix.
    std::snprintf(
        what, sizeof(what),
        "the far model: source %s boxed %d extents %.2f %.2f %.2f; A's up axis %d (%d), source %s, complete %d",
        cars_source_name(F.source), F.boxed ? 1 : 0, F.extents[0], F.extents[1], F.extents[2], A.up, A.upSign,
        cars_source_name(A.source), A.complete ? 1 : 0);
    check(F.source == CarsVolSource::None && !F.boxed && !F.wheels && F.extents[0] == 0 && A.up == 1 && A.upSign == 1 &&
              A.source == CarsVolSource::Hubs && !A.complete,
          what);
    check(k.contiguous == 1 && k.wheelsUnique == 1 && k.mode() == CarsWheelMode::Parented && o.contiguousCars == 4 &&
              o.checkedCars == 4,
          "contiguous: every car's draws together; wheels parented");
    // The control: the k-th draw's follow (the census's) would pair the swapped identical cars wrongly; the nearest
    // follow reads 30 m/s for every A car. Learning again (unswapped) adds a learning and averages the radius.
    const CarsLearnOut o2 = cars_learn(pair(false, false, false), k);
    check(o2.modelsNew == 0 && k.models.size() == 3 && k.learnings == 2 && info(k, 110, 3000)->radiusN == 6 &&
              close_to(info(k, 110, 3000)->radius, 0.33, 1e-3),
          "a second learning: no new model, the wheel mesh's radius averaged over both (three cars each)");
    {
        const CarsPairOut census = cars_pair(pair(true, false, false));
        double fastest = 0;
        for (const CarsCar& c : census.cars) fastest = std::max(fastest, c.speed);
        std::snprintf(what, sizeof(what),
                      "control: the census's k-th draw follow on the swapped cars reads a car at %.1f m/s (the cars do "
                      "30) -> %s",
                      fastest, fastest > 100 ? "FAIL as it must" : "CHECK");
        check(fastest > 100, what);
    }
}

void contiguity() {
    {
        CarsKnowledge k;
        cars_learn(pair(false, true, false), k);
        check(k.contiguous == 0 && k.wheelsUnique == 1 && k.mode() == CarsWheelMode::OwnGroups,
              "interleaved cars, a mesh per wheel: contiguous no, wheels without a parent in their own groups");
    }
    {
        CarsKnowledge k;
        const CarsLearnOut o = cars_learn(pair(false, true, true), k);
        check(k.contiguous == 0 && k.wheelsUnique == 0 && k.mode() == CarsWheelMode::None &&
                  o.wheelCarsUnique < o.wheelCars,
              "interleaved cars, wheel meshes repeated on a car: no wheel volumes");
    }
    {
        CarsKnowledge k;
        cars_learn(pair(false, false, false), k);
        cars_learn(pair(false, true, false), k);
        cars_learn(pair(false, false, false), k);
        check(k.contiguous == 0, "the verdict sticks: one interleaved learning makes the session's contiguity no");
    }
}

// A frame's representative draws: A0 body + 4 wheels, a far car's body, A1's wheels with no body (culled), B body + 4.
void volumes() {
    CarsKnowledge k;
    cars_learn(pair(false, false, false), k);
    {  // (0.9.15: the far model's meshes' bounds read: its box from them)
        CarsBounds b;
        b.add({-1.0, -0.3, -2.3});
        b.add({1.0, 1.2, 2.3});
        for (const uint64_t key : {key_of(300, 3000), key_of(301, 900)}) {
            k.bounds[key] = b;
            k.meshes[key].bounds = CarsBoundsState::Ok;
        }
        for (CarsModel& m : k.models) cars_model_refresh(k, m);
    }
    std::vector<CarsRec> recs;
    uint32_t slot = 0, drawNo = 0;
    const auto rec = [&](bool wheel, uint64_t mesh) {
        CarsRec r;
        r.wheel = wheel;
        r.mesh = mesh;
        r.slot = slot++;
        r.draw = drawNo;
        drawNo += 3;
        recs.push_back(r);
    };
    rec(false, key_of(100, 30000));
    for (int i = 0; i < 4; ++i) rec(true, key_of(110 + i, 3000));
    rec(false, key_of(300, 3000));
    for (int i = 0; i < 4; ++i) rec(true, key_of(110 + i, 3000));  // (A1's wheels: its body not drawn)
    rec(false, key_of(200, 30000));
    for (int i = 0; i < 4; ++i) rec(true, key_of(210 + i, 3000));
    CarsVolStats st;
    const std::vector<SqvfrVectorsVolume> v = cars_volumes(recs, k, st);
    char what[600];
    std::snprintf(
        what, sizeof(what),
        "volumes: %zu (bodies %u, wheels %u, parented %u, dropped without a parent %u); #0 box group %u matrix "
        "%u; #3 (A0's first wheel) cylinder group %u matrix %u parent %u r %.3f half width %.3f; #7 parent %u",
        v.size(), st.bodies, st.wheels, st.parented, st.droppedNoParent, v.size() > 0 ? v[0].group : 0,
        v.size() > 0 ? v[0].matrix : 0, v.size() > 3 ? v[3].group : 0, v.size() > 3 ? v[3].matrix : 0,
        v.size() > 3 ? v[3].parent : 0, v.size() > 3 ? v[3].extents[0] : 0, v.size() > 3 ? v[3].extents[1] : 0,
        v.size() > 7 ? v[7].parent : 0);
    const CarsMeshInfo* ab = info(k, 100, 30000);
    // Bodies: A0 (slot 0), far (slot 5), B (slot 10); wheels: A0's (slots 1-4, parent 1), B's (slots 11-14, parent 3).
    check(v.size() == 11 && st.bodies == 3 && st.wheels == 8 && st.parented == 8 && st.droppedNoParent == 4 &&
              v[0].shape == SQVFR_VOLUME_BOX && v[0].matrix == 1 && v[0].group == k.models[ab->model - 1].group &&
              v[1].matrix == 6 && v[2].matrix == 11 && v[3].shape == SQVFR_VOLUME_CYLINDER && v[3].matrix == 2 &&
              v[3].parent == 1 && v[6].parent == 1 && v[7].parent == 3 && v[10].matrix == 15 &&
              close_to(v[3].extents[0], 0.33 * kCarsWheelMargin, 1e-3) &&
              close_to(v[3].extents[1], 0.33 * kCarsWheelHalfWidth, 1e-3) && v[0].size == sizeof(SqvfrVectorsVolume) &&
              v[3].group != v[4].group,
          what);
    // The cap: 300 bodies, 256 taken.
    std::vector<CarsRec> many;
    for (uint32_t i = 0; i < 300; ++i) {
        CarsRec r;
        r.mesh = key_of(100, 30000);
        r.slot = i % 256;
        r.draw = i;
        many.push_back(r);
    }
    CarsVolStats cs;
    check(cars_volumes(many, k, cs).size() == 256 && cs.droppedCap == 44, "the cap: 256 volumes, the rest dropped");
    // The modes: own groups (no parent), none (no wheels).
    k.contiguous = 0;
    CarsVolStats os;
    const std::vector<SqvfrVectorsVolume> ov = cars_volumes(recs, k, os);
    size_t parents = 0;
    for (const SqvfrVectorsVolume& x : ov) parents += x.parent ? 1 : 0;
    check(ov.size() == 15 && os.wheels == 12 && parents == 0, "own groups: every wheel handed, none with a parent");
    k.wheelsUnique = 0;
    CarsVolStats ns;
    check(cars_volumes(recs, k, ns).size() == 3 && ns.droppedMode == 12, "none: bodies only");
}

void trigger() {
    CarsKnowledge k;
    CarsTrigger t;
    std::string why;
    check(!cars_should_learn(t, 10, 1.0, 0, k, false, why), "not before the first scene frames");
    check(cars_should_learn(t, kCarsLearnFirst, 2.0, 0, k, false, why) && why == "the session's first",
          "the first learning at its scene frame");
    k.learnings = 1;  // (nothing found)
    check(!cars_should_learn(t, 200, 2.0 + kCarsRetryS - 0.5, 0, k, false, why) &&
              cars_should_learn(t, 210, 2.0 + kCarsRetryS + 0.1, 0, k, false, why),
          "no model known: a retry every 8 s");
    cars_learn(pair(false, false, false), k);
    const double t0 = t.lastS;
    bool early = false, late = false;
    for (int f = 0; f < 40; ++f) early = early || cars_should_learn(t, 300 + f, t0 + 1.0, 12, k, false, why);
    for (int f = 0; f < 40; ++f) late = late || cars_should_learn(t, 400 + f, t0 + 2.5, 12, k, false, why);
    check(!early && late && why.find("moving-candidate draws of meshes not known yet") != std::string::npos &&
              t.firstModelS == t0,
          "unknown moving-candidate draws for 30 frames: a learning, never within 2 s of the last");
    // 0.9.15: models incomplete and other cars moving: a learning every 5 s (not sooner), free in the first minute after
    // the first model, then at most 12; none while busy (a learning runs or the cost window is open).
    const double t1 = t.lastS;
    const bool at3 = cars_should_learn(t, 500, t1 + 3.0, 0, k, false, why);
    const bool busy = cars_should_learn(t, 501, t1 + 5.5, 0, k, true, why);
    const bool at5 = cars_should_learn(t, 502, t1 + 5.5, 0, k, false, why);
    check(!at3 && !busy && at5 && why.find("models incomplete: 0 of 3 complete") != std::string::npos &&
              why.find("the first minute's burst") != std::string::npos,
          ("incomplete models: a learning every 5 s, none while busy: " + why).c_str());
    uint32_t after = 0;
    for (int n = 0; n < 40; ++n)
        after += cars_should_learn(t, 600 + n, t0 + kCarsBurstS + 5.5 * (n + 1), 0, k, false, why) ? 1 : 0;
    check(after == kCarsCompleteMax && t.completion == kCarsCompleteMax,
          "after the first minute: at most 12 completion learnings a session");
    for (CarsModel& m : k.models) m.complete = true;
    CarsTrigger t2;
    t2.lastS = 0;
    bool quiet = false;
    k.othersMoving = true;
    for (int f = 0; f < 100; ++f) quiet = quiet || cars_should_learn(t2, 500 + f, 10.0 + f, 3, k, false, why);
    check(!quiet, "every model complete and a few uncovered draws (under 8): no learning");
    check(!cars_should_learn(t2, 700, 1000.0, 50, k, true, why), "busy: none while a learning runs");
    // 0.9.22, the budget's other ends: alone on track (no model ever found) kCarsRetryMax retries, then none; unknown
    // moving draws outside the first minute (a car the mod can't measure stays unknown) at most kCarsUncoveredMax.
    CarsKnowledge alone;
    alone.learnings = 1;
    CarsTrigger t3;
    t3.lastS = 0;
    uint32_t retries = 0;
    for (int n = 1; n <= 40; ++n) retries += cars_should_learn(t3, 200 + n, 8.5 * n, 0, alone, false, why) ? 1 : 0;
    check(retries == kCarsRetryMax && t3.retries == kCarsRetryMax,
          "no model ever found: a retry every 8 s, kCarsRetryMax of them, then none");
    uint32_t unknown = 0;
    double now = 400;
    for (int n = 0; n < 40; ++n, now += 3) {
        bool learnt = false;
        for (int f = 0; f < 30 && !learnt; ++f)
            learnt = cars_should_learn(t3, 1000 + 40 * n + f, now, 12, alone, false, why);
        unknown += learnt ? 1 : 0;
    }
    check(unknown == kCarsUncoveredMax && why.find("(12 of 12 outside the first minute)") != std::string::npos,
          ("unknown moving draws outside the burst: at most kCarsUncoveredMax learnings, then none: " + why).c_str());
}

// ---- 0.9.15: models of their own conventions ----

// A model of any axes: `r` maps its body space to the world (a rotation), `scale` its world matrix's scale; the hubs in
// its body space, `across` the body axis its axles lie along; its wheels' radius in metres.
struct Model2 {
    uintptr_t body = 0, disc = 0, steer = 0;
    uintptr_t rim[4] = {}, tyre[4] = {};
    double r[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    double scale = 1;
    double hubs[4][3] = {};
    int across = 0, up = 1, fwd = 2;
    double radius = 0.33;
};
// y up, z forward (x across), the hubs 0.03 above the origin: as model A.
Model2 model_y(uintptr_t base) {
    Model2 m;
    m.body = base;
    for (int i = 0; i < 4; ++i) m.rim[i] = base + 10 + i, m.tyre[i] = base + 20 + i;
    const double h[4][3] = {{-0.8, 0.03, 1.35}, {0.8, 0.03, 1.35}, {-0.8, 0.03, -1.35}, {0.8, 0.03, -1.35}};
    std::copy(&h[0][0], &h[0][0] + 12, &m.hubs[0][0]);
    return m;
}
// z up, y forward (x across): the body's x to the world's -x, y to z, z to y (a rotation).
Model2 model_z(uintptr_t base, double scale = 1) {
    Model2 m;
    m.body = base;
    for (int i = 0; i < 4; ++i) m.rim[i] = base + 10 + i, m.tyre[i] = base + 20 + i;
    const double h[4][3] = {{-0.8, 1.35, 0.03}, {0.8, 1.35, 0.03}, {-0.8, -1.35, 0.03}, {0.8, -1.35, 0.03}};
    std::copy(&h[0][0], &h[0][0] + 12, &m.hubs[0][0]);
    const double r[9] = {-1, 0, 0, 0, 0, 1, 0, 1, 0};
    std::copy(r, r + 9, m.r);
    m.up = 2;
    m.fwd = 1;
    m.scale = scale;
    return m;
}
// A rotation about body axis `a` by `ang`.
M3 rot(int a, double ang) {
    return a == 0   ? rx(ang)
           : a == 1 ? ry(ang)
                    : [&] {
                          M3 m;
                          const double c = std::cos(ang), s = std::sin(ang);
                          const double v[9] = {c, -s, 0, s, c, 0, 0, 0, 1};
                          std::copy(v, v + 9, m.r);
                          return m;
                      }();
}
// A car of `m` at world x along world z by `travel`; `spins`: which wheels spin (bit i: wheel i; the others locked);
// `disc`, `steer`: a brake disc node at wheel 0's hub (spinning with it), a steering wheel node in the cabin.
// 0.9.16: the spin's sense and the pair's step and frame time (the fixtures above roll backwards: 0.9.14's rule reads
// them; spinSign 0 picks the sense a rolling wheel has: about up x travel).
double gSpinSign = -1, gStep = 0.3333, gDt = 1.0 / 90;
void car2(Frame& f, const Model2& m, double x, double z, double travel, unsigned spins, bool disc = false,
          bool steer = false) {
    CarsAff body;
    for (int q = 0; q < 9; ++q) body.r[q] = m.r[q] * m.scale;
    body.t[0] = x, body.t[1] = 0.30, body.t[2] = z + travel;
    draw(f, m.body, 30000, body, true);
    draw(f, m.body + 1, 5000, body, true);
    draw(f, m.body + 2, 1200, body, true);
    for (int i = 0; i < 4; ++i) {
        // (rolling: the body's up x forward in its own space, the travel along world z = the body's fwd axis)
        double roll = gSpinSign;
        if (roll == 0) {
            double u[3] = {}, v[3] = {};
            u[m.up] = 1, v[m.fwd] = 1;
            const double c[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
            roll = c[m.across];
        }
        const double ang = (spins >> i) & 1 ? roll * travel / m.radius : 0.0;
        const CarsAff hub = aff(rot(m.across, ang), m.hubs[i][0], m.hubs[i][1], m.hubs[i][2]);
        const CarsAff w = cars_aff_mul(body, hub);
        draw(f, m.rim[i], 3000, w, true);
        draw(f, m.tyre[i], 2000, w, true);
        if (disc && i == 0) {
            double p[3] = {m.hubs[0][0], m.hubs[0][1], m.hubs[0][2]};
            p[m.across] += 0.01;  // (its own node: the disc's matrix isn't the wheel's)
            draw(f, m.disc, 4000, cars_aff_mul(body, aff(rot(m.across, ang), p[0], p[1], p[2])), true);
        }
    }
    if (steer) {
        double p[3] = {};
        p[m.across] = -0.35, p[m.up] = 0.9, p[m.fwd] = 0.3;
        draw(f, m.steer, 2500, cars_aff_mul(body, aff(M3(), p[0], p[1], p[2])), true);
    }
}
CarsPairIn pair2(const std::vector<std::pair<Model2, unsigned>>& cars, bool disc = false, bool steer = false) {
    Frame fr[2];
    for (int t = 0; t < 2; ++t) {
        draw(fr[t], 401, 9000, aff(ry(0.3), 0, 0, 0), false);
        draw(fr[t], 500, 40000, aff(ry(0), 0, 0.3, 0.5 + 0.2 * t), false);
        for (size_t c = 0; c < cars.size(); ++c)
            car2(fr[t], cars[c].first, -6.0 + 6.0 * static_cast<double>(c), 12, 5 + gStep * t, cars[c].second,
                 disc && c == 0, steer && c == 0);
    }
    CarsPairIn in;
    in.a = fr[0].d;
    in.b = fr[1].d;
    in.wa = fr[0].w;
    in.wb = fr[1].w;
    in.camA[1] = in.camB[1] = 1.2f;
    in.camB[2] = 0.2f;
    in.camOk = true;
    in.camUpB[1] = 1;
    in.camUpOk = true;
    in.dt = gDt;
    return in;
}
uint64_t mesh_key(uintptr_t vb, uint32_t count) {
    return key_of(vb, count);
}
// Bounds in the body's space for model `m`: across +-1, along `lo`..`hi`, up from `floor` to `top`.
CarsBounds body_bounds(const Model2& m, double lo, double hi, double floor, double top) {
    CarsBounds b;
    double p[3], q[3];
    p[m.across] = -1, p[m.fwd] = lo, p[m.up] = floor;
    q[m.across] = 1, q[m.fwd] = hi, q[m.up] = top;
    b.add(p);
    b.add(q);
    return b;
}
// A wheel's tyre in its node's space: a cylinder about `across`, diameter d, width w.
CarsBounds tyre_bounds(const Model2& m, double d, double w) {
    CarsBounds b;
    double p[3] = {-d / 2, -d / 2, -d / 2}, q[3] = {d / 2, d / 2, d / 2};
    p[m.across] = -w / 2, q[m.across] = w / 2;
    b.add(p);
    b.add(q);
    return b;
}
void set_bounds(CarsKnowledge& k, uint64_t key, const CarsBounds& b) {
    k.bounds[key] = b;
    k.meshes[key].bounds = CarsBoundsState::Ok;
}
const CarsModel* model_of(const CarsKnowledge& k, uintptr_t body) {
    const CarsMeshInfo* i = info(k, body, 30000);
    return i && i->model ? &k.models[i->model - 1] : nullptr;
}
// Does a model's box cover its body's whole length (`lo`..`hi` along its forward axis, the middle across and up)?
bool covers(const float (&c)[3], const float (&e)[3], const Model2& m, double lo, double hi) {
    double p[3];
    for (const double along : {lo, hi}) {
        p[m.across] = 0, p[m.up] = 0.6, p[m.fwd] = along;
        for (int q = 0; q < 3; ++q)
            if (p[q] < c[q] - e[q] - 1e-6 || p[q] > c[q] + e[q] + 1e-6) return false;
    }
    return true;
}

void conventions() {
    const Model2 y = model_y(1000), z = model_z(2000), zs = model_z(3000, 0.959);
    CarsKnowledge k;
    const CarsLearnOut o = cars_learn(pair2({{y, 15u}, {z, 15u}, {zs, 15u}}), k);
    const CarsModel *my = model_of(k, y.body), *mz = model_of(k, z.body), *ms = model_of(k, zs.body);
    char what[900];
    std::snprintf(
        what, sizeof(what),
        "three models learned: up axes %d%+d, %d%+d, %d%+d (y, z, z); scales %.3f %.3f %.3f; wheels %u %u %u; "
        "sources %s %s %s; camera up %.1f deg, hubs' planes %.1f deg",
        my ? my->up : -9, my ? my->upSign : 0, mz ? mz->up : -9, mz ? mz->upSign : 0, ms ? ms->up : -9,
        ms ? ms->upSign : 0, my ? my->scale() : 0, mz ? mz->scale() : 0, ms ? ms->scale() : 0,
        my ? my->wheel_count() : 0, mz ? mz->wheel_count() : 0, ms ? ms->wheel_count() : 0,
        my ? cars_source_name(my->source) : "?", mz ? cars_source_name(mz->source) : "?",
        ms ? cars_source_name(ms->source) : "?", o.camUpDeg, o.hubPlaneDeg);
    check(my && mz && ms && my->up == 1 && mz->up == 2 && ms->up == 2 && my->upSign == 1 && mz->upSign == 1 &&
              close_to(ms->scale(), 0.959, 1e-3) && my->wheel_count() == 4 && mz->wheel_count() == 4 &&
              ms->wheel_count() == 4 && close_to(o.camUpDeg, 0, 1e-3) && o.hubPlaneDeg < 0.5,
          what);
    if (!my || !mz || !ms) return;
    // The control: the old generic box, A's convention (y up, z forward) taken for the z-up model, leaves its ends out.
    {
        const float oc[3] = {0, 0.47f, 0}, oe[3] = {1.1f, 0.73f, 2.45f};  // (y -0.26..1.2, z +-2.45)
        const bool covered = covers(oc, oe, z, -2.4, 2.3);
        std::snprintf(what, sizeof(what),
                      "control: the convention's generic box (y up, z forward) on the z-up model covers its length: %s "
                      "-> %s",
                      covered ? "yes" : "no", covered ? "CHECK" : "FAIL as it must");
        check(!covered, what);
    }
    // Each body's meshes' bounds read (96.7% of its indices: the body and its second mesh), a skirt to 1 cm below the
    // ground: the box from its own meshes covers its whole length, the floor lifted above the ground.
    for (const Model2* m : {&y, &z, &zs}) {
        const CarsBounds b = body_bounds(*m, -2.4, 2.3, -0.31, 1.35);
        set_bounds(k, mesh_key(m->body, 30000), b);
        set_bounds(k, mesh_key(m->body + 1, 5000), b);
    }
    for (CarsModel& m : k.models) cars_model_refresh(k, m);
    for (const auto& pr : std::vector<std::pair<const Model2*, const CarsModel*>>{{&y, my}, {&z, mz}, {&zs, ms}}) {
        const Model2& m = *pr.first;
        const CarsModel& cm = *pr.second;
        const double floorLo = cm.centre[m.up] - cm.extents[m.up];
        // the ground: the hubs (0.03) less the radius (0.33 m, in the model's units)
        const double ground = 0.03 - 0.33 / m.scale;
        std::snprintf(what, sizeof(what),
                      "a %s model (scale %.3f): source %s, box %s; its lowest %.4f, the ground %.4f (+%.0f mm floor); "
                      "%s",
                      m.up == 1 ? "y-up" : "z-up", m.scale, cars_source_name(cm.source),
                      covers(cm.centre, cm.extents, m, -2.4, 2.3) ? "covers its length" : "LEAVES ITS ENDS OUT",
                      floorLo, ground, kCarsFloorM * 1000, cars_model_text(k, cm).c_str());
        check(cm.source == CarsVolSource::Meshes && covers(cm.centre, cm.extents, m, -2.4, 2.3) &&
                  close_to(floorLo, ground + kCarsFloorM / m.scale, 1e-3) && cm.groundFromWheels,
              what);
    }
    // Without wheels the ground is the bounds' lowest point: a far model of z up.
    {
        CarsKnowledge kf;
        Model2 far = model_z(4000);
        cars_learn(pair2({{far, 0u}}), kf);
        const CarsModel* fm = model_of(kf, far.body);
        const CarsBounds b = body_bounds(far, -2.3, 2.3, -0.30, 1.2);
        set_bounds(kf, mesh_key(far.body, 30000), b);
        set_bounds(kf, mesh_key(far.body + 1, 5000), b);
        for (CarsModel& m : kf.models) cars_model_refresh(kf, m);
        check(fm && fm->source == CarsVolSource::Meshes && !fm->groundFromWheels &&
                  close_to(fm->centre[2] - fm->extents[2], -0.30 + kCarsFloorM, 1e-3) &&
                  covers(fm->centre, fm->extents, far, -2.3, 2.3),
              "a model without wheels: its box from its meshes, the floor above the bounds' lowest point");
    }
    // A model with no bounds and no hubs: no volume (the world's vectors), never another model's box.
    {
        CarsKnowledge kn;
        Model2 none = model_z(5000);
        cars_learn(pair2({{none, 0u}}), kn);
        const CarsModel* nm = model_of(kn, none.body);
        check(nm && nm->source == CarsVolSource::None && !nm->boxed,
              "a model with no bounds read and no hubs: no volume");
    }
}

void wheels_merge_and_shape() {
    char what[900];
    // Wheels merged over learnings: 0 and 1 spin in the first, 2 and 3 in the second.
    {
        const Model2 m = model_z(6000);
        CarsKnowledge k;
        cars_learn(pair2({{m, 3u}}), k);
        const CarsModel* cm = model_of(k, m.body);
        const uint32_t first = cm ? cm->wheel_count() : 0;
        cars_learn(pair2({{m, 12u}}), k);
        cm = model_of(k, m.body);
        std::snprintf(what, sizeof(what), "wheels merged: %u after the first learning, %u after the second (%s)", first,
                      cm ? cm->wheel_count() : 0, cm ? cars_source_name(cm->source) : "?");
        check(first == 2 && cm && cm->wheel_count() == 4 && cm->source == CarsVolSource::Hubs, what);
    }
    // By shape: wheel 3 locked (never spins); a brake disc spinning at wheel 0's hub; a steering wheel in the cabin.
    {
        Model2 m = model_y(7000);
        m.disc = 7090;
        m.steer = 7095;
        CarsKnowledge k;
        cars_learn(pair2({{m, 7u}}, true, true), k);
        const CarsModel* cm = model_of(k, m.body);
        const uint32_t spun = cm ? cm->wheel_count() : 0;
        const CarsMeshInfo* disc = info(k, m.disc, 4000);
        const bool discOut = disc && disc->kind != CarsMeshKind::Wheel;
        // the bounds read: the body, each wheel's rim and tyre, the disc (0.36 m), the steering wheel (0.6 m: a wheel's
        // size, but not at a corner)
        const CarsBounds b = body_bounds(m, -2.4, 2.3, -0.31, 1.35);
        set_bounds(k, mesh_key(m.body, 30000), b);
        set_bounds(k, mesh_key(m.body + 1, 5000), b);
        for (int i = 0; i < 4; ++i) {
            set_bounds(k, mesh_key(m.rim[i], 3000), tyre_bounds(m, 0.46, 0.2));
            set_bounds(k, mesh_key(m.tyre[i], 2000), tyre_bounds(m, 0.66, 0.25));
        }
        set_bounds(k, mesh_key(m.disc, 4000), tyre_bounds(m, 0.36, 0.03));
        set_bounds(k, mesh_key(m.steer, 2500), tyre_bounds(m, 0.6, 0.2));
        CarsModel& mm = k.models[info(k, m.body, 30000)->model - 1];
        cars_model_refresh(k, mm);
        const CarsMeshInfo *w3 = info(k, m.rim[3], 3000), *st = info(k, m.steer, 2500), *w0 = info(k, m.rim[0], 3000);
        std::snprintf(
            what, sizeof(what),
            "by shape: %u wheels by spin before the bounds (the disc %s), then %u (by spin %u, by shape %u, a "
            "second node at a hub left out %u, not wheels by place %u); the locked wheel %s, the steering "
            "wheel %s, the disc %s; wheel 0's cylinder radius %.3f half width %.3f from %s; %s",
            spun, discOut ? "left out" : "TAKEN", mm.wheel_count(), mm.bySpin, mm.byShape, mm.dups, mm.notByPlace,
            w3 && w3->kind == CarsMeshKind::Wheel ? "a wheel" : "NOT a wheel",
            st && st->kind == CarsMeshKind::Wheel ? "TAKEN" : "not taken",
            disc && disc->kind == CarsMeshKind::Wheel ? "TAKEN" : "not taken", w0 ? w0->radius : 0,
            w0 ? w0->halfWidth : 0, w0 && w0->fromMeshes ? "its meshes" : "speed over spin",
            cars_model_text(k, mm).c_str());
        check(spun == 3 && discOut && mm.wheel_count() == 4 && mm.byShape == 1 && mm.bySpin == 3 && mm.dups >= 1 &&
                  mm.notByPlace >= 1 && w3 && w3->kind == CarsMeshKind::Wheel && st &&
                  st->kind != CarsMeshKind::Wheel && disc && disc->kind != CarsMeshKind::Wheel && w0 &&
                  w0->fromMeshes && close_to(w0->radius, 0.33, 1e-3) &&
                  close_to(w0->halfWidth, 0.125 + kCarsWheelPadM, 1e-3) && mm.complete,
              what);
        // The control: without the mirror (wheels 1 and 3 both locked, wheel 1 the mirror of nothing found) the
        // locked wheel 3 has no wheel of its size across from it ... a lone round part at a corner isn't taken.
        CarsKnowledge k2;
        cars_learn(pair2({{m, 5u}}), k2);  // (wheels 0 and 2 spin: 1 and 3 locked on one side)
        for (const auto& kv : k.bounds) {
            k2.bounds[kv.first] = kv.second;
            k2.meshes[kv.first].bounds = CarsBoundsState::Ok;
        }
        k2.bounds.erase(mesh_key(m.rim[1], 3000));
        k2.bounds.erase(mesh_key(m.tyre[1], 2000));
        k2.meshes[mesh_key(m.rim[1], 3000)].bounds = CarsBoundsState::Failed;
        k2.meshes[mesh_key(m.tyre[1], 2000)].bounds = CarsBoundsState::Failed;
        CarsModel& m2 = k2.models[info(k2, m.body, 30000)->model - 1];
        cars_model_refresh(k2, m2);
        // wheel 3 (x +0.8, rear) has wheel 2 (x -0.8, rear, spinning) across: taken; wheel 1 has no bounds: not taken
        check(m2.byShape == 1 && info(k2, m.rim[1], 3000)->kind != CarsMeshKind::Wheel,
              "by shape needs the node's bounds: a locked wheel without them stays a part");
    }
}

// 0.9.16: the race at speed. Cars at 45 m/s seen 30 frames a second: a 0.33 m wheel turns 4.55 rad a frame, read as
// 1.74 rad the other way (aliased); its bounds not read yet. Every wheel is taken by spin at this first learning with the
// speed-over-spin radius; the control (0.9.14's and 0.9.15's rule) takes none, each refused for its reason.
void fast_spin() {
    char what[900];
    const Model2 y = model_y(9000), z = model_z(9500);
    gSpinSign = 0, gStep = 1.5, gDt = 1.0 / 30;
    const CarsPairIn in = pair2({{y, 15u}, {z, 15u}});
    gSpinSign = -1, gStep = 0.3333, gDt = 1.0 / 90;
    CarsKnowledge k, before;
    before.spinAsBefore = true;
    const CarsLearnOut o = cars_learn(in, k), c = cars_learn(in, before);
    const CarsModel *my = model_of(k, y.body), *mz = model_of(k, z.body);
    const CarsMeshInfo *wy = info(k, y.rim[0], 3000), *wz = info(k, z.rim[0], 3000);
    bool noBounds = true;
    for (int i = 0; i < 4; ++i)
        noBounds = noBounds && info(k, y.rim[i], 3000) && info(k, y.rim[i], 3000)->bounds != CarsBoundsState::Ok;
    std::snprintf(
        what, sizeof(what),
        "ac_cars gate wheels-at-speed: wheels=%u unwrapped=%u direct=%u not_taken=%u by_spin=%u/%u radius=%.3f "
        "%.3f (0.33) bounds_read=%s mode_wheels=%s -> %s",
        o.wheels, o.wheelsUnwrapped, o.wheelsDirect, o.wheelsRejected, my ? my->bySpin : 0, mz ? mz->bySpin : 0,
        wy ? wy->radius : 0, wz ? wz->radius : 0, noBounds ? "none" : "SOME",
        k.mode() == CarsWheelMode::Parented ? "parented" : "not open",
        o.wheels == 8 && o.wheelsUnwrapped == 8 && o.wheelsRejected == 0 && my && mz && my->bySpin == 4 &&
                mz->bySpin == 4 && wy && wz && close_to(wy->radius, 0.33, 2e-3) && close_to(wz->radius, 0.33, 2e-3) &&
                noBounds && k.mode() == CarsWheelMode::Parented
            ? "PASS"
            : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
    std::snprintf(what, sizeof(what),
                  "ac_cars gate wheels-at-speed control: the spin read as before: wheels=%u not_taken=%u (spin past "
                  "%.1f rad %u, radius out of range %u) -> %s",
                  c.wheels, c.wheelsRejected, kCarsSpinMaxRad, c.rejFast, c.rejRadius,
                  c.wheels == 0 && c.wheelsRejected == 8 && c.rejFast + c.rejRadius == 8 ? "FAIL as it must" : "CHECK");
    std::printf("    %s\n", what);
    check(c.wheels == 0 && c.wheelsRejected == 8 && c.rejFast + c.rejRadius == 8, what);
    // the pure pick: aliased forward roll unwrapped; a sense against the roll read as 0.9.14 did; slow and unclear alike
    const CarsSpinPick a = cars_spin_pick(2 * 3.141592653589793 - 4.5454, -1, 1.5),
                       slow = cars_spin_pick(1.0101, 1, 0.3333), unclear = cars_spin_pick(1.0101, 0.1, 0.3333),
                       fast = cars_spin_pick(2.5, 0.1, 1.5);
    std::snprintf(
        what, sizeof(what),
        "cars_spin_pick: aliased %d %.3f rad r %.3f (turns %d); slow %d r %.3f unwrapped %d; unclear %d r %.3f "
        "unwrapped %d; fast and unclear %d (why %d)",
        a.ok, a.angle, a.radius, a.turns, slow.ok, slow.radius, slow.unwrapped, unclear.ok, unclear.radius,
        unclear.unwrapped, fast.ok, static_cast<int>(fast.why));
    check(a.ok && a.unwrapped && close_to(a.radius, 0.33, 1e-3) && slow.ok && slow.unwrapped &&
              close_to(slow.radius, 0.33, 1e-3) && unclear.ok && !unclear.unwrapped &&
              close_to(unclear.radius, 0.33, 1e-3) && !fast.ok && fast.why == CarsSpinWhy::Fast,
          what);
}

// 0.9.16: wheels found by shape alone (no learning saw them spin) are handed: the next learning sees where the known wheel
// meshes are drawn, the contiguity is measured and the wheel mode opens. The control: before it, none is handed.
void shape_wheels_handed() {
    char what[600];
    const Model2 m = model_y(9800);
    CarsKnowledge k;
    cars_learn(pair2({{m, 0u}}), k);  // (every wheel locked: none by spin)
    set_bounds(k, mesh_key(m.body, 30000), body_bounds(m, -2.4, 2.3, -0.31, 1.35));
    set_bounds(k, mesh_key(m.body + 1, 5000), body_bounds(m, -2.4, 2.3, -0.31, 1.35));
    for (int i = 0; i < 4; ++i) {
        set_bounds(k, mesh_key(m.rim[i], 3000), tyre_bounds(m, 0.46, 0.2));
        set_bounds(k, mesh_key(m.tyre[i], 2000), tyre_bounds(m, 0.66, 0.25));
    }
    for (CarsModel& cm : k.models) cars_model_refresh(k, cm);
    std::vector<CarsRec> recs;
    {
        CarsRec r;
        r.mesh = mesh_key(m.body, 30000);
        recs.push_back(r);
        for (int i = 0; i < 4; ++i) {
            r.wheel = true;
            r.mesh = mesh_key(m.rim[i], 3000);
            r.slot = static_cast<uint32_t>(1 + i);
            r.draw = static_cast<uint32_t>(3 + 2 * i);
            recs.push_back(r);
        }
    }
    CarsVolStats sb, sa;
    const size_t volsBefore = cars_volumes(recs, k, sb).size();
    const CarsModel* cm = model_of(k, m.body);
    const uint32_t shape = cm ? cm->byShape : 0;
    const CarsLearnOut o = cars_learn(pair2({{m, 0u}}), k);
    const size_t volsAfter = cars_volumes(recs, k, sa).size();
    std::snprintf(what, sizeof(what),
                  "ac_cars gate shape-wheels: by_shape=%u learning_cars_by_known_meshes=%u checked=%u mode=%s "
                  "wheel_volumes=%u parented=%u (before the learning: %u wheel volumes, mode %s) -> %s",
                  shape, o.shapeWheelCars, o.checkedCars, cars_wheel_mode_name(k.mode()), sa.wheels, sa.parented,
                  sb.wheels, sb.wheels ? "open" : "not measured",
                  shape == 4 && o.shapeWheelCars == 1 && o.checkedCars == 1 && sa.wheels == 4 && sa.parented == 4 &&
                          sb.wheels == 0 && volsAfter == 5 && volsBefore == 1
                      ? "PASS"
                      : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
}

void reader_budget() {
    std::vector<CarsBoundsCand> c;
    for (int i = 0; i < 12; ++i) {
        CarsBoundsCand x;
        x.mesh = 100 + i;
        x.vb = i < 6 ? 1 : 2 + i;  // (six meshes share one vertex buffer)
        x.vbBytes = i < 6 ? 1200000 : 600000;
        x.ibBytes = 30000;
        x.modelDrawn = i % 3 == 0 ? 50 : 10;
        x.indices = 1000 + 100 * i;
        c.push_back(x);
    }
    uint64_t bytes = 0;
    const std::vector<size_t> p = cars_bounds_pick(c, true, &bytes);
    bool order = true;
    for (size_t i = 1; i < p.size(); ++i)
        order = order && (c[p[i - 1]].modelDrawn > c[p[i]].modelDrawn ||
                          (c[p[i - 1]].modelDrawn == c[p[i]].modelDrawn && c[p[i - 1]].indices >= c[p[i]].indices));
    char what[300];
    std::snprintf(what, sizeof(what),
                  "the reader's budget: %zu meshes chosen, %llu bytes (cap %u, %llu), most drawn "
                  "models and largest meshes first: %s",
                  p.size(), static_cast<unsigned long long>(bytes), kCarsBoundsMeshes,
                  static_cast<unsigned long long>(kCarsBoundsBytes), order ? "yes" : "no");
    check(p.size() <= kCarsBoundsMeshes && !p.empty() && bytes <= kCarsBoundsBytes && order &&
              c[p.front()].modelDrawn == 50,
          what);
    check(cars_bounds_pick(c, false).empty(), "the reader: nothing on a learning or census frame (not allowed)");
    CarsBoundsCand huge;
    huge.vbBytes = kCarsBoundsBytes + 1;
    check(cars_bounds_pick({huge}, true).empty(), "a mesh larger than a frame's budget: never chosen");
    CarsBounds point;
    const double z[3] = {0.5, 0.5, 0.5};
    point.add(z);
    check(!cars_bounds_plausible(point) && !cars_bounds_plausible(CarsBounds()),
          "a mesh's bounds that are a point (or none): not plausible");
}

void ordinal() {
    CarsKnowledge k;
    const CarsLearnOut o = cars_learn(pair(false, false, false), k);
    char what[200];
    std::snprintf(what, sizeof(what), "ordinal agreement: %llu of %llu wheel draws on the k-th body of their model",
                  static_cast<unsigned long long>(o.ordAgree), static_cast<unsigned long long>(o.ordAll));
    check(o.ordAll == 16 && o.ordAgree == 16, what);
    const CarsLearnOut s = cars_learn(pair(true, false, false), k);  // (the A cars in another order: still in step)
    check(s.ordAll == 16 && s.ordAgree == 16 && k.ordAll == 32,
          "ordinal agreement with the cars drawn in another order");
}

void gate() {
    CarsKnowledge k;
    cars_learn(pair(false, false, false), k);
    CarsTally t;
    t.lastCars = 6;
    for (int f = 0; f < 10; ++f) {
        t.volumes.add(22);
        t.wheels.add(16);
        t.wheelVolumes.add(16);
        t.uncovered.add(1);
    }
    t.lateCalls = 10;
    t.paired = 200;
    t.unpaired = 20;
    FgenFitTally f;
    f.objectJudged = 400;
    f.objectFit = 340;
    f.objectWorldFit = 60;
    bool pass = false, control = false;
    const std::string l = cars_gate_objects(k, t, f, pass), c = cars_gate_objects_control(k, t, f, control);
    std::printf("    %s\n    %s\n", l.c_str(), c.c_str());
    check(pass && control &&
              l.find("ac gate fg-objects: models=3 cars_seen=6 volumes=22 paired=90.9 wheels=16 wheel_volumes=16 "
                     "object_fit=85.0 world_fit_there=15.0 object_judged=400 contiguous=yes "
                     "uncovered=1 complete=0/3 no_volume=0 -> PASS") == 0,
          ("fg-objects: PASS, its control FAIL as it must: " + l).c_str());
    FgenFitTally same = f;
    same.objectWorldFit = 330;
    bool c2 = true;
    check(cars_gate_objects_control(k, t, same, c2)
                      .find("-> CHECK (the world's vectors fit the moving cars about as "
                            "well") != std::string::npos &&
              !c2,
          "the control's own check: the world fitting as well is a CHECK");
    FgenFitTally poor = f;
    poor.objectFit = 100;
    bool p2 = true;
    check(cars_gate_objects(k, t, poor, p2).find("CHECK (object_fit below 60)") != std::string::npos && !p2,
          "fg-objects: a poor fit is a CHECK");
    CarsKnowledge none;
    cars_learn(CarsPairIn(), none);
    CarsTally nt;
    bool p3 = false, c3 = true;
    const std::string nl = cars_gate_objects(none, nt, FgenFitTally(), p3);
    const std::string nc = cars_gate_objects_control(none, nt, FgenFitTally(), c3);
    check(p3 && nl.find("-> PASS (no other car moved in this session: nothing to judge)") != std::string::npos &&
              nc.find("-> SKIP (no other car moved in this session)") != std::string::npos,
          ("a session without other cars says so and doesn't fail: " + nl).c_str());
    CarsKnowledge never;
    bool p4 = true;
    check(cars_gate_objects(never, nt, FgenFitTally(), p4).find("CHECK (no learning ran") != std::string::npos && !p4,
          "no learning at all: a CHECK");
}

void settings() {
    check(cars_live_settings(-1, true, false).on && cars_live_settings(-1, false, true).on &&
              !cars_live_settings(-1, false, false).on && !cars_live_settings(0, true, true).on &&
              cars_live_settings(1, false, false).on && !cars_live_settings(-1, true, false).given,
          "ac_cars: unset follows ac_framegen / ac_upscale, 0 off, 1 on");
}

// The object class of the fg-vectors check: a world texel whose helper vector isn't the world's.
void object_class() {
    FgenGeometry g;
    g.objects = true;
    FgenSample s;
    s.worldRead = true;
    s.vx = 3, s.vy = 0, s.wx = 1, s.wy = 0;
    FgenGeometry off = g;
    off.objects = false;
    FgenSample agree = s;
    agree.wx = 3.2f;
    check(fgen_object(g, s) && !fgen_object(off, s) && !fgen_object(g, agree),
          "an object texel: the helper's vector more than half a pixel from the world's (only with ac_cars)");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    settings();
    learning();
    contiguity();
    volumes();
    trigger();
    conventions();
    wheels_merge_and_shape();
    fast_spin();
    shape_wheels_handed();
    reader_budget();
    ordinal();
    gate();
    object_class();
    return test_result();
}
