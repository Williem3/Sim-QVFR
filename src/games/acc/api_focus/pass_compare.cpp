// ACC's API route: the pass comparison of a dump frame (development builds only: Ctrl+Alt+D).

#include "games/acc/api_focus/pass_compare.h"

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <set>
#include <unordered_map>
#include <vector>
#include <utility>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "games/acc/focus_dlaa.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/eye_reissue.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/shader_variants.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

// ---- The pass comparison of a dump frame (development builds only: Ctrl+Alt+D) ---------------------------------------
// RenderDoc can't be used with ACC's DLSS on, so the frame's own passes are compared live instead: after every per-eye
// pass drawn again for a focus view, what it wrote for the focus view against what the game wrote for the eye at the
// same scene points (the gates' comparison), pass by pass, in the log (`acc api focus: dump pass`). The first pass where
// a target's agreement falls is where an artefact comes in: such passes are marked, and for up to 8 of them the three
// panels (focus | eye | where they differ), the pass's inputs and its shaders' disassembly are saved. Nothing without
// the key.

// MVR's census (MV1, acc_api_focus_shaders): the vertex shaders of ACC's two-eye scene draws, how many of them were
// made after the session (their code kept: a twin can be made), each one's code written once to logs\shaders (local
// only: the game's code) for the offline twin tests (sim_qvfr_tests nvapi_stereo_check / dxbc_patch_test <folder>).

struct DumpTarget {
    double agree[2] = {-1, -1};  // as the last pass left it, per eye (-1: not compared yet)
    int id = 0;
};

std::unordered_map<ID3D11Texture2D*, DumpTarget> dumpTargets;  // by the game's texture, for the dump frame

uint64_t dumpTargetsFrame = ~0ull;

unsigned dumpPass = 0, dumpMarked = 0;

void dump_pass(int e, ID3D11View* game, ID3D11View* twin, const char* kind, UINT a, UINT b) {
    if (!dumpNow || !game || !twin || (e != 0 && e != 1) || !eyes[e].valid || !focusW)
        return;
    ComPtr<ID3D11Resource> gr, tr;
    game->GetResource(&gr);
    twin->GetResource(&tr);
    ComPtr<ID3D11Texture2D> gt, tt;
    if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
        return;
    D3D11_TEXTURE2D_DESC d{};
    gt->GetDesc(&d);
    if (*size_class(d.Width, d.Height) != 'E' || !colour_supported(d.Format))
        return;
    if (dumpTargetsFrame != fs.frame) {
        dumpTargetsFrame = fs.frame;
        dumpTargets.clear();
        dumpPass = dumpMarked = 0;
    }
    const unsigned pass = ++dumpPass;
    ++totals.dumpPasses;
    DumpTarget& target = dumpTargets[gt.Get()];
    if (!target.id)
        target.id = static_cast<int>(dumpTargets.size());
    const D3D11_BOX focusBox = {static_cast<UINT>(focus_x0(e)), 0, 0, static_cast<UINT>(focus_x0(e) + focusW),
                                static_cast<UINT>(focusH), 1};
    const D3D11_BOX box = eye_box(e, gt.Get());
    Readback focusR, eyeR;
    if (!read_back(tt.Get(), &focusBox, focusR) || !read_back(gt.Get(), &box, eyeR)) {
        simqvfr::logf("acc api focus: dump pass %u (%s %u %u) eye %d target %d (format %d): not read back", pass, kind, a, b, e,
                      target.id, static_cast<int>(d.Format));
        return;
    }
    const auto close = [](const float (&p)[4], const float (&q)[4]) {
        for (int c = 0; c < 3; ++c)
            if (!(std::fabs(p[c] - q[c]) <= 0.03f + 0.05f * std::max(std::fabs(p[c]), std::fabs(q[c]))))
                return false;
        return true;
    };
    // Points 4 pixels apart, and blocks of an eighth of the view: the block that differs most says where to look.
    constexpr int kBlocks = 8;
    uint64_t n = 0, agree = 0, blockN[kBlocks][kBlocks] = {}, blockBad[kBlocks][kBlocks] = {};
    double sumF = 0, sumE = 0;
    for (int y = 2; y < focusH - 2; y += 4)
        for (int x = 2; x < focusW - 2; x += 4) {
            int ex, ey;
            eye_texel(e, x, y, ex, ey);
            float cf[4], ce[4];
            if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                continue;
            const bool same = close(cf, ce);
            ++n;
            agree += same ? 1 : 0;
            sumF += cf[0] + cf[1] + cf[2];
            sumE += ce[0] + ce[1] + ce[2];
            const int bx = std::min(kBlocks - 1, x * kBlocks / focusW), by = std::min(kBlocks - 1, y * kBlocks / focusH);
            ++blockN[by][bx];
            blockBad[by][bx] += same ? 0 : 1;
        }
    if (!n)
        return;
    const double share = static_cast<double>(agree) / static_cast<double>(n);
    int wx = 0, wy = 0;
    double worst = 0;
    for (int by = 0; by < kBlocks; ++by)
        for (int bx = 0; bx < kBlocks; ++bx) {
            const double bad = blockN[by][bx] ? static_cast<double>(blockBad[by][bx]) / static_cast<double>(blockN[by][bx]) : 0;
            if (bad > worst) {
                worst = bad;
                wx = bx;
                wy = by;
            }
        }
    const double before = target.agree[e];
    // Marked: the target's agreement fell by 2 points or more in this pass, or its first pass left it under 97%.
    const bool marked = before < 0 ? share < 0.97 : share < before - 0.02;
    target.agree[e] = share;
    char was[48] = "its first pass";
    if (before >= 0)
        std::snprintf(was, sizeof(was), "was %.2f%%", before * 100);
    simqvfr::logf("acc api focus: dump pass %u (%s %u %u) eye %d target %d (format %d): %.2f%% of points agree (%s); mean focus "
                  "| eye %.4f | %.4f; the block that differs most %d,%d of %dx%d (%.0f%% of its points)%s",
                  pass, kind, a, b, e, target.id, static_cast<int>(d.Format), share * 100, was, sumF / static_cast<double>(n),
                  sumE / static_cast<double>(n), wx, wy, kBlocks, kBlocks, worst * 100, marked ? "  <-- MARKED" : "");
    // (images also of the resampled passes that differ at all: 2026-11-27, the reflections' filtered image under the
    // reflection pass, 98% overall but the place that matters unseen)
    if (!marked && !(kind[0] == 'r' && share < 0.995))
        return;
    if (marked)
        ++totals.dumpPassesMarked;
    if (dumpMarked++ >= 40)
        return;
    const std::wstring name = L"acc-dump-" + std::to_wstring(dumpFrame) + L"-pass" + std::to_wstring(pass) + L"-eye" +
                              std::to_wstring(e);
    char what[96];
    std::snprintf(what, sizeof(what), "dump pass %u eye %d target %d", pass, e, target.id);
    save_panels(name + L".png", what, share, [&](int x, int y, uint8_t (&px)[3][3]) {
        int ex, ey;
        eye_texel(e, x, y, ex, ey);
        float cf[4] = {}, ce[4] = {};
        colour_at(focusR, focus_x0(e) + x, y, cf);
        colour_at(eyeR, ex, ey, ce);
        for (int c = 0; c < 3; ++c) {
            px[0][c] = tone(cf[c]);
            px[1][c] = tone(ce[c]);
        }
        if (close(cf, ce)) {
            const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
            px[2][0] = px[2][1] = px[2][2] = g;
        } else {
            px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
        }
    }, true);
    // The pass's inputs as the game bound them (its state is back by now), and its shaders.
    const bool compute = kind[0] == 'c';
    ID3D11ShaderResourceView* srvs[16] = {};
    if (compute)
        context1->CSGetShaderResources(0, 16, srvs);
    else
        context1->PSGetShaderResources(0, 16, srvs);
    std::string inputs;
    for (int i = 0; i < 16; ++i)
        if (srvs[i]) {
            std::string one;
            describe_resource(srvs[i], one);
            inputs += " t" + std::to_string(i) + " " + one + ";";
            srvs[i]->Release();
        }
    simqvfr::logf("acc api focus: dump pass %u inputs:%s", pass, inputs.empty() ? " none" : inputs.c_str());
    if (!compute)
        dump_bound_shaders(context1.Get(), name.c_str());
}

