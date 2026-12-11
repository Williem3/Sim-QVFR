// ACC's API route: R2, the cut (the eyes at the live periphery's share, in their targets' corner).
// What the rest of the route (src/games/acc/api_focus/) uses from cut.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/eye_params.h"

namespace acc {

namespace api_focus_impl {

extern PhaseSet cutSet;
extern unsigned long long cutDraws, cutDispatches, cutSkipped;
int gap_now();
bool cut_now();
bool cut_for(int e);
void enter_cut();
void leave_cut();
void drawn_eye(int e, float (&min)[2], float (&size)[2]);
void enter_post_phase();
void leave_post_phase();
void clear_post_set();
void drop_twins();
extern bool eyeDrawnViewOn;
ID3D11Buffer* eye_drawn_view(ID3D11Buffer* b, int e);
extern bool eyeLayoutJitterDrawn;

// cbScratch (a rewritten buffer's contents) bound from the pool: a buffer of ours already holding exactly that, or a new
// one uploaded once. Null back to `game` if none could be made.
// The pool at its bound (4096): acc_rt_cache_age lets go of what wasn't bound this frame or the last (all of it when
// that isn't enough); without it, all of it. A buffer bound now stays alive while bound or recorded (d3d11 holds it) and
// in the TwinCb / SlotCut / memo that hold it, so either way no draw sees other contents.
// (acc_rt_cache_size: 16384 buffers or 32 MB of contents, else 4096 buffers)
// [experiment] acc_rt_upload_reuse: the buffers the pool let go of, by byte size (rt::pool_reusable decides each use)
struct FreeCb {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t lastFrame = 0;  // last bound from the pool
};

extern std::unordered_map<unsigned, std::vector<FreeCb>> cbFree;
extern size_t cbFreeCount, cbFreeBytes;
void pool_topup(uint64_t now);
extern std::unordered_set<ID3D11Buffer*> poolRefilled;

// A let-go buffer of `bytes` filled with cbScratch for its new contents, or null (none may be filled now)
struct ReuseCheck {  // acc_rt_check: a refilled buffer read back a few frames later and compared with what it was given
    ComPtr<ID3D11Buffer> staging;
    std::vector<float> want;
    uint64_t frame = 0;
    bool pending = false;
};

extern ReuseCheck reuseChecks[4];
void pool_reuse_checks();

// The full scan of a parameter buffer's rewrite (focus_cb's cache miss), float by float: `out` (a copy of `src`) with
// the eye's values taken to the focus view's (or the cut's), the screen-to-UV rules' first floats into `screens`;
// returns how many floats it changed. Floats of the draw's box matrices (`toClipAt`, `fromSvAt`, `rectAt`; -1: none)
// are left to the caller. `prefilter` ([experiment] acc_rt_scan_prefilter): each set tested only where valueMap.filter
// says a float may match it; the same result either way (acc_scan_prefilter_test).
struct ScanCounts {
    uint64_t screenRules = 0, cutRulesKept = 0, cutBufferKept = 0, cutPairsMapped = 0, roundPairsMapped = 0;
    uint64_t floats = 0, tested = 0, cutUvRects = 0;
};

int scan_floats(const std::vector<float>& src, std::vector<float>& out, int eye, int toClipAt, int fromSvAt, int rectAt,
                std::vector<uint32_t>& screens, ScanCounts& counts, bool prefilter, uint8_t* steps = nullptr);

int scan_layout(LayoutScan& L, const std::vector<float>& src, std::vector<float>& out, int eye, int toClipAt, int fromSvAt,
                int rectAt, std::vector<uint32_t>& screens, ScanCounts& counts, bool prefilter, size_t& rerun,
                bool fast = false);

void layout_keep(LayoutScan& L, const std::vector<float>& src, const std::vector<float>& out,
                 const std::vector<uint32_t>& screens, int changed, int eye, int toClipAt, int fromSvAt, int rectAt);

bool layout_fits(const LayoutScan& L, size_t n, int eye, int toClipAt, int fromSvAt, int rectAt);

// focus_cb's scan stage (acccpu3: one function for focus_cb_fast and api_focus_test_scan_check, so the test runs the
// live code): from the layout entry when it fits (`layoutFirst`: asked first, acc_rt_layout_fast, and `out` NOT yet a
// copy of src: whatever the last call left there), else, or when the entry gives up (more than a quarter of the floats
// changed), the full scan from src's copy, which keeps the entry. `out`: the rewritten floats.
struct ScanStage {
    int changed = -1;
    bool fromLayout = false;
};

ScanStage scan_stage(LayoutScan& layout, bool layoutOn, bool layoutFirst, bool fast, const std::vector<float>& src,
                     std::vector<float>& out, int eye, int toClipAt, int fromSvAt, int rectAt, std::vector<uint32_t>& screens,
                     ScanCounts& sc, bool prefilter);

// Phase 7 (P2): on the constant dumps' frame, each game buffer as a rewrite left it (the cut's for ACC's own eye passes,
// the focus views' for their redraws): focus_trace prints the floats that differ beside ACC's own.
struct RewriteNote {
    uint64_t frame = ~0ull;
    uint64_t generation = ~0ull;  // the game buffer's contents version it was made from (phase 8: compared only with it)
    int eye = -1;
    std::vector<float> data;
};

extern std::unordered_map<ID3D11Buffer*, RewriteNote> rewriteNotes[2];

// The path focus_cb_fast took for its last call ("acc rt exact:" names it with a buffer that differs)
enum CbPath { kCbPathNone, kCbPathSame, kCbPathMemo, kCbPathOps, kCbPathLayout, kCbPathFull, kCbPathCount };
const char* const kCbPathNames[kCbPathCount] = {"none", "same frame", "memo", "ops", "layout", "worked out"};
extern int cbPathNow;
extern bool rtSameFrameExactOn;
extern uint64_t sameFrameStampMisses;
ID3D11Buffer* focus_cb_fast(ID3D11Buffer* b, bool& rewritten, int eye, bool eyeLayout, bool eyeParameters);

}  // namespace api_focus_impl

}  // namespace acc
