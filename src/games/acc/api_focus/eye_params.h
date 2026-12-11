// ACC's API route: the per-eye passes' parameters remapped to the focus pair (step 4).
// What the rest of the route (src/games/acc/api_focus/) uses from eye_params.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <array>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>
#include <cstdint>

#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/twins.h"
#include "games/acc/api_focus/view_buffers.h"

namespace acc {

namespace api_focus_impl {

// ---- The per-eye passes (step 4, acc_api_focus_eye) ---------------------------------------------------------------

// UE's per-eye passes after the base pass (lighting, shadow projection, AO, reflections, fog; 2026-11-15 census) carry
// the eye's geometry in their own parameter buffers besides the View: the full-screen rectangle's (64 B: sizes, the
// right eye's x, inverse texture sizes), the post-process viewport's (extent, inverse extent, viewport min/max in
// pixels and UV) and the compute passes' (128 B). The value map takes every such value of the eye pair to the focus
// pair's: pixels (eye size, the right eye's x, the targets' size, their halves), their reciprocals, UV ratios and
// half-texel bilinear clamps. The focus pair is laid out as UE lays out its eyes (2 px gap, 2 px padding), so the
// right eye's UV minimum (0.5) is the same in both and needs no entry (it would be ambiguous: 0.5 is everywhere).
struct ValueMap {
    std::vector<std::pair<double, double>> entries;  // eye value -> focus value, sorted, positive
    std::vector<std::pair<double, double>> pixels;   // the pixel ones (viewports, scissors, integers)
    // The cut only: the targets' own values (sizes and inverse sizes at each level: the cut keeps the targets), sorted.
    // One of them equal to an eye value is ambiguous (UE's buffers are the eye rounded up to 4 or 8, so the quarter
    // level's eye size is the buffer's quarter: 1/(H/4) = 4/BH at every launch size, 2026-11-25 root-cause analysis):
    // focus_cb decides by its float2 partner.
    std::vector<double> buffers;
    // Eye values standing for two focus values (clean, below): outside the cut, a float2 holding one is mapped as a pair
    // (eyePairMaps) when it is one. ACC's room at exactly 200% makes the eye's H the targets' BH/2 (1250 of 2500), so a
    // single value can't tell the eye's height (the focus view's 1237) from the half target's (624), sorted.
    std::vector<double> ambiguous;
    // The cut only: width/height pairs (as UE stores them, x then y) of the targets' sizes at each level and of the
    // eye's, each as is, inverse, twice inverse and half inverse. A pair matching the targets' alone is the targets'
    // even where each of its values alone is also an eye value (2076, 834 at a 40% launch).
    std::vector<std::array<double, 2>> bufferPairs, eyePairs;
    // The cut only: the eye's pairs with their cut values (eye x, y -> cut x, y): sizes and their inverses at each
    // level, and the eye-over-target UV scales (W/BW, H/BH: 0.5 and 0.9994 at a 40% launch, which single values never
    // map: 0.5 is everywhere, 0.9994 met (H-1)/H; the reflections' temporal pass read 1.6x too far, 2026-11-25).
    std::vector<std::array<double, 4>> eyePairMaps;
    // Values too round to map alone (43.5, 21.75): mapped only as an x, y pair in two floats side by side.
    struct Pair {
        double eye[2], focus[2];
    };
    std::vector<Pair> pairs;
    int focusW = 0, focusH = 0;
    float eyeBuffer[2] = {};
    UINT hzb[2] = {};
    float projX = 0;
    double remapA = 0;
    float eyeGeom[3] = {};  // eye 0's size, eye 1's x: what the map was built for (the room's post geometry differs)
    bool post = false;      // built for the room's post chain (the output's geometry)
    UINT fog[2] = {};       // the cut's fog grid it was built with
    bool cutUv = false;     // built with acc_cut_uv_rewrite's entries (the cut: fixCutUv)
    float cutOut[2] = {};   // ... for this output size (cutOutput)
    uint64_t stamp = 0;  // which build: rewrites cached for one build hold for it alone
    // [experiment] acc_rt_scan_prefilter (2026-12-02, accfg9): which of the sets above may hold a value near a float, by
    // the float's magnitude (its bits >> 15: the exponent and the mantissa's top 8 bits, a bucket 1/256 to 1/128 of the
    // value wide), so focus_cb's full scan tests a float against a set only when the set has a value in its bucket or
    // the next. Each value is marked over (1 +- 1e-5) of itself, five times the widest tolerance a test uses (2e-6): a
    // float any test would match is always in a marked bucket, so the scan rewrites exactly the same floats (the test
    // acc_scan_prefilter_test compares the two scans bit for bit). Built when a scan first needs it.
    struct Filter {
        static constexpr uint8_t kEntries = 1, kPairs = 2, kEyePairs = 4, kCutPairs = 8, kBuffers = 16;
        std::vector<uint8_t> flags;  // by bucket
        uint8_t off = 0;             // sets holding a value no bucket stands for (not finite): always tested
        bool built = false;
        static uint32_t bucket(uint32_t bits) { return (bits & 0x7fffffffu) >> 15; }
        static uint32_t bucket(float v) {
            uint32_t u;
            std::memcpy(&u, &v, 4);
            return bucket(u);
        }
        // The sets a float with these bits (or this value) may match
        uint8_t may(uint32_t bits) const { return static_cast<uint8_t>(flags[bucket(bits)] | off); }
        uint8_t may(float v) const { return static_cast<uint8_t>(flags[bucket(v)] | off); }
    } filter;
};
extern ValueMap valueMap;
extern uint64_t scanFilterBuilds;
void build_scan_filter(ValueMap& m);
void build_value_map();
int pair_class(float fx, float fy);
bool eye_pair_map(float fx, float fy, double& mx, double& my);
void set_like(float like, double v, float& out);
bool cut_edge_rect(const float* src, size_t i, size_t n, int eye, float* out);
bool map_round_pair(float x, float y, float& ox, float& oy);
bool is_buffer_value(double v);
bool map_value(const std::vector<std::pair<double, double>>& m, double v, double& out, double rel);

// UE's translucency parameters in a two-eye draw (TranslucentBasePass: HZBUvFactorAndInvFactor, then
// PrevScreenPositionScaleBias): the glass's own screen-space reflection marches the HZB and reads last frame's scene
// colour through them. A two-eye draw swapped only its Views, so these stayed the eye's: the focus views' glass marched
// the focus HZB with the eye's UV scale (dark streaks moving with the head, focus only), and in the cut the eyes' glass
// marched the cut's HZB and colour with the full eye's scale (a hard dark band when looking low, both views; stock ACC
// smooth: 2026-11-27, dump 4516's separate translucency composite and the stock capture). The buffer's copy with those
// two vectors through the value map (the current set's: the focus pair's or the cut's). `b` itself when it holds none.
struct PairParams {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, stamp = ~0ull, prevKey = 0;
    bool patched = false;
    std::vector<float> data;  // as converted (dump_dispatch)
};

extern PtrMap<ID3D11Buffer*, PairParams> pairParams[2];
extern unsigned long long pairParamsSwaps[2];
extern bool pairParamsOn;
extern float pairPrev[4];
extern bool pairPrevSet;
uint64_t pair_prev_key();
uint32_t pair_params_inputs();
ID3D11Buffer* pair_params_cb(ID3D11Buffer* b);
ID3D11Buffer* pair_params_cb_of_shadow(ID3D11Buffer* b, Shadow* sh, bool lookedUp, bool* computed);
extern unsigned long long pairHistoryUses;
extern ID3D11Texture2D* pairPostHistory;
extern unsigned long long postHistoryUses;
ID3D11ShaderResourceView* post_history_srv(ID3D11Texture2D* t);
ID3D11ShaderResourceView* pair_history_srv();

// UE's light grid in a parameter buffer (patch_light_grid, below)
struct LightGrid {
    bool found = false;
    uint32_t shift = 0, eye[3] = {}, focus[2] = {};  // cells across the eye and the focus view; depth slices in eye[2]
    uint32_t focusShift = 0;  // the focus view's own cells: 2^focusShift focus pixels
    int blocks = 0;           // ForwardLightData copies patched in the buffer (instanced stereo: the eyes' two)
};

// [experiment] acc_rt_layout_ops (2026-12-02, accfg11): a game buffer's last full scan for an eye, kept by its layout
// (size, eye, value map, cut state, box): a car's buffer changes every frame (its transform), so the ops cache, keyed by
// the contents, missed ~825 times a frame at ~8.7 us each (accfg10). The next scan of that buffer runs again only the
// steps whose window holds a changed float (ScanStep), until it is back on a step of the last scan; the rest of the
// last scan's output stands. The same output as the full scan, bit for bit (acc_layout_ops_test).
struct LayoutScan {
    std::vector<float> src, out;    // the contents last scanned, the scan's output (before the grid's and the fog's)
    std::vector<uint8_t> steps;     // scan_step_byte at each step's first float, 0 at the rest
    std::vector<uint32_t> screens;  // the screen-to-UV rules' first floats
    std::vector<uint32_t> dirty;    // (scratch: the floats changed since)
    int changed = 0;                // the floats the scan changed (as scan_floats returns)
    uint64_t stamp = ~0ull;
    int eye = -9, toClipAt = -1, fromSvAt = -1, rectAt = -1;
    bool cutPhase = false, cutLast = false, valid = false;
    bool lastHit = false;  // acc_rt_layout_fast: this entry answered the last scan of the buffer for this eye
};

struct TwinCb {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, frame = ~0ull;
    uint64_t stamp = ~0ull;  // the value map it was made with (acc_rt_same_frame_exact)
    int eye = -1;            // the eye it was rewritten for (the screen-to-UV rule is the eye's)
    int toClipAt = -1, fromSvAt = -1;  // the draw's own box matrices in it (BoxDraw), as it was rewritten
    int rectAt = -1;                   // and its DrawRectangle's UV rule
    bool rewritten = false;  // false: nothing of the eye's in it (the game's buffer is bound)
    // [experiment] acc_rt_cb_memo, by eye (0, 1, other): the copy made for these contents (generation), this value map
    // (stamp), this ops cache (epoch), this box and the cut's state; bound again without the hash, the ops and the pool
    struct Memo {
        ComPtr<ID3D11Buffer> out;  // the copy (held: it may leave the pool); null when nothing was rewritten
        uint64_t generation = ~0ull, stamp = ~0ull;
        uint64_t key = 0, opsId = 0;  // the ops cache's entry it was made from (its key and number)
        int toClipAt = -1, fromSvAt = -1, rectAt = -1;
        bool cutPhase = false, cutLast = false, rewritten = false, valid = false;
        LightGrid grid;  // the grid it came with (the hit path's cbGrids / drawGrid)
    } memo[3];
    rt::PlainStreak plain[3];  // the skip asked for, counted (rt_cpu.h)
    LayoutScan layout[3];      // by eye (0, 1, other): [experiment] acc_rt_layout_ops
};

extern PtrMap<ID3D11Buffer*, TwinCb> twinCbs;
extern std::vector<float> cbScratch;

// Step 8, CPU (2026-11-16): a parameter buffer's rewrite worked out once per content, eye and value map, then replayed:
// the floats it sets, and where a screen-to-UV rule sits (those follow the box as it moves, so they are made again from
// the eye's remap each time). Run 7 had the per-eye passes at ~25 us a draw, most of it the float-by-float search.
// UE's light grid (ForwardLightData: the lights and reflection captures culled into cells of 2^shift pixels of the
// eye's screen, `depth` slices): a pass reading it with the focus view's pixels needs a grid of the focus view's cells
// (2026-11-23 capture: the eye's 17 x 14 grid read with 25 x 20 cells' worth of focus pixels: blocky, wrong or black
// reflections).
// (struct LightGrid: above TwinCb)
struct RewriteOps {
    std::vector<std::pair<uint32_t, uint32_t>> sets;  // index, the float's new bits
    std::vector<uint32_t> screens;                    // first index of each screen-to-UV rule (4 floats)
    LightGrid grid;                                   // the buffer holds ForwardLightData's grid (patched in `sets`)
    uint64_t lastFrame = 0;                           // last used (acc_rt_cache_age)
    uint64_t id = 0;                                  // its number (rewriteIds): a memo of it holds while it is there
};

extern LightGrid drawGrid;
extern PtrMap<ID3D11Buffer*, LightGrid> cbGrids[2];
extern unsigned gridLogged;
bool patch_light_grid(const std::vector<float>& src, std::vector<float>& f, int e, LightGrid& g);

struct FocusGrid {
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11ShaderResourceView> eyeSrv;  // the game's, kept alive while we read it
    uint32_t cells = 0, stride = 2;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t frame = ~0ull;
};

extern std::unordered_map<ID3D11Resource*, FocusGrid> focusGrids[2];
extern ComPtr<ID3D11ComputeShader> gridCs;
extern ComPtr<ID3D11Buffer> gridParams;
extern unsigned long long gridRemaps;
extern bool gridEveryUse;
extern LightGrid lastGrid;
void swap_light_grid(ID3D11ShaderResourceView* const* srvs, ID3D11ShaderResourceView** out, int n, int e);
extern bool pairGridOn;
extern unsigned long long pairGridSwaps;
ID3D11Buffer* pair_grid_cb(ID3D11Buffer* b, LightGrid* g);

void pair_light_grid(ID3D11Buffer* const* game, ID3D11Buffer** out, int nCb, ID3D11ShaderResourceView* const* srvs,
                     ID3D11ShaderResourceView** srvOut, int nSrv);

extern std::unordered_map<uint64_t, RewriteOps> rewriteCache;

// The rewritten buffers themselves, by content: one already holding it is bound again, nothing uploaded.
struct PooledCb {
    ComPtr<ID3D11Buffer> buffer;
    std::vector<float> data;
    uint64_t lastFrame = 0;  // last bound (acc_rt_cache_age)
};

extern std::unordered_map<uint64_t, PooledCb> cbPool;
extern size_t cbPoolBytes;
extern uint64_t windowRewriteHits, windowRewriteMisses, windowPoolHits, windowPoolUploads;
extern double windowRewriteMs, windowRecordMs, windowExecuteMs;
uint64_t hash_words(const void* data, size_t bytes, uint64_t seed);
void screen_rule(const float* src, size_t i, int eye, float* out);

// A per-eye draw's own matrices composed by the game with the eye's projection and pixels (focus_view.h: UE's deferred
// decals, ACC's AO volumes): a box -> clip in one of the vertex shader's parameter buffers and its inverse through the
// eye's pixels, (SV_Position x, y, depth, 1) -> box, in one of the pixel shader's. Found by content (the pair take each
// other back), so no shader is named. The value map can't make these: each is a product with the eye's projection.
struct BoxDraw {
    ID3D11Buffer* toClip = nullptr;  // not held: the draw's own bindings, for the length of its re-issue
    ID3D11Buffer* fromSv = nullptr;
    int toClipAt = -1, fromSvAt = -1;  // first float of each
    // UE's DrawRectangle in one of the draw's buffers whose UV scale and bias (4 floats at rectAt) are set to rectUv:
    // the eye-size tone mapping pass drawn over the whole eye's screen (reissue_eye_draw).
    ID3D11Buffer* rect = nullptr;
    int rectAt = -1;
    float rectUv[4] = {};
};

extern BoxDraw drawBox;
void set_rect_rule(const float* src, float* dst, int at);
extern unsigned boxLogged;
extern int eyeScreenLogged;
bool find_box_draw(ID3D11Buffer* const* vs, ID3D11Buffer* const* ps, int n, int e, BoxDraw& out);
void apply_box_matrices(const float* src, float* out, int eye, int toClipAt, int fromSvAt);

// The constant buffer a per-eye pass's focus re-issue binds in place of `b`: a View's focus twin, a parameter buffer
// with the eye's geometry mapped to the focus pair's, or `b` itself.
// The eye's View for a pixel shader that works from SV_Position with parameters made for the EYE's screen (UE's
// shadow projection: its screen-to-shadow matrix; 2026-11-15 the garage's shadows lay in the focus box as dark shapes,
// the whole eye's shadow picture shrunk into it). The eye's matrices as they are, and its pixels laid out as the whole
// eye would lie around the focus view in the twins (a rectangle larger than the focus view, its corner outside the
// target): every screen position the shader derives from a focus pixel is then the eye's, and the eye's own
// parameters hold. Rasterising is the vertex shader's, which keeps the focus View.
struct EyeLayoutView {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, frame = ~0ull;
    int eye = -1;
};

extern std::unordered_map<ID3D11Buffer*, EyeLayoutView> eyeLayoutViews;
extern std::vector<float> eyeLayoutScratch;
extern std::unordered_set<ID3D11Resource*> maskTextures;
extern std::unordered_map<ID3D11PixelShader*, ComPtr<ID3D11PixelShader>> eyeMarchPs;
extern unsigned eyeMarchLogged;
extern int leafMipPercent[2];

inline int leaf_class(UINT instances, UINT count, bool pair) {  // indirect draws (count 0): foliage
    return count == 0 || instances > (pair ? 2u : 1u) ? 0 : 1;
}

extern uint64_t maskTexturesFrame;
extern unsigned screenLightLogged;

// The focus views' DLSS below DLAA on the eye-size path (periphery DLAA, or ACC without DLSS upscaling): the scene is
// drawn into twins at the drawn size (focusW x focusH), our DLSS upscales each view to the shown size (outW x outH), and
// ACC's post chain after its own DLSS is drawn again into twins at the shown size. Every twin, View twin, parameter
// rewrite and the value map depend on the size, so the post chain has its own set, swapped in for it ("the post
// phase", from our DLSS run to the frame's end), with focusW x focusH the shown size while it lasts.
struct PhaseSet {
    std::unordered_map<ID3D11Resource*, TwinTexture> twinTextures;
    PtrMap<ID3D11Resource*, int> mipTwinEye;
    std::unordered_map<ID3D11RenderTargetView*, ViewTwin<ID3D11RenderTargetView>> rtvTwins;
    std::unordered_map<ID3D11DepthStencilView*, ViewTwin<ID3D11DepthStencilView>> dsvTwins;
    std::unordered_map<ID3D11ShaderResourceView*, ViewTwin<ID3D11ShaderResourceView>> srvTwins;
    std::unordered_map<ID3D11UnorderedAccessView*, ViewTwin<ID3D11UnorderedAccessView>> uavTwins;
    std::unordered_map<ID3D11Buffer*, TwinView> twinViews;
    std::unordered_map<ID3D11Buffer*, TwinView*> twinViewOf;
    std::unordered_map<ID3D11Buffer*, EyeLayoutView> eyeLayoutViews;
    PtrMap<ID3D11Buffer*, TwinCb> twinCbs;
    ValueMap valueMap;
    int w = 0, h = 0;
};
extern PhaseSet otherPhase;
extern unsigned postPhaseLogged;
void swap_set(PhaseSet& o, bool flush = true);
void swap_phase();

}  // namespace api_focus_impl

}  // namespace acc