void stage_gate() {
    int compared = 0;
    double worst = 1;
    for (size_t t = 0; t < stageTargets.size(); ++t) {
        const StageTarget& st = stageTargets[t];
        D3D11_TEXTURE2D_DESC d{};
        st.eye->GetDesc(&d);
        Readback focusR;
        if (!colour_supported(d.Format) || !read_back(st.twin.Get(), nullptr, focusR))
            continue;
        ++compared;
        double agreeEye[2] = {0, 0}, meanF[2] = {0, 0}, meanE[2] = {0, 0};
        for (int e = 0; e < 2; ++e) {
            if (!eyes[e].valid)
                continue;
            const D3D11_BOX box = eye_box(e, st.eye.Get());
            Readback eyeR;
            if (!read_back(st.eye.Get(), &box, eyeR))
                continue;
            const auto close = [](const float (&a)[4], const float (&b)[4]) {
                for (int c = 0; c < 3; ++c)
                    if (!(std::fabs(a[c] - b[c]) <= 0.03f + 0.05f * std::max(std::fabs(a[c]), std::fabs(b[c]))))
                        return false;
                return true;
            };
            uint64_t n = 0, agree = 0;
            double sumF = 0, sumE = 0;
            for (int y = 2; y < focusH - 2; y += 4)
                for (int x = 2; x < focusW - 2; x += 4) {
                    int ex, ey;
                    eye_texel(e, x, y, ex, ey);
                    float cf[4], ce[4];
                    if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                        continue;
                    ++n;
                    agree += close(cf, ce) ? 1 : 0;
                    sumF += cf[0] + cf[1] + cf[2];
                    sumE += ce[0] + ce[1] + ce[2];
                }
            agreeEye[e] = n ? static_cast<double>(agree) / n : 0;
            meanF[e] = n ? sumF / n : 0;
            meanE[e] = n ? sumE / n : 0;
            worst = std::min(worst, agreeEye[e]);
            int& images = stageImages[static_cast<int>(d.Format) * 2 + e];
            if (agreeEye[e] < 0.95 && images < (gatesTaken >= 4 ? 4 : 2)) {  // the first gates are often the garage's
                ++images;
                char what[80];
                std::snprintf(what, sizeof(what), "stage gate %u target %zu (format %d) eye %d", gatesTaken, t,
                              static_cast<int>(d.Format), e);
                save_panels(L"acc-focus-stage-gate" + std::to_wstring(gatesTaken) + L"-f" +
                                std::to_wstring(static_cast<int>(d.Format)) + L"-" + std::to_wstring(t) + L"-eye" +
                                std::to_wstring(e) + L".png",
                            what, agreeEye[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                                int ex, ey;
                                eye_texel(e, x, y, ex, ey);
                                float cf[4] = {}, ce[4] = {};
                                colour_at(focusR, focus_x0(e) + x, y, cf);
                                colour_at(eyeR, ex, ey, ce);
                                for (int c = 0; c < 3; ++c) {
                                    px[0][c] = tone(cf[c]);
                                    px[1][c] = tone(ce[c]);
                                }
                                if (close(cf, ce)) {
                                    const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                    px[2][0] = px[2][1] = px[2][2] = g;
                                } else {
                                    px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                                }
                            });
            }
        }
        simqvfr::logf("acc api focus: stage gate %u frame %llu target %zu (format %d, %u per-eye passes drawn again into it, "
                      "the last %s): %.2f%% / %.2f%% of points agree (eye 0 / eye 1, within 0.03 + 5%%); mean focus | eye "
                      "%.4f | %.4f and %.4f | %.4f",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), t, static_cast<int>(d.Format), st.writes, st.last,
                      agreeEye[0] * 100, agreeEye[1] * 100, meanF[0], meanE[0], meanF[1], meanE[1]);
    }
    totals.stageTargets = compared;
    totals.lastStageWorst = worst;
}

int lightImages[2] = {0, 0}, flipImages[2] = {0, 0};

unsigned lightSkips = 0, lightCropsTaken = 0;

