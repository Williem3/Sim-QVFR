// Part of mvr_pass.cpp's translation unit (included once, in order): dash digits (mvr_pass.h mvr_dash_digits; the
// rules in live_screen.h, the change mask and the far vectors in engine/screen_changes.h). At the game's binds of
// render targets each texture's binds are noted on the texture itself (RenderTargetNote, its private data); a car part
// with a slot is looked at once per draw identity (its CarDrawKey, again about every kLiveRecheckFrames, staggered by
// slot): a pixel shader input that is a plain 2D render target redrawn in several of the last frames, never with a depth
// target, is its screen. A screen stays one while it isn't redrawn (kLiveKeepUndrawnFrames once it earned that,
// kLiveKeepNewFrames before); a texture's binds ask the parts that looked at it to look again at once when it becomes a
// screen or a screen is drawn with a depth target (live_relook_wanted). At that part's draws the engine compares the
// screen with its last frame (once per texture and frame), and the part draws with its screen mark twin, the mask and
// the selector bound. Included only by mvr_pass.cpp, inside its anonymous namespace (lmu::<anonymous>), after
// mvr_pass_twins.h; no includes of its own: mvr_pass.cpp's.
#pragma once

// The texture's RenderTargetNote (private data).
constexpr GUID kLiveTargetNoteGuid = {0x2b7d64c1, 0x5e0a, 0x4f3b, {0x9c, 0x12, 0x7a, 0xe4, 0x31, 0x88, 0x0d, 0x5f}};

// The caller of the hooked OMSetRenderTargets (its detour's return address): Sim-QVFR's own images' binds are not the
// game's (mvr_pass_hook_install.h Detours).
thread_local const void* omCaller = nullptr;  // (deferred contexts' binds on worker threads share the detour)
bool liveAnyCallerForTests = false;  // mvr_live_any_caller_for_tests: the tests' binds (all in one image) count
// mvr_live_test_controls: the tests' controls, each fix turned off: our bindings kept across a command list that cleared
// the state; the key not looked at per draw (off from the frame's end only).
bool liveTestKeepAcrossLists = false, liveTestKeyAtFrameEnd = false;

// The frame's answer (mvr_frame_end, mvr_dash_digits): the car slots feed DLSS's vectors, the key is on, DLSS runs the
// views and not FSR (untested there). Off: one check per bind and per car draw, nothing else.
void live_decide() {
    const bool dlss = g.liveForTests || (simqvfr::dlss_wanted() && simqvfr::dlss_upscaler_in_use() != 1);
    const bool was = g.liveOn;
    g.liveOn = g.slotsOn && g.slotsLevel >= 2 && g.liveMode.load(std::memory_order_relaxed) != 0 && dlss;
    if (was && !g.liveOn)  // off: every screen forgotten, the counts on their way dropped (on again: seen anew)
        g.screens.reset();
}

// A caller in one of Sim-QVFR's own images (a module whose file name starts with sim-qvfr or sim_qvfr): looked up once
// per module, its address range kept (a few modules: the game's, its DLLs, ours).
bool caller_is_ours(const void* at) {
    struct Range {
        uintptr_t base = 0, end = 0;
        bool ours = false;
    };
    static Range ranges[32];
    static int count = 0;
    static uintptr_t nowhere[8] = {};  // addresses in no module (generated code): not ours, remembered as they are
    static int nowhereNext = 0;
    const auto a = reinterpret_cast<uintptr_t>(at);
    for (int i = 0; i < count; ++i)
        if (a >= ranges[i].base && a < ranges[i].end) return ranges[i].ours;
    for (const uintptr_t n : nowhere)
        if (n == a && a) return false;
    HMODULE module = nullptr;
    if (!at ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(at), &module)) {
        if (at) nowhere[nowhereNext++ % std::size(nowhere)] = a;
        return false;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const char*>(dos) + dos->e_lfanew);
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* name = std::wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    const bool ours = _wcsnicmp(name, L"sim-qvfr", 8) == 0 || _wcsnicmp(name, L"sim_qvfr", 8) == 0;
    if (count < static_cast<int>(std::size(ranges)))
        ranges[count++] = {reinterpret_cast<uintptr_t>(module),
                           reinterpret_cast<uintptr_t>(module) + nt->OptionalHeader.SizeOfImage, ours};
    return ours;
}

