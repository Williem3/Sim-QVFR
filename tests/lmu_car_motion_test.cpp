// Offline check of LMU's car part tracking (games/lmu/car_motion.h): the static world left out, a part's slot kept
// frame to frame, both eye passes one frame, the frame before's matrix there only when that frame drew it, keys not
// seen for a while freed, a full table refusing.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <vector>

#include "games/lmu/car_motion.h"
#include "test_util.h"

namespace {

struct M {
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    explicit M(float x = 0) { m[12] = x; }  // a translation along x (row vectors: the last row)
};

bool same(const float* a, const M& b) { return a && std::memcmp(a, b.m, sizeof(b.m)) == 0; }
// Both null, or both n floats bit for bit the same.
bool same12(const float* a, const float* b, size_t n) {
    return (!a && !b) || (a && b && std::memcmp(a, b, n * sizeof(float)) == 0);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    using lmu::CarDrawKey;
    using lmu::CarMotion;
    int vbA = 0, vbB = 0, ib = 0;
    const CarDrawKey body{&vbA, &ib, 0, 0, 0, 300, 0}, wheel{&vbB, &ib, 0, 0, 0, 60, 0};
    CarMotion cm;
    bool moved = true;

    cm.frame_begin(1);
    check(cm.draw(body, M().m, moved) == -1 && !moved, "the identity (the static world): no slot");
    const int s = cm.draw(body, M(10).m, moved);
    check(s >= 0 && !moved && same(cm.current(s), M(10)) && !cm.previous(s), "a part's first draw: a slot, no motion yet");
    check(cm.draw(body, M(10).m, moved) == s && !moved, "the other eye's draw in the same frame: the same slot, still none");
    const int w = cm.draw(wheel, M(11).m, moved);
    check(w >= 0 && w != s, "another key: a slot of its own");

    cm.frame_begin(2);
    check(cm.draw(body, M(12).m, moved) == s && moved && same(cm.previous(s), M(10)) && same(cm.current(s), M(12)),
          "the next frame: the same slot, the frame before's matrix with this one's");
    check(cm.draw(body, M(12).m, moved) == s && moved && same(cm.previous(s), M(10)),
          "its other eye: the frame before's kept (not this frame's first eye)");
    check(cm.draw(body, M(99).m, moved) == s && moved && same(cm.current(s), M(12)) && same(cm.previous(s), M(10)),
          "a later draw of it in the same frame writes no matrix (the frame's object: the first draw's kept)");

    cm.frame_begin(3);  // the wheel not drawn in frame 2: no motion for it in frame 3
    check(cm.draw(wheel, M(13).m, moved) == w && !moved && !cm.previous(w), "drawn again after a frame without it: no motion");

    lmu::CarMotionStats st = cm.stats();
    check(st.frames == 3 && st.identityDraws == 1 && st.partDraws == 7 && st.matched == 3 && st.newKeys == 3 && st.live == 2,
          "counted: 1 identity, 7 part draws, 3 with motion, 3 without (two first sights, one after a gap)");

    // Keys not drawn for longer than evictAfter (here 4 frames) go at the next sweep (every 64th frame).
    CarMotion tiny(2, 4);
    tiny.frame_begin(1);
    const int a = tiny.draw(body, M(1).m, moved);
    const int b = tiny.draw(wheel, M(2).m, moved);
    int vbC = 0;
    const CarDrawKey third{&vbC, &ib, 0, 0, 0, 30, 0};
    check(a >= 0 && b >= 0 && tiny.draw(third, M(3).m, moved) == -1 && tiny.stats().full == 1,
          "a full table: the next new key gets no slot (counted)");
    tiny.frame_begin(64);
    check(tiny.stats().evicted == 2 && tiny.stats().live == 0 && tiny.draw(third, M(3).m, moved) >= 0,
          "keys unseen for longer than the limit freed at the sweep; their slots taken again");
    check(lmu::car_matrix_identity(M().m) && !lmu::car_matrix_identity(M(0.5f).m), "the identity test");

    // Keys coming and going through a small table (collisions, deletions shifting runs back), against a plain model:
    // a held key keeps its slot, its motion is there exactly when the frame before drew it, the counts agree.
    {
        CarMotion churn(48, 3);
        struct Held {
            int slot;
            uint64_t frame;
            bool moved;
        };
        std::map<uint32_t, Held> model;  // by key id
        static int vb[16];
        uint32_t rng = 12345;
        const auto next = [&] { return rng = rng * 1664525u + 1013904223u; };
        int wrong = 0;
        uint64_t full = 0;
        for (uint64_t frame = 1; frame <= 4000; ++frame) {
            churn.frame_begin(frame);
            if (frame % 64 == 0)
                for (auto it = model.begin(); it != model.end();)
                    it = frame > it->second.frame + 3 ? model.erase(it) : std::next(it);
            const int n = 20 + static_cast<int>(next() % 20);
            for (int d = 0; d < n; ++d) {
                const uint32_t id = (next() >> 8) % 90;  // 90 keys, a table of 48: some come and go
                const CarDrawKey key{&vb[id % 16], &ib, 0, 0, id * 7, 30 + id, 0};
                M mat(static_cast<float>(frame * 100 + id));
                const int s = churn.draw(key, mat.m, moved);
                const auto it = model.find(id);
                if (it == model.end()) {
                    if (s < 0) {
                        ++full;
                        continue;
                    }
                    wrong += moved ? 1 : 0;
                    model[id] = {s, frame, false};
                    continue;
                }
                Held& h = it->second;
                if (h.frame != frame)  // its first draw this frame
                    h.moved = h.frame + 1 == frame;
                h.frame = frame;
                if (s != h.slot || moved != h.moved || !same(churn.current(s), mat))
                    ++wrong;
                if (moved) {
                    const M before(static_cast<float>((frame - 1) * 100 + id));
                    wrong += same(churn.previous(s), before) ? 0 : 1;
                } else {
                    wrong += churn.previous(s) ? 1 : 0;
                }
            }
        }
        const lmu::CarMotionStats cs = churn.stats();
        char what[200];
        std::snprintf(what, sizeof(what),
                      "4,000 frames of churn through 48 slots: %d disagreements with the model, %llu evicted, %zu held "
                      "(model %zu), %llu refused (model %llu)",
                      wrong, static_cast<unsigned long long>(cs.evicted), cs.live, model.size(),
                      static_cast<unsigned long long>(cs.full), static_cast<unsigned long long>(full));
        check(wrong == 0 && cs.live == model.size() && cs.full == full && cs.evicted > 100, what);
    }

    // The motion matrices: a part turned about y and moved between the frames, far from the world's origin (LMU's
    // tracks span kilometres); a point on it this frame times its matrix lands where that point was the frame before.
    {
        CarMotion mm;
        const auto world = [](double angle, double x, double y, double z, float (&m)[16]) {
            const float c = static_cast<float>(std::cos(angle)), s = static_cast<float>(std::sin(angle));
            const float v[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, static_cast<float>(x), static_cast<float>(y),
                                 static_cast<float>(z), 1};
            std::memcpy(m, v, sizeof(v));
        };
        float before[16], now[16];
        world(0.30, -1802.0, 12.0, -13795.0, before);
        world(0.31, -1801.2, 12.0, -13794.5, now);  // ~0.9 m and a hundredth of a radian in a frame
        const CarDrawKey part{&vbA, &ib, 0, 0, 0, 90, 0}, other{&vbB, &ib, 0, 0, 0, 30, 0};
        mm.frame_begin(1);
        mm.draw(part, before, moved);
        mm.draw(other, M(3).m, moved);
        mm.frame_begin(2);
        const int s = mm.draw(part, now, moved);
        std::vector<float> d;
        const size_t moving = mm.motion_matrices(d);
        const double o[3] = {0.7, 0.4, -2.1};  // a point of the part (its own space)
        double pn[3], pb[3], got[3];
        for (int c = 0; c < 3; ++c) {
            pn[c] = o[0] * now[c] + o[1] * now[4 + c] + o[2] * now[8 + c] + now[12 + c];
            pb[c] = o[0] * before[c] + o[1] * before[4 + c] + o[2] * before[8 + c] + before[12 + c];
        }
        const float* m = d.data() + static_cast<size_t>(s) * 12;
        double err = 0;
        for (int c = 0; c < 3; ++c) {  // in float, as the vectors' shader does
            const float g = static_cast<float>(pn[0]) * m[c] + static_cast<float>(pn[1]) * m[3 + c] +
                            static_cast<float>(pn[2]) * m[6 + c] + m[9 + c];
            got[c] = g;
            err = (std::max)(err, std::fabs(got[c] - pb[c]));
        }
        const int o2 = 1 - s;  // the other part's slot (0 or 1), not drawn in frame 2
        const float* id = d.data() + static_cast<size_t>(o2 >= 0 ? o2 : 0) * 12;
        const bool identity = id[0] == 1 && id[4] == 1 && id[8] == 1 && id[9] == 0 && id[10] == 0 && id[11] == 0;
        char what[200];
        std::snprintf(what, sizeof(what),
                      "a part's motion: its point this frame lands where it was the frame before (%.4f m off, in float); "
                      "%zu slot with a motion, the part not drawn this frame the identity",
                      err, moving);
        check(s >= 0 && moving == 1 && err < 0.01 && identity, what);

        // Spinning wheel (> 15 deg in one frame): spin is stripped to pure hub translation (t_prev - t).
        CarMotion wheel;
        float wBefore[16], wNow[16];
        world(0.0, 100.0, 0.35, 200.0, wBefore);
        world(1.5707963, 101.5, 0.35, 200.0, wNow);  // 90 deg spin + 1.5 m forward
        const CarDrawKey tireKey{&vbA, &ib, 0, 0, 0, 120, 0};
        wheel.frame_begin(1);
        wheel.draw(tireKey, wBefore, moved);
        wheel.frame_begin(2);
        const int ws = wheel.draw(tireKey, wNow, moved);
        std::vector<float> wd;
        wheel.motion_matrices(wd);
        const float* wm = wd.data() + static_cast<size_t>(ws) * 12;
        const bool pureTrans = std::fabs(wm[0] - 1.0f) < 1e-5f && std::fabs(wm[4] - 1.0f) < 1e-5f &&
                               std::fabs(wm[8] - 1.0f) < 1e-5f && std::fabs(wm[1]) < 1e-5f &&
                               std::fabs(wm[9] - (-1.5f)) < 1e-4f && std::fabs(wm[10]) < 1e-4f &&
                               std::fabs(wm[11]) < 1e-4f;
        check(ws >= 0 && pureTrans, "spinning wheel (>15 deg/frame) strips spin to pure hub translation");

        // The cheaper update for each eye pass: the same values, for the moving part only, once a frame.
        std::vector<float> table(mm.slot_count() * 12, -7.0f);
        size_t first = 0, last = 0;
        const size_t written = mm.update_motions(table, first, last);
        const bool same12 = std::memcmp(table.data() + static_cast<size_t>(s) * 12, m, 12 * sizeof(float)) == 0;
        const bool untouched = table[static_cast<size_t>(o2 >= 0 ? o2 : 0) * 12] == -7.0f;
        mm.draw(part, now, moved);  // the second eye's draw of it
        size_t first2 = 0, last2 = 0;
        const size_t again = mm.update_motions(table, first2, last2);
        mm.frame_begin(3);  // a third frame: the part moves again; the other part, first seen then, has none
        mm.draw(part, before, moved);
        mm.draw(other, M(4).m, moved);
        size_t first3 = 0, last3 = 0;
        const size_t third = mm.update_motions(table, first3, last3);
        check(written == 1 && first == static_cast<size_t>(s) && last == first && same12 && untouched && again == 0 &&
                  first2 > last2 && third == 1 && first3 == static_cast<size_t>(s),
              "the per-pass update: the moving part's motion as computed in full, written once a frame (the second "
              "eye's draw adds nothing), the other slots left as they were");
    }

    // The draw order replayed (pass_begin): draws matched by pass 0's order (the frame before's for pass 0, this
    // frame's for the others) agree with the table lookup throughout, against the same model as the churn: the order
    // kept, parts going and coming, neighbours swapping, the other eye missing a few and seeing a few of its own, a
    // focus pass drawing some, gaps of frames without draws (the stale order not followed) with keys swept and their
    // slots taken by others meanwhile.
    {
        CarMotion ord(64, 8);
        struct Held {
            int slot;
            uint64_t frame;
            bool moved;
        };
        std::map<uint32_t, Held> model;
        static int vbs[160];
        uint32_t rng = 777;
        const auto next = [&] { return rng = rng * 1664525u + 1013904223u; };
        std::vector<uint32_t> scene;
        for (uint32_t id = 0; id < 40; ++id)
            scene.push_back(id);
        int wrong = 0;
        uint64_t full = 0;
        const auto draw_one = [&](uint32_t id, uint64_t frame) {
            const CarDrawKey key{&vbs[id % 160], &ib, 0, 0, id * 7, 30 + id, 0};
            const M mat(static_cast<float>(frame * 1000 + id));
            bool mv = false;
            const int s = ord.draw(key, mat.m, mv);
            const auto it = model.find(id);
            if (it == model.end()) {
                if (s < 0) {
                    ++full;
                    return;
                }
                wrong += mv ? 1 : 0;
                model[id] = {s, frame, false};
                return;
            }
            Held& h = it->second;
            if (h.frame != frame)  // its first draw this frame
                h.moved = h.frame + 1 == frame;
            h.frame = frame;
            if (s != h.slot || mv != h.moved || !same(ord.current(s), mat))
                ++wrong;
            if (mv)
                wrong += same(ord.previous(s), M(static_cast<float>((frame - 1) * 1000 + id))) ? 0 : 1;
            else
                wrong += ord.previous(s) ? 1 : 0;
        };
        for (uint64_t frame = 1; frame <= 3000; ++frame) {
            ord.frame_begin(frame);
            if (frame % 64 == 0)
                for (auto it = model.begin(); it != model.end();)
                    it = frame > it->second.frame + 8 ? model.erase(it) : std::next(it);
            if (next() % 6 == 0 && scene.size() > 20)  // a part goes out of sight
                scene.erase(scene.begin() + next() % scene.size());
            if (next() % 6 == 0 && scene.size() < 48)  // one comes
                scene.insert(scene.begin() + next() % (scene.size() + 1), 40 + next() % 120);
            if (next() % 4 == 0) {  // two neighbours swap places
                const size_t i = next() % (scene.size() - 1);
                std::swap(scene[i], scene[i + 1]);
            }
            const bool gap = frame % 600 >= 500 && frame % 600 < 570;  // 70 frames without draws (a sweep among them)
            for (int pass = 0; pass < 3; ++pass) {
                ord.pass_begin(pass);
                if (gap)
                    continue;
                for (size_t i = 0; i < scene.size(); ++i) {
                    if (pass == 1 && next() % 16 == 0)
                        continue;  // a part the other eye doesn't see
                    if (pass == 2 && i % 3 != 0)
                        continue;  // the focus pass: some of them
                    draw_one(scene[i], frame);
                    if (pass == 1 && next() % 32 == 0)
                        draw_one(200 + next() % 8, frame);  // one only the other eye sees
                }
            }
        }
        const lmu::CarMotionStats os = ord.stats();
        const double inOrder = os.partDraws ? 100.0 * static_cast<double>(os.inOrder) / os.partDraws : 0.0;
        char what[300];
        std::snprintf(what, sizeof(what),
                      "the draw order replayed over 3,000 frames: %d disagreements with the model; %.1f%% of %llu part "
                      "draws matched by order, %llu looked up out of order, %llu without an order (after the gaps); "
                      "%llu evicted, %llu refused (model %llu)",
                      wrong, inOrder, static_cast<unsigned long long>(os.partDraws),
                      static_cast<unsigned long long>(os.outOfOrder), static_cast<unsigned long long>(os.noOrder),
                      static_cast<unsigned long long>(os.evicted), static_cast<unsigned long long>(os.full),
                      static_cast<unsigned long long>(full));
        check(wrong == 0 && os.full == full && inOrder > 90.0 && os.outOfOrder > 0 && os.noOrder > 0 && os.evicted > 0,
              what);
    }

    // car_draw's identity test worked out once a draw (mvr_pass_cars.h): identity draws counted by count_identity, the
    // parts drawn with the answer given. Against every draw through draw(key, m, moved): the same slots, motions,
    // frames before, motion tables and counts, over draws out of order, new keys (a level of detail's), and a second
    // pass that leaves draws out and adds its own.
    {
        CarMotion old(256), now(256);
        uint32_t rng = 12345;
        const auto next = [&rng]() {
            rng = rng * 1664525u + 1013904223u;
            return rng >> 8;
        };
        std::vector<int> vbs(64);
        int ibAll = 0;
        bool same = true;
        size_t parts = 0, identities = 0, moves = 0;
        std::vector<float> tableOld(256 * 12, 0.0f), tableNew(256 * 12, 0.0f);
        for (uint64_t frame = 1; frame <= 120; ++frame) {
            old.frame_begin(frame);
            now.frame_begin(frame);
            std::vector<int> order(48);
            for (int i = 0; i < 48; ++i)
                order[i] = i;
            for (int pass = 0; pass < 2; ++pass) {
                old.pass_begin(pass);
                now.pass_begin(pass);
                std::vector<int> drawn = order;
                if (next() % 4 == 0)  // a few draws out of order
                    std::swap(drawn[next() % 48], drawn[next() % 48]);
                for (size_t d = 0; d < drawn.size(); ++d) {
                    const int part = drawn[d];
                    if (pass == 1 && next() % 10 == 0)  // the second pass leaves it out
                        continue;
                    const bool identity = part % 5 == 0;
                    M m(identity ? 0.0f : 1.0f * part + 0.01f * static_cast<float>(frame));
                    if (identity)
                        m = M();
                    // A level of detail switch now and then: the part's key changes for a while.
                    const uint32_t lod = (frame / 30 + (part % 3 == 0 ? 1 : 0)) % 2;
                    const CarDrawKey key{&vbs[static_cast<size_t>(part)], &ibAll, 0, 0, 100u * lod, 50, 0};
                    bool movedOld = true, movedNew = true;
                    const int sOld = old.draw(key, m.m, movedOld);
                    int sNew = -1;
                    movedNew = false;
                    if (lmu::car_matrix_identity(m.m))
                        now.count_identity();
                    else
                        sNew = now.draw(key, m.m, false, movedNew);
                    same = same && sOld == sNew && movedOld == movedNew;
                    if (sOld >= 0)
                        same = same && same12(old.current(sOld), now.current(sNew), 16) &&
                               same12(old.previous(sOld), now.previous(sNew), 16);
                    identities += identity ? 1 : 0;
                    parts += identity ? 0 : 1;
                    moves += movedOld ? 1 : 0;
                    if (pass == 1 && d == 20 && next() % 3 == 0) {  // the second pass's own draw (not in pass 0's)
                        const CarDrawKey extra{&vbs[60], &ibAll, 0, 0, 7, 9, 0};
                        const M e(77.0f);
                        bool a = false, b = false;
                        same = same && old.draw(extra, e.m, a) == now.draw(extra, e.m, false, b) && a == b;
                    }
                }
                size_t f1 = 0, l1 = 0, f2 = 0, l2 = 0;
                same = same && old.update_motions(tableOld, f1, l1) == now.update_motions(tableNew, f2, l2) && f1 == f2 &&
                       l1 == l2 && tableOld == tableNew;
            }
            std::vector<float> mo, mn;
            same = same && old.motion_matrices(mo) == now.motion_matrices(mn) && mo == mn;
        }
        const lmu::CarMotionStats a = old.stats(), b = now.stats();
        same = same && a.frames == b.frames && a.draws == b.draws && a.identityDraws == b.identityDraws &&
               a.partDraws == b.partDraws && a.newKeys == b.newKeys && a.matched == b.matched && a.evicted == b.evicted &&
               a.full == b.full && a.inOrder == b.inOrder && a.outOfOrder == b.outOfOrder && a.noOrder == b.noOrder &&
               a.live == b.live;
        check(same && parts > 1000 && identities > 100 && moves > 1000 && a.outOfOrder > 0 && a.newKeys > 48,
              "identity worked out once a draw: the same slots, motions, tables and counts as draw(key, m, moved)");
    }

    return test_result();
}
