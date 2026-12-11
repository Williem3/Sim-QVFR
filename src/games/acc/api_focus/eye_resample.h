// ACC's API route: the per-eye passes' resamples (depth, reflections, traces, bloom).
// What the rest of the route (src/games/acc/api_focus/) uses from eye_resample.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <unordered_map>
#include <unordered_set>

#include "quad/d3d11_view_resample.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

double halved(double v, int level);
int eye_of_viewport_level(const D3D11_VIEWPORT& vp, int& level);
int eye_of_viewport(const D3D11_VIEWPORT& vp, bool& half);
float map_pixel(float v);

int focus_cbs(ID3D11Buffer* const (&in)[kSlots], ID3D11Buffer* (&out)[kSlots], int eye, bool eyeLayout = false,
              bool eyeParameters = false);

void release_buffers(ID3D11Buffer* const* b, int n);
void note_stage_target(ID3D11View* game, ID3D11View* twin, const char* kind, UINT a, UINT b);
extern simqvfr::D3D11ViewResample traceResample;
extern bool traceResampleTried;
extern unsigned traceResampleLogged, aoResampleLogged, traceComputeLogged;
extern std::unordered_set<ID3D11Resource*> tracedTextures;
extern ComPtr<ID3D11ComputeShader> depthResampleCs;
extern ComPtr<ID3D11Buffer> depthResampleParams;
extern bool depthResampleTried;

struct DepthResampleView {
    ComPtr<ID3D11Texture2D> texture;  // held: the key stays this texture's
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
};

extern std::unordered_map<ID3D11Texture2D*, DepthResampleView> depthResampleViews;
void clear_resample_views();
extern ComPtr<ID3D11ComputeShader> reflectionBlurCs;
extern ComPtr<ID3D11Buffer> reflectionBlurParams;
extern ComPtr<ID3D11Texture2D> reflectionBlurScratch;
extern bool reflectionBlurTried;

// A compute pass fed by a tracing pass's image (UE's reflection filter over time: 2026-11-23 19:21 dumps, a hard-edged
// block and streaks in the focus view's output alone, 80% of points agreeing): its outputs for eye `e`'s focus view
// are the eye's own too, resampled. False: not done (dispatched again as before).
// A filter pass fed by the reflections whose output is resampled after ACC's dispatch (on_dispatch_after_cut).
struct PendingFilter {
    bool active = false;
    int e = -1;
    UINT x = 0, y = 0;
    ComPtr<ID3D11UnorderedAccessView> game[8], twin[8];
    ComPtr<ID3D11Texture2D> unfiltered;
};
extern PendingFilter pendingFilter;
extern unsigned long long pendingFilterFailed;
bool trace_ready_for(int e);

bool resample_traced_compute(int e, ID3D11UnorderedAccessView* const* game, ID3D11UnorderedAccessView* const* twin, int n,
                             ID3D11Texture2D* unfiltered);

bool resample_trace(int e, ID3D11RenderTargetView* game, ID3D11RenderTargetView* twin, bool ambient = false);
extern ComPtr<ID3D11BlendState> overBlend;
ID3D11BlendState* over_blend();
extern unsigned bloomLogged;
void resample_bloom(int e, ID3D11ShaderResourceView* game, ID3D11ShaderResourceView* twin);

}  // namespace api_focus_impl

}  // namespace acc
