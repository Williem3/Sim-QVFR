// ACC's API route: the "acc rt exact" check of rewritten parameter buffers.

#include "games/acc/api_focus/rt_exact.h"

#include <windows.h>
#include <d3d11_4.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <utility>
#include <cstdint>

#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

// ---- "acc rt exact:" (round 5, acccpu2): the rewritten parameter buffers worked out again from nothing --------------
// On an exact frame (acc_rt_exact: every 300th, 150 after the gates'), each focus_cb answer (cut and focus views) is
// made again with no memo, no layout entry, no ops cache, no slot keep and no pool: the full scan, the light grid, the
// fog's UV and the box, into a fresh vector. A copy bound is read back from the GPU (one staging buffer, read two or
// more frames later without waiting) and compared byte for byte; the game's own buffer bound is compared with its
// contents as written. Differences are tallied by round 5's phase and by the path that made the answer.
int exact_rewrite(const std::vector<float>& src, std::vector<float>& out, int eye, int toClipAt, int fromSvAt, int rectAt) {
    out.assign(src.begin(), src.end());
    std::vector<uint32_t> screens;
    ScanCounts sc;
    int changed = scan_floats(src, out, eye, toClipAt, fromSvAt, rectAt, screens, sc, false, nullptr);
    LightGrid grid;
    if (patch_light_grid(src, out, eye, grid))
        ++changed;
    if (!cutPhase && fogGrid[0] && fogGrid[1] && focusW && focusH)  // (focus_cb's fog rule, as it is there)
        for (size_t i = 0; i + 16 <= src.size(); i += 4) {
            uint32_t gi[3];
            std::memcpy(gi, &src[i], sizeof(gi));
            if (gi[0] != fogGrid[0] || gi[1] != fogGrid[1] || src[i + 4] != static_cast<float>(fogGrid[0]) ||
                src[i + 5] != static_cast<float>(fogGrid[1]))
                continue;
            const double ux = 1.0 / (8.0 * fogGrid[0]), uy = 1.0 / (8.0 * fogGrid[1]);
            if (std::fabs(src[i + 12] - ux) > 1e-6 * ux || std::fabs(src[i + 13] - uy) > 1e-6 * uy)
                continue;
            out[i + 12] = 1.0f / static_cast<float>(focusW);
            out[i + 13] = 1.0f / static_cast<float>(focusH);
            ++changed;
        }
    if (toClipAt >= 0 || fromSvAt >= 0 || rectAt >= 0) {
        apply_box_matrices(src.data(), out.data(), eye, toClipAt, fromSvAt);
        if (rectAt >= 0)
            set_rect_rule(src.data(), out.data(), rectAt);
        changed += 16;
    }
    return changed;
}

RtExactTally rtExact[4];  // by round 5's phase, [3] outside the A/B

std::vector<std::string> rtExactFirst;  // the session's first 10 that differ

unsigned rtExactPrinted = 0;

// The kind of pass this focus_cb call is for (the per-eye redraw sets it; the cut's draws and dispatches: none)
int passKindNow = -1;

std::string exact_where(int eye, int path, bool refill, unsigned bytes) {
    char t[200];
    std::snprintf(t, sizeof(t), "%s%s%s, eye %d, %u bytes, path %s%s", cutPhase ? "the cut" : "a focus view",
                  passKindNow >= 0 ? ", " : "", passKindNow >= 0 ? kPassKinds[passKindNow] : "", eye, bytes,
                  kCbPathNames[path], refill ? " (a refilled pool buffer)" : "");
    return t;
}

void exact_differ(int slot, int path, bool refill, const std::string& where, const float* want, const float* got, size_t n) {
    RtExactTally& x = rtExact[slot];
    ++x.differ;
    ++x.differByPath[path];
    x.refillDiffer += refill ? 1 : 0;
    if (rtExactFirst.size() >= 10)
        return;
    std::string floats;
    unsigned shown = 0, total = 0;
    for (size_t i = 0; i < n; ++i)
        if (std::memcmp(&want[i], &got[i], 4) != 0) {
            ++total;
            if (shown < 6) {
                char p[96];
                std::snprintf(p, sizeof(p), "%s[%zu] exact %.9g bound %.9g", shown ? ", " : "", i, want[i], got[i]);
                floats += p;
                ++shown;
            }
        }
    char head[64];
    std::snprintf(head, sizeof(head), " (%s): %u floats differ: ", rt::round5_phase_name(slot < 3 ? slot : 2), total);
    rtExactFirst.push_back(where + (slot < 3 ? head : std::string(" (outside the A/B): ") + std::to_string(total) +
                                                          " floats differ: ") +
                           floats);
}

ExactGpu exactGpu;

constexpr UINT kExactStagingBytes = 8u << 20;

