// acccpu3's two measurements for the "own room" question (2026-12-03): what an own-room MVR (the focus views drawn into
// textures of ours instead of the room beside ACC's eyes) would have to copy and switch, and whether ACC's own targets
// already hold a room (UE's scene targets kept larger than the eyes: r.SceneRenderTargetResizeMethod=2, QVFR off).
//
//   Census ("acc rt own room census:", QVFR on, [experiment] acc_rt_census, gate frames only): per render target and
//   depth target, how often it's bound, how often a bind touches one MVR wrote this frame, how often a shader reads it
//   after a write (a copy back, with own room: MVR's part copied into ACC's target before the read), whether ACC's DLSS
//   reads it; and the draws a frame with the cut on that are neither MVR draws nor the focus views' redraws.
//
//   Native room probe ("acc native room probe:", baseline=1, [experiment] acc_native_probe): one frame every 300, every
//   draw's targets and viewports; the eyes' rectangles against the scene targets' sizes (is there room beside them, and
//   are the eyes in the top-left corner), and over the launch whether the targets grew, shrank or kept their size.
//
// Pure logic (keys are the resources' addresses, sizes are numbers), so tests/acc_room_census_test.cpp checks it without
// D3D11.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace acc::room {

struct TexInfo {
    uint32_t w = 0, h = 0;
    int format = 0;
    uint32_t samples = 1;
    bool operator==(const TexInfo& o) const { return w == o.w && h == o.h && format == o.format && samples == o.samples; }
};

inline std::string tex_text(const TexInfo& t) {
    char b[64];
    std::snprintf(b, sizeof(b), "%ux%u f%d%s", t.w, t.h, t.format, t.samples > 1 ? (" x" + std::to_string(t.samples)).c_str() : "");
    return b;
}

// ---- The census (QVFR on) --------------------------------------------------------------------------------------------
struct CensusTarget {
    TexInfo tex;
    bool depth = false;          // seen as a depth target
    uint64_t binds = 0;          // bound as a render or depth target
    uint64_t mvrSwitches = 0;    // ... while MVR had written it this frame (with own room: our copy and ACC's apart there)
    uint64_t readOnlyBinds = 0;  // bound as a read-only depth target (D3D11_DSV_READ_ONLY_*)
    uint64_t clears = 0;
    uint64_t mvrWrites = 0;      // MVR draws into it
    uint64_t reads = 0;          // a shader resource view of it bound (pixel or compute)
    uint64_t transitions = 0;    // reads right after a write (a copy back each, with own room)
    uint64_t mvrTransitions = 0; // ... of a write that had MVR's in it
    uint64_t dlssReads = 0;      // read inside ACC's DLSS
    bool dirty = false, dirtyMvr = false, mvrThisFrame = false;
};

