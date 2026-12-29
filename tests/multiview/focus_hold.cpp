// [experiment] ace_multiview_focus_hold_size: the focus views' size while their focus textures settle, and the size to
// come (focus_size_next).
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// The size drawn while focus textures settle ([experiment] ace_multiview_focus_hold_size): a density that fits slice 1,
// then one that doesn't (a settle of 300 ms): every frame until the textures are made draws the size before (never
// slice 1's capped one), focus_size_next says the textures' size meanwhile and none once it is drawn. Control: the
// key off, the capped size drawn meanwhile.
void focus_hold_gate(Run& r, const mv::Geometry& g) {
    (void)r;
    struct Seen {
        uint32_t beforeW = 0, beforeH = 0, finalW = 0, finalH = 0;
        int capped = 0, other = 0, frames = 0, pendingRight = 0, pendingFrames = 0;
        bool textures = false, finalNone = false;
    };
    auto step = [&](bool key) {
        Seen s;
        mv::set_focus_hold_size(key);
        mv::set_focus_textures(true);
        mv::focus_textures_settle_ms(300);
        bool capped = false, tex = false;
        for (int i = 0; i < 4; ++i) mv::frame_from(g, 1.0, 0);
        mv::focus_drawn_for_tests(s.beforeW, s.beforeH, capped, tex);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        uint32_t nw = 0, nh = 0, now = 0, noh = 0;
        while (std::chrono::steady_clock::now() < until) {
            mv::frame_from(g, 3.0, 0);
            uint32_t w = 0, h = 0;
            mv::focus_drawn_for_tests(w, h, capped, tex);
            const bool pending = mv::focus_size_next(nw, nh, now, noh);
            if (tex) {
                s.textures = true, s.finalW = w, s.finalH = h;
                s.finalNone = !pending;
                break;
            }
            ++s.frames;
            s.capped += capped ? 1 : 0;
            s.other += !capped && (w != s.beforeW || h != s.beforeH) ? 1 : 0;
            if (pending) ++s.pendingFrames;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (s.textures) {
            mv::frame_from(g, 3.0, 0);
            s.finalNone = !mv::focus_size_next(nw, nh, now, noh);
        }
        mv::focus_textures_settle_ms(0);
        mv::frame_from(g, 1.0, 0);
        mv::set_focus_textures(false);
        mv::frame_from(g, 1.0, 0);
        return s;
    };
    const uint64_t held0 = mv::focus_held_frames();
    const Seen on = step(true);
    const uint64_t held = mv::focus_held_frames() - held0;
    const Seen off = step(false);
    mv::set_focus_hold_size(true);
    const bool ok = on.textures && on.frames > 0 && on.capped == 0 && on.other == 0 && on.pendingFrames == on.frames &&
                    on.finalNone && held > 0;
    std::printf(
        "d3d12 multiview gate focus-hold: %ux%u in slice 1, then %ux%u in focus textures after %d frame(s): capped "
        "frames=%d, other sizes=%d, size to come said=%d of %d, none once drawn=%d, held=%llu -> %s\n",
        on.beforeW, on.beforeH, on.finalW, on.finalH, on.frames, on.capped, on.other, on.pendingFrames, on.frames,
        on.finalNone ? 1 : 0, static_cast<unsigned long long>(held), ok ? "PASS" : "CHECK");
    check(ok, "focus hold: the size before drawn through the settle, then the textures' size at once");
    std::printf("d3d12 multiview gate focus-hold control: the key off, capped frames=%d of %d -> %s\n", off.capped,
                off.frames, off.capped > 0 ? "FAIL as it must" : "CHECK");
    check(off.capped > 0, "focus hold: the control: the key off draws slice 1's capped size meanwhile");
}

}  // namespace mv12test