void light_gate() {
    fs.lightDone = true;
    trail_flush();  // (acc_rt_light_trail: the frame's last lighting pass measured, the frame's verdict)
    static unsigned refreshLogged = 0;
    if (const int found = twins_refresh(); found && refreshLogged++ < 3)
        simqvfr::logf("acc api focus: light gate frame %llu: %d booked target(s) got their twin at the gate (made after "
                      "the base pass was booked: MVR)", static_cast<unsigned long long>(fs.frame), found);
    stage_gate();
    // (2026-12-03 run: 6 gate frames reached here and none measured: with MVR the base pass is drawn two-eye and the
    // targets were booked only by the per-eye base redraw, which MVR leaves out; now booked by the MVR draw too)
    if (!eyeTargets[0] || !twinTargets[0]) {
        if (lightSkips < 6 || lightSkips % 20 == 0)
            simqvfr::logf("acc api focus: light gate frame %llu skipped: %s (%u skipped so far)",
                          static_cast<unsigned long long>(fs.frame),
                          !eyeTargets[0] ? "no scene colour booked for this gate frame (the base pass's target 0)"
                                         : "the scene colour has no twin",
                          lightSkips + 1);
        ++lightSkips;
        return;
    }
    ++totals.lightGates;
    if (!fs.depthCounted)
        ++rtGates[rt5_slot()].lightNoDepth;
    D3D11_TEXTURE2D_DESC d{};
    eyeTargets[0]->GetDesc(&d);
    Readback focusR;
    if (!colour_supported(d.Format) || !read_back(twinTargets[0].Get(), nullptr, focusR))
        return;
    double agreeEye[2] = {0, 0}, ratioEye[2] = {0, 0}, blockEye[2] = {0, 0};
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        const D3D11_BOX box = eye_box(e, eyeTargets[0].Get());
        Readback eyeR;
        if (!read_back(eyeTargets[0].Get(), &box, eyeR))
            continue;
        // acccpu3: each point's depth band from the eye's depth (cockpit, track, scenery, sky), the focus/eye colour per
        // band and channel (rt::BandSums)
        Readback depthR;
        const bool haveDepth = eyeDepth && read_depth_box(eyeDepth.Get(), eye_box(e, eyeDepth.Get()), depthR);
        const double nearCm = eyes[e].proj[14];
        rt::BandSums bands;
        const auto close = [](const float (&a)[4], const float (&b)[4]) {
            for (int c = 0; c < 3; ++c) {
                const float x = a[c], y = b[c];
                if (!(std::fabs(x - y) <= 0.03f + 0.05f * std::max(std::fabs(x), std::fabs(y))))
                    return false;
            }
            return true;
        };
        uint64_t n = 0, agree = 0;
        double sumF = 0, sumE = 0;
        // The same over 32x32-pixel blocks' means: point samples differ by sampling alone (150% density, jitter,
        // fine detail), a lighting difference stays in the means.
        constexpr int kBlock = 32;
        const int bw = (focusW + kBlock - 1) / kBlock, bh = (focusH + kBlock - 1) / kBlock;
        std::vector<float> blockF(static_cast<size_t>(bw) * bh * 3, 0.0f), blockE(blockF.size(), 0.0f);
        std::vector<int> blockN(static_cast<size_t>(bw) * bh, 0);
        // The flip check (contact shadows, 2026-11-16): on the old views4 path the box showed regions lit in one view and
        // shadowed in the other (a sunlit strip on the dash shadowed inside the box, lit just outside) that the 32-pixel
        // means passed. 16-pixel blocks' brightness, a block flipped where one view's is over twice the other's, and the
        // largest connected region of flipped blocks one way: a shadow edge a pixel off makes thin lines, a flip areas.
        constexpr int kFlipBlock = 16;
        const int fbw = (focusW + kFlipBlock - 1) / kFlipBlock, fbh = (focusH + kFlipBlock - 1) / kFlipBlock;
        std::vector<float> flipF(static_cast<size_t>(fbw) * fbh, 0.0f), flipE(flipF.size(), 0.0f);
        std::vector<int> flipN(flipF.size(), 0);
        for (int y = 2; y < focusH - 2; y += 4)
            for (int x = 2; x < focusW - 2; x += 4) {
                int ex, ey;
                eye_texel(e, x, y, ex, ey);
                float cf[4], ce[4];
                if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                    continue;
                ++n;
                agree += close(cf, ce) ? 1 : 0;
                sumF += cf[0] + cf[1] + cf[2];
                sumE += ce[0] + ce[1] + ce[2];
                if (float de = 0; haveDepth && depth_at(depthR, ex, ey, de))
                    bands.add(rt::depth_band(de, nearCm), cf, ce);
                const size_t fb = static_cast<size_t>(y / kFlipBlock) * fbw + x / kFlipBlock;
                flipF[fb] += cf[0] + cf[1] + cf[2];
                flipE[fb] += ce[0] + ce[1] + ce[2];
                ++flipN[fb];
                const size_t b = static_cast<size_t>(y / kBlock) * bw + x / kBlock;
                ++blockN[b];
                for (int c = 0; c < 3; ++c) {
                    blockF[b * 3 + c] += cf[c];
                    blockE[b * 3 + c] += ce[c];
                }
            }
        uint64_t blocks = 0, blocksAgree = 0;
        size_t worst = 0;
        float worstBy = -1, worstF = 0, worstE = 0;
        double capF = 0, capE = 0;  // the brightness with each block's mean capped at 3 (what tone mapping keeps)
        for (size_t b = 0; b < blockN.size(); ++b)
            if (blockN[b]) {
                float mf[4] = {}, me[4] = {};
                for (int c = 0; c < 3; ++c) {
                    mf[c] = blockF[b * 3 + c] / blockN[b];
                    me[c] = blockE[b * 3 + c] / blockN[b];
                }
                ++blocks;
                blocksAgree += close(mf, me) ? 1 : 0;
                const float sf = mf[0] + mf[1] + mf[2], se = me[0] + me[1] + me[2];
                capF += std::min(sf, 3.0f);
                capE += std::min(se, 3.0f);
                if (std::fabs(sf - se) > worstBy)
                    worstBy = std::fabs(sf - se), worst = b, worstF = sf, worstE = se;
            }
        if (gatesTaken <= 4)
            simqvfr::logf("acc api focus: light gate %u eye %d: the block that differs most at %d,%d (of %dx%d blocks): focus %.3f, "
                          "eye %.3f (r+g+b); the brightness with block means capped at 3: focus/eye %.3f",
                          gatesTaken, e, static_cast<int>(worst % bw), static_cast<int>(worst / bw), bw, bh, worstF, worstE,
                          capE > 0 ? capF / capE : 0);
        {  // the flip check's verdict
            std::vector<int8_t> flip(flipF.size(), 0);  // -1: the focus view darker, 1: brighter
            int lit = 0, darker = 0, brighter = 0;
            for (size_t b = 0; b < flip.size(); ++b) {
                if (flipN[b] < 4)
                    continue;
                const float f = flipF[b] / flipN[b], v = flipE[b] / flipN[b];
                if (std::max(f, v) < 0.06f)  // dark in both: no light to lose
                    continue;
                ++lit;
                if (std::fabs(f - v) > 0.09f && (f > 2 * v || v > 2 * f)) {
                    flip[b] = f > v ? 1 : -1;
                    ++(f > v ? brighter : darker);
                }
            }
            int largest = 0, largestAt = -1, largestSign = 0;
            std::vector<uint8_t> seen(flip.size(), 0);
            std::vector<int> stack;
            for (size_t b0 = 0; b0 < flip.size(); ++b0) {
                if (!flip[b0] || seen[b0])
                    continue;
                int size = 0;
                stack.assign(1, static_cast<int>(b0));
                seen[b0] = 1;
                while (!stack.empty()) {
                    const int b = stack.back();
                    stack.pop_back();
                    ++size;
                    const int bx = b % fbw, by = b / fbw;
                    const int next[4][2] = {{bx - 1, by}, {bx + 1, by}, {bx, by - 1}, {bx, by + 1}};
                    for (const auto& q : next) {
                        if (q[0] < 0 || q[1] < 0 || q[0] >= fbw || q[1] >= fbh)
                            continue;
                        const int nb = q[1] * fbw + q[0];
                        if (!seen[nb] && flip[nb] == flip[b0]) {
                            seen[nb] = 1;
                            stack.push_back(nb);
                        }
                    }
                }
                if (size > largest)
                    largest = size, largestAt = static_cast<int>(b0), largestSign = flip[b0];
            }
            totals.lastFlipLargest[e] = largest;
            totals.lastFlipShare[e] = lit ? static_cast<double>(darker + brighter) / lit : 0;
            simqvfr::logf("acc api focus: flip check %u eye %d: %d of %d lit 16-pixel blocks lit in one view and dark in the "
                          "other (over 2x: the focus view darker in %d, brighter in %d); the largest region %d blocks%s%s",
                          gatesTaken, e, darker + brighter, lit, darker, brighter, largest,
                          largestAt < 0 ? "" : largestSign < 0 ? ", the focus view darker, from block " : ", the focus view brighter, from block ",
                          largestAt < 0 ? "" : (std::to_string(largestAt % fbw) + "," + std::to_string(largestAt / fbw) + " of " +
                                                std::to_string(fbw) + "x" + std::to_string(fbh)).c_str());
            if (largest >= 6 && flipImages[e] < 3) {  // where: the two views and the flipped blocks
                ++flipImages[e];
                char what[80];
                std::snprintf(what, sizeof(what), "flip check %u eye %d", gatesTaken, e);
                save_panels(L"acc-focus-flip-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what,
                            totals.lastFlipShare[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                                int ex, ey;
                                eye_texel(e, x, y, ex, ey);
                                float cf[4] = {}, ce[4] = {};
                                colour_at(focusR, focus_x0(e) + x, y, cf);
                                colour_at(eyeR, ex, ey, ce);
                                for (int c = 0; c < 3; ++c) {
                                    px[0][c] = tone(cf[c]);
                                    px[1][c] = tone(ce[c]);
                                }
                                const int8_t fl = flip[static_cast<size_t>(y / kFlipBlock) * fbw + x / kFlipBlock];
                                const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                px[2][0] = fl < 0 ? 40 : fl > 0 ? 255 : g;   // the focus view darker: blue, brighter: yellow
                                px[2][1] = fl < 0 ? 90 : fl > 0 ? 220 : g;
                                px[2][2] = fl < 0 ? 255 : fl > 0 ? 0 : g;
                            });
            }
        }
        blockEye[e] = blocks ? static_cast<double>(blocksAgree) / blocks : 0;
        agreeEye[e] = n ? static_cast<double>(agree) / n : 0;
        ratioEye[e] = sumE > 0 ? sumF / sumE : 0;
        totals.lastLightAgree[e] = agreeEye[e];
        totals.lastLightRatio[e] = ratioEye[e];
        {  // acccpu3: by depth band and channel; a band more than 3% off logged on its own ("OFF BY")
            RtGateTally& tally = rtGates[rt5_slot()];
            tally.light.add(bands);
            std::string line;
            for (int bd = 0; bd < rt::kBandCount; ++bd) {
                char part[120];
                std::snprintf(part, sizeof(part), "%s%s %.3f/%.3f/%.3f (%llu)", bd ? ", " : "", rt::depth_band_name(bd),
                              bands.ratio(bd, 0), bands.ratio(bd, 1), bands.ratio(bd, 2),
                              static_cast<unsigned long long>(bands.n[bd]));
                line += part;
            }
            simqvfr::logf("acc api focus: light gate %u eye %d by depth band (focus/eye r/g/b, points; near < 1.5 m, mid < "
                          "30 m, far, sky%s): %s", gatesTaken, e, haveDepth ? "" : "; NO eye depth read: no bands",
                          line.c_str());
            for (int bd = 0; bd < rt::kBandCount; ++bd) {
                int ch = -1;
                const double off = bands.worst_off(bd, &ch);
                if (bands.n[bd] >= 16 && std::fabs(off) > 0.03)
                    simqvfr::logf("acc rt light gates: gate %u frame %llu eye %d (%s): %s OFF BY %+.1f%% (%s; r/g/b %.3f/%.3f/%.3f "
                                  "over %llu points)",
                                  gatesTaken, static_cast<unsigned long long>(fs.frame), e,
                                  rt5PhaseNow >= 0 && rt5PhaseNow < 3 ? rt::round5_phase_name(rt5PhaseNow) : "outside the A/B",
                                  rt::depth_band_name(bd), off * 100, ch == 0 ? "red" : ch == 1 ? "green" : "blue",
                                  bands.ratio(bd, 0), bands.ratio(bd, 1), bands.ratio(bd, 2),
                                  static_cast<unsigned long long>(bands.n[bd]));
            }
        }
        if (rtLightCrops > 0 && lightCropsTaken < static_cast<unsigned>(rtLightCrops) &&
            (totals.lightGates - 1) % static_cast<unsigned>(rtLightCropEvery) == 0) {  // acc_rt_light_crops, _crop_every
            ++lightCropsTaken;
            char what[96];
            std::snprintf(what, sizeof(what), "light crop: gate %u eye %d (%s)", gatesTaken, e,
                          rt5PhaseNow >= 0 && rt5PhaseNow < 3 ? rt::round5_phase_name(rt5PhaseNow) : "outside the A/B");
            std::string slug = rt5PhaseNow >= 0 && rt5PhaseNow < 3 ? rt::round5_phase_name(rt5PhaseNow) : "no-ab";
            for (char& c : slug)
                c = std::isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '-';
            // focus | the eye at the same points, at the focus view's size (the lit scene colour, before post) | the
            // brightness ratio (grey 1:1, the focus brighter: yellow, darker: blue, by 32-pixel block)
            wchar_t cropNo[8];  // (acccpu3c: numbered by the crops taken, not the stage's gate: acccpu3b's overwrote 8 of 12)
            swprintf_s(cropNo, L"%03u", lightCropsTaken);
            save_panels(L"acc-light-crop-" + std::wstring(cropNo) + L"-gate" + std::to_wstring(gatesTaken) + L"-eye" +
                            std::to_wstring(e) + L"-" +
                            std::wstring(slug.begin(), slug.end()) + L".png",
                        what, agreeEye[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            float cf[4] = {}, ce[4] = {};
                            colour_at(focusR, focus_x0(e) + x, y, cf);
                            colour_at(eyeR, ex, ey, ce);
                            for (int c = 0; c < 3; ++c) {
                                px[0][c] = tone(cf[c]);
                                px[1][c] = tone(ce[c]);
                            }
                            const size_t b = static_cast<size_t>(y / kBlock) * bw + x / kBlock;
                            float sf = 0, se = 0;
                            for (int c = 0; c < 3; ++c) {
                                sf += blockN[b] ? blockF[b * 3 + c] / blockN[b] : 0;
                                se += blockN[b] ? blockE[b * 3 + c] / blockN[b] : 0;
                            }
                            const double r = se > 1e-4f ? sf / se : 1;
                            const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9 + 60);
                            const double k = std::clamp(std::fabs(r - 1) * 10, 0.0, 1.0);  // full colour at 10% off
                            const uint8_t hi[3] = {static_cast<uint8_t>(r > 1 ? 255 : 40), static_cast<uint8_t>(r > 1 ? 220 : 90),
                                                   static_cast<uint8_t>(r > 1 ? 0 : 255)};
                            for (int c = 0; c < 3; ++c)
                                px[2][c] = static_cast<uint8_t>(g + (hi[c] - g) * k);
                        },
                        true,
                        "focus | the eye at the same points, the same scale | per 32-pixel block focus/eye brightness: grey "
                        "equal, yellow the focus brighter, blue darker, full colour at 10%");
        }
        if (agreeEye[e] < 0.95 && lightImages[e] < (gatesTaken >= 4 ? 4 : 2)) {
            ++lightImages[e];
            char what[80];
            std::snprintf(what, sizeof(what), "light gate %u eye %d", gatesTaken, e);
            save_panels(L"acc-focus-light-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what,
                        agreeEye[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            float cf[4] = {}, ce[4] = {};
                            colour_at(focusR, focus_x0(e) + x, y, cf);
                            colour_at(eyeR, ex, ey, ce);
                            for (int c = 0; c < 3; ++c) {
                                px[0][c] = tone(cf[c]);
                                px[1][c] = tone(ce[c]);
                            }
                            if (close(cf, ce)) {
                                const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                px[2][0] = px[2][1] = px[2][2] = g;
                            } else {
                                px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                            }
                        });
        }
    }
    simqvfr::logf("acc api focus: light gate %u frame %llu (scene colour, format %d, after %llu per-eye draws and %llu "
                  "dispatches drawn again, %llu of them the HZB's): %.2f%% / %.2f%% of points agree (eye 0 / eye 1, within 0.03 + 5%%); focus/eye "
                  "brightness %.3f / %.3f; 32-pixel block means agree %.2f%% / %.2f%%",
                  gatesTaken, static_cast<unsigned long long>(fs.frame), static_cast<int>(d.Format),
                  static_cast<unsigned long long>(fs.eyeDraws), static_cast<unsigned long long>(fs.eyeDispatches),
                  static_cast<unsigned long long>(fs.hzbDispatches), agreeEye[0] * 100, agreeEye[1] * 100, ratioEye[0], ratioEye[1],
                  blockEye[0] * 100, blockEye[1] * 100);
    for (int e = 0; e < 2; ++e)
        rt_gate_note(3, agreeEye[e], ratioEye[e]);
}

