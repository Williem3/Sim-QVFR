// The focus views' temporal AA (focus_aa): FSR at 1x on each focus view.
#include "engine/multiview/focus_aa.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/deferred_camera.h"
#include "engine/multiview/start.h"
#include "engine/multiview/frame.h"
#include "engine/multiview/api_debug.h"
#include "engine/multiview/api_focus.h"
#include "engine/multiview/focus_corners.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- the focus views' temporal AA (SqvfrD3D12MultiView::focus_aa): FSR at 1x on each focus view ----
//
// The focus views of the game's temporal-AA inputs (colour, depth, motion) copied out of slice 1 (focus_copy), the
// vectors made focus pixels (x density, plus the box's move: kFocusMvCs), FSR on the list given, its output handed back
// into slice 1 where the game's output for that eye goes (focus_hand_back). Off unless [experiment] focus_aa=1.
constexpr UINT kAaRing = 32;
void* upscalerContext = nullptr;

// A new device (a new session): what was made on the old one let go (FSR's contexts retired, textures buried), made
// again on the new one at its first use.
void aa_reset_for(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(aa.lock);
    if (aa.device == d) return;
    for (FocusAa::Eye& e : aa.eyes) {
        aa_fsr_let_go(e, static_cast<int>(&e - aa.eyes), "a new device");
        // (std::addressof: ComPtr's own & releases what it holds, and the grave got nothing)
        ComPtr<ID3D12Resource>* const owned[] = {std::addressof(e.colour), std::addressof(e.depth),
                                                 std::addressof(e.vectorsIn), std::addressof(e.vectors),
                                                 std::addressof(e.output)};
        for (ComPtr<ID3D12Resource>* t : owned)
            if (*t) bury(std::move(*t));
        e = FocusAa::Eye{};
    }
    aa.root.Reset();
    aa.pso.Reset();
    aa.heap.Reset();
    aa.tried = aa.ready = false;
    aa.why.clear();
    aa.device = d;
}

DXGI_FORMAT aa_typed(DXGI_FORMAT f) {  // a typeless format's float (or unorm) reading: FSR makes views of ours
    switch (format_family(f)) {
        case DXGI_FORMAT_R32_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:
            return f;
    }
}

bool aa_setup(ID3D12Device* d) {
    if (aa.ready) return true;
    if (aa.tried) return false;
    aa.tried = true;
    Own own;
    const std::wstring folder;  // (AMD's DLLs beside Sim-QVFR or the game)
    aa.fsrOk = fsr::start12(d, folder.c_str(), fsr::Provider::Newest, aa.why);
    // (with the mod's upscaler asked for, FSR is only its fallback: the rest is set up without it)
    if (!aa.fsrOk && !(opts.focusAaFlags & kFocusAaModUpscaler)) return false;
    if (!aa.fsrOk && say(kSayFocusAaFsrOff, 1))
        logf(
            "d3d12 multiview: focus aa: FSR didn't start (%s): the mod's upscaler alone (a focus view it declines "
            "keeps the game's own output)",
            aa.why.c_str());
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kFocusMvCs, sizeof(kFocusMvCs) - 1, "mv12_focus_mv", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &code, &errors))) {
        aa.why = "the vectors' shader didn't compile";
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}};
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 6};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {1, &ranges[0]};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[2].DescriptorTable = {1, &ranges[1]};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(d, 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&aa.root)))) {
        aa.why = "the vectors' root signature";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = aa.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kAaRing * 4,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&aa.pso))) ||
        FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&aa.heap)))) {
        aa.why = "the vectors' pipeline or heap";
        return false;
    }
    aa.step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    aa.ready = true;
    return true;
}

bool aa_texture(ID3D12Device* d, ComPtr<ID3D12Resource>& t, uint32_t w, uint32_t h, DXGI_FORMAT f, bool uav,
                D3D12_RESOURCE_STATES state) {
    if (t) {
        const D3D12_RESOURCE_DESC od = t->GetDesc();
        if (od.Width == w && od.Height == h && od.Format == f &&
            (!uav || (od.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
            return true;
        vram_unmade(kVramAa, alloc_bytes(d, od));  // (net: let go)
        bury(std::move(t));
    }
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 w,
                                 h,
                                 1,
                                 1,
                                 f,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
    Own own;
    if (!vram_room_for(d, alloc_bytes(d, rd), kVramAa) ||
        FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&t)))) {
        t.Reset();
        return false;
    }
    return true;
}

void aa_tally_log() {  // (under aa.lock) one line a second while it runs
    const ULONGLONG now = GetTickCount64();
    if (!aa.secondStart) aa.secondStart = now;
    if (now - aa.secondStart < 1000) return;
    if (aa.byMod[0] + aa.byMod[1] + aa.byFsr[0] + aa.byFsr[1] + aa.notDone[0] + aa.notDone[1])
        logf(
            "d3d12 multiview: focus aa: last second, left: by the mod's upscaler %llu / by FSR %llu / not %llu; right: "
            "by the mod's upscaler %llu / by FSR %llu / not %llu; history resets: %llu first frame, %llu size, %llu "
            "density, %llu box jump, %llu the game's",
            static_cast<unsigned long long>(aa.byMod[0]), static_cast<unsigned long long>(aa.byFsr[0]),
            static_cast<unsigned long long>(aa.notDone[0]), static_cast<unsigned long long>(aa.byMod[1]),
            static_cast<unsigned long long>(aa.byFsr[1]), static_cast<unsigned long long>(aa.notDone[1]),
            static_cast<unsigned long long>(aa.resets[kAaFirst]), static_cast<unsigned long long>(aa.resets[kAaSize]),
            static_cast<unsigned long long>(aa.resets[kAaDensity]), static_cast<unsigned long long>(aa.resets[kAaJump]),
            static_cast<unsigned long long>(aa.resets[kAaGame]));
    aa.secondStart = now;
    for (int e = 0; e < 2; ++e) aa.byMod[e] = aa.byFsr[e] = aa.notDone[e] = 0;
    std::fill(std::begin(aa.resets), std::end(aa.resets), 0);
}

