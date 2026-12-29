// [experiment] ace_multiview_focus_hold_size: the focus views' size while their focus textures settle, and the size to
// come (focus_size_next).
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// The size drawn while focus textures settle ([experiment] ace_multiview_focus_hold_size): a density that fits slice 1,
// then one that doesn't (a settle of 300 ms): every frame until the textures are made draws the size before (never
// slice 1's capped one), focus_size_next says the textures' size meanwhile and none once it is drawn. An older mod
// (a session where focus_size_next is never read): the capped size meanwhile, as before. Video memory short: the size
// to come held (2), nothing to make ahead. Control: the key off, the capped size drawn meanwhile.
void focus_hold_gate(Run& r, const mv::Geometry& g) {
    (void)r;
    struct Seen {
        uint32_t beforeW = 0, beforeH = 0, finalW = 0, finalH = 0;
        int capped = 0, other = 0, frames = 0, pendingRight = 0, pendingFrames = 0, heldFrames = 0;
        bool textures = false, finalNone = false;
    };
    // (reads: the mod reads the size to come from its calls before the step on, as a mod of this core does)
    auto step = [&](bool key, bool reads) {
        Seen s;
        mv::focus_hold_session();  // (a new session: nothing read yet)
        mv::set_focus_hold_size(key);
        mv::set_focus_textures(true);
        mv::focus_textures_settle_ms(300);
        bool capped = false, tex = false;
        uint32_t nw = 0, nh = 0, now = 0, noh = 0;
        for (int i = 0; i < 4; ++i) {
            mv::frame_from(g, 1.0, 0);
            if (reads) mv::focus_size_next(nw, nh, now, noh);
        }
        mv::focus_drawn_for_tests(s.beforeW, s.beforeH, capped, tex);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < until) {
            mv::frame_from(g, 3.0, 0);
            uint32_t w = 0, h = 0;
            mv::focus_drawn_for_tests(w, h, capped, tex);
            const int answer = reads ? mv::focus_size_next(nw, nh, now, noh) : -1;
            const bool pending = answer == 1;
            if (tex) {
                s.textures = true, s.finalW = w, s.finalH = h;
                s.finalNone = !pending;
                break;
            }
            ++s.frames;
            s.capped += capped ? 1 : 0;
            s.other += !capped && (w != s.beforeW || h != s.beforeH) ? 1 : 0;
            if (pending) ++s.pendingFrames;
            if (answer == 2) ++s.heldFrames;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (s.textures) {
            mv::frame_from(g, 3.0, 0);
            s.finalNone = !reads || mv::focus_size_next(nw, nh, now, noh) == 0;
        }
        mv::focus_textures_settle_ms(0);
        mv::frame_from(g, 1.0, 0);
        mv::set_focus_textures(false);
        mv::frame_from(g, 1.0, 0);
        return s;
    };
    const uint64_t held0 = mv::focus_held_frames();
    const Seen on = step(true, true);
    const uint64_t held = mv::focus_held_frames() - held0;
    const Seen older = step(true, false);
    mv::focus_textures_memory_for_tests(1, false);  // (video memory short, forced)
    const Seen tight = step(true, true);
    mv::focus_textures_memory_for_tests(0, false);
    const Seen off = step(false, true);
    mv::focus_hold_session();
    mv::set_focus_hold_size(true);
    const bool ok = on.textures && on.frames > 0 && on.capped == 0 && on.other == 0 && on.pendingFrames == on.frames &&
                    on.finalNone && held > 0;
    std::printf(
        "d3d12 multiview gate focus-hold: %ux%u in slice 1, then %ux%u in focus textures after %d frame(s): capped "
        "frames=%d, other sizes=%d, size to come said=%d of %d, none once drawn=%d, held=%llu -> %s\n",
        on.beforeW, on.beforeH, on.finalW, on.finalH, on.frames, on.capped, on.other, on.pendingFrames, on.frames,
        on.finalNone ? 1 : 0, static_cast<unsigned long long>(held), ok ? "PASS" : "CHECK");
    check(ok, "focus hold: the size before drawn through the settle, then the textures' size at once");
    const bool olderOk = older.textures && older.frames > 0 && older.capped == older.frames;
    std::printf(
        "d3d12 multiview gate focus-hold older mod: focus_size_next never read, capped frames=%d of %d, textures "
        "made=%d -> %s\n",
        older.capped, older.frames, older.textures ? 1 : 0, olderOk ? "PASS" : "CHECK");
    check(olderOk, "focus hold: a mod that never reads the size to come gets slice 1's capped size, as before");
    const bool tightOk = tight.frames > 0 && tight.pendingFrames == 0 && tight.heldFrames == tight.frames;
    std::printf(
        "d3d12 multiview gate focus-hold memory short: size to come said=%d, held (2)=%d of %d frame(s) -> %s\n",
        tight.pendingFrames, tight.heldFrames, tight.frames, tightOk ? "PASS" : "CHECK");
    check(tightOk, "focus hold: video memory short: nothing to make ahead (answer 2) through the settle");
    std::printf("d3d12 multiview gate focus-hold control: the key off, capped frames=%d of %d -> %s\n", off.capped,
                off.frames, off.capped > 0 ? "FAIL as it must" : "CHECK");
    check(off.capped > 0, "focus hold: the control: the key off draws slice 1's capped size meanwhile");
}

}  // namespace mv12test
