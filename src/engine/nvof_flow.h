// NVIDIA's optical flow engine (NVOFA, through the Optical Flow SDK's D3D11 interface) for DLSS's motion vectors, beside
// the reprojection of depth (dlss_views.h). An experiment: [experiment] lmu_dlss_flow.
//
// What it is for. The vectors dlss_views/ draws are already the GPU's work: one full-screen pass reprojects each
// pixel's depth through this frame's and the last frame's view x projection. That is exact for whatever stands still in
// the world and for the cockpit (the head's motion), and costs next to nothing on the CPU. What it can't see is what moves
// on its own: the other cars. LMU's "Other cars' motion" (games/lmu/car_motion.h) gets theirs from each car part's world
// matrix, read in hooks on the game's per-draw calls (Map, Unmap, IASet*, Draw*: ~7,000 a frame on track): about 0.5 ms
// of the render thread's CPU in a full field, and 0.2-0.5 ms of GPU for the slot targets. The flow takes their place:
// the GPU's optical flow engine (a unit of its own beside the 3D engine) compares this frame's image with the last
// frame's and finds where each 4x4 block came from; where that disagrees with the reprojection beyond the cockpit,
// something moved on its own, and its vector is the flow's. No per-draw hooks, so the CPU's share goes.
//
// Modes (Config::mode):
//   1 hybrid: the reprojection everywhere, the flow where it disagrees (other cars, and anything else that moves on its
//     own: flags, a marshal's arm). The reprojection's vectors are the flow's external hints, so NVOFA searches around
//     them and agrees with them where they hold.
//   2 flow alone: every vector the flow's (a comparison: the screen-space flow's own artefacts, blocky edges, wrong
//     vectors on flat colour, the sky and the glass).
//
// Costs, as NVIDIA's application note gives them (1080p, 4x4 grid; FAST, MEDIUM, SLOW): Ada about 0.8, 1.0, 1.9 ms;
// Ampere 1.6, 2.5, 5 ms; Turing 1.3, 2.1, 4.4 ms. A VR eye is 4-8 times 1080p, so the flow's input is the view at half
// its size each way by default (Config::downscale 2: a quarter of the pixels, 8x8 view pixels a vector), and only the
// eyes get a flow of their own: the focus views take their eye's through the clip remap. The engine runs beside the 3D
// engine, but DLSS waits for the vectors in the same pass, so its time is on the GPU's critical path (the log's line
// every 900 frames gives what it cost).
//
// Blackwell (RTX 50): NVIDIA's DLSS 4 frame generation moved off the optical flow engine, and the SDK's notes list
// Turing, Ampere and Ada only, but an RTX 5090 (driver API 5.0) runs it: 961x393 per eye, grid 4, fast, 0.03-0.14 ms of
// GPU an eye flow. If NVOFA refuses a device, the log says so and the vectors stay the reprojection's.
//
// Needs a build with the Optical Flow SDK's headers (CMake: NVOF_SDK_DIR, nvOpticalFlowCommon.h and
// nvOpticalFlowD3D11.h); the runtime is the driver's nvofapi64.dll. Without the SDK, wanted() is false and nothing runs.
#pragma once

#include <dxgiformat.h>

struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace simqvfr::flow {

struct Config {
    const char* tag = "dlss flow";
    int mode = 0;               // 0 off, 1 hybrid, 2 the flow alone
    int downscale = 2;          // the flow's input at 1/n of the view each way: 1, 2 or 4
    int perf = 2;               // NVOFA's preset: 0 slow (best), 1 medium, 2 fast
    int grid = 4;               // its output grid: 4 (every NVOFA), 2 or 1 (Ampere and later; dearer)
    bool hints = true;          // the reprojection given to NVOFA as its external hints
    double nearM = 2.5;         // hybrid: nearer than this, the reprojection (the cockpit, the player's own car)
    double farM = 1000.0;       // hybrid: farther than this (the sky), the reprojection
    double thresholdPx = 1.5;   // hybrid: the flow where it differs from the reprojection by more than this, in view
                                // pixels (and by more than 10% of the reprojection's length)
    int maxCost = 160;          // hybrid: a block whose matching cost (0-255; Ampere and later) is above this keeps the
                                // reprojection; 255: no test
    // What NvOFExecute's CPU time is (a diagnostic, LMU: [experiment] lmu_dlss_flow_diag=1): 900-frame blocks in turn
    // with and without a Flush of our context right before the call, each timed on its own, wall time against the
    // thread's own CPU cycles (working or spinning: near 100%; asleep, waiting: near 0), and an event query ended just
    // before the call looked at (without a flush) before and right after it (the GPU caught up with our work by then:
    // the call waited for it). One line every 900 frames.
    bool diag = false;
};

void configure(const Config& c);
bool built_in();
bool wanted();  // mode on, and not given up for the session
int mode();

// The start of an eye pass: its flow not yet made this frame (the focus views take it only once the eye has).
void begin_pass(int eye);

// Eye `eye`'s flow this frame, from its region of the scene against the last frame's, its reprojected vectors as the
// hints. After the vectors are drawn, before merge. Under the caller's state guard (it draws and binds on `context`).
// False: none this frame (the first frame, no history, or a failure the log names); merge then leaves the vectors.
struct EyeFrame {
    int eye = 0;
    ID3D11Resource* scene = nullptr;  // the resolved scene, the eye at (x, y)
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    unsigned x = 0, y = 0, w = 0, h = 0;
    ID3D11ShaderResourceView* vectors = nullptr;  // R16G16 float, view pixels, where it was minus where it is (unjittered)
    // Where the jitter put the image, in pixels (x right, y down): this frame, and the frame before.
    double jitterNow[2] = {}, jitterBefore[2] = {};
    bool history = false;  // the frame before was this eye's last frame (else NVOFA's temporal hints start over)
};
bool run_eye(ID3D11DeviceContext* context, const EyeFrame& f);

// A view's vectors (an eye's, or a focus view's through its remap) merged with its eye's flow this frame, in place.
struct Merge {
    int index = 0;  // the view's slot (dlss_views/: 0-1 the eyes, 2-3 the focus views, 4-5 their bands)
    int eye = 0;
    ID3D11Texture2D* vectors = nullptr;
    ID3D11ShaderResourceView* vectorsSrv = nullptr;
    ID3D11ShaderResourceView* depth = nullptr;  // the view's depth, single-sample R32 (dlss_views/run_view.cpp's
                                                // own copy)
    unsigned w = 0, h = 0;
    unsigned bandTop = 0, viewHeight = 0;  // a band of the view's rows: its top, the whole view's height (0: none)
    float bandMove = 0;  // the band's move since the frame before, in rows (its vectors' y carries it, as the reprojection's)
    double remap[4] = {1, 0, 1, 0};  // the view's clip from its eye's: x = a x_eye + b, y = c y_eye + d (an eye: 1 0 1 0)
    unsigned viewWidth = 0;          // the view's whole width in pixels (0: w)
    double depthTerms[2] = {};       // depth = [0] + [1] / distance
    // Hybrid's test of what stood still: the view's reprojection into the frame before (row-major, row vectors: this
    // frame's clip as rendered -> the frame before's without its jitter), the frame before's clip shift, and its depth
    // (the view's own texels, single-sample R32; null: no test, the flow wherever it disagrees).
    float reprojection[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    double beforeShift[2] = {};
    ID3D11ShaderResourceView* depthBefore = nullptr;
};
bool merge(ID3D11DeviceContext* context, const Merge& m);

// The log's line (every 900 frames): eye flows made, views merged, failures, and what the flow cost (CPU, GPU).
void frame_end(unsigned long long frame);
// Every session and texture let go of (made again at the next pass); the device's too at shutdown.
void release_views();
void shutdown();

}  // namespace simqvfr::flow
