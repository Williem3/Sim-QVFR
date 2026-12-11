// ACC's API route: the per-eye pass census and the cut's trace (log only).
// What the rest of the route (src/games/acc/api_focus/) uses from eye_census.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include <string>
#include <cstdint>

#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

void flip_switch(int which);

struct Census {
    uint64_t frame = ~0ull;
    std::string text;
    unsigned lines = 0, records = 0, withView[2] = {}, eyeViewport[2] = {}, withRect = 0, half = 0, compute = 0,
             unknownCbs = 0;
};
extern Census census;
const char* size_class(UINT w, UINT h);
void describe_resource(ID3D11View* v, std::string& out);
extern std::string cutNote;
bool trace_frame();
void trace_copy(ID3D11DeviceContext* c);
void trace_write();
void census_record(ID3D11DeviceContext* c, const char* kind, UINT a, UINT b, UINT d, bool compute);
void census_write();
void on_dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z);

// ---- The re-issue --------------------------------------------------------------------------------------------------

constexpr int kSrvSlots = 24;  // pixel shader resources looked at per base pass draw

}  // namespace api_focus_impl

}  // namespace acc
