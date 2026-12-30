// The vector helper's moving volumes (engine/vectors_service.h, SqvfrVectorsView::volumes): the shaders, a call's
// input as the CPU checks it, the sets, the pairing pass and the late probe.
#include "engine/vectors_service.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include "log.h"
#include "mod_api/mod.hpp"
#include "engine/context_hooks.h"
#include "engine/vectors_service/shaders.h"
#include "engine/vectors_service/state.h"
#include "engine/vectors_volumes.h"

namespace simqvfr::vectors {

namespace vectors_impl {

// ---- Moving volumes ----

// A volume issue line: each reason (`key`: the reason without the numbers that change from call to call) once per view
// and purpose, then every 1000th time; the line carries the numbers of the call it was said at.
void volume_note(const char* mod, int view, int purpose, Slot& slot, const std::string& key, const std::string& text) {
    const unsigned long long n = ++slot.volSaid[key];
    if (n != 1 && n % 1000 != 0) return;
    logf("vectors: %s: view %d (%s): volumes: %s (%llu so far)", mod, view, purpose_text(purpose), text.c_str(), n);
}

std::shared_future<VolBlobs> vol_blobs(State& s) {
    std::lock_guard guard(s.compileMutex);
    if (!s.volBlobs.valid())
        s.volBlobs =
            std::async(std::launch::async, [] {
                while (holdCompile.load()) Sleep(1);  // (the tests' hold)
                VolBlobs b;
                const unsigned long long start = GetTickCount64();
                ComPtr<ID3DBlob> errors;
                const D3D_SHADER_MACRO gpu[] = {{"GPU_CAMERA", "1"}, {nullptr, nullptr}};
                const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
                const auto compile = [&](const D3D_SHADER_MACRO* defines, const char* entry, const char* target,
                                         ComPtr<ID3DBlob>& out) {
                    return SUCCEEDED(D3DCompile(kVolumeShader, sizeof(kVolumeShader) - 1, "vectors_volumes", defines,
                                                nullptr, entry, target, flags, 0, &out, &errors));
                };
                if (!compile(nullptr, "pair", "ps_5_0", b.pair) || !compile(nullptr, "prep", "ps_5_0", b.prep) ||
                    !compile(gpu, "prep", "ps_5_0", b.prepGpu) || !compile(nullptr, "proxy_vs", "vs_5_0", b.proxyVs) ||
                    !compile(nullptr, "proxy_ps", "ps_5_0", b.proxyPs) ||
                    !compile(nullptr, "selftest", "ps_5_0", b.selftest)) {
                    b.pair.Reset(), b.prep.Reset(), b.prepGpu.Reset(), b.proxyVs.Reset(), b.proxyPs.Reset();
                    b.selftest.Reset();
                    b.errors = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "";
                }
                b.ms = GetTickCount64() - start;
                return b;
            }).share();
    return s.volBlobs;
}

// The volumes' shaders and fixed objects on this device: 1 made, 0 still being compiled, -1 can't be made (said once).
int ensure_volume_shaders(State& s, ID3D11Device* device) {
    if (s.psProxy && s.volConstants && s.volDepthState && s.selfRead) return 1;
    if (s.volShadersFailed) return -1;
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
        s.volShadersFailed = true;
        logf(
            "vectors: the volume shaders need a feature level 11 device (Shader Model 5, whose bytecode carries "
            "`precise` to the driver): this device is below it, volumes are skipped");
        return -1;
    }
    const std::shared_future<VolBlobs> blobs = vol_blobs(s);
    if (blobs.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    const VolBlobs& b = blobs.get();
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(VolConstants), bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE, dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL, dd.DepthFunc = D3D11_COMPARISON_LESS;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 4, td.Height = 1, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC rd = td;
    rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    const auto ps = [&](const ComPtr<ID3DBlob>& blob, ComPtr<ID3D11PixelShader>& out) {
        return SUCCEEDED(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &out));
    };
    if (!b.pair || !b.prep || !b.prepGpu || !b.proxyVs || !b.proxyPs || !b.selftest || !ps(b.pair, s.psPair) ||
        !ps(b.prep, s.psPrep) || !ps(b.prepGpu, s.psPrepGpu) || !ps(b.proxyPs, s.psProxy) ||
        !ps(b.selftest, s.psSelf) ||
        FAILED(device->CreateVertexShader(b.proxyVs->GetBufferPointer(), b.proxyVs->GetBufferSize(), nullptr,
                                          &s.vsProxy)) ||
        FAILED(device->CreateBuffer(&bd, nullptr, &s.volConstants)) ||
        FAILED(device->CreateDepthStencilState(&dd, &s.volDepthState)) ||
        FAILED(device->CreateTexture2D(&td, nullptr, &s.selfTarget)) ||
        FAILED(device->CreateRenderTargetView(s.selfTarget.Get(), nullptr, &s.selfRtv)) ||
        FAILED(device->CreateTexture2D(&rd, nullptr, &s.selfRead))) {
        s.vsProxy.Reset(), s.psPair.Reset(), s.psPrep.Reset(), s.psPrepGpu.Reset(), s.psProxy.Reset(), s.psSelf.Reset();
        s.volConstants.Reset(), s.volDepthState.Reset(), s.selfTarget.Reset(), s.selfRtv.Reset(), s.selfRead.Reset();
        s.volShadersFailed = true;
        logf("vectors: the volume shaders couldn't be made on this device%s%s", b.errors.empty() ? "" : ": ",
             b.errors.c_str());
        return -1;
    }
    logf("vectors: the volume shaders made on this device (compiled in %llu ms on a thread of their own)", b.ms);
    return 1;
}

namespace {

// A volume buffer as the core takes it, or why not ("" when it can; `key` the reason without its numbers).
std::string volume_buffer_problem(void* p, const char* which, const SqvfrVectorsView& in, unsigned count,
                                  ID3D11Device* device, ComPtr<ID3D11Buffer>& out, unsigned& region, std::string& key) {
    char why[256];
    if (FAILED(static_cast<IUnknown*>(p)->QueryInterface(IID_PPV_ARGS(&out)))) {
        key = std::string(which) + ": not a buffer";
        std::snprintf(why, sizeof(why), "the %s isn't an ID3D11Buffer", which);
        return why;
    }
    D3D11_BUFFER_DESC desc;
    out->GetDesc(&desc);
    ComPtr<ID3D11Device> d;
    out->GetDevice(&d);
    if (d.Get() != device) {
        key = std::string(which) + ": another device";
        std::snprintf(why, sizeof(why), "the %s belongs to another device than the context's", which);
        return why;
    }
    if (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) {
        key = std::string(which) + ": structured";
        std::snprintf(why, sizeof(why), "the %s is a structured buffer (the core copies from a plain one)", which);
        return why;
    }
    if (in.volumeOffset % 16 || in.volumeStride % 16 || in.volumeStride < 64) {
        key = std::string(which) + ": offset or stride";
        std::snprintf(why, sizeof(why),
                      "the %s's offset %u or stride %u isn't usable (multiples of 16, the stride at least 64)", which,
                      in.volumeOffset, in.volumeStride);
        return why;
    }
    const unsigned long long bytes = static_cast<unsigned long long>(count - 1) * in.volumeStride + 64;
    if (bytes > kVolumeBufferMax) {
        key = std::string(which) + ": over the copy cap";
        std::snprintf(why, sizeof(why),
                      "the %s's %u matrices every %u bytes span %llu bytes (the core copies at most %u: copy just the "
                      "matrices into a compact buffer of your own)",
                      which, count, in.volumeStride, bytes, kVolumeBufferMax);
        return why;
    }
    if (in.volumeOffset + bytes > desc.ByteWidth) {
        key = std::string(which) + ": past the end";
        std::snprintf(why, sizeof(why), "the %s is %u bytes: %u matrices from byte %u every %u bytes don't fit", which,
                      desc.ByteWidth, count, in.volumeOffset, in.volumeStride);
        return why;
    }
    region = static_cast<unsigned>(bytes);
    return "";
}

}  // namespace

VolumeInput volume_input(const SqvfrVectorsView& in, ID3D11Device* device) {
    VolumeInput v;
    volume_input_common(
        in, v, [&](void* p, bool before, unsigned count, unsigned& region, std::string& key, void*& iface) {
            ComPtr<ID3D11Buffer>& out = before ? v.bufferBefore : v.buffer;
            const std::string problem = volume_buffer_problem(
                p, before ? "frame before's volume buffer" : "volume buffer", in, count, device, out, region, key);
            if (before && !problem.empty()) out.Reset();
            iface = out.Get();
            return problem;
        });
    return v;
}

namespace {

// A default-usage buffer read as float4s (Buffer<float4>), at least `bytes`.
bool ensure_float4_buffer(ID3D11Device* device, ComPtr<ID3D11Buffer>& b, ComPtr<ID3D11ShaderResourceView>& srv,
                          unsigned& have, unsigned bytes) {
    if (b && have >= bytes) return true;
    const unsigned size = (std::max)(bytes, 16384u);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = size, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0, sd.Buffer.NumElements = size / 16;
    ComPtr<ID3D11Buffer> nb;
    ComPtr<ID3D11ShaderResourceView> ns;
    if (FAILED(device->CreateBuffer(&bd, nullptr, &nb)) || FAILED(device->CreateShaderResourceView(nb.Get(), &sd, &ns)))
        return false;
    b = nb, srv = ns, have = size;
    return true;
}

}  // namespace

bool ensure_volume_slot(ID3D11Device* device, Slot& slot) {
    if (slot.prep && slot.volRead) return true;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kPrepWidth, td.Height = kPrepHeight, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3D11_TEXTURE2D_DESC rd = td;
    rd.Width = kMaxVolumes, rd.Height = 2, rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0;
    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &slot.prep)) &&
           SUCCEEDED(device->CreateRenderTargetView(slot.prep.Get(), nullptr, &slot.prepRtv)) &&
           SUCCEEDED(device->CreateShaderResourceView(slot.prep.Get(), nullptr, &slot.prepSrv)) &&
           SUCCEEDED(device->CreateTexture2D(&rd, nullptr, &slot.volRead));
}

