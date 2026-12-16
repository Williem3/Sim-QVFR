// The upscaler service, a host service for every mod (mod_api.h SqvfrHost::upscale_*): a view's colour, depth, motion
// vectors and jitter run through NVIDIA DLSS (ngx_dlss.h) or AMD FSR (fsr_upscale.h) by the player's [dlss] settings.
// Its own unit on purpose: the DLSS views module (dlss_views.h) keeps its games' per-game work as it is; only the thin
// NGX and FSR layers and the jitter maths (dlss_math.h) are shared. Nothing of one game's tuning lives here.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "../mod_api/mod_api.h"
#include "dlss_settings.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11Texture2D;

namespace simqvfr::upscale {

// The SqvfrHost entries for the mod `modId` (its log lines' name; empty: "a mod"). `ini`: the launch's ini, read for
// [dlss] at the start. Nothing thrown.
int32_t start(const char* modId, const wchar_t* ini, void* device, const SqvfrUpscaleStart* in);
int32_t state(SqvfrUpscaleState* inout);
int32_t jitter(SqvfrUpscaleJitter* inout);
int32_t evaluate(const char* modId, void* context, const SqvfrUpscaleView* in);
void stop(const char* modId, void* context);

// The player's [dlss] settings changed (the headset menu, the ini), any thread: taken at a frame boundary once they
// have held 500 ms (texture sharpening at the next boundary: no feature is made again for it).
void settings_changed(const DlssSettings& settings);
// The core's xrEndFrame: the frame boundary (the jitter's phase, live settings, a view's consecutive frames).
void frame_ended();
// The session's end: everything let go as upscale_stop does, the counters logged.
void session_ended();
// [experiment] upscale_service_log=1: a line every 90 evaluations per view (off by default).
void set_verbose(bool on);

// The upscaler for these conditions, and why (one line of the start's log): SQVFR_UPSCALE_DLSS, _FSR, or _NONE when
// neither can run. `vendor` the GPU's PCI vendor id (0 unknown), `ngxFailed` NGX refused to start on this device.
int choose(int upscalerSetting, unsigned vendor, bool ngxBuilt, bool fsrBuilt, bool ngxFailed,
           const std::string& ngxWhy, std::string& why);
// A depth convention from depth = a + b / distance: reversed (1 near), infinite far plane, the planes in metres. False:
// terms that make no projection (b 0, not finite).
bool depth_convention(const double terms[2], bool& reversed, bool& infinite, double& nearM, double& farM);

// ---- For the tests (tests/upscale_service_test.cpp): the NGX and FSR calls replaced by a fake ----
namespace testing {

// What a fake evaluation is handed: the core's own textures (its depth, vectors and output; under FSR its colour copy
// too, `colour` then that texture at 0, 0).
struct Eval {
    int kind = 0;  // SQVFR_UPSCALE_DLSS or _FSR
    int view = 0;
    ID3D11Resource* colour = nullptr;
    unsigned colourX = 0, colourY = 0;
    ID3D11Texture2D* depth = nullptr;
    ID3D11Texture2D* vectors = nullptr;
    ID3D11Texture2D* output = nullptr;
    unsigned width = 0, height = 0, outWidth = 0, outHeight = 0;
    float jitterX = 0, jitterY = 0;
    bool reset = false;
    float nearM = 0, farM = 0, fovY = 0, frameMs = 0;
    bool reversed = false, infinite = false, hdr = true;
    int preset = 0;
};
struct Fake {
    unsigned vendor = 0x10de;  // the adapter's vendor as the choice sees it
    bool dlssStarts = true, fsrStarts = true;
    // Null: made / done. A create refused answers result 0xbad00001.
    std::function<bool(const Eval&)> create;
    std::function<bool(ID3D11DeviceContext*, const Eval&)> evaluate;
    // Counted by the service.
    int starts = 0, shutdowns = 0, created = 0, released = 0, evaluated = 0;
};
// Null: the real NGX and FSR layers. Set before upscale_start.
void use_fake(Fake* fake);
// How long a live change and a new size must hold before features are made again (500 ms in a game).
void settle_ms(int ms);
// Features the service holds now, and its own textures (0 after stop and the session's end).
int held();

}  // namespace testing

}  // namespace simqvfr::upscale
