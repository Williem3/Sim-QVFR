// Root signatures with our parameters, and the twin pipelines made on the worker (texture detail per view included).
#include "engine/multiview/twins.h"
#include "engine/multiview/dxc_notice.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/leave_out.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/sky_eye.h"
#include "engine/multiview/fog_tail.h"

#include "engine/twin_boost.h"
#include "games/game_notice.h"
#include "lang.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- root signatures ----

HRESULT root_made(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out, HookClock& clock);
HRESULT STDMETHODCALLTYPE rootHook(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out) {
    HookClock clock(kHookRoots);
    if (ownCalls) own_passed(ownRoots);
    const HRESULT hr = root_made(d, node, blob, size, riid, out, clock);
    if (SUCCEEDED(hr) && out && *out && !ownCalls && riid == __uuidof(ID3D12RootSignature))
        census_root(static_cast<ID3D12RootSignature*>(*out), blob, size);  // (the game's tables: ours is a root CBV)
    return hr;
}
HRESULT root_made(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out,
                  HookClock& clock) {
    if (ownCalls || !hooked.load(std::memory_order_relaxed) || failed.load() || !opts.root) {
        const HRESULT hr = clock.d3d12([&] { return rootOriginal(d, node, blob, size, riid, out); });
        if (!ownCalls && SUCCEEDED(hr) && out &&
            *out) {  // (an address a root signature of ours had: not ours any more)
            AcquireSRWLockExclusive(&rootLock);
            roots.erase(static_cast<ID3D12RootSignature*>(*out));
            rootMasks.erase(static_cast<ID3D12RootSignature*>(*out));
            ReleaseSRWLockExclusive(&rootLock);
        }
        return hr;
    }
    std::vector<uint8_t> appended;
    uint32_t index = 0, maskIndex = UINT32_MAX;
    std::string why;
    HRESULT hr = E_FAIL;
    const bool ok = append_root_params(blob, size, opts.reg, opts.space, opts.screenMasks ? dxil::kMaskSpace : 0,
                                       appended, index, maskIndex, why) &&
                    ensure_constants(d);
    if (ok) hr = clock.d3d12([&] { return rootOriginal(d, node, appended.data(), appended.size(), riid, out); });
    if (ok && FAILED(hr) && maskIndex != UINT32_MAX) {  // (refused with our table: again with our CBV alone)
        uint32_t none = 0;
        if (append_root_params(blob, size, opts.reg, opts.space, 0, appended, index, none, why)) {
            hr = clock.d3d12([&] { return rootOriginal(d, node, appended.data(), appended.size(), riid, out); });
            logf(
                "d3d12 multiview: screen masks: a root signature refused with our mask table (0x%08lx): made with our "
                "constants alone, its twins read the eye masks",
                static_cast<unsigned long>(hr));
        }
        maskIndex = UINT32_MAX;
    }
    if (!ok || FAILED(hr)) {
        bump(kRootsRefused);
        if (say(kSayRootRefused, 16))
            logf("d3d12 multiview: a root signature left as made (%s): its pipelines get no twin",
                 !ok ? (why.empty() ? "no constants buffer" : why.c_str()) : "D3D12 refused it with our parameter");
        hr = clock.d3d12([&] { return rootOriginal(d, node, blob, size, riid, out); });
        if (SUCCEEDED(hr) && out && *out) {
            AcquireSRWLockExclusive(&rootLock);
            roots.erase(static_cast<ID3D12RootSignature*>(*out));
            rootMasks.erase(static_cast<ID3D12RootSignature*>(*out));
            ReleaseSRWLockExclusive(&rootLock);
        }
        return hr;
    }
    if (out && *out) {
        AcquireSRWLockExclusive(&rootLock);
        roots[static_cast<ID3D12RootSignature*>(*out)] = index;
        if (maskIndex != UINT32_MAX)
            rootMasks[static_cast<ID3D12RootSignature*>(*out)] = maskIndex;
        else
            rootMasks.erase(static_cast<ID3D12RootSignature*>(*out));
        ReleaseSRWLockExclusive(&rootLock);
    }
    if (volume_rule_asked() && out && *out && riid == __uuidof(ID3D12RootSignature))
        fog_tail::certify(static_cast<ID3D12RootSignature*>(*out), appended.data(), appended.size(), index);
    bump(kRootsAppended);
    if (opts.screenMasks && say(kSayMaskTable, 6))
        logf("d3d12 multiview: screen masks: root signature %p: %s", out ? *out : nullptr,
             maskIndex != UINT32_MAX
                 ? ("our mask table appended as parameter " + std::to_string(maskIndex) + " (t0-t7 space" +
                    std::to_string(dxil::kMaskSpace) + ", pixel stage)")
                       .c_str()
                 : "no mask table (its space taken or its 64-DWORD budget full): its twins read the eye masks");
    if (say(kSayRoot, 4))
        logf("d3d12 multiview: root signature %p: our constants appended as parameter %u (b%u space%u)",
             out ? *out : nullptr, index, opts.reg, opts.space);
    return hr;
}

