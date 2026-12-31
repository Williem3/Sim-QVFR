// The paced frame generator: the session on a device of ours, the game's frame calls answered in the runtime's place, the
// conditions and the log. See engine.h; state.h names the other parts.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "layer/framegen_paced/engine.h"

#include <cmath>
#include <functional>
#include <utility>

#include "engine/context_hooks.h"
#include "layer/framegen_paced/state.h"

namespace simqvfr::layer::framegen_paced {

State& g = *new State;
std::atomic<bool> wantsInputs{false};
std::atomic<bool> broken{false};
std::atomic<bool> abandoned{false};
std::atomic<uint64_t> shownTotal{0};
std::atomic<double> generatedMs{-1};

namespace {

constexpr size_t kPendingMax = 8;
constexpr double kLogMs = 30'000,
                 kShortWindowMs = 5'000;  // the shorter: a menu between two others, a change of Automatic

std::mutex settingsMutex;
Settings now;
std::atomic<Block> blockNow{Block::Off};
std::atomic<int> framesPerGameFrame{1};
std::atomic<uint64_t> gameTotal{0};
std::atomic<double> gameGpuMs{0};
std::atomic<int64_t> refreshNs{0};
std::atomic<uint64_t> pictureBytes{0};

double now_ms() {
    return ms_of(clock_ns());
}

// ---------------------------------------------------------------- the log

void log_stats(const char* why, bool always = false) {
    const double at = now_ms();
    const double sec = (at - g.windowMs) / 1000.0;
    if (sec * 1000 < kShortWindowMs && !always) return;  // goes on in the next one
    g.windowMs = at;
    const bool on = std::exchange(g.windowOn, false);
    const Stats s = std::exchange(g.stats, Stats{});
    const warp::Stats w = g.warp, b = std::exchange(g.warpBase, g.warp);
    const Automatic::Time t = g.automatic.take_time();
    if (!s.refreshes) return;
    using U = unsigned long long;
    logf(
        "framegen paced: %s, %.1f s%s: real %llu (%.1f/s), generated %llu (%.1f/s), %llu refreshes nothing new, %llu "
        "lost by the runtime (%.2f%%), %llu empty, %llu with the headset off, %llu gaps over %lld refreshes; of %llu "
        "refreshes",
        on ? "2x" : "the game's own rate", sec, why, (U)s.asIs, (double)s.asIs / sec, (U)s.moved, (double)s.moved / sec,
        (U)s.again, (U)s.lost, 100.0 * (double)s.lost / (double)s.refreshes, (U)s.empty, (U)s.unseenRefreshes,
        (U)s.gaps, (long long)Pace::kStallSlots, (U)s.refreshes);
    logf(
        "framegen paced: the game: %llu frames (%.1f/s), %llu after their place, %llu never seen; shown %d refreshes "
        "after their start; interval %.2f / %.2f ms, GPU %.2f / %.2f, held to its pace %.2f / %.2f, for an image "
        "%.2f / %.2f (average / longest)",
        (U)s.game, (double)s.game / sec, (U)s.late, (U)s.unseen, g.s ? g.s->pace.lead() : 0, s.interval.average(),
        ms_of(s.interval.max), s.gameGpu.average(), ms_of(s.gameGpu.max), s.held.average(), ms_of(s.held.max),
        s.imageWait.average(), ms_of(s.imageWait.max));
    logf(
        "framegen paced: the presenter: a generated frame's GPU %.2f / %.2f ms, CPU %.2f / %.2f, xrEndFrame "
        "%.2f / %.2f ms; refused by the runtime %llu, discarded %llu",
        s.drawGpu.average(), ms_of(s.drawGpu.max), s.drawCpu.average(), ms_of(s.drawCpu.max), s.end.average(),
        ms_of(s.end.max), (U)s.endErrors, (U)s.discarded);
    if (s.back)
        logf("framegen paced: picture perfect: %llu of the generated frames between two of the game's (moved back)",
             (U)s.back);
    if (s.moved)
        logf(
            "framegen paced: the picture: pushed %.3f of the vectors' span on average, the eyes %.2f / %.2f mm "
            "(average / longest); eyes with the focus view's own vectors %llu (%llu read at the eye's density), with optical flow "
            "%llu, checked against the frame before %llu, failed %llu of %llu; textures %.1f MB",
            s.fractions / (double)s.moved, 1000 * s.drifts / (double)s.moved, 1000 * s.driftMax,
            (U)(w.withFocus - b.withFocus), (U)(w.focusReduced - b.focusReduced), (U)(w.withFlow - b.withFlow),
            (U)(w.checked - b.checked), (U)(w.failed - b.failed), (U)(w.drawn + w.failed - b.drawn - b.failed),
            (double)w.bytes / 1048576.0);
    if (settings().automatic && t.twoXSeconds + t.fullSeconds > 0)
        logf("framegen paced: automatic: %.1f s at 2x, %.1f s at the full rate, %d changes", t.twoXSeconds,
             t.fullSeconds, t.switches);
}

void show(Block b) {
    if (b == g.shown) return;
    log_stats(" (until the change)");
    g.shown = b;
    logf("framegen paced: %s", block_text(b));
}

// ---------------------------------------------------------------- the conditions

// The settings of Automatic, live.
void configure_automatic(const Settings& c) {
    if (g.belowPercent == c.belowPercent && g.headroomPercent == c.headroomPercent) return;
    g.belowPercent = c.belowPercent;
    g.headroomPercent = c.headroomPercent;
    g.automatic.belowShare = c.belowPercent / 100.0;
    g.automatic.headroomShare = c.headroomPercent / 100.0;
    g.automatic.settings_changed();
}

Guards conditions(const Settings& c) {
    Guards to;
    to.wanted = c.on;
    to.sharing = g.sharing;
    to.started = g.realTime != 0;
    to.failed = abandoned;
    to.warps = c.warps;
    to.broken = broken;
    to.image = g.ready || g.missing != Input::NoImage;
    to.vectors = g.ready;
    to.fullRate = c.automatic && g.automatic.now() == Automatic::Mode::Full;
    return to;
}

void forget_picture(Session* s) {
    g.ready = false;
    g.readyRow = g.missingRow = 0;
    g.missing = Input::NoImage;
    for (EyeRecord& r : g.record) r = EyeRecord{};
    if (s)
        for (Session::Views& v : s->views) v = Session::Views{};  // the frames hold what they still need
}

// Before a frame of the game. Under g.picture and g.m.
void settle(Session& s) {
    if (g.windowMs == 0) g.windowMs = now_ms();
    const Settings c = settings();
    configure_automatic(c);
    if (c.interpolate != g.between) {
        g.between = c.interpolate;
        logf("framegen paced: %s", c.interpolate
                                       ? "picture perfect (framegen_mode=interpolate): the generated frame between the "
                                         "game's last two, each frame a refresh later"
                                       : "lowest latency: the generated frame past the game's last one");
    }
    const Block b = decide(conditions(c));
    blockNow = b;
    show(b);
    g.armed = b == Block::None;
    g.windowOn |= g.armed;
    framesPerGameFrame = g.armed ? 2 : 1;
    const bool inputs = c.warps && (g.armed || b == Block::Starting || b == Block::NoImage || b == Block::NoVectors ||
                                    b == Block::FullRate);
    if (wantsInputs.exchange(inputs) && !inputs) forget_picture(&s);
    pictureBytes = g.warp.bytes;
    if (now_ms() - g.windowMs >= kLogMs) log_stats("");
}

// A frame of the game for Automatic: what it needs, without the time it was held.
void feed_automatic(int64_t at, int64_t period) {
    const int64_t last = std::exchange(g.lastEndNs, at), held = std::exchange(g.heldNs, 0);
    if (last && at - last <= Pace::kStallSlots * period) g.stats.interval.add(at - last);
    if (!settings().automatic || !g.ready || !last) return;
    const int64_t interval = at - last;
    const Automatic::Switch s =
        g.automatic.frame(at, period, interval, std::max<int64_t>(0, interval - held), (int64_t)(gameGpuMs * 1e6));
    if (!s.happened) return;
    if (s.to == Automatic::Mode::Full)
        logf(
            "framegen paced: automatic: to the full rate: the game needs %.2f ms on the CPU and %.2f ms on the GPU "
            "(90%% of its frames), under %.2f ms",
            s.cpuMs, s.gpuMs, ms_of(g.automatic.return_need_ns()));
    else
        logf("framegen paced: automatic: to 2x: the game held %.0f%% of the refresh, under %d%%", 100 * s.delivered,
             g.belowPercent);
}

// The frame's swapchains and the vectors' copies it may use. Under g.m. False: a layer shows a swapchain without an
// image.
bool take_uses(Session& s, Frame& f) {
    bool whole = true;
    f.kept.each_chain([&](XrSwapchain h) {
        const ChainPtr c = s.of(h);
        if (!c || !c->shared || c->released < 0) {
            whole = false;
            f.kept.info.layerCount = 0;
            return;
        }
        c->published = c->released;
        const auto use = std::find_if(f.uses.begin(), f.uses.end(), [&](const Frame::Use& u) { return u.chain == c; });
        if (use == f.uses.end())
            f.uses.push_back({c, c->released, 1});
        else
            ++use->views;
    });
    for (int k = 0; k < kImages && f.views < 0; ++k)
        if (!s.any_frame([&](const Frame& o) { return o.views == k; })) f.views = k;
    return whole;
}

}  // namespace

Settings settings() {
    std::lock_guard lock(settingsMutex);
    return now;
}

void set_settings(const Settings& to) {
    std::lock_guard lock(settingsMutex);
    now = to;
}

Block decide(const Guards& c) {
    if (!c.wanted) return Block::Off;
    if (c.failed) return Block::Failed;
    if (c.warps && c.broken) return Block::Broken;
    if (!c.sharing) return Block::NoSharing;
    if (!c.started) return Block::Starting;
    if (!c.warps) return Block::None;
    if (!c.image) return Block::NoImage;
    if (!c.vectors) return Block::NoVectors;
    return c.fullRate ? Block::FullRate : Block::None;
}

const char* block_text(Block b) {
    switch (b) {
        case Block::None:
            return "on (2x: the game at half the refresh, a frame of ours in every slot between)";
        case Block::Off:
            return "off ([experiment] framegen=0): the game's frames are shown as they are";
        case Block::NoSharing:
            return "off: the graphics driver cannot share textures between two devices";
        case Block::Starting:
            return "waiting for the session's first frame";
        case Block::Failed:
            return "off until the game restarts: the runtime did not give a frame call back";
        case Block::Broken:
            return "off until the game restarts: the generated frames could not be drawn";
        case Block::NoImage:
            return "waiting for composed eyes (a menu, loading); the game at its own rate";
        case Block::NoVectors:
            return "waiting for the game's motion vectors; the game at its own rate";
        case Block::FullRate:
            return "automatic: the game holds the refresh, nothing is generated";
    }
    return "off";
}

Block block_now() {
    return blockNow;
}

void set_api(const Api& api) {
    std::lock_guard lock(g.m);
    const PFN_xrGetDisplayRefreshRateFB rate = g.api.displayRate;
    g.api = api;
    if (!g.api.displayRate) g.api.displayRate = rate;
}

void set_display_rate(PFN_xrGetDisplayRefreshRateFB get) {
    {
        std::lock_guard lock(g.m);
        g.api.displayRate = get;
    }
    logf("framegen paced: the display's rate %s",
         get ? "from the runtime (XR_FB_display_refresh_rate, enabled by the game): a conflicting display rate "
               "keeps the current pace"
             : "not known (the game didn't enable XR_FB_display_refresh_rate): a refresh change to a whole multiple "
               "of the period (2x, 3x) is not taken");
}

namespace {
std::atomic<uint64_t> refreshRestarts{0};
std::atomic<bool> refreshWatchOff{false};
std::function<void()> endFrameHoldForTests;  // (between the frame's record taken and its hand-over)
std::atomic<bool> endFrameShiftOff{false};   // (the tests' control: that frame left with the old pace's slots)
}  // namespace

void set_end_frame_shift_off_for_tests(bool off) {
    endFrameShiftOff = off;
}

void set_end_frame_hold_for_tests(std::function<void()> hold) {
    endFrameHoldForTests = std::move(hold);
}

uint64_t refresh_restarts_for_tests() {
    return refreshRestarts;
}

void refresh_watch_off_for_tests(bool off) {
    refreshWatchOff = off;
}

bool refresh_watch_off() {
    return refreshWatchOff;
}

bool refresh_changed(Session& s, int64_t time, int64_t to, double rateHz, int64_t& shift) {
    shift = 0;
    const int64_t was = s.watch.steady() ? s.watch.steady() : s.pace.period();
    if (judge_refresh(to, was, rateHz) == RefreshChange::Unconfirmed) {
        if (!std::exchange(g.unconfirmedLogged, true)) {
            if (std::isfinite(rateHz) && rateHz > 0)
                logf(
                    "framegen paced: the runtime's period %.2f ms for %.1f s conflicts with its display rate %.1f Hz, "
                    "the pace kept, will check again after a sustained change (once a session)",
                    ms_of(to), (double)RefreshWatch::kLastingNs / 1e9, rateHz);
            else
                logf(
                    "framegen paced: the runtime's period %.2f ms for %.1f s, %.0f times the pace's %.2f ms, and "
                    "the runtime doesn't say its display's rate: taken for frames shown every other refresh "
                    "(a late presenter, motion smoothing), the pace kept (once a session)",
                    ms_of(to), (double)RefreshWatch::kLastingNs / 1e9, std::round((double)to / (double)was),
                    ms_of(was));
        }
        return false;
    }
    shift = restart_pace(s.pace, time, to, s.lastDue, g.armed ? 2 : 1);
    s.shifted += shift;
    const auto carry = [&](Pace::Frame& f) { shift_frame(f, shift); };
    for (Session::Started& w : s.waited) carry(w.at);
    carry(s.in.at);
    if (s.ready) s.ready = std::max<int64_t>(1, s.ready + shift);
    const auto carry_frame = [&](Frame& f) {
        carry(f.at);
        if (f.ready) f.ready = std::max<int64_t>(1, f.ready + shift);
    };
    for (const FramePtr& p : s.pending) carry_frame(*p);
    if (s.current) carry_frame(*s.current);
    if (s.lastDue) s.lastDue += shift;
    for (Session::Eyes& e : s.eyes) e = Session::Eyes{};  // (by slot: known again from the next refresh)
    g.automatic = Automatic{};  // (the same rule as the pace's: it starts over at 2x with its settings)
    g.belowPercent = g.headroomPercent = 0;
    g.lastEndNs = g.heldNs = 0;
    refreshNs = to;
    ++refreshRestarts;
    logf(
        "framegen paced: the headset's refresh changed: %.2f ms (%.1f Hz) for %.1f s, the pace had %.2f ms: a fresh "
        "pace from this refresh on, the frames in flight kept in their order (slots %+lld); Automatic starts over at "
        "2x",
        ms_of(to), 1000.0 / ms_of(to), (double)RefreshWatch::kLastingNs / 1e9, ms_of(was), (long long)shift);
    return true;
}

SessionPtr own(XrSession session) {
    std::lock_guard lock(g.m);
    return g.s && g.s->h == session ? g.s : nullptr;
}
SessionPtr own() {
    std::lock_guard lock(g.m);
    return g.s;
}

// ---------------------------------------------------------------- the session

bool create_session(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session, const char*& why) {
    session_gone();
    const XrGraphicsBindingD3D11KHR* binding = nullptr;
    if (info && info->next &&
        static_cast<const XrBaseInStructure*>(info->next)->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR)
        binding = static_cast<const XrGraphicsBindingD3D11KHR*>(info->next);
    why = !binding || !binding->device ? "the game is not Direct3D 11"
          : !g.api.complete()          ? "the runtime lacks a function it needs"
          : abandoned                  ? block_text(Block::Failed)
          : broken                     ? block_text(Block::Broken)
                                       : nullptr;
    if (why) return false;
    const auto s = std::make_shared<Session>();
    {
        const context_hooks::Bypass ours;
        const bool sharing = s->dev.open(binding->device, why);
        {
            std::lock_guard lock(g.m);
            g.sharing = sharing;
        }
        if (!sharing) return false;
        // The shaders are compiled here, not in the first generated frame.
        if (settings().warps && !warp::ready(s->dev.ours_context())) {
            warp::release();
            why = "its shaders could not be made";
            return false;
        }
    }
    XrGraphicsBindingD3D11KHR ours = *binding;
    ours.device = s->dev.ours();
    XrSessionCreateInfo ci = *info;
    ci.next = &ours;
    const XrResult r = g.api.createSession(instance, &ci, session);
    if (XR_FAILED(r)) {
        warp::release();
        logf("framegen paced: the runtime refused a session on a device of its own (%d)", (int)r);
        why = "the runtime refused a session on a device of its own";
        return false;
    }
    s->h = *session;
    std::lock_guard lock(g.m);
    g.s = s;
    return true;
}

bool owns(XrSession session) {
    return own(session) != nullptr;
}

void session_begun(XrSession session) {
    const SessionPtr s = own(session);
    if (!s || s->thread.joinable()) return;
    std::lock_guard lock(g.m);
    s->quit = false;
    s->running = true;
    s->error = XR_SUCCESS;
    s->waited.clear();
    s->thread = std::thread(present, s);
}

void session_ending(XrSession session) {
    stop(own(session), "xrEndSession");
    framesPerGameFrame = 1;
}

void session_gone() {
    const SessionPtr s = own();
    if (!s) return;
    stop(s, "the end of the session");
    const bool alone = !abandoned;
    if (alone) {
        bury(*s, g.api, true);
        protect("release", [] { warp::release(); });
    }
    std::scoped_lock lock(g.picture, g.m);
    log_stats(" (until the end of the session)", true);
    g.s = nullptr;
    if (alone) {
        s->pending.clear();
        s->current = nullptr;
        s->chains.clear();
        for (Session::Views& v : s->views) v = Session::Views{};
        g.released = s;
    }
    g.warp = g.warpBase = warp::Stats{};
    g.armed = g.misfitLogged = g.layerLogged = g.formatLogged = false;
    forget_picture(nullptr);
    g.realTime = 0;
    g.lastEndNs = g.heldNs = 0;
    g.unconfirmedLogged = false;
    framesPerGameFrame = 1;
    wantsInputs = false;
    generatedMs = -1;
    pictureBytes = 0;
}

void session_released() {
    std::lock_guard lock(g.m);
    g.released = nullptr;
}

// ---------------------------------------------------------------- the game's frame calls

XrResult wait_frame(XrSession session, XrFrameState* state) {
    const SessionPtr s = own(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    if (!state) return XR_ERROR_VALIDATION_FAILURE;
    std::unique_lock picture(g.picture);
    std::unique_lock lock(g.m);
    settle(*s);
    picture.unlock();
    const int every = g.armed ? 2 : 1;
    const int64_t from = clock_ns();
    s->changed.wait(lock, [&] { return XR_FAILED(s->error) || !s->running || s->pace.ready(every); });
    if (XR_FAILED(s->error)) return s->error;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    Session::Started f;
    f.at = s->pace.start(every, g.between && settings().warps);
    s->lastDue = f.at.due;
    f.startNs = clock_ns();
    f.beforeNs = std::exchange(s->lastStartNs, f.startNs);
    f.shouldRender = s->shouldRender;
    s->waited.push_back(f);
    if (s->waited.size() > kPendingMax) s->waited.pop_front();
    g.heldNs += f.startNs - from;
    g.stats.held.add(f.startNs - from);
    refreshNs = s->pace.period();
    state->predictedDisplayTime = f.at.time;
    state->predictedDisplayPeriod = s->pace.period();
    state->shouldRender = f.shouldRender ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
}

XrResult begin_frame(XrSession session) {
    const SessionPtr s = own(session);
    if (!s) return XR_ERROR_HANDLE_INVALID;
    {
        std::lock_guard lock(g.m);
        if (XR_FAILED(s->error)) return s->error;
        if (s->waited.empty()) return XR_ERROR_CALL_ORDER_INVALID;
        s->in = s->waited.front();
        s->waited.pop_front();
        s->ready = 0;
    }
    const context_hooks::Bypass ours;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    s->dev.game_context()->GetDevice(&dev);
    s->gameGpu.begin(dev.Get(), s->dev.game_context());
    return XR_SUCCESS;
}

XrResult end_frame(XrSession session, const XrFrameEndInfo* info) {
    const SessionPtr s = own(session);
    if (!s || !info) return XR_ERROR_HANDLE_INVALID;
    const Settings c = settings();
    const FramePtr f = std::make_shared<Frame>();
    f->flow = c.flow;
    f->sharp = c.sharp;
    f->head = c.head;
    bool whole = f->kept.copy(*info);
    f->layer = f->kept.stereo_layer();
    int64_t shiftedAt = 0;  // the restarts' shift when the frame's slots were taken
    bool render = false;
    {
        std::lock_guard lock(g.m);  // (the presenter moves `in` to a fresh pace's slots at a refresh change)
        if (XR_FAILED(s->error)) return s->error;
        f->at = s->in.at;
        f->stepNs = s->in.beforeNs > 0 ? s->in.startNs - s->in.beforeNs : 0;
        render = s->in.shouldRender;
        shiftedAt = s->shifted;
        whole &= take_uses(*s, *f);
    }
    if (endFrameHoldForTests) endFrameHoldForTests();
    double gpuMs = -1;
    {
        const context_hooks::Bypass ours;
        std::lock_guard picture(g.picture);
        if (!whole && !std::exchange(g.layerLogged, true))
            logf(
                "framegen paced: a frame has a layer that is not shown (another type, or a swapchain without an "
                "image)");
        if (wantsInputs && render && !broken && f->kept.info.layerCount)
            protect("inputs", [&] { take_picture(*s, *f); });
        g.realTime = f->at.time;
        s->gameGpu.end(s->dev.game_context());
        f->done = s->dev.game_signal();
        if (s->gameGpu.take(s->dev.game_context(), gpuMs) && gpuMs >= 0) gameGpuMs = gpuMs;
    }
    if (!f->moves) f->views = -1;
    if (f->layer >= 0)
        for (int e = 0; e < 2; ++e) f->place[e] = f->kept.layers[f->layer].views[e].pose.position;
    ++gameTotal;

    std::lock_guard lock(g.m);
    // A refresh change since the slots were taken: the frame in the fresh pace's slots too.
    if (const int64_t shift = s->shifted - shiftedAt; shift && !endFrameShiftOff) shift_frame(f->at, shift);
    if (s->ready && s->pace.now().index < f->at.first()) f->ready = s->pace.now().index;
    ++g.stats.game;
    if (gpuMs >= 0) g.stats.gameGpu.add((int64_t)(gpuMs * 1e6));
    feed_automatic(clock_ns(), s->pace.period());
    s->pending.push_back(f);
    if (s->pending.size() > kPendingMax) {
        s->pending.pop_front();
        ++g.stats.unseen;
    }
    return std::exchange(s->refused, XR_SUCCESS);
}

// ---------------------------------------------------------------- for the overlay

int frames_per_game_frame() {
    return framesPerGameFrame;
}

void totals(uint64_t& game, uint64_t& shown) {
    game = gameTotal;
    shown = shownTotal;
}

void timings(double& generatedGpuMs, double& refreshMs) {
    generatedGpuMs = generatedMs;
    refreshMs = ms_of(refreshNs);
}

uint64_t picture_bytes() {
    return pictureBytes;
}

}  // namespace simqvfr::layer::framegen_paced
