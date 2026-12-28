// The pure checks of focus_aa's history rules and state books, and its vectors and MSAA resolve passes on WARP.
#include "multiview/focus_aa_logic.h"

namespace mv12test {

// ---- the focus views' temporal AA (focus_aa): the history rules and the vectors' pass ----

void focus_aa_logic_checks() {
    mv::Geometry g;
    g.eyeW = 2000, g.eyeH = 1600, g.box = 0.25, g.boxY = 0.25, g.focusW = 1000, g.focusH = 800;
    g.centre[0][0] = 0.1f, g.centre[0][1] = -0.2f;
    const mv::FocusPlace p = mv::focus_place(g, 0);
    // x: (0.1 - 0.25 + 1) / 2 x 2000 = 850; y: (1 - (-0.2 + 0.25)) / 2 x 1600 = 760; density 1000 / (2000 x 0.25) = 2.
    check(std::fabs(p.origin[0] - 850.0f) < 1e-3f && std::fabs(p.origin[1] - 760.0f) < 1e-3f &&
              std::fabs(p.density[0] - 2.0f) < 1e-6f && std::fabs(p.density[1] - 2.0f) < 1e-6f && p.w == 1000 &&
              p.h == 800,
          "focus aa: a focus view's place in its eye (top-left 850,760 eye px), density 2, size 1000x800");
    mv::FocusAaHistory h;
    float shift[2];
    const int first = mv::focus_aa_reset(h, p, false, 0.25, shift);
    h.have = true;
    h.last = p;
    mv::FocusPlace moved = p;
    moved.origin[0] += 10.0f, moved.origin[1] -= 4.0f;  // the box 10 eye px right, 4 up: a still point's focus pixel
    // moves -20, +8, so its vector (to where it was) gains +20, -8
    const int kept = mv::focus_aa_reset(h, moved, false, 0.25, shift);
    const bool shiftOk =
        kept == mv::kAaKeep && std::fabs(shift[0] - 20.0f) < 1e-3f && std::fabs(shift[1] + 8.0f) < 1e-3f;
    mv::FocusPlace jumped = p;
    jumped.origin[0] += 130.0f;  // 260 focus px: over a quarter of 1000
    float s2[2];
    const int jump = mv::focus_aa_reset(h, jumped, false, 0.25, s2);
    mv::FocusPlace resized = p;
    resized.w = 1002;
    const int size = mv::focus_aa_reset(h, resized, false, 0.25, s2);
    mv::FocusPlace denser = p;
    denser.density[0] = 2.1f;
    const int density = mv::focus_aa_reset(h, denser, false, 0.25, s2);
    const int game = mv::focus_aa_reset(h, p, true, 0.25, s2);
    const bool pass = first == mv::kAaFirst && shiftOk && jump == mv::kAaJump && size == mv::kAaSize &&
                      density == mv::kAaDensity && game == mv::kAaGame;
    std::printf(
        "d3d12 multiview gate focus aa history: first=%s move=%s (shift %.1f,%.1f focus px) jump=%s size=%s density=%s "
        "game=%s -> %s\n",
        mv::kAaResetNames[first], mv::kAaResetNames[kept], shift[0], shift[1], mv::kAaResetNames[jump],
        mv::kAaResetNames[size], mv::kAaResetNames[density], mv::kAaResetNames[game],
        pass ? "PASS" : "CHECK (a rule answered otherwise)");
    check(pass,
          "focus aa: history kept and reprojected by the box's move; reset on a first frame, a jump, a size or "
          "density change, the game's reset");
    // The control: the history kept from the other eye (a view whose box sits elsewhere) must not pass for the
    // same view moved a little: its box is 300 eye px away, a jump, not a reprojection.
    mv::Geometry g2 = g;
    g2.centre[1][0] = -0.2f, g2.centre[1][1] = -0.2f;
    const mv::FocusPlace other = mv::focus_place(g2, 1);
    float s3[2];
    const int crossed = mv::focus_aa_reset(h, other, false, 0.25, s3);
    const bool control = crossed != mv::kAaKeep;
    std::printf("d3d12 multiview gate focus aa history control: the other eye's place taken for this one -> %s (%s)\n",
                control ? "FAIL as it must" : "CHECK (kept)", mv::kAaResetNames[crossed]);
    check(control, "focus aa: the control (a history from another place) is reset, not kept");
}

// The vectors' pass on WARP: RG16F in, x scale + shift, RG16F out, every texel as the formula says.
// A carried state is exact only as D3D12 keeps it: set by an explicit barrier, a texture without simultaneous access,
// its list submitted already, on the queue the list we record into runs on (d3d12_multiview_logic.h).
// The submit-time state book (aa_splice). A list's end states as the barrier hook leaves them (ListState::states):
// an all-subresources barrier erases the per-subresource entries before it, a later per-subresource one sits beside
// it. Applied in submission order, they give each subresource's state at the next list's start.
void state_book_checks() {
    int room = 0, other = 0;
    using Map = std::map<std::pair<const void*, uint32_t>, uint32_t>;
    const uint32_t srv = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, rt = D3D12_RESOURCE_STATE_RENDER_TARGET,
                   cs = D3D12_RESOURCE_STATE_COPY_SOURCE;
    // ALL -> RT, then sub 0 -> COPY_SOURCE (one list): sub 0 COPY_SOURCE, sub 1 RT
    const Map allThenSub{{{&room, UINT32_MAX}, rt}, {{&room, 0}, cs}};
    // sub 0 -> COPY_SOURCE, then ALL -> RT (one list; the hook erased sub 0): every subresource RT
    const Map subThenAll{{{&room, UINT32_MAX}, rt}};
    mv::StateBook a;
    a.apply(Map{{{&room, UINT32_MAX}, srv}});
    a.apply(allThenSub);
    uint32_t s0 = 0, s1 = 0, st = 0;
    const bool okAllThenSub = a.get(&room, 0, s0) && s0 == cs && a.get(&room, 1, s1) && s1 == rt;
    mv::StateBook b;
    b.apply(Map{{{&room, 0}, cs}});
    b.apply(subThenAll);
    const bool okSubThenAll = b.get(&room, 0, s0) && s0 == rt && b.get(&room, 1, s1) && s1 == rt;
    const bool unknown = !a.get(&other, 0, st);
    a.forget(&room);
    const bool forgot = !a.get(&room, 0, st);
    // the control: the same entries applied in key order (UINT32_MAX last) wipe sub 0's later barrier
    std::map<std::pair<const void*, uint32_t>, uint32_t> naive{{{&room, UINT32_MAX}, srv}};
    for (const auto& [key, state] : allThenSub) {
        if (key.second == UINT32_MAX)
            naive.erase(naive.lower_bound({key.first, 0}), naive.upper_bound({key.first, UINT32_MAX}));
        naive[key] = state;
    }
    const auto n0 = naive.find({&room, 0});
    const bool naiveWrong = n0 == naive.end() || n0->second != cs;
    // the book's refusals
    const bool refusals = mv::book_refusal(true, true, rt, false, false) == nullptr &&
                          mv::book_refusal(false, true, rt, false, false) != nullptr &&  // barriers not followed
                          mv::book_refusal(true, false, rt, false, false) != nullptr &&  // no barrier set it
                          mv::book_refusal(true, true, rt, false, true) != nullptr &&    // another queue moved it
                          mv::book_refusal(true, true, rt, true, false) != nullptr &&    // simultaneous access
                          mv::book_refusal(true, true, 0, false, false) != nullptr;      // COMMON: may be promoted
    // a texture no followed list moved: its initial state when made in a non-COMMON state, seen made, no
    // simultaneous access, no enhanced barrier, no unfollowed list since
    const uint32_t psr = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const bool initial = mv::initial_state_refusal(true, psr, false, false, false) == nullptr &&
                         mv::initial_state_refusal(false, psr, false, false, false) != nullptr &&
                         mv::initial_state_refusal(true, psr, true, false, false) != nullptr &&
                         mv::initial_state_refusal(true, psr, false, true, false) != nullptr &&
                         mv::initial_state_refusal(true, psr, false, false, true) != nullptr;
    const bool initialCommon = mv::initial_state_refusal(true, 0, false, false, false) != nullptr;
    const bool pass = okAllThenSub && okSubThenAll && unknown && forgot && refusals && initial && initialCommon;
    std::printf(
        "d3d12 multiview gate state book: all_then_sub=%d sub_then_all=%d unknown=%d forgot=%d refusals=%d "
        "initial_state=%d -> %s\n",
        okAllThenSub ? 1 : 0, okSubThenAll ? 1 : 0, unknown ? 1 : 0, forgot ? 1 : 0, refusals ? 1 : 0, initial ? 1 : 0,
        pass ? "PASS" : "CHECK (see the FAIL line)");
    {  // the book's cost: a list's end states for 300 textures (all-subresources barriers) applied to a warm book
        static int fake[300];
        std::map<std::pair<ID3D12Resource*, UINT>, D3D12_RESOURCE_STATES> end;
        for (int& x : fake)
            end[{reinterpret_cast<ID3D12Resource*>(&x), UINT_MAX}] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        mv::StateBook warm;
        warm.apply(end);
        const auto t0 = std::chrono::steady_clock::now();
        for (int k = 0; k < 2000; ++k) warm.apply(end);
        const double us =
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 2000;
        std::printf("d3d12 multiview gate state book cost: %.2f us to apply a list's 300 end states -> %s\n", us,
                    us < 20 ? "PASS" : "CHECK");
    }
    std::printf("d3d12 multiview gate state book control: a texture made in COMMON and never moved, refused=%d -> %s\n",
                initialCommon ? 1 : 0, initialCommon ? "FAIL as it must" : "CHECK (COMMON taken as exact)");
    std::printf(
        "d3d12 multiview gate state book control: entries applied in key order lose sub 0's later barrier=%d "
        "-> %s\n",
        naiveWrong ? 1 : 0, naiveWrong ? "FAIL as it must" : "CHECK (no difference: the order isn't tested)");
    check(pass && naiveWrong,
          "state book: all-subresources entries first, then per-subresource ones (both orders "
          "of one list's barriers); refused: not followed, not set, another queue, simultaneous "
          "access, COMMON (a later implicit promotion isn't seen)");
}

void carried_state_checks() {
    int q1 = 0, q2 = 0;
    mv::CarriedRecord exact;
    exact.explicitBarrier = true, exact.submitted = true, exact.queue = &q1;
    mv::CarriedRecord notSubmitted = exact, otherQueue = exact, promoted = exact, buffer = exact, simultaneous = exact;
    notSubmitted.submitted = false, notSubmitted.queue = nullptr;
    otherQueue.queue = &q2;
    promoted.explicitBarrier = false;
    buffer.buffer = true;
    simultaneous.simultaneous = true;
    const bool okExact = !mv::carried_state_refusal(exact, &q1);
    const bool okNotSubmitted = mv::carried_state_refusal(notSubmitted, &q1) != nullptr;
    const bool okOtherQueue = mv::carried_state_refusal(otherQueue, &q1) != nullptr;
    const bool okUnknownQueue = mv::carried_state_refusal(exact, nullptr) != nullptr;
    const bool okPromoted = mv::carried_state_refusal(promoted, &q1) != nullptr;
    const bool okBuffer = mv::carried_state_refusal(buffer, &q1) != nullptr;
    const bool okSimultaneous = mv::carried_state_refusal(simultaneous, &q1) != nullptr;
    // stateFrom 3 (exact carried) passes the strict rule; 2 (carried, not exact) doesn't
    const int exactFrom[3] = {1, 3, 3}, carriedFrom[3] = {1, 2, 3};
    const bool strictTakes3 = !mv::focus_aa_strict_refusal(true, exactFrom, true) &&
                              mv::focus_aa_strict_refusal(true, carriedFrom, true) != nullptr;
    const bool pass = okExact && okNotSubmitted && okOtherQueue && okUnknownQueue && okPromoted && okBuffer &&
                      okSimultaneous && strictTakes3;
    std::printf(
        "d3d12 multiview gate carried state: exact=%d not_submitted_refused=%d other_queue_refused=%d "
        "unknown_queue_refused=%d promoted_refused=%d buffer_refused=%d simultaneous_refused=%d "
        "strict_takes_exact=%d -> %s\n",
        okExact ? 1 : 0, okNotSubmitted ? 1 : 0, okOtherQueue ? 1 : 0, okUnknownQueue ? 1 : 0, okPromoted ? 1 : 0,
        okBuffer ? 1 : 0, okSimultaneous ? 1 : 0, strictTakes3 ? 1 : 0, pass ? "PASS" : "CHECK (see the FAIL line)");
    std::printf(
        "d3d12 multiview gate carried state control: the same state from a list not submitted yet, taken=%d "
        "-> %s\n",
        okNotSubmitted ? 0 : 1, okNotSubmitted ? "FAIL as it must" : "CHECK (taken)");
    check(pass,
          "carried state: exact only when set by a barrier, on a texture without simultaneous access, its list "
          "already submitted on the queue ours runs on; the strict rule takes those (stateFrom 3)");
}

// focus_aa with the mod's upscaler asked for: the strict refusals and who anti-aliased (d3d12_multiview_logic.h).
void focus_aa_strict_checks() {
    const int fromList[3] = {1, 1, 1}, carried[3] = {1, 2, 1}, unknown[3] = {1, 1, 0};
    const bool plainOk = !mv::focus_aa_strict_refusal(false, carried, false);
    const bool unknownRefused = mv::focus_aa_strict_refusal(false, unknown, true) != nullptr &&
                                mv::focus_aa_strict_refusal(true, unknown, true) != nullptr;
    const bool carriedRefused = mv::focus_aa_strict_refusal(true, carried, true) != nullptr;
    const bool pendingRefused = mv::focus_aa_strict_refusal(true, fromList, false) != nullptr;
    const bool exactOk = !mv::focus_aa_strict_refusal(true, fromList, true);
    const bool by = mv::focus_aa_by(true, true, true, false) == mv::kAaByMod &&
                    mv::focus_aa_by(true, true, false, true) == mv::kAaByFsr &&    // declined: FSR
                    mv::focus_aa_by(true, true, false, false) == mv::kAaByNone &&  // declined, FSR failed
                    mv::focus_aa_by(false, true, true, true) == mv::kAaByFsr &&    // no flag: never the mod's
                    mv::focus_aa_by(true, false, false, true) == mv::kAaByFsr;     // none set: FSR
    const bool pass = plainOk && unknownRefused && carriedRefused && pendingRefused && exactOk && by;
    std::printf(
        "d3d12 multiview gate focus aa strict: carried_without_flag_ok=%d unknown_refused=%d "
        "carried_refused=%d pending_refused=%d exact_ok=%d outcomes_ok=%d -> %s\n",
        plainOk ? 1 : 0, unknownRefused ? 1 : 0, carriedRefused ? 1 : 0, pendingRefused ? 1 : 0, exactOk ? 1 : 0,
        by ? 1 : 0, pass ? "PASS" : "CHECK (see the FAIL line)");
    std::printf("d3d12 multiview gate focus aa strict control: a carried state with the flag, refused=%d -> %s\n",
                carriedRefused ? 1 : 0, carriedRefused ? "FAIL as it must" : "CHECK (taken)");
    check(pass,
          "focus aa strict: with the mod's upscaler asked for, a carried state and a waiting hand-back refused, "
          "a state never known always; declined: FSR, FSR failing too: none; no flag: FSR as before");

    // ---- The FSR fallback's context: one eye frame by frame in focus_aa's order (start over, FSR alone made at once,
    // the mod's upscaler, let go, FSR made where wanted). Rules: 0 this one; 1 before it (never let go); 2 a context
    // missing starts over even with the strict flag; 3 FSR never made again once the mod's upscaler worked.
    struct FsrEye {
        bool ctx = false, modWorked = false;
        int made = 0, released = 0, startOvers = 0, fsrRuns = 0, framesWithCtx = 0;
    };
    const auto fsrFrame = [](FsrEye& e, int rule, bool strict, bool haveUpscaler, bool modDoes, bool remade) {
        const bool startOver = rule == 2 ? remade || !e.ctx : mv::focus_aa_start_over(remade, e.ctx, strict);
        if (startOver) {
            if (e.ctx) e.ctx = false, ++e.released;
            ++e.startOvers;
        }
        if (!strict && !e.ctx) e.ctx = true, ++e.made;
        const bool asked = strict && haveUpscaler;
        const bool upscaled = asked && modDoes;
        if (upscaled) e.modWorked = true;
        if (rule != 1 && mv::focus_fsr_let_go(strict, upscaled, e.ctx)) e.ctx = false, ++e.released;
        const bool wanted =
            rule == 3 ? !upscaled && !(e.modWorked && strict) : mv::focus_fsr_wanted(upscaled, asked, e.modWorked);
        if (wanted && !e.ctx) e.ctx = true, ++e.made;
        if (wanted) ++e.fsrRuns;
        e.framesWithCtx += e.ctx ? 1 : 0;
    };
    // ACE's start: its DLSS feature still being made (declined, FSR that frame), then DLSS every frame.
    const auto aceStart = [&](FsrEye& e, int rule) {
        fsrFrame(e, rule, true, true, false, true);
        for (int i = 0; i < 29; ++i) fsrFrame(e, rule, true, true, true, false);
    };
    FsrEye now[4];
    for (int rule = 0; rule < 4; ++rule) aceStart(now[rule], rule);
    const bool letGo = now[0].made == 1 && now[0].released == 1 && !now[0].ctx && now[0].framesWithCtx == 1 &&
                       now[0].fsrRuns == now[1].fsrRuns;
    std::printf(
        "d3d12 multiview gate focus aa fsr let go: made=%d released=%d live_at_end=%d frames_with_context=%d "
        "fsr_runs=%d (before %d) -> %s\n",
        now[0].made, now[0].released, now[0].ctx ? 1 : 0, now[0].framesWithCtx, now[0].fsrRuns, now[1].fsrRuns,
        letGo ? "PASS" : "CHECK (the context kept, or made again while the upscaler works)");
    std::printf(
        "d3d12 multiview gate focus aa fsr let go control: the rule before it, live_at_end=%d frames_with_context=%d "
        "-> %s\n",
        now[1].ctx ? 1 : 0, now[1].framesWithCtx, now[1].ctx ? "FAIL as it must" : "CHECK (let go without the rule)");
    check(letGo && now[1].ctx,
          "focus aa fsr: the context let go once the mod's upscaler worked, never made again while it works");
    // The history: started over as often as before the change (the same resets told to the upscaler: the same pixels).
    const bool history = now[0].startOvers == now[1].startOvers && now[0].startOvers == 1;
    std::printf("d3d12 multiview gate focus aa fsr history: starts over %d (before %d) -> %s\n", now[0].startOvers,
                now[1].startOvers, history ? "PASS" : "CHECK (the release reset the history)");
    std::printf(
        "d3d12 multiview gate focus aa fsr history control: a missing context starting over with the flag, starts over "
        "%d -> %s\n",
        now[2].startOvers, now[2].startOvers > 1 ? "FAIL as it must" : "CHECK (no extra reset)");
    check(history && now[2].startOvers > 1, "focus aa fsr: the release never resets the anti-aliasing history");
    // Made again where FSR is really wanted, and FSR runs exactly where it ran before: the upscaler removed (FSR), set
    // again and working (let go), declining for good after it worked (no FSR, as before), the flag dropped (FSR alone).
    // (the flag dropped last: a view without a context then starts over, a fresh context's first frame told a reset; the
    // rule before reused the context the upscaler had left unused)
    const auto later = [&](FsrEye& e, int rule, int& startOversWithFlag) {
        for (int i = 0; i < 3; ++i) fsrFrame(e, rule, true, false, false, false);
        for (int i = 0; i < 3; ++i) fsrFrame(e, rule, true, true, true, false);
        for (int i = 0; i < 3; ++i) fsrFrame(e, rule, true, true, false, false);
        startOversWithFlag = e.startOvers;
        for (int i = 0; i < 3; ++i) fsrFrame(e, rule, false, true, false, false);
    };
    int withFlag[4] = {};
    for (int rule = 0; rule < 4; ++rule) later(now[rule], rule, withFlag[rule]);
    const bool again = now[0].made == 3 && now[0].ctx && now[0].fsrRuns == now[1].fsrRuns && withFlag[0] == withFlag[1];
    std::printf(
        "d3d12 multiview gate focus aa fsr made again: made=%d released=%d live_at_end=%d fsr_runs=%d (before %d) "
        "starts over with the flag %d (before %d) -> %s\n",
        now[0].made, now[0].released, now[0].ctx ? 1 : 0, now[0].fsrRuns, now[1].fsrRuns, withFlag[0], withFlag[1],
        again ? "PASS" : "CHECK (FSR not made where it ran before)");
    std::printf(
        "d3d12 multiview gate focus aa fsr made again control: never made again once let go, fsr_runs=%d (before %d) "
        "-> %s\n",
        now[3].fsrRuns, now[1].fsrRuns, now[3].fsrRuns != now[1].fsrRuns ? "FAIL as it must" : "CHECK (no difference)");
    check(again && now[3].fsrRuns != now[1].fsrRuns,
          "focus aa fsr: FSR made again when the upscaler is removed or the flag dropped; it runs where it ran before");
}

void focus_aa_mv_checks() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "focus aa: a WARP device");
        return;
    }
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(mv::kFocusMvCs, sizeof(mv::kFocusMvCs) - 1, "focus_mv", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors))) {
        check(false, "focus aa: the vectors' shader compiles");
        return;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}};
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, 6};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &ranges[0]};
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[2].DescriptorTable = {1, &ranges[1]};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (!root || FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        check(false, "focus aa: the vectors' pipeline");
        return;
    }
    constexpr UINT W = 37, H = 21;  // (not multiples of 8: the edge groups' bounds)
    auto half = [](float f) {       // (exact for the values used: small multiples of 1/4)
        uint32_t b;
        std::memcpy(&b, &f, 4);
        const uint32_t sign = (b >> 16) & 0x8000u;
        const int e = static_cast<int>((b >> 23) & 0xff) - 127 + 15;
        if ((b & 0x7fffffffu) == 0) return static_cast<uint16_t>(sign);
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(e) << 10) | ((b >> 13) & 0x3ffu));
    };
    auto unhalf = [](uint16_t h) {
        const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
        uint32_t b = e == 0 ? sign : sign | ((e - 15 + 127) << 23) | (m << 13);
        float f;
        std::memcpy(&f, &b, 4);
        return f;
    };
    auto value = [](UINT x, UINT y, int c) { return (static_cast<int>((x * 7 + y * 3 + c) % 17) - 8) * 0.25f; };
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto tex = [&](bool uav, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    W,
                                    H,
                                    1,
                                    1,
                                    DXGI_FORMAT_R16G16_FLOAT,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 size, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                    0,
                                    size,
                                    1,
                                    1,
                                    1,
                                    DXGI_FORMAT_UNKNOWN,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                    D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    constexpr UINT kPitch = 256;  // (W x 4 bytes, 256-aligned)
    ComPtr<ID3D12Resource> in = tex(false, D3D12_RESOURCE_STATE_COPY_DEST),
                           out = tex(true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                           upload = buf(up, kPitch * H, D3D12_RESOURCE_STATE_GENERIC_READ),
                           readback = buf(rb, kPitch * H, D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t* p = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x)
            for (int c = 0; c < 2; ++c) {
                const uint16_t h = half(value(x, y, c));
                std::memcpy(p + y * kPitch + x * 4 + c * 2, &h, 2);
            }
    upload->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R16G16_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateShaderResourceView(in.Get(), &sv, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R16G16_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    cpu.ptr += step;
    dev->CreateUnorderedAccessView(out.Get(), nullptr, &uv, cpu);
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    D3D12_TEXTURE_COPY_LOCATION dst{in.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = {0, {DXGI_FORMAT_R16G16_FLOAT, W, H, 1, kPitch}};
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {in.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    l->ResourceBarrier(1, &b);
    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(root.Get());
    l->SetPipelineState(pso.Get());
    const float scale[2] = {2.0f, 2.0f}, shift[2] = {-20.0f, 8.5f};
    const float c[4] = {scale[0], scale[1], shift[0], shift[1]};
    const uint32_t size[2] = {W, H};
    l->SetComputeRoot32BitConstants(0, 4, c, 0);
    l->SetComputeRoot32BitConstants(0, 2, size, 4);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    l->SetComputeRootDescriptorTable(1, gpu);
    gpu.ptr += step;
    l->SetComputeRootDescriptorTable(2, gpu);
    l->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
    b.Transition = {out.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION back{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        from{out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    back.PlacedFootprint = src.PlacedFootprint;
    l->CopyTextureRegion(&back, 0, 0, 0, &from, nullptr);
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> f;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
    q->Signal(f.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    f->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    readback->Map(0, nullptr, reinterpret_cast<void**>(&p));
    int wrong = 0, wrongControl = 0;
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const float v[2] = {value(x, y, 0), value(x, y, 1)};
            float want[2], noShift[2];
            mv::focus_mv_value(v, scale, shift, want);
            const float zero[2] = {0, 0};
            mv::focus_mv_value(v, scale, zero, noShift);
            for (int ch = 0; ch < 2; ++ch) {
                uint16_t h;
                std::memcpy(&h, p + y * kPitch + x * 4 + ch * 2, 2);
                const float got = unhalf(h);
                wrong += got != want[ch] ? 1 : 0;
                wrongControl += got != noShift[ch] ? 1 : 0;
            }
        }
    readback->Unmap(0, nullptr);
    const bool pass = wrong == 0;
    std::printf(
        "d3d12 multiview gate focus aa vectors: %ux%u texels on WARP, x %.1f,%.1f + %.1f,%.1f: wrong=%d -> %s\n", W, H,
        scale[0], scale[1], shift[0], shift[1], wrong, pass ? "PASS" : "CHECK (texels differ)");
    check(pass, "focus aa: the vectors' pass: every texel the game's vector x density + the box's move");
    std::printf(
        "d3d12 multiview gate focus aa vectors control: the box's move left out, %d of %u values differ -> %s\n",
        wrongControl, 2 * W * H, wrongControl == static_cast<int>(2 * W * H) ? "FAIL as it must" : "CHECK");
    check(wrongControl == static_cast<int>(2 * W * H), "focus aa: the control (no box move) differs in every value");
}

// MSAA (b): our patch of the game's resolve constants on WARP (the game's buffer by its address as a root CBV, ours
// written through a root UAV) equals msaa_focus_constants for both eyes (the eye told by the game's viewport offset),
// a reset eye's previous w 0. Control: the game's buffer as it is differs.
void msaa_patch_checks() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "msaa patch: a WARP device");
        return;
    }
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(mv::kMsaaPatchCs, sizeof(mv::kMsaaPatchCs) - 1, "msaa_patch", nullptr, nullptr, "main",
                          "cs_5_0", 0, 0, &code, &errors))) {
        std::printf("%s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        check(false, "msaa patch: the shader compiles");
        return;
    }
    ComPtr<ID3DBlob> depthCode;
    const bool depthCompiles = SUCCEEDED(D3DCompile(mv::kMsaaDepthCs, sizeof(mv::kMsaaDepthCs) - 1, "msaa_depth",
                                                    nullptr, nullptr, "main", "cs_5_0", 0, 0, &depthCode, &errors));
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].Descriptor = {0, 0};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants = {1, 0, mv::kMsaaConsts};
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (!root || FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        check(false, "msaa patch: the pipeline");
        return;
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 size, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS fl) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  fl};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    constexpr int kRegs = 17, R = 16, I = 3, P = 11;  // (a 272-byte buffer, as the resolves the rule finds have)
    float game[2][32][4] = {};
    for (int e = 0; e < 2; ++e) {
        for (int i = 0; i < kRegs; ++i)
            for (int c = 0; c < 4; ++c) game[e][i][c] = 0.25f * static_cast<float>((i * 5 + c * 3 + e) % 11) - 1.0f;
        game[e][R][0] = e ? 2076.0f : 0.0f;
        game[e][R][1] = 0;
    }
    ComPtr<ID3D12Resource> gameBuf = buf(up, 1024, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE),
                           ours = buf(def, mv::kMsaaSlotBytes * 2, D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                           back = buf(rb, mv::kMsaaSlotBytes * 2, D3D12_RESOURCE_STATE_COPY_DEST,
                                      D3D12_RESOURCE_FLAG_NONE);
    uint8_t* p = nullptr;
    gameBuf->Map(0, nullptr, reinterpret_cast<void**>(&p));
    std::memcpy(p, game[0], 512);
    std::memcpy(p + 512, game[1], 512);
    gameBuf->Unmap(0, nullptr);
    const float cur[2][4] = {{2.5f, 2.2f, -0.4f, 0.3f}, {2.4f, 2.3f, 0.35f, -0.2f}},
                was[2][4] = {{2.5f, 2.2f, -0.43f, 0.28f}, {2.4f, 2.3f, 0.3f, -0.1f}};
    const uint32_t fw = 640, fh = 512;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    l->SetComputeRootSignature(root.Get());
    l->SetPipelineState(pso.Get());
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {ours.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    l->ResourceBarrier(1, &b);
    for (int e = 0; e < 2; ++e) {
        uint32_t k[mv::kMsaaConsts] = {};
        k[0] = R, k[1] = I, k[2] = P, k[3] = kRegs;
        k[4] = 1, k[5] = 2 /* the right eye reset */, k[6] = static_cast<uint32_t>(e) * mv::kMsaaSlotBytes;
        const float k2[4] = {static_cast<float>(fw), static_cast<float>(fh), 1038.0f, 0};
        std::memcpy(&k[8], k2, 16);
        std::memcpy(&k[12], cur, 32);
        std::memcpy(&k[20], was, 32);
        l->SetComputeRootConstantBufferView(0, gameBuf->GetGPUVirtualAddress() + 512u * e);
        l->SetComputeRoot32BitConstants(1, mv::kMsaaConsts, k, 0);
        l->SetComputeRootUnorderedAccessView(2, ours->GetGPUVirtualAddress());
        l->Dispatch(1, 1, 1);
    }
    b.Transition = {ours.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    l->CopyResource(back.Get(), ours.Get());
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    q->Signal(fence.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    back->Map(0, nullptr, reinterpret_cast<void**>(&p));
    int wrong = 0, sameAsGame = 0;
    for (int e = 0; e < 2; ++e) {
        float want[32][4];
        std::memcpy(want, game[e], sizeof(want));
        mv::msaa_focus_constants(want, R, I, P, true, e, fw, fh, cur[e], was[e], e == 1);
        const float* got = reinterpret_cast<const float*>(p + e * mv::kMsaaSlotBytes);
        for (int i = 0; i < kRegs; ++i)
            for (int c = 0; c < 4; ++c) {
                wrong += std::fabs(got[i * 4 + c] - want[i][c]) > 1e-5f * std::max(1.0f, std::fabs(want[i][c])) ? 1 : 0;
                sameAsGame += got[i * 4 + c] == game[e][i][c] ? 1 : 0;
            }
    }
    back->Unmap(0, nullptr);
    const bool ok = wrong == 0 && depthCompiles;
    std::printf(
        "d3d12 multiview gate msaa patch: both eyes' constants on WARP against msaa_focus_constants (the right eye "
        "reset): wrong=%d of %d, depth copy shader compiles=%d -> %s\n",
        wrong, 2 * kRegs * 4, depthCompiles ? 1 : 0, ok ? "PASS" : "CHECK");
    const int changed = 2 * kRegs * 4 - sameAsGame;
    std::printf(
        "d3d12 multiview gate msaa patch control: the game's buffer as it is, %d of %d values differ from ours -> "
        "%s\n",
        changed, 2 * kRegs * 4, changed >= 40 ? "FAIL as it must" : "CHECK");
    check(ok && changed >= 40, "msaa: our GPU patch of the resolve's constants matches the reference for both eyes");
}

// MSAA (b) on WARP, the chain as msaa_again records it: our constants patch, our depth copy (slice 1's sample 0), then
// a resolve of the structure dxil::msaa_resolve_shape takes (cs_5_0 here) over one focus view with our constants: each
// focus pixel the samples' mean of slice 1 blended with the history where last frame's box shows it. Control: the
// game's constants as they are (the eye's viewport and blocks): the focus view isn't written.
constexpr char kTestResolveCs[] = R"(
cbuffer Resolve : register(b0) {
    float2 atlasSize; float blend; float pad0;
    float4x4 inverseViewProj; float4x4 currentViewProj; float4x4 previousViewProj;
    float2 viewportOffset; float2 viewportSize;
};
Texture2DMSArray<float> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float> history : register(t2);
RWTexture2D<float> output : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (float(id.x) >= viewportSize.x || float(id.y) >= viewportSize.y) return;
    const uint2 px = uint2(float2(id.xy) + viewportOffset);
    float c = 0;
    [unroll] for (uint s = 0; s < 4; ++s) c += scene.Load(int3(px, 0), s);
    c *= 0.25;
    const float2 uv = (float2(id.xy) + 0.5) / viewportSize;
    const float4 w = mul(inverseViewProj, float4(uv.x * 2 - 1, (1 - uv.y) * 2 - 1, depth.Load(int3(px, 0)), 1));
    const float4 p = mul(previousViewProj, float4(w.xyz / w.w, 1));
    if (p.w > 1e-5) {
        const float2 q = float2(p.x / p.w * 0.5 + 0.5, 0.5 - p.y / p.w * 0.5) * viewportSize + viewportOffset;
        c = lerp(c, history.Load(int3(q, 0)), blend);
    }
    output[px] = c;
})";
void msaa_resolve_again_checks() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "msaa again: a WARP device");
        return;
    }
    ComPtr<ID3DBlob> patchCs, depthCs, resolveCs, errors, blob;
    if (FAILED(D3DCompile(mv::kMsaaPatchCs, sizeof(mv::kMsaaPatchCs) - 1, "p", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &patchCs, &errors)) ||
        FAILED(D3DCompile(mv::kMsaaDepthCs, sizeof(mv::kMsaaDepthCs) - 1, "d", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &depthCs, &errors)) ||
        FAILED(D3DCompile(kTestResolveCs, sizeof(kTestResolveCs) - 1, "r", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &resolveCs, &errors))) {
        std::printf("%s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        check(false, "msaa again: the shaders compile");
        return;
    }
    // Our root signature as msaa_setup makes it; the resolve's: a root CBV and one table (t0-t2, u0).
    D3D12_DESCRIPTOR_RANGE ours[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 1}};
    D3D12_ROOT_PARAMETER op[4] = {};
    op[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    op[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    op[1].Constants = {1, 0, mv::kMsaaConsts};
    op[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    op[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    op[3].DescriptorTable = {2, ours};
    D3D12_DESCRIPTOR_RANGE game[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0},
                                      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
    D3D12_ROOT_PARAMETER gp[2] = {};
    gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    gp[1].DescriptorTable = {2, game};
    ComPtr<ID3D12RootSignature> ourRoot, gameRoot;
    for (int i = 0; i < 2; ++i) {
        const D3D12_ROOT_SIGNATURE_DESC rd{i ? 2u : 4u, i ? gp : op, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
        dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                 IID_PPV_ARGS(i ? &gameRoot : &ourRoot));
    }
    ComPtr<ID3D12PipelineState> patchPso, depthPso, resolvePso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = ourRoot.Get();
    pd.CS = {patchCs->GetBufferPointer(), patchCs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&patchPso));
    pd.CS = {depthCs->GetBufferPointer(), depthCs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&depthPso));
    pd.pRootSignature = gameRoot.Get();
    pd.CS = {resolveCs->GetBufferPointer(), resolveCs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&resolvePso));
    if (!patchPso || !depthPso || !resolvePso) {
        check(false, "msaa again: the pipelines");
        return;
    }
    constexpr UINT W = 64, H = 16, EW = 32, FW = 16, FH = 8;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto tex = [&](DXGI_FORMAT f, UINT slices, UINT samples, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st,
                   const D3D12_CLEAR_VALUE* cv) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H,
                                    static_cast<UINT16>(slices),        1, f, {samples, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,       fl};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, cv, IID_PPV_ARGS(&r));
        return r;
    };
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 size, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS fl) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  fl};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    ComPtr<ID3D12Resource> scene = tex(DXGI_FORMAT_R32_FLOAT, 2, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                       D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr),
                           msDepth = tex(DXGI_FORMAT_R32_TYPELESS, 2, 4, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                         D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr),
                           depth = tex(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr),
                           hist = tex(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_NONE,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr),
                           out[2] = {tex(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr),
                                     tex(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr)},
                           gameCb = buf(up, 512, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE),
                           ourCb = buf(def, mv::kMsaaSlotBytes, D3D12_RESOURCE_STATE_COMMON,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                           histUp = buf(up, 256 * H, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE),
                           back = buf(rb, 256 * H * 2, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    // The game's constants for the right eye: its viewport, a camera (still: the previous projection the current).
    float regs[32][4] = {};
    const float sx = 0.8f, sy = 0.9f, n = 0.1f, f = 100.0f, A = f / (f - n), B = -n * f / (f - n);
    regs[0][0] = W, regs[0][1] = H, regs[0][2] = 0.5f;
    regs[1][0] = 1 / sx, regs[2][1] = 1 / sy, regs[4][2] = 1, regs[3][3] = 1 / B, regs[4][3] = -A / B;
    regs[9][0] = sx, regs[10][1] = sy, regs[11][2] = A, regs[11][3] = 1, regs[12][2] = B;
    regs[13][0] = EW, regs[13][2] = EW, regs[13][3] = H;
    uint8_t* p = nullptr;
    gameCb->Map(0, nullptr, reinterpret_cast<void**>(&p));
    std::memcpy(p, regs, sizeof(regs));
    gameCb->Unmap(0, nullptr);
    auto histValue = [](UINT x, UINT y) { return static_cast<float>(x + 100 * y); };
    histUp->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const float v = histValue(x, y);
            std::memcpy(p + y * 256 + x * 4, &v, 4);
        }
    histUp->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> heap, rtvs, dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
        rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2}, dd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs));
    dev->CreateDescriptorHeap(&dd, IID_PPV_ARGS(&dsvs));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
               rstep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV),
               dstep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    for (UINT sl = 0; sl < 2; ++sl) {
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R32_FLOAT;
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
        rv.Texture2DMSArray = {sl, 1};
        dev->CreateRenderTargetView(scene.Get(), &rv, {rtvs->GetCPUDescriptorHandleForHeapStart().ptr + sl * rstep});
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
        dv.Texture2DMSArray = {sl, 1};
        dev->CreateDepthStencilView(msDepth.Get(), &dv, {dsvs->GetCPUDescriptorHandleForHeapStart().ptr + sl * dstep});
    }
    const auto at = [&](UINT k) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + k * step};
    };
    const auto gat = [&](UINT k) {
        return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr +
                                           static_cast<UINT64>(k) * step};
    };
    // 0-3: the resolve's table remade (slice 1 of the scene, our depth, our history, our output); 4-5 our depth copy's;
    // 6-9 the control's table (the same views, the game's constants).
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
    sv.Texture2DMSArray = {1, 1};
    D3D12_SHADER_RESOURCE_VIEW_DESC tv = sv;
    tv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    tv.Texture2D = {0, 1, 0, 0.0f};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    for (UINT t = 0; t < 2; ++t) {
        const UINT b0 = t ? 6 : 0;
        dev->CreateShaderResourceView(scene.Get(), &sv, at(b0));
        dev->CreateShaderResourceView(depth.Get(), &tv, at(b0 + 1));
        dev->CreateShaderResourceView(hist.Get(), &tv, at(b0 + 2));
        dev->CreateUnorderedAccessView(out[t].Get(), nullptr, &uv, at(b0 + 3));
    }
    dev->CreateShaderResourceView(msDepth.Get(), &sv, at(4));
    dev->CreateUnorderedAccessView(depth.Get(), nullptr, &uv, at(5));
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    const float slice0[4] = {1, 0, 0, 0}, slice1[4] = {5, 0, 0, 0};
    l->ClearRenderTargetView({rtvs->GetCPUDescriptorHandleForHeapStart().ptr}, slice0, 0, nullptr);
    l->ClearRenderTargetView({rtvs->GetCPUDescriptorHandleForHeapStart().ptr + rstep}, slice1, 0, nullptr);
    l->ClearDepthStencilView({dsvs->GetCPUDescriptorHandleForHeapStart().ptr}, D3D12_CLEAR_FLAG_DEPTH, 0.9f, 0, 0,
                             nullptr);
    l->ClearDepthStencilView({dsvs->GetCPUDescriptorHandleForHeapStart().ptr + dstep}, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0,
                             0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION hdst{hist.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        hsrc{histUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    hsrc.PlacedFootprint = {0, {DXGI_FORMAT_R32_FLOAT, W, H, 1, 256}};
    l->CopyTextureRegion(&hdst, 0, 0, 0, &hsrc, nullptr);
    D3D12_RESOURCE_BARRIER bs[4] = {};
    bs[0].Transition = {scene.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    bs[1].Transition = {msDepth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    bs[2].Transition = {hist.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    bs[3].Transition = {ourCb.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    l->ResourceBarrier(4, bs);
    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    // Ours: the patch (right eye: its offset past the split), the depth copy.
    const float cur[2][4] = {{2, 2, 0.5f, -0.5f}, {2, 2, -0.5f, 0.5f}},
                was[2][4] = {{2, 2, 0.5f, -0.5f}, {2, 2, -0.45f, 0.4f}};
    uint32_t k[mv::kMsaaConsts] = {};
    k[0] = 13, k[1] = 1, k[2] = 9, k[3] = 14, k[4] = 1, k[5] = 0, k[6] = 0;
    const float k2[4] = {FW, FH, EW * 0.5f, 0};
    std::memcpy(&k[8], k2, 16);
    std::memcpy(&k[12], cur, 32);
    std::memcpy(&k[20], was, 32);
    l->SetComputeRootSignature(ourRoot.Get());
    l->SetPipelineState(patchPso.Get());
    l->SetComputeRootConstantBufferView(0, gameCb->GetGPUVirtualAddress());
    l->SetComputeRoot32BitConstants(1, mv::kMsaaConsts, k, 0);
    l->SetComputeRootUnorderedAccessView(2, ourCb->GetGPUVirtualAddress());
    l->Dispatch(1, 1, 1);
    l->SetPipelineState(depthPso.Get());
    l->SetComputeRootDescriptorTable(3, gat(4));
    l->Dispatch((2 * FW + 7) / 8, (FH + 7) / 8, 1);
    bs[0].Transition = {ourCb.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
    bs[1].Transition = {depth.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    l->ResourceBarrier(2, bs);
    // The resolve again with ours (one focus view), and the control with the game's constants.
    l->SetComputeRootSignature(gameRoot.Get());
    l->SetPipelineState(resolvePso.Get());
    l->SetComputeRootConstantBufferView(0, ourCb->GetGPUVirtualAddress());
    l->SetComputeRootDescriptorTable(1, gat(0));
    l->Dispatch((FW + 7) / 8, (FH + 7) / 8, 1);
    l->SetComputeRootConstantBufferView(0, gameCb->GetGPUVirtualAddress());
    l->SetComputeRootDescriptorTable(1, gat(6));
    l->Dispatch((FW + 7) / 8, (FH + 7) / 8, 1);
    for (int t = 0; t < 2; ++t) {
        bs[t].Transition = {out[t].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    }
    bs[2].Transition = {ourCb.Get(), 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON};
    l->ResourceBarrier(3, bs);
    for (int t = 0; t < 2; ++t) {
        D3D12_TEXTURE_COPY_LOCATION bd{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            from{out[t].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        bd.PlacedFootprint = {static_cast<UINT64>(256 * H * t), {DXGI_FORMAT_R32_FLOAT, W, H, 1, 256}};
        l->CopyTextureRegion(&bd, 0, 0, 0, &from, nullptr);
    }
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    q->Signal(fence.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    // Expected: the right focus view (x FW..2FW): 0.5 x 5 (slice 1's samples) + 0.5 x the history where last frame's
    // box shows the point (the reference: msaa_focus_constants and the shader's own math on the CPU).
    float patched[32][4];
    std::memcpy(patched, regs, sizeof(regs));
    mv::msaa_focus_constants(patched, 13, 1, 9, true, 1, FW, FH, cur[1], was[1], false);
    back->Map(0, nullptr, reinterpret_cast<void**>(&p));
    int wrong = 0, controlRight = 0;
    for (UINT y = 0; y < FH; ++y)
        for (UINT x = 0; x < FW; ++x) {
            const float u = (x + 0.5f) / FW, v = (y + 0.5f) / FH;
            const float in[4] = {u * 2 - 1, (1 - v) * 2 - 1, 0.5f, 1};
            float wp[4] = {}, pp[4] = {};
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) wp[r] += patched[1 + c][r] * in[c];
            const float w3[4] = {wp[0] / wp[3], wp[1] / wp[3], wp[2] / wp[3], 1};
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) pp[r] += patched[9 + c][r] * w3[c];
            const float qx = (pp[0] / pp[3] * 0.5f + 0.5f) * FW + FW, qy = (0.5f - pp[1] / pp[3] * 0.5f) * FH;
            float got, ctl;
            std::memcpy(&got, p + y * 256 + (FW + x) * 4, 4);
            std::memcpy(&ctl, p + 256 * H + y * 256 + (FW + x) * 4, 4);
            bool match = false;
            for (const float e : {-1e-3f, 0.0f, 1e-3f}) {
                const int hx = static_cast<int>(qx + e), hy = static_cast<int>(qy + e);
                const float want =
                    0.5f * 5 + 0.5f * (hx >= 0 && hy >= 0 && hx < static_cast<int>(W) && hy < static_cast<int>(H)
                                           ? histValue(hx, hy)
                                           : 0.0f);
                match = match || std::fabs(got - want) < 1e-3f;
            }
            wrong += match ? 0 : 1;
            controlRight += ctl != 0 ? 1 : 0;
        }
    back->Unmap(0, nullptr);
    const bool ok = wrong == 0;
    std::printf(
        "d3d12 multiview gate msaa again: the right focus view (%ux%u) on WARP from our constants, our depth and "
        "slice 1: wrong=%d -> %s\n",
        FW, FH, wrong, ok ? "PASS" : "CHECK");
    std::printf(
        "d3d12 multiview gate msaa again control: the game's constants as they are, %d of %u focus pixels written -> "
        "%s\n",
        controlRight, FW * FH, controlRight == 0 ? "FAIL as it must" : "CHECK");
    check(ok && controlRight == 0,
          "msaa: the game's resolve made again with our constants fills a focus view from slice 1 and our history");
}

}  // namespace mv12test