// ---- twins: made on our worker ----
SRWLOCK perEyeLock = SRWLOCK_INIT;
std::atomic<size_t> perEyeBytes{0};
constexpr size_t kPerEyeMostBytes = 256u << 20;
void erase_per_eye(ID3D12PipelineState* pso, uint64_t generation /* 0: any */) {
    std::shared_ptr<Twin> gone;
    AcquireSRWLockExclusive(&perEyeLock);
    if (const auto it = perEyes.find(pso);
        it != perEyes.end() && (!generation || (it->second->twin && it->second->twin->generation == generation))) {
        gone = it->second->twin;
        perEyeBytes.fetch_sub(it->second->bytes);
        perEyes.erase(it);
    }
    ReleaseSRWLockExclusive(&perEyeLock);
    if (gone)
        if (ID3D12PipelineState* t = gone->pso.exchange(nullptr)) {
            t->Release();
            bump(kTwinsDropped);
        }
}
std::atomic<bool> workerOn{false};
uint32_t jobsInFlight = 0;                                   // under jobMutex
std::atomic<uint64_t> poolBusy{0}, poolBusyAtFirstFrame{0};  // our twin threads' working time (QPC ticks)
std::atomic<ULONGLONG> lastTwinTick{0};
std::atomic<uint64_t> queuedHits{0}, queuedMisses{0};  // twins queued with their shaders in the disk cache, or not
std::atomic<uint64_t> stepRatesDoubled{0};             // stereo twins whose layout's per-instance step rates doubled

// Whether a twin's two shaders are in the disk cache already (twin_shaders reads them there: no rewrite).
bool twin_cached(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, bool perEye = false,
                 bool masks = false) {
    if (vs.empty()) return false;
    const D3D12_SHADER_BYTECODE v{vs.data(), vs.size()}, p{ps.data(), ps.size()};
    const std::wstring stem =
        cache_dir() + L"\\" +
        std::filesystem::path(twin_cache_key(v, p, opts.space, opts.reg, kTwinRewriteVersion, perEye, masks)).wstring();
    return GetFileAttributesW((stem + L".vs.dxil").c_str()) != INVALID_FILE_ATTRIBUTES &&
           GetFileAttributesW((stem + L".ps.dxil").c_str()) != INVALID_FILE_ATTRIBUTES;
}
std::atomic<uint64_t> recordGenNext{0};
SRWLOCK velocityLock = SRWLOCK_INIT;
void note_velocity(const void* pso, const std::vector<uint8_t>& ps, const dxil::ProjectionPair* pair) {
    if (ps.empty()) return;
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : ps) h = (h ^ b) * 1099511628211ull;
    dxil::VelocityEncoding e;
    {
        std::lock_guard<std::mutex> lock(velocityCacheLock);
        if (const auto it = velocityCache.find(h); it != velocityCache.end()) e = it->second;
    }
    if (!e.found && e.why.empty()) {
        int inRows = 0, outRows = 0;
        // (only a pixel shader with one output row: a vectors target; any other isn't disassembled)
        if (!dxil::signature_free_rows(ps.data(), ps.size(), inRows, outRows) || outRows != 1) {
            e.why = "not a one-target pixel shader";
        } else {
            e = dxil::velocity_encoding(dxil::disassemble(ps.data(), ps.size()));
        }
        std::lock_guard<std::mutex> lock(velocityCacheLock);
        velocityCache[h] = e;
    }
    if (!e.found) return;
    Velocity v;
    // NDC x is 2 per eye width, y 2 per eye height up; pixels y down: a stored k * (cur - prev) is (cur - prev) px x
    // (k * 2 / size): towards the previous frame is its negation in x, and in y twice negated.
    const bool current = pair && pair->found && e.minuend == pair->otherName;
    const bool previous = pair && pair->found && e.subtrahend == pair->otherName;
    if (!current && !previous) {
        v.why = "which of its two positions is the current one isn't known (no projection pair names one)";
    } else {
        const float sign = current ? 1.0f : -1.0f;
        v.found = true;
        v.perNdc[0] = -sign / (2.0f * e.k);
        v.perNdc[1] = sign / (2.0f * e.k);
    }
    if (say(kSayFocusAaVelocity, 8))
        logf("d3d12 multiview: focus aa: pipeline %p writes motion vectors as %.3g x (%s - %s) of NDC: %s", pso, e.k,
             e.minuend.c_str(), e.subtrahend.c_str(),
             v.found ? (std::string("eye pixels towards the previous frame = value x (") + std::to_string(v.perNdc[0]) +
                        " x eye width, " + std::to_string(v.perNdc[1]) + " x eye height)")
                           .c_str()
                     : v.why.c_str());
    AcquireSRWLockExclusive(&velocityLock);
    velocityOf[pso] = v;
    ReleaseSRWLockExclusive(&velocityLock);
}
// ---- texture detail per view (Options::peripheryMip): the stereo twins' pixel shaders add row 6.y's mip levels to the
// eyes' implicit-LOD samples (6.z the focus views', 0) ----
std::atomic<bool> mipTwins{false};  // the twins made and the lists recorded from now on carry it
std::atomic<float> mipEyes{0.0f};   // the eyes' bias, written into each frame's constants
// Focus quality (ace_multiview_focus_mip): the focus-flag and per-eye twins made from now on carry the bias for the
// focus views' 6.z (their drawn size below the output's), whatever the periphery's opt-in.
std::atomic<bool> mipFocusTwins{false};
std::atomic<uint64_t> mipTwinsMade{0}, mipSamples{0}, mipWithout{0}, mipEyeDraws{0};
void note_bias(const TwinShaders& t, const void* game, const char* which) {
    if (t.biased) {
        mipTwinsMade.fetch_add(1, std::memory_order_relaxed);
        mipSamples.fetch_add(static_cast<uint64_t>(t.biasedSamples), std::memory_order_relaxed);
        static std::atomic<int> biasSaid{0};
        if (biasSaid.fetch_add(1) < 2)
            logf(
                "d3d12 multiview: periphery texture detail: pipeline %p's %s twin's pixel shader carries the per-view "
                "mip bias (%d sample(s) biased%s)",
                game, which, t.biasedSamples, t.fromCache ? ", from the disk cache" : "");
        return;
    }
    mipWithout.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> withoutSaid{0};
    if (withoutSaid.fetch_add(1) < 16)
        logf(
            "d3d12 multiview: periphery texture detail: pipeline %p's %s twin made WITHOUT the mip bias (%s): its eyes "
            "draw at the game's texture detail",
            game, which, t.biasWhy.c_str());
}