int aa_refuse(const char* why, int eye) {  // (under aa.lock)
    ++aa.notDone[eye & 1];
    focus_corners_eye_refused(eye);  // (its corners drawn whole until a fill of it runs again)
    aa_count(why);
    if (say(kSayFocusAa, 12))
        logf("d3d12 multiview: focus aa: focus view %d not anti-aliased: %s (the game's own output stays)", eye, why);
    aa_tally_log();
    return 0;
}

// ---- FSR's contexts: each one's size as measured when made and when let go (the process's usage before and after:
// approximate, other threads allocate too) ----
std::atomic<int64_t> aaFsrLive{0}, aaFsrBytes{0};
FsrBookings aaFsrBookings;  // (under aa.lock) the memory guard's bookings of contexts let go, given back when destroyed
uint64_t aa_usage(ID3D12Device* d) {
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    return memory_info(d, m) ? m.CurrentUsage : 0;
}
long long aa_mb(int64_t b) {
    return static_cast<long long>((b < 0 ? b - (1 << 19) : b + (1 << 19)) / (1 << 20));
}
void aa_fsr_made(FocusAa::Eye& me, int eye, uint64_t before, ID3D12Device* d) {  // (under aa.lock)
    const uint64_t after = aa_usage(d);
    me.fsrBytes = before && after ? static_cast<int64_t>(after) - static_cast<int64_t>(before) : 0;
    aaFsrLive.fetch_add(1);
    aaFsrBytes.fetch_add(me.fsrBytes);
    static std::atomic<uint32_t> lines{0};
    if (lines.fetch_add(1) < 64)
        logf(
            "d3d12 multiview: focus aa: focus view %d: FSR context made (%ux%u -> %ux%u): about %lld MB (the process's "
            "video memory %llu -> %llu MB, approximate); FSR contexts of focus aa alive %lld, about %lld MB",
            eye, me.w, me.h, me.ow, me.oh, aa_mb(me.fsrBytes), static_cast<unsigned long long>(before >> 20),
            static_cast<unsigned long long>(after >> 20), static_cast<long long>(aaFsrLive.load()),
            aa_mb(aaFsrBytes.load()));
}
void aa_fsr_let_go(FocusAa::Eye& me, int eye, const char* why) {
    if (!me.view) return;
    fsr::release12(me.view, frames.load());
    me.view = nullptr;
    // (the guard's booking given back once the context is really destroyed, kRetireFrames12 on: aa_fsr_collect)
    if (me.fsrBooked && !aaFsrBookings.add(frames.load() + fsr::kRetireFrames12, me.fsrBooked))
        vram_unmade(kVramAa, me.fsrBooked);
    me.fsrBooked = 0;
    aaFsrLive.fetch_sub(1);
    aaFsrBytes.fetch_sub(me.fsrBytes);
    static std::atomic<uint32_t> lines{0};
    if (lines.fetch_add(1) < 64)
        logf(
            "d3d12 multiview: focus aa: focus view %d: FSR context released (%s): about %lld MB when made, destroyed "
            "%llu frames on (lists recorded with it may still run); FSR contexts of focus aa alive %lld",
            eye, why, aa_mb(me.fsrBytes), static_cast<unsigned long long>(fsr::kRetireFrames12),
            static_cast<long long>(aaFsrLive.load()));
    me.fsrBytes = 0;
}
void aa_fsr_collect(ID3D12Device* d) {  // (the given-up ones whose frames are through destroyed, what they freed said)
    const unsigned long long now = frames.load();
    const unsigned due = fsr::due12(now);
    const uint64_t before = due ? aa_usage(d) : 0;
    fsr::collect12(now);
    if (const uint64_t given = aaFsrBookings.take_due(now)) vram_unmade(kVramAa, given);  // (now really gone)
    if (!due) return;
    const uint64_t after = aa_usage(d);
    static std::atomic<uint32_t> lines{0};
    if (lines.fetch_add(1) < 64)
        logf(
            "d3d12 multiview: focus aa: %u FSR context(s) destroyed: the process's video memory %llu -> %llu MB (about "
            "%lld MB freed, approximate)",
            due, static_cast<unsigned long long>(before >> 20), static_cast<unsigned long long>(after >> 20),
            aa_mb(static_cast<int64_t>(before) - static_cast<int64_t>(after)));
}

}  // namespace impl

bool list_state(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, uint32_t subresource,
                D3D12_RESOURCE_STATES& out) {
    if (!list || !resource || !(opts.stages & kStagePost)) return false;
    return state_in_list(state_of(list), resource, subresource, out);
}

