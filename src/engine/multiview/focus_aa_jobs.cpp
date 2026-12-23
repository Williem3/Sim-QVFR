// The focus views' AA: its jobs queued, run and closed in the game's lists.
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"

namespace simqvfr::mv12 {
namespace impl {

// The core's shift a job's image was drawn with (its slot's, when the core's: focus quality's jitter), into `a`.
void job_shift(const AaJob& j, FocusAaInputs& a) {
    a.coreShift[0] = a.coreShift[1] = 0.0f;
    a.shiftSlot = j.shiftSlot;
    a.measured[0] = j.measured[0], a.measured[1] = j.measured[1];
    a.measuredKnown = j.measuredKnown;
    if (j.shiftSlot >= kFrames) return;
    AcquireSRWLockShared(&geometryLock);
    const Geometry& g = slotGeometry[j.shiftSlot];
    if (g.coreShift) a.coreShift[0] = g.shift[j.eye & 1][0], a.coreShift[1] = g.shift[j.eye & 1][1];
    ReleaseSRWLockShared(&geometryLock);
}
std::atomic<uint32_t> aaJobCount{0};
std::atomic<uint64_t> aaSpliced{0}, aaSpliceDropped{0};  // focus views done in the deferred list, dropped
std::atomic<uint64_t> aaDeferredLists{0}, aaFinalsDone{0}, aaFinalsRefused{0};
std::atomic<uint64_t> aaShownAa[2] = {}, aaShownPlain[2] = {};  // final passes whose focus view was AA'd / plain
void aa_queue(const AaJob& j) {
    std::lock_guard<std::mutex> lock(aaJobLock);
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    for (auto it = aaJobs.begin(); it != aaJobs.end();)  // (never submitted within 8 frames: dropped)
        if (it->frame + 8 < now || (it->gameList == j.gameList && it->eye == j.eye)) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count(it->frame + 8 < now ? "queued focus AA work dropped: its list wasn't submitted within 8 frames"
                                         : "queued focus AA work dropped: its list recorded the trigger again before a "
                                           "final pass drawn again ran it");
            it = aaJobs.erase(it);
        } else {
            ++it;
        }
    aaJobs.push_back(j);
    aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
}
// A room texture let go (a resize): work queued with it goes (counted), never run on a freed resource.
void aa_forget_jobs(const void* resource) {
    if (!aaJobCount.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaJobs.begin(); it != aaJobs.end();)
        if (it->target == resource || it->in[0] == resource || it->in[1] == resource || it->in[2] == resource) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("queued focus AA work dropped: a room texture it needs was let go");
            it = aaJobs.erase(it);
        } else {
            ++it;
        }
    aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
}
// An eye's work queued this frame and not run yet.
bool aa_job_pending(int eye, uint64_t frame) {
    if (!aaJobCount.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (const AaJob& j : aaJobs)
        if (j.eye == eye && j.frame == frame) return true;
    return false;
}

// A list reset before it was submitted: its jobs go (counted).
void aa_drop_jobs(const void* list) {
    if (!aaJobCount.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaJobs.begin(); it != aaJobs.end();)
        if (it->gameList == list && !it->submitted) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("focus work dropped: its list was reset (or its capture refused) before it was submitted");
            it = aaJobs.erase(it);
        } else {
            ++it;
        }
    aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
}
int aa_run(List* l, ListState& s, int eye, ID3D12Resource* const (&in)[3], ID3D12Resource* out, int32_t outState,
           int site, const ListState::AaArm* arm = nullptr) {
    if (s.aaRan[eye]) return aa_count("already run on this list"), 0;
    if (eye == 0) ghost_upscaler(l, s, in, out);  // (the spray ghost's probe: the upscaler's inputs, its depth)
    s.aaRan[eye] = true;
    s.aaArm[eye].on = false;
    aaSiteSeen[site].fetch_add(1, std::memory_order_relaxed);
    const uint64_t frameNow = frames.load(std::memory_order_relaxed) + 1;
    if (aaRecFrame[eye].load(std::memory_order_relaxed) == frameNow)
        return aa_count("already run this frame (another list)"), 0;
    if (aa_job_pending(eye, frameNow)) return aa_count("already queued this frame (another list)"), 0;
    FocusAaInputs a;
    a.list = l;
    a.eye = eye;
    a.colour = in[0], a.depth = in[1], a.motion = in[2];
    // An input that traces to no room texture (the game made it by a pass, as ACE's vectors): the room of its kind.
    ID3D12Resource** slots[3] = {&a.colour, &a.depth, &a.motion};
    for (int k = 0; k < 3; ++k) {
        FocusSource t;
        if (*slots[k] && focus_source(l, *slots[k], t)) continue;
        const char* why = "";
        ID3D12Resource* r = aa_room_pick(k, why);
        if (!r) {
            static const char* kKind[3] = {"colour", "depth", "vectors"};
            char t2[200];
            std::snprintf(t2, sizeof(t2), "its %s traces to no room texture and none was picked: %s", kKind[k], why);
            aa_not_run(eye, t2);
            return 0;
        }
        if (say(kSayFocusAaRoomPick, 6))
            logf("d3d12 multiview: focus aa: eye %d's %s taken from room texture %p itself (fmt %d) at %s", eye,
                 k == 0   ? "colour"
                 : k == 1 ? "depth"
                          : "vectors",
                 static_cast<void*>(r), static_cast<int>(real_desc(r).Format), kAaSiteNames[site]);
        *slots[k] = r;
    }
    a.gameOutput = out;
    a.gameOutputState = outState;
    if (!out || !room_of(out)) {
        FocusSource cs;
        if (!focus_source(l, a.colour, cs) || !cs.key) {
            aa_not_run(eye, "the colour input traces to no room texture to hand the result back into");
            return 0;
        }
        a.gameOutput = cs.key;
        a.gameOutputState = -1;
        if (say(kSayFocusAaTarget, 2))
            logf(
                "d3d12 multiview: focus aa: eye %d: the game's upscaler output %p isn't a room texture: the result "
                "goes into the scene colour's slice 1 (room texture %p, which the final pass reads with the post "
                "chain off) at %s",
                eye, static_cast<void*>(out), static_cast<void*>(cs.key), kAaSiteNames[site]);
    }
    a.flags = opts.focusAaFlags & (kFocusAaHdr | kFocusAaDepthInverted);
    // (the game's own FSR dispatch: the scale it told FSR; else the start's)
    const bool gameFsr = arm && arm->gameFsr;
    const float toldScale[2] = {gameFsr ? arm->scale[0] : 1.0f, gameFsr ? arm->scale[1] : 1.0f};
    focus_aa_scale(gameFsr, toldScale, opts.focusAaMotionScale, a.motionScale);
    if (gameFsr) a.flags |= kFocusAaGameFsr;
    a.exactOnly = site == kAaSiteFinalPass;  // (its inputs are moved by other lists: exact states only)
    bool cut = false;
    std::string jwhy;
    const uint64_t frame = s.projFrame ? s.projFrame : frames.load(std::memory_order_relaxed) + 1;
    const bool measured = proj_jitter(eye, frame, a.jitter, cut, jwhy);
    const float measuredJ[2] = {a.jitter[0], a.jitter[1]};  // (the jitter check's: what the eye really drew)
    if (arm && arm->hasTold) {  // the jitter the mod told (its game's own), the measured one its cross-check
        static std::atomic<uint32_t> told{0};
        if (told.fetch_add(1) % 600 == 0)
            logf(
                "d3d12 multiview: focus aa: focus view %d jitter: told %.4f,%.4f eye px, measured %s%.4f,%.4f (the "
                "told one used)",
                eye, arm->told[0], arm->told[1], measured ? "" : "(none: ", a.jitter[0], a.jitter[1]);
        a.jitter[0] = arm->told[0], a.jitter[1] = arm->told[1];
    } else if (!measured && say(kSayFocusAaJitter, 4)) {
        logf("d3d12 multiview: focus aa: focus view %d gets jitter 0: %s", eye, jwhy.c_str());
    }
    if (cut) a.flags |= kFocusAaReset;
    // Queued: it runs in focus_aa's deferred list, recorded and submitted right after the game's whole
    // ExecuteCommandLists that holds this list and its final pass, every room's state then the explicit barriers of
    // the lists submitted on that queue left (aa_deferred). Nothing of ours is recorded in the game's list.
    AaJob j;
    j.gameList = l;
    j.eye = eye;
    for (int k = 0; k < 3; ++k) {
        FocusSource rs;
        if (!focus_source(l, *slots[k], rs) || !rs.key) {
            aa_not_run(eye, "an input lost its room texture");
            return 0;
        }
        j.in[k] = rs.key;
    }
    j.target = a.gameOutput;
    j.jitter[0] = a.jitter[0], j.jitter[1] = a.jitter[1];
    j.measured[0] = measuredJ[0], j.measured[1] = measuredJ[1];
    j.measuredKnown = measured;
    j.flags = a.flags;
    j.motionScale[0] = a.motionScale[0], j.motionScale[1] = a.motionScale[1];
    j.exactOnly = true;
    j.site = site;
    j.frame = frameNow;
    j.writeMark = s.roomWrites.size();
    j.gen = s.recordGen;
    j.exposure = arm ? arm->exposure : nullptr;
    j.comp = s.comp, j.compEpoch = s.compEpoch, j.compSlot = s.compSlot;
    // (its list's slots so far go with the trigger; the list's later draws count for the next image)
    j.shiftFollowed = shiftWatchOn.load(std::memory_order_relaxed);
    j.shiftListSlots = s.shiftSlots, j.shiftListLast = s.shiftLast;
    s.shiftSlots = 0;
    for (int k = 0; k < 3; ++k) aaRoleRoom[k].store(j.in[k], std::memory_order_relaxed);
    if (s.roomWritesFull) {
        aa_not_run(eye, "its list's room writes overflowed (not followed exactly)");
        return 0;
    }
    aa_queue(j);  // (aaRecFrame set when it runs: a dropped job leaves the frame to another trigger)
    return 2;
}