// A biased twin's pipeline D3D12 refused: made again from the unbiased rewrite (the same twin less the mip bias),
// counted and logged, and remembered beside the twin cache (the biased key + ".refused.txt") so later launches go
// straight to the unbiased one. (Before this the refusal lost the twin: its draws stayed eyes only.)
std::atomic<uint64_t> biasRetried{0}, biasRetryFailed{0}, biasSkipped{0};
std::atomic<bool> biasRefuseForTests{false}, biasRetryOn{true};
std::filesystem::path bias_refused_file(const Job& job, bool focusFlag) {
    const std::wstring dir = cache_dir();
    if (dir.empty()) return {};
    const D3D12_SHADER_BYTECODE vs{job.vs.data(), job.vs.size()}, ps{job.ps.data(), job.ps.size()};
    return std::filesystem::path(dir) /
           (twin_cache_key(vs, ps, opts.space, opts.reg, kTwinRewriteVersion, job.perEye, job.masks, focusFlag, true) +
            ".refused.txt");
}
// The bias still asked for this twin: false when D3D12 refused its biased pipeline before (the cache remembers).
bool bias_still_asked(const Job& job, bool focusFlag, const char* which) {
    const std::filesystem::path f = bias_refused_file(job, focusFlag);
    std::error_code ec;
    if (f.empty() || !std::filesystem::exists(f, ec)) return true;
    biasSkipped.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> skipSaid{0};
    if (skipSaid.fetch_add(1) < 8)
        logf(
            "d3d12 multiview: pipeline %p: its %s twin made without the mip bias: D3D12 refused its biased pipeline "
            "before (%ls)",
            static_cast<void*>(job.game), which, f.filename().c_str());
    return false;
}
// D3D12's pipeline for the job's stream with `t`'s shaders; the stream back on the job's own copies after.
HRESULT twin_pipeline(Job& job, const TwinShaders& t, ID3D12PipelineState** pso) {
    *pso = nullptr;
    if (t.biased && biasRefuseForTests.load(std::memory_order_relaxed)) return E_INVALIDARG;  // (the tests' refusal)
    set_stream_shader(job.stream, job.stream.vsAt, t.vs);
    set_stream_shader(job.stream, job.stream.psAt, t.ps.empty() ? job.ps : t.ps);
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{job.stream.bytes.size(), job.stream.bytes.data()};
    HRESULT hr;
    {
        Own own;
        hr = streamPsoOriginal(job.device.Get(), &desc, IID_PPV_ARGS(pso));
    }
    set_stream_shader(job.stream, job.stream.vsAt, job.vs);
    set_stream_shader(job.stream, job.stream.psAt, job.ps);
    return hr;
}
// `refused` (D3D12's answer to the biased twin) once more with the unbiased rewrite into `plain`; true with `pso`.
bool twin_pipeline_unbiased(Job& job, bool focusFlag, HRESULT refused, const char* which, TwinShaders& plain,
                            ID3D12PipelineState** pso) {
    *pso = nullptr;
    if (!biasRetryOn.load(std::memory_order_relaxed)) return false;
    const D3D12_SHADER_BYTECODE vs{job.vs.data(), job.vs.size()}, ps{job.ps.data(), job.ps.size()};
    plain = twin_shaders(vs, ps, opts.space, opts.reg, cache_dir(), job.perEye, job.masks, focusFlag, false);
    HRESULT hr = E_FAIL;
    if (plain.why.empty()) hr = twin_pipeline(job, plain, pso);
    const bool made = SUCCEEDED(hr) && *pso;
    (made ? biasRetried : biasRetryFailed).fetch_add(1, std::memory_order_relaxed);
    if (made) {  // (remembered only when the unbiased one worked: the refusal was the bias's)
        const std::filesystem::path f = bias_refused_file(job, focusFlag);
        char t[48];
        std::snprintf(t, sizeof(t), "D3D12 0x%08lx\n", static_cast<unsigned long>(refused));
        if (!f.empty()) write_file(f, std::vector<uint8_t>(t, t + std::strlen(t)));
        plain.biasWhy = "D3D12 refused the biased pipeline";
        note_bias(plain, job.game, which);
    }
    static std::atomic<int> retrySaid{0};
    if (retrySaid.fetch_add(1) < 16)
        logf("d3d12 multiview: pipeline %p: its %s twin's biased pipeline refused by D3D12 (0x%08lx): %s",
             static_cast<void*>(job.game), which, static_cast<unsigned long>(refused),
             made ? "made again without the mip bias (remembered in the twin cache)"
                  : (std::string("the unbiased one failed too (") +
                     (plain.why.empty() ? "D3D12 refused it" : plain.why) + ")")
                        .c_str());
    return made;
}

