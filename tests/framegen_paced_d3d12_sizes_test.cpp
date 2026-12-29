// The D3D12 paced engine's warp under live eyes (warp.h set_sizes_by_worker), on a WARP device with the debug layer:
// the periphery's size changing 20 times in a row, the maps of each new size made on a thread of its own as the
// engine's warp maker would (sizes_wanted, make_sizes): never more than two sizes of maps alive, the newest one in use
// at the end, the eye drawn again once its size is there; control: the size rule off (sizes pile up).
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_warp_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <thread>

#include "framegen_paced_d3d12_warp_both.h"

namespace {

constexpr const char* kSizes = "framegen_paced_d3d12_sizes";

struct SizesRun {
    int aliveMax = 0, drawnAtEnd = 0, waited = 0, debug = 0;
    bool lastInUse = false;
};

// One eye drawn at outer view size `ow` x `oh`. Returns whether the warp drew it.
bool draw_at(w12::Warp& warp, uint32_t ow, uint32_t oh, int64_t time, ComPtr<ID3D12Resource>& keepTarget) {
    const ViewData v = make_view(
        ow, oh, kTan, kTan, kNoJitter, [](float, float, float) { return Vec2{1.5f, 0}; },
        [](float, float) { return 10.0f; });
    EyeData e = make_eye(192, 128, kTan, places(192, 128), v);
    e.time = time;
    e.beforeTime = time - 1000;
    const ComPtr<ID3D12Resource> colour =
        tex12(e.colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const ComPtr<ID3D12Resource> motion =
        tex12(v.motion, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const ComPtr<ID3D12Resource> depth =
        tex12(v.depth, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    keepTarget = tex12(e.target, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    w12::EyeSource s = eye12_of(e);
    s.colour = colour.Get();
    s.outer.motion = motion.Get();
    s.outer.depth = depth.Get();
    bool drawn = false;
    const uint64_t value = run12([&](ID3D12GraphicsCommandList* l) {
        drawn = warp.draw(l, 0, s, keepTarget.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, 0.5f);
    });
    warp.submitted(f12.Get(), value);
    return drawn;
}

// 20 sizes one after the other, then the last one held: the warp maker started whenever it is wanted and joined a
// frame later (a thread of its own, as the engine's).
SizesRun sizes_run(bool ruleOff) {
    SizesRun r;
    w12::Warp warp;
    w12::Faults f;
    f.sizeRuleOff = ruleOff;
    warp.set_faults(f);
    warp.set_sizes_by_worker(true);
    if (!warp.ready(d12.Get())) return r;
    std::thread maker;
    ComPtr<ID3D12Resource> target;
    uint32_t lastW = 0, lastH = 0;
    for (int frame = 0; frame < 40; ++frame) {
        if (frame < 20) lastW = 96 + 8 * frame, lastH = 64 + 4 * frame;
        const bool drawn = draw_at(warp, lastW, lastH, 1000 * (frame + 2), target);
        if (frame >= 30) r.drawnAtEnd += drawn;
        r.waited += !drawn;
        if (maker.joinable()) maker.join();  // (made within a frame)
        if (warp.sizes_wanted()) maker = std::thread([&warp] { warp.make_sizes(); });
        r.aliveMax = std::max(r.aliveMax, warp.sizes_alive_for_tests());
    }
    if (maker.joinable()) maker.join();
    w12::MapView push;
    r.lastInUse = warp.map_for_tests(w12::MapKind::Push, 0, push) && push.w == lastW && push.h == lastH;
    warp.submitted(f12.Get(), run12([](ID3D12GraphicsCommandList*) {}));
    warp.release();
    r.debug = debug_errors();
    return r;
}

void sizes() {
    std::printf(" the periphery's size changing 20 times in a row\n");
    const SizesRun r = sizes_run(false);
    const bool ok = r.aliveMax <= 2 && r.lastInUse && r.drawnAtEnd == 10 && r.debug == 0;
    std::printf(
        "%s gate sizes_20: alive_max=%d newest_in_use=%d drawn_at_end=%d/10 frames_not_drawn=%d debug_errors=%d -> "
        "%s\n",
        kSizes, r.aliveMax, r.lastInUse, r.drawnAtEnd, r.waited, r.debug,
        ok ? "PASS" : "CHECK (sizes piled up, or the newest size never came)");
    check(ok, "20 sizes in a row: never more than two sizes of maps alive, the newest one drawn with at the end");
    const SizesRun c = sizes_run(true);
    const bool fails = c.aliveMax > 2;
    std::printf("%s gate sizes_20 control: fault=size_rule_off alive_max=%d -> %s\n", kSizes, c.aliveMax,
                fails ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(fails, "the control: without the size rule sizes pile up");
    // Off (the default): the maps are made in the draw, as before: drawn at once at a new size.
    w12::Warp inline12;
    ComPtr<ID3D12Resource> target;
    const bool readyOk = inline12.ready(d12.Get());
    const bool at1 = readyOk && draw_at(inline12, 96, 64, 2000, target), at2 = draw_at(inline12, 128, 80, 3000, target);
    inline12.submitted(f12.Get(), run12([](ID3D12GraphicsCommandList*) {}));
    inline12.release();
    check(at1 && at2, "without the worker (the default): a new size drawn at once, as before");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11,
                                 nullptr, &c11)) ||
        FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
        FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)))) {
        check(false, "WARP devices");
        return test_result();
    }
    std::printf("debug layer: %s\n", debug ? "on" : "not installed");
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12));
    d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f12));
    d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a12));
    d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a12.Get(), nullptr, IID_PPV_ARGS(&l12));
    l12->Close();
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    sizes();
    w11::release();
    ref = RefPipe{};
    CloseHandle(fenceEvent);
    return test_result();
}
