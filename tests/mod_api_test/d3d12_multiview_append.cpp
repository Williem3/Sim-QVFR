// mod_api_test: the D3D12 multi-view service's append to ABI 1, as older cores and mods meet it.

#include "common.h"

#include "engine/d3d12_multiview_framegen_logic.h"

using namespace mod_api_test_impl;

// The D3D12 multi-view service (appended 2026-12-20): an older core's table (2.0.4's, ending at texture_widened, or
// one ending at the upscaler service's upscale_stop) doesn't reach the entry, so a mod reading it as far as `size` sees
// "not offered"; the core's own table offers a full table; and nothing of it runs in a process where no mod started it
// (every mod built before it: behaviour as before).
void d3d12_multiview_append() {
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    constexpr std::uint32_t old204 =
        static_cast<std::uint32_t>(offsetof(SqvfrHost, texture_widened) + sizeof(SqvfrHost::texture_widened));
    constexpr std::uint32_t upscaler =
        static_cast<std::uint32_t>(offsetof(SqvfrHost, upscale_stop) + sizeof(SqvfrHost::upscale_stop));
    const std::size_t end = offsetof(SqvfrHost, d3d12_multiview) + sizeof(SqvfrHost::d3d12_multiview);
    check(end > upscaler && upscaler > old204 && end == sizeof(SqvfrHost) &&
              offsetof(SqvfrHost, d3d12_multiview) == upscaler,
          "d3d12_multiview: appended right after the upscaler service's last entry (upscale_stop), the table's new end");
    SqvfrHost older = h;
    older.size = old204;
    SqvfrHost beforeIt = h;
    beforeIt.size = upscaler;
    check(older.size < end && beforeIt.size < end && sqvfr::d3d12_multiview(&beforeIt) == nullptr,
          "d3d12_multiview: a 2.0.4 core's table, and one ending at upscale_stop, don't reach it (a mod then answers "
          "its default: not offered)");
    const SqvfrD3D12MultiView* t = h.d3d12_multiview ? h.d3d12_multiview() : nullptr;
    check(
        t && t->size == sizeof(SqvfrD3D12MultiView) && t->early && t->session && t->frame && t->debug_image && t->count,
        "d3d12_multiview: the core's own table offers every entry");
    check(!simqvfr::mv12::running() && t && t->count(SQVFR_MV12_ROOM_TEXTURES) == 0 &&
              t->count(SQVFR_MV12_ROOTS_APPENDED) == 0 && t->count(999) == 0,
          "d3d12_multiview: off in a process where no mod started it (no hooks, no room, no root signature changed)");
    // What a mod sees (mod.hpp's sqvfr::d3d12_multiview, ACE's path): null from 2.0.4's table, so it keeps its replay.
    check(sqvfr::d3d12_multiview(&older) == nullptr && sqvfr::d3d12_multiview(&h) == t,
          "d3d12_multiview: a mod gets null from a 2.0.4 core (its own path runs), the table from this one");
    // The sized structs cut short, as a mod built before a field sends them: that field's default.
    SqvfrD3D12MultiViewStart start{sizeof(SqvfrD3D12MultiViewStart), 2076, 1667, 1};
    start.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, debugImage));
    const simqvfr::mv12::Options o = simqvfr::mod_api::mv12_start_options(&start);
    check(o.eyeW == 2076 && o.eyeH == 1667 && !o.debugImage,
          "d3d12_multiview: a start cut before debugImage: no debug image");
    // twinsAfterFirstFrame / twinThreads (appended 2026-12-15): cut before them, twins from creation on, 3 threads.
    SqvfrD3D12MultiViewStart later{sizeof(SqvfrD3D12MultiViewStart)};
    later.twinsAfterFirstFrame = 1;
    later.twinThreads = 6;
    const simqvfr::mv12::Options full = simqvfr::mod_api::mv12_start_options(&later);
    later.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, twinsAfterFirstFrame));
    const simqvfr::mv12::Options cut = simqvfr::mod_api::mv12_start_options(&later);
    check(!full.twinsEarly && full.twinThreads == 6 && cut.twinsEarly && cut.twinThreads == 3,
          "d3d12_multiview: a start cut before twinsAfterFirstFrame: twins from creation on, on 3 threads");
    // stages (appended 2026-12-15): a mod built before it asks for no stage (the focus views from stereo passes only, as
    // that core did); bits this core doesn't know are dropped.
    SqvfrD3D12MultiViewStart staged{sizeof(SqvfrD3D12MultiViewStart)};
    staged.stages = SQVFR_MV12_STAGE_POST | 64u;
    const simqvfr::mv12::Options withStages = simqvfr::mod_api::mv12_start_options(&staged);
    staged.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, stages));
    const simqvfr::mv12::Options beforeStages = simqvfr::mod_api::mv12_start_options(&staged);
    check(withStages.stages == SQVFR_MV12_STAGE_POST && beforeStages.stages == 0 &&
              offsetof(SqvfrD3D12MultiViewStart, stages) ==
                  offsetof(SqvfrD3D12MultiViewStart, twinThreads) + sizeof(staged.twinThreads),
          "d3d12_multiview: stages appended after twinThreads; a start cut before it asks for none (F1a's behaviour)");
    SqvfrD3D12MultiViewFrame frame{sizeof(SqvfrD3D12MultiViewFrame), 0.23, 0.2, {{0.1f, 0}, {-0.1f, 0}}, 2.75, 2.5};
    frame.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewFrame, scale));
    simqvfr::mv12::Geometry g;
    double scale = 0, scaleY = -1;
    bool offAxis = true;
    const bool read = simqvfr::mod_api::mv12_frame_args(&frame, g, scale, scaleY, offAxis);
    check(read && g.box == 0.23 && g.boxY == 0.2 && g.centre[0][0] == 0.1f && scale == 1.0 && scaleY == 0.0,
          "d3d12_multiview: a frame cut before scale: density 1, the box and centres as sent");
    frame.size = sizeof(frame);
    frame.scale = std::nan("");
    simqvfr::mod_api::mv12_frame_args(&frame, g, scale, scaleY, offAxis);
    check(scale == 1.0 && scaleY == 2.5, "d3d12_multiview: a NaN density read as 1");
    // centreOffAxis (appended 2026-12-15): a frame cut before it keeps its centres in the eye's NDC, as before.
    frame.scale = 2.75;
    frame.centreOffAxis = 1;
    frame.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewFrame, centreOffAxis));
    offAxis = true;
    simqvfr::mod_api::mv12_frame_args(&frame, g, scale, scaleY, offAxis);
    const bool olderNdc = !offAxis && g.centre[0][0] == 0.1f;
    frame.size = sizeof(frame);
    simqvfr::mod_api::mv12_frame_args(&frame, g, scale, scaleY, offAxis);
    check(olderNdc && offAxis, "d3d12_multiview: a frame cut before centreOffAxis: NDC centres; with it: off axis");
    // debug_frame (appended 2026-12-15): a table as an earlier core of this branch built it ends before it.
    const std::size_t beforeDebugFrame = offsetof(SqvfrD3D12MultiView, debug_frame);
    check(t && t->debug_frame && offsetof(SqvfrD3D12MultiView, count) + sizeof(t->count) == beforeDebugFrame,
          "d3d12_multiview: debug_frame appended after count");
    check(t && t->debug_serial &&
              offsetof(SqvfrD3D12MultiView, debug_serial) == beforeDebugFrame + sizeof(t->debug_frame) &&
              offsetof(SqvfrD3D12MultiView, debug_serial) + sizeof(t->debug_serial) <= sizeof(SqvfrD3D12MultiView) &&
              t->debug_serial() == 0,
          "d3d12_multiview: debug_serial appended after debug_frame (entries appended after it since); 0 before any image");
    // SqvfrFocusImage::serial (appended 2026-12-15): an image from a mod built before it reads 0 (always composed).
    SqvfrFocusImage oldImage = sqvfr::sized<SqvfrFocusImage>();
    oldImage.serial = 77;
    SqvfrFocusImage cutImage = sqvfr::sized<SqvfrFocusImage>();
    cutImage.size = static_cast<uint32_t>(offsetof(SqvfrFocusImage, serial));
    sqvfr::write_sized(&cutImage, oldImage);
    check(cutImage.serial == 0 && simqvfr::mod_api::from_c(oldImage).serial == 77,
          "focus image: a mod's struct cut before serial leaves it 0 (no stale check); a new one carries it");
    {  // SqvfrFocusImage::drawnBox/drawnBoxY (appended 2026-12-22): a mod's struct cut before them is never read past
        // its size (the image as it is, no crop); a new one carries them; a new mod writing into an older core's struct
        // stops at that core's size. Control: the fields read whatever the size says.
        SqvfrFocusImage olderMod = sqvfr::sized<SqvfrFocusImage>();
        olderMod.drawnBox = olderMod.drawnBoxY = 0.45;  // (bytes past an older mod's struct, never its own)
        olderMod.size = static_cast<uint32_t>(offsetof(SqvfrFocusImage, drawnBox));
        SqvfrFocusImage newer = sqvfr::sized<SqvfrFocusImage>();
        newer.box = 0.25, newer.drawnBox = newer.drawnBoxY = 0.45;
        SqvfrFocusImage olderCore = sqvfr::sized<SqvfrFocusImage>();
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrFocusImage, drawnBox));
        olderCore.drawnBox = olderCore.drawnBoxY = -7.0;  // (past an older core's struct: not to be touched)
        sqvfr::write_sized(&olderCore, newer);
        const simqvfr::FocusImage fromOlder = simqvfr::mod_api::from_c(olderMod),
                                  fromNewer = simqvfr::mod_api::from_c(newer);
        const bool appended =
            offsetof(SqvfrFocusImage, drawnBox) == offsetof(SqvfrFocusImage, serial) + sizeof(uint64_t) &&
            offsetof(SqvfrFocusImage, drawnBoxY) + sizeof(double) == sizeof(SqvfrFocusImage);
        const bool ok = appended && fromOlder.drawnBox == 0 && fromOlder.drawnBoxY == 0 && fromNewer.drawnBox == 0.45 &&
                        fromNewer.drawnBoxY == 0.45 && olderCore.drawnBox == -7.0 && olderCore.box == 0.25;
        std::printf(
            "mod_api gate focus-image drawn box: appended=%d; an older mod's cut struct read %.2f x %.2f; a new one "
            "%.2f x %.2f; written into an older core's struct: past it untouched=%d, box %.2f -> %s\n",
            appended ? 1 : 0, fromOlder.drawnBox, fromOlder.drawnBoxY, fromNewer.drawnBox, fromNewer.drawnBoxY,
            olderCore.drawnBox == -7.0 ? 1 : 0, olderCore.box, ok ? "PASS" : "CHECK");
        std::printf("mod_api gate focus-image drawn box control: read past the size: %.2f -> %s\n", olderMod.drawnBox,
                    olderMod.drawnBox != 0 ? "FAIL as it must" : "CHECK");
        check(
            ok && olderMod.drawnBox != 0,
            "focus image: drawnBox appended; never read past an older mod's size; never written past an older core's");
    }
    SqvfrD3D12MultiViewFrame none{sizeof(none)};
    check(t && t->debug_frame(&none) == 0, "d3d12_multiview: debug_frame answers 0 before any image");
    // Stage DLSS (appended 2026-12-15): focusShift after centreOffAxis (a frame cut before it: no shift); focus_source
    // and focus_hand_back after debug_serial, the table's new end; refused while no mod started the service.
    SqvfrD3D12MultiViewFrame shifted{sizeof(SqvfrD3D12MultiViewFrame), 0.23, 0.2, {}, 2.0, 0.0, 1};
    shifted.focusShift[1][0] = 0.25f;
    shifted.focusShift[1][1] = std::nanf("");
    simqvfr::mod_api::mv12_frame_args(&shifted, g, scale, scaleY, offAxis);
    const bool withShift = g.shift[1][0] == 0.25f && g.shift[1][1] == 0.0f;
    shifted.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewFrame, focusShift));
    simqvfr::mod_api::mv12_frame_args(&shifted, g, scale, scaleY, offAxis);
    check(withShift && g.shift[1][0] == 0.0f &&
              offsetof(SqvfrD3D12MultiViewFrame, focusShift) ==
                  offsetof(SqvfrD3D12MultiViewFrame, centreOffAxis) + sizeof(shifted.centreOffAxis),
          "d3d12_multiview: focusShift appended (a NaN read as 0); a frame cut before it shifts nothing");
    // Focus quality (appended 2026-12-22): renderScale after focusShift (a frame cut before it, a mod built before
    // it: 1, DLAA; 0 or NaN: 1; clamped to 0.5..1); SqvfrFocusUpscale's outWidth/outHeight after exposureWanted; the
    // drawn size's rounding. Control: the cut frame read past its size (as a core ignoring `size` would).
    {
        SqvfrD3D12MultiViewFrame q{sizeof(SqvfrD3D12MultiViewFrame), 0.23, 0.2, {}, 2.0, 0.0, 1};
        q.renderScale = 0.67f;
        simqvfr::mod_api::mv12_frame_args(&q, g, scale, scaleY, offAxis);
        const float asked = g.renderScale;
        q.renderScale = std::nanf("");
        simqvfr::mod_api::mv12_frame_args(&q, g, scale, scaleY, offAxis);
        const float nanRead = g.renderScale;
        q.renderScale = 0.3f;
        simqvfr::mod_api::mv12_frame_args(&q, g, scale, scaleY, offAxis);
        const float low = g.renderScale;
        q.renderScale = 0.5f;  // (left in the memory past the cut: a mod built before it never wrote it)
        q.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewFrame, renderScale));
        simqvfr::mod_api::mv12_frame_args(&q, g, scale, scaleY, offAxis);
        const float cutBefore = g.renderScale;
        // (the control: the same reader run on the cut frame as if its size were whole, as a core ignoring `size`)
        SqvfrD3D12MultiViewFrame naive = q;
        naive.size = sizeof(naive);
        simqvfr::mod_api::mv12_frame_args(&naive, g, scale, scaleY, offAxis);
        const float naiveRead = g.renderScale;
        uint32_t w67 = 0, h67 = 0, w58 = 0, h58 = 0, w50 = 0, h50 = 0, w100 = 0, h100 = 0, wMin = 0, hMin = 0;
        simqvfr::mv12::focus_drawn_size(3282, 2634, 0.67f, w67, h67);
        simqvfr::mv12::focus_drawn_size(3282, 2634, 0.58f, w58, h58);
        simqvfr::mv12::focus_drawn_size(3282, 2634, 0.5f, w50, h50);
        simqvfr::mv12::focus_drawn_size(3282, 2634, 1.0f, w100, h100);
        simqvfr::mv12::focus_drawn_size(20, 18, 0.5f, wMin, hMin);
        const bool layout =
            offsetof(SqvfrD3D12MultiViewFrame, renderScale) ==
                offsetof(SqvfrD3D12MultiViewFrame, focusShift) + sizeof(q.focusShift) &&
            offsetof(SqvfrFocusUpscale, outWidth) == offsetof(SqvfrFocusUpscale, exposureWanted) + sizeof(int32_t) &&
            offsetof(SqvfrFocusUpscale, outHeight) == offsetof(SqvfrFocusUpscale, outWidth) + 4 &&
            int{SQVFR_MV12_FOCUS_UPSCALED} == int{SQVFR_MV12_FOCUS_TEXTURES_FAILED} + 1;
        const bool sizesOk = w67 == 2198 && h67 == 1764 && w58 == 1904 && h58 == 1528 && w50 == 1640 && h50 == 1316 &&
                             w100 == 3282 && h100 == 2634 && wMin == 16 && hMin == 16;
        const bool ok = asked == 0.67f && nanRead == 1.0f && low == 0.5f && cutBefore == 1.0f && layout && sizesOk;
        std::printf(
            "mod_api gate focus quality: renderScale read=%.2f nan=%.2f 0.3->%.2f cut_before=%.2f layout=%d drawn of "
            "3282x2634: 67%% %ux%u, 58%% %ux%u, 50%% %ux%u, 100%% %ux%u; 20x18 at 50%% %ux%u -> %s\n",
            asked, nanRead, low, cutBefore, layout ? 1 : 0, w67, h67, w58, h58, w50, h50, w100, h100, wMin, hMin,
            ok ? "PASS" : "CHECK (see the numbers)");
        std::printf(
            "mod_api gate focus quality control: the reader run past the cut frame's size, renderScale=%.2f -> %s\n",
            naiveRead, naiveRead != 1.0f ? "FAIL as it must" : "CHECK (it read 1)");
        // ACE's mod reading a core's SqvfrFocusUpscale cut before outWidth (a core before focus quality): DLAA, the
        // input's size. Control: the same struct read whole (the memory past the cut holds a larger size).
        SqvfrFocusUpscale up = sqvfr::sized<SqvfrFocusUpscale>();
        up.width = 1640, up.height = 1316, up.outWidth = 3282, up.outHeight = 2634;
        const size_t outEnd = offsetof(SqvfrFocusUpscale, outHeight) + sizeof(up.outHeight);
        unsigned ow = 0, oh = 0, fow = 0, foh = 0, cow = 0, coh = 0;
        ace::upscale_out_size(up, outEnd, fow, foh);
        up.size = static_cast<uint32_t>(offsetof(SqvfrFocusUpscale, outWidth));
        ace::upscale_out_size(up, outEnd, ow, oh);
        SqvfrFocusUpscale whole = up;
        whole.size = sizeof(whole);
        ace::upscale_out_size(whole, outEnd, cow, coh);
        const bool upOk = ow == 1640 && oh == 1316 && fow == 3282 && foh == 2634;
        std::printf(
            "mod_api gate focus quality ace input: a core's struct cut before outWidth: output %ux%u (DLAA at "
            "1640x1316); whole: %ux%u -> %s\n",
            ow, oh, fow, foh, upOk ? "PASS" : "CHECK");
        std::printf("mod_api gate focus quality ace input control: the cut struct read whole: %ux%u -> %s\n", cow, coh,
                    cow != 1640 ? "FAIL as it must" : "CHECK (DLAA without the size check)");
        check(upOk && cow != 1640, "ACE's mod: a core before outWidth asks DLAA (the input's size)");
        check(ok && naiveRead != 1.0f,
              "d3d12_multiview: renderScale appended after focusShift (a frame cut before it: DLAA), SqvfrFocusUpscale "
              "outWidth/outHeight after exposureWanted, SQVFR_MV12_FOCUS_UPSCALED 58; drawn sizes even, at least 16");
    }
    SqvfrD3D12MultiViewSource source{sizeof(source)};
    check(t && t->focus_source && t->focus_hand_back &&
              offsetof(SqvfrD3D12MultiView, focus_source) ==
                  offsetof(SqvfrD3D12MultiView, debug_serial) + sizeof(t->debug_serial) &&
              t->focus_source(nullptr, nullptr, &source) == 0 &&
              t->focus_hand_back(nullptr, nullptr, 0, nullptr, 0) == 0,
          "d3d12_multiview: focus_source / focus_hand_back appended after debug_serial; refused with nothing started");
    // focus_copy (appended 2026-12-15) after focus_hand_back, the table's new end; SqvfrD3D12MultiViewSource::stateFrom
    // after format: a source cut before it (a mod built before it) reads "not known", and focus_copy copies nothing
    // (never an assumed state). Refused with nothing started.
    SqvfrD3D12MultiViewSource oldSource{sizeof(oldSource)};
    oldSource.stateFrom = 1;
    oldSource.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewSource, stateFrom));
    const SqvfrD3D12MultiViewSource readOldSource = sqvfr::read_sized(&oldSource);
    check(t && t->focus_copy &&
              offsetof(SqvfrD3D12MultiView, focus_copy) ==
                  offsetof(SqvfrD3D12MultiView, focus_hand_back) + sizeof(t->focus_hand_back) &&
              offsetof(SqvfrD3D12MultiView, focus_copy) + sizeof(t->focus_copy) ==
                  offsetof(SqvfrD3D12MultiView, focus_aa) &&
              offsetof(SqvfrD3D12MultiViewSource, stateFrom) ==
                  offsetof(SqvfrD3D12MultiViewSource, format) + sizeof(oldSource.format) &&
              readOldSource.stateFrom == 0 && t->focus_copy(nullptr, &oldSource, 0, nullptr, 0) == 0 &&
              t->focus_copy(nullptr, nullptr, 0, nullptr, 0) == 0,
          "d3d12_multiview: focus_copy appended after focus_hand_back; a source cut before stateFrom reads it not "
          "known; refused with nothing started");
    // A table as this branch's core built it before focus_copy (cut at focus_hand_back): a mod's reach test says no.
    SqvfrD3D12MultiView cutTable = *t;
    cutTable.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_copy));
    const auto* cutAt = &cutTable;
    check(offsetof(SqvfrD3D12MultiView, focus_copy) + sizeof(cutAt->focus_copy) > cutAt->size,
          "d3d12_multiview: a core's table cut before focus_copy doesn't reach it (ACE then runs no focus DLSS)");
    // focus_aa (appended 2026-12-17) after focus_copy, the table's new end: a core's table before it (cut at
    // focus_aa, as every core up to 2026-12-16 built it) doesn't reach it, so a mod keeps the game's own focus output;
    // refused with nothing started; SqvfrFocusAaInputs read as far as its size (a mod's struct cut before `flags`:
    // no flags, the defaults after it).
    SqvfrD3D12MultiView beforeAa = *t;
    beforeAa.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_aa));
    const auto* oldCore = &beforeAa;
    SqvfrFocusAaInputs aaIn{sizeof(SqvfrFocusAaInputs)};
    aaIn.eye = 1;
    aaIn.jitter[0] = 0.25f;
    aaIn.motionScale[1] = std::nanf("");
    aaIn.flags = SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_RESET | 64;
    aaIn.frameMs = 11.0f;
    aaIn.fovY = -1.0f;
    const simqvfr::mv12::FocusAaInputs fullAa = simqvfr::mod_api::mv12_focus_aa_args(&aaIn);
    SqvfrFocusAaInputs cutAa = aaIn;
    cutAa.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, flags));
    const simqvfr::mv12::FocusAaInputs readCut = simqvfr::mod_api::mv12_focus_aa_args(&cutAa);
    check(t->focus_aa &&
              offsetof(SqvfrD3D12MultiView, focus_aa) + sizeof(t->focus_aa) ==
                  offsetof(SqvfrD3D12MultiView, set_focus_upscaler) &&
              offsetof(SqvfrD3D12MultiView, focus_aa) + sizeof(oldCore->focus_aa) > oldCore->size &&
              t->focus_aa(&aaIn) == 0 && t->focus_aa(nullptr) == 0,
          "d3d12_multiview: focus_aa appended after focus_copy (the table's end); a core's table before it doesn't "
          "reach it; refused with nothing started");
    check(fullAa.eye == 1 && fullAa.jitter[0] == 0.25f && fullAa.motionScale[1] == 0.0f &&
              fullAa.flags == (SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_RESET) && fullAa.frameMs == 11.0f &&
              fullAa.fovY == 0.0f && readCut.eye == 1 && readCut.jitter[0] == 0.25f && readCut.flags == 0 &&
              readCut.frameMs == 0.0f,
          "focus aa inputs: read as far as their size (cut before flags: no flags, the defaults after); a NaN or "
          "negative value its default; flags the core doesn't know dropped");
    {  // exposure (appended 2026-12-17): a mod's struct ending before it (every mod built before) gives none
        SqvfrFocusAaInputs withExposure = aaIn;
        withExposure.exposure = reinterpret_cast<void*>(0x70);
        SqvfrFocusAaInputs olderMod = withExposure;
        olderMod.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, exposure));
        const auto fullExp = simqvfr::mod_api::mv12_focus_aa_args(&withExposure);
        const auto cutExp = simqvfr::mod_api::mv12_focus_aa_args(&olderMod);
        check(fullExp.exposure == reinterpret_cast<ID3D12Resource*>(0x70) && cutExp.exposure == nullptr &&
                  cutExp.eye == 1 && cutExp.flags == fullExp.flags,
              "focus aa inputs: exposure appended at the end; an olderMod mod's struct (cutExp before it) gives none, "
              "the "
              "rest as before");
    }
    // SqvfrD3D12MultiViewStart::focusAa (appended 2026-12-17) after stages: a start cut before it (every mod built
    // before it) asks for no automatic focus AA; with it, only the flags the core knows.
    SqvfrD3D12MultiViewStart aaStart{sizeof(SqvfrD3D12MultiViewStart)};
    aaStart.focusAa = SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_HDR | 256;
    const simqvfr::mv12::Options withAa = simqvfr::mod_api::mv12_start_options(&aaStart);
    aaStart.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusAa));
    const simqvfr::mv12::Options startBeforeAa = simqvfr::mod_api::mv12_start_options(&aaStart);
    check(withAa.focusAaFlags == (SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_HDR) && startBeforeAa.focusAaFlags == 0 &&
              offsetof(SqvfrD3D12MultiViewStart, focusAa) ==
                  offsetof(SqvfrD3D12MultiViewStart, stages) + sizeof(aaStart.stages),
          "d3d12_multiview: focusAa appended after stages; a start cut before it asks for no automatic focus AA");
    // focusAaMotionScale (appended 2026-12-17) after focusAa: a start cut before it reads 1, 1; NaN or 0 reads 1.
    SqvfrD3D12MultiViewStart scaled{sizeof(SqvfrD3D12MultiViewStart)};
    scaled.focusAaMotionScale[0] = 0.5f;
    scaled.focusAaMotionScale[1] = std::nanf("");
    const simqvfr::mv12::Options withScale = simqvfr::mod_api::mv12_start_options(&scaled);
    scaled.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusAaMotionScale));
    const simqvfr::mv12::Options noScale = simqvfr::mod_api::mv12_start_options(&scaled);
    check(withScale.focusAaMotionScale[0] == 0.5f && withScale.focusAaMotionScale[1] == 1.0f &&
              noScale.focusAaMotionScale[0] == 1.0f && noScale.focusAaMotionScale[1] == 1.0f &&
              offsetof(SqvfrD3D12MultiViewStart, focusAaMotionScale) ==
                  offsetof(SqvfrD3D12MultiViewStart, focusAa) + sizeof(scaled.focusAa),
          "d3d12_multiview: focusAaMotionScale appended after focusAa; cut before it, NaN or 0: 1");
    // screenMasks (appended 2026-12-17) after focusAaMotionScale: a start cut before it (every mod built before it)
    // asks for none, whatever the player's key says: the focus views read the eye masks, as that core did.
    SqvfrD3D12MultiViewStart masked{sizeof(SqvfrD3D12MultiViewStart)};
    masked.screenMasks = 1;
    masked.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, screenMasks));
    const simqvfr::mv12::Options beforeMasks = simqvfr::mod_api::mv12_start_options(&masked);
    SqvfrD3D12MultiViewStart unmasked{sizeof(SqvfrD3D12MultiViewStart)};
    const simqvfr::mv12::Options notAsked = simqvfr::mod_api::mv12_start_options(&unmasked);
    check(!beforeMasks.screenMasks && !notAsked.screenMasks &&
              offsetof(SqvfrD3D12MultiViewStart, screenMasks) ==
                  offsetof(SqvfrD3D12MultiViewStart, focusAaMotionScale) + sizeof(masked.focusAaMotionScale),
          "d3d12_multiview: screenMasks appended after focusAaMotionScale; cut before it, or 0: no screen masks");
    // peripheryMip (appended 2026-12-18) after screenMasks: a start cut before it (every mod built before it) asks for
    // none: the twins sample as the game's shaders and split lists draw the eyes by the game's pipelines, as that core
    // did. Control: the same start at full size asks for it.
    SqvfrD3D12MultiViewStart mipped{sizeof(SqvfrD3D12MultiViewStart)};
    mipped.peripheryMip = 1;
    const simqvfr::mv12::Options withMip = simqvfr::mod_api::mv12_start_options(&mipped);
    mipped.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, peripheryMip));
    const simqvfr::mv12::Options beforeMip = simqvfr::mod_api::mv12_start_options(&mipped);
    SqvfrD3D12MultiViewStart unmipped{sizeof(SqvfrD3D12MultiViewStart)};
    const simqvfr::mv12::Options mipNotAsked = simqvfr::mod_api::mv12_start_options(&unmipped);
    std::printf("mod_api gate periphery-mip: full=%d cut=%d unasked=%d offset=%zu -> %s\n",
                withMip.peripheryMip ? 1 : 0, beforeMip.peripheryMip ? 1 : 0, mipNotAsked.peripheryMip ? 1 : 0,
                offsetof(SqvfrD3D12MultiViewStart, peripheryMip),
                withMip.peripheryMip && !beforeMip.peripheryMip && !mipNotAsked.peripheryMip ? "PASS" : "CHECK");
    check(withMip.peripheryMip && !beforeMip.peripheryMip && !mipNotAsked.peripheryMip &&
              offsetof(SqvfrD3D12MultiViewStart, peripheryMip) ==
                  offsetof(SqvfrD3D12MultiViewStart, screenMasks) + sizeof(mipped.screenMasks),
          "d3d12_multiview: peripheryMip appended after screenMasks; cut before it, or 0: no per-view mip bias");
    // widenQuarterStereo (appended 2026-12-19) after peripheryMip: a start cut before it (every mod built before it)
    // asks for none: a quarter-width stereo pair is taken as it is, as that core did. Control: the full start asks.
    SqvfrD3D12MultiViewStart widened{sizeof(SqvfrD3D12MultiViewStart)};
    widened.widenQuarterStereo = 1;
    const simqvfr::mv12::Options withWiden = simqvfr::mod_api::mv12_start_options(&widened);
    widened.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, widenQuarterStereo));
    const simqvfr::mv12::Options beforeWiden = simqvfr::mod_api::mv12_start_options(&widened);
    SqvfrD3D12MultiViewStart unwidened{sizeof(SqvfrD3D12MultiViewStart)};
    const simqvfr::mv12::Options widenNotAsked = simqvfr::mod_api::mv12_start_options(&unwidened);
    const bool widenOk = withWiden.widenQuarterStereo && !beforeWiden.widenQuarterStereo &&
                         !widenNotAsked.widenQuarterStereo &&
                         offsetof(SqvfrD3D12MultiViewStart, widenQuarterStereo) ==
                             offsetof(SqvfrD3D12MultiViewStart, peripheryMip) + sizeof(widened.peripheryMip);
    std::printf("mod_api gate widen-quarter-stereo: full=%d cut=%d unasked=%d offset=%zu -> %s\n",
                withWiden.widenQuarterStereo ? 1 : 0, beforeWiden.widenQuarterStereo ? 1 : 0,
                widenNotAsked.widenQuarterStereo ? 1 : 0, offsetof(SqvfrD3D12MultiViewStart, widenQuarterStereo),
                widenOk ? "PASS" : "CHECK");
    check(widenOk,
          "d3d12_multiview: widenQuarterStereo appended after peripheryMip; cut before it, or 0: pairs taken as they "
          "are");
    {  // Frame generation's inputs from the service (appended 2026-12-20): SqvfrD3D12MultiViewStart::framegen after
        // widenQuarterStereo, SqvfrFocusAaInputs' reactive, reactiveBits and inputBase after exposure, the table's
        // framegen_view and framegen_caps after focus_aa_after_upscaler. A mod built before them (each cut at its old
        // size) asks for nothing and gets the defaults; a core built before them doesn't reach the entries (ACE then
        // keeps its replay for frame generation).
        SqvfrD3D12MultiViewStart fgStart{sizeof(SqvfrD3D12MultiViewStart)};
        fgStart.framegen = 1;
        const simqvfr::mv12::Options fgFull = simqvfr::mod_api::mv12_start_options(&fgStart);
        fgStart.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, framegen));
        const simqvfr::mv12::Options fgCut = simqvfr::mod_api::mv12_start_options(&fgStart);
        SqvfrFocusAaInputs fgIn{sizeof(SqvfrFocusAaInputs)};
        fgIn.eye = 1;
        fgIn.exposure = reinterpret_cast<void*>(0x70);
        fgIn.reactive = reinterpret_cast<void*>(0x80);
        fgIn.reactiveBits = 0xff;
        fgIn.inputBase[1][0] = 2076;
        fgIn.inputSize[0] = 1800, fgIn.inputSize[1] = 1500;
        const simqvfr::mv12::FocusAaInputs inFull = simqvfr::mod_api::mv12_focus_aa_args(&fgIn);
        SqvfrFocusAaInputs fgNoSize = fgIn;
        fgNoSize.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, inputSize));
        const simqvfr::mv12::FocusAaInputs inNoSize = simqvfr::mod_api::mv12_focus_aa_args(&fgNoSize);
        SqvfrFocusAaInputs fgOld = fgIn;
        fgOld.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, reactive));
        const simqvfr::mv12::FocusAaInputs inOld = simqvfr::mod_api::mv12_focus_aa_args(&fgOld);
        SqvfrFocusAaInputs fgNoBase = fgIn;
        fgNoBase.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, inputBase));
        const simqvfr::mv12::FocusAaInputs inNoBase = simqvfr::mod_api::mv12_focus_aa_args(&fgNoBase);
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, framegen_view));
        const auto* preFg = &olderCore;
        SqvfrFramegenView noView{sizeof(SqvfrFramegenView)};
        SqvfrFramegenCaps noCaps{sizeof(SqvfrFramegenCaps)};
        noCaps.vectors = noCaps.depth = noCaps.focusVectors = 7;
        const bool tableOk =
            t->framegen_view && t->framegen_caps &&
            offsetof(SqvfrD3D12MultiView, framegen_view) ==
                offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler) + sizeof(t->focus_aa_after_upscaler) &&
            offsetof(SqvfrD3D12MultiView, framegen_caps) + sizeof(t->framegen_caps) ==
                offsetof(SqvfrD3D12MultiView, set_eye_region) &&
            t->framegen_view(0, &noView) == 0 && t->framegen_view(2, nullptr) == 0;
        t->framegen_caps(&noCaps);
        const bool startOk =
            fgFull.framegen && !fgCut.framegen &&
            offsetof(SqvfrD3D12MultiViewStart, framegen) ==
                offsetof(SqvfrD3D12MultiViewStart, widenQuarterStereo) + sizeof(fgStart.widenQuarterStereo);
        const bool inputsOk =
            inFull.reactive == reinterpret_cast<ID3D12Resource*>(0x80) && inFull.reactiveBits == 0xff &&
            inFull.basesGiven && inFull.inputBase[1][0] == 2076 && inOld.reactive == nullptr &&
            inOld.reactiveBits == 0 && !inOld.basesGiven && inOld.exposure == reinterpret_cast<ID3D12Resource*>(0x70) &&
            inOld.eye == 1 && inNoBase.reactive == reinterpret_cast<ID3D12Resource*>(0x80) && !inNoBase.basesGiven &&
            inFull.sizeGiven && inFull.inputSize[0] == 1800 && inFull.inputSize[1] == 1500 && !inNoSize.sizeGiven &&
            inNoSize.basesGiven && !inOld.sizeGiven &&
            offsetof(SqvfrFocusAaInputs, inputSize) ==
                offsetof(SqvfrFocusAaInputs, inputBase) + sizeof(fgIn.inputBase) &&
            offsetof(SqvfrFocusAaInputs, reactive) == offsetof(SqvfrFocusAaInputs, exposure) + sizeof(fgIn.exposure);
        const bool capsOk = noCaps.vectors == 0 && noCaps.depth == 0 && noCaps.focusVectors == 0;
        const bool olderOk = offsetof(SqvfrD3D12MultiView, framegen_view) + sizeof(preFg->framegen_view) > preFg->size;
        const bool pass = tableOk && startOk && inputsOk && capsOk && olderOk;
        std::printf(
            "ace gate p1-abi: start full=%d cut=%d; inputs full reactive=%d bits=0x%x bases=%d, old reactive=%d "
            "bases=%d; table entries=%d caps(nothing started)=%d/%d/%d; older core reaches=%d -> %s\n",
            fgFull.framegen ? 1 : 0, fgCut.framegen ? 1 : 0, inFull.reactive ? 1 : 0,
            static_cast<unsigned>(inFull.reactiveBits), inFull.basesGiven ? 1 : 0, inOld.reactive ? 1 : 0,
            inOld.basesGiven ? 1 : 0, tableOk ? 1 : 0, noCaps.vectors, noCaps.depth, noCaps.focusVectors,
            olderOk ? 0 : 1, pass ? "PASS" : "CHECK (an append moved, or an old size reads a new field)");
        check(pass,
              "d3d12_multiview: framegen appended after widenQuarterStereo, reactive / reactiveBits / inputBase after "
              "exposure, framegen_view / framegen_caps after focus_aa_after_upscaler; old sizes: none asked, no mask, "
              "the default bases; an older core's table doesn't reach them; nothing started: no view, no caps");
        // Control: a mod's own ABI reach test against the older core says no (ACE then keeps the replay for frame
        // generation, as before this core).
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, framegen_view) + sizeof(preFg->framegen_view) <= preFg->size;
        std::printf("ace gate p1-abi control: an older core's table reaches framegen_view=%d -> %s\n",
                    olderReaches ? 1 : 0, olderReaches ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
        check(!olderReaches, "d3d12_multiview: a table cut before framegen_view doesn't offer it");
        // A mod built before it (its own caps say no vectors) with the provider asked but no session: no vectors, as
        // before (the service's answer only once its copies run).
        simqvfr::mv12::set_framegen_for_tests(true);
        const bool offStill = !simqvfr::mv12::framegen_on() && !simqvfr::mv12::framegen_caps().vectors;
        simqvfr::mv12::FramegenView fv;
        const bool noneHanded = !simqvfr::mv12::framegen_view(0, fv) && fv.motion == nullptr;
        simqvfr::mv12::set_framegen_for_tests(false);
        check(offStill && noneHanded,
              "framegen provider: asked but no session: no vectors, nothing handed (a mod without vectors keeps "
              "frame generation off as before)");
    }
    {  // focusTextures (appended 2026-12-21) after framegen: with the player's key on, a start cut before it (every mod
        // built before it) and a new one that leaves it 0 get no focus textures (the key ignored, said); one that sets
        // it gets them; the key off, none.
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"sim-qvfr-ft-optin-test";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::wstring keyOn = (dir / L"on.ini").wstring(), keyOff = (dir / L"off.ini").wstring();
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_focus_textures", L"1", keyOn.c_str());
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_focus_textures", L"0", keyOff.c_str());
        SqvfrD3D12MultiViewStart ft{sizeof(SqvfrD3D12MultiViewStart)};
        ft.focusTextures = 1;
        const bool optedOn = simqvfr::mod_api::mv12_start_options(&ft, keyOn.c_str()).focusTextures;
        const bool optedOff = simqvfr::mod_api::mv12_start_options(&ft, keyOff.c_str()).focusTextures;
        SqvfrD3D12MultiViewStart ftZero{sizeof(SqvfrD3D12MultiViewStart)};
        const bool zeroOn = simqvfr::mod_api::mv12_start_options(&ftZero, keyOn.c_str()).focusTextures;
        SqvfrD3D12MultiViewStart ftOld = ft;  // (an older mod: cut where the opt-in starts, its byte past the size)
        ftOld.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusTextures));
        const bool oldOn = simqvfr::mod_api::mv12_start_options(&ftOld, keyOn.c_str()).focusTextures;
        const bool appended = offsetof(SqvfrD3D12MultiViewStart, focusTextures) ==
                                  offsetof(SqvfrD3D12MultiViewStart, framegen) + sizeof(ft.framegen) &&
                              offsetof(SqvfrD3D12MultiViewStart, focusTextures) + sizeof(ft.focusTextures) ==
                                  offsetof(SqvfrD3D12MultiViewStart, liveEyes);
        const bool ok = optedOn && !optedOff && !zeroOn && !oldOn && appended;
        std::printf(
            "mod_api gate focus-textures opt-in: key on: opted=%d zero=%d older(cut)=%d; key off: opted=%d; "
            "appended=%d -> %s\n",
            optedOn ? 1 : 0, zeroOn ? 1 : 0, oldOn ? 1 : 0, optedOff ? 1 : 0, appended ? 1 : 0,
            ok ? "PASS" : "CHECK (an older or unopted mod got them, or the field moved)");
        check(ok,
              "d3d12_multiview: focusTextures appended after framegen; with the key on only a mod that set it gets "
              "focus textures (an older mod, cut at its size, and a 0 get slice 1 as before)");
        // Control: the older start's bytes read whole (its size ignored): the byte past it would opt in.
        SqvfrD3D12MultiViewStart ftWhole = ftOld;
        ftWhole.size = sizeof(SqvfrD3D12MultiViewStart);
        const bool wholeOn = simqvfr::mod_api::mv12_start_options(&ftWhole, keyOn.c_str()).focusTextures;
        std::printf("mod_api gate focus-textures opt-in control: the older start read whole, opted=%d -> %s\n",
                    wholeOn ? 1 : 0, wholeOn ? "FAIL as it must" : "CHECK (the control should fail)");
        check(wholeOn, "d3d12_multiview: the control: the same bytes read whole opt in");
        fs::remove_all(dir, ec);
    }
    {  // Live eyes (appended 2026-12-22): SqvfrD3D12MultiViewStart::liveEyes after focusTextures, the table's
        // set_eye_region and drawn_eye_region after framegen_caps. With the key on, a start cut before liveEyes (every
        // mod built before it) and one that leaves it 0 keep the launch size; one that sets it gets live eyes; the key
        // off, none. A core's table cut before the entries doesn't reach them (the mod keeps the launch size), and
        // with nothing started set_eye_region holds and drawn_eye_region answers the launch size (1, 1).
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"sim-qvfr-live-eyes-optin-test";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::wstring keyOn = (dir / L"on.ini").wstring(), keyOff = (dir / L"off.ini").wstring(),
                           keyNone = (dir / L"none.ini").wstring();
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_live_eyes", L"1", keyOn.c_str());
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_live_eyes", L"0", keyOff.c_str());
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_focus_textures", L"1", keyNone.c_str());
        SqvfrD3D12MultiViewStart le{sizeof(SqvfrD3D12MultiViewStart)};
        le.liveEyes = 1;
        le.focusTextures = 1;
        const bool optedOn = simqvfr::mod_api::mv12_start_options(&le, keyOn.c_str()).liveEyes;
        const bool optedOff = simqvfr::mod_api::mv12_start_options(&le, keyOff.c_str()).liveEyes;
        const bool byDefault = simqvfr::mod_api::mv12_start_options(&le, keyNone.c_str()).liveEyes;  // (textures on)
        SqvfrD3D12MultiViewStart leZero{sizeof(SqvfrD3D12MultiViewStart)};
        const bool zeroOn = simqvfr::mod_api::mv12_start_options(&leZero, keyOn.c_str()).liveEyes;
        SqvfrD3D12MultiViewStart leOld = le;
        leOld.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, liveEyes));
        const bool oldOn = simqvfr::mod_api::mv12_start_options(&leOld, keyOn.c_str()).liveEyes;
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, set_eye_region));
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, drawn_eye_region) + sizeof(t->drawn_eye_region) <= olderCore.size;
        float fx = 0, fy = 0;
        const bool idle = t->set_eye_region && t->drawn_eye_region && t->set_eye_region(0.5, 0.5, 0) == 0 &&
                          t->drawn_eye_region(&fx, &fy) == 0 && fx == 1.0f && fy == 1.0f;
        const bool appended =
            offsetof(SqvfrD3D12MultiViewStart, liveEyes) + sizeof(le.liveEyes) ==
                offsetof(SqvfrD3D12MultiViewStart, liveMirror) &&
            offsetof(SqvfrD3D12MultiView, drawn_eye_region) ==
                offsetof(SqvfrD3D12MultiView, set_eye_region) + sizeof(t->set_eye_region) &&
            offsetof(SqvfrD3D12MultiView, drawn_eye_region) + sizeof(t->drawn_eye_region) ==
                offsetof(SqvfrD3D12MultiView, set_live_constants);
        const bool ok = optedOn && !optedOff && byDefault && !zeroOn && !oldOn && !olderReaches && idle && appended;
        std::printf(
            "mod_api gate live-eyes opt-in: key on: opted=%d zero=%d older(cut)=%d; key off: opted=%d; default with "
            "focus textures=%d; older core reaches=%d; idle set/drawn=%d (%.1f, %.1f); appended=%d -> %s\n",
            optedOn ? 1 : 0, zeroOn ? 1 : 0, oldOn ? 1 : 0, optedOff ? 1 : 0, byDefault ? 1 : 0, olderReaches ? 1 : 0,
            idle ? 1 : 0, fx, fy, appended ? 1 : 0, ok ? "PASS" : "CHECK (an older or unopted mod got live eyes)");
        check(ok,
              "d3d12_multiview: liveEyes appended after focusTextures, set_eye_region / drawn_eye_region after "
              "framegen_caps; only a mod that set it gets live eyes; an older mod and an older core keep the launch "
              "size");
        // Control: the older start's bytes read whole (its size ignored): the byte past it would opt in.
        SqvfrD3D12MultiViewStart leWhole = leOld;
        leWhole.size = sizeof(SqvfrD3D12MultiViewStart);
        const bool wholeOn = simqvfr::mod_api::mv12_start_options(&leWhole, keyOn.c_str()).liveEyes;
        std::printf("mod_api gate live-eyes opt-in control: the older start read whole, opted=%d -> %s\n",
                    wholeOn ? 1 : 0, wholeOn ? "FAIL as it must" : "CHECK (the control should fail)");
        check(wholeOn, "d3d12_multiview: the control: the same bytes read whole opt in to live eyes");
        fs::remove_all(dir, ec);
    }
    {  // The live mirror fix (appended 2026-12-28): SqvfrD3D12MultiViewStart::liveMirror after liveEyes, the struct's
        // new end. With live eyes on, a start cut before it (every mod built before it) and one that leaves it 0 keep
        // every copy of the game's as it made it; one that sets it is offered the fix; without live eyes, never.
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"sim-qvfr-live-mirror-optin-test";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::wstring keyOn = (dir / L"on.ini").wstring(), keyOff = (dir / L"off.ini").wstring();
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_live_eyes", L"1", keyOn.c_str());
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_live_eyes", L"0", keyOff.c_str());
        SqvfrD3D12MultiViewStart lm{sizeof(SqvfrD3D12MultiViewStart)};
        lm.liveEyes = 1;
        lm.liveMirror = 1;
        const bool optedOn = simqvfr::mod_api::mv12_start_options(&lm, keyOn.c_str()).liveMirror;
        const bool eyesOff = simqvfr::mod_api::mv12_start_options(&lm, keyOff.c_str()).liveMirror;
        SqvfrD3D12MultiViewStart lmZero{sizeof(SqvfrD3D12MultiViewStart)};
        lmZero.liveEyes = 1;
        const simqvfr::mv12::Options zero = simqvfr::mod_api::mv12_start_options(&lmZero, keyOn.c_str());
        SqvfrD3D12MultiViewStart lmOld = lm;  // (an older mod: cut where the opt-in starts, its byte past the size)
        lmOld.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, liveMirror));
        const simqvfr::mv12::Options old = simqvfr::mod_api::mv12_start_options(&lmOld, keyOn.c_str());
        const bool appended = offsetof(SqvfrD3D12MultiViewStart, liveMirror) ==
                                  offsetof(SqvfrD3D12MultiViewStart, liveEyes) + sizeof(lm.liveEyes) &&
                              offsetof(SqvfrD3D12MultiViewStart, liveMirror) + sizeof(lm.liveMirror) ==
                                  offsetof(SqvfrD3D12MultiViewStart, focusMask);  // (the next append follows it)
        const bool ok = optedOn && !eyesOff && zero.liveEyes && !zero.liveMirror && old.liveEyes && !old.liveMirror &&
                        appended;
        std::printf(
            "mod_api gate live-mirror opt-in: live eyes on: opted=%d zero=%d older(cut)=%d (its live eyes %d); live "
            "eyes off: opted=%d; appended=%d -> %s\n",
            optedOn ? 1 : 0, zero.liveMirror ? 1 : 0, old.liveMirror ? 1 : 0, old.liveEyes ? 1 : 0, eyesOff ? 1 : 0,
            appended ? 1 : 0, ok ? "PASS" : "CHECK (an older or unopted mod got the mirror fix, or the field moved)");
        check(ok,
              "d3d12_multiview: liveMirror appended after liveEyes; only a mod that set it (with live eyes) gets the "
              "mirror fix; an older mod, cut at its size, keeps its copies as it made them");
        // Control: the older start's bytes read whole (its size ignored): the byte past it would opt in.
        SqvfrD3D12MultiViewStart lmWhole = lmOld;
        lmWhole.size = sizeof(SqvfrD3D12MultiViewStart);
        const bool wholeOn = simqvfr::mod_api::mv12_start_options(&lmWhole, keyOn.c_str()).liveMirror;
        std::printf("mod_api gate live-mirror opt-in control: the older start read whole, opted=%d -> %s\n",
                    wholeOn ? 1 : 0, wholeOn ? "FAIL as it must" : "CHECK (the control should fail)");
        check(wholeOn, "d3d12_multiview: the control: the same bytes read whole opt in to the mirror fix");
        fs::remove_all(dir, ec);
    }
    {  // The focus corner mask (appended 2026-12-29): SqvfrD3D12MultiViewStart::focusMask after liveMirror, the
        // struct's new end. With the key on, a start cut before it (every mod built before it) and one that leaves it
        // 0 keep the whole box; one that sets it is asked the mask; with the key off (its default), never.
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"sim-qvfr-focus-mask-optin-test";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::wstring keyOn = (dir / L"on.ini").wstring(), keyNone = (dir / L"none.ini").wstring();
        WritePrivateProfileStringW(L"experiment", L"multiview_focus_mask", L"1", keyOn.c_str());
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_live_eyes", L"0", keyNone.c_str());
        SqvfrD3D12MultiViewStart fm{sizeof(SqvfrD3D12MultiViewStart)};
        fm.focusMask = 1;
        const bool optedOn = simqvfr::mod_api::mv12_start_options(&fm, keyOn.c_str()).focusMask;
        const bool keyDefault = simqvfr::mod_api::mv12_start_options(&fm, keyNone.c_str()).focusMask;
        SqvfrD3D12MultiViewStart fmZero{sizeof(SqvfrD3D12MultiViewStart)};
        const bool zeroOn = simqvfr::mod_api::mv12_start_options(&fmZero, keyOn.c_str()).focusMask;
        SqvfrD3D12MultiViewStart fmOld = fm;  // (an older mod: cut where the opt-in starts, its byte past the size)
        fmOld.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusMask));
        const bool oldOn = simqvfr::mod_api::mv12_start_options(&fmOld, keyOn.c_str()).focusMask;
        const bool appended =
            offsetof(SqvfrD3D12MultiViewStart, focusMask) ==
                offsetof(SqvfrD3D12MultiViewStart, liveMirror) + sizeof(fm.liveMirror) &&
            offsetof(SqvfrD3D12MultiViewStart, focusMask) + sizeof(fm.focusMask) == sizeof(SqvfrD3D12MultiViewStart);
        const bool ok = optedOn && !keyDefault && !zeroOn && !oldOn && appended;
        std::printf(
            "mod_api gate focus-mask opt-in: key on: opted=%d zero=%d older(cut)=%d; key by default: opted=%d; "
            "appended=%d -> %s\n",
            optedOn ? 1 : 0, zeroOn ? 1 : 0, oldOn ? 1 : 0, keyDefault ? 1 : 0, appended ? 1 : 0,
            ok ? "PASS" : "CHECK (an older or unopted mod got the mask, or the field moved)");
        check(ok,
              "d3d12_multiview: focusMask appended after liveMirror; only a mod that set it, with the key, gets "
              "the corner mask; an older mod, cut at its size, keeps the whole box");
        SqvfrD3D12MultiViewStart fmWhole = fmOld;  // (control: the older start read whole: the byte past it opts in)
        fmWhole.size = sizeof(SqvfrD3D12MultiViewStart);
        const bool wholeOn = simqvfr::mod_api::mv12_start_options(&fmWhole, keyOn.c_str()).focusMask;
        std::printf("mod_api gate focus-mask opt-in control: the older start read whole, opted=%d -> %s\n",
                    wholeOn ? 1 : 0, wholeOn ? "FAIL as it must" : "CHECK (the control should fail)");
        check(wholeOn, "d3d12_multiview: the control: the same bytes read whole opt in to the mask");
        fs::remove_all(dir, ec);
    }
    {  // Live constants (appended 2026-12-22): set_live_constants after drawn_eye_region, the table's new end. A core's
        // table cut before it (every core up to drawn_eye_region) doesn't reach it (the mod holds the launch size). A
        // rule is read up to its own size (the first's is the stride); a bad one is refused; count 0 clears them.
        // (t: the core's table, above)
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, set_live_constants));
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, set_live_constants) + sizeof(t->set_live_constants) <= olderCore.size;
        const bool appended = offsetof(SqvfrD3D12MultiView, set_live_constants) + sizeof(t->set_live_constants) ==
                              offsetof(SqvfrD3D12MultiView, list_eye_region);
        SqvfrLiveConstantRule rules[3] = {};
        for (SqvfrLiveConstantRule& r : rules) {
            r.size = sizeof(SqvfrLiveConstantRule);
            r.stage = SQVFR_LIVE_STAGE_PS;
            r.reg = 1;
            r.rows = 128;
            r.row = 98;
            r.components = 4;
            r.op = SQVFR_LIVE_OP_INV_X;
        }
        rules[1].shader = 0x1234;
        rules[1].op = SQVFR_LIVE_OP_KEEP;
        rules[2].row = 500;  // (past its 128 rows: refused)
        const int32_t taken = t->set_live_constants ? t->set_live_constants(rules, 3) : -1;
        const int32_t cleared = t->set_live_constants ? t->set_live_constants(nullptr, 0) : -1;
        const bool ok = !olderReaches && appended && taken == 2 && cleared == 0;
        std::printf(
            "mod_api gate live-constants: older core reaches=%d; appended=%d; 3 rules taken=%d (one past its rows); "
            "cleared=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, taken, cleared, ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: set_live_constants appended after drawn_eye_region; an older core doesn't reach it; "
              "rules checked one by one");
        // Control: the same table read whole by an older core's size would reach it.
        const bool wholeReaches = offsetof(SqvfrD3D12MultiView, set_live_constants) + sizeof(t->set_live_constants) <=
                                  static_cast<size_t>(t->size);
        std::printf("mod_api gate live-constants control: the table read at this core's size reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches set_live_constants");
    }
    {  // An evaluation's region (appended 2026-12-22): list_eye_region after set_live_constants, the table's new end.
        // A core's table cut before it (every core up to set_live_constants) doesn't reach it: the mod holds the launch
        // size (ACE's DLAA can't be told the region). With live eyes off it answers 0 and zeros; null out: 0. The
        // game's MSAA resolves counter after SQVFR_MV12_FOCUS_UPSCALED; the hold codes 5 and 6 after FRAMEGEN.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, list_eye_region));
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, list_eye_region) + sizeof(t->list_eye_region) <= olderCore.size;
        const bool appended = offsetof(SqvfrD3D12MultiView, list_eye_region) + sizeof(t->list_eye_region) ==
                              offsetof(SqvfrD3D12MultiView, focus_upscale_wait);  // (the next append follows it)
        uint32_t out[4] = {7, 7, 7, 7};
        const int32_t idle = t->list_eye_region ? t->list_eye_region(nullptr, out) : -1;
        const int32_t noOut = t->list_eye_region ? t->list_eye_region(nullptr, nullptr) : -1;
        const bool zeros = out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0;
        const bool counter = int{SQVFR_MV12_GAME_MSAA_RESOLVES} == int{SQVFR_MV12_FOCUS_UPSCALED} + 1 &&
                             t->count(SQVFR_MV12_GAME_MSAA_RESOLVES) != UINT64_MAX;
        const bool codes = SQVFR_LIVE_HOLD_DLSS_MODE == SQVFR_LIVE_HOLD_FRAMEGEN + 1 &&
                           SQVFR_LIVE_HOLD_NO_DLSS == SQVFR_LIVE_HOLD_DLSS_MODE + 1;
        const bool ok = !olderReaches && appended && idle == 0 && noOut == 0 && zeros && counter && codes;
        std::printf(
            "mod_api gate list-eye-region: older core reaches=%d; appended=%d; idle answer=%d zeros=%d, null out=%d; "
            "msaa resolves counter 59=%d; hold codes 5,6=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, idle, zeros ? 1 : 0, noOut, counter ? 1 : 0, codes ? 1 : 0,
            ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: list_eye_region appended after set_live_constants; an older core doesn't reach it; "
              "nothing started answers 0; the MSAA resolves counter and the hold codes appended");
        const bool wholeReaches =
            offsetof(SqvfrD3D12MultiView, list_eye_region) + sizeof(t->list_eye_region) <= static_cast<size_t>(t->size);
        std::printf("mod_api gate list-eye-region control: the table read at this core's size reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches list_eye_region");
    }
    {  // The mod's upscaler waits (appended 2026-12-22): focus_upscale_wait after list_eye_region, the table's new end.
        // A core's table cut before it (every core up to list_eye_region) doesn't reach it: the mod doesn't call it and
        // the core's 1 s hand-back rule stands as it was. Bad eye or why: 0; a good one: 1.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_upscale_wait));
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, focus_upscale_wait) + sizeof(t->focus_upscale_wait) <= olderCore.size;
        const bool appended = offsetof(SqvfrD3D12MultiView, focus_upscale_wait) + sizeof(t->focus_upscale_wait) ==
                              offsetof(SqvfrD3D12MultiView, focus_aa_restart);  // (the next append follows it)
        const int32_t good = t->focus_upscale_wait ? t->focus_upscale_wait(0, SQVFR_FOCUS_WAIT_BUDGET) : -1;
        const int32_t badEye = t->focus_upscale_wait ? t->focus_upscale_wait(2, SQVFR_FOCUS_WAIT_BUDGET) : -1;
        const int32_t badWhy = t->focus_upscale_wait ? t->focus_upscale_wait(1, 9) : -1;
        const bool whys = SQVFR_FOCUS_WAIT_SIZE_RESTS == 1 && SQVFR_FOCUS_WAIT_MAKING == 4;
        const bool ok = !olderReaches && appended && good == 1 && badEye == 0 && badWhy == 0 && whys;
        std::printf(
            "mod_api gate focus-upscale-wait: older core reaches=%d; appended=%d; good=%d bad eye=%d bad why=%d; whys "
            "1..4=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, good, badEye, badWhy, whys ? 1 : 0, ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: focus_upscale_wait appended after list_eye_region; an older core doesn't reach it; bad "
              "arguments refused");
        const bool wholeReaches = offsetof(SqvfrD3D12MultiView, focus_upscale_wait) + sizeof(t->focus_upscale_wait) <=
                                  static_cast<size_t>(t->size);
        std::printf("mod_api gate focus-upscale-wait control: the table read at this core's size reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches focus_upscale_wait");
    }
    {  // The game's FSR handed over (appended 2026-12-22): focus_aa_restart after focus_upscale_wait, the table's new
        // end; SQVFR_FOCUS_AA_GAME_FSR (32) kept by this core's reading of the inputs, never set by an older mod (its
        // struct, cut before `flags` or with the flags it knew, reads as before: no bit, the start's vector scale);
        // the FSR past-guard counter after the MSAA resolves counter (60); the menu's FSR words 4 and 5 after FSR.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_aa_restart));
        // (the mod's own reader, mod.hpp's reaches: what ACE's mod checks before it calls the entry)
        const bool olderReaches = sqvfr::reaches(&olderCore, &SqvfrD3D12MultiView::focus_aa_restart);
        const bool appended = offsetof(SqvfrD3D12MultiView, focus_aa_restart) + sizeof(t->focus_aa_restart) ==
                              offsetof(SqvfrD3D12MultiView, live_upscaler_scope);  // (the next append follows it)
        const int32_t restarted = t->focus_aa_restart ? t->focus_aa_restart() : -1;
        SqvfrFocusAaInputs fsrIn{sizeof(SqvfrFocusAaInputs)};
        fsrIn.eye = 1;
        fsrIn.flags = SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_GAME_FSR;
        fsrIn.motionScale[0] = 1816.0f, fsrIn.motionScale[1] = 1458.0f;
        SqvfrFocusAaInputs olderMod = fsrIn;  // (what a mod built before it sends: the flags it knew)
        olderMod.flags = SQVFR_FOCUS_AA_HDR;
        const auto readFsr = simqvfr::mod_api::mv12_focus_aa_args(&fsrIn);
        const auto readOlder = simqvfr::mod_api::mv12_focus_aa_args(&olderMod);
        // (the direct focus_aa entry drops it: the flag is focus_aa_after_upscaler's)
        const auto readDirect = simqvfr::mod_api::mv12_focus_aa_direct_args(&fsrIn);
        const bool flag = (readFsr.flags & simqvfr::mv12::kFocusAaGameFsr) != 0 &&
                          (readOlder.flags & simqvfr::mv12::kFocusAaGameFsr) == 0 &&
                          (readDirect.flags & simqvfr::mv12::kFocusAaGameFsr) == 0 &&
                          (readDirect.flags & simqvfr::mv12::kFocusAaHdr) != 0 && readFsr.motionScale[0] == 1816.0f;
        const bool counter = int{SQVFR_MV12_FOCUS_FSR_PAST_GUARD} == int{SQVFR_MV12_GAME_MSAA_RESOLVES} + 1 &&
                             t->count(SQVFR_MV12_FOCUS_FSR_PAST_GUARD) == 0;
        SqvfrFocusDlssState native = sqvfr::sized<SqvfrFocusDlssState>(), below = native, junk = native;
        native.gameAa = SQVFR_GAME_AA_FSR_NATIVE, below.gameAa = SQVFR_GAME_AA_FSR_BELOW, junk.gameAa = 6;
        const bool words = SQVFR_GAME_AA_FSR_NATIVE == SQVFR_GAME_AA_FSR + 1 &&
                           SQVFR_GAME_AA_FSR_BELOW == SQVFR_GAME_AA_FSR_NATIVE + 1 &&
                           simqvfr::mod_api::from_c(native).gameAa == SQVFR_GAME_AA_FSR_NATIVE &&
                           simqvfr::mod_api::from_c(below).gameAa == SQVFR_GAME_AA_FSR_BELOW &&
                           simqvfr::mod_api::from_c(junk).gameAa == SQVFR_GAME_AA_UNKNOWN;
        const bool ok = !olderReaches && appended && restarted == 1 && flag && counter && words;
        std::printf(
            "mod_api gate focus-aa-restart: older core reaches=%d (the mod's reader); appended=%d; restart=%d; game "
            "fsr flag kept=%d (an older mod's read without it, the direct focus_aa drops it); past-guard counter "
            "60=%d; "
            "menu words 4,5=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, restarted, flag ? 1 : 0, counter ? 1 : 0, words ? 1 : 0,
            ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: focus_aa_restart appended after focus_upscale_wait; an older core doesn't reach it; "
              "the game FSR flag read only when set (an older mod's inputs as before); the counter and words appended");
        // Frame generation's eye copies (no append: the flag's meaning carried to them): an older mod's inputs (no
        // GAME_FSR bit) keep the plain copy and hand no frame delta, as before; the flag's (ACE's FSR) are converted.
        namespace mv = simqvfr::mv12;
        fsrIn.frameMs = olderMod.frameMs = 11.1f;
        const auto readFsrMs = simqvfr::mod_api::mv12_focus_aa_args(&fsrIn);
        const auto readOlderMs = simqvfr::mod_api::mv12_focus_aa_args(&olderMod);
        const bool olderFsr = (readOlderMs.flags & mv::kFocusAaGameFsr) != 0;
        const bool newerFsr = (readFsrMs.flags & mv::kFocusAaGameFsr) != 0;
        const mv::FgEyeScale olderScale = mv::fg_eye_scale(olderFsr, readOlderMs.motionScale);
        const mv::FgEyeScale newerScale = mv::fg_eye_scale(newerFsr, readFsrMs.motionScale);
        const bool olderSame = !olderScale.convert && mv::fg_frame_ms(olderFsr, readOlderMs.frameMs) == 0;
        std::printf(
            "mod_api gate framegen-older-mod: an older mod's arm (scale 1816,1458, no GAME_FSR): convert=%d frame ms "
            "%g (plain copy, none, as before) -> %s\n",
            olderScale.convert ? 1 : 0, mv::fg_frame_ms(olderFsr, readOlderMs.frameMs), olderSame ? "PASS" : "CHECK");
        check(olderSame, "framegen: an older mod's arm keeps the plain eye copy and no frame delta");
        const bool newerConverts = newerScale.convert && mv::fg_frame_ms(newerFsr, readFsrMs.frameMs) == 11.1f;
        std::printf(
            "mod_api gate framegen-older-mod control: the same arm with GAME_FSR (a mod that sets it): convert=%d "
            "frame "
            "ms %g -> %s\n",
            newerScale.convert ? 1 : 0, mv::fg_frame_ms(newerFsr, readFsrMs.frameMs),
            newerConverts ? "FAIL as it must (the flag is what changes it)" : "CHECK");
        check(newerConverts, "framegen control: the flag set, the eye copy is converted");
        const bool wholeReaches = sqvfr::reaches(t, &SqvfrD3D12MultiView::focus_aa_restart);
        std::printf("mod_api gate focus-aa-restart control: the mod's reader on this core's table reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches focus_aa_restart");
    }
    {  // The game's upscaler call scope (appended 2026-12-23): live_upscaler_scope after focus_aa_restart, the table's
        // new end. A core's table cut before it (every core up to focus_aa_restart) doesn't reach it: the mod keeps
        // its hold while the game's upscaler runs. A mod that never calls it changes nothing. With live eyes off (as
        // here: nothing started) every call answers 0: no list, an open, a close.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, live_upscaler_scope));
        const bool olderReaches = sqvfr::reaches(&olderCore, &SqvfrD3D12MultiView::live_upscaler_scope);
        const bool appended = offsetof(SqvfrD3D12MultiView, live_upscaler_scope) + sizeof(t->live_upscaler_scope) ==
                              offsetof(SqvfrD3D12MultiView, focus_size_next);  // (the next append follows it)
        int fakeList = 0;
        const int32_t noList = t->live_upscaler_scope ? t->live_upscaler_scope(nullptr, 1) : -1;
        const int32_t offOpen = t->live_upscaler_scope ? t->live_upscaler_scope(&fakeList, 1) : -1;
        const int32_t offClose = t->live_upscaler_scope ? t->live_upscaler_scope(&fakeList, 0) : -1;
        const bool ok = !olderReaches && appended && noList == 0 && offOpen == 0 && offClose == 0;
        std::printf(
            "mod_api gate live-upscaler-scope: older core reaches=%d (the mod's reader); appended=%d; live eyes off: "
            "no list=%d open=%d close=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, noList, offOpen, offClose, ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: live_upscaler_scope appended after focus_aa_restart; an older core doesn't reach it; "
              "with live eyes off nothing is taken");
        const bool wholeReaches = sqvfr::reaches(t, &SqvfrD3D12MultiView::live_upscaler_scope);
        std::printf(
            "mod_api gate live-upscaler-scope control: the mod's reader on this core's table reaches=%d -> %s\n",
            wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches live_upscaler_scope");
    }
    {  // The size to come (appended 2026-12-28): focus_size_next after live_upscaler_scope, the table's new end. A
        // core's table cut before it (every core up to live_upscaler_scope) doesn't reach it: the mod's helper answers
        // -1 (no entry), and the mod makes its features at the first call that asks, after its rest, as before. With
        // nothing started the entry answers 0, its sizes 0.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_size_next));
        uint32_t olderOut[4] = {9, 9, 9, 9}, idleOut[4] = {9, 9, 9, 9};
        const int32_t olderAnswer = sqvfr::focus_size_next(&olderCore, olderOut);
        const bool olderZero = !olderOut[0] && !olderOut[1] && !olderOut[2] && !olderOut[3];
        const int32_t idle = t->focus_size_next ? t->focus_size_next(idleOut) : -1;
        const bool idleZero = !idleOut[0] && !idleOut[1] && !idleOut[2] && !idleOut[3];
        const bool appended = offsetof(SqvfrD3D12MultiView, focus_size_next) + sizeof(t->focus_size_next) ==
                              offsetof(SqvfrD3D12MultiView, set_dispatch_probes);  // (the next append follows it)
        const int32_t nullOut = t->focus_size_next ? t->focus_size_next(nullptr) : -1;
        const bool ok = olderAnswer == -1 && olderZero && idle == 0 && idleZero && nullOut == 0 && appended;
        std::printf(
            "mod_api gate focus-size-next: older core answer=%d (sizes 0=%d), this core idle=%d (sizes 0=%d), null "
            "out=%d, appended=%d -> %s\n",
            olderAnswer, olderZero ? 1 : 0, idle, idleZero ? 1 : 0, nullOut, appended ? 1 : 0, ok ? "PASS" : "CHECK");
        check(ok, "d3d12_multiview: focus_size_next appended after live_upscaler_scope; an older core answers none");
        const bool wholeReaches = sqvfr::reaches(t, &SqvfrD3D12MultiView::focus_size_next);
        std::printf("mod_api gate focus-size-next control: this core's table reaches=%d -> %s\n", wholeReaches ? 1 : 0,
                    wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches focus_size_next");
    }
    {  // Dispatch probes (appended 2026-12-29): set_dispatch_probes after focus_size_next, the table's new end. A core's
        // table cut before it (every core up to focus_size_next) doesn't reach it: the mod sets no probe, nothing is
        // read. A probe as an older mod's build would size it (cut before uavAfter) reads its missing fields as none.
        // Off (count 0) answers 0; a probe without a shader is refused.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, set_dispatch_probes));
        const bool olderReaches = sqvfr::reaches(&olderCore, &SqvfrD3D12MultiView::set_dispatch_probes);
        const bool appended = offsetof(SqvfrD3D12MultiView, set_dispatch_probes) + sizeof(t->set_dispatch_probes) ==
                              offsetof(SqvfrD3D12MultiView, framegen_live_eyes);  // (the next append follows it)
        const auto fn = [](void*, const SqvfrDispatchProbeShot*, uint32_t) {};
        SqvfrDispatchProbe probes[2] = {};
        probes[0].size = static_cast<uint32_t>(offsetof(SqvfrDispatchProbe, uavAfter));  // (an older probe)
        probes[0].shader = 0x1234, probes[0].cbvRows = 2, probes[0].uavBefore = 1;
        probes[1] = probes[0];
        probes[1].shader = 0;  // (refused: no shader)
        const int32_t taken = t->set_dispatch_probes ? t->set_dispatch_probes(probes, 2, fn, nullptr) : -1;
        const int32_t off = t->set_dispatch_probes ? t->set_dispatch_probes(nullptr, 0, nullptr, nullptr) : -1;
        const bool ok = !olderReaches && appended && taken == 1 && off == 0 && SQVFR_LIVE_OP_MIP_FINER == 12 &&
                        SQVFR_LIVE_OP_FINER == 16 && SQVFR_LIVE_OP_WHOLE_GROUPS == 11;
        std::printf(
            "mod_api gate dispatch-probes: older core reaches=%d; appended=%d; an older probe and a bad one taken=%d; "
            "off=%d; the finer ops appended after WHOLE_GROUPS (12-16) -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, taken, off, ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: set_dispatch_probes appended after focus_size_next; an older core doesn't reach it");
        const bool wholeReaches = sqvfr::reaches(t, &SqvfrD3D12MultiView::set_dispatch_probes);
        std::printf("mod_api gate dispatch-probes control: this core's table reaches=%d -> %s\n", wholeReaches ? 1 : 0,
                    wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches set_dispatch_probes");
    }
    {  // Frame generation takes live eyes (appended 2026-12-29): framegen_live_eyes after set_dispatch_probes, the
        // table's new end. A core's table cut before it (every core up to set_dispatch_probes) doesn't reach it: a mod
        // then holds the eyes for frame generation as before. This core answers 0 until the paced D3D12 engine sets
        // it, 1 while it does.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, framegen_live_eyes));
        const bool olderReaches = sqvfr::reaches(&olderCore, &SqvfrD3D12MultiView::framegen_live_eyes);
        const bool appended = offsetof(SqvfrD3D12MultiView, framegen_live_eyes) + sizeof(t->framegen_live_eyes) ==
                              sizeof(SqvfrD3D12MultiView);
        const int32_t idle = t->framegen_live_eyes ? t->framegen_live_eyes() : -1;
        simqvfr::mv12::set_framegen_takes_live_eyes(true);
        const int32_t taken = t->framegen_live_eyes ? t->framegen_live_eyes() : -1;
        simqvfr::mv12::set_framegen_takes_live_eyes(false);
        const int32_t after = t->framegen_live_eyes ? t->framegen_live_eyes() : -1;
        const bool ok = !olderReaches && appended && idle == 0 && taken == 1 && after == 0;
        std::printf(
            "mod_api gate framegen-live-eyes: older core reaches=%d (the mod holds as before); appended=%d; idle=%d, "
            "the paced engine's session=%d, after=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, idle, taken, after, ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: framegen_live_eyes appended after set_dispatch_probes; an older core doesn't reach it");
        const bool wholeReaches = sqvfr::reaches(t, &SqvfrD3D12MultiView::framegen_live_eyes);
        std::printf("mod_api gate framegen-live-eyes control: this core's table reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches framegen_live_eyes");
    }
    // set_focus_upscaler (appended 2026-12-17) after focus_aa, the table's new end: a core's table cut before it (as
    // every core up to focus_aa built it) doesn't reach it, so a mod asks for no upscaler of its own and FSR runs as
    // before; SQVFR_FOCUS_AA_MOD_UPSCALER kept by this core, dropped from a start cut before focusAa. Set and removed
    // with nothing started.
    SqvfrD3D12MultiView beforeUpscaler = *t;
    beforeUpscaler.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, set_focus_upscaler));
    const auto* preUpscalerCore = &beforeUpscaler;
    SqvfrD3D12MultiViewStart upStart{sizeof(SqvfrD3D12MultiViewStart)};
    upStart.focusAa = SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_MOD_UPSCALER;
    const simqvfr::mv12::Options withUp = simqvfr::mod_api::mv12_start_options(&upStart);
    upStart.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusAa));
    const simqvfr::mv12::Options upCut = simqvfr::mod_api::mv12_start_options(&upStart);
    const auto upscale = [](void*, const SqvfrFocusUpscale*) -> int32_t { return 0; };
    check(t->set_focus_upscaler &&
              offsetof(SqvfrD3D12MultiView, set_focus_upscaler) + sizeof(t->set_focus_upscaler) ==
                  offsetof(SqvfrD3D12MultiView, list_state) &&
              offsetof(SqvfrD3D12MultiView, set_focus_upscaler) + sizeof(preUpscalerCore->set_focus_upscaler) >
                  preUpscalerCore->size &&
              withUp.focusAaFlags == (SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_MOD_UPSCALER) && upCut.focusAaFlags == 0 &&
              t->set_focus_upscaler(upscale, nullptr) == 1 && t->set_focus_upscaler(nullptr, nullptr) == 1,
          "d3d12_multiview: set_focus_upscaler appended after focus_aa; a core's table before it doesn't reach it "
          "(FSR as before); the start flag kept, none from a start cut before focusAa");
    // The mod's upscaler as the core calls it (mv12_upscale): the core's FocusUpscale marshalled into the ABI's struct
    // (its size set), 1 the only answer taken as done (0 and anything else: FSR), none set: FSR.
    struct Seen {
        SqvfrFocusUpscale in{};
        int calls = 0;
        int32_t answer = 1;
    } seen;
    const auto fake = [](void* context, const SqvfrFocusUpscale* in) -> int32_t {
        auto* s = static_cast<Seen*>(context);
        s->in = *in;
        ++s->calls;
        return s->answer;
    };
    simqvfr::mv12::FocusUpscale u;
    u.list = reinterpret_cast<ID3D12GraphicsCommandList*>(0x10);
    u.eye = 1;
    u.colour = reinterpret_cast<ID3D12Resource*>(0x20);
    u.depth = reinterpret_cast<ID3D12Resource*>(0x30);
    u.motion = reinterpret_cast<ID3D12Resource*>(0x40);
    u.output = reinterpret_cast<ID3D12Resource*>(0x50);
    u.width = 640, u.height = 480;
    u.density[0] = 5.0f, u.density[1] = 4.5f;
    u.jitter[0] = 0.25f, u.jitter[1] = -0.5f;
    u.reset = true;
    u.gameList = reinterpret_cast<const void*>(0x60);
    u.exposure = reinterpret_cast<ID3D12Resource*>(0x70);
    u.exposureWanted = true;
    u.shift[0] = 0.125f, u.shift[1] = -0.375f;  // (focus quality's shift, appended 2026-12-22)
    t->set_focus_upscaler(fake, &seen);
    const bool done1 = simqvfr::mod_api::mv12_upscale(&seen, u);
    const bool marshalled =
        seen.calls == 1 && seen.in.size == sizeof(SqvfrFocusUpscale) && seen.in.list == u.list && seen.in.eye == 1 &&
        seen.in.colour == u.colour && seen.in.depth == u.depth && seen.in.motion == u.motion &&
        seen.in.output == u.output && seen.in.width == 640 && seen.in.height == 480 && seen.in.density[0] == 5.0f &&
        seen.in.density[1] == 4.5f && seen.in.jitter[0] == 0.25f && seen.in.jitter[1] == -0.5f && seen.in.reset == 1 &&
        seen.in.gameList == reinterpret_cast<void*>(0x60) && seen.in.exposure == reinterpret_cast<void*>(0x70) &&
        seen.in.exposureWanted == 1 && offsetof(SqvfrFocusUpscale, exposure) > offsetof(SqvfrFocusUpscale, gameList) &&
        seen.in.shift[0] == 0.125f && seen.in.shift[1] == -0.375f &&
        offsetof(SqvfrFocusUpscale, shift) == offsetof(SqvfrFocusUpscale, outHeight) + sizeof(uint32_t) &&
        offsetof(SqvfrFocusUpscale, shift) + sizeof(seen.in.shift) <= sizeof(SqvfrFocusUpscale);
    seen.answer = 0;
    const bool done0 = simqvfr::mod_api::mv12_upscale(&seen, u);
    seen.answer = 2;
    const bool done2 = simqvfr::mod_api::mv12_upscale(&seen, u);
    t->set_focus_upscaler(nullptr, nullptr);
    const bool doneNone = simqvfr::mod_api::mv12_upscale(&seen, u);
    check(done1 && marshalled && !done0 && !done2 && !doneNone && seen.calls == 3,
          "focus upscaler: the core's view marshalled into SqvfrFocusUpscale (size set); 1 done, 0 or 2 declined "
          "(FSR), none set: FSR without a call");
    // list_state (appended 2026-12-17) after set_focus_upscaler, the table's new end: a core's table before it
    // doesn't reach it (a mod then declines what needs a state); refused with nothing started or no list.
    SqvfrD3D12MultiView beforeState = *t;
    beforeState.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, list_state));
    const auto* preStateCore = &beforeState;
    int32_t st = -1;
    check(t->list_state &&
              offsetof(SqvfrD3D12MultiView, list_state) + sizeof(t->list_state) ==
                  offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler) &&
              offsetof(SqvfrD3D12MultiView, list_state) + sizeof(preStateCore->list_state) > preStateCore->size &&
              t->list_state(nullptr, nullptr, 0, &st) == 0 && st == -1,
          "d3d12_multiview: list_state appended after set_focus_upscaler (the table's end); a core's table before it "
          "doesn't reach it; refused with no list");
    // focus_aa_after_upscaler (appended 2026-12-17) after list_state, the table's new end: a core's table before it
    // doesn't reach it (a mod's observer then arms nothing: the copy site only, as before); refused with nothing
    // started.
    SqvfrD3D12MultiView beforeArm = *t;
    beforeArm.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler));
    const auto* preArmCore = &beforeArm;
    SqvfrFocusAaInputs armIn{sizeof(SqvfrFocusAaInputs)};
    check(t->focus_aa_after_upscaler &&
              offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler) + sizeof(t->focus_aa_after_upscaler) ==
                  offsetof(SqvfrD3D12MultiView, framegen_view) &&  // (framegen's entries appended after it since)
              offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler) + sizeof(preArmCore->focus_aa_after_upscaler) >
                  preArmCore->size &&
              t->focus_aa_after_upscaler(&armIn) == 0 && t->focus_aa_after_upscaler(nullptr) == 0,
          "d3d12_multiview: focus_aa_after_upscaler appended after list_state (framegen_view after it); a core's table "
          "before it doesn't reach it; refused with nothing started");
    check(SQVFR_MV12_FOCUS_AA == 53 && SQVFR_MV12_FOCUS_AA_RESETS == 54 && t->count(SQVFR_MV12_FOCUS_AA) == 0 &&
              t->count(SQVFR_MV12_FOCUS_AA_RESETS) == 0,
          "d3d12_multiview: the focus AA counters appended after FOCUS_COPIES (53, 54), 0 with nothing run");
    // The counters appended after HAND_BACKS_DROPPED keep their numbers (a mod built before them never asks).
    check(SQVFR_MV12_PER_EYE_UAV_KEPT == SQVFR_MV12_HAND_BACKS_DROPPED + 1 && SQVFR_MV12_FOCUS_COPIES == 52 &&
              t->count(SQVFR_MV12_FOCUS_COPIES) == 0 && t->count(SQVFR_MV12_POST_HELD) == 0,
          "d3d12_multiview: counters appended after HAND_BACKS_DROPPED, 0 in a process where nothing started");
    // Focus textures' counters (appended 2026-12-21): after FOCUS_AA_RESETS, 0 with nothing run; the old numbers and
    // an unknown one unchanged (a mod built before them never asks; an older core answers 0 for them, no notice).
    check(SQVFR_MV12_FOCUS_TEXTURES_MADE == 55 && SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD == 56 &&
              SQVFR_MV12_FOCUS_TEXTURES_FAILED == 57 && t->count(SQVFR_MV12_FOCUS_TEXTURES_MADE) == 0 &&
              t->count(SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD) == 0 && t->count(SQVFR_MV12_FOCUS_TEXTURES_FAILED) == 0 &&
              t->count(SQVFR_MV12_FOCUS_AA_RESETS) == 0 && t->count(58) == 0,
          "d3d12_multiview: the focus textures' counters appended after FOCUS_AA_RESETS (55-57), 0 with nothing run; "
          "an unknown counter 0");
}