class Census {
public:
    void frame_begin() {
        ++frames_;
        for (auto& [k, t] : targets_) {
            t.dirty = t.dirtyMvr = t.mvrThisFrame = false;
        }
    }
    // A render target (dsv false) or depth target bound; writable: a render target, or a depth target not read-only
    void bound(const void* res, const TexInfo& tex, bool dsv, bool writable) {
        CensusTarget& t = at(res, tex);
        t.depth = t.depth || dsv;
        ++t.binds;
        if (t.mvrThisFrame)
            ++t.mvrSwitches;
        if (!writable)
            ++t.readOnlyBinds;
        else
            t.dirty = true;
    }
    void cleared(const void* res, const TexInfo& tex) {
        CensusTarget& t = at(res, tex);
        ++t.clears;
        t.dirty = true;
    }
    void mvr_wrote(const void* res, const TexInfo& tex, bool dsv) {
        CensusTarget& t = at(res, tex);
        t.depth = t.depth || dsv;
        ++t.mvrWrites;
        t.mvrThisFrame = t.dirty = t.dirtyMvr = true;
    }
    // A view of a target read by a shader (only targets seen bound are counted: textures never drawn into are no copy)
    void read(const void* res, bool dlss) {
        const auto it = targets_.find(res);
        if (it == targets_.end())
            return;
        CensusTarget& t = it->second;
        ++t.reads;
        if (dlss)
            ++t.dlssReads;
        if (t.dirty) {
            ++t.transitions;
            if (t.dirtyMvr)
                ++t.mvrTransitions;
        }
        t.dirty = t.dirtyMvr = false;
    }
    // A draw seen after the game's call with the cut on: MVR's, redrawn for the focus views one eye at a time, or a pair
    // draw drawn again for them; the rest are the draws neither covers
    void draw(bool mvr, bool redrawnEye, bool redrawnPair) {
        ++cutDraws_;
        mvrDraws_ += mvr ? 1 : 0;
        eyeRedrawn_ += !mvr && redrawnEye ? 1 : 0;
        pairRedrawn_ += !mvr && !redrawnEye && redrawnPair ? 1 : 0;
        neither_ += !mvr && !redrawnEye && !redrawnPair ? 1 : 0;
    }
    uint64_t frames() const { return frames_; }
    const std::unordered_map<const void*, CensusTarget>& targets() const { return targets_; }
    uint64_t neither() const { return neither_; }
    void window_reset() {
        frames_ = cutDraws_ = mvrDraws_ = eyeRedrawn_ = pairRedrawn_ = neither_ = 0;
        targets_.clear();
    }
    // The window's line (per gate frame); at most `most` targets, those MVR wrote first
    std::string line(size_t most = 10) const {
        const double n = frames_ ? static_cast<double>(frames_) : 1.0;
        const auto per = [n](uint64_t v) { return static_cast<double>(v) / n; };
        std::vector<const CensusTarget*> list;
        size_t mvrTargets = 0;
        for (const auto& [k, t] : targets_) {
            list.push_back(&t);
            mvrTargets += t.mvrWrites ? 1 : 0;
        }
        std::sort(list.begin(), list.end(), [](const CensusTarget* a, const CensusTarget* b) {
            if ((a->mvrWrites > 0) != (b->mvrWrites > 0))
                return a->mvrWrites > 0;
            if (a->mvrTransitions != b->mvrTransitions)
                return a->mvrTransitions > b->mvrTransitions;
            return a->binds > b->binds;
        });
        uint64_t copyBacks = 0, mvrCopyBacks = 0;
        for (const CensusTarget* t : list) {
            copyBacks += t->transitions;
            mvrCopyBacks += t->mvrTransitions;
        }
        char b[640];
        std::snprintf(b, sizeof(b),
                      "acc rt own room census: %llu gate frames; draws with the cut on %.1f a frame: MVR %.1f, redrawn per "
                      "eye %.1f, pair draws redrawn %.1f, neither %.1f; %zu targets (%zu MVR wrote); write-then-read %.1f a "
                      "frame (%.1f after an MVR write: own room's copy-backs)",
                      static_cast<unsigned long long>(frames_), per(cutDraws_), per(mvrDraws_), per(eyeRedrawn_),
                      per(pairRedrawn_), per(neither_), list.size(), mvrTargets, per(copyBacks), per(mvrCopyBacks));
        std::string s = b;
        for (size_t i = 0; i < list.size() && i < most; ++i) {
            const CensusTarget& t = *list[i];
            std::snprintf(b, sizeof(b),
                          "%s %s%s: binds %.1f (touching MVR-written %.1f, read-only depth %.1f), clears %.1f, MVR draws "
                          "%.1f, reads %.1f, write-then-read %.1f (after MVR %.1f), ACC's DLSS reads %s",
                          i ? ";" : ": per target a frame:", t.depth ? "depth " : "", tex_text(t.tex).c_str(), per(t.binds),
                          per(t.mvrSwitches), per(t.readOnlyBinds), per(t.clears), per(t.mvrWrites), per(t.reads),
                          per(t.transitions), per(t.mvrTransitions), t.dlssReads ? "yes" : "no");
            s += b;
        }
        if (list.size() > most)
            s += "; " + std::to_string(list.size() - most) + " more";
        s += "; not seen: copies (CopyResource, CopySubresourceRegion), UAV writes, vertex-stage reads, draws NGX makes, "
             "a write-then-read counts a bind for writing as a write (an upper bound)";
        return s;
    }

private:
    CensusTarget& at(const void* res, const TexInfo& tex) {
        CensusTarget& t = targets_[res];
        t.tex = tex;  // (a texture made again at the same address: its new size)
        return t;
    }
    std::unordered_map<const void*, CensusTarget> targets_;
    uint64_t frames_ = 0, cutDraws_ = 0, mvrDraws_ = 0, eyeRedrawn_ = 0, pairRedrawn_ = 0, neither_ = 0;
};