void exact_check(ID3D11Buffer* b, ID3D11Buffer* out, int eye) {
    const auto s = shadows.find(b);
    if (s == shadows.end())
        return;
    const std::vector<float>& src = s->second.floats;
    const bool boxEye = eye == 0 || eye == 1;
    const int toClipAt = boxEye && drawBox.toClip == b ? drawBox.toClipAt : -1;
    const int fromSvAt = boxEye && drawBox.fromSv == b ? drawBox.fromSvAt : -1;
    const int rectAt = boxEye && drawBox.rect == b && drawBox.rectAt >= 0 && static_cast<size_t>(drawBox.rectAt) + 6 <= src.size()
                           ? drawBox.rectAt
                           : -1;
    std::vector<float> fresh;
    const bool want = exact_rewrite(src, fresh, eye, toClipAt, fromSvAt, rectAt) > 0;
    const int slot = rt5_slot();
    const int path = cbPathNow;
    RtExactTally& x = rtExact[slot];
    ++x.byPath[path];
    const bool refill = out != b && poolRefilled.count(out) != 0;
    x.refills += refill ? 1 : 0;
    const unsigned bytes = static_cast<unsigned>(src.size() * 4);
    const std::vector<float>& expect = want ? fresh : src;
    if (out == b) {  // the game's own buffer bound: its contents as written
        ++x.compared;
        if (std::memcmp(expect.data(), src.data(), bytes) != 0)
            exact_differ(slot, path, refill, exact_where(eye, path, refill, bytes) + " (bound as the game's; a rewrite was due)",
                         expect.data(), src.data(), src.size());
        return;
    }
    ExactGpu& g = exactGpu;
    if (g.waiting || g.used + ((bytes + 255) & ~255u) > kExactStagingBytes) {
        ++x.notRead;
        return;
    }
    if (!g.staging) {
        const D3D11_BUFFER_DESC sd = {kExactStagingBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (FAILED(device->CreateBuffer(&sd, nullptr, &g.staging))) {
            ++x.notRead;
            return;
        }
    }
    D3D11_BUFFER_DESC od{};
    out->GetDesc(&od);
    if (od.ByteWidth < bytes) {  // (a copy of another size bound: differs whatever its contents)
        ++x.compared;
        exact_differ(slot, path, refill, exact_where(eye, path, refill, bytes) + " (the copy bound is " +
                                             std::to_string(od.ByteWidth) + " bytes)", expect.data(), src.data(), src.size());
        return;
    }
    hooks::Bypass through;
    const D3D11_BOX box = {0, 0, 0, bytes, 1, 1};
    context1->CopySubresourceRegion(g.staging.Get(), 0, g.used, 0, 0, out, 0, &box);
    ExactGpu::Item it;
    it.offset = g.used;
    it.want = expect;
    it.where = exact_where(eye, path, refill, bytes);
    it.slot = slot;
    it.path = path;
    it.refill = refill;
    g.items.push_back(std::move(it));
    g.used += (bytes + 255) & ~255u;
    g.frame = frame.load(std::memory_order_relaxed);
}

// At each frame's end: an exact frame's copies read back once the GPU has them (without waiting; 30 frames at most)
void exact_read_back() {
    ExactGpu& g = exactGpu;
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (!g.waiting) {  // (called at the frame's end: an exact frame's copies are all made)
        if (!g.items.empty()) {
            g.waiting = true;
            g.frame = now;
        }
        return;
    }
    if (now < g.frame + 2)
        return;
    hooks::Bypass through;
    D3D11_MAPPED_SUBRESOURCE m{};
    const HRESULT hr = context1->Map(g.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING && now < g.frame + 30)
        return;
    for (const ExactGpu::Item& it : g.items) {
        RtExactTally& x = rtExact[it.slot];
        if (FAILED(hr)) {
            ++x.notRead;
            continue;
        }
        ++x.compared;
        ++x.gpu;
        const float* got = reinterpret_cast<const float*>(static_cast<const uint8_t*>(m.pData) + it.offset);
        if (std::memcmp(got, it.want.data(), it.want.size() * 4) != 0)
            exact_differ(it.slot, it.path, it.refill, it.where, it.want.data(), got, it.want.size());
    }
    if (SUCCEEDED(hr))
        context1->Unmap(g.staging.Get(), 0);
    g.items.clear();
    g.used = 0;
    g.waiting = false;
}

BoxCensus boxCensus;

void box_census_note(ID3D11Buffer* b, bool rewritten) {
    const auto sh = shadows.find(b);
    if (sh == shadows.end())
        return;
    BoxCensus& c = boxCensus;
    if (c.frame != fs.frame) {
        c.frame = fs.frame;
        ++c.frames;
        c.srcNow.clear();
        c.outNow.clear();
    }
    const std::vector<float>& src = sh->second.floats;
    ++c.calls;
    ++c.byPath[cbPathNow];
    c.rewritten += rewritten ? 1 : 0;
    ++c.sizes[src.size() * 4];
    if (c.srcNow.insert(hash_words(src.data(), src.size() * 4, 0x51)).second)
        ++c.distinctSrc;
    // (cbScratch holds the output on the paths that work it out: ops, layout, worked out)
    if ((cbPathNow == kCbPathOps || cbPathNow == kCbPathLayout || cbPathNow == kCbPathFull) && cbScratch.size() == src.size()) {
        ++c.outHashed;
        if (c.outNow.insert(hash_words(cbScratch.data(), cbScratch.size() * 4, 0x52)).second)
            ++c.distinctOut;
        c.changed.add(src.data(), cbScratch.data(), src.size());
    }
}

ID3D11Buffer* focus_cb(ID3D11Buffer* b, bool& rewritten, int eye, bool eyeLayout, bool eyeParameters) {
    const uint64_t t0 = rt::ticks();
    ID3D11Buffer* out = focus_cb_fast(b, rewritten, eye, eyeLayout, eyeParameters);
    if (b) {  // acccpu3: "acc rt cb by class:"
        ++rtw.cbBy[cbCallerNow][drawClassNow];
        rtw.cbByTicks[cbCallerNow][drawClassNow] += rt::ticks() - t0;
        rtw.cbByRewritten[cbCallerNow][drawClassNow] += rewritten ? 1 : 0;
        if (rtCensusOn && fs.gateDue && drawClassNow == rt::kClassBox36 && cbPathNow != kCbPathNone)
            box_census_note(b, rewritten);
    }
    ++rtw.cbByPath[cbPathNow];
    if (exactFrameNow && b && cbPathNow != kCbPathNone)
        exact_check(b, out ? out : b, eye);
    return out;
}

}  // namespace api_focus_impl

}  // namespace acc
