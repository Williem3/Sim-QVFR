// The DLSS views module (src/engine/dlss_views/, dlss_views.h): the types, the state and the helpers its parts share.
// The state is defined in state.cpp, each helper in the part it came with.
#pragma once

#include "../dlss_views.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>

#include "../d3d11_state.h"
#include "../dlss_math.h"
#include "../fsr_upscale.h"
#include "../ngx_dlss.h"
#include "../screen_changes.h"

using Microsoft::WRL::ComPtr;

namespace simqvfr {
namespace dlss_views_impl {

using dlss::M4;
namespace ngx = simqvfr::ngx;

struct Constants {
    float r[16], r2[16], js[4], origin[4], extra[4], t[16], head[4], boxMin[4], boxMax[4];
    float inv[16], before[16], objects[4];  // moving objects (DlssPass::objectSlots)
    float band[4];  // a band of the view's rows: its top, the view's height (0: none), its move since the frame before
};

// The car's box for a view this frame (dlss_math.h in_car_box): off without the eye's pose.
struct CarTest {
    bool on = false;
    M4 clipToTracking = dlss::identity();
    double head[3] = {};
};

struct Jitter {
    bool on = false;
    double sx = 0, sy = 0;  // pixels the image moves (x right, y down)
    double cx = 0, cy = 0;  // the clip shift for it
};

struct Slot {  // a view: eye 0, eye 1, focus 0, focus 1; focus 0 and 1 over a band of their rows (DlssPass::focusBandTop)
    unsigned width = 0, height = 0;        // what it's drawn at (its inputs)
    unsigned outWidth = 0, outHeight = 0;  // what DLSS makes of it (the same: DLAA)
    int preset = 0;                        // NGX's render preset it was made with (DlssRun::preset, eyePreset)
    bool inverted = false;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ngx::Feature* feature = nullptr;
    fsr::View* fsrView = nullptr;  // AMD FSR's context instead (DlssRun::upscaler): its shared textures are depth,
                                   // vectors, output and colourIn
    int backend = -1;              // the upscaler it was made by (State::backend)
    bool plain = false;            // made for frame generation's vectors alone (DlssRun::framegenVectors, DLSS off)
    // Its depth and vectors at 1/half of the view each way (2: half size, vectors only without the optical flow, which
    // reads them at the view's size); their texture size.
    unsigned half = 1, texW = 0, texH = 0;
    // Frame generation's vectors (eyes only): the vectors less the head's motion, and the frame they were made in.
    ComPtr<ID3D11Texture2D> fgVectors;
    ComPtr<ID3D11RenderTargetView> fgVectorsRtv;
    ComPtr<ID3D11ShaderResourceView> fgVectorsSrv;
    unsigned long long fgFrame = 0;
    double fgDepthTerms[2] = {};
    bool fgHead = false;
    float fgJitter[2] = {};  // the jitter its depth and vectors were drawn at, texels (FramegenVectors::jitter)
    bool infinite = false;         // FSR: made for an infinite far plane
    ComPtr<ID3D11Texture2D> colourIn;  // FSR: the view's colour copied in (FSR reads no sub-rectangle of the scene)
    ComPtr<ID3D11Texture2D> reactive;  // FSR: its reactive mask, copied in from the pass's (DlssRun::fsrReactive)
    bool refused = false;  // the feature couldn't be made at this size
    ComPtr<ID3D11Texture2D> depth, vectors, output, colour[2], depthBefore;
    ComPtr<ID3D11RenderTargetView> depthRtv, vectorsRtv;
    ComPtr<ID3D11ShaderResourceView> depthSrv, colourSrv[2], depthBeforeSrv;
    ComPtr<ID3D11ShaderResourceView> vectorsSrv;  // DLSS-NR's guide (nr_views.h)
    int colourAt = 0;
    unsigned long long colourFrame[2] = {}, depthBeforeFrame = 0;
    M4 beforeUnjittered[2] = {dlss::identity(), dlss::identity()};  // through the world's view; through the head's
    double beforeShift[2] = {};  // the frame before's clip shift as rendered (its jitter): where its colour sits
    unsigned long long beforeFrame = 0;
    bool haveBefore = false;
    unsigned beforeBandTop = 0;  // a band's top row in the frame before (its vectors carry the move)
    // Bright lights (DlssRun::lightGlow kLightGlowBrightLights, keep_highlights): the view as drawn (w x h), the
    // upscaler's output read (hlOutputSrv, on `output`: under AMD FSR a view of its shared texture, let go of with the
    // view's FSR context, release_slot) and the two merged (ow x oh), made for this size, format and output; made only
    // while Bright lights is chosen (release_highlights).
    ComPtr<ID3D11Texture2D> hlDrawn, hlMerged;
    ComPtr<ID3D11ShaderResourceView> hlDrawnSrv, hlOutputSrv;
    ComPtr<ID3D11RenderTargetView> hlMergedRtv;
    unsigned hlSize[4] = {};
    DXGI_FORMAT hlFormat = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* hlFor = nullptr;  // the output hlOutputSrv views (raw, compared only)
    bool hlRefused = false;
    // The lights' glow (DlssRun::lightGlow, glowTrailCycle; ensure_glow_study): the view as drawn (w x h), the
    // knee's input (w x h) and output (ow x oh), the mask (w x h, R8) and the car coverage, now and the frame before.
    ComPtr<ID3D11Texture2D> gtDrawn, gtKneeIn, gtKneeOut, gtMask, gtCover[2];
    ComPtr<ID3D11ShaderResourceView> gtDrawnSrv, gtOutputSrv, gtKneeOutSrv, gtMaskSrv, gtCoverSrv[2];
    ComPtr<ID3D11RenderTargetView> gtKneeInRtv, gtKneeOutRtv, gtMaskRtv, gtCoverRtv[2];
    unsigned gtSize[4] = {};
    DXGI_FORMAT gtFormat = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* gtFor = nullptr;
    bool gtRefused = false;
    int gtCoverAt = 0;  // the coverage written last
    unsigned long long gtCoverFrame = 0;
    unsigned long long runs = 0;  // frames this view went through DLAA at this size
    // A live size change waiting to settle (ensure): the size asked and since when (GetTickCount64), and whether this
    // frame's view was left as drawn for it (not a failure).
    unsigned waitW = 0, waitH = 0, waitOW = 0, waitOH = 0;
    unsigned long long waitSince = 0;
    bool waiting = false;
};

// A view's feature is made again for a new size only once that size has held this long. Making one takes 40-250 ms on
// the game's render thread (LMU, 2000-2600 px focus views), and every step of the headset menu's Focus
// density or size made both focus views' again: a 80-330 ms freeze per press, more with a key held. Settled, a run of
// steps costs one. Until then the view shows as drawn (no DLAA for that moment; super resolution: stretched).
constexpr unsigned long long kResizeSettleMs = 500;
// One eye's passes in a row without the game's matrices before DLSS is off for the session (two seconds at 90 Hz;
// the other eye's passes don't reset it): one without them is left as drawn.
constexpr unsigned kMatricesMissingLimit = 180;

// The glow trail's study: the words of a view's measure (kTrailMeasureShader), the meter's staging copies.
constexpr int kGtWords = 8;
constexpr int kGtMeterReads = 4;

struct State {
    DlssRun cfg;
    bool off = false;  // gave up for the session (the log says why)
    bool ready = false;
    unsigned long long frame = 1;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> vectorsMs, vectorsSs, check, stretch, bandOutside;
    ComPtr<ID3D11PixelShader> checkVec;  // the gate over vectors the game's side gave (DlssPass::vectorsScene)
    ComPtr<ID3D11PixelShader> framegenVectors;  // kFramegenVectorsShader
    // DlssRun::framegenVectors with DLSS off: the eyes run for their vectors alone; the player's jitter, kept for DLSS.
    bool vectorsOnly = false;
    bool jitterAsked = true;
    unsigned plainLogged[2][2] = {};    // the size each eye's vectors-only slot was last logged at
    unsigned long long plainMade = 0;   // vectors-only slots made since the last line (a size change: one per eye)
    unsigned long long plainPasses = 0; // vectors-only eye passes since the last line
    // Views evaluated at a lowered exposure (the lights' glow) since the last line, and since the module started.
    unsigned long long glowViews = 0, glowViewsTotal = 0;
    bool glowFsrSaid = false;  // the glow asked for while FSR runs the views (not under FSR), said once
    // Bright lights (keep_highlights): its shader (made at its first use, kept to the end), and the views merged since
    // the last line and since the module started.
    ComPtr<ID3D11PixelShader> highlights;
    bool highlightsRefused = false;
    unsigned long long brightViews = 0, brightViewsTotal = 0;
    // The glow trail's study (glow_study_ready): its shaders (made at first use), the measure's sums (four words per
    // view), read back through three staging copies a window (90 frames) apart; per step the session's totals.
    ComPtr<ID3D11PixelShader> knee, trailMaskMs, trailMaskSs, trailMeasure, sceneMeter;
    bool gtShadersTried = false, gtShadersOk = false;
    ComPtr<ID3D11Buffer> gtSums, gtSumsRead[3];
    ComPtr<ID3D11UnorderedAccessView> gtSumsUav;
    int gtReadStep[3] = {-1, -1, -1};  // the step each staging copy's window ran
    bool gtReadPending[3] = {};
    unsigned long long gtReadViews[3] = {};  // the views measured in each copy's window
    unsigned gtWindow = 0;
    int gtLastStep = -1;
    unsigned long long gtStepTexels[5] = {}, gtStepError[5] = {}, gtStepOff[5] = {}, gtStepViews[5] = {};
    unsigned long long gtWindowViews = 0;  // views measured in the current window
    int gtWindowStep = -1;                 // the step its frames ran
    // The cycle's frames counted (those a view went through the study: on track) and whether this one did.
    unsigned long long gtStudyFrames = 0;
    bool gtFrameRan = false;
    // The meter (kSceneMeterShader): the eyes' mean log2 luminance as drawn, read back three frames on, smoothed.
    ComPtr<ID3D11Buffer> gtMeter, gtMeterRead[kGtMeterReads];
    ComPtr<ID3D11UnorderedAccessView> gtMeterUav;
    bool gtMeterPending[kGtMeterReads] = {};
    unsigned gtMeterAt = 0;
    bool gtMeterHave = false;
    double gtLogMean = 0;
    // The current window's frames: their brightness, DLSS exposure and knee (log2 sums); each copy's; per step.
    double gtWindowLogMean = 0, gtWindowScale = 0, gtWindowKnee = 0;
    unsigned long long gtWindowFrames = 0;
    double gtReadLogMean[3] = {}, gtReadScale[3] = {}, gtReadKnee[3] = {};
    // The bloom measure (the eyes' light above highlightFloor, per frame through the meter's words 2, 3): the drawn
    // light kept after the upscaler (output / drawn) and its frame-to-frame change (over its mean), summed per window.
    double gtWindowBloomDrawn = 0, gtWindowBloomFinal = 0, gtWindowBloomChange = 0, gtLastBloomFinal = -1;
    unsigned long long gtWindowBloomFrames = 0;
    double gtReadBloomKept[3] = {}, gtReadBloomChange[3] = {};
    double gtStepBloomKept[5] = {}, gtStepBloomChange[5] = {};
    unsigned long long gtStepBloomWindows[5] = {};
    unsigned long long gtStepCar[5] = {}, gtStepCarError[5] = {}, gtStepWindows[5] = {};
    double gtStepLogMean[5] = {};
    // The vectors with our single-sample depth copy beside multisample object slots; the copy's and the measurement's.
    ComPtr<ID3D11PixelShader> vectorsCopyMs, depthCopyMs, depthCopySs, measureMs, measureSs, keepFarMs, keepFarSs;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11SamplerState> linearClamp;
    ComPtr<ID3D11Texture2D> checkTarget[4], checkRead[4];
    ComPtr<ID3D11RenderTargetView> checkRtv[4];
    // The scene's depth target as a shader resource.
    ID3D11Resource* depthFor = nullptr;
    ComPtr<ID3D11ShaderResourceView> depthSrv;
    bool depthMs = false, depthRefusedLogged = false;
    // What this pass's vectors read as the depth (run_view): the depth target's view, or the copy made before the
    // transparents (dlss_depth_copy_list), single-sample.
    ID3D11ShaderResourceView* depthIn = nullptr;
    bool depthInMs = false;
    // The scene's depth as it stood before the transparents that write depth (dlss_depth_copy_list): our copy (the
    // depth target's size, R32 float), the depth target it copies (raw, compared only) and the list that makes it.
    struct DepthCopy {
        ComPtr<ID3D11DeviceContext> deferred;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11ShaderResourceView> srv;
        unsigned texW = 0, texH = 0;
        ComPtr<ID3D11CommandList> list;
        ID3D11Resource* source = nullptr;  // the list's depth target
        unsigned w = 0, h = 0;             // the part it copies (from the top-left)
        bool ms = false;
        bool refusedLogged = false;
        // The measurement (DlssRun::depthMeasure): every 8th texel, before and after, read back a frame or more later.
        ComPtr<ID3D11Texture2D> grid, gridRead[2];
        ComPtr<ID3D11RenderTargetView> gridRtv;
        unsigned gridW = 0, gridH = 0;
        struct Taken {
            bool pending = false;
            int eye = 0;
            unsigned long long frame = 0;
            unsigned eyeW = 0, eyeH = 0, focusW = 0, focusH = 0;  // the regions (the focus view right of the eye)
            double terms[2] = {};                                 // depth = [0] + [1] / distance
            double nearM = 0;                                     // DlssRun::depthCopyNear then
        } taken[2];
        unsigned long long nextFrame = 300;
        int nextEye = 0;
        unsigned long long used = 0, measured = 0;  // passes whose vectors read the copy; only measured it
    } copy;
    Slot slots[6];
    int createFailures = 0;
    bool firstLogged = false;
    bool dllNamed = false;  // the nvngx_dlss.dll NGX loaded has been logged
    // Super resolution on the focus views (DlssRun::focusScale): off for the session once NGX refuses a feature for it.
    bool focusSrOff = false;
    unsigned phases = dlss::kJitterPhases;  // the jitter sequence's length (longer for a smaller render)
    // The stretch for a focus view DLSS didn't upscale (stretch_focus): its render and its region, at these sizes.
    ComPtr<ID3D11Texture2D> stretchIn, stretchOut;
    ComPtr<ID3D11ShaderResourceView> stretchSrv;
    ComPtr<ID3D11RenderTargetView> stretchRtv;
    unsigned stretchSize[4] = {};
    DXGI_FORMAT stretchFormat = DXGI_FORMAT_UNKNOWN;
    bool stretchRefusedLogged = false;
    // A focus view's rows outside its DLAA band (band_outside): the eye's region under it copied in, the rows drawn
    // into the focus view's size, copied back; at these sizes. Since the last log line: bands run, their rows' share.
    ComPtr<ID3D11Texture2D> bandIn, bandOut;
    ComPtr<ID3D11ShaderResourceView> bandSrv;
    ComPtr<ID3D11RenderTargetView> bandRtv;
    unsigned bandSize[4] = {};
    DXGI_FORMAT bandFormat = DXGI_FORMAT_UNKNOWN;
    bool bandRefusedLogged = false;
    unsigned long long bands = 0, bandFallbacks = 0, bandDirect = 0, composed = 0;
    ComPtr<ID3D11BlendState> bandBlend;    // the eye's colour by its share (alpha), the target's alpha kept
    ID3D11Resource* bandScene = nullptr;   // the scene texture bandSceneRtv views (raw, compared only)
    ComPtr<ID3D11RenderTargetView> bandSceneRtv;
    double bandShare = 0;
    // Jitter (the mutex: xrLocateViews may run on another thread than the passes).
    std::mutex mutex;
    unsigned phase = 0;
    bool lastFrameOk = false;       // both eyes were evaluated in the frame before: jitter may go on
    unsigned eyeW[2] = {}, eyeH[2] = {};
    Jitter eye[2], focus[2];
    XrPosef pose[2] = {};  // the eyes' poses as last located (the tracking space)
    bool poseValid[2] = {};
    // Does the located FOV's shift reach the game's projection, and with which sign? Per axis, over the first frames
    // with jitter: the projection's third-row step against the step asked for.
    double signSame[2] = {}, signOpposite[2] = {}, signMoved[2] = {};
    double lastThird[2][2] = {}, lastAsked[2][2] = {};
    bool haveThird[2] = {};
    int signSamples = 0;
    bool signDecided = false, jitterDead = false;
    int sign[2] = {1, 1};
    // This frame, and since the last log line.
    bool evaluated[2] = {};
    // Each eye's focus view processed this frame, and in the frame before (its jitter may go on).
    bool focusEvaluated[2] = {}, focusOk[2] = {};
    int jitterHeldLogged = 0;  // "no jitter until it is processed" lines so far (a few)
    bool jitterHeld = false;   // in a stretch of frames with a view failing (logged at its start)
    unsigned long long failuresAtFrameEnd = 0;  // `failures` at the last frame end: a frame's own failures
    unsigned long long resizeWaitsAtFrameEnd = 0;  // `resizeWaits` likewise: a view left as drawn holds the jitter too
    unsigned long long evaluations = 0, failures = 0, recreated = 0, jitteredFrames = 0, statsFrame = 0, stretched = 0;
    unsigned long long resizeWaits = 0;  // views left as drawn while a new size settled (ensure, kResizeSettleMs)
    unsigned long long resizedFrame = 0;  // the frame a view's feature was last made again for a new size: one a frame
    unsigned long long objectViews = 0;  // views whose vectors took moving objects' motion (DlssPass::objectSlots)
    // Screens' change marks (DlssPass::objectMarkBit): the pass, the views it ran on since the last line, said once.
    ScreenMarkVectors marks;
    ComPtr<ID3D11Texture2D> marksTrue[8];  // per view, its true vectors for DLSS-NR after the upscaler
    unsigned marksTrueFailed[8][2] = {};   // the size that copy couldn't be made at (said once)
    unsigned long long markViews = 0;
    bool marksSaid = false, marksFsrSaid = false;
    unsigned long long evaluationsTotal = 0, stretchedTotal = 0;
    PassMatricesFn matrices = nullptr;  // the game's (dlss_set_matrices)
    unsigned matricesMissing[2] = {};   // per eye, its passes in a row given none (kMatricesMissingLimit: off)
    // The player's latest change (dlss_live; under the mutex), taken at the next frame end.
    bool livePending = false;
    DlssLive live;
    std::chrono::steady_clock::time_point liveAt;  // the last dlss_live
    unsigned liveChanges = 0;                      // dlss_live calls since the last apply
    // The upscaler running the views (DlssRun::upscaler as resolved for the GPU): 0 NGX, 1 AMD FSR; -1 none started.
    int backend = -1;
    unsigned vendor = 0;  // the game's adapter's PCI vendor id
    // FSR's camera inputs: the time between frames, the far plane's kind (made into its contexts).
    double frameMs = 11.1;
    std::chrono::steady_clock::time_point lastFrameEnd{};
    bool cameraInfinite = false;
    bool fsrProviderNamed = false;
    bool ngxRefused = false;  // NGX didn't start on this device: FSR in its place (fsrWhereNoDlss)
};
extern State d;

// The camera AMD FSR takes per view (NGX takes none of it).
struct Camera {
    float nearM = 0.1f, farM = 10000.0f, fovY = 1.5f;
};

// ---- state.cpp ----

const char* log_tag();
void say(const char* format, ...);
void give_up(const char* why);
ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* profile, const D3D_SHADER_MACRO* macros);

// ---- slots.cpp ----

bool initialize(ID3D11DeviceContext* context);
bool depth_view(ID3D11DepthStencilView* dsv, unsigned& width, unsigned& height);
bool make(ComPtr<ID3D11Texture2D>& texture, unsigned w, unsigned h, DXGI_FORMAT format, UINT bind);
int wanted_backend();
extern std::atomic<int> badge;
const char* backend_name(int backend);
void release_highlights(Slot& s);
void release_slot(Slot& s);
bool start_backend();
bool ensure(ID3D11DeviceContext* context, Slot& s, int index, unsigned w, unsigned h, unsigned ow, unsigned oh,
            DXGI_FORMAT format, bool inverted);

// ---- run_view.cpp ----

void note_projection(int eye, const M4& projection, const Jitter& asked);
d3d11_state::Spec full_state();
void draw_triangle(ID3D11DeviceContext* context, ID3D11PixelShader* ps, unsigned w, unsigned h);
bool run_view(ID3D11DeviceContext* context, ID3D11Resource* resolved, DXGI_FORMAT format, int index, unsigned x, unsigned y,
              unsigned w, unsigned h, unsigned ow, unsigned oh, const M4 rendered[2], const M4 unjittered[2],
              const Jitter& jitter, double shiftX, double shiftY, bool inverted, const double depthTerms[2], CarTest car,
              const DlssPass& pass, const Camera& camera, unsigned bandHeightOfView = 0,
              const float* flowRemap = nullptr);
void stretch_focus(ID3D11DeviceContext* context, ID3D11Resource* resolved, unsigned x, unsigned w, unsigned h, unsigned ow,
                   unsigned oh);
bool band_outside(ID3D11DeviceContext* context, ID3D11Resource* resolved, DXGI_FORMAT format, unsigned eyeW, unsigned eyeH,
                  unsigned x, unsigned fw, unsigned fh, unsigned top, unsigned bandH, const double remap[4],
                  const DlssPass& pass);

// ---- glow.cpp ----

// What this frame's views go through: DLSS's exposure scale, the knee (method 1) or none (0), the cycle's step (-1: no
// cycle), and whether the meter runs (Low / High: the scene's brightness decides).
struct GlowStep {
    double scale = 1;
    int method = 0;
    double knee = 1e6;
    int step = -1;
    bool meter = false;
};
bool keep_highlights(ID3D11DeviceContext* context, Slot& s, ID3D11Resource* resolved, DXGI_FORMAT format, unsigned x,
                     unsigned y, unsigned w, unsigned h, unsigned ow, unsigned oh);
GlowStep glow_step();
bool glow_study_ready();
bool ensure_glow_study(Slot& s, unsigned w, unsigned h, unsigned ow, unsigned oh, DXGI_FORMAT format);
void glow_pass(ID3D11DeviceContext* context, ID3D11PixelShader* ps, UINT nRtv, ID3D11RenderTargetView* const* rtvs,
               UINT nSrv, ID3D11ShaderResourceView* const* srvs, float e0, float e1, float e2, unsigned x, unsigned y,
               unsigned w, unsigned h, ID3D11UnorderedAccessView* uav = nullptr,
               ID3D11UnorderedAccessView* uav2 = nullptr);
extern std::mutex gtLabelMutex;
extern unsigned gtLabelSeq;
extern std::wstring gtLabelTitle, gtLabelLine;
void glow_study_frame_end(ID3D11DeviceContext* context);

// ---- depth_measure.cpp ----

void measure_depth(ID3D11DeviceContext* context, int eye, unsigned eyeW, unsigned eyeH, unsigned focusW, unsigned focusH,
                   const double terms[2]);
void read_depth_measure(ID3D11DeviceContext* context);

}  // namespace dlss_views_impl

// The parts were one file's anonymous namespace; the public calls (simqvfr) use them as before.
using namespace dlss_views_impl;

}  // namespace simqvfr