// Focus culling's split: a stereo pipeline's focus-flag twin (its focus views where row 6.x is 1, the game's instances
// and layout as they are), made from the job's stream before the doubled twin rewrites its shaders and step rates.
std::atomic<uint64_t> flagTwinsMade{0}, flagTwinsRefused{0};
// ([experiment] ace_multiview_flags_eyes_game) widened flags passes split as focus culling's: flag twins made for them
std::atomic<bool> flagsEyesGame{true};
void make_flag_twin(Job& job) {
    const D3D12_SHADER_BYTECODE vs{job.vs.data(), job.vs.size()}, ps{job.ps.data(), job.ps.size()};
    const bool bias = (mipTwins.load(std::memory_order_relaxed) || mipFocusTwins.load(std::memory_order_relaxed)) &&
                      bias_still_asked(job, true, "focus-flag");
    TwinShaders f = twin_shaders(vs, ps, opts.space, opts.reg, cache_dir(), false, job.masks, true, bias);
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = E_FAIL;
    if (f.why.empty()) hr = twin_pipeline(job, f, &pso);  // (the stream back on the job's own copies after)
    if (f.why.empty() && (FAILED(hr) || !pso) && f.biased) {
        TwinShaders plain;
        if (twin_pipeline_unbiased(job, true, hr, "focus-flag", plain, &pso)) f = std::move(plain);
    } else if (bias && f.why.empty()) {
        note_bias(f, job.game, "focus-flag");
    }
    if (!pso) {
        job.twin->flagRefused.store(true);
        flagTwinsRefused.fetch_add(1);
        static std::atomic<int> refusedSaid{0};
        if (refusedSaid.fetch_add(1) < 24)
            logf("d3d12 multiview: pipeline %p: no focus-flag twin (%s): split lists leave its draws to the eyes",
                 static_cast<void*>(job.game), f.why.empty() ? "D3D12 refused its pipeline" : f.why.c_str());
        return;
    }
    // (focus groups: a focus draw that writes a UAV is never moved past the eyes' draws; VS and PS are all a twinned
    // pipeline runs: one with a GS, HS or DS gets no twin, copy_stream refuses it)
    const int vsUav = psv_declares_uav(job.vs.data(), job.vs.size());
    const int psUav = job.ps.empty() ? 0 : psv_declares_uav(job.ps.data(), job.ps.size());
    bool published = false;
    AcquireSRWLockExclusive(&twinLock);
    if (const auto it = twins.find(job.game); it != twins.end() && it->second == job.twin) {
        job.twin->writesUav = vsUav == 1 || psUav == 1 ? 1 : vsUav == 0 && psUav == 0 ? 0 : -1;
        job.twin->flagVolume = f.volumeRead;
        job.twin->flagSky = f.skySamples;  // (split draws: their eyes by this twin too, sky eye fix)
        job.twin->flagPso.store(pso, std::memory_order_release);
        published = true;
    }
    ReleaseSRWLockExclusive(&twinLock);
    if (published && f.skySamples > 0) sky_rule_twin(job.game);  // (drawn unmeasured, it blocks the remap)
    if (!published) {
        pso->Release();
        return;
    }
    static std::atomic<int> madeSaid{0};
    if (flagTwinsMade.fetch_add(1) < 1 || madeSaid.fetch_add(1) < 8)
        logf("d3d12 multiview: pipeline %p: focus-flag twin %p ready (%s)", static_cast<void*>(job.game),
             static_cast<void*>(pso), f.fromCache ? "from the disk cache" : "rewritten");
}
void make_twin_now(Job& job) {
    if (!job.perEye && (focusCullMode.load(std::memory_order_relaxed) ||
                        flagsEyesGame.load(std::memory_order_relaxed) || opts.focusTextures))
        make_flag_twin(job);
    const D3D12_SHADER_BYTECODE vs{job.vs.data(), job.vs.size()}, ps{job.ps.data(), job.ps.size()};
    // (per-eye twins draw the focus views only: the eyes stay the game's pipeline, unbiased; biased for the focus views'
    // texture detail at their drawn size, 6.z, with focus quality's)
    const char* which = job.perEye ? "per-eye" : "doubled";
    const bool bias =
        (job.perEye ? mipFocusTwins.load(std::memory_order_relaxed) : mipTwins.load(std::memory_order_relaxed)) &&
        bias_still_asked(job, false, which);
    TwinShaders s = twin_shaders(vs, ps, opts.space, opts.reg, cache_dir(), job.perEye, job.masks, false, bias);
    if (!s.why.empty()) {
        dxc_twin_refused();  // (the shader compiler missing: the notice, once a session)
        if (!job.perEye) set_kind(job.game, kPipeTwinRefused);
        job.twin->why = s.why;
        job.twin->refused.store(true);
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no %s: %s", static_cast<void*>(job.game),
                 job.perEye ? "per-eye twin" : "twin", s.why.c_str());
        return;
    }
    // A stereo twin is drawn with doubled instances: its per-instance elements step at twice the rate.
    uint32_t stepsDoubled = 0;
    std::string stepWhy;
    if (!job.perEye && !double_instance_steps(job.stream, stepsDoubled, stepWhy)) {
        set_kind(job.game, kPipeTwinRefused);
        job.twin->why = stepWhy;
        job.twin->refused.store(true);
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: %s (its draws stay as the game made them, eyes only)",
                 static_cast<void*>(job.game), stepWhy.c_str());
        return;
    }
    if (stepsDoubled) stepRatesDoubled.fetch_add(1, std::memory_order_relaxed);
    if (aa_auto() && !job.perEye) {  // (the twin is in the map already: written under its lock, read under it)
        std::shared_ptr<const dxil::ProjectionPair> pair = projection_of(job.vs);
        note_velocity(job.game, job.ps, pair.get());
        AcquireSRWLockExclusive(&twinLock);
        job.twin->proj = std::move(pair);
        ReleaseSRWLockExclusive(&twinLock);
    }
    if (job.masks && !s.producerWhy.empty() && say(kSayMaskProducerTwin, 32))
        logf("d3d12 multiview: screen masks: pipeline %p's per-eye twin: a mask producer kept eye only (%s)",
             static_cast<void*>(job.game), s.producerWhy.c_str());
    if (job.masks && (!s.maskReads.empty() || s.producer)) {  // (set before the twin is published, as `proj`)
        auto m = std::make_shared<MaskInfo>();
        m->reads = s.maskReads;
        m->producer = s.producer;
        m->mapped = s.producerMapped;
        m->unmapped = s.producerUnmapped;
        if (s.producer) {  // (whether it can be drawn at another scale than the atlas's: see mask_plain_producer)
            const std::string ir = dxil::disassemble(job.ps.data(), job.ps.size());
            m->readsPos = ir.empty() ? -1 : dxil::producer_shape(ir).readsPosition ? 1 : 0;
        }
        masks_register(job, *m);
        job.twin->masks = std::move(m);
    }
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = twin_pipeline(job, s, &pso);  // (the game's desc memory is gone: the job's own copies after)
    if ((FAILED(hr) || !pso) && s.biased) {    // (the twin less its bias, rather than none)
        TwinShaders plain;
        if (twin_pipeline_unbiased(job, false, hr, which, plain, &pso)) {
            s = std::move(plain);
            hr = S_OK;
        }
    } else if (bias) {
        note_bias(s, job.game, which);
    }
    if (FAILED(hr) || !pso) {
        if (!job.perEye) set_kind(job.game, kPipeTwinRefused);
        char why[64];
        std::snprintf(why, sizeof(why), "D3D12 refused its pipeline (0x%08lx)", static_cast<unsigned long>(hr));
        job.twin->why = why;
        job.twin->refused.store(true);
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: its twin refused by D3D12 (0x%08lx)", static_cast<void*>(job.game),
                 static_cast<unsigned long>(hr));
        return;
    }
    // Published only if the game's pipeline is still the one this job was for (not released, not made again at its
    // address): else ours goes at once.
    bool published = false;
    if (job.perEye) {
        AcquireSRWLockExclusive(&perEyeLock);
        if (const auto it = perEyes.find(job.game); it != perEyes.end() && it->second->twin == job.twin) {
            job.twin->pso.store(pso, std::memory_order_release);
            published = true;
        }
        ReleaseSRWLockExclusive(&perEyeLock);
    } else {
        AcquireSRWLockExclusive(&twinLock);
        if (const auto it = twins.find(job.game); it != twins.end() && it->second == job.twin) {
            job.twin->pso.store(pso, std::memory_order_release);
            published = true;
        }
        ReleaseSRWLockExclusive(&twinLock);
    }
    if (!published) {
        pso->Release();
        bump(kTwinsDropped);
        return;
    }
    bump(job.perEye ? kPerEyeTwins : kTwinsMade);
    if (s.fromCache && !job.perEye) bump(kTwinsFromCache);
    // (the sky's measuring: its shaders read on the packing worker, never here: this may be the game's thread)
    if (!job.perEye && sky_eye_log_on()) sky_draw_queue(job.game, job.twin, job.vs, job.ps);
    if (!job.perEye && s.skySamples > 0) sky_rule_twin(job.game);  // (drawn unmeasured, it blocks the remap)
    if (say(job.perEye ? kSayPerEyeTwin : kSayTwin, 24))
        logf("d3d12 multiview: pipeline %p: %s %p ready (%s; pixel shader %s; %u per-instance step rate(s) doubled)",
             static_cast<void*>(job.game), job.perEye ? "per-eye twin" : "twin", static_cast<void*>(pso),
             s.fromCache ? "from the disk cache" : "rewritten", s.ps.empty() ? "the game's" : "rewritten",
             stepsDoubled);
}

