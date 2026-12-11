// The settings resilience trace's side in the API route, api_focus/ ([experiment] acc_settings_trace=1; settings_trace.h): the facts
// of each frame's chain gathered where api_focus/ decides, into the ledger, near misses and pass records. Defined in
// api_focus_trace.inl, compiled as api_focus/trace.cpp (it reads the route's state). Every hook is a no-op while `on` is
// false (api_focus/ asks `on` first where a hook would cost anything).
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

#include "pass_classify.h"
#include "settings_trace.h"

namespace acc::focus_trace {

extern bool on;  // this session (api_focus_start, from api_focus_config's [experiment] acc_settings_trace)

// api_focus_config: [experiment] acc_settings_trace and acc_settings_steps, kept for every session of the process (ACC
// ends its first OpenXR session and makes another: 2026-12-02 06:59:43, the trace's start in the second session must
// see the key again; api_focus_config runs once).
void configure(const wchar_t* ini);
void start();  // api_focus_start (under api_focus/state.cpp's mutex): the settings snapshot, the step script loaded
void stop();   // api_focus_stop (the keys stay: the next session's start turns the trace on again)
// api_focus_frame_end, every frame: the fixes' A/B ([experiment] acc_settings_ab_seconds, whether the trace is on or
// not); with the trace on, the ledger, the settings' poll, captures, the marker.
void frame_end();

// The draw or dispatch being observed (on_draw_call / on_dispatch): a capture frame's pass record line, and the bound
// state a near miss describes.
void pass_begin(ID3D11DeviceContext* context, bool compute, unsigned count, unsigned instances, unsigned z, int entry);
void role(const char* role);  // what api_focus/ took it for (the record's role=)
// A recogniser's verdict on it: logged when it is a near miss (pass_classify.h Verdict), at most 3 per key and epoch.
void near_miss(const char* recogniser, const pass_classify::Verdict& v);
// hzb_eye's facts for a dispatch (its near miss), `eye` its answer.
void hzb_seen(ID3D11ShaderResourceView* const* srvs, int nSrvs, ID3D11UnorderedAccessView* const* uavs, int nUavs, int eye);

// A tone pass taken for eye `eye` (`site` "eye-size": tone_like in an eye pass; "output": the output-size pass after
// ACC's DLSS): its viewport, target and whether its DrawRectangle rule matched (1, 0, -1 not asked). A second claim of
// one eye in one frame is a double claim (`acc pipeline: tone claims ...`).
void tone_claim(const char* site, int eye, const D3D11_VIEWPORT* vp, ID3D11RenderTargetView* target, int rectMatched);

// A pass not drawn for the focus views for want of a twin of its output: its kind, the output's size and format, tallied
// per ledger window (`acc pipeline: outputs without a twin: ...`).
void no_twin(const char* kind, ID3D11RenderTargetView* target);

enum Skip { kSkipOtherDepth, kSkipEye };
void skip(Skip s);
void base_targets(ID3D11RenderTargetView* const* rtvs, int n);
void velocity_target(ID3D11RenderTargetView* rtv);
void final_format(int format);
void scene_end(int rule);            // the scene's end, by which rule (pass_classify.h SceneEnd), before the focus DLAA
void tallest(ID3D11View* target);   // a target after the base pass (the scene's end not seen: how tall they got)
bool census_wanted(uint64_t frame);  // census_frame: a capture frame

// Phase 6 (accset5). The picture probe's sample (api_focus_atlas, once a second): the window's picture lines.
void picture_sample(const settings_trace::PictureSample& s);
// The step pictures asked for (a step's capture with the fixes ON or OFF): true once per request, with the file names'
// lead ("launch1-step2-fixesON") and whether the mirror View's image goes with them (a Mirrors step).
bool picture_wanted(std::string& lead, bool& mirror);
void picture_line(const std::string& line);  // a picture written or refused, logged
// A draw with a perspective View that is no eye's into the eye pair's depth (the mirror; settings_trace MirrorDraw).
void mirror_draw(const settings_trace::MirrorDraw& d);
ID3D11Texture2D* mirror_image();
bool mirror_this_frame();  // the frame being drawn drew the mirror View (so far)  // the mirror View's image (the texture of its size it was copied into), or null
// The constant dumps (C3): this frame records every bound buffer's floats from the scene's end on, ours beside them.
bool cb_dump_now();
// Phase 7 (F4): a View that is no eye's met on a prepass or base draw (per window, mirror frames apart).
void other_view(const settings_trace::OtherView& v);

// Tests.
std::vector<settings_trace::Field> latest_ledger();
std::vector<settings_trace::Field> logged_ledger();
void set_files_for_test(const settings_trace::Files& files);
void capture_for_test(uint64_t frame);
void cb_dump_for_test(uint64_t frame);  // the constant dumps at that frame (a step capture's)  // a capture armed at that frame (as Ctrl+Alt+K does, 3 frames on)
std::wstring last_record_path();
void set_steps_for_test(const std::wstring& path);  // the steps file (else games\acc\acc-settings-steps.txt)
bool wanted_for_test();                             // [experiment] acc_settings_trace as configured

}  // namespace acc::focus_trace
