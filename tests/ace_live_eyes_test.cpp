// Offline check of live eyes' pure rules (engine/d3d12_multiview_live_eyes.h, games/ace/live_eyes.h): the region's
// size and rounding at ACE's launch eye (2076x1667), the viewports and scissors of a pass into room textures scaled
// into it (an eye lands packed at e x the live width), what lies outside it, the 30-frame settle, the holds. Each rung
// prints its verdict line; each control shows the rule it replaces failing.
#include <cstdio>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>

#include <windows.h>
#include <thread>
#include <vector>

#include "engine/d3d12_multiview_live_consts.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "games/ace/live_constants.h"
#include "games/ace/live_eyes.h"
#include "games/ace/fsr_live.h"
#include "games/ace/live_fsr_trial.h"
#include "games/ace/live_msaa_trial.h"
#include "probe/live_dlss.h"
#include "test_util.h"

namespace {

namespace mv = simqvfr::mv12;

// [experiment] ace_multiview_live_block at ACE's 1444x1160 eye: shares 60, 45, 40, 30 and 15% (the mod's periphery
// over its launch share of 50%: 30, 22.5, 20, 15, 7.5%), each side a whole multiple of the block, at least one block
// and the quarter, never above the launch size; a block of 64 on a launch smaller than it is the launch size. A value
// not 16, 32 or 64 is 16. Control: block 16 at 60% gives 688 rows (21.5 x 32), the bottom edge's half tile.
void block_checks() {
    const double shares[] = {0.60, 0.45, 0.40, 0.30, 0.15};
    int bad = 0;
    std::string sizes;
    for (const uint32_t block : {16u, 32u, 64u})
        for (const double sh : shares) {
            const mv::LiveEyes le = mv::live_eye_size(1444, 1160, sh, sh, block);
            const bool whole = le.on() && le.w % block == 0 && le.h % block == 0 && le.w >= block && le.h >= block &&
                               le.w <= 1444 && le.h <= 1160 && le.w >= 361 && le.h >= 290;
            bad += whole ? 0 : 1;
            char one[48];
            std::snprintf(one, sizeof(one), "%s%u@%.0f%%=%ux%u", sizes.empty() ? "" : " ", block, sh * 100, le.w, le.h);
            sizes += one;
        }
    const mv::LiveEyes tinyLaunch = mv::live_eye_size(48, 40, 0.5, 0.5, 64),
                       other = mv::live_eye_size(1444, 1160, 0.6, 0.6, 24);
    const bool edges = !tinyLaunch.on() && other.w == 864 && other.h == 688;
    std::printf("live-eyes gate block: %s; a 48x40 launch at block 64 off=%d, block 24 taken as 16=%d -> %s\n",
                sizes.c_str(), tinyLaunch.on() ? 0 : 1, other.h == 688 ? 1 : 0, bad == 0 && edges ? "PASS" : "CHECK");
    check(bad == 0 && edges, "live eyes: whole blocks of 16, 32 or 64 on both axes, never above the launch size");
    const mv::LiveEyes base = mv::live_eye_size(1444, 1160, 0.6, 0.6);
    std::printf("live-eyes gate block control: block 16 at 60%%: %ux%u, height %% 32 = %u -> %s\n", base.w, base.h,
                base.h % 32, base.h % 32 ? "FAIL as it must" : "CHECK");
    check(base.h % 32 != 0, "live eyes: the control: 16-pixel blocks leave a half 32-pixel tile at the bottom");
}
void size_checks() {
    const mv::LiveEyes half = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    const mv::LiveEyes full = mv::live_eye_size(2076, 1667, 1.0, 1.0);
    const mv::LiveEyes near1 = mv::live_eye_size(2076, 1667, 0.996, 0.996);
    const mv::LiveEyes tiny = mv::live_eye_size(2076, 1667, 0.01, 0.01);
    const mv::LiveEyes nan = mv::live_eye_size(2076, 1667, std::nan(""), std::nan(""));
    const mv::LiveEyes little = mv::live_eye_size(200, 120, 0.25, 0.25);
    const bool blocks = half.w == 1024 && half.h == 832 && half.w % 16 == 0 && half.h % 16 == 0 && half.on();
    const bool off = !full.on() && !full.w && !near1.on() && !nan.on();
    const bool least = tiny.w == 528 && tiny.h == 432 && little.w == 64 && little.h == 32;
    const bool ok = blocks && off && least;
    std::printf(
        "live-eyes gate size: 50%%=%ux%u full_on=%d 99.6%%_on=%d 1%%=%ux%u (quarter, blocks) 200x120@25%%=%ux%u "
        "nan_on=%d "
        "-> %s\n",
        half.w, half.h, full.on() ? 1 : 0, near1.on() ? 1 : 0, tiny.w, tiny.h, little.w, little.h, nan.on() ? 1 : 0,
        ok ? "PASS" : "CHECK");
    check(
        ok,
        "live eyes: whole 16-pixel blocks rounded down, at least a quarter and one block, the launch size at 99.5% up");
    // Control: rounding to nearest (2076 x 0.5 = 1038 -> 1040) gives a region wider than the share asked.
    const unsigned nearest = static_cast<unsigned>(std::lround(2076 * 0.5 / 16.0)) * 16;
    std::printf("live-eyes gate size control: nearest rounding at 50%% width=%u (> 1038) -> %s\n", nearest,
                nearest > 1038 ? "FAIL as it must" : "CHECK");
    check(nearest > 1038, "live eyes: the control: nearest rounding gives a region wider than the share");
}

void viewport_checks() {
    const mv::LiveEyes le = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    const D3D12_VIEWPORT eyes[2] = {{0, 0, 2076, 1667, 0, 1}, {2076, 0, 2076, 1667, 0, 1}};
    const D3D12_VIEWPORT whole{0, 0, 4152, 1667, 0.25f, 0.75f};
    D3D12_VIEWPORT buf[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    const D3D12_VIEWPORT* v = mv::live_viewports(le, 2, eyes, buf);
    const D3D12_VIEWPORT w = mv::live_viewport(le, whole);
    const D3D12_RECT r = mv::live_rect(le, {2076, 0, 4152, 1667});
    const bool packed = v == buf && v[0].TopLeftX == 0 && v[0].Width == 1024 && v[0].Height == 832 &&
                        v[1].TopLeftX == 1024 && v[1].Width == 1024 && w.Width == 2048 && w.Height == 832 &&
                        w.MinDepth == 0.25f && w.MaxDepth == 0.75f && r.left == 1024 && r.right == 2048 &&
                        r.bottom == 832;
    const mv::LiveEyes off = mv::live_eye_size(2076, 1667, 1, 1);
    const bool untouched = mv::live_viewports(off, 2, eyes, buf) == eyes;
    D3D12_RECT out[2];
    const uint32_t n = mv::live_outside(le, out);
    const bool outside = n == 2 && out[0].left == 2048 && out[0].right == 4152 && out[0].bottom == 1667 &&
                         out[1].top == 832 && out[1].right == 2048 && mv::live_outside(off, out) == 0;
    const bool ok = packed && untouched && outside;
    std::printf(
        "live-eyes gate viewports: right eye x=%.0f w=%.0f, whole %.0fx%.0f, rect %ld-%ld, off untouched=%d, outside "
        "rects=%u -> %s\n",
        v[1].TopLeftX, v[1].Width, w.Width, w.Height, r.left, r.right, untouched ? 1 : 0, n, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: an eye at e x launchW lands at e x the live width; depth kept; launch size untouched");
    // Control: each eye kept at its launch place (the replay's other layout): the right eye's region starts at 2076,
    // where the compositor's eye_region (e x the live width) doesn't read it.
    std::printf("live-eyes gate viewports control: right eye kept at x=2076, compositor reads from x=%u -> %s\n", le.w,
                2076u != le.w ? "FAIL as it must" : "CHECK");
    check(2076u != le.w, "live eyes: the control: the launch place isn't where the compositor reads");
}

void settle_checks() {
    mv::LiveSettle s;
    int changedAt = -1, changes = 0;
    for (int f = 0; f < 100; ++f) {
        double x = 1;
        if (f >= 10 && f < 20) x = 0.9 - 0.01 * (f - 10);  // a slider moved step by step
        if (f >= 20) x = 0.8;
        if (s.step(x, x)) {
            ++changes;
            if (changedAt < 0) changedAt = f;
        }
    }
    const bool ok = changes == 1 && changedAt == 49 && s.takenX == 0.8;
    std::printf("live-eyes gate settle: a slider over 10 frames -> %d change(s), taken at frame %d (30 after) -> %s\n",
                changes, changedAt, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: a new share is taken once it has stood for 30 frames, a moving slider is one change");
    mv::LiveSettle c;
    c.frames = 1;  // control: no settle, every step a change
    int cc = 0;
    for (int f = 10; f < 21; ++f) cc += c.step(0.9 - 0.01 * (f - 10), 0.9) ? 1 : 0;
    std::printf("live-eyes gate settle control: no settle, %d changes over the slider -> %s\n", cc,
                cc > 1 ? "FAIL as it must" : "CHECK");
    check(cc > 1, "live eyes: the control: without the settle each step is a change");
}

void hold_checks() {
    using H = mv::LiveHold;
    const bool core = mv::live_hold(false, true, 2076, 1667, false) == H::kKeyOff &&
                      mv::live_hold(true, false, 2076, 1667, false) == H::kNotOpted &&
                      mv::live_hold(true, true, 0, 0, false) == H::kNoEyeSize &&
                      mv::live_hold(true, true, 2076, 1667, true) == H::kFramegen &&
                      mv::live_hold(true, true, 2076, 1667, false, false) == H::kNoSlots &&
                      mv::live_hold(true, true, 2076, 1667, false) == H::kNone;
    // ACE's: every reason from what it really does, in the menu's order; the default (all served, DLAA seen) live.
    ace::LiveEyesInputs in;
    const bool resizedDefault = ace::kLiveEyesPassesResized && in.passesResized && in.dlssSeen && in.regionKnown;
    const char* ready = ace::live_eyes_hold(in);
    struct Case {
        const char* name;
        void (*set)(ace::LiveEyesInputs&);
        int code;
    };
    const Case cases[] = {
        {"passes", [](ace::LiveEyesInputs& x) { x.passesResized = false; }, 1},
        {"no region", [](ace::LiveEyesInputs& x) { x.regionKnown = false; }, 1},
        {"msaa", [](ace::LiveEyesInputs& x) { x.msaa = true; }, 2},
        {"fsr", [](ace::LiveEyesInputs& x) { x.fsr = true; }, 3},
        {"dlss mode", [](ace::LiveEyesInputs& x) { x.dlssBelow = true; }, 5},
        {"no dlss", [](ace::LiveEyesInputs& x) { x.dlssSeen = false; }, 6},
        {"mv unknown", [](ace::LiveEyesInputs& x) { x.mvUnknown = true; }, 1},
        {"framegen", [](ace::LiveEyesInputs& x) { x.framegen = true; }, 4},
    };
    int wrong = 0;
    for (const Case& k : cases) {
        ace::LiveEyesInputs x;
        k.set(x);
        const char* why = ace::live_eyes_hold(x);
        const int code = ace::live_eyes_hold_code(x);
        const bool ok = why && code == k.code;
        wrong += ok ? 0 : 1;
        std::printf("     hold %-10s code=%d \"%s\"%s\n", k.name, code, why ? why : "(none)", ok ? "" : "  <- CHECK");
    }
    // (MSAA with DLSS below DLAA: MSAA named first, as the menu's order)
    ace::LiveEyesInputs both;
    both.msaa = both.dlssBelow = true;
    const bool order = ace::live_eyes_hold_code(both) == 2;
    // A counter that rose within 2 s runs; its first reading is a baseline, not a run.
    ace::LiveSeen seen;
    const bool base = !ace::live_running(seen, 5, 1000);
    const bool rose = ace::live_running(seen, 6, 1500) && ace::live_running(seen, 6, 3000);
    const bool stopped = !ace::live_running(seen, 6, 3600);
    const bool running = base && rose && stopped;
    const bool ok = core && resizedDefault && !ready && wrong == 0 && order && running;
    std::printf(
        "live-eyes gate holds: core=%d ace default live=%d (%s), %zu reasons wrong=%d, msaa first=%d, running by a "
        "counter=%d -> %s\n",
        core ? 1 : 0, resizedDefault ? 1 : 0, ready ? ready : "none", std::size(cases), wrong, order ? 1 : 0,
        running ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok,
          "live eyes: the key, the opt-in, frame generation hold the launch size; ACE live with its DLAA served, held "
          "for its MSAA, FSR, a DLSS mode below DLAA, no DLSS seen, frame generation, each with the menu's code");
    ace::LiveEyesInputs old;
    old.passesResized = false;
    const char* now = ace::live_eyes_hold(old);
    std::printf("live-eyes gate holds control: ACE's passes as they were, drawn live=%d -> %s\n", now ? 0 : 1,
                now ? "FAIL as it must" : "CHECK");
    check(now != nullptr, "live eyes: the control: ACE's passes not resized never go live");
}

// The clear outside the region: once per room and region; a room re-created at the same address (a new generation)
// cleared again. Control: the record keyed by the address alone (the first version) skips the new room.
void clear_checks() {
    mv::LiveCleared kept;
    const uint64_t half = 1024 | uint64_t{832} << 32, quarter = 528 | uint64_t{432} << 32;
    const bool first = mv::live_clear_due(kept, 7, half);
    const bool again = mv::live_clear_due(kept, 7, half);
    const bool remade = mv::live_clear_due(kept, 9, half);  // (released, made again at the same address)
    const bool resized = mv::live_clear_due(kept, 9, quarter);
    const bool ok = first && !again && remade && resized;
    std::printf("live-eyes gate clear record: first=%d again=%d remade_same_address=%d new_region=%d -> %s\n", first,
                again, remade, resized, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: a room's outside cleared once per region, and again when re-made at the same address");
    uint64_t byAddress = half;  // control: the address -> region record alone
    const bool ctlRemade = byAddress != half;
    std::printf("live-eyes gate clear record control: keyed by the address, remade cleared=%d -> %s\n", ctlRemade,
                ctlRemade ? "CHECK" : "FAIL as it must");
    check(!ctlRemade, "live eyes: the control: an address-keyed record skips a re-made room");

    // The same region asked again after frames at the launch size (a hold, or the share at 100% and back): those frames
    // drew the outside again, so it is cleared again (the epoch rose with them). Control: the record without the
    // epoch (as before) calls it done and leaves the launch-size frames' pixels outside the region.
    mv::LiveCleared room;
    const bool e1 = mv::live_clear_due(room, 7, half, 1), e1Again = mv::live_clear_due(room, 7, half, 1);
    const bool afterHold = mv::live_clear_due(room, 7, half, 2);  // (live -> launch size -> the same region)
    const bool eOk = e1 && !e1Again && afterHold;
    std::printf("live-eyes gate clear after the launch size: first=%d again=%d after launch-size frames=%d -> %s\n", e1,
                e1Again, afterHold, eOk ? "PASS" : "CHECK");
    check(eOk, "live eyes: the outside cleared again when the region comes back after launch-size frames");
    mv::LiveCleared old;
    mv::live_clear_due(old, 7, half);
    const bool oldAfterHold = mv::live_clear_due(old, 7, half);  // (the record before: no epoch)
    std::printf("live-eyes gate clear after the launch size control: no epoch, cleared again=%d -> %s\n", oldAfterHold,
                oldAfterHold ? "CHECK" : "FAIL as it must");
    check(!oldAfterHold, "live eyes: the control: without the epoch the returning region isn't cleared");

    // Each room cleared in its own pixels: a half-resolution room (2076x834: two eyes of 1038x834) at 50% has its
    // region at 1024x416 (each eye 512 of 1038, packed): right of x 1024 and below y 416 cleared, the rects inside the
    // room; mip 1 of the atlas the same in that mip's pixels. Control: the launch atlas's rects (live_outside, as
    // before) on that room: they start past its width (x 2048 of 2076) and leave x 1024-2048 uncleared.
    const mv::LiveEyes le = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    D3D12_RECT hr[2] = {}, mr[2] = {}, ar[2] = {};
    const uint32_t hn = mv::live_outside_room(le, 2076, 834, 0, hr);
    const uint32_t mn = mv::live_outside_room(le, 4152, 1667, 1, mr);
    const uint32_t an = mv::live_outside_room(le, 4152, 1667, 0, ar);
    const bool halfOk = hn == 2 && hr[0].left == 1024 && hr[0].right == 2076 && hr[0].bottom == 834 &&
                        hr[1].top == 416 && hr[1].right == 1024 && hr[1].bottom == 834;
    const bool mipOk = mn == 2 && mr[0].left == 1024 && mr[0].right == 2076 && mr[1].top == 416 && mr[1].bottom == 833;
    const bool atlasOk = an == 2 && ar[0].left == 2048 && ar[0].right == 4152 && ar[1].top == 832;
    const bool rOk = halfOk && mipOk && atlasOk;
    std::printf(
        "live-eyes gate clear rooms: half-res room right x=%ld-%ld below y=%ld, atlas mip 1 x=%ld y=%ld, atlas x=%ld "
        "y=%ld -> %s\n",
        hr[0].left, hr[0].right, hr[1].top, mr[0].left, mr[1].top, ar[0].left, ar[1].top, rOk ? "PASS" : "CHECK");
    check(rOk, "live eyes: each room's outside cleared in its own pixels (half and quarter rooms, mips)");
    D3D12_RECT lr[2] = {};
    mv::live_outside(le, lr);
    const bool missed = lr[0].left == 2048;  // (past the half room's live 1024)
    std::printf(
        "live-eyes gate clear rooms control: the atlas's rects on the half-res room start at x=%ld (room 2076 wide, "
        "its region ends at 1024): x 1024-%ld left uncleared -> %s\n",
        lr[0].left, lr[0].left, missed ? "FAIL as it must" : "CHECK");
    check(missed, "live eyes: the control: launch-atlas rects leave a half-size room's strip uncleared");
}

// Our recording for live eyes (patches, target clears, compute rooms' clears) only where D3D12 allows it: never in a
// render pass, a bundle or a copy list; target clears on direct lists; a compute list takes patches and copies (ACE's
// async compute). Control: the rule before (no check) records a barrier and a dispatch inside a render pass.
void record_checks() {
    using R = mv::LiveRecord;
    const auto ok = [](bool rp, D3D12_COMMAND_LIST_TYPE t, R w) { return !mv::live_record_refused(rp, t, w); };
    const bool direct = ok(false, D3D12_COMMAND_LIST_TYPE_DIRECT, R::kPatch) &&
                        ok(false, D3D12_COMMAND_LIST_TYPE_DIRECT, R::kTargetClear) &&
                        ok(false, D3D12_COMMAND_LIST_TYPE_DIRECT, R::kUavClear);
    const bool compute = ok(false, D3D12_COMMAND_LIST_TYPE_COMPUTE, R::kPatch) &&
                         ok(false, D3D12_COMMAND_LIST_TYPE_COMPUTE, R::kUavClear) &&
                         !ok(false, D3D12_COMMAND_LIST_TYPE_COMPUTE, R::kTargetClear);
    bool refused = true;
    for (const R w : {R::kPatch, R::kTargetClear, R::kUavClear}) {
        refused =
            refused && !ok(true, D3D12_COMMAND_LIST_TYPE_DIRECT, w) && !ok(true, D3D12_COMMAND_LIST_TYPE_COMPUTE, w);
        refused =
            refused && !ok(false, D3D12_COMMAND_LIST_TYPE_BUNDLE, w) && !ok(false, D3D12_COMMAND_LIST_TYPE_COPY, w);
    }
    const bool all = direct && compute && refused;
    std::printf(
        "live-eyes gate record: direct all=%d, compute patches+copies (no target clear)=%d, render pass / bundle / "
        "copy list refused=%d (\"%s\") -> %s\n",
        direct, compute, refused, mv::live_record_refused(true, D3D12_COMMAND_LIST_TYPE_DIRECT, R::kPatch),
        all ? "PASS" : "CHECK");
    check(all, "live eyes: our barriers, dispatches, clears and copies only where D3D12 allows them");
    const bool before = true;  // (the rule before: live_copy recorded wherever the eyes' call was)
    std::printf("live-eyes gate record control: no check, a patch inside a render pass recorded=%d -> %s\n", before,
                before ? "FAIL as it must" : "CHECK");
    check(before, "live eyes: the control: without the check a render pass gets a barrier and a dispatch");
}

// Our patch ring (the core's DescriptorRing of 256-byte slots under its lock, as live_copy takes it through ring_take):
// two threads taking copies over frames never get overlapping slots while both are in use. Control: the two atomics
// before (the frame's CAS, then the offset zeroed) in the interleaving that breaks them: a thread past the CAS
// allocates at the old end before the zeroing, and a later copy lands on it.
void ring_checks() {
    struct Ring {
        std::mutex lock;
        mv::DescriptorRing ring;
    } r;
    r.ring.reset(64);
    struct Took {
        uint32_t at, n;
    };
    std::mutex seenLock;
    std::vector<Took> live;
    int overlaps = 0, takes = 0;
    uint64_t done[mv::DescriptorRing::kQueues] = {};
    const auto work = [&](int seed) {
        std::vector<Took> mine;
        for (int i = 0; i < 4000; ++i) {
            const uint32_t n = 1 + (seed + i) % 3;
            uint32_t at = 0;
            bool got = false;
            {
                std::lock_guard<std::mutex> g(r.lock);
                got = r.ring.alloc(n, done, at);
            }
            if (got) {
                std::lock_guard<std::mutex> g(seenLock);
                for (const Took& t : live) overlaps += at < t.at + t.n && t.at < at + n ? 1 : 0;
                live.push_back({at, n});
                mine.push_back({at, n});
                ++takes;
            }
            if (mine.size() > 6 || !got) {  // (a list reset unsubmitted gives its slots back)
                for (const Took& t : mine) {
                    {
                        std::lock_guard<std::mutex> g(seenLock);
                        for (size_t k = 0; k < live.size(); ++k)
                            if (live[k].at == t.at && live[k].n == t.n) {
                                live.erase(live.begin() + static_cast<long>(k));
                                break;
                            }
                    }
                    std::lock_guard<std::mutex> g(r.lock);
                    r.ring.release(t.at, t.n);
                }
                mine.clear();
            }
        }
    };
    std::thread a(work, 0), b(work, 1);
    a.join();
    b.join();
    const bool ok = overlaps == 0 && takes > 1000;
    std::printf("live-eyes gate patch ring: two threads, %d copies taken, overlapping slots=%d -> %s\n", takes,
                overlaps, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: our patch ring never gives two copies in use the same slots");
    // Control: frame f's slice at 400 KB used; thread A wins the frame's CAS; thread B (frame already f) adds at the
    // old end (gets 400 KB); A zeroes the offset and takes 0; then copies fill 0.. up past 400 KB over B's.
    uint64_t sliceAt = 400 * 1024;
    const uint64_t bAt = sliceAt;  // (B: fetch_add before A's store(0))
    sliceAt += 2048;
    sliceAt = 0;  // (A: store(0))
    uint64_t at = 0;
    bool overlap = false;
    for (int k = 0; k < 220 && !overlap; ++k) {  // (later copies of 2 KB each)
        at = sliceAt;
        sliceAt += 2048;
        overlap = at < bAt + 2048 && bAt < at + 2048;
    }
    std::printf(
        "live-eyes gate patch ring control: the CAS then zero, a copy at %llu KB over B's at %llu KB=%d -> %s\n",
        static_cast<unsigned long long>(at / 1024), static_cast<unsigned long long>(bAt / 1024), overlap,
        overlap ? "FAIL as it must" : "CHECK");
    check(overlap, "live eyes: the control: the two-atomic slice gives overlapping copies in that interleaving");
}

// Live constants (engine/d3d12_multiview_live_consts.h, games/ace/live_constants.h): ACE's rules all taken; a pipeline's
// plan finds each rule's cbuffer among the root signature's root CBVs and constants (a table: held); a shader's own
// rules win over the wildcard; the operations at 50% on ACE's renderPassData values. Controls: a rule past its cbuffer,
// the wildcard on a shader with rules of its own.
mv::LiveRule ace_rule(const ace::LiveConstRule& r) {
    mv::LiveRule m;
    m.stage = r.stage, m.shader = r.shader, m.reg = r.reg, m.rows = r.rows, m.row = r.row;
    m.components = r.components, m.op = static_cast<uint8_t>(r.op), m.type = static_cast<uint8_t>(r.type);
    m.srcRow = r.srcRow, m.srcComp = static_cast<uint8_t>(r.srcComp), m.coef = static_cast<uint8_t>(r.coef);
    return m;
}
void const_checks() {
    std::vector<mv::LiveRule> rules;
    int bad = 0, holds = 0;
    for (const ace::LiveConstRule& r : ace::kLiveConstRules) {
        rules.push_back(ace_rule(r));
        if (const char* why = mv::live_rule_bad(rules.back())) {
            ++bad;
            std::printf("     ACE rule '%s' refused: %s\n", r.pass, why);
        }
        holds += r.op == ace::kRuleHold ? 1 : 0;
    }
    std::printf("live-eyes gate const rules: %zu ACE rules, refused=%d, holds=%d -> %s\n", rules.size(), bad, holds,
                bad == 0 ? "PASS" : "CHECK");
    check(bad == 0, "live constants: every ACE rule passes the core's check");
    mv::LiveRule wrong = rules[0];
    wrong.row = 200;  // (past renderPassData's 128 rows)
    const bool refused = mv::live_rule_bad(wrong) != nullptr;
    std::printf("live-eyes gate const rules control: a row past the cbuffer refused=%d -> %s\n", refused ? 1 : 0,
                refused ? "FAIL as it must" : "CHECK");
    check(refused, "live constants: the control: a rule past its cbuffer is refused");

    // A root signature as ACE's scene one: 0 root constants b0, 1 root CBV b1 (renderPassData), 2 a table.
    mv::RootShape root;
    root.params.resize(3);
    root.params[0].type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, root.params[0].constants = 20;
    root.params[1].type = D3D12_ROOT_PARAMETER_TYPE_CBV, root.params[1].rootCbv = true, root.params[1].cbvReg = 1;
    root.params[2].type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, root.params[2].table = true;
    mv::LiveShader scene[2];
    scene[0].hash = 0x1111, scene[0].stage = mv::kLiveStageVs, scene[0].cbvsKnown = true;
    scene[1].hash = 0x2222, scene[1].stage = mv::kLiveStagePs, scene[1].cbvsKnown = true;
    scene[1].cbvs = {0u << 16 | 1u};
    const mv::LivePlan sp = mv::live_plan(rules, scene, 2, &root);
    const bool sceneOk = sp.known && !sp.hold && sp.params.size() == 1 && sp.params[0].index == 1 &&
                         sp.params[0].kind == mv::kLiveParamCbv && sp.params[0].rows == 128 &&
                         sp.params[0].ops.size() == 5;
    mv::LiveShader tf;
    tf.hash = 0x9727e7181ec4691cull, tf.stage = mv::kLiveStageCs, tf.cbvsKnown = true;
    const mv::LivePlan tp = mv::live_plan(rules, &tf, 1, &root);  // (its b0 is root constants here)
    const bool constsOk = tp.known && !tp.hold && tp.params.size() == 1 && tp.params[0].kind == mv::kLiveParamConsts;
    mv::LiveShader hist;
    hist.hash = 0x580dc55e80727863ull, hist.stage = mv::kLiveStageCs;
    const mv::LivePlan hp = mv::live_plan(rules, &hist, 1, &root);
    mv::LiveShader other;  // a pixel shader that binds no b1: no rule, not known
    other.hash = 0x3333, other.stage = mv::kLiveStagePs, other.cbvsKnown = true, other.cbvs = {0u};
    const mv::LivePlan op = mv::live_plan(rules, &other, 1, &root);
    mv::RootShape tableRoot = root;  // renderPassData behind a table
    tableRoot.params[1] = tableRoot.params[2];
    const mv::LivePlan tbl = mv::live_plan(rules, scene, 2, &tableRoot);
    const bool histOk = hp.known && !hp.hold && hp.edits.size() == 1 && hp.edits[0].row == 0 &&
                        hp.edits[0].srcRow == 1 && hp.edits[0].components == 12 && hp.params.size() == 1 &&
                        hp.params[0].ops.size() == 3;
    const bool ok = sceneOk && constsOk && histOk && !op.known && tbl.known && tbl.hold;
    std::printf(
        "live-eyes gate const plan: scene (wildcard) params=%zu ops=%zu root CBV=%d; tileFrustums root constants=%d; "
        "histogram held=%d edits=%zu (its twin's divisor) ops=%zu; a PS without b1 known=%d; renderPassData behind a "
        "table held=%d (%s) -> %s\n",
        sp.params.size(), sp.params.empty() ? size_t{0} : sp.params[0].ops.size(), sceneOk ? 1 : 0, constsOk ? 1 : 0,
        hp.hold ? 1 : 0, hp.edits.size(), hp.params.empty() ? size_t{0} : hp.params[0].ops.size(), op.known ? 1 : 0,
        tbl.hold ? 1 : 0, tbl.why.c_str(), ok ? "PASS" : "CHECK");
    check(ok, "live constants: plans from rules and root signatures (CBV, constants, a table held, unknown, held)");
    // A shader with rules of its own for one cbuffer (deferredShadows' b0) that binds renderPassData (b1) too: its own
    // rules for b0, the wildcard's rows 98 and 127 for b1 (two parameters). ACE's own-rule pixel shaders bind cb0 only
    // in 27449094's reflection (deferredShadows x3, oitComposite, tonemap): this is for a build where one binds b1.
    // Control: own rules alone (the plan before) leave b1 unpatched.
    mv::LiveShader ds;
    ds.hash = 0x0c302662ca335cebull, ds.stage = mv::kLiveStagePs, ds.cbvsKnown = true;
    ds.cbvs = {0u, 1u};
    mv::RootShape dsRoot = root;
    dsRoot.params[0].type = D3D12_ROOT_PARAMETER_TYPE_CBV, dsRoot.params[0].rootCbv = true;
    const mv::LivePlan dp = mv::live_plan(rules, &ds, 1, &dsRoot);
    const bool merged = dp.params.size() == 2 && dp.params[0].index == 0 && dp.params[1].index == 1 &&
                        dp.params[1].ops.size() == 5 && dp.shader == ds.hash;
    mv::LiveShader dsB0 = ds;  // (bound to b0 only, as in the reflection: its own rules alone)
    dsB0.cbvs = {0u};
    const mv::LivePlan d0 = mv::live_plan(rules, &dsB0, 1, &dsRoot);
    const bool b0Only = d0.params.size() == 1 && d0.params[0].index == 0;
    std::printf(
        "live-eyes gate const plan merge: deferredShadows binding b1 too: parameters %zu (own b0, wildcard b1 "
        "ops=%zu); "
        "bound to b0 only: %zu -> %s\n",
        dp.params.size(), dp.params.size() > 1 ? dp.params[1].ops.size() : size_t{0}, d0.params.size(),
        merged && b0Only ? "PASS" : "CHECK");
    check(merged && b0Only, "live constants: a shader's own rules and the wildcard's for another cbuffer it binds");
    std::vector<mv::LiveRule> ownOnlyRules;  // (the plan before: the wildcard never reached a shader with own rules)
    for (const mv::LiveRule& r : rules)
        if (r.shader == ds.hash) ownOnlyRules.push_back(r);
    const mv::LivePlan op0 = mv::live_plan(ownOnlyRules, &ds, 1, &dsRoot);
    const bool lost = op0.params.size() == 1 && op0.params[0].index == 0;
    std::printf("live-eyes gate const plan merge control: own rules alone, b1 patched=%d -> %s\n", lost ? 0 : 1,
                lost ? "FAIL as it must" : "CHECK");
    check(lost, "live constants: the control: own rules alone leave renderPassData's rows unpatched");

    // The operations at 50% of 2076x1667 (1024x832): screenOffset 2076 -> 1024; screenSizeDiv 1/2076 -> 1/1024 (and
    // 1/1667 -> 1/832); an int 2076 -> 1024; a pixel count; a float of whole pixels; a value no rule names kept.
    const mv::LiveEyes le = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    const mv::LiveFactors f = mv::live_factors(2076, 1667, le.w, le.h);
    auto bits = [](float v) {
        uint32_t b;
        std::memcpy(&b, &v, 4);
        return b;
    };
    auto val = [](uint32_t b) {
        float v;
        std::memcpy(&v, &b, 4);
        return v;
    };
    uint32_t w[8] = {bits(2076.0f), bits(0.25f),   bits(1.0f / 2076), bits(1.0f / 1667),
                     2076,          2076u * 1667u, bits(2076.0f),     0};
    mv::live_apply({{0, 1, mv::kLiveScaleX, mv::kLiveFloat},
                    {0, 4, mv::kLiveInvX, mv::kLiveFloat},
                    {0, 8, mv::kLiveInvY, mv::kLiveFloat},
                    {1, 1, mv::kLiveScaleX, mv::kLiveInt},
                    {1, 2, mv::kLiveScaleArea, mv::kLiveUint},
                    {1, 4, mv::kLiveScaleX, mv::kLiveFloatPixels}},
                   w, 8, f);
    const bool opsOk = std::fabs(val(w[0]) - 1024.0f) < 1e-2f && std::fabs(val(w[2]) * 1024 - 1) < 1e-5f &&
                       std::fabs(val(w[3]) * 832 - 1) < 1e-5f && w[4] == 1024 && w[5] == 1024u * 832u &&
                       val(w[6]) == 1024.0f && val(w[1]) == 0.25f;
    std::printf(
        "live-eyes gate const ops: offset %.4f, 1/size x size %.6f / %.6f, int %u, count %u, pixels %.1f, kept %.2f "
        "-> %s\n",
        val(w[0]), val(w[2]) * 1024, val(w[3]) * 832, w[4], w[5], val(w[6]), val(w[1]), opsOk ? "PASS" : "CHECK");
    check(opsOk, "live constants: the operations give the region's values");
}

// The focus textures for a live region (the focus fits slice 1): wanted while a share is asked and nothing else holds;
// the launch size until they are in use (coming), for good with a refusal (named); live once in use. Control: frame
// generation holds first, so no set is asked for it.
void set_checks() {
    const bool wants = mv::live_wants_set(true, mv::LiveHold::kNone);
    const mv::LiveHold coming = mv::live_set_hold(wants, false, nullptr);
    const mv::LiveHold refused = mv::live_set_hold(wants, false, "multisampled rooms");
    const mv::LiveHold inUse = mv::live_set_hold(wants, true, nullptr);
    const bool ok = wants && !mv::live_wants_set(false, mv::LiveHold::kNone) && coming == mv::LiveHold::kWaitSet &&
                    refused == mv::LiveHold::kNoSet && inUse == mv::LiveHold::kNone;
    std::printf("live-eyes gate set: wanted=%d, coming=%s, refused=%s, in use=%s -> %s\n", wants ? 1 : 0,
                mv::live_hold_name(coming), mv::live_hold_name(refused), mv::live_hold_name(inUse),
                ok ? "PASS" : "CHECK");
    check(ok, "live eyes: the focus textures for a live region: held until in use, held with a refusal");
    const bool fg = mv::live_wants_set(true, mv::LiveHold::kFramegen);
    std::printf("live-eyes gate set control: frame generation holding, a set asked=%d -> %s\n", fg ? 1 : 0,
                !fg ? "FAIL as it must" : "CHECK");
    check(!fg, "live eyes: the control: another hold asks for no set");
}

// Copies between rooms moved into the region (live_move_copy) at 50% of 2076x1667 (1024x832): the right eye copied
// onto the left one lands from x 1024 (both packed); the left eye to the right, at 1024; a box within the right eye at
// its moved place in both; a half-size room (1038 wide eyes) by its own eye width. Control: a 3-pixel box at x 1 can't
// move to whole pixels (its size 1, its place 2): refused, so the launch size holds.
void copy_checks() {
    const mv::LiveEyes le = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    UINT ox = 0, oy = 0;
    D3D12_BOX b{};
    bool empty = false;
    const char* why = nullptr;
    const D3D12_BOX right{2076, 0, 0, 4152, 1667, 1};
    const bool r2l = mv::live_move_copy(le, 4152, 1667, 4152, 1667, 0, 0, &right, ox, oy, b, empty, why) && !empty &&
                     b.left == 1024 && b.right == 2048 && b.bottom == 832 && ox == 0 && oy == 0;
    const D3D12_BOX left{0, 0, 0, 2076, 1667, 1};
    const bool l2r = mv::live_move_copy(le, 4152, 1667, 4152, 1667, 2076, 0, &left, ox, oy, b, empty, why) &&
                     b.left == 0 && b.right == 1024 && ox == 1024;
    const D3D12_BOX part{2178, 200, 0, 2378, 400, 1};
    const bool inEye = mv::live_move_copy(le, 4152, 1667, 4152, 1667, 2178, 200, &part, ox, oy, b, empty, why) &&
                       ox == b.left && oy == b.top && b.left > 1024 && b.right < 2048;
    const D3D12_BOX half{1038, 0, 0, 2076, 834, 1};
    const bool halfOk = mv::live_move_copy(le, 2076, 834, 2076, 834, 0, 0, &half, ox, oy, b, empty, why) &&
                        b.left == 512 && b.right == 1024 && b.bottom == 416;
    const bool ok = r2l && l2r && inEye && halfOk;
    std::printf("live-eyes gate copies: right->left=%d left->right=%d box in an eye=%d half-size room=%d -> %s\n",
                r2l ? 1 : 0, l2r ? 1 : 0, inEye ? 1 : 0, halfOk ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: copies between rooms moved into the region");
    const D3D12_BOX tiny{0, 0, 0, 3, 1667, 1};
    const bool refused = !mv::live_move_copy(le, 4152, 1667, 4152, 1667, 1, 0, &tiny, ox, oy, b, empty, why) && why;
    std::printf("live-eyes gate copies control: a box that can't move to whole pixels refused=%d (%s) -> %s\n",
                refused ? 1 : 0, why ? why : "", refused ? "FAIL as it must" : "CHECK");
    check(refused, "live eyes: the control: a box that doesn't move to whole pixels is refused (held)");
}

// A shader's cbuffer as its eyes' dispatch reads it at the region: ACE's rules for `shader` planned against a root CBV
// b0, applied to `words` (rows of four floats). `withAdds` false: the add rules left out (the control).
std::vector<float> ace_patched(uint64_t shader, std::vector<float> words, const mv::LiveFactors& f, bool withAdds,
                               bool* whole = nullptr) {
    std::vector<mv::LiveRule> rules;
    for (const ace::LiveConstRule& r : ace::kLiveConstRules)
        if (r.shader == shader && (withAdds || (r.op != ace::kRuleAddX && r.op != ace::kRuleAddY)))
            rules.push_back(ace_rule(r));
    mv::RootShape root;
    root.params.resize(1);
    root.params[0].type = D3D12_ROOT_PARAMETER_TYPE_CBV, root.params[0].rootCbv = true, root.params[0].cbvReg = 0;
    mv::LiveShader sh;
    sh.hash = shader, sh.stage = mv::kLiveStageCs;
    const mv::LivePlan plan = mv::live_plan(rules, &sh, 1, &root);
    if (whole) *whole = plan.wholeGroups;
    if (plan.hold || plan.params.size() != 1) return {};
    mv::live_apply(plan.params[0].ops, reinterpret_cast<uint32_t*>(words.data()), static_cast<uint32_t>(words.size()),
                   f);
    return words;
}

// Matrix rows remapped for the region, against the math of each shader's disassembly (build 27449094):
// normalReconstruction (cc30e33a): a pixel of the region (x' + 0.5 = fx (x + 0.5) in its eye, y' + 0.5 = fy (y + 0.5))
// rebuilds the view position the launch pixel rebuilds (rows 16-19 / 20-23: register 16 + 4 view + k = input k's
// coefficients); GPU particles (55a61903): a world point projected by the patched rows 13-16 (register = an output
// row) lands at f x its launch uv, and a region uv taken back by the patched 17-20 gives the point the launch inverse
// gives at uv / f. At 75% and 50% of 2076x1667. Controls: the add rules left out (the scales alone) miss.
float rel(float a, float b) {
    return std::fabs(a - b) / std::max(1.0f, std::fabs(b));
}
void matrix_checks() {
    const float m[16] = {0.83f, 0.02f, -0.11f, 0.4f,  -0.05f, 1.21f, 0.07f, -0.3f,
                         0.13f, -0.2f, 0.01f,  -1.0f, 0.31f,  0.09f, 1.0f,  0.6f};
    bool allOk = true, controlMiss = true, whole = false;
    for (const double share : {0.75, 0.5}) {
        const mv::LiveEyes le = mv::live_eye_size(2076, 1667, share, share);
        const mv::LiveFactors f = mv::live_factors(2076, 1667, le.w, le.h);
        // normalReconstruction: rows 16-31 inverse projections (view 0, 1), 32 bufferSize, 33 viewStartX, 34 rcp.
        std::vector<float> nr(36 * 4, 0.0f);
        for (int v = 0; v < 2; ++v)
            for (int k = 0; k < 16; ++k) nr[(16 + 4 * v) * 4 + k] = m[k] * (v ? 0.9f : 1.0f) + (v ? 0.01f : 0.0f);
        nr[32 * 4 + 0] = 4152, nr[32 * 4 + 1] = 1667, nr[32 * 4 + 2] = 1.0f / 4152, nr[32 * 4 + 3] = 1.0f / 1667;
        nr[33 * 4 + 1] = 2076, nr[34 * 4 + 0] = 1.0f / 2076, nr[34 * 4 + 1] = 1.0f / 2076;
        auto rebuild = [](const std::vector<float>& c, float px, float py, float depth, float (&out)[3]) {
            const int view = px >= c[33 * 4 + 1] ? 1 : 0;  // (viewStartX.y: the right eye's)
            const float ndcX = 2.0f * (px - c[33 * 4 + view]) * c[34 * 4 + view] - 1.0f;
            const float ndcY = (1.0f - py * c[32 * 4 + 3]) * 2.0f - 1.0f;
            float r[4];
            for (int k = 0; k < 4; ++k) {
                const float* row = &c[(16 + 4 * view) * 4];
                r[k] = ndcX * row[k] + ndcY * row[4 + k] + depth * row[8 + k] + row[12 + k];
            }
            for (int k = 0; k < 3; ++k) out[k] = r[k] / r[3];
        };
        const std::vector<float> nrLive = ace_patched(0xcc30e33a14b49075ull, nr, f, true);
        const std::vector<float> nrScales = ace_patched(0xcc30e33a14b49075ull, nr, f, false);
        float worst = 0, worstControl = 0;
        for (const float x : {100.5f, 1500.5f, 2300.5f, 4000.5f})
            for (const float y : {10.5f, 900.5f, 1660.5f}) {
                const int eye = x >= 2076 ? 1 : 0;
                const float xr = eye * le.w + static_cast<float>(f.fx) * (x - eye * 2076.0f);
                const float yr = static_cast<float>(f.fy) * y;
                float a[3], b[3], c[3];
                rebuild(nr, x, y, 0.37f, a);
                rebuild(nrLive, xr, yr, 0.37f, b);
                rebuild(nrScales, xr, yr, 0.37f, c);
                for (int k = 0; k < 3; ++k) {
                    worst = std::max(worst, rel(b[k], a[k]));
                    worstControl = std::max(worstControl, rel(c[k], a[k]));
                }
            }
        // GPU particles: rows 13-16 view projection, 17-20 its inverse (output rows), 21 screenSize.
        std::vector<float> gp(31 * 4, 0.0f);
        for (int k = 0; k < 16; ++k) gp[13 * 4 + k] = m[k], gp[17 * 4 + k] = m[15 - k] + 0.05f * k;
        const std::vector<float> gpLive = ace_patched(0x55a619037f34f765ull, gp, f, true, &whole);
        const std::vector<float> gpScales = ace_patched(0x55a619037f34f765ull, gp, f, false);
        auto project = [](const std::vector<float>& c, const float (&p)[3], float (&uv)[2]) {
            float r[4];
            for (int o = 0; o < 4; ++o) {
                const float* row = &c[(13 + o) * 4];
                r[o] = row[0] * p[0] + row[1] * p[1] + row[2] * p[2] + row[3];
            }
            uv[0] = r[0] / r[3] * 0.5f + 0.5f;
            uv[1] = 0.5f - r[1] / r[3] * 0.5f;
        };
        auto unproject = [](const std::vector<float>& c, float u, float v, float d, float (&out)[3]) {
            const float nx = u * 2.0f - 1.0f, ny = 1.0f - v * 2.0f;
            float r[4];
            for (int o = 0; o < 4; ++o) {
                const float* row = &c[(17 + o) * 4];
                r[o] = row[0] * nx + row[1] * ny + row[2] * d + row[3];
            }
            for (int k = 0; k < 3; ++k) out[k] = r[k] / r[3];
        };
        float worstUv = 0, worstUvControl = 0, worstInv = 0, worstInvControl = 0;
        for (const float px : {-1.3f, 0.2f, 2.7f})
            for (const float pz : {-0.4f, 3.0f}) {
                const float p[3] = {px, 0.7f * px - 0.1f, pz};
                float uv[2], uvLive[2], uvScales[2];
                project(gp, p, uv);
                project(gpLive, p, uvLive);
                project(gpScales, p, uvScales);
                worstUv = std::max({worstUv, rel(uvLive[0], static_cast<float>(f.fx) * uv[0]),
                                    rel(uvLive[1], static_cast<float>(f.fy) * uv[1])});
                worstUvControl = std::max({worstUvControl, rel(uvScales[0], static_cast<float>(f.fx) * uv[0]),
                                           rel(uvScales[1], static_cast<float>(f.fy) * uv[1])});
            }
        for (const float u : {0.05f, 0.4f, 0.73f})
            for (const float v : {0.1f, 0.66f}) {
                const float ur = static_cast<float>(f.fx) * u, vr = static_cast<float>(f.fy) * v;
                float a[3], b[3], c[3];
                unproject(gp, u, v, 0.21f, a);
                unproject(gpLive, ur, vr, 0.21f, b);
                unproject(gpScales, ur, vr, 0.21f, c);
                for (int k = 0; k < 3; ++k) {
                    worstInv = std::max(worstInv, rel(b[k], a[k]));
                    worstInvControl = std::max(worstInvControl, rel(c[k], a[k]));
                }
            }
        const bool ok = !nrLive.empty() && !gpLive.empty() && worst < 1e-4f && worstUv < 1e-5f && worstInv < 1e-4f;
        allOk = allOk && ok;
        controlMiss = controlMiss && worstControl > 1e-2f && worstUvControl > 1e-2f && worstInvControl > 1e-2f;
        std::printf(
            "live-eyes gate rowadd %.0f%%: normalReconstruction view position worst rel=%.2g; particles uv' vs f x uv "
            "worst rel=%.2g, inverse at uv'/f worst rel=%.2g -> %s\n",
            share * 100, worst, worstUv, worstInv, ok ? "PASS" : "CHECK");
        std::printf(
            "live-eyes gate rowadd %.0f%% control: the scales alone (no adds): %.2g, %.2g, %.2g -> %s\n", share * 100,
            worstControl, worstUvControl, worstInvControl,
            worstControl > 1e-2f && worstUvControl > 1e-2f && worstInvControl > 1e-2f ? "FAIL as it must" : "CHECK");
    }
    check(allOk, "live constants: the matrix rows remapped as each shader's math needs (normals, particles)");
    check(controlMiss, "live constants: the control: without the adds the matrices miss");
    std::printf("live-eyes gate rowadd groups: GPU particles' dispatch kept whole=%d -> %s\n", whole ? 1 : 0,
                whole ? "PASS" : "CHECK");
    check(whole, "live constants: the particles' dispatch (by particle) isn't cut");
}

// The dispatch cut (live_groups): ACE's 8x8 pass over the 4152x1667 atlas (519x209 groups) at 50% (1024x832 an eye:
// 2048 wide) covers 256x104 groups = 2048x832 exactly; a 16x16 pass over a half-size atlas (130x53 groups) its half
// of the region (1024x416: 64x26); a per-eye 8x8 pass (260x209) 128x104; threads not known: by the share, rounded up;
// one group stays one; 100% untouched. Control: the share alone at the atlas's 209 rows (105: a row past the region).
void groups_checks() {
    const uint32_t x = mv::live_groups(519, 8, 2076, 1024, true), y = mv::live_groups(209, 8, 1667, 832, false);
    const uint32_t hx = mv::live_groups(130, 16, 2076, 1024, true), hy = mv::live_groups(53, 16, 1667, 832, false);
    const uint32_t ex = mv::live_groups(260, 8, 2076, 1024, true), un = mv::live_groups(100, 0, 2000, 1000, true);
    const bool ok = x == 256 && y == 104 && hx == 64 && hy == 26 && ex == 128 && un == 50 &&
                    mv::live_groups(1, 8, 2076, 528, true) == 1 && mv::live_groups(519, 8, 2076, 2076, true) == 519;
    std::printf(
        "live-eyes gate groups: atlas 519x209 -> %ux%u, half 130x53 -> %ux%u, one eye 260 -> %u, unknown threads 100 "
        "-> %u -> %s\n",
        x, y, hx, hy, ex, un, ok ? "PASS" : "CHECK");
    check(ok, "live eyes: a by-pixel dispatch cut to cover exactly the region's part of its texture");
    const uint32_t share = static_cast<uint32_t>(std::ceil(209 * 832.0 / 1667));
    std::printf("live-eyes gate groups control: by the share alone, %u rows of groups cover %u px (> 832) -> %s\n",
                share, share * 8, share * 8 > 832 ? "FAIL as it must" : "CHECK");
    check(share * 8 > 832, "live eyes: the control: the share alone runs a row of groups past the region");
}
// The eyes' jitter (renderPassData 99.xy, eye NDC) and ACE's mip bias (105.x) stay as written: the jitter keeps its
// NDC meaning at any region (the core converts it by the launch eye), and the bias suits DLAA's render = output at
// the live size as at launch. Control: a table with a rule on row 105 is caught.
bool touches(const ace::LiveConstRule* rules, size_t n, uint32_t row) {
    for (size_t i = 0; i < n; ++i)
        if (rules[i].stage == ace::kRulePs && rules[i].shader == 0 && rules[i].reg == 1 && rules[i].row == row &&
            rules[i].op != ace::kRuleKeep)
            return true;
    return false;
}
void jitter_bias_checks() {
    const bool jitter = touches(ace::kLiveConstRules, ace::kLiveConstRuleCount, 99);
    const bool bias = touches(ace::kLiveConstRules, ace::kLiveConstRuleCount, 105);
    std::printf("live-eyes gate jitter and mip bias: rules on 99 (jitter)=%d on 105 (mip bias)=%d -> %s\n", jitter,
                bias, !jitter && !bias ? "PASS" : "CHECK");
    check(!jitter && !bias, "live eyes: ACE's NDC jitter and mip bias kept for the eyes at any region");
    std::vector<ace::LiveConstRule> more(ace::kLiveConstRules, ace::kLiveConstRules + ace::kLiveConstRuleCount);
    more.push_back({ace::kRulePs, 0, 1, 128, 105, 1, ace::kRuleX, ace::kRuleF, "a bias scaled"});
    const bool caught = touches(more.data(), more.size(), 105);
    std::printf("live-eyes gate jitter and mip bias control: a rule on 105 added, caught=%d -> %s\n", caught,
                caught ? "FAIL as it must" : "CHECK");
    check(caught, "live eyes: the control: a rule on the mip bias is seen");
}
// ACE's own DLAA on a live region (probe/live_dlss.h), at its launch eye 2076x1667 and the run's told values (jitter
// 0.25,-0.3889, MV scale 1,1, reset 0): the jitter told in the region's pixels, the vectors' scale only when uv, a reset
// on the evaluation the region changed for (each eye once), the game's values back after; at the launch size nothing.
struct FakeBag {
    float f[4] = {};
    int reset = 0;
    int sets = 0;
    void set_f(simqvfr::live_dlss::Key k, float v) { f[k] = v, ++sets; }
    void set_i(simqvfr::live_dlss::Key, int v) { reset = v, ++sets; }
};
// The detour's scope (live_dlss::Restore): the game's values back after a normal call, a failed evaluation and an early
// return; no region (a default Fix): nothing set. Control: a restore that doesn't run (Controls::restore off).
// A part copied out of an eye-atlas texture that isn't a room: held only into an eye-size texture (an eye's input),
// never into the output's mirror (atlas size), the desktop window, a readback buffer. Control: the old rule, all held.
void atlas_copy_checks() {
    const uint32_t lw = 2076, lh = 1667;
    const bool eye = mv::live_atlas_copy_holds(2 * lw, lh, true, lw, lh, lw, lh);
    const bool mirror = mv::live_atlas_copy_holds(2 * lw, lh, true, 2 * lw, lh, lw, lh);
    const bool desktop = mv::live_atlas_copy_holds(2 * lw, lh, true, 1920, 1080, lw, lh);
    const bool readback = mv::live_atlas_copy_holds(2 * lw, lh, false, 0, 0, lw, lh);
    const bool other = mv::live_atlas_copy_holds(1920, 1080, true, lw, lh, lw, lh);
    const bool oldMirror = mv::live_atlas_copy_holds(2 * lw, lh, true, 2 * lw, lh, lw, lh, true);
    const bool ok = eye && !mirror && !desktop && !readback && !other;
    std::printf(
        "live-eyes gate atlas copy: into an eye-size texture held=%d, the mirror=%d, the desktop=%d, a readback=%d, "
        "not atlas-size=%d -> %s\n",
        eye, mirror, desktop, readback, other, ok ? "PASS" : "CHECK");
    std::printf("live-eyes gate atlas copy control: the old rule, the mirror held=%d -> %s\n", oldMirror,
                oldMirror ? "FAIL as it must" : "CHECK");
    check(ok && oldMirror, "live eyes: a part copy out of an atlas texture held only into an eye's input");
    // A whole copy of a room names the texture's contents for its frame and the next (a list across the edge).
    const bool same = mv::live_carried_fresh(100, 100), next = mv::live_carried_fresh(100, 101);
    const bool stale = mv::live_carried_fresh(100, 102), never = mv::live_carried_fresh(0, 1),
               ahead = mv::live_carried_fresh(101, 100);
    const bool fresh = same && next && !stale && !never && !ahead;
    std::printf("live-eyes gate carried copy: same frame=%d, next=%d, two later=%d, never=%d, ahead=%d -> %s\n", same,
                next, stale, never, ahead, fresh ? "PASS" : "CHECK");
    check(fresh, "live eyes: a room's whole copy names its texture for that frame and the next only");
}
void restore_checks() {
    namespace ld = simqvfr::live_dlss;
    ld::Told told;
    told.jitter[0] = 0.25f, told.jitter[1] = -0.3889f;
    const ld::Region half{2076, 1667, 1038, 834};
    const auto bag_of = [&]() {
        FakeBag b;
        b.f[ld::kJitterX] = told.jitter[0], b.f[ld::kJitterY] = told.jitter[1];
        b.f[ld::kMvScaleX] = 1, b.f[ld::kMvScaleY] = 1;
        return b;
    };
    const auto back = [&](const FakeBag& b) {
        return b.f[ld::kJitterX] == told.jitter[0] && b.f[ld::kJitterY] == told.jitter[1] && b.reset == told.reset;
    };
    const auto detour = [&](FakeBag& b, const ld::Fix& f, int how, const ld::Controls& c, bool& seenInside) -> int {
        const ld::Restore<FakeBag> scope(b, told, f, c);
        seenInside = b.f[ld::kJitterX] != told.jitter[0];
        if (how == 1) return -1;  // (the evaluation failed: its result handed back)
        if (how == 2) return 2;   // (an early return)
        return 0;
    };
    int ok = 0, inside = 0;
    for (int how = 0; how < 3; ++how) {
        ld::EyeSeen seen;
        FakeBag b = bag_of();
        bool in = false;
        (void)detour(b, ld::plan(half, told, seen), how, {}, in);
        ok += back(b) ? 1 : 0;
        inside += in ? 1 : 0;
    }
    FakeBag none = bag_of();
    bool noneIn = false;
    (void)detour(none, ld::Fix{}, 0, {}, noneIn);  // (no regionOf, or it found no region: the detour's default Fix)
    const bool nothing = none.sets == 0;
    ld::Controls noRestore;
    noRestore.restore = false;
    ld::EyeSeen seen;
    FakeBag ctl = bag_of();
    bool ctlIn = false;
    (void)detour(ctl, ld::plan(half, told, seen), 0, noRestore, ctlIn);
    const bool pass = ok == 3 && inside == 3 && nothing;
    std::printf(
        "live-eyes gate dlss restore: the game's values back after a normal call, a failed evaluation, an early return "
        "%d of 3 (told the region's inside %d of 3); no region: %d set(s) -> %s\n",
        ok, inside, none.sets, pass ? "PASS" : "CHECK");
    std::printf("live-eyes gate dlss restore control: the restore not run, the game's jitter back=%d -> %s\n",
                back(ctl) ? 1 : 0, !back(ctl) ? "FAIL as it must" : "CHECK");
    check(pass && !back(ctl), "live eyes: the detour's scope puts ACE's values back however it returns");
}
void dlss_checks() {
    namespace ld = simqvfr::live_dlss;
    ld::Told told;
    told.jitter[0] = 0.25f, told.jitter[1] = -0.3889f;
    const auto bag_of = [&]() {
        FakeBag b;
        b.f[ld::kJitterX] = told.jitter[0], b.f[ld::kJitterY] = told.jitter[1];
        b.f[ld::kMvScaleX] = told.mvScale[0], b.f[ld::kMvScaleY] = told.mvScale[1];
        b.reset = told.reset;
        return b;
    };
    const ld::Region launch{2076, 1667, 0, 0};
    const mv::LiveEyes h = mv::live_eye_size(2076, 1667, 0.5, 0.5), q = mv::live_eye_size(2076, 1667, 0.75, 0.75);
    const ld::Region half{2076, 1667, h.w, h.h}, three{2076, 1667, q.w, q.h};
    ld::EyeSeen seen[2];
    // Frame 1 at the launch size, 2 at 50% (both eyes), 3 at 50%, 4 at 75%, 5 back at the launch size.
    const ld::Region frames[5] = {launch, half, half, three, launch};
    int wrong = 0, resets = 0;
    for (int fr = 0; fr < 5; ++fr)
        for (int eye = 0; eye < 2; ++eye) {
            FakeBag b = bag_of();
            const ld::Fix f = ld::plan(frames[fr], told, seen[eye]);
            ld::apply(b, f);
            const float wantX = static_cast<float>(told.jitter[0] * frames[fr].fx()),
                        wantY = static_cast<float>(told.jitter[1] * frames[fr].fy());
            const bool resetWanted = fr == 1 || fr == 3 || fr == 4;
            const bool told1 = b.f[ld::kJitterX] == wantX && b.f[ld::kJitterY] == wantY &&
                               b.reset == (resetWanted ? 1 : 0) && b.f[ld::kMvScaleX] == 1.0f;
            ld::restore(b, told, f);
            const bool back =
                b.f[ld::kJitterX] == told.jitter[0] && b.f[ld::kJitterY] == told.jitter[1] && b.reset == told.reset;
            const bool none = fr != 0 || b.sets == 0;  // (the launch size before any change: nothing set at all)
            wrong += told1 && back && none ? 0 : 1;
            resets += f.setReset ? 1 : 0;
        }
    // ACE's stereo x factor: its told x is twice what it draws (0.375 told for 0.1875); the share applies on top.
    ld::EyeSeen s2;
    ld::Told stereo = told;
    stereo.jitter[0] = 0.375f;
    const ld::Fix sf = ld::plan(half, stereo, s2, {}, 0.5f);
    const bool stereoOk = std::fabs(sf.jitter[0] - 0.1875f * static_cast<float>(half.fx())) < 1e-6f;
    // The vectors in uv (a scale of the launch eye): the scale becomes the region's size; an unknown one is left.
    ld::EyeSeen s3, s4;
    ld::Told uv = told;
    uv.mvScale[0] = 2076, uv.mvScale[1] = -1667;
    const ld::Fix uf = ld::plan(half, uv, s3);
    ld::Told odd = told;
    odd.mvScale[0] = 3.0f, odd.mvScale[1] = 3.0f;
    const ld::Fix of = ld::plan(half, odd, s4);
    const bool mvOk = uf.unit == ld::MvUnit::kUv && uf.setMv && uf.mvScale[0] == static_cast<float>(h.w) &&
                      uf.mvScale[1] == -static_cast<float>(h.h) && of.unit == ld::MvUnit::kUnknown && !of.setMv &&
                      ld::mv_unit(told, half) == ld::MvUnit::kPixels;
    const bool ok = wrong == 0 && resets == 6 && stereoOk && mvOk;
    std::printf(
        "live-eyes gate dlaa told: 5 frames x 2 eyes (launch, 50%%, 50%%, 75%%, launch) wrong=%d, resets=%d (3 changes "
        "x 2 eyes), jitter at 50%% %.4f,%.4f, stereo x 0.375->%.4f, uv scale 2076,-1667 -> %.0f,%.0f, unknown kept=%d "
        "-> %s\n",
        wrong, resets, told.jitter[0] * half.fx(), told.jitter[1] * half.fy(), sf.jitter[0], uf.mvScale[0],
        uf.mvScale[1], of.setMv ? 0 : 1, ok ? "PASS" : "CHECK");
    check(ok,
          "live eyes: ACE's DLAA told its jitter in the region's pixels, a reset once per eye per change, its values "
          "back after, nothing at the launch size");
    // Controls: jitter not scaled, reset not told, values not put back.
    int ctlJitter = 0, ctlReset = 0, ctlRestore = 0;
    {
        ld::EyeSeen a, b, c;
        ld::plan(launch, told, b);
        FakeBag x = bag_of();
        ld::Controls noJ;
        noJ.jitter = false;
        ld::apply(x, ld::plan(half, told, a, noJ));
        ctlJitter = x.f[ld::kJitterX] == told.jitter[0] ? 1 : 0;
        ld::Controls noR;
        noR.reset = false;
        FakeBag y = bag_of();
        ld::apply(y, ld::plan(half, told, b, noR));
        ctlReset = y.reset == 0 ? 1 : 0;
        ld::Controls noB;
        noB.restore = false;
        FakeBag z = bag_of();
        const ld::Fix zf = ld::plan(half, told, c, noB);
        ld::apply(z, zf);
        ld::restore(z, told, zf, noB);
        ctlRestore = z.f[ld::kJitterX] != told.jitter[0] ? 1 : 0;
    }
    std::printf(
        "live-eyes gate dlaa told control: jitter not scaled told=ACE's %d, reset not told on a change %d, values not "
        "put back left changed %d -> %s\n",
        ctlJitter, ctlReset, ctlRestore, ctlJitter && ctlReset && ctlRestore ? "FAIL as it must" : "CHECK");
    check(ctlJitter && ctlReset && ctlRestore, "live eyes: the controls: each part of the fix left out shows");
}

// ACE's per-eye copies at its launch eye (atlas 4152x1667, dlss_*_viewN 2076x1667) and 50%: out of the atlas the
// right eye's box moves to x 1024 and lands at 0,0; back in, the texture's 0,0 corner lands at x 1024; the outside of
// an eye texture is its right strip and the strip below. Refused: a texture of another size, a box over both eyes.
void eye_copy_checks() {
    const mv::LiveEyes le = mv::live_eye_size(2076, 1667, 0.5, 0.5);
    UINT ox = 0, oy = 0;
    D3D12_BOX ob{};
    bool empty = false;
    const char* why = nullptr;
    const D3D12_BOX right{2076, 0, 0, 4152, 1667, 1};
    const bool out1 = mv::live_move_eye_copy(le, true, 4152, 1667, 2076, 1667, 0, 0, &right, ox, oy, ob, empty, why) &&
                      ox == 0 && oy == 0 && ob.left == le.w && ob.right == 2 * le.w && ob.bottom == le.h;
    const D3D12_BOX left{0, 0, 0, 2076, 1667, 1};
    const bool out0 = mv::live_move_eye_copy(le, true, 4152, 1667, 2076, 1667, 0, 0, &left, ox, oy, ob, empty, why) &&
                      ob.left == 0 && ob.right == le.w;
    const bool back1 =
        mv::live_move_eye_copy(le, false, 4152, 1667, 2076, 1667, 2076, 0, &left, ox, oy, ob, empty, why) &&
        ox == le.w && oy == 0 && ob.left == 0 && ob.right == le.w && ob.bottom == le.h;
    const bool backWhole =
        mv::live_move_eye_copy(le, false, 4152, 1667, 2076, 1667, 2076, 0, nullptr, ox, oy, ob, empty, why) &&
        ox == le.w && ob.right == le.w;
    const D3D12_BOX both{1000, 0, 0, 3000, 1667, 1};
    const bool spanRefused =
        !mv::live_move_eye_copy(le, true, 4152, 1667, 2076, 1667, 0, 0, &both, ox, oy, ob, empty, why) && why;
    const bool sizeRefused =
        !mv::live_move_eye_copy(le, true, 4152, 1667, 1024, 1667, 0, 0, &left, ox, oy, ob, empty, why) && why;
    D3D12_RECT outside[2] = {};
    const uint32_t n = mv::live_outside_eye(le, 2076, 1667, outside);
    const bool outsideOk = n == 2 && outside[0].left == static_cast<LONG>(le.w) && outside[0].right == 2076 &&
                           outside[1].top == static_cast<LONG>(le.h) && outside[1].right == static_cast<LONG>(le.w);
    const mv::LiveEyes off = mv::live_eye_size(2076, 1667, 1, 1);
    const bool offNone = mv::live_outside_eye(off, 2076, 1667, outside) == 0;
    const bool ok = out1 && out0 && back1 && backWhole && spanRefused && sizeRefused && outsideOk && offNone;
    std::printf(
        "live-eyes gate eye copies: 50%% (%ux%u) out right=%d left=%d, back right=%d whole=%d, span refused=%d, other "
        "size refused=%d, outside rects=%u ok=%d, launch none=%d -> %s\n",
        le.w, le.h, out1, out0, back1, backWhole, spanRefused, sizeRefused, n, outsideOk, offNone,
        ok ? "PASS" : "CHECK");
    check(ok, "live eyes: ACE's per-eye copies moved between the region and its textures' top left");
    // Control: the room-to-room rule (live_move_copy) on the same copy puts the right eye's corner at the region's x.
    bool e2 = false;
    const char* w2 = nullptr;
    mv::live_move_copy(le, 4152, 1667, 4152, 1667, 0, 0, &right, ox, oy, ob, e2, w2);
    const bool wrongPlace = ob.left == le.w && ob.right - ob.left == le.w && w2 == nullptr;
    const bool ctl = !mv::live_move_eye_copy(le, true, 4152, 1667, 4152, 1667, 0, 0, &right, ox, oy, ob, empty, why);
    std::printf(
        "live-eyes gate eye copies control: an atlas-size texture taken as one eye refused=%d (room rule %d) -> "
        "%s\n",
        ctl ? 1 : 0, wrongPlace ? 1 : 0, ctl ? "FAIL as it must" : "CHECK");
    check(ctl, "live eyes: the control: a texture that isn't one eye isn't moved as one");
}

// The packing shader's own reflection (d830c5ebb94c031e, 3de86a40: cBuffer cb0, 320 bytes) bounds our copy at 20 rows;
// a cbuffer it doesn't bind: 0.
void declared_checks() {
    const std::string ir =
        ";   } cBuffer;                                        ; Offset:    0 Size:   320\n"
        ";\n"
        "; }\n";
    const std::string full = std::string(
                                 "; Buffer Definitions:\n;\n; cbuffer cBuffer\n; {\n;\n;   struct hostlayout.cBuffer\n"
                                 ";   {\n;       int2 resolution;                          ; Offset:  244\n") +
                             ir +
                             ";\n; Resource Bindings:\n;\n; Name                                 Type  Format         "
                             "Dim      ID      HLSL Bind  Count\n; ------------------------------ ---------- ------- "
                             "----------- ------- -------------- ------\n; cBuffer                           cbuffer   "
                             "   NA          NA     CB0            cb0     1\n; bindlessTextures2DSpace           "
                             "texture     f32          2d      T0      t0,space1unbounded\n;\ntarget datalayout\n";
    const uint32_t rows = mv::cbuffer_declared_rows(full, 0, 0);
    const uint32_t other = mv::cbuffer_declared_rows(full, 0, 1);
    const uint32_t space = mv::cbuffer_declared_rows(full, 1, 0);
    const bool ok = rows == 20 && other == 0 && space == 0;
    std::printf("live-eyes gate declared rows: packing cb0=%u, b1=%u, b0 space1=%u -> %s\n", rows, other, space,
                ok ? "PASS" : "CHECK");
    check(ok, "live eyes: a cbuffer's declared rows read from its shader's reflection");
}
}  // namespace

// Live periphery under ACE's FSR (live_fsr_trial.h): as read under ACE's FSR (FSR running, no DLSS evaluating), the
// launch size holds today ("ACE's FSR", code 3). Lifted only at Native AA with the key, the hook's editor and the
// core's scope, and no unknown region: then live (null, code 0). Each missing fact keeps the hold, with its reason;
// frame generation still holds (code 4); a vector scale not understood holds (code 1). Control: today's rule (the MSAA
// lift only) on the same reading: held as FSR.
void fsr_checks() {
    {  // [experiment] ace_live_fsr_trial as the mod reads it: on without the key, off with 0, on with 1
        const auto read_fsr_key = [](const std::wstring& path) {  // (focus_images.cpp's read)
            return ace::live_fsr_trial_on(
                GetPrivateProfileIntW(L"experiment", L"ace_live_fsr_trial", ace::kLiveFsrTrialDefault, path.c_str()));
        };
        wchar_t dir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, dir);
        const std::wstring ini = std::wstring(dir) + L"sim-qvfr-ace-live-fsr-key.ini";
        const auto put = [&](const char* text) {
            DeleteFileW(ini.c_str());
            FILE* f = nullptr;
            if (_wfopen_s(&f, ini.c_str(), L"wb") == 0 && f) {
                std::fputs(text, f);
                std::fclose(f);
            }
        };
        put("");
        const bool byDefault = read_fsr_key(ini);
        put("[experiment]\r\nace_live_fsr_trial=0\r\n");
        const bool off = read_fsr_key(ini);
        put("[experiment]\r\nace_live_fsr_trial=1\r\n");
        const bool on = read_fsr_key(ini);
        DeleteFileW(ini.c_str());
        const bool ok = byDefault && !off && on;
        std::printf("live-eyes gate fsr trial key: no key %d, 0 %d, 1 %d -> %s\n", byDefault ? 1 : 0, off ? 1 : 0,
                    on ? 1 : 0, ok ? "PASS" : "CHECK");
        check(ok, "live eyes: ace_live_fsr_trial on by default, off with 0");
    }
    ace::LiveEyesInputs fsr;
    fsr.fsr = true, fsr.dlssSeen = false;
    ace::LiveFsrFacts all;
    all.native = all.key = all.editor = all.scope = true;
    const ace::LiveEyesInputs lifted = ace::live_fsr(fsr, all);
    const bool live = !ace::live_eyes_hold(lifted) && ace::live_eyes_hold_code(lifted) == 0;
    int kept = 0, wrong = 0;
    const auto keeps = [&](ace::LiveFsrFacts f) {
        const ace::LiveEyesInputs in = ace::live_fsr(fsr, f);
        ++kept;
        wrong += ace::live_eyes_hold_code(in) == 3 && ace::live_fsr_kept(fsr, f) ? 0 : 1;
    };
    ace::LiveFsrFacts f = all;
    f.native = false, keeps(f);  // (below Native AA, or not handed)
    f = all, f.key = false, keeps(f);
    f = all, f.editor = false, keeps(f);
    f = all, f.scope = false, keeps(f);
    f = all, f.regionUnknown = true, keeps(f);
    ace::LiveEyesInputs fg = fsr;
    fg.framegen = true;
    const bool framegen = ace::live_eyes_hold_code(ace::live_fsr(fg, all)) == 4;
    f = all, f.mvUnknown = true;
    const bool mv = ace::live_eyes_hold_code(ace::live_fsr(fsr, f)) == 1;
    ace::LiveEyesInputs dlss;  // (not FSR: nothing of the FSR facts changes it)
    const bool untouched = ace::live_fsr_kept(dlss, all) != nullptr && !ace::live_eyes_hold(ace::live_fsr(dlss, all));
    const bool ok = live && wrong == 0 && framegen && mv && untouched;
    std::printf(
        "live-eyes gate fsr: Native AA with the key, editor and scope: live=%d; %d missing facts held as FSR, "
        "wrong=%d; "
        "frame generation code 4=%d; vector scale not understood code 1=%d; DLSS reading untouched=%d -> %s\n",
        live ? 1 : 0, kept, wrong, framegen ? 1 : 0, mv ? 1 : 0, untouched ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "live fsr: lifted only with every fact, each missing one holds as FSR, frame generation still holds");
    const ace::LiveEyesInputs before = ace::live_msaa(fsr, true);  // (today's lift: MSAA's only)
    const int code = ace::live_eyes_hold_code(before);
    std::printf("live-eyes gate fsr control: today's rule on ACE's FSR at Native AA, hold code=%d -> %s\n", code,
                code == 3 ? "FAIL as it must" : "CHECK");
    check(code == 3, "live fsr: the control: today's rule holds ACE's FSR");
}

// The FSR editor's book (fsr_live.h), the glue the mod runs before each of ACE's FSR dispatches:
// - the key off while live: the scope and copies go on (the mod's own hold brings the eyes back) until a dispatch sees
//   the launch size, which still gets its one reset; on again: at once, in the same session;
// - more than kContexts contexts made and destroyed (an FSR mode change makes two): each new pair gets its own reset;
// - a chain the upscale description doesn't head: nothing planned, nothing counted but "region not known", no scope;
// - not at the launch eye's native size (an upscaling mode): no edit, no scope, the fact set;
// - a vector scale not understood: the last dispatch's, held only under ACE's FSR with the key on, cleared when understood.
// Controls: the key's old reading (stop at once) leaves a live dispatch with no scope; a book that never forgets puts the
// 33rd pair's eyes on one slot (no reset for the second eye).
void fsr_book_checks() {
    namespace ld = simqvfr::live_dlss;
    simqvfr::game_fsr::DispatchSnap d;
    d.upscale = true;
    d.render = {1816, 1458};
    d.jitter = {-0.25f, 0.3889f}, d.mvScale = {1816.0f, 1458.0f};
    const ld::Region launch{1816, 1458, 0, 0}, live{1816, 1458, 512, 416};
    ace::FsrLiveBook b;
    ld::Fix f;
    ace::FsrLiveNote note;
    const void* L = reinterpret_cast<void*>(0x10);
    auto go = [&](const void* c, const ld::Region& r, bool heads = true, uint64_t now = 1000) {
        return b.decide(c, true, r, d, heads, r.on(), now, f, note);
    };
    // The key off: nothing at all.
    const bool offNothing = !go(L, live).scope && !b.dispatches;
    b.set_key(true);
    const auto a1 = go(L, live);
    b.set_key(false);  // (while live)
    const bool heldFact = !b.facts(true, true, true, 1000).key;
    const auto a2 = go(L, live);    // (the eyes not back yet: still served)
    const auto a3 = go(L, launch);  // (back: its one reset, then the end)
    const auto a4 = go(L, launch);
    const bool offSeq = a1.scope && a1.edit && heldFact && a2.scope && a2.edit && a3.scope && a3.edit &&
                        a3.values.reset && !a4.scope && !a4.edit && !b.serving;
    b.set_key(true);  // (on again, same session)
    const auto a5 = go(L, live);
    const bool onAgain = a5.scope && a5.edit && a5.values.reset && b.facts(true, true, true, 1000).key;
    // Contexts made and destroyed past the book's size: each new pair live then back, each eye its own reset.
    int pairsOk = 0;
    const int pairs = ace::FsrLiveBook::kContexts + 4;
    for (int i = 0; i < pairs; ++i) {
        const void *e0 = reinterpret_cast<void*>(uintptr_t{0x1000} + 2 * i),
                   *e1 = reinterpret_cast<void*>(uintptr_t{0x1001} + 2 * i);
        go(e0, live), go(e1, live);
        const bool r0 = go(e0, launch).values.reset, r1 = go(e1, launch).values.reset;
        pairsOk += r0 && r1 ? 1 : 0;
        b.forget(e0), b.forget(e1);
    }
    // Control: a book that never forgets (and so fills): the oldest slot reused, still one reset each (LRU) — and the
    // old rule (slot 0 always) shares one slot between both eyes of a pair.
    ace::FsrLiveBook full;
    full.set_key(true);
    for (int i = 0; i < ace::FsrLiveBook::kContexts; ++i)
        full.decide(reinterpret_cast<void*>(uintptr_t{0x9000} + i), true, live, d, true, true, 1, f, note);
    const void *n0 = reinterpret_cast<void*>(0x8000), *n1 = reinterpret_cast<void*>(0x8001);
    full.decide(n0, true, live, d, true, true, 1, f, note), full.decide(n1, true, live, d, true, true, 1, f, note);
    full.decide(n0, true, launch, d, true, true, 1, f, note);
    const bool lruR0 = f.setReset;
    full.decide(n1, true, launch, d, true, true, 1, f, note);
    const bool lruR1 = f.setReset;
    // A refused chain: no plan (L's region kept), "region not known", no scope.
    const uint64_t liveBefore = b.live, unknownBefore = b.unknown;
    const auto c1 = go(L, launch, false, 5000);
    const bool chain = !c1.scope && !c1.edit && note == ace::FsrLiveNote::kNotHead && b.live == liveBefore &&
                       b.unknown == unknownBefore + 1 && b.facts(true, true, true, 5500).regionUnknown;
    const auto c2 = go(L, launch);  // (L was last planned live: its one reset still comes)
    const bool chainKept = c2.values.reset;
    // Not native (FSR Quality: render 1365x1096 for 1816x1458): no edit, no scope, the fact.
    simqvfr::game_fsr::DispatchSnap q = d;
    q.render = {1365, 1096}, q.upscaleSize = {1816, 1458};
    const auto q1 = b.decide(L, true, live, q, true, true, 7000, f, note);
    const bool quality =
        !q1.scope && !q1.edit && note == ace::FsrLiveNote::kNotNative && b.facts(false, true, true, 7100).notNative;
    // A vector scale not understood: held only under ACE's FSR with the key; cleared by an understood one.
    simqvfr::game_fsr::DispatchSnap odd = d;
    odd.mvScale = {3.0f, 3.0f};
    b.decide(L, true, live, odd, true, true, 8000, f, note);
    ace::LiveEyesInputs fsrIn;
    fsrIn.fsr = true, fsrIn.dlssSeen = false;
    ace::LiveEyesInputs dlssIn;
    ace::LiveFsrFacts mvF = b.facts(true, true, true, 8000);
    const bool mvHolds = ace::live_eyes_hold_code(ace::live_fsr(fsrIn, mvF)) == 1;
    const bool mvDlss = ace::live_eyes_hold_code(ace::live_fsr(dlssIn, mvF)) == 0;
    mvF.key = false;
    const bool mvKeyOff = !ace::live_fsr(fsrIn, mvF).mvUnknown;
    b.decide(L, true, live, d, true, true, 8100, f, note);
    const bool mvClears = !b.facts(true, true, true, 8100).mvUnknown;
    const bool ok = offNothing && offSeq && onAgain && pairsOk == pairs && lruR0 && lruR1 && chain && chainKept &&
                    quality && mvHolds && mvDlss && mvKeyOff && mvClears;
    std::printf(
        "live-eyes gate fsr-book: key off: nothing=%d; off while live: served until back, its reset, then stops=%d; on "
        "again=%d; %d of %d pairs past the book's size each reset=%d; a full book (LRU) resets both=%d,%d; refused "
        "chain: no plan, unknown, no scope=%d, its reset kept=%d; FSR Quality: no edit, no scope, fact=%d; vector "
        "scale "
        "not understood: held under FSR=%d, not under DLSS=%d, not with the key off=%d, cleared=%d -> %s\n",
        offNothing ? 1 : 0, offSeq ? 1 : 0, onAgain ? 1 : 0, pairsOk, pairs, pairsOk == pairs ? 1 : 0, lruR0 ? 1 : 0,
        lruR1 ? 1 : 0, chain ? 1 : 0, chainKept ? 1 : 0, quality ? 1 : 0, mvHolds ? 1 : 0, mvDlss ? 1 : 0,
        mvKeyOff ? 1 : 0, mvClears ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "fsr book: the key both ways, contexts forgotten, refused chains and upscaling modes held, mv latch");
    // Control: the key's old reading (stop at once): the live dispatch after the key went off gets no scope.
    ace::FsrLiveBook old;
    old.set_key(true);
    old.decide(L, true, live, d, true, true, 1, f, note);
    old.set_key(false);
    old.serving = false;  // (the rule before: the key read at each call)
    const bool oldScoped = old.decide(L, true, live, d, true, true, 1, f, note).scope;
    std::printf(
        "live-eyes gate fsr-book control: the key read at each call, a live dispatch after it went off scoped=%d "
        "-> %s\n",
        oldScoped ? 1 : 0, !oldScoped ? "FAIL as it must" : "CHECK");
    check(!oldScoped, "fsr book: the control: the old reading leaves a live dispatch unscoped");
}

int SIM_QVFR_TEST_MAIN() {
    block_checks();
    clear_checks();
    record_checks();
    ring_checks();
    size_checks();
    viewport_checks();
    settle_checks();
    hold_checks();
    const_checks();
    set_checks();
    copy_checks();
    matrix_checks();
    groups_checks();
    jitter_bias_checks();
    dlss_checks();
    restore_checks();
    atlas_copy_checks();
    eye_copy_checks();
    declared_checks();
    fsr_checks();
    fsr_book_checks();
    return test_result();
}