// Twins are made from the game's pipeline creations on (opts.twinsEarly), beside its own load, on a few threads below
// normal priority: a twin made from the disk cache is one driver compile, and a game's stereo draws get no focus pass
// until their twin lands (F1a run 4: twins only from the first frame, one thread: the focus views filled in over 20 s).
// twinsEarly off: from the first frame on, one thread (run 1: the rewrites beside the game's load cost 29 s).
// Once the game draws and its stereo draws wait for twins (twin_boost_frame): at normal priority until the queue is
// empty, so a busy machine (a build beside the game) can't starve them for a minute while the focus views are missing.
std::atomic<bool> twinBoostOn{false};
void worker_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    bool boosted = false;
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(jobMutex);
            jobWake.wait(lock, [] { return !jobs.empty() && (opts.twinsEarly || frames.load() > 0); });
            job = std::move(jobs.front());
            jobs.pop_front();
            ++jobsInFlight;
        }
        if (const bool want = twinBoostOn.load(std::memory_order_relaxed); want != boosted) {
            boosted = want;
            SetThreadPriority(GetCurrentThread(), want ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL);
        }
        const int64_t t0 = ticks();
        make_twin(job);
        poolBusy.fetch_add(static_cast<uint64_t>(ticks() - t0));
        lastTwinTick.store(GetTickCount64());
        bool drained;
        {
            std::lock_guard<std::mutex> lock(jobMutex);
            --jobsInFlight;
            drained = jobs.empty() && jobsInFlight == 0;  // (the last of our threads to finish says it, once)
        }
        if (drained && say(kSayDrained, 8)) {
            const ULONGLONG now = GetTickCount64(), s0 = sessionTick.load(), f0 = firstFrameTick.load();
            logf(
                "d3d12 multiview: twins: the queue is empty, the last twin landed %.1f s after the session (%s%.1f s "
                "%s the first frame); %llu made (%llu from the disk cache, %llu rewritten), %llu refused in all; "
                "queued "
                "%llu with their shaders cached, %llu not; our %u thread(s) busy %.1f s in all (%.1f s before the "
                "first "
                "frame)",
                s0 ? (now - s0) / 1000.0 : -1.0, f0 ? "" : "no first frame yet: ", f0 ? (now - f0) / 1000.0 : 0.0,
                f0 ? "after" : "before", static_cast<unsigned long long>(count(kTwinsMade)),
                static_cast<unsigned long long>(count(kTwinsFromCache)),
                static_cast<unsigned long long>(count(kTwinsMade) - count(kTwinsFromCache)),
                static_cast<unsigned long long>(count(kTwinsRefused)),
                static_cast<unsigned long long>(queuedHits.load()),
                static_cast<unsigned long long>(queuedMisses.load()), opts.twinsEarly ? opts.twinThreads : 1u,
                ms(poolBusy.load()) / 1000.0, ms(f0 ? poolBusyAtFirstFrame.load() : poolBusy.load()) / 1000.0);
        }
    }
}