// Output resolution: a target or UAV taller than the eye pair's (DLSS's 5190x4168): the per-eye passes are over.
bool past_scene(ID3D11View* v) { return scene_end_rule(v) != pc::kSceneNotEnded; }

int scene_end_rule(ID3D11View* v) {
    if (acc_dlss_now())  // ACC's DLSS has run this frame (at DLAA its output is no taller than the eyes)
        return pc::scene_end(true, false, 0, eyeBuffer[1]);
    if (!v)
        return pc::kSceneNotEnded;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    if (!r || FAILED(r.As(&t)))
        return pc::kSceneNotEnded;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    return pc::scene_end(false, true, d.Height, eyeBuffer[1]);
}

// R1 step 5: at the scene's end (the first pass at output resolution), each focus view's lit scene colour through
// DLAA with its own history (focus_dlaa.h), from this frame's twins and focus Views. Log only so far: the output
// stays in its own texture.
// A format's typeless family (copies need the same one).
int typeless_family(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
            return 1;
        case DXGI_FORMAT_R11G11B10_FLOAT: return 2;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return 3;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 4;
        default: return 100 + static_cast<int>(f);
    }
}

unsigned dlssTwinLogged = 0;

// The game's local video memory as the adapter counts it (this process): budget and use, MB.
void log_vram(const char* when) {
    static ComPtr<IDXGIAdapter3> adapter;
    static bool tried = false;
    if (!tried && device) {
        tried = true;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> a;
        if (SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&a)))
            a.As(&adapter);
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m)))
        return;
    simqvfr::logf("acc api focus: video memory %s: %llu MB used of a %llu MB budget (twins: %zu textures)", when,
                  static_cast<unsigned long long>(m.CurrentUsage >> 20), static_cast<unsigned long long>(m.Budget >> 20),
                  twinTextures.size());
}