// ---- The native room probe (QVFR off) --------------------------------------------------------------------------------
struct Viewport {
    float x = 0, y = 0, w = 0, h = 0;
};

struct Box {
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    bool empty() const { return x1 < x0; }
    void add(const Viewport& v) {
        x0 = std::min(x0, v.x);
        y0 = std::min(y0, v.y);
        x1 = std::max(x1, v.x + v.w);
        y1 = std::max(y1, v.y + v.h);
    }
};

struct ProbeTarget {
    TexInfo tex;
    bool depth = false;
    uint64_t draws = 0, eyeDraws = 0;  // eyeDraws: two-eye draws (2+ instances)
    Box eyes, all;                     // the viewports of the two-eye draws, of all draws
};

struct ProbeTargetRef {
    const void* res = nullptr;
    TexInfo tex;
    bool depth = false;
};

inline std::string vp_text(const Viewport* v, unsigned n) {
    std::string s;
    for (unsigned i = 0; i < n; ++i) {
        char b[64];
        std::snprintf(b, sizeof(b), "[%.0f,%.0f %.0fx%.0f]", v[i].x, v[i].y, v[i].w, v[i].h);
        s += b;
    }
    return s;
}

class NativeProbe {
public:
    static constexpr uint64_t kSceneDraws = 20;  // a target drawn into this often in a frame: a scene target

