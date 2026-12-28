// The live eyes gates for eyes, DLAA and focus quality.
#include "multiview/live_eyes_dlaa_quality.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {


// Live eyes (d3d12_multiview_live_eyes.h) through the real hooks: the share 0.5 asked, the next stereo pass draws the
// eyes into the region (32x32 of each 64x64 eye, packed: the right eye at x 32), equal to the eyes a game of that eye
// size draws; the focus views (slice 1) the same bytes as at the launch size; outside the region cleared to 0 at the
// pass's first draw; the composed frame's region 0.5. Control: the share back to 1, the region's reference no longer
// matches (the eyes at the launch size again, as before).
void live_eyes_gate(Run& r, ID3D12Resource* colour, const mv::Geometry& g, const std::function<void()>& stereoPass,
                    const std::function<int(const char*)>& errors) {
    auto wrong_at = [&](const std::vector<float>& eyes, UINT ew, UINT eh, bool outsideZero) {
        int wrong = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &eyes[(y * kAtlasW + x) * 4];
                if (x >= 2 * ew || y >= eh) {  // outside the region
                    wrong += outsideZero && c[0] != 0.0f ? 1 : 0;
                    continue;
                }
                const UINT lx = x % ew;
                const bool in = lx >= ew / 4 && lx < ew / 2 && y >= eh / 2 && y < eh * 3 / 4;
                wrong += (in ? close_to(c[0], x + 0.5, 1e-3) && close_to(c[1], y + 0.5, 1e-3) : c[0] == -1.0f) ? 0 : 1;
            }
        return wrong;
    };
    mv::frame_from(g, 1.0, 0);  // (the launch size's focus views, the reference)
    stereoPass();
    const std::vector<float> launchFocus = read_slice(r, colour, 1);
    mv::live_eyes_for_tests(true);
    mv::live_eyes_settle(1);
    {  // Hold: with focus textures off a list reads the latest geometry, not its frame's: the launch size holds.
        mv::set_eye_region(0.5, 0.5);
        mv::frame_from(g, 1.0, 0);
        stereoPass();
        float hx = 0, hy = 0;
        const int launchWrong = wrong_at(read_slice(r, colour, 0), kEye, kEye, false);
        const bool held = !mv::drawn_eye_region(hx, hy) && launchWrong == 0;
        std::printf(
            "d3d12 multiview gate live-eyes no slots: focus textures off, eyes at the launch size wrong=%d, "
            "region %.2f -> %s\n",
            launchWrong, hx, held ? "PASS" : "CHECK");
        check(held, "live eyes: focus textures off: held at the launch size (no drawn/composed mismatch)");
        log_print("live eyes: held at the launch size");
        mv::set_eye_region(1, 1);
        mv::frame_from(g, 1.0, 0);
    }
    mv::set_focus_textures(true);  // (per-frame geometry slots: a list's region is its frame's)
    mv::focus_textures_settle_ms(0);
    uint64_t scaled0 = 0, cleared0 = 0, scaled1 = 0, cleared1 = 0;
    const bool taken = mv::set_eye_region(0.5, 0.5);
    mv::live_eyes_counts(scaled0, cleared0);
    mv::frame_from(g, 1.0, 0);  // (the focus fits slice 1: its focus textures made for the region, live that frame)
    stereoPass();
    const std::vector<float> eyes = read_slice(r, colour, 0);
    const std::vector<float> focus = read_slice(r, colour, 1);
    mv::live_eyes_counts(scaled1, cleared1);
    const int wrongLive = wrong_at(eyes, kEye / 2, kEye / 2, true);
    const bool sameFocus = focus.size() == launchFocus.size() &&
                           std::memcmp(focus.data(), launchFocus.data(), focus.size() * sizeof(float)) == 0;
    ID3D12Resource* img = nullptr;
    D3D12_RESOURCE_STATES ist{};
    mv::debug_image(img, ist);
    float fx = 0, fy = 0;
    const bool drawn = mv::drawn_eye_region(fx, fy);
    const int errs = errors("live eyes at 50%");
    const bool ok = taken && wrongLive == 0 && sameFocus && scaled1 > scaled0 && cleared1 > cleared0 && errs == 0;
    std::printf(
        "d3d12 multiview gate live-eyes: share 0.5 taken=%d, eyes 32x32 packed wrong=%d (outside 0), focus "
        "byte-identical=%d, passes scaled=%llu clears=%llu, drawn region=%d %.2fx%.2f, debug errors=%d -> %s\n",
        taken ? 1 : 0, wrongLive, sameFocus ? 1 : 0, static_cast<unsigned long long>(scaled1 - scaled0),
        static_cast<unsigned long long>(cleared1 - cleared0), drawn ? 1 : 0, fx, fy, errs,
        ok ? "PASS" : "CHECK (see the FAIL lines)");
    check(ok,
          "live eyes: the eyes drawn into the region as a game of that size draws them, the focus views unchanged, "
          "outside cleared, no debug layer error");
    std::printf("d3d12 multiview gate live-eyes region: drawn_eye_region=%d %.3f x %.3f -> %s\n", drawn ? 1 : 0, fx, fy,
                drawn && fx == 0.5f && fy == 0.5f ? "PASS" : "CHECK (the composed frame's region)");
    check(drawn && fx == 0.5f && fy == 0.5f, "live eyes: the composed frame's region is the one it was drawn with");
    // Control: back at the launch size the same reference misses (the eyes are where today's path draws them).
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 1.0, 0);
    stereoPass();
    const std::vector<float> back = read_slice(r, colour, 0);
    const int wrongBack = wrong_at(back, kEye / 2, kEye / 2, false);
    const int launchWrong = wrong_at(back, kEye, kEye, false);
    std::printf(
        "d3d12 multiview gate live-eyes control: the share back to 1, the region's reference wrong=%d (launch "
        "reference wrong=%d) -> %s\n",
        wrongBack, launchWrong, wrongBack > 0 && launchWrong == 0 ? "FAIL as it must" : "CHECK");
    check(wrongBack > 0 && launchWrong == 0, "live eyes: the control: at the launch size the eyes are drawn as before");
    mv::frame_from(g, 1.0, 0);
    mv::debug_image(img, ist);  // (the control's pass composed here: the gates after this see no pending image)
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    log_print("d3d12 multiview: live eyes:");
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