bool read_note(ID3D11Resource* r, RenderTargetNote& note) {
    UINT size = sizeof(note);
    if (SUCCEEDED(r->GetPrivateData(kLiveTargetNoteGuid, &size, &note)) && size == sizeof(note)) return true;
    note = RenderTargetNote{};
    return false;
}

// The gap lines' rate: the first kLiveGapLinesFree, then one per kLiveRecheckFrames, the ones left out counted into the
// next.
constexpr unsigned kLiveGapLinesFree = 16;
bool live_gap_line_due() {
    if (g.liveGapLines >= kLiveGapLinesFree && g.carFrame < g.liveGapLineNext) {
        ++g.liveGapLinesQuiet;
        return false;
    }
    ++g.liveGapLines;
    g.liveGapLineNext = g.carFrame + kLiveRecheckFrames;
    return true;
}

// A texture's size for the gap lines (0 x 0: not a 2D texture).
void live_size(ID3D11Resource* r, UINT& w, UINT& h) {
    w = h = 0;
    ComPtr<ID3D11Texture2D> t;
    if (!r || FAILED(r->QueryInterface(IID_PPV_ARGS(&t)))) return;
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    w = d.Width, h = d.Height;
}

// Car part `lookedBy` - 1 looks at its textures again at its next draw (live_relook_wanted), not at its recheck; a
// texture it didn't watch (`pick`) only while it shows no screen. A slot another part has now: one look more.
void live_relook(uint32_t lookedBy, bool pick) {
    const size_t slot = lookedBy - 1;
    if (slot >= g.liveSlots.size()) return;
    State::LiveSlot& e = g.liveSlots[slot];
    if (!e.known || (pick && e.reg >= 0)) return;
    e.next = std::min(e.next, g.carFrame);
    e.relook = true;
}

// The game's bind of render targets (any, inside a pass or not): each texture's note for this frame, with whether a
// depth target is bound beside it.
void live_note_targets(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (!rtvs || n == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) return;
    Timed timed(g.time.liveNotes);  // (lmu_mvr_timing: the car slots' CPU line)
    if (!liveAnyCallerForTests && caller_is_ours(omCaller)) return;
    for (UINT i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (!rtvs[i] || rtvs[i] == g.slotRtv.Get()) continue;
        ID3D11Resource* r = nullptr;
        rtvs[i]->GetResource(&r);
        if (!r) continue;
        RenderTargetNote note;
        const bool had = read_note(r, note);
        g.liveTargetsTracked += had ? 0 : 1;
        bool store = note_bound(note, g.carFrame, dsv != nullptr) || !had;  // (a later bind in the frame: no store)
        // (said only of a screen the engine still holds a copy of that its next watch, in the next frame at the latest,
        // compares with: kept by the rule; not a part's second screen, nor one whose copy went back or starts again)
        const bool keptGap = store && note.screen && note.undrawn && note.since == g.carFrame && !dsv &&
                             live_keep_earned(note) && note.undrawn < kLiveKeepUndrawnFrames &&
                             g.screens.kept(r, g.carFrame + 1);
        g.liveKeptGaps += keptGap ? 1 : 0;
        if (keptGap && live_gap_line_due()) {
            UINT w = 0, h = 0;
            live_size(r, w, h);
            unsigned parts = 0;
            for (const uint32_t p : note.lookedBy) parts += p ? 1 : 0;
            simqvfr::logf(
                "lmu dlss dash digits: kept through a gap: the %ux%u screen of car part slot %d (%u parts) drawn into "
                "again after %llu frames undrawn: still watched, its first change compared with its last copy (%u gap "
                "lines left out before)",
                w, h, static_cast<int>(note.lookedBy[0]) - 1, parts, static_cast<unsigned long long>(note.undrawn),
                g.liveGapLinesQuiet);
            g.liveGapLinesQuiet = 0;
        }
        if (live_relook_wanted(note, g.carFrame, dsv != nullptr)) {
            for (uint32_t& p : note.lookedBy) {
                if (p) live_relook(p, !note.screen);
                p = 0;  // one ask per look (each look names its part again)
            }
            note.screen = false;
            store = true;
        }
        if (store) r->SetPrivateData(kLiveTargetNoteGuid, sizeof(note), &note);
        r->Release();
    }
}