std::vector<uint8_t> copy_shader(const D3D12_SHADER_BYTECODE& b) {
    if (!b.pShaderBytecode || !b.BytecodeLength) return {};
    const auto* p = static_cast<const uint8_t*>(b.pShaderBytecode);
    return std::vector<uint8_t>(p, p + b.BytecodeLength);
}

void queue_job(Job&& job);

// F1b stage 2: a pipeline that isn't a stereo one kept as a per-eye twin job (the stream and shaders copied now), queued
// when the game first draws it into one eye of the room targets (per_eye_twin). Within kPerEyeMostBytes, else not kept.
void keep_per_eye(ID3D12Device* device, ID3D12PipelineState* pso, Job&& job) {
    if (job.stream.rootAt == SIZE_MAX) return;
    ID3D12RootSignature* root = nullptr;
    std::memcpy(&root, job.stream.bytes.data() + job.stream.rootAt, sizeof(root));
    uint32_t index;
    if (!root_index(root, index) || FAILED(device->QueryInterface(IID_PPV_ARGS(&job.device)))) return;
    const D3D12_SHADER_BYTECODE vs = stream_shader(job.stream, job.stream.vsAt);
    auto keep = std::make_unique<PerEye>();
    keep->bytes =
        job.stream.bytes.size() + vs.BytecodeLength + stream_shader(job.stream, job.stream.psAt).BytecodeLength;
    for (const auto& b : job.stream.store) keep->bytes += b.size();
    if (perEyeBytes.fetch_add(keep->bytes) + keep->bytes > kPerEyeMostBytes) {
        perEyeBytes.fetch_sub(keep->bytes);
        if (say(kSayPerEye, 1))
            logf("d3d12 multiview: per eye: the pipelines kept for per-eye twins reached %zu MB: later ones get none",
                 kPerEyeMostBytes >> 20);
        return;
    }
    const D3D12_SHADER_BYTECODE ps = stream_shader(job.stream, job.stream.psAt);
    const int vsUav = psv_declares_uav(vs.pShaderBytecode, vs.BytecodeLength);
    const int psUav = ps.pShaderBytecode ? psv_declares_uav(ps.pShaderBytecode, ps.BytecodeLength) : 0;
    keep->writesUav = vsUav == 1 || psUav == 1 ? 1 : vsUav == 0 && psUav == 0 ? 0 : -1;
    keep->twin = std::make_shared<Twin>();
    keep->twin->generation = twinGeneration.fetch_add(1) + 1;
    if (!attach_sentinel(pso, kKindPerEye, keep->twin->generation)) {
        perEyeBytes.fetch_sub(keep->bytes);
        return;
    }
    job.root = root;
    job.vs = copy_shader(vs);
    job.ps = copy_shader(stream_shader(job.stream, job.stream.psAt));
    job.game = pso;
    job.twin = keep->twin;
    job.perEye = true;
    uint32_t maskAt = 0;
    job.masks = opts.screenMasks && root_mask_index(root, maskAt);
    keep->job = std::move(job);
    AcquireSRWLockExclusive(&perEyeLock);
    perEyes[pso] = std::move(keep);
    ReleaseSRWLockExclusive(&perEyeLock);
}