// The proxy pass's depth target for a w x h view: exactly that size (D3D11 binds a depth view only with render targets
// of the same size); a few kept, the least recently used let go.
ID3D11DepthStencilView* volume_depth(State& s, ID3D11Device* device, unsigned w, unsigned h) {
    ++s.depthUses;
    for (VolDepth& d : s.volDepths)
        if (d.w == w && d.h == h) return d.used = s.depthUses, d.dsv.Get();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w, td.Height = h, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_D32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    VolDepth made;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &made.texture)) ||
        FAILED(device->CreateDepthStencilView(made.texture.Get(), nullptr, &made.dsv)))
        return nullptr;
    made.w = w, made.h = h, made.used = s.depthUses;
    if (s.volDepths.size() >= 4)
        s.volDepths.erase(std::min_element(s.volDepths.begin(), s.volDepths.end(),
                                           [](const VolDepth& a, const VolDepth& b) { return a.used < b.used; }));
    s.volDepths.push_back(made);
    return s.volDepths.back().dsv.Get();
}

namespace {

}  // namespace

// (A constant buffer takes only whole updates: `whole`.)
void update_buffer(ID3D11DeviceContext* context, ID3D11Buffer* b, const void* data, unsigned bytes, CallCost& cost,
                   bool whole) {
    if (!bytes) return;
    const D3D11_BOX box{0, 0, 0, bytes, 1, 1};
    context->UpdateSubresource(b, 0, whole ? nullptr : &box, data, 0, 0);
    ++cost.updates;
}