// A verdict's class for the caps on its lines: watched, drawn with a depth target, the other refusals.
int live_line_class(LiveVerdict v) {
    return v == LiveVerdict::marked ? 0 : v == LiveVerdict::withDepth ? 1 : 2;
}

// One texture a car part samples at t<srvSlot>: its verdict, its note's look counted, the verdict logged once per texture
// (up to kLiveLoggedTextures lines per class; "not yet" waits for the next look) with its size, format and mips from its
// description and the sampler the part's twin looks the mask up with.
LiveVerdict live_look_at(ID3D11Texture2D* t, int slot, unsigned srvSlot, const ScreenMarkInfo* info) {
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    RenderTargetNote note;
    read_note(t, note);
    const LiveVerdict v = live_verdict(d, g.slotW, g.slotH, note, g.carFrame);
    if (!(d.BindFlags & D3D11_BIND_RENDER_TARGET)) return v;  // an ordinary texture: nothing to note or say
    ++note.looks;
    note.screen = v == LiveVerdict::marked;
    if (live_verdict_watchable(v))
        note_looked_by(note, slot);
    else  // (a refusal of the texture itself: every part's)
        for (uint32_t& p : note.lookedBy) p = 0;
    const uint32_t said = 1 + static_cast<uint32_t>(v);
    if (v != LiveVerdict::notYet && note.logged != said) {
        note.logged = said;
        ++g.liveVerdicts[static_cast<int>(v)];  // (counted also once the lines are capped)
        const int cls = live_line_class(v);
        if (g.liveTexturesLogged[cls] < kLiveLoggedTextures) {
            ++g.liveTexturesLogged[cls];
            char sampler[160] = "no screen mark twin for this register";
            const unsigned s =
                info && srvSlot < 32 && (info->registers >> srvSlot & 1) ? info->samplers[srvSlot] : 0xffu;
            if (s < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT) {
                ID3D11SamplerState* state = nullptr;
                g.context->PSGetSamplers(s, 1, &state);
                D3D11_SAMPLER_DESC sd{};
                if (state) {
                    state->GetDesc(&sd);
                    state->Release();
                    std::snprintf(sampler, sizeof(sampler),
                                  "sampler s%u: filter 0x%x, max anisotropy %u, LOD %.3g..%.3g, "
                                  "address %d/%d",
                                  s, static_cast<unsigned>(sd.Filter), sd.MaxAnisotropy, sd.MinLOD, sd.MaxLOD,
                                  static_cast<int>(sd.AddressU), static_cast<int>(sd.AddressV));
                } else {
                    std::snprintf(sampler, sizeof(sampler), "sampler s%u: none bound (D3D11's default)", s);
                }
            }
            simqvfr::logf(
                "lmu dlss dash digits: texture %ux%u format %d, %u mips, x%u%s (car part slot %d, t%u, %s): a "
                "render target in %u of the last %u frames, %u with a depth target: %s",
                d.Width, d.Height, static_cast<int>(d.Format), d.MipLevels, d.ArraySize,
                d.SampleDesc.Count > 1 ? " multisampled" : "", slot, srvSlot, sampler, frames_bound(note, g.carFrame),
                kLiveWindowFrames, frames_bound(note, g.carFrame, true), live_verdict_text(v));
        } else if (!g.liveLimitSaid[cls]) {
            g.liveLimitSaid[cls] = true;
            simqvfr::logf(
                "lmu dlss dash digits: %u textures' verdicts \"%s\" logged: the limit for them; later ones "
                "counted only (the 900-frame line)",
                kLiveLoggedTextures,
                cls == 0   ? "watched"
                : cls == 1 ? "with a depth target"
                           : "other refusals");
        }
    }
    t->SetPrivateData(kLiveTargetNoteGuid, sizeof(note), &note);
    return v;
}