// A per-eye pipeline's twin at a draw: 2 ready (in `twin`), 1 queued or refused (`refused`), 0 none kept. The first
// sight queues its job.
int per_eye_twin(ID3D12PipelineState* pso, ID3D12PipelineState*& twin, bool& refused, int& writesUav) {
    twin = nullptr;
    refused = false;
    writesUav = -1;
    AcquireSRWLockShared(&perEyeLock);
    const auto it = perEyes.find(pso);
    PerEye* p = it != perEyes.end() ? it->second.get() : nullptr;
    if (p) {
        twin = p->twin->pso.load(std::memory_order_acquire);
        refused = p->twin->refused.load(std::memory_order_relaxed);
        writesUav = p->writesUav;
    }
    const bool queue = p && !p->queued && p->writesUav != 1;  // (a UAV writer's twin is never made)
    ReleaseSRWLockShared(&perEyeLock);
    if (!p) return 0;
    if (twin) return 2;
    if (queue) {
        Job job;
        bool take = false;
        AcquireSRWLockExclusive(&perEyeLock);
        if (const auto at = perEyes.find(pso); at != perEyes.end() && !at->second->queued) {
            at->second->queued = true;
            job = std::move(at->second->job);
            perEyeBytes.fetch_sub(at->second->bytes);
            at->second->bytes = 0;
            take = true;
        }
        ReleaseSRWLockExclusive(&perEyeLock);
        if (take) queue_job(std::move(job));
    }
    return 1;
}

// One line per (pipeline, eye, decision), the first 128: what a per-eye draw got.
SRWLOCK perEyeSayLock = SRWLOCK_INIT;
void per_eye_said(ID3D12PipelineState* pso, int eye, const char* what) {
    const uint64_t key = (reinterpret_cast<uint64_t>(pso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(what)) + eye;
    AcquireSRWLockExclusive(&perEyeSayLock);
    const bool first = perEyeSaid.size() < 128 && perEyeSaid.insert(key).second;
    ReleaseSRWLockExclusive(&perEyeSayLock);
    if (!first) return;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(pso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    logf("d3d12 multiview: per eye: pipeline %p %016llx %016llx into the %s eye: %s", static_cast<void*>(pso),
         static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second), eye ? "right" : "left",
         what);
}
void note_pipeline(ID3D12Device* device, void* object, const void* stream, size_t size) {
    if (!object || ownCalls) return;
    auto* pso = static_cast<ID3D12PipelineState*>(object);
    erase_twin(pso, 0);
    erase_per_eye(pso, 0);
    sky_pipeline_made(pso);
    leave_out_note(pso, stream, size);  // ([experiment] ace_multiview_leave_out: its shaders and outputs)
    if (opts.focusTextures) comp_ps_forget(pso);  // (a pipeline made again at this address: its guard read again)
    Job job;
    // ([experiment] shader_dump: the game's shaders as this path sees them, every pipeline whatever becomes of it)
    const bool dump = shader_dump_on();
    const bool copied = dump && copy_stream(stream, size, job.stream);
    if (copied) {
        const D3D12_SHADER_BYTECODE vs = stream_shader(job.stream, job.stream.vsAt),
                                    ps = stream_shader(job.stream, job.stream.psAt);
        shader_dump_pso(object, shader_dump_note("vs", vs.pShaderBytecode, vs.BytecodeLength),
                        shader_dump_note("ps", ps.pShaderBytecode, ps.BytecodeLength), nullptr);
    }
    if (!hooked.load(std::memory_order_relaxed) || failed.load()) return;
    if (!opts.root) {  // (the bisect: no root signature appended, so no twin)
        set_kind(pso, kPipeRootRefused);
        return;
    }
    if (!copied && (dump || !copy_stream(stream, size, job.stream))) {  // (an unknown subobject, or not VS/PS: no twin)
        set_kind(pso, kPipeNotCopied);
        return;
    }
    const D3D12_SHADER_BYTECODE vs = stream_shader(job.stream, job.stream.vsAt);
    if (opts.liveEyes) live_pipe_note(pso, vs, stream_shader(job.stream, job.stream.psAt), {});  // (live constants)
    // (the censuses and F1b's lines name pipelines by their shaders: ACE's are unnamed)
    if (opts.census || opts.stages) {
        auto fnv = [](const D3D12_SHADER_BYTECODE& b) {
            uint64_t h = 14695981039346656037ull;
            const auto* p = static_cast<const uint8_t*>(b.pShaderBytecode);
            for (size_t i = 0; p && i < b.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
            return h;
        };
        const std::pair<uint64_t, uint64_t> h{fnv(vs), fnv(stream_shader(job.stream, job.stream.psAt))};
        AcquireSRWLockExclusive(&vsHashLock);
        vsHashes[pso] = h;
        ReleaseSRWLockExclusive(&vsHashLock);
    }
    if (!is_stereo_vs(vs)) {
        set_kind(pso, kPipeNotStereo);
        if (opts.focusTextures) comp_ps_keep(pso, job.stream);  // (a full-screen pass's: read if a set makes it again)
        if (opts.stages & kStagePerEye) keep_per_eye(device, pso, std::move(job));
        return;
    }
    set_kind(pso, kPipeRootRefused);  // (until the twin is queued below)
    if (job.stream.rootAt == SIZE_MAX) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: no root signature in its desc", object);
        return;
    }
    ID3D12RootSignature* root = nullptr;
    std::memcpy(&root, job.stream.bytes.data() + job.stream.rootAt, sizeof(root));
    uint32_t index;
    if (!root_index(root, index)) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: its root signature %p has no parameter of ours", object,
                 static_cast<void*>(root));
        return;
    }
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&job.device)))) return;
    auto twin = std::make_shared<Twin>();
    twin->generation = twinGeneration.fetch_add(1) + 1;
    if (!attach_sentinel(pso, kKindPipeline, twin->generation)) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: its lifetime can't be followed", object);
        return;
    }
    job.root = root;
    job.vs = copy_shader(vs);
    job.ps = copy_shader(stream_shader(job.stream, job.stream.psAt));
    job.game = pso;
    job.twin = twin;
    uint32_t maskAt = 0;
    job.masks = opts.screenMasks && root_mask_index(root, maskAt);
    AcquireSRWLockExclusive(&twinLock);
    twins[pso] = twin;
    ReleaseSRWLockExclusive(&twinLock);
    set_kind(pso, kPipeTwin);
    stereoPending.fetch_add(1);
    queue_job(std::move(job));
}

