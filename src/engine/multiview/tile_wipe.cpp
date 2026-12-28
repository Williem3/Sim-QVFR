// [experiment] ace_multiview_live_tile_wipe: a diagnostic for the live tile fix. While the eyes are live, a tile list's
// writer (dxil tile_writer: found by its stores, not by a game's hash) is dispatched for the live grid only, and the
// entries of the launch grid outside it keep what a larger grid wrote. After each such dispatch our shader, bound
// with the game's own root signature and bindings, sets those entries to 0 (nothing listed: in the shaders that read
// them a word's bits are only walked, each in its entity range, so all bits set would light everything once instead,
// hard to see). With the fix a focus view never reads them and the picture stays; without it, it changes.
#include "engine/multiview/tile_wipe.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/live_consts.h"
#include "engine/dxil_rewrite.h"
#include "engine/dxil_tiles.h"

#include <chrono>
#include <utility>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> liveTileWipe{false};

namespace {

std::mutex wipeLock;
std::unordered_map<uint64_t, std::shared_ptr<const dxil::TileWriter>> wipeShapes;  // cs hash -> its shape
// Our pipelines: by writer, root signature (held: its address never reused while we name it), launch grid and live
// grid (null: it couldn't be made). Never let go in the session: a list recorded with one may still be in flight.
struct WipePso {
    uint64_t hash;
    ComPtr<ID3D12RootSignature> root;
    UINT x, y, lx, ly;
    ComPtr<ID3D12PipelineState> pso;
};
std::vector<WipePso> wipePsos;
constexpr size_t kWipePsosMost = 64;  // (a few live sizes a session: past this, no new one, said once)
std::unordered_map<uint64_t, uint64_t> wipeRegionSaid;  // writer -> the region last said
constexpr UINT kWipeThreads = 64;

std::string wipe_source(const dxil::TileWriter& w, UINT lx, UINT ly) {
    std::string s = "cbuffer C : register(b" + std::to_string(w.cbReg) + ", space" + std::to_string(w.cbSpace) +
                    ") { " + (w.strideFloat ? "float4" : "uint4") + " rows[" + std::to_string(w.row + 1) + "]; };\n";
    for (size_t i = 0; i < w.uavs.size(); ++i)
        s += std::string(w.uavs[i].raw ? "RWByteAddressBuffer" : "RWStructuredBuffer<uint>") + " list" +
             std::to_string(i) + " : register(u" + std::to_string(w.uavs[i].reg) + ", space" +
             std::to_string(w.uavs[i].space) + ");\n";
    const char comp = "xyzw"[w.comp & 3];
    s += "[numthreads(" + std::to_string(kWipeThreads) +
         ", 1, 1)] void main(uint3 g : SV_GroupID, uint3 t : " + "SV_GroupThreadID) {\n    if (g.x < " +
         std::to_string(lx) + "u && g.y < " + std::to_string(ly) + "u) return;\n    const uint stride = uint(rows[" +
         std::to_string(w.row) + "]." + comp + ");\n" + "    const uint first = (stride * g.y + g.x) << " +
         std::to_string(w.shift) + "u;\n";
    for (size_t i = 0; i < w.uavs.size(); ++i) {
        const std::string n = "list" + std::to_string(i);
        s += w.uavs[i].raw ? "    for (uint b = t.x * 4u; b < (1u << " + std::to_string(w.shift) +
                                 "u); b += " + std::to_string(kWipeThreads * 4) + "u) " + n + ".Store(first + b, 0u);\n"
                           : "    for (uint k = t.x; k < (1u << " + std::to_string(w.shift) +
                                 "u); k += " + std::to_string(kWipeThreads) + "u) " + n + "[first + k] = 0u;\n";
    }
    return s + "}\n";
}

// The shape of the pipeline's compute shader (its bytecode kept by live_pipe_note), read once a shader.
std::shared_ptr<const dxil::TileWriter> shape_of(const void* pso, uint64_t& hash) {
    std::shared_ptr<const std::vector<uint8_t>> code;
    hash = 0;
    AcquireSRWLockShared(&livePipesLock);
    if (const auto it = livePipes.find(pso); it != livePipes.end())
        for (uint32_t i = 0; i < it->second.n; ++i)
            if (it->second.sh[i].stage == kLiveStageCs) {
                hash = it->second.sh[i].hash;
                code = it->second.sh[i].code;
            }
    ReleaseSRWLockShared(&livePipesLock);
    if (!hash) return nullptr;
    {
        std::lock_guard<std::mutex> lock(wipeLock);
        if (const auto it = wipeShapes.find(hash); it != wipeShapes.end()) return it->second;
    }
    auto w = std::make_shared<dxil::TileWriter>();
    if (!code) {
        w->why = "its bytecode isn't kept (no rule patches its constants)";
    } else {
        std::string error;
        const std::string ir = dxil::disassemble(code->data(), code->size(), &error);
        *w = ir.empty() ? dxil::TileWriter{} : dxil::tile_writer(ir);
        if (ir.empty()) w->why = "not disassembled: " + error;
    }
    std::string named;
    for (const dxil::TileWriterUav& u : w->uavs)
        named += (named.empty() ? "u" : ", u") + std::to_string(u.reg) + " space" + std::to_string(u.space) +
                 (u.raw ? " (raw)" : "");
    if (w->found)
        logf(
            "d3d12 multiview: live tile wipe: cs %016llx: a tile list's writer (its stores at (stride x groupId.y + "
            "groupId.x) << %u, the stride b%u space%u row %u.%c as a %s), lists %s",
            static_cast<unsigned long long>(hash), w->shift, w->cbReg, w->cbSpace, w->row, "xyzw"[w->comp & 3],
            w->strideFloat ? "float" : "uint", named.c_str());
    else
        logf("d3d12 multiview: live tile wipe: cs %016llx: not a tile list's writer (%s): nothing wiped after it",
             static_cast<unsigned long long>(hash), w->why.c_str());
    std::lock_guard<std::mutex> lock(wipeLock);
    return wipeShapes.emplace(hash, std::move(w)).first->second;
}

ComPtr<ID3D12PipelineState> wipe_pso(List* l, ListState& s, uint64_t hash, const dxil::TileWriter& w, UINT x, UINT y,
                                     UINT lx, UINT ly) {
    {
        std::lock_guard<std::mutex> lock(wipeLock);
        for (const WipePso& p : wipePsos)
            if (p.hash == hash && p.root.Get() == s.computeRoot && p.x == x && p.y == y && p.lx == lx && p.ly == ly)
                return p.pso;
        if (wipePsos.size() >= kWipePsosMost) {
            static std::atomic<bool> fullSaid{false};
            if (!fullSaid.exchange(true))
                logf("d3d12 multiview: live tile wipe: %zu wipes made, no more this session: new sizes not wiped",
                     wipePsos.size());
            return nullptr;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::string why;
    const std::vector<uint8_t> cs =
        dxil::compile_hlsl(wipe_source(w, lx, ly), {L"-T", L"cs_6_0", L"-E", L"main"}, &why);
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Device> d;
    if (!cs.empty() && s.computeRoot && SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&d)))) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = s.computeRoot;
        pd.CS = {cs.data(), cs.size()};
        Own own;
        const HRESULT hr = computePsoOriginal(d.Get(), &pd, IID_PPV_ARGS(&pso));
        if (FAILED(hr)) {
            pso.Reset();
            char t[64];
            std::snprintf(t, sizeof(t), "D3D12 refused its pipeline: 0x%08lx", static_cast<unsigned long>(hr));
            why = t;
        }
    } else if (why.empty()) {
        why = cs.empty() ? "not compiled" : "no root signature bound";
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!pso)
        logf("d3d12 multiview: live tile wipe: cs %016llx: our wipe can't be made (%s): its leftovers stay",
             static_cast<unsigned long long>(hash), why.c_str());
    else
        logf(
            "d3d12 multiview: live tile wipe: cs %016llx: our wipe for %ux%u in %ux%u made in %.1f ms (on the render "
            "thread)",
            static_cast<unsigned long long>(hash), lx, ly, x, y, ms);
    std::lock_guard<std::mutex> lock(wipeLock);
    wipePsos.push_back({hash, s.computeRoot, x, y, lx, ly, pso});
    return pso;
}

}  // namespace