// Car part `slot` (drawn now with key `key`, its frame before known): which of its textures, if any, is its screen?
// Looked at once per key and slot, again after about kLiveRecheckFrames (staggered by slot; sooner while a texture's
// evidence is incomplete).
void live_learn(int slot, const CarDrawKey& key) {
    if (slot < 0 || static_cast<unsigned>(slot) >= kCarSlots) return;
    if (g.liveSlots.size() != kCarSlots) g.liveSlots.assign(kCarSlots, State::LiveSlot{});
    State::LiveSlot& e = g.liveSlots[static_cast<size_t>(slot)];
    if (e.known && e.key == key && g.carFrame < e.next) return;
    const bool relook = e.relook && e.key == key;
    e.relook = false;
    e.key = key;
    e.next = g.carFrame + kLiveRecheckFrames + static_cast<uint64_t>(slot) % kLiveRecheckFrames;
    e.known = true;
    ++g.livePartsLooked;
    ScreenMarkInfo info;
    UINT size = sizeof(info);
    const bool twinned =
        g.gamePs && SUCCEEDED(g.gamePs->GetPrivateData(kPsScreenMarkGuid, &size, &info)) && size == sizeof(info);
    ID3D11ShaderResourceView* srvs[kLiveTextureSlots] = {};
    g.context->PSGetShaderResources(0, kLiveTextureSlots, srvs);
    int reg = -1;
    ComPtr<ID3D11Texture2D> screen, was;  // its screen now, and the one it showed if that is no screen now
    for (unsigned i = 0; i < kLiveTextureSlots; ++i) {
        if (!srvs[i]) continue;
        ComPtr<ID3D11Resource> r;
        srvs[i]->GetResource(&r);
        srvs[i]->Release();
        ComPtr<ID3D11Texture2D> t;
        if (!r || FAILED(r.As(&t))) continue;
        const LiveVerdict v = live_look_at(t.Get(), slot, i, twinned ? &info : nullptr);
        if (static_cast<int>(i) == e.reg && v != LiveVerdict::marked) was = t;
        if (v == LiveVerdict::marked && reg >= 0 && g.liveSecondSaid < 8) {
            ++g.liveSecondSaid;  // (one screen a part: the twin looks one register up)
            simqvfr::logf(
                "lmu dlss dash digits: car part slot %d shows a second screen at t%u: left out (its screen at "
                "t%d is watched)",
                slot, i, reg);
        }
        if (v == LiveVerdict::marked && reg < 0) {
            reg = static_cast<int>(i);
            screen = t;
        }
        if (v == LiveVerdict::notYet)   // drawn into lately, not yet often enough to tell: looked at again soon
            e.next = std::min<uint64_t>(e.next, g.carFrame + kLiveWindowFrames);
    }
    if (was && reg != e.reg) g.screens.forget(was.Get());  // (a livery baked over a few frames: its entry back now)
    RenderTargetNote note;
    if (screen) read_note(screen.Get(), note);
    if (screen && !live_keep_earned(note))  // not a live screen for long yet: looked at again soon, let go soon
        e.next = std::min<uint64_t>(e.next, g.carFrame + kLiveWindowFrames);
    if (relook && reg >= 0 && e.reg < 0 && live_gap_line_due()) {  // a bind asked: picked up before the recheck
        UINT w = 0, h = 0;
        live_size(screen.Get(), w, h);
        simqvfr::logf(
            "lmu dlss dash digits: picked up: the %ux%u screen of car part slot %d watched %llu frames after it was "
            "drawn into again (%llu frames undrawn before; 0: a new screen), not at the recheck (%u gap lines left out "
            "before)",
            w, h, slot, static_cast<unsigned long long>(g.carFrame - note.since),
            static_cast<unsigned long long>(note.undrawn), g.liveGapLinesQuiet);
        g.liveGapLinesQuiet = 0;
    }
    if ((e.reg >= 0) == (reg >= 0)) {
        e.reg = reg;
        return;
    }
    e.reg = reg;
    g.liveMarked = reg >= 0 ? g.liveMarked + 1 : (g.liveMarked ? g.liveMarked - 1 : 0);
    if (g.liveLogged < 16) {
        ++g.liveLogged;
        simqvfr::logf("lmu dlss dash digits: car part slot %d %s (%u screens now)", slot,
                      reg >= 0 ? "shows a screen: watched for changes"
                               : "no longer shows a screen (another part, or its texture no longer redrawn)",
                      g.liveMarked);
    }
}