int focus_aa_arm(const FocusAaInputs& in) { return aa_arm(in); }
void set_tail_wanted(uint32_t n) {
    tailWanted.store(n ? n : 4096);
}
void set_screen_masks(bool on) {
    opts.screenMasks = on;
    aa_state_hooks(on || aa_auto() || opts.focusTextures);  // (the root CBVs and heaps the lists set)
}
void set_mask_writers(bool on) {
    opts.maskWriters = on;
}
ScreenMaskCounts screen_mask_counts() {
    ScreenMaskCounts c;
    c.producerDraws = maskProducerDraws.load();
    c.producerRefused = maskProducerRefused.load();
    c.copies = maskCopiesMade.load();
    c.reads = maskReadsDone.load();
    c.tableWrites = maskTableWrites.load();
    c.resolvedBits = maskBitsNow.load();
    std::lock_guard<std::mutex> lock(maskLock);
    c.keys = static_cast<uint32_t>(maskKeys.size());
    return c;
}
std::vector<std::string> screen_mask_ao_lines() {
    std::lock_guard<std::mutex> lock(aoLinesLock);
    std::vector<std::string> out(aoLines.begin(), aoLines.end());
    aoLines.clear();
    return out;
}
void set_focus_aa_for_tests(bool on, int32_t flags) {
    opts.focusAa = on;
    opts.focusAaFlags = flags;
    // (off: the shipping hook set again, as without focus_aa's triggers; focus groups keep them)
    aa_state_hooks(on || opts.screenMasks || opts.focusTextures);
    if (!on) release_held(true);
}
bool queue_focus_job_for_tests(ID3D12GraphicsCommandList* list, int eye, ID3D12Resource* colour, ID3D12Resource* depth,
                               ID3D12Resource* motion, ID3D12Resource* target) {
    if (!aa_auto() || !list || eye < 0 || eye > 1) return false;
    ListState& s = state_of(list);
    AaJob j;
    j.gameList = list;
    j.eye = eye;
    j.in[0] = colour, j.in[1] = depth, j.in[2] = motion;
    j.target = target;
    j.flags = opts.focusAaFlags & (kFocusAaHdr | kFocusAaDepthInverted);
    j.exactOnly = true;
    j.site = kAaSiteAfterUpscaler;
    j.frame = frames.load(std::memory_order_relaxed) + 1;
    j.writeMark = s.roomWrites.size();
    j.gen = s.recordGen;
    aa_queue(j);
    return true;
}
bool hold_in_capture_for_tests(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) {
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (FinalCapture& f : aaFinals)
        if (f.gameList == list && !f.submitted) {
            f.readRefs.emplace_back(resource);
            return true;
        }
    return false;
}
void deferred_image_counts(uint64_t& matched, uint64_t& waits) {
    matched = deferredImageMatched.load();
    waits = deferredImageWaits.load();
}
void camera_motion_counts(uint32_t& checked, uint32_t& found) {
    checked = packingChecked.load();
    found = packingFound.load();
}
double deferred_cpu_ms(double* book) {
    if (book) *book = ms(aaBookTicks.load());
    return ms(aaDeferredTicks.load());
}
void deferred_views(uint64_t& done, uint64_t& dropped) {
    done = aaSpliced.load();
    dropped = aaSpliceDropped.load();
}
void deferred_counts(uint64_t& deferredLists, uint64_t& finals, uint64_t& refused) {
    deferredLists = aaDeferredLists.load();
    finals = aaFinalsDone.load();
    refused = aaFinalsRefused.load();
}

void focus_aa_restart() {
    std::lock_guard<std::mutex> lock(aa.lock);
    bool worked[2] = {};
    for (int e = 0; e < 2; ++e) {
        FocusAa::Eye& me = aa.eyes[e];
        worked[e] = me.modWorked;
        focus_aa_start_again(me.modWorked, me.history);
        me.said = me.saidMod = false;  // (the first lines of the new upscaler said again)
    }
    logf(
        "d3d12 multiview: focus aa: the mod says the game's upscaler changed: both focus views' histories reset, FSR "
        "allowed again where the mod's upscaler declines until it works (it had worked: left %d, right %d)",
        worked[0] ? 1 : 0, worked[1] ? 1 : 0);
}
bool focus_aa_mod_worked_for_tests(int eye, bool& history) {
    std::lock_guard<std::mutex> lock(aa.lock);
    history = aa.eyes[eye & 1].history.have;
    return aa.eyes[eye & 1].modWorked;
}

void set_focus_upscaler(FocusUpscaleFn fn, void* context) {
    std::lock_guard<std::mutex> lock(aa.lock);
    upscaler = fn;
    upscalerContext = context;
    logf("d3d12 multiview: focus aa: the mod's upscaler %s",
         fn ? "set (used with its start flag, FSR the fallback)" : "removed (FSR)");
}

