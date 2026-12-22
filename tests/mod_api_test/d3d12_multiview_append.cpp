// mod_api_test: the D3D12 multi-view service's append to ABI 1, as older cores and mods meet it.

#include "common.h"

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
            offsetof(SqvfrD3D12MultiView, framegen_caps) + sizeof(t->framegen_caps) == sizeof(SqvfrD3D12MultiView) &&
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
    t->set_focus_upscaler(fake, &seen);
    const bool done1 = simqvfr::mod_api::mv12_upscale(&seen, u);
    const bool marshalled =
        seen.calls == 1 && seen.in.size == sizeof(SqvfrFocusUpscale) && seen.in.list == u.list && seen.in.eye == 1 &&
        seen.in.colour == u.colour && seen.in.depth == u.depth && seen.in.motion == u.motion &&
        seen.in.output == u.output && seen.in.width == 640 && seen.in.height == 480 && seen.in.density[0] == 5.0f &&
        seen.in.density[1] == 4.5f && seen.in.jitter[0] == 0.25f && seen.in.jitter[1] == -0.5f && seen.in.reset == 1 &&
        seen.in.gameList == reinterpret_cast<void*>(0x60) && seen.in.exposure == reinterpret_cast<void*>(0x70) &&
        seen.in.exposureWanted == 1 && offsetof(SqvfrFocusUpscale, exposure) > offsetof(SqvfrFocusUpscale, gameList);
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
}