// A watch's answer other than a compare, once per kind and texture size (the engine's 900-frame line counts them all).
void live_watch_said(simqvfr::ScreenWatch verdict, ID3D11Resource* r) {
    static unsigned said = 0;
    static uint64_t seen[16] = {};
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    UINT w = 0, h = 0;
    ComPtr<ID3D11Texture2D> t;
    if (SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&t)))) {
        D3D11_TEXTURE2D_DESC d;
        t->GetDesc(&d);
        w = d.Width, h = d.Height;
    }
    const uint64_t key = (uint64_t{w} << 40) ^ (uint64_t{h} << 16) ^ static_cast<uint64_t>(verdict);
    for (unsigned i = 0; i < said && i < 16; ++i)
        if (seen[i] == key) return;
    if (said >= 16) return;
    seen[said++] = key;
    simqvfr::logf("lmu dlss dash digits: the %ux%u screen's watch: %s", w, h, simqvfr::screen_watch_text(verdict));
}

// Our mask and selector off t126 / t125 (a pass's end, the slot target unbound).
void live_unbind() {
    g.liveWanted = false;
    if (!g.liveMaskBound && !g.liveSelectorBound) return;
    ID3D11ShaderResourceView* none[2] = {};
    g.context->PSSetShaderResources(simqvfr::kScreenSelectorRegister, 2, none);
    g.liveMaskBound = g.liveSelectorBound = nullptr;
}

// The car draw about to go out with slot `slot` (-1: no car part): a screen's part draws with its mark twin, its
// screen watched first (once per texture and frame), the mask and the selector bound; anything else without.
void live_draw(int slot) {
    bool want = false;
    if ((liveTestKeyAtFrameEnd || g.liveMode.load(std::memory_order_relaxed) != 0) && slot >= 0 &&
        static_cast<size_t>(slot) < g.liveSlots.size() && g.liveSlots[static_cast<size_t>(slot)].reg >= 0 && g.gamePs) {
        Timed timed(g.time.liveNotes);
        ++g.liveDraws;
        const unsigned reg = static_cast<unsigned>(g.liveSlots[static_cast<size_t>(slot)].reg);
        const PsTwinEntry& twins = ps_entry(g.gamePs);
        ID3D11ShaderResourceView* screen = nullptr;
        if (twins.markRegisters >> reg & 1)
            g.context->PSGetShaderResources(reg, 1, &screen);
        else
            ++g.liveNoTwin;
        if (screen) {
            ComPtr<ID3D11Resource> r;
            screen->GetResource(&r);
            RenderTargetNote note;
            read_note(r.Get(), note);
            const bool redrawn = redrawn_since_watch(note, g.carFrame);
            // A texture no look has seen (a new one at the screen's register), drawn into as a screen: this part's
            // screen, so a gap keeps it and a depth target drops it as for the one it looked at.
            const bool adopt = !note.lookedBy[0] && frames_bound(note, g.carFrame) >= kLiveMinFrames &&
                               !frames_bound(note, g.carFrame, true);
            if (note.watched != g.carFrame || adopt) {
                note.watched = g.carFrame;
                if (adopt) {
                    note_looked_by(note, slot);
                    note.screen = true;
                }
                r->SetPrivateData(kLiveTargetNoteGuid, sizeof(note), &note);
            }
            const bool was = g.replaying;  // our copy and compare, not the game's
            g.replaying = true;
            simqvfr::ScreenWatch verdict = simqvfr::ScreenWatch::failed;
            ID3D11ShaderResourceView* mask = g.screens.watch(g.context, screen, g.carFrame, redrawn, &verdict);
            g.replaying = was;
            if (verdict == simqvfr::ScreenWatch::compared)
                g.liveMaskBound = nullptr;  // (the compare's writes unbound our view of the mask, if it was bound)
            if (mask) {
                ID3D11ShaderResourceView* selector = g.screens.selector(g.context, reg);
                if (selector && (mask != g.liveMaskBound || selector != g.liveSelectorBound)) {
                    ID3D11ShaderResourceView* both[2] = {selector, mask};
                    g.context->PSSetShaderResources(simqvfr::kScreenSelectorRegister, 2, both);
                    g.liveMaskBound = mask;
                    g.liveSelectorBound = selector;
                }
                want = selector != nullptr;
            }
            if (verdict != simqvfr::ScreenWatch::again && verdict != simqvfr::ScreenWatch::compared &&
                verdict != simqvfr::ScreenWatch::unchanged)
                live_watch_said(verdict, r.Get());
            screen->Release();
        }
    }
    if (want != g.liveWanted) {
        g.liveWanted = want;
        update_ps();
    }
    if (want && g.liveTwinBound) {
        ++g.liveMarkDraws;
        g.livePassMarks = true;
    }
}

