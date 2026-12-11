// ACC's API route: the "acc rt exact" check of rewritten parameter buffers.
// What the rest of the route (src/games/acc/api_focus/) uses from rt_exact.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <string>
#include <map>
#include <unordered_set>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/cut.h"

namespace acc {

namespace api_focus_impl {

struct RtExactTally {
    uint64_t frames = 0, compared = 0, differ = 0, gpu = 0, notRead = 0;
    uint64_t byPath[kCbPathCount] = {}, differByPath[kCbPathCount] = {}, refills = 0, refillDiffer = 0;
    uint64_t keepChecked = 0, keepDiffer = 0, noneChecked = 0, noneDiffer = 0;
};

extern RtExactTally rtExact[4];
extern std::vector<std::string> rtExactFirst;
extern unsigned rtExactPrinted;
extern int passKindNow;
const char* const kPassKinds[6] = {"lights", "shadow masks", "reflections", "AO", "post", "other"};
void exact_differ(int slot, int path, bool refill, const std::string& where, const float* want, const float* got, size_t n);

struct ExactGpu {
    ComPtr<ID3D11Buffer> staging;
    struct Item {
        UINT offset = 0;
        std::vector<float> want;
        std::string where;
        int slot = 3, path = 0;
        bool refill = false;
    };
    std::vector<Item> items;
    UINT used = 0;
    uint64_t frame = ~0ull;
    bool waiting = false;  // copied, not read back yet
};
extern ExactGpu exactGpu;
void exact_read_back();

// [experiment] acc_rt_census (gate frames): focus_cb's rewrites of the 36-vertex depth-only boxes ("acc rt boxes:"): the
// distinct contents a frame (in and out), the paths, which floats the rewrite changes (rt::ChangedFloats)
struct BoxCensus {
    uint64_t frame = ~0ull, frames = 0, calls = 0, byPath[kCbPathCount] = {}, rewritten = 0, distinctSrc = 0,
             distinctOut = 0, outHashed = 0;
    std::unordered_set<uint64_t> srcNow, outNow;
    std::map<size_t, uint64_t> sizes;  // bytes -> calls
    rt::ChangedFloats changed;
};
extern BoxCensus boxCensus;
ID3D11Buffer* focus_cb(ID3D11Buffer* b, bool& rewritten, int eye, bool eyeLayout = false, bool eyeParameters = false);

}  // namespace api_focus_impl

}  // namespace acc
