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

void matrix_floats(const double* m, float* out) {  // 4x4 as 8 float4: hi rows, then lo rows
    for (int i = 0; i < 16; ++i) split(m[i], out[i], out[16 + i]);
}

// The most matrices a call takes (several volumes may share one; more than this: the volumes naming them skipped).
constexpr unsigned kMaxMatrices = 1024;

}  // namespace

VolumeInput volume_input(const SqvfrVectorsView& in, ID3D11Device* device) {
    VolumeInput v;
    char why[320];
    v.handed = in.volumeCount;
    if (in.volumeReserved) {  // (the core reads past it only when it means something; ignored)
        char text[96];
        std::snprintf(text, sizeof(text), "volumeReserved is %u, not 0: ignored", in.volumeReserved);
        v.issues.emplace_back("reserved", text);
    }
    if (!in.volumeCount) return v;
    const auto none = [&](const std::string& key, const std::string& reason) {
        v.issues.emplace_back(key, reason);
        v.skipped = v.handed, v.taken = 0, v.records.clear();
        return v;
    };
    if (!in.volumes) {
        std::snprintf(why, sizeof(why), "volumeCount %u but no volumes array: none taken", in.volumeCount);
        return none("no array", why);
    }
    const uint32_t element = in.volumes->size;
    if (element < kVolumeElementMin || element > kVolumeElementMax) {
        std::snprintf(why, sizeof(why),
                      "the first volume's size %u (the array's stride) is outside %u to %u bytes: none taken", element,
                      kVolumeElementMin, kVolumeElementMax);
        return none("element size", why);
    }
    const unsigned n = (std::min)(in.volumeCount, kMaxVolumes);
    if (in.volumeCount > kMaxVolumes) {
        std::snprintf(why, sizeof(why), "volumeCount %u is over the %u the core takes: the first %u taken",
                      in.volumeCount, kMaxVolumes, kMaxVolumes);
        v.issues.emplace_back("over the count", why);
        v.skipped += in.volumeCount - kMaxVolumes;
    }
    if (in.volumeFlags & ~1u) v.issues.emplace_back("unknown flag", "a volume flag the core doesn't know (ignored)");
    v.nearest = (in.volumeFlags & SQVFR_VECTORS_VOLUMES_PAIR_NEAREST) != 0;
    if (in.volumeMaxMove > 0 && std::isfinite(in.volumeMaxMove))
        v.maxMove = in.volumeMaxMove;
    else if (in.volumeMaxMove != 0)
        v.issues.emplace_back("max move",
                              "volumeMaxMove below 0 or not finite: the default (10 times each volume's size) taken");
    const unsigned asked = in.volumeMatrixCount ? in.volumeMatrixCount : in.volumeCount;
    v.matrixCount = (std::min)(asked, kMaxMatrices);
    if (asked > kMaxMatrices) {
        std::snprintf(why, sizeof(why),
                      "%u matrices are over the %u the core takes: the volumes naming the others skipped", asked,
                      kMaxMatrices);
        v.issues.emplace_back("over the matrices", why);
    }
    v.records.resize(n);
    std::vector<uint32_t> parents(n);
    for (unsigned i = 0; i < n; ++i) {
        const SqvfrVectorsVolume sv = sqvfr::read_sized(sqvfr::sized_at(in.volumes, i));
        v.records[i] = volume_record(sv);
        parents[i] = sv.parent;
        if (v.records[i].ok) resolve_matrix(sv, i, v.matrixCount, v.records[i]);
    }
    v.maxDepth = resolve_parents(v.records.data(), parents.data(), n);
    for (const VolumeRecord& r : v.records)
        if (!r.ok) {
            std::snprintf(why, sizeof(why), "a volume skipped: %s", r.why);
            v.issues.emplace_back(r.why, why);
        }
    const auto skipMatrix = [&](unsigned m, const char* reason) {  // every volume naming matrix m
        for (VolumeRecord& r : v.records)
            if (r.ok && r.matrix == m) {
                r.ok = false, r.why = reason;
                v.issues.emplace_back(reason, std::string("a volume skipped: ") + reason);
            }
    };
    if (in.volumeMatrices) {
        v.numbers = true;
        v.beforeHanded = in.volumeMatricesBefore != nullptr;
        v.now.assign(static_cast<size_t>(v.matrixCount) * 32, 0.0f);
        if (v.beforeHanded) v.before.assign(static_cast<size_t>(v.matrixCount) * 32, 0.0f);
        for (unsigned m = 0; m < v.matrixCount; ++m) {
            const double* a = in.volumeMatrices + static_cast<size_t>(m) * 16;
            if (finite_matrix(a))
                matrix_floats(a, &v.now[static_cast<size_t>(m) * 32]);
            else
                skipMatrix(m, "a world matrix that isn't finite");
            if (v.beforeHanded) {  // one not finite: no frame before for it (left zero)
                const double* b = in.volumeMatricesBefore + static_cast<size_t>(m) * 16;
                if (finite_matrix(b)) matrix_floats(b, &v.before[static_cast<size_t>(m) * 32]);
            }
        }
    } else if (in.volumeBuffer) {
        if (in.volumeLayout & ~1u) return none("layout bit", "a volume layout bit the core doesn't know: none taken");
        std::string key;
        std::string problem =
            volume_buffer_problem(in.volumeBuffer, "volume buffer", in, v.matrixCount, device, v.buffer, v.region, key);
        if (!problem.empty()) return none(key, problem + ": none taken");
        v.offset = in.volumeOffset, v.stride = in.volumeStride;
        v.columnMajor = (in.volumeLayout & SQVFR_VECTORS_CAMERA_COLUMN_MAJOR) != 0;
        if (in.volumeBufferBefore) {
            unsigned regionBefore = 0;
            problem = volume_buffer_problem(in.volumeBufferBefore, "frame before's volume buffer", in, v.matrixCount,
                                            device, v.bufferBefore, regionBefore, key);
            if (problem.empty())
                v.beforeHanded = true;
            else
                v.issues.emplace_back(key, problem + ": the core's own copy used instead"), v.bufferBefore.Reset();
        }
    } else {
        return none("no matrices",
                    "volumes without world matrices (neither volumeMatrices nor volumeBuffer): none taken");
    }
    for (const VolumeRecord& r : v.records) r.ok ? ++v.taken : ++v.skipped;
    v.active = v.taken > 0;
    // What decides whether another call in the frame hands the same input.
    uint64_t h = fnv(&in.volumeCount, sizeof(in.volumeCount));
    h = fnv(&v.matrixCount, sizeof(v.matrixCount), h);
    h = fnv(&in.volumeFlags, sizeof(in.volumeFlags), h);
    h = fnv(&v.maxMove, sizeof(v.maxMove), h);
    h = fnv(&in.volumeLayout, sizeof(in.volumeLayout), h);
    h = fnv(&in.volumeOffset, sizeof(in.volumeOffset), h);
    h = fnv(&in.volumeStride, sizeof(in.volumeStride), h);
    void* pointers[2] = {v.buffer.Get(), v.bufferBefore.Get()};
    h = fnv(pointers, sizeof(pointers), h);
    for (const VolumeRecord& r : v.records) {
        h = fnv(&r.ok, sizeof(r.ok), h), h = fnv(&r.matrix, sizeof(r.matrix), h),
        h = fnv(&r.parent, sizeof(r.parent), h);
        h = fnv(&r.shape, sizeof(r.shape), h), h = fnv(&r.group, sizeof(r.group), h);
        h = fnv(&r.flags, sizeof(r.flags), h);
        h = fnv(r.centre, sizeof(r.centre), h), h = fnv(r.extents, sizeof(r.extents), h);
        h = fnv(r.axis, sizeof(r.axis), h);
    }
    if (!v.now.empty()) h = fnv(v.now.data(), v.now.size() * sizeof(float), h);
    if (!v.before.empty()) h = fnv(v.before.data(), v.before.size() * sizeof(float), h) ^ 1;
    v.sig = h;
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

// The shapes as the shaders take them: per volume (shape, group low 16, group high 16, ok), (centre, object volume),
// (extents, 1 wins over the head box), (axis, its matrix's index), (its parent's index or -1, its depth, 0, 0).
void shape_floats(const std::vector<VolumeRecord>& records, std::vector<float>& out) {
    out.assign(records.size() * 20, 0.0f);
    for (size_t i = 0; i < records.size(); ++i) {
        const VolumeRecord& r = records[i];
        float* f = &out[i * 20];
        f[0] = static_cast<float>(r.shape), f[1] = static_cast<float>(r.group & 0xffffu);
        f[2] = static_cast<float>(r.group >> 16), f[3] = r.ok ? 1.0f : 0.0f;
        f[4] = r.centre[0], f[5] = r.centre[1], f[6] = r.centre[2], f[7] = static_cast<float>(r.objectVolume);
        f[8] = r.extents[0], f[9] = r.extents[1], f[10] = r.extents[2];
        f[11] = (r.flags & SQVFR_VOLUME_OVER_HEAD_BOX) ? 1.0f : 0.0f;
        f[12] = r.axis[0], f[13] = r.axis[1], f[14] = r.axis[2], f[15] = static_cast<float>(r.matrix);
        f[16] = static_cast<float>(r.parent), f[17] = static_cast<float>(r.depth);
    }
}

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
    int paired = 0, jumped = 0, unpaired = 0, noInverse = 0, general = 0, throughParent = 0;
    for (unsigned i = 0; i < slot.volProbeCount; ++i) {
        const float why = pairing[i * 4 + 2], valid = info[i * 4];
        if (why == 3 || (why == 0 && valid < -0.5f))
            ++noInverse;
        else if (why == 0 && valid > 0.5f)
            ++paired, general += valid > 1.5f ? 1 : 0,
                throughParent += i < slot.volProbeParent.size() && slot.volProbeParent[i] ? 1 : 0;
        else if (why == 2)
            ++jumped;
        else if (why == 1 || why == 5 || why == 7)
            ++unpaired;
    }
    slot.latePaired = paired, slot.lateJumped = jumped, slot.lateUnpaired = unpaired, slot.lateNoInverse = noInverse;
    slot.lateGeneral = general, slot.lateParent = throughParent;
    slot.lateAt = slot.volCopiedAt;
    const std::string key = slot.volProbeForm + (noInverse ? "; some can't be used" : "") + (paired ? "; paired" : "") +
                            (general ? "; general" : "") + (throughParent ? "; parents" : "");
    const bool verboseDue = s.verbose.load(std::memory_order_relaxed) && slot.calls >= slot.volLoggedAt + 90;
    if (key == slot.volProbeKey && !verboseDue) return;
    slot.volProbeKey = key;
    slot.volLoggedAt = slot.calls;
    std::string each;
    for (unsigned i = 0; i < slot.volProbeCount && i < 8; ++i) {
        const float* p = &pairing[i * 4];
        const float* f = &info[i * 4];
        const double scale = std::cbrt(std::fabs(double(p[3])));
        char one[240];
        if (p[2] == 4) {
            std::snprintf(one, sizeof(one), "; #%u skipped at the call", i);
        } else if (p[2] == 3 || f[0] < -0.5f) {
            std::snprintf(one, sizeof(one),
                          "; #%u (group %u): its world matrix can't be inverted or isn't affine, or the camera can't "
                          "be inverted (world matrix scale %.3g: "
                          "all zero? a wrong offset, stride or layout?)",
                          i, slot.volProbeGroups[i], scale);
        } else {
            char world[64] = "no frame before", camera[48] = "";
            if (p[2] != 1 && p[2] != 5 && p[2] != 7)
                std::snprintf(world, sizeof(world), "%.3f units a frame against the world", p[1]);
            if (f[3] >= 0) std::snprintf(camera, sizeof(camera), ", %.3f against the camera", f[3]);
            std::snprintf(one, sizeof(one), "; #%u (group %u): %.1f units away, %s%s, world matrix scale %.3f%s%s", i,
                          slot.volProbeGroups[i], f[2], world, camera, scale,
                          f[0] > 1.5f ? ", through a view that isn't affine (inverted whole)" : "",
                          p[2] == 2   ? " (moved further than allowed: no frame before)"
                          : p[2] == 5 ? " (no one-to-one pair)"
                          : p[2] == 7 ? " (its parent has no pair)"
                                      : "");
        }
        each += one;
    }
    char limit[64];
    if (slot.volProbeMaxMove > 0)
        std::snprintf(limit, sizeof(limit), "%.3g units", slot.volProbeMaxMove);
    else
        std::snprintf(limit, sizeof(limit), "%.0f times its size", double(kDefaultMoveRadii));
    logf(
        "vectors: %s: view %d (%s): volumes (read back %llu calls late): %u in the set, %d paired (%d through a "
        "parent, %d through the "
        "general inverse), %d moved further than %s a frame, %d without a pair, %d with a matrix that can't be used%s",
        mod, view, purpose_text(purpose), slot.calls - slot.volCopiedAt, slot.volProbeCount, paired, throughParent,
        general, jumped, limit, unpaired, noInverse, each.c_str());
}

}  // namespace vectors_impl

}  // namespace simqvfr::vectors