namespace {

// A set no view and purpose holds (nor this frame's sharing), reused; or a new one (at most 32).
std::shared_ptr<VolumeSet> acquire_set(State& s) {
    for (const std::shared_ptr<VolumeSet>& p : s.pool)
        if (p.use_count() == 1) return p;
    if (s.pool.size() >= 32) return nullptr;
    s.pool.push_back(std::make_shared<VolumeSet>());
    return s.pool.back();
}

}  // namespace

// This call's set: the frame's (and pose sample's) set of the same input, or one made now (uploads and copies).
std::shared_ptr<VolumeSet> volume_set(State& s, ID3D11DeviceContext* context, ID3D11Device* device, VolumeInput& vi,
                                      unsigned long long frame, unsigned long long serial) {
    if (frame != s.currentFrame || serial != s.currentSerial) s.current.clear();
    s.currentFrame = frame, s.currentSerial = serial;
    for (const std::shared_ptr<VolumeSet>& p : s.current)
        if (p->sig == vi.sig) return p;
    std::shared_ptr<VolumeSet> set = acquire_set(s);
    if (!set) return nullptr;
    VolumeSet& v = *set;
    v.generation = ++s.generations;
    for (Pairing& p : v.pairings) p.before = nullptr;
    const unsigned n = static_cast<unsigned>(vi.records.size());
    if (!v.shapes) {
        unsigned have = 0;
        if (!ensure_float4_buffer(device, v.shapes, v.shapesSrv, have, kMaxVolumes * 80)) return nullptr;
    }
    const unsigned bytes = vi.numbers ? vi.matrixCount * 128 : vi.region;
    if (!ensure_float4_buffer(device, v.matrices, v.matricesSrv, v.matricesBytes, bytes) ||
        (vi.beforeHanded && !ensure_float4_buffer(device, v.handed, v.handedSrv, v.handedBytes, bytes)))
        return nullptr;
    v.count = n, v.matrixCount = vi.matrixCount, v.records = vi.records, v.sig = vi.sig, v.maxDepth = vi.maxDepth;
    v.frame = frame, v.serial = serial, v.beforeHanded = vi.beforeHanded;
    std::vector<float> shapes;
    shape_floats(vi.records, shapes);
    update_buffer(context, v.shapes.Get(), shapes.data(), static_cast<unsigned>(shapes.size() * sizeof(float)), s.cost);
    if (vi.numbers) {
        update_buffer(context, v.matrices.Get(), vi.now.data(), bytes, s.cost);
        if (vi.beforeHanded) update_buffer(context, v.handed.Get(), vi.before.data(), bytes, s.cost);
        v.layout[0] = 8, v.layout[1] = 1, v.layout[2] = 0;
    } else {  // the range from the first matrix on: matrix i at i x stride in the copy
        const D3D11_BOX range{vi.offset, 0, 0, vi.offset + vi.region, 1, 1};
        context->CopySubresourceRegion(v.matrices.Get(), 0, 0, 0, 0, vi.buffer.Get(), 0, &range);
        ++s.cost.copies;
        if (vi.beforeHanded) {
            context->CopySubresourceRegion(v.handed.Get(), 0, 0, 0, 0, vi.bufferBefore.Get(), 0, &range);
            ++s.cost.copies;
        }
        v.layout[0] = static_cast<float>(vi.stride / 16), v.layout[1] = 0;
        v.layout[2] = vi.columnMajor ? 1.0f : 0.0f;
    }
    v.layout[3] = 0;
    s.current.push_back(set);
    return set;
}

