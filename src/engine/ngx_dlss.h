// DLSS called by us through NVIDIA's NGX on a game's D3D11 device, for a game that ships no DLSS of its own
// (docs/recon-lmu.md "DLSS for LMU at the API level"): a view's image anti-aliased at its own size (DLAA), or upscaled
// from a smaller render (super resolution), from its colour, depth and motion vectors. Built only where CMake's
// NGX_SDK_DIR names NVIDIA's NGX SDK (the SDK is not in this repository); elsewhere every call answers that it is
// unavailable. tests/ngx_dlss_check.cpp is the standalone hardware check of the same calls.
#pragma once

#include <string>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;

namespace simqvfr::ngx {

// This build has the NGX SDK linked in.
bool built_in();
// NGX started on `device` with a project id of ours, nvngx_dlss.dll looked for in `dllFolder` (the player's choice,
// may be empty), then in Sim-QVFR's own folder (beside the layer: the one its releases include), then beside the game's
// exe; NGX's own files in `dataFolder`. False with the reason in `why` (not built in, no RTX GPU, no DLL, an old
// driver). Once per process until shutdown(): a second call answers as the first did, whatever device it names (the
// state is not per device). Callers start it on one device a session and shut it down with that session
// (dlss_views/dlss_views.cpp: dlss_shutdown at the session's end, before any other device can reach start()).
bool start(ID3D11Device* device, const wchar_t* dllFolder, const wchar_t* dataFolder, std::string& why);

struct Feature;
// A DLSS feature for a view rendered at up to renderWidth x renderHeight and shown at outputWidth x outputHeight: DLAA
// when they are the same, else super resolution (its quality mode the nearest to the ratio: quality 67% and anything
// above it, as NGX has no ultra quality mode for it; balanced 58%, performance 50%, ultra performance 33%; any ratio
// between works, the mode only names it). HDR
// colour in, NGX's own exposure, motion vectors at the render size. `preset`: NGX's render preset number for whichever
// mode (0: its default). Null with NGX's result in `result`.
Feature* create(ID3D11DeviceContext* context, unsigned renderWidth, unsigned renderHeight, unsigned outputWidth,
                unsigned outputHeight, bool depthInverted, int preset, unsigned& result,
                bool hdr = true);  // false: an image already in 0..1 (no HDR flag, no auto exposure)
void release(Feature* feature);
// The nvngx_dlss.dll NGX loaded into this process (its full path), empty while none is.
std::wstring loaded_dll();

struct Evaluation {
    ID3D11Resource* colour = nullptr;   // the view at (colourX, colourY) of this texture, width x height
    unsigned colourX = 0, colourY = 0;
    ID3D11Resource* depth = nullptr;    // the view's own, width x height (R32F)
    ID3D11Resource* vectors = nullptr;  // the view's own, width x height (RG16F): to where the pixel was, in pixels
    ID3D11Resource* output = nullptr;   // the view's own, at the feature's output size
    unsigned width = 0, height = 0;     // this frame's render size (at most the feature's)
    float jitterX = 0, jitterY = 0;     // this frame's projection jitter, in render pixels
    bool reset = false;                 // no history (the first frame, a cut)
    // DLSS's auto exposure times this (NGX's InExposureScale): DLSS tonemaps by its exposure before it filters, and a
    // light far brighter than the scene around it saturates there and is filtered away (the lights' glow:
    // engine/dlss_views.h DlssRun::lightGlow). 1: DLSS's own.
    float exposureScale = 1;
    // NGX's bias-current-colour mask (null: none): an R8 texture, this view at (maskX, maskY), 1 where history should
    // count for little (the SCS games: where their own TAA drops its history).
    ID3D11Resource* biasMask = nullptr;
    unsigned maskX = 0, maskY = 0;
};
bool evaluate(ID3D11DeviceContext* context, Feature* feature, const Evaluation& e, unsigned& result);
// Every feature must be released first.
void shutdown(ID3D11Device* device);

// Tests: create() refuses a feature rendered `renderWidth` wide, with `preset` (-1: any), as a DLL without that preset
// or NGX out of memory would (NGX itself refuses no preset number: it falls back to its default). 0 wide: none refused.
void refuse_for_tests(unsigned renderWidth, int preset);
// Tests: start() answers false at once ("refused for a test") without touching NGX, while set (false: as always); and
// how many times shutdown() was called in this process (counted in every build; nothing else changes).
void refuse_start_for_tests(bool refuse);
// Tests on a WARP device: NGX replaced by a fake while `hook` is set (null: the real one again): start() succeeds,
// create() makes a feature without NGX, evaluate() hands its evaluation to `hook` (what DLSS would read) and succeeds.
using EvaluateHookForTests = void (*)(ID3D11DeviceContext* context, const Evaluation& e);
void fake_for_tests(EvaluateHookForTests hook);
unsigned shutdown_calls();

}  // namespace simqvfr::ngx