// Live eyes with the game's own DLAA (ACE's frame, its evaluation stood in for): the stereo pass draws the eyes into
// the region; the game copies each eye's launch box out of the atlas into a texture of that eye (ACE's dlss_*_viewN),
// evaluates (the stub: told the parameters live_dlss puts right through list_eye_region, then an identity upscale of
// the whole launch-size texture, then the game's values back), and copies the output's launch box back into the room
// at e x the launch width. At 100/75/50%: the inputs' corner is what a render at that size draws and the rest 0 (safe:
// black, far, no motion), the jitter told x the share and a reset once per eye on the change, the game's values back
// after, the output only in the region, the focus byte-identical at every share; 100% byte-identical to the key off.
// Controls: the copies not moved, the jitter not scaled, the reset not told, the values not put back.
void live_dlaa_gate(Run& r, ID3D12Resource* colour, const mv::Geometry& g, const std::function<void()>& stereoPass,
                    const std::function<int(const char*)>& errors) {
    namespace ld = simqvfr::live_dlss;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC ed{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 kEye,
                                 kEye,
                                 1,
                                 1,
                                 DXGI_FORMAT_R32G32B32A32_FLOAT,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> in[2], out[2];
    for (int e = 0; e < 2; ++e) {
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ed, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&in[e]));
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ed, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&out[e]));
    }
    errors("live dlaa: its eye textures made");  // (WARP's validation on a texture made right before its use: named)
    struct Told {
        float jitter[2] = {};
        int reset = 0;
        bool restored = true;
        ld::Region region;
    };
    ld::EyeSeen seen[2];
    ld::Controls controls;
    ld::Told game;
    game.jitter[0] = 0.25f, game.jitter[1] = -0.3889f;
    struct Bag {
        float f[4] = {};
        int reset = 0;
        void set_f(ld::Key k, float v) { f[k] = v; }
        void set_i(ld::Key, int v) { reset = v; }
    };
    auto tex_of = [&](ID3D12Resource* t) {  // (one eye texture, kEye x kEye RGBA32F, in COPY_DEST)
        UINT w = 0, h = 0;
        const std::vector<uint8_t> b = read_sub0(r, t, D3D12_RESOURCE_STATE_COPY_DEST, 16, w, h);
        std::vector<float> f(b.size() / 4);
        std::memcpy(f.data(), b.data(), b.size());
        return f;
    };
    // The game's part of the frame after its stereo pass: copies out, the evaluations, copies back.
    auto frame = [&](Told(&told)[2]) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {colour, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &b);
        for (UINT e = 0; e < 2; ++e) {
            D3D12_TEXTURE_COPY_LOCATION dst{in[e].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION src{colour, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            const D3D12_BOX box{e * kEye, 0, 0, (e + 1) * kEye, kEye, 1};
            r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
        for (int e = 0; e < 2; ++e) {  // the evaluation: told, upscaled (identity), the game's values back
            uint32_t v[4] = {};
            Bag bag;
            bag.f[ld::kJitterX] = game.jitter[0], bag.f[ld::kJitterY] = game.jitter[1];
            bag.f[ld::kMvScaleX] = bag.f[ld::kMvScaleY] = 1;
            ld::Region rg;
            if (mv::list_eye_region(r.list.Get(), v[0], v[1], v[2], v[3])) rg = {v[0], v[1], v[2], v[3]};
            const ld::Fix fix = ld::plan(rg, game, seen[e], controls);
            ld::apply(bag, fix);
            told[e].jitter[0] = bag.f[ld::kJitterX], told[e].jitter[1] = bag.f[ld::kJitterY];
            told[e].reset = bag.reset, told[e].region = rg;
            D3D12_RESOURCE_BARRIER t{};
            t.Transition = {in[e].Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &t);
            r.list->CopyResource(out[e].Get(), in[e].Get());
            std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
            r.list->ResourceBarrier(1, &t);
            ld::restore(bag, game, fix, controls);
            told[e].restored = bag.f[ld::kJitterX] == game.jitter[0] && bag.f[ld::kJitterY] == game.jitter[1] &&
                               bag.reset == game.reset;
        }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        r.list->ResourceBarrier(1, &b);
        for (UINT e = 0; e < 2; ++e) {
            D3D12_RESOURCE_BARRIER t{};
            t.Transition = {out[e].Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &t);
            D3D12_TEXTURE_COPY_LOCATION dst{colour, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION src{out[e].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            const D3D12_BOX box{0, 0, 0, kEye, kEye, 1};
            r.list->CopyTextureRegion(&dst, e * kEye, 0, 0, &src, &box);
            std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
            r.list->ResourceBarrier(1, &t);
        }
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    // What a render at eye size w x h draws at pixel (x, y) of eye e's region (the stereo pass's quad, -1 elsewhere).
    auto drawn = [](UINT e, UINT x, UINT y, UINT w, UINT h, float& c0, float& c1) {
        const bool quad = x >= w / 4 && x < w / 2 && y >= h / 2 && y < h * 3 / 4;
        c0 = quad ? static_cast<float>(e * w + x + 0.5) : -1.0f;
        c1 = quad ? static_cast<float>(y + 0.5) : -1.0f;
    };
    struct Shot {
        std::vector<float> in[2], out[2], room, focus;
        Told told[2];
    };
    auto run = [&](double share) {
        mv::set_eye_region(share, share);
        mv::frame_from(g, 1.0, 0);
        stereoPass();
        Shot sh;
        frame(sh.told);
        for (int e = 0; e < 2; ++e) sh.in[e] = tex_of(in[e].Get()), sh.out[e] = tex_of(out[e].Get());
        sh.room = read_slice(r, colour, 0);
        sh.focus = read_slice(r, colour, 1);
        return sh;
    };
    // Wrong pixels: the inputs' corner against a render at the region's size, their outside against 0; the room's
    // region the same render, its outside 0.
    auto wrong_of = [&](const Shot& sh, UINT w, UINT h, int& inWrong, int& roomWrong) {
        inWrong = roomWrong = 0;
        for (UINT e = 0; e < 2; ++e)
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = 0; x < kEye; ++x) {
                    const float* c = &sh.in[e][(y * kEye + x) * 4];
                    float c0 = 0, c1 = 0;
                    if (x < w && y < h) drawn(e, x, y, w, h, c0, c1);
                    inWrong += c[0] == c0 && c[1] == c1 ? 0 : 1;
                }
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &sh.room[(y * kAtlasW + x) * 4];
                float c0 = 0, c1 = 0;
                if (x < 2 * w && y < h) {
                    drawn(x / w, x % w, y, w, h, c0, c1);
                    roomWrong += c[0] == c0 && c[1] == c1 ? 0 : 1;
                } else {  // (outside: the pass's whole clear (-1) or our outside clear (0), never a copied pixel)
                    roomWrong += (c[0] == 0.0f || c[0] == -1.0f) && (c[1] == 0.0f || c[1] == -1.0f) ? 0 : 1;
                }
            }
    };
    mv::live_eyes_for_tests(true);
    mv::live_eyes_settle(1);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    const Shot launch = run(1.0);
    bool allOk = true;
    const double shares[] = {0.75, 0.5, 0.5, 1.0};
    for (size_t i = 0; i < std::size(shares); ++i) {
        const double share = shares[i];
        uint64_t m0 = 0, c0 = 0, m1 = 0, c1 = 0;
        mv::live_eye_counts(m0, c0);
        const Shot sh = run(share);
        mv::live_eye_counts(m1, c1);
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, share, share);
        const UINT w = le.on() ? le.w : kEye, h = le.on() ? le.h : kEye;
        int inWrong = 0, roomWrong = 0;
        wrong_of(sh, w, h, inWrong, roomWrong);
        const bool changed = i == 0 || shares[i] != shares[i - 1];
        bool toldOk = true;
        for (const Told& t : sh.told) {
            const float fx = static_cast<float>(t.region.fx()), fy = static_cast<float>(t.region.fy());
            toldOk = toldOk && t.region.launchW == kEye && (le.on() ? t.region.w == w : !t.region.on()) &&
                     t.jitter[0] == static_cast<float>(game.jitter[0] * static_cast<double>(fx)) &&
                     t.jitter[1] == static_cast<float>(game.jitter[1] * static_cast<double>(fy)) &&
                     t.reset == (changed ? 1 : 0) && t.restored;
        }
        const bool focusSame = sh.focus == launch.focus;
        const bool counts = le.on() ? m1 - m0 == 4 && (changed ? c1 - c0 == 2 : c1 == c0) : m1 == m0 && c1 == c0;
        const int errs = errors("live dlaa");
        const bool ok = inWrong == 0 && roomWrong == 0 && toldOk && focusSame && counts && errs == 0;
        allOk = allOk && ok;
        std::printf(
            "d3d12 multiview gate live-dlaa %.0f%%: region %ux%u, inputs wrong=%d (corner a render at that size, "
            "outside 0), room wrong=%d (output only in the region), told jitter %.4f,%.4f reset %d,%d restored %d,%d, "
            "focus byte-identical=%d, eye copies moved %llu, eye textures cleared %llu, debug errors=%d -> %s\n",
            share * 100, w, h, inWrong, roomWrong, sh.told[0].jitter[0], sh.told[0].jitter[1], sh.told[0].reset,
            sh.told[1].reset, sh.told[0].restored ? 1 : 0, sh.told[1].restored ? 1 : 0, focusSame ? 1 : 0,
            static_cast<unsigned long long>(m1 - m0), static_cast<unsigned long long>(c1 - c0), errs,
            ok ? "PASS" : "CHECK");
        check(ok,
              "live dlaa: the inputs' corner a render at the region's size, outside 0, the jitter and reset told, "
              "the game's values back, the output only in the region, the focus unchanged");
    }
    // 100% against the key off: every byte the same (the eye textures, the room, the focus).
    const Shot on100 = run(1.0);
    mv::live_eyes_for_tests(false);
    const Shot off100 = run(1.0);
    mv::live_eyes_for_tests(true);
    const bool same = on100.in[0] == off100.in[0] && on100.in[1] == off100.in[1] && on100.out[0] == off100.out[0] &&
                      on100.out[1] == off100.out[1] && on100.room == off100.room && on100.focus == off100.focus;
    std::printf("d3d12 multiview gate live-dlaa 100%% against the key off: byte-identical=%d -> %s\n", same ? 1 : 0,
                same ? "PASS" : "CHECK");
    check(same, "live dlaa: at the launch size the frame is the key off's, byte for byte");
    // Controls, each at 50% after a 100% frame (a change): one part left out each time.
    auto control = [&](const char* name, auto&& setup, auto&& undo, auto&& failed) {
        run(1.0);
        setup();
        const Shot sh = run(0.5);
        undo();
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, 0.5, 0.5);
        int inWrong = 0, roomWrong = 0;
        wrong_of(sh, le.w, le.h, inWrong, roomWrong);
        const bool fails = failed(sh, inWrong, roomWrong);
        std::printf(
            "d3d12 multiview gate live-dlaa control %s: inputs wrong=%d room wrong=%d jitter %.4f reset %d "
            "restored %d -> %s\n",
            name, inWrong, roomWrong, sh.told[1].jitter[0], sh.told[1].reset, sh.told[1].restored ? 1 : 0,
            fails ? "FAIL as it must" : "CHECK (the control didn't fail)");
        check(fails, (std::string("live dlaa: the control fails: ") + name).c_str());
    };
    control(
        "copies not moved", [] { mv::live_eye_copy_old_for_tests(true); },
        [] { mv::live_eye_copy_old_for_tests(false); },
        [](const Shot&, int inWrong, int roomWrong) { return inWrong > 0 && roomWrong > 0; });
    control(
        "jitter not scaled", [&] { controls.jitter = false; }, [&] { controls.jitter = true; },
        [&](const Shot& sh, int, int) { return sh.told[1].jitter[0] == game.jitter[0]; });
    control(
        "reset not told", [&] { controls.reset = false; }, [&] { controls.reset = true; },
        [&](const Shot& sh, int, int) { return sh.told[1].reset == 0; });
    control(
        "parameters not restored", [&] { controls.restore = false; }, [&] { controls.restore = true; },
        [&](const Shot& sh, int, int) { return !sh.told[1].restored; });
    std::printf("d3d12 multiview gate live-dlaa: all shares -> %s\n", allOk ? "PASS" : "CHECK (see the lines above)");
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 1.0, 0);
    stereoPass();
    ID3D12Resource* img = nullptr;
    D3D12_RESOURCE_STATES ist{};
    mv::debug_image(img, ist);  // (no pending image for the gates after this)
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    log_print("d3d12 multiview: live eyes: eye texture");
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