// The pairing of `now` with its frame before: `mode` 0 none (every volume without one), 1 the frame before handed with
// `now`, 2 the set `before`. The one made earlier in the frame for the same pair, or drawn now (256 x 1).
Pairing* volume_pairing(State& s, ID3D11DeviceContext* context, ID3D11Device* device, VolumeSet& now,
                        const VolumeSet* before, int mode, bool nearest, float maxMove) {
    const VolumeSet* key = mode == 2 ? before : &now;
    const unsigned long long generation = key->generation;
    nearest = nearest && mode == 2;  // (a frame before handed pairs by index)
    Pairing* use = nullptr;
    for (Pairing& p : now.pairings)
        if (p.before == key && p.beforeGeneration == generation && p.mode == mode && p.nearest == nearest &&
            p.maxMove == maxMove)
            return &p;
    for (Pairing& p : now.pairings)
        if (!p.before) use = &p;
    if (!use) {
        if (now.pairings.size() >= 4) now.pairings.erase(now.pairings.begin());
        now.pairings.emplace_back();
        use = &now.pairings.back();
    }
    const int passes = nearest ? now.maxDepth + 1 : 1;  // (by nearest: the parents before their parts)
    const auto make = [&](ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11RenderTargetView>& r,
                          ComPtr<ID3D11ShaderResourceView>& v) {
        if (t) return true;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kMaxVolumes, td.Height = 1, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &t)) &&
            SUCCEEDED(device->CreateRenderTargetView(t.Get(), nullptr, &r)) &&
            SUCCEEDED(device->CreateShaderResourceView(t.Get(), nullptr, &v)))
            return true;
        t.Reset(), r.Reset(), v.Reset();
        return false;
    };
    if (!make(use->texture, use->rtv, use->srv) || (passes > 1 && !make(use->spare, use->spareRtv, use->spareSrv)))
        return nullptr;
    use->before = key, use->beforeGeneration = generation, use->mode = mode, use->nearest = nearest;
    use->maxMove = maxMove;
    const VolumeSet& b = mode == 2 ? *before : now;
    VolConstants k{};
    k.counts[0] = static_cast<float>(now.count);
    k.counts[1] = mode == 0 ? 0.0f : static_cast<float>(b.count);
    k.counts[2] = nearest ? 1.0f : 0.0f, k.counts[3] = maxMove;
    std::memcpy(k.nowLayout, now.layout, sizeof(k.nowLayout));
    k.nowLayout[3] = kDefaultMoveRadii;
    std::memcpy(k.beforeLayout, b.layout, sizeof(k.beforeLayout));
    ID3D11ShaderResourceView* srvs[4] = {now.shapesSrv.Get(), b.shapesSrv.Get(), now.matricesSrv.Get(),
                                         mode == 1 ? now.handedSrv.Get() : b.matricesSrv.Get()};
    context->PSSetShaderResources(2, 4, srvs);
    context->PSSetConstantBuffers(0, 1, s.volConstants.GetAddressOf());
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->PSSetShader(s.psPair.Get(), nullptr, 0);
    context->OMSetDepthStencilState(nullptr, 0);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kMaxVolumes), 1, 0, 1};
    context->RSSetViewports(1, &vp);
    for (int pass = 0; pass < passes; ++pass) {  // the last pass writes `texture`
        const bool toMain = (passes - 1 - pass) % 2 == 0;
        k.beforeLayout[3] = static_cast<float>(pass);
        update_buffer(context, s.volConstants.Get(), &k, sizeof(k), s.cost, true);
        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(6, 1, &none);
        context->OMSetRenderTargets(1, toMain ? use->rtv.GetAddressOf() : use->spareRtv.GetAddressOf(), nullptr);
        ID3D11ShaderResourceView* last = pass == 0 ? nullptr : toMain ? use->spareSrv.Get() : use->srv.Get();
        context->PSSetShaderResources(6, 1, &last);
        context->Draw(3, 0);
        ++s.cost.draws;
    }
    return use;
}

