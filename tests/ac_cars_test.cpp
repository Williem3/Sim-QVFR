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
//  - the fg-objects gate and its control, and a session without other cars.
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
              A.side() == 1 && A.span == 11 && A.learnings == 1,
          what);
    // The convention: the hubs' centre (0, 0.03 / 0.06, 0), the ground 0.30 below the origin, y up, z forward, x across.
    const CarsConvention& cv = k.conv;
    std::snprintf(
        what, sizeof(what),
        "the convention: known %d, hubs' centre %.3f %.3f %.3f, ground %.3f, up %d (%d) fwd %d lat %d from %u; "
        "the far model's generic box centre %.2f %.2f %.2f half %.2f %.2f %.2f (boxed %d)",
        cv.known ? 1 : 0, cv.c[0], cv.c[1], cv.c[2], cv.ground, cv.up, cv.upSign, cv.fwd, cv.lat, cv.n, F.centre[0],
        F.centre[1], F.centre[2], F.extents[0], F.extents[1], F.extents[2], F.boxed ? 1 : 0);
    check(cv.known && cv.n == 4 && close_to(cv.ground, -0.30, 1e-3) && cv.up == 1 && cv.upSign == 1 && cv.fwd == 2 &&
              cv.lat == 0 && !F.boxed && !F.wheels &&
              close_to(F.extents[2], kCarsGenericBase / 2 + kCarsOverhangM, 1e-3) &&
              close_to(F.centre[1] - F.extents[1], -0.26, 1e-3),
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
    check(!early && late && why.find("moving-candidate draws of meshes not known yet") != std::string::npos,
          "unknown moving-candidate draws for 30 frames: a learning, never within 2 s of the last");
    bool quiet = false;
    for (int f = 0; f < 100; ++f) quiet = quiet || cars_should_learn(t, 500 + f, t0 + 10.0 + f, 3, k, false, why);
    check(!quiet, "a few uncovered draws (under 8): no learning");
    check(!cars_should_learn(t, 700, t0 + 100.0, 50, k, true, why), "busy: none while a learning runs");
}

void gate() {
    CarsKnowledge k;
    cars_learn(pair(false, false, false), k);
    CarsTally t;
    t.lastCars = 6;
    for (int f = 0; f < 10; ++f) {
        t.volumes.add(22);
        t.wheels.add(16);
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
              l.find("ac gate fg-objects: models=3 cars_seen=6 volumes=22 paired=90.9 wheels=16 "
                     "object_fit=85.0 world_fit_there=15.0 object_judged=400 contiguous=yes "
                     "uncovered=1 -> PASS") == 0,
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
    gate();
    object_class();
    return test_result();
}