// Live eyes with focus quality (both on at once): a render share below 1 or a live share below 1 makes the focus
// textures; the focus views' sizes and pixels come from the launch eye, the same at every live share; the core's focus
// jitter and the texture detail rows don't move with the region; a change of both settles with one set made, and the
// image held below DLAA doesn't hold the live eyes (nor they it).
void live_quality_gate(Run& r, ID3D12Resource* colour, const mv::Geometry& g, const std::function<void()>& stereoPass,
                       const std::function<int(const char*)>& errors) {
    struct Shot {
        mv::Geometry now;
        std::vector<float> focus;  // the focus views as drawn, both side by side (2 x focusW by focusH)
        std::vector<float> eyes;   // slice 0
        bool texture = false;
    };
    auto settle = [&](float rs, double live, int n) {
        mv::set_eye_region(live, live);
        mv::Geometry x = g;
        x.renderScale = rs;
        for (int k = 0; k < n; ++k) {
            mv::frame_from(x, 1.0, 0);
            stereoPass();
        }
    };
    auto shot = [&](float rs, double live) {
        settle(rs, live, 4);
        Shot s;
        mv::geometry_latest(s.now);
        const UINT fw = s.now.focusW, fh = s.now.focusH;
        std::vector<float> all;
        UINT w = kAtlasW, h = kEye;
        if (ID3D12Resource* t = mv::focus_texture_of(colour)) {
            s.texture = true;
            const std::vector<uint8_t> b = read_sub0(r, t, D3D12_RESOURCE_STATE_COMMON, 16, w, h);
            all.resize(b.size() / 4);
            std::memcpy(all.data(), b.data(), b.size());
        } else {
            all = read_slice(r, colour, 1);
        }
        for (UINT y = 0; y < fh && y < h; ++y)
            for (UINT xx = 0; xx < 2 * fw && xx < w; ++xx)
                for (int c = 0; c < 4; ++c) s.focus.push_back(all[(size_t(y) * w + xx) * 4 + c]);
        s.eyes = read_slice(r, colour, 0);
        return s;
    };
    auto same = [](const std::vector<float>& a, const std::vector<float>& b) {
        return a.size() == b.size() && !a.empty() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
    };
    mv::live_eyes_for_tests(true);
    mv::live_eyes_settle(1);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::focus_upscale_gate_open_for_tests(true);  // (no focus AA here: below DLAA by the sizes alone)
    settle(1.0f, 1.0, 4);                         // (the launch size, the focus in slice 1: no set)

    // 5: both settings changed at once settle with one set made; the image held below DLAA (no focus AA ran) doesn't
    // keep the eyes at the launch size. Control: the same change in two steps makes two sets.
    const uint64_t made0 = mv::count(mv::kFocusTexturesMade);
    settle(0.5f, 0.5, 6);
    mv::Geometry both;
    mv::geometry_latest(both);
    const uint64_t madeBoth = mv::count(mv::kFocusTexturesMade) - made0;
    const std::string bothLive = log_last_here("live eyes: on");
    settle(1.0f, 1.0, 4);
    const uint64_t made1 = mv::count(mv::kFocusTexturesMade);
    settle(1.0f, 0.5, 4);
    settle(0.5f, 0.5, 4);
    const uint64_t madeSteps = mv::count(mv::kFocusTexturesMade) - made1;
    const int bErr = errors("live eyes with focus quality: both at once");
    const bool bOk =
        madeBoth == 1 && both.liveW == kEye / 2 && both.companion && both.focusW == 16 && both.outW == 32 && bErr == 0;
    std::printf(
        "d3d12 multiview gate live-quality settle: 50%% render + 50%% live at once: sets made=%llu, live %ux%u, "
        "drawn %ux%u out %ux%u companion=%d, errors=%d -> %s\n",
        static_cast<unsigned long long>(madeBoth), both.liveW, both.liveH, both.focusW, both.focusH, both.outW,
        both.outH, both.companion ? 1 : 0, bErr, bOk ? "PASS" : "CHECK (see the numbers)");
    std::printf("     log: %s\n", bothLive.c_str());
    std::printf(
        "d3d12 multiview gate live-quality settle control: the same change in two steps, sets made=%llu -> %s\n",
        static_cast<unsigned long long>(madeSteps), madeSteps == 2 ? "FAIL as it must" : "CHECK");
    check(bOk && madeSteps == 2,
          "live eyes + focus quality: a change of both settles once (one set), the eyes live while the image is held");

    // 1 and 2: the focus textures for a render share or a live share below 1, both; the focus views' sizes and
    // pixels the same at 100/75/50% live eyes, at 100% and 50% render. Control: the eyes do change.
    bool sizesSame = true, pixelsSame = true, needRight = true;
    int focusWrong = 0;
    std::string table;
    std::vector<float> eyesFull, eyesLive;
    for (const float rs : {1.0f, 0.5f}) {
        Shot base;
        for (const double live : {1.0, 0.75, 0.5}) {
            const Shot s = shot(rs, live);
            if (live == 1.0) base = s;
            sizesSame = sizesSame && s.now.focusW == base.now.focusW && s.now.focusH == base.now.focusH &&
                        s.now.outW == base.now.outW && s.now.outH == base.now.outH;
            pixelsSame = pixelsSame && same(s.focus, base.focus);
            needRight = needRight && s.now.companion == (rs < 1.0f || live < 1.0) && s.texture == s.now.companion;
            mv::Geometry drawn = s.now;
            focusWrong += wrong_focus_in(s.focus, 2 * drawn.focusW, drawn.focusH, drawn);
            if (rs == 1.0f && live == 1.0) eyesFull = s.eyes;
            if (rs == 1.0f && live == 0.75) eyesLive = s.eyes;
            char t[160];
            std::snprintf(t, sizeof(t), " [%.0f%%/%.0f%%: drawn %ux%u out %ux%u live %ux%u tex=%d]", rs * 100.0,
                          live * 100.0, s.now.focusW, s.now.focusH, s.now.outW, s.now.outH, s.now.liveW, s.now.liveH,
                          s.texture ? 1 : 0);
            table += t;
        }
    }
    const int sErr = errors("live eyes with focus quality: sizes");
    const bool sOk = sizesSame && pixelsSame && needRight && focusWrong == 0 && sErr == 0;
    std::printf(
        "d3d12 multiview gate live-quality focus: sizes same=%d pixels byte-identical=%d textures as needed=%d "
        "focus wrong=%d errors=%d -> %s\n     %s\n",
        sizesSame, pixelsSame, needRight, focusWrong, sErr, sOk ? "PASS" : "CHECK (see the numbers)", table.c_str());
    std::printf("d3d12 multiview gate live-quality focus control: the eyes at 75%% live vs 100%%, same=%d -> %s\n",
                same(eyesFull, eyesLive),
                !same(eyesFull, eyesLive) ? "FAIL as it must" : "CHECK (the region did nothing)");
    check(sOk && !same(eyesFull, eyesLive),
          "live eyes + focus quality: the focus views from the launch eye at every live share, textures for either");

    // 3 and 4: at 50% render the core's jitter shifts (32 phases) the same with the eyes live, rows 2-5 moved with
    // them; the texture detail rows (6.y eyes, 6.z focus) the same. Control: a jitter measured in live pixels (half)
    // gives other shifts.
    const float eyeJ[1][2] = {{0.2f, -0.1f}}, halfJ[1][2] = {{0.1f, -0.05f}};
    mv::set_focus_aa_for_tests(true, 0);
    mv::set_focus_mip_twins(true);
    auto shifts = [&](double live, const float (*j)[2], int& rowsOff, std::vector<float>& mipRows) {
        mv::jitter_sequence_for_tests(1, j, 1, 16);
        settle(0.5f, live, 4);
        std::set<std::pair<float, float>> out;
        for (int k = 0; k < 32; ++k) {
            settle(0.5f, live, 1);
            mv::Geometry now;
            mv::geometry_latest(now);
            if (!now.coreShift) ++rowsOff;
            out.insert({now.shift[0][0], now.shift[0][1]});
            float f1[mv::kRows * 4], base[mv::kRows * 4];
            if (!mv::slot_rows(1, f1)) ++rowsOff;
            mv::Geometry plain = now;
            plain.coreShift = false;
            std::memset(plain.shift, 0, sizeof(plain.shift));
            mv::remap_rows(plain, true, base);
            if (std::fabs(f1[10] - (base[10] - now.shift[0][0] * base[12])) > 1e-4 ||
                std::fabs(f1[11] - (base[11] - now.shift[0][1] * base[13])) > 1e-4)
                ++rowsOff;
            if (k == 0)
                for (uint32_t v : {0u, 1u, 2u, 3u, 4u, 5u}) {
                    float rr[mv::kRows * 4];
                    if (mv::slot_rows(v, rr)) mipRows.insert(mipRows.end(), rr + 24, rr + 28);
                }
        }
        return out;
    };
    int offFull = 0, offLive = 0, offHalf = 0;
    std::vector<float> mipFull, mipLive, mipHalf;
    const auto sFull = shifts(1.0, eyeJ, offFull, mipFull), sLive = shifts(0.5, eyeJ, offLive, mipLive),
               sHalf = shifts(1.0, halfJ, offHalf, mipHalf);
    const int jErr = errors("live eyes with focus quality: jitter");
    const bool jOk =
        sFull.size() == 32 && sFull == sLive && offFull == 0 && offLive == 0 && same(mipFull, mipLive) && jErr == 0;
    std::printf(
        "d3d12 multiview gate live-quality jitter: shifts at 100%% live %zu, at 50%% live %zu, same=%d; rows 2-5 off "
        "%d/%d; row 6 (texture detail) same=%d (%zu values); errors=%d -> %s\n",
        sFull.size(), sLive.size(), sFull == sLive, offFull, offLive, same(mipFull, mipLive), mipFull.size(), jErr,
        jOk ? "PASS" : "CHECK (see the numbers)");
    std::printf(
        "d3d12 multiview gate live-quality jitter control: the eyes' jitter taken in live pixels (half), shifts "
        "same=%d -> %s\n",
        sHalf == sFull, sHalf != sFull ? "FAIL as it must" : "CHECK (the jitter's scale didn't matter)");
    check(jOk && sHalf != sFull,
          "live eyes + focus quality: the core's focus jitter and texture detail don't move with the region");

    mv::set_focus_aa_for_tests(false, 0);
    mv::jitter_sequence_for_tests(1, eyeJ, 1, 0);
    mv::set_focus_mip_twins(false);
    settle(1.0f, 1.0, 4);
    mv::focus_upscale_gate_open_for_tests(false);
    ID3D12Resource* img = nullptr;
    D3D12_RESOURCE_STATES ist{};
    mv::debug_image(img, ist);  // (no pending image for the gates after this)
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

}  // namespace mv12test