uint64_t dlaaCopiedSeq = 0;  // ACC's last DLSS evaluation whose output twin got its focus view's DLAA image

unsigned toneProbeLogs = 0;

// Periphery DLAA: ACC evaluates DLSS once per eye (its colour subrect at 0 or at the right eye's x), each into a texture
// of its own from a pool (2026-11-24 12:04: the textures change from frame to frame), and its post chain reads that
// texture, drawn again from its twin: each new evaluation's output twin takes its eye's focus DLAA image, once our
// DLAA has run this frame. Called from the observers (the evaluation itself is inside NGX).
void copy_dlaa_into_outputs(ID3D11DeviceContext* context) {
    if (!fs.dlaaDone || !acc_output_eye_size() || outW != focusW || outH != focusH)
        return;
    const uint64_t seq = periphery_dlaa_sequence();
    if (seq == dlaaCopiedSeq)
        return;
    PeripheryDlaaEval two[2];
    periphery_dlaa_last_two(two);
    for (const PeripheryDlaaEval& ev : two) {
        if (!ev.sequence || ev.sequence <= dlaaCopiedSeq || ev.sequence <= accEvalSeen)
            continue;  // copied already, or of an earlier frame
        const int e = ev.colourBase[0] > 0 ? 1 : 0;
        ID3D11Texture2D* out = focus_dlaa_output(e);
        ID3D11Texture2D* twin = twin_texture(static_cast<ID3D11Resource*>(ev.output));
        if (!out || !twin)
            continue;
        D3D11_TEXTURE2D_DESC td{}, od{};
        twin->GetDesc(&td);
        out->GetDesc(&od);
        if (typeless_family(od.Format) != typeless_family(td.Format)) {
            ++totals.dlssTwinRefused;  // (phase 8: per window in the ledger)
            // Always logged once per pair of formats a session (accset4-6: a shared counter capped it and the refusal
            // that blackened the focus views at Effects below Epic went unlogged for two runs)
            static std::set<std::pair<int, int>> refusedPairs;
            if (refusedPairs.insert({static_cast<int>(td.Format), static_cast<int>(od.Format)}).second)
                simqvfr::logf("acc api focus: ACC's DLSS output twin (format %d) can't take the focus DLAA image (format %d): "
                              "the focus views read an image never written (acc_dlaa_output_format=%d)",
                              static_cast<int>(td.Format), static_cast<int>(od.Format),
                              fixDlaaOutFormat.load(std::memory_order_relaxed) ? 1 : 0);
            continue;
        }
        // Where in the twin: each evaluation writes its own texture at its output corner (0,0 for both eyes, 12:04), and
        // the right eye's tone pass reads its texture there, at the left slot (12:13: the right focus view's final image
        // a stale picture while its slot alone was filled). Both slots take it: the pass's own UV decides which it reads.
        const D3D11_BOX box = {0, 0, 0, static_cast<UINT>(focusW), static_cast<UINT>(focusH), 1};
        if (two[0].output == two[1].output)  // one texture for both eyes: each its own slot
            simqvfr::copy_region(context, twin, 0, static_cast<UINT>(focus_x0(e)), 0, 0, out, 0, &box, "api_focus.cpp:6803");
        else
            for (int slot = 0; slot < 2; ++slot)
                simqvfr::copy_region(context, twin, 0, static_cast<UINT>(focus_x0(slot)), 0, 0, out, 0, &box, "api_focus.cpp:6806");
        if (dlssTwinLogged < 4) {
            ++dlssTwinLogged;
            simqvfr::logf("acc api focus: periphery DLAA: eye %d's DLSS evaluation %llu (colour subrect at %u) wrote %p "
                          "%ux%u; its twin %ux%u holds the focus view's DLAA image for the post chain drawn again",
                          e, static_cast<unsigned long long>(ev.sequence), ev.colourBase[0], ev.output, ev.outputSize[0],
                          ev.outputSize[1], td.Width, td.Height);
        }
    }
    dlaaCopiedSeq = seq;
}