    void frame_begin() { frame_.clear(); }
    void draw(const ProbeTargetRef* t, unsigned nt, const Viewport* vps, unsigned nvp, unsigned instances) {
        const bool pair = instances >= 2;
        if (pair && nvp) {
            ++eyeSets_[vp_text(vps, std::min(nvp, 4u))];
            ++pairDraws_;
        }
        for (unsigned i = 0; i < nt; ++i) {
            if (!t[i].res)
                continue;
            ProbeTarget& p = frame_[t[i].res];
            p.tex = t[i].tex;
            p.depth = p.depth || t[i].depth;
            ++p.draws;
            for (unsigned v = 0; v < nvp; ++v) {
                p.all.add(vps[v]);
                if (pair)
                    p.eyes.add(vps[v]);
            }
            if (pair)
                ++p.eyeDraws;
        }
    }
    // The sampled frame's end: its scene targets kept for the line, each format's main target's size followed
    void frame_end() {
        ++samples_;
        last_.clear();
        std::map<int, const ProbeTarget*> main;  // per format (and depth), the target drawn into most
        for (const auto& [k, p] : frame_) {
            if (p.draws < kSceneDraws)
                continue;
            last_.push_back(p);
            const int key = p.tex.format * 2 + (p.depth ? 1 : 0);
            const ProbeTarget*& m = main[key];
            if (!m || p.draws > m->draws)
                m = &p;
        }
        std::sort(last_.begin(), last_.end(), [](const ProbeTarget& a, const ProbeTarget& b) { return a.draws > b.draws; });
        for (const auto& [key, p] : main) {
            Sizes& s = sizes_[key];
            if (s.seen) {
                if (p->tex.w > s.last.w || p->tex.h > s.last.h)
                    ++s.grew;
                if (p->tex.w < s.last.w || p->tex.h < s.last.h)
                    ++s.shrank;
            }
            s.seen = true;
            s.last = p->tex;
            s.depth = p->depth;
            if (std::find(s.distinct.begin(), s.distinct.end(), p->tex) == s.distinct.end() && s.distinct.size() < 6)
                s.distinct.push_back(p->tex);
        }
    }
    uint64_t samples() const { return samples_; }
    const std::vector<ProbeTarget>& last() const { return last_; }
    // The window's line: the last sampled frame's scene targets and eye viewports, the launch's sizes so far
    std::string line(unsigned long long frame) const {
        std::string common = "none";
        uint64_t commonN = 0;
        for (const auto& [text, n] : eyeSets_)
            if (n > commonN) {
                commonN = n;
                common = text;
            }
        char b[512];
        std::snprintf(b, sizeof(b),
                      "acc native room probe: frame %llu, %llu sampled frames (one every 300); the eyes' viewports (two-eye "
                      "draws, the most common) %s in %llu of %llu",
                      frame, static_cast<unsigned long long>(samples_), common.c_str(),
                      static_cast<unsigned long long>(commonN), static_cast<unsigned long long>(pairDraws_));
        std::string s = b;
        s += "; scene targets (the last sampled frame, " + std::to_string(kSceneDraws) + "+ draws):";
        if (last_.empty())
            s += " none";
        for (size_t i = 0; i < last_.size() && i < 10; ++i) {
            const ProbeTarget& p = last_[i];
            const Box& e = p.eyes.empty() ? p.all : p.eyes;
            const bool topLeft = !e.empty() && e.x0 < 0.5f && e.y0 < 0.5f;
            const double right = e.empty() ? 0.0 : static_cast<double>(p.tex.w) - e.x1;
            const double below = e.empty() ? 0.0 : static_cast<double>(p.tex.h) - e.y1;
            std::snprintf(b, sizeof(b),
                          "%s %s%s: %llu draws (%llu two-eye), %s %.0f,%.0f-%.0f,%.0f, all draws %.0f,%.0f-%.0f,%.0f; "
                          "top-left %s, room right %.0f px, below %.0f px",
                          i ? ";" : "", p.depth ? "depth " : "", tex_text(p.tex).c_str(),
                          static_cast<unsigned long long>(p.draws), static_cast<unsigned long long>(p.eyeDraws),
                          p.eyes.empty() ? "no two-eye draws, viewports" : "the eyes", e.empty() ? 0.0f : e.x0,
                          e.empty() ? 0.0f : e.y0, e.empty() ? 0.0f : e.x1, e.empty() ? 0.0f : e.y1,
                          p.all.empty() ? 0.0f : p.all.x0, p.all.empty() ? 0.0f : p.all.y0, p.all.empty() ? 0.0f : p.all.x1,
                          p.all.empty() ? 0.0f : p.all.y1, e.empty() ? "unknown" : topLeft ? "yes" : "no", right, below);
            s += b;
        }
        s += "; over the launch (each format's main scene target):";
        if (sizes_.empty())
            s += " none yet";
        bool first = true;
        for (const auto& [key, z] : sizes_) {
            std::string list;
            for (const TexInfo& t : z.distinct)
                list += (list.empty() ? "" : ", ") + std::to_string(t.w) + "x" + std::to_string(t.h);
            std::snprintf(b, sizeof(b), "%s %sf%d %s (grew %llu, shrank %llu)", first ? "" : ";", z.depth ? "depth " : "",
                          key / 2, list.c_str(), static_cast<unsigned long long>(z.grew),
                          static_cast<unsigned long long>(z.shrank));
            s += b;
            first = false;
        }
        return s;
    }
    void window_reset() {
        eyeSets_.clear();
        pairDraws_ = 0;
    }

private:
    struct Sizes {
        bool seen = false, depth = false;
        TexInfo last;
        uint64_t grew = 0, shrank = 0;
        std::vector<TexInfo> distinct;
    };
    std::unordered_map<const void*, ProbeTarget> frame_;
    std::vector<ProbeTarget> last_;
    std::map<int, Sizes> sizes_;  // the launch's, never reset
    std::map<std::string, uint64_t> eyeSets_;
    uint64_t samples_ = 0, pairDraws_ = 0;
};

}  // namespace acc::room
