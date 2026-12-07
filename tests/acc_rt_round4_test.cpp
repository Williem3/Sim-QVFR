// Offline check of round 4's pure parts (games/acc/rt_cpu.h, acccpu1): the A/B's three phases and which fixes each runs,
// the two-eye slot's "nothing to do" (rt::NoneVerdict: every input of the answer in its key), the MVR plan cache's
// invalidation (rt::Serialed, rt::PlanKey), the pool's reuse rule (rt::pool_reusable), the flat set of a deferred list's
// resources (rt::FlatPtrSet against std::unordered_set on random pointers) and the checks' notes (rt::DiffNotes). Then,
// timed (printed, not checked): a parameter buffer made with its contents (CreateBuffer, round 3's upload) against one
// filled again (UpdateSubresource, acc_rt_upload_reuse), on the hardware device, else WARP.
#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "games/acc/rt_cpu.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

using Microsoft::WRL::ComPtr;

// us per call of `f` over `n` calls
template <class F>
double time_us(int n, F f) {
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i)
        f(i);
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::micro>(t1 - t0).count() / n;
}

void upload_timing() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const char* kind = "hardware";
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        kind = "WARP";
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                     nullptr, &context))) {
            std::printf("note: no D3D11 device: the upload timing left out\n");
            return;
        }
    }
    // The pool's buffers in the full grid: 160-700 KB a frame over 195-260 uploads (about 0.6-3 KB each)
    for (const unsigned bytes : {512u, 2048u, 4096u}) {
        std::vector<float> data(bytes / 4);
        std::mt19937 rng(bytes);
        for (float& f : data)
            f = static_cast<float>(rng() % 1000) / 7.0f;
        const int n = 2000;
        std::vector<ComPtr<ID3D11Buffer>> made(n);
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const double createUs = time_us(n, [&](int i) {
            data[0] = static_cast<float>(i);
            const D3D11_SUBRESOURCE_DATA init = {data.data(), 0, 0};
            device->CreateBuffer(&d, &init, &made[i]);
        });
        const double updateUs = time_us(n, [&](int i) {
            data[0] = static_cast<float>(i);
            context->UpdateSubresource(made[i].Get(), 0, nullptr, data.data(), 0, 0);
        });
        context->Flush();
        made.clear();
        std::printf("upload timing (%s device, %u bytes): CreateBuffer with contents %.2f us, UpdateSubresource into a "
                    "kept buffer %.2f us\n", kind, bytes, createUs, updateUs);
    }
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    namespace rt = acc::rt;
    {  // The A/B, round 4: three phases of 30 s, each its fixes
        rt::AbClock c;
        c.phases = 3;
        bool sw = false;
        check(c.at(1000, sw) == 0 && sw, "A/B 3: starts at phase 0 (Round 4 OFF)");
        check(c.at(1000 + 30000, sw) == 1 && sw, "A/B 3: phase 1 at 30 s");
        check(c.at(1000 + 60000, sw) == 2 && sw, "A/B 3: phase 2 at 60 s");
        check(c.at(1000 + 90000, sw) == 0 && sw, "A/B 3: phase 0 again at 90 s");
        check(c.at(1000 + 90016, sw) == 0 && !sw, "A/B 3: no switch within a phase");
        const rt::Round4Phase p0 = rt::round4_phase(0), p1 = rt::round4_phase(1), p2 = rt::round4_phase(2);
        check(!p0.fixes && !p0.sticky, "phase 0: round 4 off");
        check(p1.fixes && !p1.sticky, "phase 1: round 4 on, MVR per draw (sticky off)");
        check(p2.fixes && p2.sticky, "phase 2: round 4 on");
        check(std::string(rt::round4_phase_name(1)) == "Round 4 ON, MVR per draw", "phase 1's headset label");
        rt::AbClock two;
        check(two.at(0, sw) == 0 && two.at(30000, sw) == 1 && two.at(60000, sw) == 0, "A/B 2: unchanged (on, off, on)");
    }
    {  // NoneVerdict: holds only while every input is the one it was made for
        rt::NoneVerdict v;
        check(!v.holds(1, 2, 3, 0, 4), "verdict: none at the start");
        v.set(1, 2, 3, 0, 4);
        check(v.holds(1, 2, 3, 0, 4), "verdict: holds for its own inputs");
        check(!v.holds(5, 2, 3, 0, 4), "verdict: new contents (a write, or a freed pointer's new buffer written)");
        check(!v.holds(1, 9, 3, 0, 4), "verdict: another value map");
        check(!v.holds(1, 2, 7, 0, 4), "verdict: another previous-frame rule");
        check(!v.holds(1, 2, 3, 1, 4), "verdict: the cut against the focus pair");
        check(!v.holds(1, 2, 3, 0, 5), "verdict: the rewrite's switches or the HZB's size changed");
        v.clear();
        check(!v.holds(1, 2, 3, 0, 4), "verdict: cleared (the shadow resized)");
    }
    {  // The MVR plan cache: an entry holds while its serial is the cache's
        std::unordered_map<rt::PlanKey, rt::Serialed<int>, rt::PlanKeyHash> plans;
        uint64_t serial = 1;
        int a = 0, b = 0, l = 0;
        rt::Serialed<int>& e = plans[{&a, &b, nullptr}];
        check(!e.fresh(serial), "plan: a new entry is resolved");
        e.value = 7;
        e.serial = serial;
        check(plans[{&a, &b, nullptr}].fresh(serial), "plan: then kept for the same shaders");
        check(!plans[{&a, &b, &l}].fresh(serial), "plan: another layout is another plan");
        check(!plans[{&b, &a, nullptr}].fresh(serial), "plan: the shaders' order counts");
        ++serial;  // a shader shunned, a setting changed
        check(!plans[{&a, &b, nullptr}].fresh(serial), "plan: every entry stale when the serial moves");
    }
    {  // The pool's reuse rule
        check(rt::pool_reusable(10, 12, 1, false), "reuse: let go two frames ago, ours alone, in no list");
        check(!rt::pool_reusable(11, 12, 1, false), "reuse: bound the last frame: not yet");
        check(!rt::pool_reusable(12, 12, 1, false), "reuse: bound this frame: not yet");
        check(!rt::pool_reusable(10, 12, 2, false), "reuse: held by a copy, memo or slot of ours: never");
        check(!rt::pool_reusable(10, 12, 1, true), "reuse: read by the open deferred list: not now");
    }
    {  // The flat set against std::unordered_set on random pointers, over several lists
        rt::FlatPtrSet flat;
        std::unordered_set<const void*> ref;
        std::mt19937_64 rng(42);
        bool same = true;
        for (int list = 0; list < 50; ++list) {
            const int n = static_cast<int>(rng() % 900);
            for (int i = 0; i < n; ++i) {
                const void* p = reinterpret_cast<const void*>((rng() % 4000 + 1) * 16);
                flat.insert(p);
                ref.insert(p);
            }
            same = same && flat.size() == ref.size();
            for (const void* p : ref)
                same = same && flat.contains(p);
            for (int i = 0; i < 200; ++i) {
                const void* p = reinterpret_cast<const void*>((rng() % 8000 + 1) * 16);
                same = same && flat.contains(p) == (ref.count(p) != 0);
            }
            flat.clear();
            ref.clear();
            same = same && flat.size() == 0 && !flat.contains(reinterpret_cast<const void*>(16));
        }
        check(same, "flat set: the same members as std::unordered_set over 50 lists, empty after each clear");
        check(!flat.contains(nullptr), "flat set: null never a member");
        const size_t cap = flat.capacity();
        for (int i = 0; i < 100; ++i)
            flat.insert(reinterpret_cast<const void*>(static_cast<uintptr_t>(i + 1) * 16));
        flat.clear();
        check(flat.capacity() == cap, "flat set: a clear keeps its room (no allocation per list)");
    }
    {  // The checks' notes: the first five differences kept
        rt::DiffNotes d;
        for (int i = 0; i < 100; ++i)
            d.note(i % 10 != 3, "x" + std::to_string(i));
        check(d.checked == 100 && d.differ == 10 && d.kept == 5 && d.first[0] == "x3" && d.first[4] == "x43",
              "check notes: counts, the first five differences in order");
    }
    {  // The run's self-check ("acc rt test:")
        rt::Round4TestFacts f;
        f.abMode = 1;
        f.dlss = f.checkOn = f.multiView = true;
        for (bool& k : f.keys)
            k = true;
        f.phasesDone = 7;
        f.checked = 10;
        f.earlyShaders = 13;
        for (int k = 0; k < 6; ++k) {
            f.uses[1][k] = k == 2 ? 0 : 5;
            f.uses[2][k] = 5;
        }
        f.full = true;
        check(rt::round4_test_problems(f).empty(), "self-check: a good run is valid");
        rt::Round4TestFacts g = f;
        g.uses[0][3] = 1;
        check(rt::round4_test_problems(g).find("acc_rt_upload_reuse ran in \"Round 4 OFF\"") != std::string::npos,
              "self-check: a fix running in \"Round 4 OFF\" is invalid");
        g = f;
        g.uses[1][2] = 4;
        check(rt::round4_test_problems(g).find("acc_rt_mvr_sticky ran in \"Round 4 ON, MVR per draw\"") != std::string::npos,
              "self-check: sticky in the per-draw phase is invalid");
        g = f;
        g.uses[2][4] = 0;
        check(rt::round4_test_problems(g).find("acc_rt_record_lean didn't run in \"Round 4 ON\"") != std::string::npos,
              "self-check: a fix not running in its phase is invalid");
        g = f;
        g.uses[1][5] = g.uses[2][5] = 0;
        check(rt::round4_test_problems(g).empty(), "self-check: late twins unused is reported, not invalid");
        g = f;
        g.abMode = 2;
        g.dlss = false;
        g.checkOn = false;
        g.keys[1] = false;
        const std::string p = rt::round4_test_problems(g);
        check(p.find("acc_rt_ab is not 1") != std::string::npos && p.find("DLSS not built in") != std::string::npos &&
                  p.find("acc_rt_check is off") != std::string::npos && p.find("acc_rt_mvr_plan=0") != std::string::npos,
              "self-check: the static checks name each problem");
        g = f;
        g.full = false;
        g.phasesDone = 1;
        g.multiView = false;
        check(rt::round4_test_problems(g).empty(), "self-check: before the round of phases only the static checks count");
        g = f;
        g.phasesDone = 3;
        g.multiView = false;
        const std::string q = rt::round4_test_problems(g);
        check(q.find("phases didn't all run") != std::string::npos && q.find("no MVR or SMVR") != std::string::npos,
              "self-check: phases not switching, no multi-view: invalid");
    }
    upload_timing();
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
