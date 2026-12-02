// The settings resilience trace's side in api_focus.cpp ([experiment] acc_settings_trace=1; settings_trace.h): the facts
// of each frame's chain gathered where api_focus.cpp decides, into the ledger, near misses and pass records. Defined in
// api_focus_trace.inl, compiled inside api_focus.cpp (it reads that file's state). Every hook is a no-op while `on` is
// false (api_focus.cpp asks `on` first where a hook would cost anything).
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

#include "pass_classify.h"
#include "settings_trace.h"

namespace acc::focus_trace {

extern bool on;  // this session (api_focus_start, from api_focus_config's [experiment] acc_settings_trace)

void configure(const wchar_t* ini);  // api_focus_config
void start();                        // api_focus_start (under api_focus.cpp's mutex): the settings snapshot
void stop();                         // api_focus_stop
// api_focus_frame_end, every frame: the fixes' A/B ([experiment] acc_settings_ab_seconds, whether the trace is on or
// not); with the trace on, the ledger, the settings' poll, captures, the marker.
void frame_end();

// The draw or dispatch being observed (on_draw_call / on_dispatch): a capture frame's pass record line, and the bound
// state a near miss describes.
void pass_begin(ID3D11DeviceContext* context, bool compute, unsigned count, unsigned instances, unsigned z, int entry);
void role(const char* role);  // what api_focus.cpp took it for (the record's role=)
// A recogniser's verdict on it: logged when it is a near miss (pass_classify.h Verdict), at most 3 per key and epoch.
void near_miss(const char* recogniser, const pass_classify::Verdict& v);
// hzb_eye's facts for a dispatch (its near miss), `eye` its answer.
void hzb_seen(ID3D11ShaderResourceView* const* srvs, int nSrvs, ID3D11UnorderedAccessView* const* uavs, int nUavs, int eye);

enum Skip { kSkipOtherDepth, kSkipEye };
void skip(Skip s);
void base_targets(ID3D11RenderTargetView* const* rtvs, int n);
void velocity_target(ID3D11RenderTargetView* rtv);
void final_format(int format);
void scene_end(int rule);            // the scene's end, by which rule (pass_classify.h SceneEnd), before the focus DLAA
void tallest(ID3D11View* target);   // a target after the base pass (the scene's end not seen: how tall they got)
bool census_wanted(uint64_t frame);  // census_frame: a capture frame

// Tests.
std::vector<settings_trace::Field> latest_ledger();
std::vector<settings_trace::Field> logged_ledger();
void set_files_for_test(const settings_trace::Files& files);
void capture_for_test(uint64_t frame);  // a capture armed at that frame (as Ctrl+Alt+K does, 3 frames on)
std::wstring last_record_path();

}  // namespace acc::focus_trace