void live_tile_wipe(List* l, ListState& s, UINT x, UINT y, UINT lx, UINT ly) {
    const bool on = liveTileWipe.load(std::memory_order_relaxed);
    static std::atomic<int> wipeSaid{-1};
    if (wipeSaid.exchange(on ? 1 : 0) != (on ? 1 : 0))
        logf("d3d12 multiview: live tile wipe: in force: %s (ace_multiview_live_tile_wipe=%d, read live)",
             on ? "on" : "off", on ? 1 : 0);
    if (!on || ownCalls || !s.gamePso || (lx >= x && ly >= y)) return;
    uint64_t hash = 0;
    const auto w = shape_of(s.gamePso, hash);
    if (!w || !w->found) return;
    const ComPtr<ID3D12PipelineState> pso = wipe_pso(l, s, hash, *w, x, y, lx, ly);
    if (!pso) return;
    {
        Own own;
        D3D12_RESOURCE_BARRIER b{};  // (the game's writes before ours, ours before what reads them: all UAVs)
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrierOriginal(l, 1, &b);
        psoOriginal(l, pso.Get());
        dispatchOriginal(l, x, y, 1);
        barrierOriginal(l, 1, &b);
        psoOriginal(l, s.gamePso);
    }
    const uint64_t region = uint64_t{x} << 48 | uint64_t{y} << 32 | uint64_t{lx} << 16 | ly;
    bool say = false;
    {
        std::lock_guard<std::mutex> lock(wipeLock);
        say = std::exchange(wipeRegionSaid[hash], region) != region;
    }
    if (say)
        logf(
            "d3d12 multiview: live tile wipe: cs %016llx: launch grid %ux%u, live %ux%u: %u tile(s) a list set to 0 "
            "(nothing listed) after each of its dispatches",
            static_cast<unsigned long long>(hash), x, y, lx, ly, x * y - std::min(lx, x) * std::min(ly, y));
}

}  // namespace impl

void set_live_tile_wipe(bool on) {
    impl::liveTileWipe.store(on, std::memory_order_relaxed);  // (its line once a cut dispatch has used it)
}

}  // namespace simqvfr::mv12