// An armed eye run at the game's next draw (before it), on that list: never at its barriers, heaps, root signatures,
// dispatches or copies, which Streamline's state restore records before its evaluate call returns. Other commands
// pass (draw false).
void aa_fire(List* l, bool draw) {
    if (!draw || !aa_auto()) return;
    ListState& s = state_of(l);
    if (!(s.aaArm[0].on || s.aaArm[1].on) || s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    if (s.grp.draws) group_flush(l, s, kGrpOurs);  // (its dispatches read the focus textures)
    for (int eye = 0; eye < 2; ++eye) {
        ListState::AaArm& m = s.aaArm[eye];
        if (!m.on) continue;
        const ListState::AaArm armed = m;
        const uint64_t timed = prof_begin(l, s);
        aa_run(l, s, eye, armed.in, armed.out, -1, armed.site, &armed);
        prof::end(l, timed, prof::kAaInputs);
    }
}
// The list closes with an eye still armed (no draw after its trigger): declined that frame, nothing of ours runs.
std::atomic<uint64_t> aaClosedArmed{0};
void aa_close(List* l) {
    if (!aa_auto()) return;
    ListState& s = state_of(l);
    for (int eye = 0; eye < 2; ++eye) {
        ListState::AaArm& m = s.aaArm[eye];
        if (!m.on) continue;
        m.on = false;
        aaClosedArmed.fetch_add(1, std::memory_order_relaxed);
        if (say(kSayFocusAaNoDraw, 8))
            logf(
                "d3d12 multiview: focus aa: eye %d declined this frame: armed (%s) but its list closed with no draw "
                "after it (nothing of ours runs, FSR neither)",
                eye, kAaSiteNames[m.site]);
    }
}

// The final pass (found every frame; its colour input is the scene colour room): FSR mode (no upscaler of the mod's)
// runs each eye not run yet this frame on the rooms themselves, before our redraw of the final pass reads slice 1.
// It needs no copy of the game's: ACE's vectors are made by a pass, so the first-draw trigger never armed.
std::atomic<uint64_t> aaFinalModWait{0};   // final passes the site passed by: the mod's upscaler does the focus AA
std::atomic<bool> aaFinalInputRoom{true};  // the last final pass's colour input was a room texture
void aa_final_site(List* l, ListState& s, ID3D12Resource* colour) {
    if (!aa_auto()) return;
    aaFinalInputRoom.store(colour && room_of(colour), std::memory_order_relaxed);
    if (opts.focusAaFlags & kFocusAaModUpscaler) {  // (counted: the per-second line says why nothing ran)
        aaFinalModWait.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!colour || !room_of(colour) || s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        aaSiteSeen[kAaSiteFinalPass].fetch_add(1, std::memory_order_relaxed);
        aa_count(!colour || !room_of(colour) ? "the final pass's colour input isn't a room texture"
                 : s.renderPass              ? "the final pass is inside a render pass"
                                             : "the final pass is on a list that isn't a direct one");
        return;
    }
    for (int eye = 0; eye < 2; ++eye) {
        const char* why = "";
        ID3D12Resource* const in[3] = {colour, aa_room_pick(1, why), aa_room_pick(2, why)};
        if (!in[1] || !in[2]) {
            aaSiteSeen[kAaSiteFinalPass].fetch_add(1, std::memory_order_relaxed);
            char t[200];
            std::snprintf(t, sizeof(t), "at the final pass: no room texture for its %s (%s)",
                          in[1] ? "vectors" : "depth", why);
            aa_not_run(eye, t);
            continue;
        }
        aa_run(l, s, eye, in, colour, -1, kAaSiteFinalPass);
    }
}

// Once a second while focus_aa triggers itself: which trigger sites were seen (and done), none included.
void depth_check_log();
void aa_sites_log() {
    if (log_debug()) depth_check_log();
    camera_log();
    static uint64_t lastSeen[kAaSites] = {}, lastDone[kAaSites] = {};
    uint64_t seen[kAaSites], done[kAaSites], any = 0;
    for (int i = 0; i < kAaSites; ++i) {
        seen[i] = aaSiteSeen[i].load(std::memory_order_relaxed) - lastSeen[i];
        done[i] = aaSiteDone[i].load(std::memory_order_relaxed) - lastDone[i];
        lastSeen[i] += seen[i], lastDone[i] += done[i];
        any += seen[i];
    }
    static uint64_t lastClosed = 0, lastSpliced = 0, lastDropped = 0, lastLists = 0, lastFinals = 0, lastRefused = 0,
                    lastCalls = 0, lastTicks = 0;
    const uint64_t deferredLists = aaDeferredLists.load(std::memory_order_relaxed) - lastLists;
    const uint64_t finals = aaFinalsDone.load(std::memory_order_relaxed) - lastFinals;
    const uint64_t refused = aaFinalsRefused.load(std::memory_order_relaxed) - lastRefused;
    const uint64_t calls = aaStateCalls.load(std::memory_order_relaxed) - lastCalls;
    const uint64_t stateTicks = aaStateTicks.load(std::memory_order_relaxed) - lastTicks;
    static uint64_t lastDeferredTicks = 0;
    const uint64_t deferredTicks = aaDeferredTicksNow() - lastDeferredTicks;
    lastDeferredTicks += deferredTicks;
    static uint64_t lastBookTicks = 0;
    const uint64_t bookTicks = aaBookTicksNow() - lastBookTicks;
    lastBookTicks += bookTicks;
    lastLists += deferredLists, lastFinals += finals, lastRefused += refused, lastCalls += calls,
        lastTicks += stateTicks;
    const uint64_t closed = aaClosedArmed.load(std::memory_order_relaxed) - lastClosed;
    lastClosed += closed;
    const uint64_t spliced = aaSpliced.load(std::memory_order_relaxed) - lastSpliced;
    const uint64_t dropped = aaSpliceDropped.load(std::memory_order_relaxed) - lastDropped;
    lastSpliced += spliced, lastDropped += dropped;
    static uint64_t lastAa[2] = {}, lastPlain[2] = {};
    uint64_t shownAa[2], shownPlain[2];
    for (int e = 0; e < 2; ++e) {
        shownAa[e] = aaShownAa[e].load(std::memory_order_relaxed) - lastAa[e];
        shownPlain[e] = aaShownPlain[e].load(std::memory_order_relaxed) - lastPlain[e];
        lastAa[e] += shownAa[e], lastPlain[e] += shownPlain[e];
    }
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    // With no trigger, why: the game's MSAA resolve made again is the focus views' AA; or the final-pass site waits for
    // the mod's upscaler, whose call (the game's DLSS) never came (the game anti-aliases otherwise: FSR, TAA or none).
    static uint64_t lastMsaaRuns = 0, lastModWait = 0;
    const uint64_t msaaRuns = msaaF.runs.load(std::memory_order_relaxed) - lastMsaaRuns,
                   modWait = aaFinalModWait.load(std::memory_order_relaxed) - lastModWait;
    lastMsaaRuns += msaaRuns, lastModWait += modWait;
    char tail[400] = "";
    if (!any && !closed && msaaRuns)
        std::snprintf(tail, sizeof(tail),
                      "; no trigger site: the game's MSAA resolve made again for the focus views (%llu time(s)) is "
                      "their anti-aliasing",
                      u(msaaRuns));
    else if (!any && !closed && modWait)
        std::snprintf(tail, sizeof(tail),
                      "; NO trigger site seen: the game's upscaler wasn't called (not its DLSS: its FSR, TAA or none) "
                      "and the final-pass site waits for the mod's upscaler (%llu final pass(es), input %s); the "
                      "focus views keep the drawn scene (mv12_aa_trace=1 names the passes that read the scene)",
                      u(modWait),
                      aaFinalInputRoom.load(std::memory_order_relaxed) ? "a room" : "not a room (a pass's output)");
    else if (!any && !closed)
        std::snprintf(tail, sizeof(tail), "; NO trigger site seen (the focus views keep the drawn scene)");
    logf(
        "d3d12 multiview: focus aa: last second trigger sites (seen / done): %s %llu / %llu, %s %llu / %llu, %s %llu / "
        "%llu, %s %llu / %llu; armed but no draw before the list closed %llu; deferred lists %llu (focus views %llu, "
        "dropped %llu; final pass drawn again %llu, not %llu; %.3f ms on the submitting thread, %.3f of it the book "
        "and checks); state hooks %llu "
        "calls %.3f ms; focus images AA'd / plain: left %llu / %llu, right %llu / %llu%s",
        kAaSiteNames[0], u(seen[0]), u(done[0]), kAaSiteNames[1], u(seen[1]), u(done[1]), kAaSiteNames[2], u(seen[2]),
        u(done[2]), kAaSiteNames[3], u(seen[3]), u(done[3]), u(closed), u(deferredLists), u(spliced), u(dropped),
        u(finals), u(refused), ms(deferredTicks), ms(bookTicks), u(calls), ms(stateTicks), u(shownAa[0]),
        u(shownPlain[0]), u(shownAa[1]), u(shownPlain[1]), tail);
    std::vector<std::pair<std::string, uint64_t>> why;
    {
        std::lock_guard<std::mutex> lock(aaWhyLock);
        why.swap(aaWhy);
    }
    if (!why.empty()) {
        std::string t;
        for (const auto& [w, n] : why) t += (t.empty() ? "" : "; ") + w + " " + std::to_string(n);
        logf("d3d12 multiview: focus aa: last second not done, by reason: %s", t.c_str());
    }
}

int aa_arm(const FocusAaInputs& in) {
    if (ownCalls && opts.framegen && say(kSayFramegen, 12))
        logf("d3d12 multiview: framegen: eye %d: the upscaler trigger came inside our own scope: not armed, no copy",
             in.eye);
    if (!aa_auto() || !in.list || in.eye < 0 || in.eye > 1 || !in.colour || !in.depth || !in.motion || ownCalls ||
        in.list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return 0;
    ListState& s = state_of(in.list);
    if (s.aaRan[in.eye]) {
        if (say(kSayFocusAaNotRun, 16))
            logf("d3d12 multiview: focus aa: eye %d's trigger after its focus aa already ran on this list: not armed%s",
                 in.eye, opts.framegen ? ", no frame generation copy" : "");
        return 0;
    }
    ListState::AaArm& m = s.aaArm[in.eye];
    m.on = true;
    m.site = kAaSiteAfterUpscaler;
    m.in[0] = in.colour, m.in[1] = in.depth, m.in[2] = in.motion;
    m.out = in.gameOutput;
    m.hasTold = in.jitter[0] != 0 || in.jitter[1] != 0;
    m.told[0] = in.jitter[0], m.told[1] = in.jitter[1];
    m.exposure = in.exposure;
    // The game's own FSR (kFocusAaGameFsr): the vector scale it told FSR, for this eye in place of the start's.
    m.gameFsr = (in.flags & kFocusAaGameFsr) && in.motionScale[0] != 0 && in.motionScale[1] != 0;
    m.scale[0] = m.gameFsr ? in.motionScale[0] : 1.0f, m.scale[1] = m.gameFsr ? in.motionScale[1] : 1.0f;
    // Frame generation's eye inputs, copied now: right after the game's upscaler call, before the game clears what it
    // read (a reactive mask's flags at the frame's end).
    if (opts.framegen) fg_eye_copies(in.list, s, in);
    return 1;
}

bool aa_note_copy(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, const D3D12_TEXTURE_COPY_LOCATION* src,
                  const D3D12_BOX* box, bool fromRoom, bool intoRoom) {
    if (!aa_auto() || fromRoom == intoRoom || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    Geometry g;
    if (!geometry_now(g) || !g.eyeW) return false;
    ListState& s = state_of(l);
    if (fromRoom) {  // an input: its eyes by the box it took (none: the whole double-wide texture, both)
        const D3D12_RESOURCE_DESC dd = real_desc(dst->pResource);
        AaCopy c;
        c.dst = dst->pResource;
        c.kind = aa_input_kind(dd.Format);
        c.w = static_cast<uint32_t>(dd.Width), c.h = dd.Height;
        c.eyes = !box ? 3 : box->left >= g.eyeW ? 2 : box->right <= g.eyeW ? 1 : 3;
        if (c.kind < 0) return false;
        aaKindRoom[c.kind].store(src->pResource, std::memory_order_relaxed);
        if (s.aaCopies.size() >= 64) s.aaCopies.erase(s.aaCopies.begin());
        s.aaCopies.push_back(c);
        // An eye's inputs complete: armed for the first draw after them (unless the mod's observer arms it first).
        for (int eye = 0; eye < 2; ++eye) {
            if (s.aaRan[eye] || s.aaArm[eye].on) continue;
            const void* in[3];
            std::string why;
            if (!aa_pick(s.aaCopies, eye, nullptr, 0, 0, in, why)) continue;
            ListState::AaArm& m = s.aaArm[eye];
            m.on = true;
            m.site = kAaSiteFirstDraw;
            for (int i = 0; i < 3; ++i) m.in[i] = static_cast<ID3D12Resource*>(const_cast<void*>(in[i]));
            m.out = nullptr;
        }
        return false;
    }
    // The output back into a room texture: the eyes it covers (a whole double-wide copy: both).
    const D3D12_RESOURCE_DESC od = real_desc(src->pResource);
    const uint32_t w = box ? box->right - box->left : static_cast<uint32_t>(od.Width);
    const uint8_t eyes = w >= 2 * g.eyeW ? 3 : x >= g.eyeW ? 2 : 1;
    bool wrote = false;
    for (int eye = 0; eye < 2; ++eye) {
        if (!(eyes >> eye & 1) || s.aaRan[eye]) continue;
        const void* in[3];
        std::string why;
        if (!aa_pick(s.aaCopies, eye, src->pResource, static_cast<uint32_t>(od.Width), od.Height, in, why)) {
            aa_not_run(eye, why.c_str());
            continue;
        }
        if (w != g.eyeW && w != 2 * g.eyeW) {
            aa_not_run(eye, "the game's output isn't at its render size (an upscaling mode: not yet)");
            continue;
        }
        ID3D12Resource* const inputs[3] = {static_cast<ID3D12Resource*>(const_cast<void*>(in[0])),
                                           static_cast<ID3D12Resource*>(const_cast<void*>(in[1])),
                                           static_cast<ID3D12Resource*>(const_cast<void*>(in[2]))};
        // (a room texture: handed back into its slice 1 now, in the state the game's copy into it just left)
        wrote =
            aa_run(l, s, eye, inputs, dst->pResource, D3D12_RESOURCE_STATE_COPY_DEST, kAaSiteOutputCopy) == 1 || wrote;
    }
    s.aaCopies.clear();
    return wrote;
}

}  // namespace impl
}  // namespace simqvfr::mv12