void run_focus_dlaa(ID3D11DeviceContext* context) {
    flush_batch(4);
    fs.dlaaDone = true;
    if (!config.dlaa || !frameColourTwin || !twinDepth || !focusW || ab_skips(3))
        return;
    FocusDlaaFrame f;
    f.colour = frameColourTwin.Get();
    f.depth = twinDepth.Get();
    f.velocity = frameVelocityTwin.Get();
    f.width = static_cast<unsigned>(focusW);
    f.height = static_cast<unsigned>(focusH);
    f.outWidth = static_cast<unsigned>(outW);
    f.outHeight = static_cast<unsigned>(outH);
    f.preset = focusPreset;
    f.evaluate = config.dlaaEvaluate;
    if (fixDlaaOutFormat.load(std::memory_order_relaxed)) {  // (acc_dlaa_output_format: ACC's DLSS output twin's format)
        PeripheryDlaaEval two[2];
        periphery_dlaa_last_two(two);
        if (two[0].sequence && two[0].output) {  // (ACC's own output: its twin is made in its format)
            ComPtr<ID3D11Texture2D> t;
            if (SUCCEEDED(static_cast<ID3D11Resource*>(two[0].output)->QueryInterface(IID_PPV_ARGS(&t)))) {
                D3D11_TEXTURE2D_DESC td{};
                t->GetDesc(&td);
                f.outFormat = td.Format;
            }
        }
    }
    f.reset = abResetDlaa;
    abResetDlaa = false;
    for (int e = 0; e < 2; ++e) {
        const EyeFocus& ef = eyes[e];
        if (!ef.valid || ef.focusViewFrame != fs.frame)
            continue;
        f.views[e].valid = true;
        f.views[e].x = static_cast<unsigned>(focus_x0(e));
        std::memcpy(f.views[e].clipToPrevClip, ef.focusClipToPrevClip, sizeof(ef.focusClipToPrevClip));
        std::memcpy(f.views[e].jitter, ef.focusJitter, sizeof(ef.focusJitter));
    }
    const double t0 = qpc_ms();
    simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, kGpuDlaa);
    if (focus_dlaa_run(device.Get(), context, f)) {
        ++totals.dlaaRuns;
        ++windowDlaaRuns;
        enter_post_phase();  // ACC's post chain at the shown size from here (modes below DLAA)
        copy_dlaa_into_outputs(context);
        // Periphery DLAA: ACC's post chain reads its DLSS output at the eyes' size and is drawn again from the twins, so
        // that output's twin takes each focus view's DLAA image (NGX's own writes to it aren't draws we see).
        if (false) {
            // (replaced by copy_dlaa_into_outputs, after each of ACC's evaluations) Each eye's own evaluation's output (the right eye's subrect at x > 0 of the same texture, or a texture of
            // its own; the right focus view showed bloom alone when only the last output's twin was filled, 11:58).
            PeripheryDlaaEval two[2];
            periphery_dlaa_last_two(two);
            for (int k = 0; k < 2; ++k) {
                const PeripheryDlaaEval& ev = two[k];
                if (!ev.sequence)
                    continue;
                const bool shared = two[0].output == two[1].output;
                const int eyeOf = shared ? (ev.outBase[0] > 0 ? 1 : 0) : k;
                ID3D11Texture2D* twin = twin_texture(static_cast<ID3D11Resource*>(ev.output));
                if (!twin)
                    continue;
                D3D11_TEXTURE2D_DESC td{};
                twin->GetDesc(&td);
                for (int e = 0; e < 2; ++e)
                    if (ID3D11Texture2D* out = shared || e == eyeOf ? focus_dlaa_output(e) : nullptr) {
                        D3D11_TEXTURE2D_DESC od{};
                        out->GetDesc(&od);
                        const D3D11_BOX box = {0, 0, 0, static_cast<UINT>(focusW), static_cast<UINT>(focusH), 1};
                        if (od.Format == td.Format || typeless_family(od.Format) == typeless_family(td.Format))
                            simqvfr::copy_region(context, twin, 0, static_cast<UINT>(focus_x0(e)), 0, 0, out, 0, &box, "api_focus.cpp:6874");
                        else if (dlssTwinLogged++ < 2)
                            simqvfr::logf("acc api focus: ACC's DLSS output twin (format %d) can't take the focus DLAA "
                                          "image (format %d)", static_cast<int>(td.Format), static_cast<int>(od.Format));
                    }
                if (dlssTwinLogged < 2) {
                    ++dlssTwinLogged;
                    simqvfr::logf("acc api focus: periphery DLAA: ACC's DLSS output %p %ux%u (at %u,%u; %s) is the eyes' size; "
                                  "its post chain drawn again for the focus views from a twin %ux%u holding %s",
                                  ev.output, ev.outputSize[0], ev.outputSize[1], ev.outBase[0], ev.outBase[1],
                                  shared ? "both eyes in one texture" : "a texture per eye", td.Width, td.Height,
                                  shared ? "both focus views' DLAA images" : (eyeOf ? "the right focus view's DLAA image"
                                                                                     : "the left focus view's DLAA image"));
                }
                if (shared)
                    break;  // both copied into the one twin
            }
        }
    }
    if (dumpNow) {  // what DLAA took and gave (development builds: Ctrl+Alt+D)
        dump_texture(frameColourTwin.Get(), "focus-colour");
        dump_texture(twinDepth.Get(), "focus-depth");
        // Each eye's HZB (mip 0) and its focus twin, with the eye the code took it for (the orange block on first
        // load: both HZBs were taken for the right eye's at a 40% launch until a rebuild, 2026-11-25 analysis).
        int hzbN = 0;
        for (const auto& [res, eyeOf] : mipTwinEye) {
            const std::string tag = "hzb" + std::to_string(hzbN++) + "-eye" + std::to_string(eyeOf);
            dump_texture(static_cast<ID3D11Texture2D*>(res), tag);
            if (const auto tw = twinTextures.find(res); tw != twinTextures.end())
                dump_texture(tw->second.texture.Get(), tag + "-twin");
        }
        dump_texture(frameVelocityTwin.Get(), "focus-velocity");
        for (int e = 0; e < 2; ++e) {
            dump_texture(focus_dlaa_vectors(e), "focus-vectors-" + std::to_string(e));
            dump_texture(focus_dlaa_output(e), "focus-dlaa-" + std::to_string(e));
            const EyeFocus& ef = eyes[e];
            simqvfr::logf("acc api focus: dump: focus view %d at x %d of the pair (%dx%d): jitter %.4f, %.4f (clip units; "
                          "%.3f, %.3f focus px), the remap a %.4f b %.4f c %.4f d %.4f, the box's tangents %.4f..%.4f x "
                          "%.4f..%.4f of the eye's %.4f..%.4f x %.4f..%.4f",
                          e, focus_x0(e), focusW, focusH, ef.focusJitter[0], ef.focusJitter[1], ef.focusJitter[0] * focusW / 2,
                          -ef.focusJitter[1] * focusH / 2, ef.now.a, ef.now.b, ef.now.c, ef.now.d, ef.box.focusTan[0],
                          ef.box.focusTan[1], ef.box.focusTan[2], ef.box.focusTan[3], ef.box.eyeTan[0], ef.box.eyeTan[1],
                          ef.box.eyeTan[2], ef.box.eyeTan[3]);
        }
    }
    windowDlaaMs += qpc_ms() - t0;
}