// The volumes' late probe: what the GPU made of a call some calls ago (never waited for), into the slot's late counts;
// a line at the first read-back, when the input's form changes, when matrices that can't be used, the general inverse
// or the first pairs appear, and every 90 calls with vectors_service_log.
void volume_read_late(State& s, ID3D11DeviceContext* context, const char* mod, int view, int purpose, Slot& slot) {
    if (!slot.volPending) return;
    context_hooks::Bypass bypass;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(slot.volRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) return;
    std::vector<float> pairing(kMaxVolumes * 4), info(kMaxVolumes * 4);
    std::memcpy(pairing.data(), m.pData, pairing.size() * sizeof(float));
    std::memcpy(info.data(), static_cast<const char*>(m.pData) + m.RowPitch, info.size() * sizeof(float));
    context->Unmap(slot.volRead.Get(), 0);
    slot.volPending = false;
    ++slot.volProbes;
    const LateCounts c = late_counts(pairing.data(), info.data(), slot.volProbeCount, slot.volProbeParent);
    const int paired = c.paired, jumped = c.jumped, unpaired = c.unpaired, noInverse = c.noInverse;
    const int general = c.general, throughParent = c.throughParent;
    slot.latePaired = paired, slot.lateJumped = jumped, slot.lateUnpaired = unpaired, slot.lateNoInverse = noInverse;
    slot.lateGeneral = general, slot.lateParent = throughParent;
    slot.lateAt = slot.volCopiedAt;
    const std::string key = late_key(slot.volProbeForm, c);
    const bool verboseDue = s.verbose.load(std::memory_order_relaxed) && slot.calls >= slot.volLoggedAt + 90;
    if (key == slot.volProbeKey && !verboseDue) return;
    slot.volProbeKey = key;
    slot.volLoggedAt = slot.calls;
    std::string limitText;
    const std::string each = late_details(pairing.data(), info.data(), slot.volProbeCount, slot.volProbeGroups,
                                          slot.volProbeMaxMove, limitText);
    const char* limit = limitText.c_str();
    logf(
        "vectors: %s: view %d (%s): volumes (read back %llu calls late): %u in the set, %d paired (%d through a "
        "parent, %d through the "
        "general inverse), %d moved further than %s a frame, %d without a pair, %d with a matrix that can't be used%s",
        mod, view, purpose_text(purpose), slot.calls - slot.volCopiedAt, slot.volProbeCount, paired, throughParent,
        general, jumped, limit, unpaired, noInverse, each.c_str());
}

}  // namespace vectors_impl

}  // namespace simqvfr::vectors