// The mark bit DLSS gets for this pass: only once a screen's part drew with its mark twin.
uint32_t live_mark_bit() {
    return g.liveOn && g.livePassMarks && g.liveMode.load(std::memory_order_relaxed) != 0 ? simqvfr::kSlotWordMark : 0;
}

// Every ~900 frames: what dash digits did; when it doesn't run, why, once for each reason.
void live_screens_line() {
    const int mode = g.liveMode.load(std::memory_order_relaxed);
    if (!g.liveOn) {
        const int why = (mode ? 1 : 0) | (g.slotsOn ? 2 : 0) | (g.slotsLevel >= 2 ? 4 : 0) |
                        (simqvfr::dlss_wanted() ? 8 : 0) | (simqvfr::dlss_upscaler_in_use() == 1 ? 16 : 0);
        if (why == g.liveOffWhy) return;
        g.liveOffWhy = why;
        simqvfr::logf("lmu dlss dash digits: not running (lmu_dlss_dash_digits=%d, car slots %s level %d, DLSS %s)",
                      mode, g.slotsOn ? "on at" : "off,", g.slotsLevel,
                      simqvfr::dlss_upscaler_in_use() == 1 ? "off: FSR runs the views (untested there)"
                      : simqvfr::dlss_wanted()             ? "on"
                                                           : "off");
        return;
    }
    g.liveOffWhy = -1;
    const unsigned* n = g.liveVerdicts;
    using V = LiveVerdict;
    simqvfr::logf(
        "lmu dlss dash digits: lmu_dlss_dash_digits=%d; %llu render targets noted, %llu car part looks, %u "
        "parts show a screen now, %llu screen draws (%llu with the mark twin, %llu without a twin for their "
        "register); distinct textures: %u watched, %u with a depth target, %u multisampled, %u too rarely "
        "drawn into, %u not plain",
        mode, static_cast<unsigned long long>(g.liveTargetsTracked), static_cast<unsigned long long>(g.livePartsLooked),
        g.liveMarked, static_cast<unsigned long long>(g.liveDraws), static_cast<unsigned long long>(g.liveMarkDraws),
        static_cast<unsigned long long>(g.liveNoTwin), n[static_cast<int>(V::marked)],
        n[static_cast<int>(V::withDepth)], n[static_cast<int>(V::multisampled)], n[static_cast<int>(V::rarely)],
        n[static_cast<int>(V::notPlain)]);
    g.liveDraws = g.liveMarkDraws = g.liveNoTwin = 0;
}