// The pixel of an eye's image `w` x `h` (its own origin) seen at focus pixel (x, y) of eye `e`.
// `shown`: (x, y) a pixel of the focus view as shown (our DLSS output), else as drawn (the twins).
void output_texel(int e, double x, double y, double w, double h, int& ox, int& oy, bool shown) {
    const EyeFocus& ef = eyes[e];
    const double fw = shown ? outW : focusW, fh = shown ? outH : focusH;
    const double nfx = (x + 0.5) / fw * 2 - 1, nfy = 1 - (y + 0.5) / fh * 2;
    const double nex = (nfx - ef.now.b) / ef.now.a, ney = (nfy - ef.now.d) / ef.now.c;
    ox = static_cast<int>(std::floor((nex + 1) / 2 * w));
    oy = static_cast<int>(std::floor((1 - ney) / 2 * h));
}

// On a gate frame, at an eye's pass over its whole output rectangle (the tone mapper: a viewport half its target's
// width, taller than the eye targets, reading the eye's upscaled colour from its first input): the focus view's DLAA
// output against the eye's DLSS output at the same points (the focus view is drawn at the eye's output density),
// and the focus view's vectors against the game's own (its output-size vectors, as that eye's pass left them).
void dlaa_gate(ID3D11DeviceContext* context, const D3D11_VIEWPORT& vp, ID3D11RenderTargetView* rtv) {
    if (!rtv || !fs.dlaaDone || vp.Height <= eyeBuffer[1] || std::fabs(vp.TopLeftY) > 0.5f)
        return;
    ComPtr<ID3D11Resource> hold;
    ID3D11Texture2D* target = texture_of(rtv, hold);
    D3D11_TEXTURE2D_DESC td{};
    if (!target)
        return;
    target->GetDesc(&td);
    if (std::fabs(2 * vp.Width - td.Width) > 0.5f)
        return;
    const int e = vp.TopLeftX < 0.5f ? 0 : std::fabs(vp.TopLeftX - vp.Width) < 0.5f ? 1 : -1;
    if (e < 0 || fs.dlaaGated[e] || !eyes[e].valid)
        return;
    ID3D11ShaderResourceView* in = nullptr;
    context->PSGetShaderResources(0, 1, &in);
    ComPtr<ID3D11ShaderResourceView> inHold;
    inHold.Attach(in);
    ComPtr<ID3D11Resource> inRes;
    ID3D11Texture2D* eyeOut = texture_of(in, inRes);
    D3D11_TEXTURE2D_DESC od{};
    if (!eyeOut)
        return;
    eyeOut->GetDesc(&od);
    if (std::fabs(od.Height - vp.Height) > 0.5f || od.Width < vp.Width || !colour_supported(od.Format))
        return;
    fs.dlaaGated[e] = true;
    const double w = vp.Width, h = vp.Height;
    int x0, y0, x1, y1;
    output_texel(e, -0.5, -0.5, w, h, x0, y0, true);
    output_texel(e, outW - 0.5, outH - 0.5, w, h, x1, y1, true);
    D3D11_BOX box{};
    box.left = static_cast<UINT>(std::clamp(std::min(x0, x1) - 4, 0, static_cast<int>(od.Width) - 1));
    box.right = static_cast<UINT>(std::clamp(std::max(x0, x1) + 4, static_cast<int>(box.left) + 1, static_cast<int>(od.Width)));
    box.top = static_cast<UINT>(std::clamp(std::min(y0, y1) - 4, 0, static_cast<int>(od.Height) - 1));
    box.bottom = static_cast<UINT>(std::clamp(std::max(y0, y1) + 4, static_cast<int>(box.top) + 1, static_cast<int>(od.Height)));
    box.back = 1;
    ++totals.dlaaGates;
    // The vectors first (they need no DLAA): ours in focus pixels, the game's in whatever it writes.
    if (ID3D11Texture2D* ours = focus_dlaa_vectors(e); ours && gameVectors) {
        D3D11_TEXTURE2D_DESC gd{};
        gameVectors->GetDesc(&gd);
        Readback oursR, gameR;
        if (colour_supported(gd.Format) && gd.Width >= w && gd.Height >= h && read_back(ours, nullptr, oursR) &&
            read_back(gameVectors.Get(), &box, gameR)) {
            std::vector<double> rx, ry;
            uint64_t n = 0, moving = 0, same = 0, negated = 0;
            double sumO[2] = {0, 0}, sumG[2] = {0, 0};
            for (int y = 2; y < focusH - 2; y += 4)
                for (int x = 2; x < focusW - 2; x += 4) {
                    int ox, oy;
                    output_texel(e, x, y, w, h, ox, oy, false);
                    float o[4], g[4];
                    if (!colour_at(oursR, x, y, o) || !colour_at(gameR, ox, oy, g))
                        continue;
                    ++n;
                    sumO[0] += std::fabs(o[0]), sumO[1] += std::fabs(o[1]);
                    sumG[0] += std::fabs(g[0]), sumG[1] += std::fabs(g[1]);
                    if (std::fabs(o[0]) + std::fabs(o[1]) < 0.5f)
                        continue;
                    ++moving;
                    if (std::fabs(g[0]) > 1e-6f && std::fabs(o[0]) > 0.25f)
                        rx.push_back(o[0] / g[0]);
                    if (std::fabs(g[1]) > 1e-6f && std::fabs(o[1]) > 0.25f)
                        ry.push_back(o[1] / g[1]);
                    const auto nearly = [](float a, float b) { return std::fabs(a - b) <= 0.5f + 0.2f * std::fabs(a); };
                    same += nearly(o[0], g[0]) && nearly(o[1], g[1]) ? 1 : 0;
                    negated += nearly(o[0], -g[0]) && nearly(o[1], -g[1]) ? 1 : 0;
                }
            const auto median = [](std::vector<double>& v) {
                if (v.empty())
                    return 0.0;
                std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                return v[v.size() / 2];
            };
            const double mx = median(rx), my = median(ry);
            simqvfr::logf("acc api focus: dlaa gate %u eye %d vectors: ours (focus pixels, to where the point was) against the "
                          "game's %ux%u (format %d) at the same points: %llu of %llu points move by 0.5 px or more in ours; "
                          "of those equal to the game's as they are %.1f%%, to the game's negated %.1f%%; median ours/game x "
                          "%.4g (%zu) y %.4g (%zu); mean size ours %.3f, %.3f px, the game's %.5g, %.5g",
                          gatesTaken, e, gd.Width, gd.Height, static_cast<int>(gd.Format), static_cast<unsigned long long>(moving),
                          static_cast<unsigned long long>(n), moving ? 100.0 * same / moving : 0.0,
                          moving ? 100.0 * negated / moving : 0.0, mx, rx.size(), my, ry.size(), n ? sumO[0] / n : 0.0,
                          n ? sumO[1] / n : 0.0, n ? sumG[0] / n : 0.0, n ? sumG[1] / n : 0.0);
        }
    }
    ID3D11Texture2D* focusOut = focus_dlaa_output(e);
    Readback focusR, eyeR;
    if (!focusOut || !read_back(focusOut, nullptr, focusR) || !read_back(eyeOut, &box, eyeR)) {
        simqvfr::logf("acc api focus: dlaa gate %u eye %d: no DLAA output to compare (the vectors' line above stands)",
                      gatesTaken, e);
        return;
    }
    const auto close = [](const float (&a)[4], const float (&b)[4]) {
        for (int c = 0; c < 3; ++c)
            if (!(std::fabs(a[c] - b[c]) <= 0.03f + 0.05f * std::max(std::fabs(a[c]), std::fabs(b[c]))))
                return false;
        return true;
    };
    constexpr int kBlock = 32;
    const int bw = (outW + kBlock - 1) / kBlock, bh = (outH + kBlock - 1) / kBlock;
    std::vector<float> blockF(static_cast<size_t>(bw) * bh * 3, 0.0f), blockE(blockF.size(), 0.0f);
    std::vector<int> blockN(static_cast<size_t>(bw) * bh, 0);
    uint64_t n = 0, agree = 0;
    double sumF = 0, sumE = 0, edgeF = 0, edgeE = 0;
    const auto luma = [](const float (&c)[4]) { return (c[0] + c[1] + c[2]) / (1 + c[0] + c[1] + c[2]); };
    for (int y = 2; y < outH - 2; y += 4)
        for (int x = 2; x < outW - 3; x += 4) {
            int ox, oy, ox2, oy2;
            output_texel(e, x, y, w, h, ox, oy, true);
            output_texel(e, x + 1, y, w, h, ox2, oy2, true);
            float cf[4], ce[4], cf2[4], ce2[4];
            if (!colour_at(focusR, x, y, cf) || !colour_at(eyeR, ox, oy, ce) || !colour_at(focusR, x + 1, y, cf2) ||
                !colour_at(eyeR, ox2, oy2, ce2))
                continue;
            ++n;
            agree += close(cf, ce) ? 1 : 0;
            sumF += cf[0] + cf[1] + cf[2];
            sumE += ce[0] + ce[1] + ce[2];
            edgeF += std::fabs(luma(cf2) - luma(cf));  // detail one pixel apart: the focus view against the eye
            edgeE += std::fabs(luma(ce2) - luma(ce));
            const size_t b = static_cast<size_t>(y / kBlock) * bw + x / kBlock;
            ++blockN[b];
            for (int c = 0; c < 3; ++c) {
                blockF[b * 3 + c] += cf[c];
                blockE[b * 3 + c] += ce[c];
            }
        }
    uint64_t blocks = 0, blocksAgree = 0;
    for (size_t b = 0; b < blockN.size(); ++b)
        if (blockN[b]) {
            float mf[4] = {}, me[4] = {};
            for (int c = 0; c < 3; ++c) {
                mf[c] = blockF[b * 3 + c] / blockN[b];
                me[c] = blockE[b * 3 + c] / blockN[b];
            }
            ++blocks;
            blocksAgree += close(mf, me) ? 1 : 0;
        }
    const double pointAgree = n ? static_cast<double>(agree) / n : 0, blockAgree = blocks ? static_cast<double>(blocksAgree) / blocks : 0;
    totals.lastDlaaBlockAgree[e] = blockAgree;
    simqvfr::logf("acc api focus: dlaa gate %u frame %llu eye %d: the focus view's DLAA output against the eye's upscaled "
                  "colour (%gx%g of %ux%u, format %d): points agree %.2f%%, 32-pixel block means %.2f%%, focus/eye brightness "
                  "%.3f, detail one pixel apart focus/eye %.3f",
                  gatesTaken, static_cast<unsigned long long>(fs.frame), e, w, h, od.Width, od.Height, static_cast<int>(od.Format),
                  pointAgree * 100, blockAgree * 100, sumE > 0 ? sumF / sumE : 0.0, edgeE > 0 ? edgeF / edgeE : 0.0);
    rt_gate_note(4, pointAgree);
    if (dlaaImages[e] < (gatesTaken >= 4 ? 3 : 1)) {
        ++dlaaImages[e];
        char what[80];
        std::snprintf(what, sizeof(what), "dlaa gate %u eye %d", gatesTaken, e);
        save_panels(L"acc-focus-dlaa-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what, pointAgree,
                    [&](int x, int y, uint8_t (&px)[3][3]) {
                        int ox, oy;
                        output_texel(e, x, y, w, h, ox, oy, true);
                        float cf[4] = {}, ce[4] = {};
                        colour_at(focusR, x, y, cf);
                        colour_at(eyeR, ox, oy, ce);
                        for (int c = 0; c < 3; ++c) {
                            px[0][c] = tone(cf[c]);
                            px[1][c] = tone(ce[c]);
                        }
                        if (close(cf, ce)) {
                            const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                            px[2][0] = px[2][1] = px[2][2] = g;
                        } else {
                            px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                        }
                    });
    }
}

}  // namespace api_focus_impl

}  // namespace acc