// Focus quality's jitter check (under aa.lock), for an image drawn below DLAA from a followed slot: the jitter told
// against how far its geometry really moved (the slot's clip rows plus the eye's measured jitter x density). A few
// lines per eye and mode; past a few disagreements the core's jitter is off for the session (the game's kept).
void focus_jitter_check(const FocusAaInputs& in, const float (&density)[2], const float (&told)[2]) {
    if (in.shiftSlot >= kFrames || !in.measuredKnown) return;
    AcquireSRWLockShared(&geometryLock);
    const Geometry g = slotGeometry[in.shiftSlot];
    ReleaseSRWLockShared(&geometryLock);
    if (!focus_below(g)) return;
    const int e = in.eye & 1;
    float row[2], disp[2];
    focus_row_displacement(g, e, row);
    const float gap = focus_jitter_gap(row, in.measured, density, told, disp);
    const bool agree = gap <= FocusJitterWatch::kTolerance;
    bool fellBack = false;
    if (jitterWatch.note(e, g.renderScale, agree, fellBack))
        logf(
            "d3d12 multiview: focus upscale: jitter check: slot %u shift %.4f,%.4f; eye %d measured %.4f,%.4f "
            "(predicted %.4f,%.4f); told %.4f,%.4f; displacement from the slot's remap row and the eye's offset "
            "%.4f,%.4f: %s by %.4f px",
            in.shiftSlot, g.coreShift ? g.shift[e][0] : 0.0f, g.coreShift ? g.shift[e][1] : 0.0f, e, in.measured[0],
            in.measured[1], g.predicted[e][0], g.predicted[e][1], told[0], told[1], disp[0], disp[1],
            agree ? "agree" : "DISAGREE", gap);
    if (fellBack) {
        jitterDisagreed.store(true, std::memory_order_relaxed);
        shiftFallback.store(true, std::memory_order_relaxed);
        logf(
            "d3d12 multiview: focus upscale: jitter: the game's kept for the session: the jitter check disagreed %llu "
            "time(s) in %llu (its limit %llu)",
            static_cast<unsigned long long>(jitterWatch.disagreed),
            static_cast<unsigned long long>(jitterWatch.checked),
            static_cast<unsigned long long>(FocusJitterWatch::kDisagreeLimit));
    }
}