// Each frame, from the frame thread: the workers' priority (twin_boost.h) and the headset notice while the game's stereo
// draws wait for twins: "preparing the focus view, N left" every 5 s, "ready" once the queue is empty.
std::string utf8_of_wide(const std::wstring& w) {
    std::string s;
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n > 0) {
        s.resize(static_cast<size_t>(n));
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    }
    return s;
}
void twin_boost_frame() {
    static TwinBoostState state;
    size_t left;
    {
        std::lock_guard<std::mutex> lock(jobMutex);
        left = jobs.size() + jobsInFlight;
    }
    const uint64_t made = count(kTwinsMade), nowMs = GetTickCount64();
    const TwinBoostStep step =
        twin_boost_step(state, frames.load(std::memory_order_relaxed) > 0, left, count(kNoTwinPending), made, nowMs);
    if (step == TwinBoostStep::kNone) return;
    if (step == TwinBoostStep::kEnd) {
        twinBoostOn.store(false, std::memory_order_relaxed);
        logf(
            "d3d12 multiview: twins: the queue is empty: our thread(s) back below normal priority (at normal for %.1f "
            "s, "
            "%llu twin(s) made meanwhile, %llu in all)",
            (nowMs - state.onAtMs) / 1000.0, static_cast<unsigned long long>(made - state.madeAtOn),
            static_cast<unsigned long long>(made));
        games::game_notice(utf8_of_wide(lang::tr(L"The focus view is ready")).c_str(), nullptr, 3000);
        return;
    }
    if (step == TwinBoostStep::kStart) {
        twinBoostOn.store(true, std::memory_order_relaxed);
        jobWake.notify_all();
        const ULONGLONG f0 = firstFrameTick.load();
        logf(
            "d3d12 multiview: twins: stereo draws wait for their twins after the first frame (%zu left, %llu made, "
            "%.1f "
            "s after it): our thread(s) at normal priority until the queue is empty",
            left, static_cast<unsigned long long>(made), f0 ? (nowMs - f0) / 1000.0 : 0.0);
    }
    const std::wstring line = lang::trn(
        static_cast<long long>(left), L"{n} shader left to prepare: the focus view appears when it's done",
        L"{n} shaders left to prepare: the focus view appears when they're done", {{L"n", std::to_wstring(left)}});
    games::game_notice(utf8_of_wide(lang::tr(L"Preparing the focus view")).c_str(), utf8_of_wide(line).c_str(), 6000);
}

// A twin job on our threads (started with the first): shaders already in the disk cache first (no rewrite, one driver
// compile each).
void queue_job(Job&& job) {
    const bool cached = twin_cached(job.vs, job.ps, job.perEye, job.masks);
    (cached ? queuedHits : queuedMisses).fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(jobMutex);
        if (cached)
            jobs.push_front(std::move(job));
        else
            jobs.push_back(std::move(job));
        if (!workerOn.exchange(true)) {
            const uint32_t n = opts.twinsEarly ? std::clamp<uint32_t>(opts.twinThreads, 1, 8) : 1;
            for (uint32_t i = 0; i < n; ++i) std::thread(worker_loop).detach();
            logf("d3d12 multiview: twins: %u thread(s) of ours below normal priority, %s", n,
                 opts.twinsEarly ? "from the game's pipeline creations on (disk-cache hits first)"
                                 : "from the game's first frame on (twinsAfterFirstFrame)");
        }
    }
    jobWake.notify_one();
}

// A load from the game's pipeline library: found, or not (the game then compiles the pipeline and, as most do, stores
// it). Our root signature parameter changes every desc, so the first launch with it misses (the first misses logged).
void library_load(HRESULT hr, LPCWSTR name) {
    if (ownCalls) return;
    if (SUCCEEDED(hr)) {
        bump(kLibraryHits);
        return;
    }
    bump(kLibraryMisses);
    if (say(kSayLibrary, 4))
        logf(
            "d3d12 multiview: the game's pipeline library didn't have '%ls' (0x%08lx): the game compiles it (with our "
            "root "
            "signature parameter its stored pipelines no longer match, until it stores them again)",
            name ? name : L"?", static_cast<unsigned long>(hr));
}

}  // namespace impl
}  // namespace simqvfr::mv12