int focus_aa(const FocusAaInputs& in) {
    // (every exit says why: the per-second "not done, by reason" line counts it even when its own line is spent)
    if (!opts.focusAa) return aa_count("focus_aa off (the player's [experiment] focus_aa)"), 0;
    if (!in.list || in.eye < 0 || in.eye > 1 ||
        (!(in.ours[0] && in.oursOut) && (!in.colour || !in.depth || !in.motion || !in.gameOutput)))
        return aa_count("an input, the list or the output missing"), 0;
    if (!is_active()) return aa_count("the focus views aren't drawn now (doubling off or the session not running)"), 0;
    if (post_blocked()) return aa_count("post blocked (the post line says why)"), 0;
    if (in.list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        std::lock_guard<std::mutex> lock(aa.lock);
        return aa_refuse("a list that isn't a direct one", in.eye);
    }
    ComPtr<ID3D12Device> d;
    if (FAILED(in.list->GetDevice(IID_PPV_ARGS(&d)))) return aa_count("the list's device not answered"), 0;
    aa_reset_for(d.Get());  // (a device other than the one ours were made on)
    std::lock_guard<std::mutex> lock(aa.lock);
    // The mod's upscaler asked for (its start flag): exact states only, whether or not it has set one yet.
    const bool strict = (opts.focusAaFlags & kFocusAaModUpscaler) != 0;
    aa_fsr_collect(d.Get());
    if (!aa_setup(d.Get())) {
        if (say(kSayFocusAaSetup, 1))
            logf("d3d12 multiview: focus aa: off for the session: %s (the focus views keep the game's own output)",
                 aa.why.c_str());
        return aa_count("off for the session (FSR or our shader didn't start: the line above)"), 0;
    }
    Geometry g;
    if (in.geometrySlot >= 0) {  // (the frame the final pass we draw again was recorded with)
        AcquireSRWLockShared(&geometryLock);
        g = slotGeometry[static_cast<uint32_t>(in.geometrySlot) % kFrames];
        ReleaseSRWLockShared(&geometryLock);
        if (!g.focusW || !g.focusH) return aa_refuse("no focus geometry in the final pass's slot", in.eye);
    } else if (!reader_geometry(state_of(in.list), g)) {  // (focus textures: the list's set's size)
        return aa_refuse("no focus geometry yet", in.eye);
    }
    const bool oursPath = in.ours[0] && in.ours[1] && in.ours[2] && in.oursOut;
    FocusSource src[3];
    ID3D12Resource* tex[3] = {in.colour, in.depth, in.motion};
    static const char* kInput[3] = {"its colour", "its depth", "its motion vectors"};
    for (int i = 0; i < 3 && oursPath; ++i) {  // (ours: laid out as slice 1, in a state we keep)
        src[i].room = in.ours[i];
        src[i].format = in.ours[i]->GetDesc().Format;
        src[i].state = in.oursState;
        src[i].stateFrom = 1;
        src[i].how = 1;
        focus_rects(g, src[i].rect, src[i].density);
    }
    for (int i = 0; i < 3 && !oursPath; ++i) {
        if (!focus_source(in.list, tex[i], src[i])) {
            char t[96];
            std::snprintf(t, sizeof(t), "%s has no focus views the core can find", kInput[i]);
            return aa_refuse(t, in.eye);
        }
    }
    // (d3d12_multiview_logic.h: a state never known refused; with the strict flag, a carried one and a hand-back
    // that would wait for a later list too)
    const int stateFrom[3] = {src[0].stateFrom, src[1].stateFrom, src[2].stateFrom};
    // Exact states only with the mod's upscaler, and at the final pass (in.exactOnly): a carried state only when exact.
    const bool exact = strict || in.exactOnly;
    if (const char* why = oursPath ? nullptr : focus_aa_strict_refusal(exact, stateFrom, room_of(in.gameOutput))) {
        for (int i = 0; i < 3; ++i)  // (which input: its room, the state carried and why not exact, to fix it)
            if (src[i].stateFrom != 1 && src[i].stateFrom != 3 && say(kSayFocusAaWhich, 8))
                logf("d3d12 multiview: focus aa: focus view %d: %s's room texture %p (fmt %d) state 0x%x %s%s", in.eye,
                     kInput[i], static_cast<void*>(src[i].room), static_cast<int>(src[i].format), src[i].state,
                     src[i].stateFrom == 2 ? "carried from a closed list, not exact: " : "not known in this list",
                     src[i].stateFrom == 2 ? src[i].carriedWhy : "");
        return aa_refuse(why, in.eye);
    }
    FocusAa::Eye& me = aa.eyes[in.eye];
    const uint32_t w = src[0].rect[in.eye][2], h = src[0].rect[in.eye][3];
    if (!w || !h) return aa_refuse("an empty focus view", in.eye);
    // Focus quality: drawn smaller than the output below DLAA, upscaled into our texture of the output's size (the
    // deferred list's "ours out"); never handed back into a room's focus views of the drawn size.
    const bool up = focus_upscaled(g) && g.focusW == w && g.focusH == h;
    if (up && !(oursPath && in.oursOut->GetDesc().Width >= 2ull * g.outW && in.oursOut->GetDesc().Height >= g.outH))
        return aa_refuse("focus upscale: drawn below the output's size, and no output texture of that size", in.eye);
    const uint32_t ow = up ? g.outW : w, oh = up ? g.outH : h;
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const DXGI_FORMAT formats[4] = {aa_typed(src[0].format), aa_typed(src[1].format), aa_typed(src[2].format),
                                    aa_typed((oursPath ? in.oursOut : in.gameOutput)->GetDesc().Format)};
    const bool remade =
        me.w != w || me.h != h || me.ow != ow || me.oh != oh || std::memcmp(me.formats, formats, sizeof(formats)) != 0;
    // ([experiment] multiview_focus_mask: the corners filled in them, where each format takes typed UAV loads and
    // stores; else plain copies and the mask off, focus AA as before)
    const DXGI_FORMAT copyFormats[3] = {formats[0], formats[1], formats[2]};
    const bool fillable = focus_corners_copies_uav() && focus_corners_formats_ok(d.Get(), copyFormats);
    if (!aa_texture(d.Get(), me.colour, w, h, formats[0], fillable, read) ||
        !aa_texture(d.Get(), me.depth, w, h, formats[1], fillable, read) ||
        !aa_texture(d.Get(), me.vectorsIn, w, h, formats[2], fillable, read) ||
        !aa_texture(d.Get(), me.vectors, w, h, DXGI_FORMAT_R16G16_FLOAT, true, read) ||
        !aa_texture(d.Get(), me.output, ow, oh, formats[3], true, D3D12_RESOURCE_STATE_COPY_SOURCE)) {
        comp_refuse("focus AA: a texture of ours at the focus textures' size not made", state_of(in.list).comp.get());
        return aa_refuse("a texture of ours not made (the memory guard, or a format refused)", in.eye);
    }
    if (focus_aa_start_over(remade, me.view != nullptr, strict)) {
        aa_fsr_let_go(me, in.eye, "its size or formats changed");
        me.w = w, me.h = h;
        me.ow = ow, me.oh = oh;
        std::memcpy(me.formats, formats, sizeof(formats));
        me.history = {};
        me.said = me.saidMod = false;
    }
    // FSR's context: made when FSR runs (with the mod's upscaler, only as its fallback).
    unsigned fsrResult = 0;
    const auto fsr_view = [&]() {
        if (!aa.fsrOk) return false;
        if (!me.view) {
            const bool depthInverted = (in.flags & kFocusAaDepthInverted) != 0, hdr = (in.flags & kFocusAaHdr) != 0;
            // The game's FSR handed over: AMD's own answer of the context's size first, under the memory guard (the
            // focus views' own: made past it all the same, counted for the mod's notice).
            uint64_t booked = 0;
            if (in.flags & kFocusAaGameFsr) {
                uint64_t bytes = 0;
                unsigned queried = 0;
                const bool asked = fsr::memory12(d.Get(), w, h, ow, oh, depthInverted, hdr, bytes, queried);
                const uint64_t size = fsr_context_bytes(asked, bytes, ow, oh);
                bool past = false;
                const uint32_t guard = opts.vramGuardPercent;  // (0: the guard off, nothing booked)
                if (!vram_room_for(d.Get(), size, kVramAa, &past)) {
                    fsrResult = 0;
                    return false;
                }
                booked = fsr_booked(guard, true, size);
                if (past) bump(kFocusFsrPastGuard);
                static std::atomic<uint32_t> lines{0};
                if (lines.fetch_add(1) < 32)
                    logf("d3d12 multiview: focus aa: focus view %d: FSR context %ux%u -> %ux%u: %s %lld MB, %s", in.eye,
                         w, h, ow, oh, asked ? "AMD's memory query says" : "no answer from AMD's memory query, about",
                         aa_mb(static_cast<int64_t>(size)),
                         !guard ? "the memory guard off (nothing booked)"
                         : past ? "booked with the memory guard (made PAST it: the focus views need it)"
                                : "booked with the memory guard (within it)");
            }
            const uint64_t before = aa_usage(d.Get());
            Own own;
            me.view = fsr::create12(d.Get(), w, h, ow, oh, depthInverted, hdr, fsrResult);
            if (me.view) {
                me.fsrBooked = booked;
                aa_fsr_made(me, in.eye, before, d.Get());
            } else if (booked) {
                vram_unmade(kVramAa, booked);
            }
        }
        return me.view != nullptr;
    };
    if (!strict && !fsr_view()) {
        comp_refuse("focus AA: FSR refused a context at the focus textures' size", state_of(in.list).comp.get());
        char t[96];
        std::snprintf(t, sizeof(t), "FSR refused a %ux%u context (result 0x%08x)", w, h, fsrResult);
        return aa_refuse(t, in.eye);
    }
    // The history: kept, reprojected by the box's move, or reset (and why).
    const FocusPlace place = focus_place(g, in.eye);
    float shift[2];
    // (a frame it didn't run in: the history it holds isn't the frame before)
    const uint64_t frameNow = frames.load(std::memory_order_relaxed);
    const bool gap = me.lastFrame && frameNow > me.lastFrame + 1;
    // (the corner mask's drawn area grew: its history once anew, so no masked corner of before is taken in)
    const bool cornersGrew = focus_corners_history_reset(g, in.eye);
    const int reset = focus_aa_reset(me.history, place, (in.flags & kFocusAaReset) != 0 || gap || cornersGrew,
                                     std::clamp(opts.focusAaJumpPercent, 1u, 100u) / 100.0, shift);
    float moved[2] = {0, 0};  // (the box's move as the log tells it, before the history takes this frame's place)
    if (me.history.have)
        for (int c = 0; c < 2; ++c) moved[c] = (place.origin[c] - me.history.last.origin[c]) * place.density[c];
    if (reset == kAaSize || reset == kAaDensity || reset == kAaJump || reset == kAaFirst) shift[0] = shift[1] = 0;
    // The GPU profile: its pieces timed in our deferred list only (never inside a game's render pass).
    const bool timedHere = prof::on() && in.list == deferredRecording;
    const uint64_t timedIn = timedHere ? prof::begin(in.list) : 0;
    // The focus views out of slice 1 (the core moves slice 1 from its state and back).
    ID3D12Resource* ours[3] = {me.colour.Get(), me.depth.Get(), me.vectorsIn.Get()};
    for (int i = 0; i < 3 && !oursPath; ++i)
        if (!focus_copy(in.list, src[i], in.eye, ours[i], read))
            return aa_refuse("a focus view not copied out (the core's line above says why)", in.eye);
    if (oursPath) {  // the eye's rect out of each texture of ours (from its rest state and back)
        const uint32_t* rc = src[0].rect[in.eye];
        const D3D12_BOX box{rc[0], rc[1], 0, rc[0] + rc[2], rc[1] + rc[3], 1};
        D3D12_RESOURCE_BARRIER b[6] = {};
        UINT nb = 0;
        for (int i = 0; i < 3; ++i) {
            if (i && in.ours[i] == in.ours[0]) continue;
            b[nb++].Transition = {in.ours[i], 0, in.oursState, D3D12_RESOURCE_STATE_COPY_SOURCE};
        }
        for (int i = 0; i < 3; ++i) b[nb++].Transition = {ours[i], 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
        Own own;
        barrierOriginal(in.list, nb, b);
        for (int i = 0; i < 3; ++i) {
            D3D12_TEXTURE_COPY_LOCATION to{ours[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                from{in.ours[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            copyRegionOriginal(in.list, &to, 0, 0, 0, &from, &box);
        }
        for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        barrierOriginal(in.list, nb, b);
    }
    prof::end(in.list, timedIn, prof::kAaCopyIn);
    static std::atomic<int> notFilledSaid{0};
    if (const char* why = nullptr;
        fillable &&
        !focus_corners_fill(in.list, g, in.eye, me.colour.Get(), me.depth.Get(), me.vectorsIn.Get(), w, h, read, why) &&
        notFilledSaid.fetch_add(1, std::memory_order_relaxed) < 8)
        logf(
            "d3d12 multiview: focus corners: focus view %d not filled before the upscaler: %s (the mask off from the "
            "next frame)",
            in.eye, why);
    const float density[2] = {src[0].density[0], src[0].density[1]};
    const float scale[2] = {(in.motionScale[0] ? in.motionScale[0] : 1.0f) * density[0],
                            (in.motionScale[1] ? in.motionScale[1] : 1.0f) * density[1]};
    bool upscaled = false;  // by the mod's upscaler (else FSR)
    bool asked = false;     // the mod's upscaler was asked
    {
        Own own;
        ID3D12GraphicsCommandList* l = in.list;
        // The vectors: ours, focus pixels (x density + the box's move), into RG16F.
        const UINT base = static_cast<UINT>((aa.slot++ % kAaRing) * 4 + in.eye * 2);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = aa.heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = aa.heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(base) * aa.step;
        gpu.ptr += static_cast<UINT64>(base) * aa.step;
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = formats[2];
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        d->CreateShaderResourceView(me.vectorsIn.Get(), &sv, cpu);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R16G16_FLOAT;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu2 = cpu;
        cpu2.ptr += aa.step;
        d->CreateUnorderedAccessView(me.vectors.Get(), nullptr, &uv, cpu2);
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Transition = {me.vectors.Get(), 0, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        b[1].Transition = {me.output.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        const uint64_t timedVectors = timedHere ? prof::begin(l) : 0;
        barrierOriginal(l, 2, b);
        ID3D12DescriptorHeap* heaps[] = {aa.heap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetComputeRootSignature(aa.root.Get());
        l->SetPipelineState(aa.pso.Get());
        const float c[4] = {scale[0], scale[1], shift[0], shift[1]};
        const uint32_t size[2] = {w, h};
        l->SetComputeRoot32BitConstants(0, 4, c, 0);
        l->SetComputeRoot32BitConstants(0, 2, size, 4);
        D3D12_GPU_DESCRIPTOR_HANDLE gpu2 = gpu;
        gpu2.ptr += aa.step;
        l->SetComputeRootDescriptorTable(1, gpu);
        l->SetComputeRootDescriptorTable(2, gpu2);
        l->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        b[0].Transition = {me.vectors.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read};
        barrierOriginal(l, 1, b);
        prof::end(l, timedVectors, prof::kAaVectors);
        const uint64_t timedEvaluate = timedHere ? prof::begin(l) : 0;
        // FSR: the eye's jitter as the focus view drew it (x density), its vectors ours.
        fsr::Evaluation e;
        e.width = w;
        e.height = h;
        float told[2];
        focus_told_shifted(in.jitter, density, in.coreShift, told);  // (+ focus quality's shift; 0 without it)
        focus_jitter_check(in, density, told);
        e.jitterX = told[0];
        e.jitterY = told[1];
        e.reset = reset != kAaKeep;
        e.frameMs = in.frameMs > 0 ? in.frameMs : 11.1f;
        e.cameraNear = in.cameraNear > 0 ? in.cameraNear : 0.1f;
        e.cameraFar = in.cameraFar > 0 ? in.cameraFar : 10000.0f;
        e.fovY = in.fovY > 0 ? in.fovY : 1.5f;
        // The mod's upscaler first (its start flag and one set), on our copies, under this scope and aa.lock.
        if (strict && upscaler) {
            FocusUpscale u;
            u.list = l;
            u.eye = in.eye;
            u.colour = me.colour.Get();
            u.depth = me.depth.Get();
            u.motion = me.vectors.Get();
            u.output = me.output.Get();
            u.width = w, u.height = h;
            u.outWidth = ow, u.outHeight = oh;
            u.density[0] = density[0], u.density[1] = density[1];
            u.jitter[0] = e.jitterX, u.jitter[1] = e.jitterY;
            u.shift[0] = in.coreShift[0], u.shift[1] = in.coreShift[1];
            u.reset = e.reset;
            u.gameList = spliceGameList ? spliceGameList : static_cast<const void*>(l);
            u.exposure = in.exposure;
            u.exposureWanted = in.exposureWanted;
            asked = true;
            upscaled = upscaler(upscalerContext, u);
            if (upscaled) me.modWorked = true;
            // (FSR won't run here while the upscaler is asked: its context let go, made again if FSR is wanted)
            if (focus_fsr_let_go(strict, upscaled, me.view != nullptr))
                aa_fsr_let_go(me, in.eye, "the mod's upscaler works here");
        }
        bool evaluated = upscaled, fsrRan = false;
        unsigned result = 0;
        // (once the mod's upscaler worked, never FSR in its place: switching between them pops)
        if (focus_fsr_wanted(upscaled, asked, me.modWorked) && fsr_view()) {
            fsrRan = true;
            fsr::Resources12 r;
            r.colour = me.colour.Get();
            r.depth = me.depth.Get();
            r.vectors = me.vectors.Get();
            r.output = me.output.Get();
            evaluated = fsr::evaluate12(l, me.view, r, e, result);
        }
        b[1].Transition = {me.output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barrierOriginal(l, 1, &b[1]);
        prof::end(l, timedEvaluate, prof::kAaEvaluate);
        if (!evaluated) {
            char t[96];
            // (FSR not run: the mod's upscaler, which worked before, declined this view; FSR isn't swapped in for it)
            if (!fsrRan && asked && me.modWorked)
                return aa_refuse("the mod's upscaler declined this view (no FSR in its place once it worked)", in.eye);
            std::snprintf(t, sizeof(t), "%s (result 0x%08x)",
                          me.view ? "FSR's dispatch failed" : "the mod's upscaler declined and FSR has no context",
                          me.view ? result : fsrResult);
            return aa_refuse(t, in.eye);
        }
    }
    me.history.have = true;
    me.history.last = place;
    me.lastFrame = frameNow;
    if (opts.framegen) fg_focus_note(in.eye, me.vectors.Get(), me.depth.Get(), w, h, reset, density);
    if (opts.framegen && opts.framegenVectorCheck) fg_focus_place(in.eye, place.origin, shift);
    ++aa.resets[reset];
    if (reset != kAaKeep) bump(kFocusAaResets);
    int handed = 0;
    if (oursPath) {  // into our texture's eye rect (the one the final pass we draw again reads)
        const uint32_t* rc = src[0].rect[in.eye];
        const D3D12_BOX box{0, 0, 0, ow, oh, 1};
        // (focus quality: the eye's place in the output's layout, eye x outW; as slice 1's rect at DLAA)
        const uint32_t ox = up ? static_cast<uint32_t>(in.eye) * ow : rc[0], oy = up ? 0 : rc[1];
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {in.oursOut, 0, in.oursState, D3D12_RESOURCE_STATE_COPY_DEST};
        D3D12_TEXTURE_COPY_LOCATION to{in.oursOut, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{me.output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        Own own;
        const uint64_t timedBack = timedHere ? prof::begin(in.list) : 0;
        barrierOriginal(in.list, 1, &b);
        copyRegionOriginal(in.list, &to, ox, oy, 0, &from, &box);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        barrierOriginal(in.list, 1, &b);
        prof::end(in.list, timedBack, prof::kAaHandBack);
        handed = 1;
    } else {
        handed = hand_back_as(in.list, in.gameOutput, in.eye, me.output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                              in.gameOutputState);
    }
    if (!handed) return aa_refuse("not handed back (the core's line above says why)", in.eye);
    bump(kFocusAa);
    if (up) bump(kFocusUpscaled);
    const FocusAaBy by = focus_aa_by(strict, asked, upscaled, !upscaled);
    ++(by == kAaByMod ? aa.byMod : aa.byFsr)[in.eye];
    if (by == kAaByMod && !me.saidMod) {  // (also after an FSR line: the first frame the mod's upscaler did)
        me.saidMod = true;
        logf(
            "d3d12 multiview: focus aa: focus view %d done by the mod's upscaler for the first time (%ux%u, density "
            "%.2f x %.2f, exact states, handed back into slice 1 now)",
            in.eye, w, h, density[0], density[1]);
    }
    if (!me.said) {
        me.said = true;
        logf(
            "d3d12 multiview: focus aa: focus view %d anti-aliased by %s at %ux%u, native AA: colour fmt %d, "
            "depth "
            "fmt %d, vectors fmt %d -> RG16F x %.2f,%.2f (density %.2f x %.2f) plus the box's move; jitter told "
            "%.3f,%.3f (the eye's %.3f,%.3f x density); %s; output fmt %d %s%s",
            in.eye, upscaled ? "the mod's upscaler" : ("FSR (" + fsr::provider_in_use() + ")").c_str(), w, h,
            static_cast<int>(formats[0]), static_cast<int>(formats[1]), static_cast<int>(formats[2]), scale[0],
            scale[1], density[0], density[1], in.jitter[0] * density[0], in.jitter[1] * density[1], in.jitter[0],
            in.jitter[1], in.flags & kFocusAaHdr ? "HDR, FSR's own exposure" : "0..1 colour, exposure 1",
            static_cast<int>(formats[3]),
            oursPath      ? "put into our scene copy (what the final pass drawn again reads)"
            : handed == 1 ? "put into slice 1 of the game's output's room texture"
                          : "pending: read in place of the game's output by its next pass made again on slice 1",
            strict ? "; exact states only (the mod's upscaler asked for)" : "");
        if (in.flags & kFocusAaGameFsr)
            logf(
                "d3d12 multiview: focus aa: focus view %d's trigger is the game's own FSR dispatch: its vectors x "
                "%.3f,%.3f as it told FSR (then x density), its jitter as the mod told it (%.4f,%.4f eye px)",
                in.eye, in.motionScale[0], in.motionScale[1], in.jitter[0], in.jitter[1]);
    }
    if (asked && !upscaled && say(kSayFocusAaDecline, 12))
        logf(
            "d3d12 multiview: focus aa: focus view %d: the mod's upscaler declined (its line says why): FSR this frame",
            in.eye);
    if (reset != kAaKeep && reset != kAaFirst && say(kSayFocusAaReset, 16))
        logf(
            "d3d12 multiview: focus aa: focus view %d history reset: %s (box moved %.1f,%.1f focus px; jump limit "
            "%u%%)",
            in.eye, kAaResetNames[reset], moved[0], moved[1], opts.focusAaJumpPercent);
    aa_tally_log();
    return handed;
}

void focus_aa_textures_for_tests(std::vector<ID3D12Resource*>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(impl::aa.lock);
    for (const impl::FocusAa::Eye& e : impl::aa.eyes)
        for (ID3D12Resource* t : {e.colour.Get(), e.depth.Get(), e.vectorsIn.Get(), e.vectors.Get(), e.output.Get()})
            if (t) out.push_back(t);
}
void focus_aa_device_change_for_tests(ID3D12Device* d) {
    impl::aa_reset_for(d);
}
bool grave_holds_for_tests(const void* r) {
    std::lock_guard<std::mutex> lock(impl::debug.graveLock);
    for (const auto& e : impl::debug.grave)
        if (e.second.Get() == r) return true;
    return false;
}

}  // namespace simqvfr::mv12
