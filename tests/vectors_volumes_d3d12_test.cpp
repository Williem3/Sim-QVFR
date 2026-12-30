// The vector helper's moving volumes on D3D12 (engine/d3d12_volumes.h) against D3D11's (vectors_service/volumes.cpp):
// the same scenes through SqvfrHost::vectors_make with api 0 on a D3D11 WARP device and api 1 on a D3D12 WARP device,
// each against the analytic answer (vectors_service_test/common.h, namespace vol) and against each other. The scenes:
// the four shapes (the frame before handed as numbers, in an upload-heap buffer, in a default buffer resting as a
// constant buffer, column-major), a wheel nested in a body (the smaller wins), the core's own frame before over two
// frames, pairing by nearest through parents with the wheels' order swapped, the move limit, the head box rule and a
// view without volumes (byte for byte as before). Every numeric rung has a control that must fail.
#include <d3d12.h>
#include <dxgi1_4.h>

#include <memory>

#include "engine/d3d12_vectors.h"
#include "engine/d3d12_volumes.h"
#include "vectors_service_test/common.h"

namespace {

using namespace vol;

// The D3D11 output's hash over every scene, as the release before the D3D12 volumes made it (D3D11 must stay bit for
// bit), and the D3D12 vectors of a view without volumes (byte for byte as before).
constexpr uint64_t kD3d11Hash = 0xff94b39590cd0734ull;
constexpr uint64_t kD3d12NoVolumesHash = 0x7e8b6b1c2dfc0e48ull;

struct Rig12 {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    UINT64 value = 0;
    std::vector<ComPtr<ID3D12Resource>> keep;  // uploads alive until the next flush
    ComPtr<ID3D12InfoQueue> iq;                // the debug layer's messages (none without Graphics Tools)
    bool gpuValidation = false;                // GPU-based validation on

    bool init() {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> warp;
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
            debug->EnableDebugLayer();
            ComPtr<ID3D12Debug1> d1;
            if (SUCCEEDED(debug.As(&d1))) d1->SetEnableGPUBasedValidation(TRUE), gpuValidation = true;
        }
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
            return false;
        device.As(&iq);
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
               SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
               SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                                   IID_PPV_ARGS(&list))) &&
               SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    // The debug layer's errors so far (the first few printed), cleared; -1 without the debug layer.
    int errors() {
        if (!iq) return -1;
        int n = 0;
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            iq->GetMessage(i, m, &len);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                if (n < 6) std::printf("     debug layer: %s\n", m->pDescription);
                ++n;
            }
        }
        iq->ClearStoredMessages();
        return n;
    }
    bool flush() {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++value);
        while (fence->GetCompletedValue() < value) {
            if (device->GetDeviceRemovedReason() != S_OK) return false;
            fence->SetEventOnCompletion(value, event);
            WaitForSingleObject(event, 5000);
        }
        keep.clear();
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    }
    ComPtr<ID3D12Resource> buffer(D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES hp{type};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes, rd.Height = 1, rd.DepthOrArraySize = 1, rd.MipLevels = 1, rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r));
        return r;
    }
    ComPtr<ID3D12Resource> upload(const void* data, size_t bytes) {
        ComPtr<ID3D12Resource> u =
            buffer(D3D12_HEAP_TYPE_UPLOAD, (bytes + 255) / 256 * 256, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* p = nullptr;
        const D3D12_RANGE none{0, 0};
        if (u && SUCCEEDED(u->Map(0, &none, &p))) {
            std::memcpy(p, data, bytes);
            u->Unmap(0, nullptr);
        }
        return u;
    }
    void barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER br{};
        br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        br.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
        list->ResourceBarrier(1, &br);
    }
    // A view's depth as vol::depth_of makes it (the view at kOX, kOY), R32_FLOAT, resting as a shader resource.
    ComPtr<ID3D12Resource> depth(const Lens& L, const std::vector<float>& d) {
        const unsigned tw = L.w + 2 * kOX, th = L.h + 2 * kOY, pitch = (tw * 4 + 255) / 256 * 256;
        std::vector<unsigned char> texels(static_cast<size_t>(pitch) * th, 0);
        for (unsigned row = 0; row < L.h; ++row)
            std::memcpy(&texels[(row + kOY) * pitch + (kOX) * 4], &d[row * L.w], L.w * 4);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = tw, rd.Height = th, rd.DepthOrArraySize = 1, rd.MipLevels = 1, rd.SampleDesc.Count = 1;
        rd.Format = DXGI_FORMAT_R32_FLOAT;
        ComPtr<ID3D12Resource> t;
        device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&t));
        ComPtr<ID3D12Resource> u = upload(texels.data(), texels.size());
        D3D12_TEXTURE_COPY_LOCATION dst{t.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{u.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, tw, th, 1, pitch};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(t.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        keep.push_back(u);
        flush();
        return t;
    }
    // The R16G16_FLOAT vectors (resting in NON_PIXEL_SHADER_RESOURCE) read back after the list ran.
    std::vector<float> read(ID3D12Resource* motion) {
        std::vector<float> out;
        if (!motion) return out;
        const D3D12_RESOURCE_DESC d = motion->GetDesc();
        const UINT w = static_cast<UINT>(d.Width), h = d.Height, pitch = (w * 4 + 255) / 256 * 256;
        ComPtr<ID3D12Resource> rb =
            buffer(D3D12_HEAP_TYPE_READBACK, static_cast<UINT64>(pitch) * h, D3D12_RESOURCE_STATE_COPY_DEST);
        barrier(motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{motion, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION dst{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16_FLOAT, w, h, 1, pitch};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(motion, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (!flush()) return out;
        void* p = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(pitch) * h};
        if (FAILED(rb->Map(0, &all, &p))) return out;
        out.resize(static_cast<size_t>(w) * h * 2);
        for (UINT row = 0; row < h; ++row) {
            const auto* line =
                reinterpret_cast<const DirectX::PackedVector::HALF*>(static_cast<char*>(p) + row * pitch);
            for (UINT i = 0; i < 2 * w; ++i)
                out[row * 2 * w + i] = DirectX::PackedVector::XMConvertHalfToFloat(line[i]);
        }
        const D3D12_RANGE none{0, 0};
        rb->Unmap(0, &none);
        return out;
    }
};

// A matrix buffer's bytes as vol::matrix_buffer lays them out (volume i at offset + i x stride).
std::vector<float> matrix_bytes(const std::vector<double>& m, unsigned offset, unsigned stride, bool columnMajor) {
    const size_t n = m.size() / 16;
    unsigned bytes = static_cast<unsigned>(offset + (n ? (n - 1) * stride + 64 : 64));
    bytes = (bytes + 15) / 16 * 16;
    std::vector<float> data(bytes / 4, 0.0f);
    for (size_t v = 0; v < n; ++v)
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                data[(offset + v * stride) / 4 + (columnMajor ? j * 4 + i : i * 4 + j)] =
                    static_cast<float>(m[v * 16 + i * 4 + j]);
    return data;
}

uint64_t hash_floats(const std::vector<float>& v, uint64_t h) {
    return simqvfr::vectors::fnv(v.data(), v.size() * sizeof(float), h);
}

// The largest difference between two sets of vectors over the pixels `which` keeps (object: inside a volume with a
// frame before; world: outside every one), by the analytic scene.
struct Apart {
    double object = 0, world = 0;
    int objectPixels = 0, worldPixels = 0;
};
Apart apart(const std::vector<float>& a, const std::vector<float>& b, const TView& t, const std::vector<TVol>& vols,
            const std::vector<float>& depth) {
    Apart r;
    if (a.size() != b.size() || a.size() != static_cast<size_t>(t.L.w) * t.L.h * 2) {
        r.object = r.world = 1e9;
        return r;
    }
    M4 inv;
    dlss::invert(drawn(t), inv);
    for (unsigned row = 0; row < t.L.h; ++row)
        for (unsigned col = 0; col < t.L.w; ++col) {
            double ex, ey;
            int which;
            if (!expect(t, inv, vols, depth, col, row, ex, ey, which)) continue;
            const size_t i = (static_cast<size_t>(row) * t.L.w + col) * 2;
            const double d = std::hypot(double(a[i]) - b[i], double(a[i + 1]) - b[i + 1]);
            if (which >= 0)
                r.object = (std::max)(r.object, d), ++r.objectPixels;
            else
                r.world = (std::max)(r.world, d), ++r.worldPixels;
        }
    return r;
}

// D3D12 against D3D11 on the volumes' pixels: the same shader on the same constants (tolerance 0.001 px; WARP gives 0
// unless the constants differ). The world's pixels come from two different world passes: each is checked against the
// analytic answer instead (vgate).
constexpr double kCrossTolerance = 0.001;

struct Both {
    std::vector<float> d11, d12;
    SqvfrVectorsOut o11{}, o12{};
};

// One call through each API: `call` made for D3D11 (its depth `tex11`); the D3D12 call is the same struct with api 1,
// its depth `tex12`, and `edit12` for what differs (buffers).
Both run_both(Rig& rig, Rig12& r12, const SqvfrHost& h, Call& call, ID3D12Resource* tex12,
              const std::function<void(SqvfrVectorsView&)>& edit12 = nullptr) {
    Both b;
    b.o11 = sqvfr::sized<SqvfrVectorsOut>();
    b.o12 = sqvfr::sized<SqvfrVectorsOut>();
    if (h.vectors_make(&h, rig.context.Get(), &call.in, &b.o11) == 1) b.d11 = read_vectors(rig, b.o11.motionTexture);
    SqvfrVectorsView in12 = call.in;
    in12.api = 1;
    in12.depth = tex12;
    in12.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (edit12) edit12(in12);
    if (h.vectors_make(&h, r12.list.Get(), &in12, &b.o12) == 1)
        b.d12 = r12.read(static_cast<ID3D12Resource*>(b.o12.motionTexture));
    else
        r12.flush();
    return b;
}

// A scene's three rungs: D3D11 and D3D12 each against the analytic answer on the objects, and against each other.
void judge(const char* scene, const Both& b, const TView& t, const std::vector<TVol>& vols,
           const std::vector<float>& depth, int minObjectPixels, double minLargest = 1) {
    const Errors e11 = compare(b.d11, t, vols, depth), e12 = compare(b.d12, t, vols, depth);
    char rung[200], also[96];
    std::snprintf(also, sizeof(also), " pixels=%d", e11.objectPixels);
    std::snprintf(rung, sizeof(rung), "volumes d3d12: %s (D3D11, the objects)", scene);
    vgate(rung, e11.object, e11.objectLargest, e11.objectPixels >= minObjectPixels && e11.objectLargest > minLargest,
          also);
    std::snprintf(also, sizeof(also), " pixels=%d", e12.objectPixels);
    std::snprintf(rung, sizeof(rung), "volumes d3d12: %s (D3D12, the objects)", scene);
    vgate(rung, e12.object, e12.objectLargest, e12.objectPixels >= minObjectPixels && e12.objectLargest > minLargest,
          also);
    std::snprintf(rung, sizeof(rung), "volumes d3d12: %s (D3D12, the world past the silhouettes)", scene);
    vgate(rung, e12.world, e12.largest, e12.worldPixels > 100);
    const Apart a = apart(b.d11, b.d12, t, vols, depth);
    char line[320];
    const bool pass = a.object <= kCrossTolerance && a.objectPixels >= minObjectPixels;
    std::snprintf(line, sizeof(line),
                  "volumes d3d12 gate %s: D3D12 against D3D11 on the objects: maxDiff=%.6f px tol=%.3f pixels=%d "
                  "(the world's pass: %.4f px apart) -> %s",
                  scene, a.object, kCrossTolerance, a.objectPixels, a.world,
                  pass ? "PASS" : "CHECK (D3D12's volumes off D3D11's)");
    check(pass, line);
    check(b.o12.volumesTaken == b.o11.volumesTaken && b.o12.volumesSkipped == b.o11.volumesSkipped &&
              b.o12.volumesWithBefore == b.o11.volumesWithBefore,
          (std::string("volumes d3d12: ") + scene + ": the counts at the call match D3D11's").c_str());
}
// The control: D3D12 with the volumes left out against D3D11 with them: must be far apart on the objects.
void cross_control(const char* scene, const std::vector<float>& d11, const std::vector<float>& d12none, const TView& t,
                   const std::vector<TVol>& vols, const std::vector<float>& depth) {
    const Apart a = apart(d11, d12none, t, vols, depth);
    char line[256];
    std::snprintf(line, sizeof(line),
                  "volumes d3d12 gate %s control (D3D12 without the volumes): maxDiff=%.4f px tol=%.3f -> %s", scene,
                  a.object, kCrossTolerance, a.object > kCrossTolerance ? "FAIL as it must" : "PASSED (can't tell)");
    check(a.object > kCrossTolerance, line);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring log = temp_path(L"sim-qvfr-vectors-volumes-d3d12-test.log");
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());
    simqvfr::vectors::session_ended();
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    Rig rig;
    Rig12 r12;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &rig.device,
                                 nullptr, &rig.context)) ||
        !r12.init()) {
        check(false, "a D3D11 and a D3D12 WARP device");
        return test_result();
    }
    check(simqvfr::vectors::volume_shaders_wait(30000), "volumes d3d12: the D3D11 volume shaders compiled");
    check(simqvfr::d3d12_volumes::shaders_wait(30000), "volumes d3d12: the D3D12 volume shaders compiled");
    const double bg = 60;
    const Lens L{160, 120, -0.8, 0.8, 0.6, -0.6};
    TView t{L, view_of(cam(2, 1, 0, 0.1, 1.2, -0.3)), view_of(cam(0, 0, 0, 0, 1.2, 0.1)), lens_projection(L, 0, 0.1),
            lens_projection(L, 0, 0.1)};
    t.jx = 0.3, t.jy = -0.2;
    const auto four = [&]() {
        std::vector<TVol> v;
        v.push_back(volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.8f, 0.5f, 1.2f, world_of(pose(10, 0, 0, -2.2, 1.0, -7)),
                           world_of(pose(5, 0, 0, -2.0, 1.0, -7.5))));
        v.push_back(volume(SQVFR_VOLUME_ELLIPSOID, 0.1f, 0, 0, 0.9f, 0.6f, 0.7f, world_of(pose(0, 20, 0, 0.0, 2.2, -8)),
                           world_of(pose(0, 12, 5, 0.2, 2.1, -8.3))));
        v.push_back(volume(SQVFR_VOLUME_CAPSULE, 0, 0, 0, 0.4f, 0.6f, 0, world_of(pose(30, 0, 10, 2.0, 1.0, -6)),
                           world_of(pose(20, 0, 0, 2.3, 1.1, -6.2))));
        v.push_back(volume(SQVFR_VOLUME_CYLINDER, 0, 0, 0, 0.45f, 0.3f, 0, world_of(pose(-20, 0, 0, 0.3, 0.3, -5.5)),
                           world_of(pose(-15, 10, 0, 0.1, 0.3, -5.6))));
        return v;
    };
    uint64_t hash11 = 1469598103934665603ull;

    // 1-3. The four shapes, the frame before handed: as numbers; in a buffer (offset 16, stride 80: D3D11 a shader
    // resource buffer, D3D12 an upload-heap buffer in GENERIC_READ); in a constant buffer stored column-major (D3D12 a
    // default buffer resting in VERTEX_AND_CONSTANT_BUFFER, said in volumeBufferState).
    {
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        for (int mode = 0; mode < 3; ++mode) {
            Call call;
            make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
            ComPtr<ID3D11Buffer> now, before;
            ComPtr<ID3D12Resource> now12, before12;
            const bool column = mode == 2;
            const unsigned offset = column ? 0 : 16, stride = column ? 64 : 80;
            const D3D12_RESOURCE_STATES cbState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
            if (mode > 0) {
                const UINT bind = column ? D3D11_BIND_CONSTANT_BUFFER : D3D11_BIND_SHADER_RESOURCE;
                now = matrix_buffer(rig, call.now, offset, stride, column, bind);
                before = matrix_buffer(rig, call.before, offset, stride, column, bind);
                const std::vector<float> bn = matrix_bytes(call.now, offset, stride, column),
                                         bb = matrix_bytes(call.before, offset, stride, column);
                if (!column) {
                    now12 = r12.upload(bn.data(), bn.size() * 4), before12 = r12.upload(bb.data(), bb.size() * 4);
                } else {  // default buffers, filled by a copy, resting as constant buffers
                    for (int which = 0; which < 2; ++which) {
                        ComPtr<ID3D12Resource>* pair = which == 0 ? std::addressof(now12) : std::addressof(before12);
                        const std::vector<float>& src = which == 0 ? bn : bb;
                        *pair = r12.buffer(D3D12_HEAP_TYPE_DEFAULT, (src.size() * 4 + 255) / 256 * 256,
                                           D3D12_RESOURCE_STATE_COMMON);
                        ComPtr<ID3D12Resource> u = r12.upload(src.data(), src.size() * 4);
                        r12.barrier(pair->Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                        r12.list->CopyBufferRegion(pair->Get(), 0, u.Get(), 0, src.size() * 4);
                        r12.barrier(pair->Get(), D3D12_RESOURCE_STATE_COPY_DEST, cbState);
                        r12.keep.push_back(u);
                    }
                    r12.flush();
                }
                call.in.volumeMatrices = call.in.volumeMatricesBefore = nullptr;
                call.in.volumeBuffer = now.Get(), call.in.volumeBufferBefore = before.Get();
                call.in.volumeOffset = offset, call.in.volumeStride = stride;
                call.in.volumeLayout = column ? SQVFR_VECTORS_CAMERA_COLUMN_MAJOR : 0;
            }
            const char* modeName = mode == 0   ? "the four shapes, numbers"
                                   : mode == 1 ? "the four shapes, an upload-heap buffer"
                                               : "the four shapes, a constant buffer column-major";
            const Both b = run_both(rig, r12, h, call, tex12.Get(), [&](SqvfrVectorsView& in) {
                if (mode == 0) return;
                in.volumeBuffer = now12.Get(), in.volumeBufferBefore = before12.Get();
                if (column) in.volumeBufferState = in.volumeBufferBeforeState = static_cast<int32_t>(cbState);
            });
            judge(modeName, b, t, vols, depth, 400);
            hash11 = hash_floats(b.d11, hash11);
            if (mode == 0) {
                Call none = call;
                none.in.volumeCount = 0;
                const Both n = run_both(rig, r12, h, none, tex12.Get());
                cross_control(modeName, b.d11, n.d12, t, vols, depth);
                // No volumes: D3D12's vectors byte for byte as before.
                const uint64_t nh = hash_floats(n.d12, 1469598103934665603ull);
                char line[200];
                std::snprintf(line, sizeof(line),
                              "volumes d3d12 gate no volumes: D3D12 vectors hash=%016llx want=%016llx -> %s",
                              static_cast<unsigned long long>(nh), static_cast<unsigned long long>(kD3d12NoVolumesHash),
                              nh == kD3d12NoVolumesHash ? "PASS" : "CHECK (the vectors without volumes changed)");
                check(nh == kD3d12NoVolumesHash, line);
            }
        }
    }

    // 4. A wheel nested in a body's volume, spinning: where both hold a point the wheel (smaller) wins.
    {
        const Pose bodyNow = pose(15, 0, 0, -0.5, 0.6, -7), bodyWas = pose(12, 0, 0, -0.2, 0.6, -7.4);
        const auto onBody = [](const Pose& body, double angle) {
            Pose w = spun(body, angle);
            const double local[3] = {1.0, -0.25, -1.2};
            for (int i = 0; i < 3; ++i)
                w.T[i] = body.T[i] + body.R[i][0] * local[0] + body.R[i][1] * local[1] + body.R[i][2] * local[2];
            return w;
        };
        TVol body = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 1.15f, 0.6f, 2.1f, world_of(bodyNow), world_of(bodyWas));
        TVol wheel = volume(SQVFR_VOLUME_CYLINDER, 0, 0, 0, 0.33f, 0.13f, 0, world_of(onBody(bodyNow, 1.6)),
                            world_of(onBody(bodyWas, 0.5)));
        TVol bodySurface = body, wheelSurface = wheel;
        bodySurface.e[0] = 1.0f, bodySurface.e[1] = 0.5f, bodySurface.e[2] = 2.0f;
        wheelSurface.e[0] = 0.31f, wheelSurface.e[1] = 0.12f;
        TView side = t;
        side.V = view_of(cam(40, -5, 0, 2.5, 1.5, -2.5)), side.Vb = view_of(cam(39, -5, 0, 2.5, 1.5, -2.4));
        const std::vector<float> depth = render_depth(side, {bodySurface, wheelSurface}, 1.0, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        const std::vector<TVol> vols = {body, wheel};
        Call call;
        make_call(call, tex.Get(), side, vols, SQVFR_VECTORS_UPSCALER, 2, true);
        const Both b = run_both(rig, r12, h, call, tex12.Get());
        judge("a wheel nested in a body (the smaller wins)", b, side, vols, depth, 200);
        hash11 = hash_floats(b.d11, hash11);
        Call bodyOnly;
        make_call(bodyOnly, tex.Get(), side, {body}, SQVFR_VECTORS_UPSCALER, 2, true);
        const Both c = run_both(rig, r12, h, bodyOnly, tex12.Get());
        const Errors ce = compare(c.d12, side, vols, depth);
        control("volumes d3d12: nested, the wheel's volume left out (D3D12)", ce.per[1],
                compare(b.d12, side, vols, depth).perLargest[1]);
    }

    // 5. The core's own frame before over two frames (by index): the first frame has none (the world's vectors on the
    // objects, as without volumes), the second pairs. Frame generation's purpose, view 1.
    {
        std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        simqvfr::vectors::frame_ended();
        std::vector<TVol> first = vols;
        for (TVol& v : first) v.now = v.before;
        Call call;
        make_call(call, tex.Get(), t, first, SQVFR_VECTORS_FRAMEGEN, 1, false);
        const Both f1 = run_both(rig, r12, h, call, tex12.Get());
        Call none = call;
        none.in.volumeCount = 0;
        const Both n1 = run_both(rig, r12, h, none, tex12.Get());
        const bool same12 = f1.d12 == n1.d12 && !f1.d12.empty(), same11 = f1.d11 == n1.d11 && !f1.d11.empty();
        check(same11 && same12 && f1.o12.volumesWithBefore == 0 && f1.o11.volumesWithBefore == 0,
              "volumes d3d12: the core's own copy, the first frame: no frame before, the vectors as without volumes "
              "(D3D11 and D3D12)");
        // (the second, different input in this frame above is the no-volumes call: it leaves the chain empty, so
        // the first frame is made again to start it)
        simqvfr::vectors::frame_ended();
        run_both(rig, r12, h, call, tex12.Get());
        simqvfr::vectors::frame_ended();
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_FRAMEGEN, 1, false);
        const Both f2 = run_both(rig, r12, h, call, tex12.Get());
        judge("the core's own frame before (frame 2, by index)", f2, t, vols, depth, 400);
        hash11 = hash_floats(f2.d11, hash11);
        // Control: a gap (two frames ended) has no frame before: the world's vectors on the objects.
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::frame_ended();
        const Both g = run_both(rig, r12, h, call, tex12.Get());
        cross_control("the core's own frame before after a gap", f2.d11, g.d12, t, vols, depth);
        check(g.o12.volumesWithBefore == 0, "volumes d3d12: after a gap: no frame before (D3D12)");
    }

    // 6. Pairing by nearest through parents: a vehicle 1.67 units a frame with two wheels of one group 2.7 apart, the
    // wheels' order swapped between the frames (by index or by nearest in the world: wrong pairs). Control: no parents.
    {
        const double step = 1.67;
        const Pose now = pose(0, 0, 0, 0.5, 0.6, -7), was = pose(0, 0, 0, 0.5 - step, 0.6, -7);
        const auto vehicle = [&](bool swapped, bool atBefore) {
            TVol body = volume(SQVFR_VOLUME_BOX, 0, 0, 0, 2.3f, 0.7f, 1.0f, world_of(now), world_of(was));
            body.group = 10;
            const auto wheel = [&](double lx) {
                TVol w = volume(SQVFR_VOLUME_CYLINDER, static_cast<float>(lx), -0.35f, 0.95f, 0.34f, 0.13f, 0,
                                world_of(now), world_of(was));
                w.ax[0] = 0, w.ax[2] = 1;
                w.group = 20;
                return w;
            };
            std::vector<TVol> v = {body, wheel(swapped ? -1.35 : 1.35), wheel(swapped ? 1.35 : -1.35)};
            if (atBefore)
                for (TVol& x : v) x.now = x.before;
            return v;
        };
        std::vector<TVol> surf = vehicle(false, false);
        surf[0].e[0] = 2.2f, surf[0].e[1] = 0.6f, surf[0].e[2] = 0.85f;
        for (int i = 1; i < 3; ++i) surf[i].e[0] = 0.31f, surf[i].e[1] = 0.11f;
        const std::vector<float> depth = render_depth(t, surf, 1.0, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        const auto twoFrames = [&](bool parents) {
            Both last;
            for (int frame = 0; frame < 2; ++frame) {
                simqvfr::vectors::frame_ended();
                Call call;
                make_call(call, tex.Get(), t, vehicle(frame == 1, frame == 0), SQVFR_VECTORS_UPSCALER, 3, false);
                call.in.volumeFlags = SQVFR_VECTORS_VOLUMES_PAIR_NEAREST;
                if (parents) call.volumes[1].parent = call.volumes[2].parent = 1;
                call.in.volumes = call.volumes.data();
                last = run_both(rig, r12, h, call, tex12.Get());
            }
            return last;
        };
        const std::vector<TVol> vols = vehicle(true, false);
        const Both b = twoFrames(true);
        judge("pairing by nearest through parents (the wheels swapped)", b, t, vols, depth, 300);
        hash11 = hash_floats(b.d11, hash11);
        const Both c = twoFrames(false);
        const Errors ce = compare(c.d12, t, vols, depth);
        control("volumes d3d12: pairing by nearest without parents (D3D12)", (std::max)(ce.per[1], ce.per[2]),
                (std::max)(compare(b.d12, t, vols, depth).perLargest[1], 1.0));
    }

    // 7. The move limit: a pair further apart than volumeMaxMove counts as no frame before (the world's vectors), on
    // both APIs alike; the late counts say it.
    {
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        Call call;
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 1, true);
        call.in.volumeMaxMove = 0.05f;
        Both b;
        for (int i = 0; i < 6; ++i) {  // a few calls: the late counts come back
            simqvfr::vectors::frame_ended();
            b = run_both(rig, r12, h, call, tex12.Get());
        }
        Call none = call;
        none.in.volumeCount = 0;
        const Both n = run_both(rig, r12, h, none, tex12.Get());
        const Apart a = apart(b.d12, n.d12, t, vols, depth);
        char line[300];
        const bool pass = a.object == 0 && b.o12.volumesJumped == 4 && b.o11.volumesJumped == 4;
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate the move limit (0.05 units): D3D12 against no volumes on the objects %.4f "
                      "px; jumped D3D12 %d, D3D11 %d (late %d / %d calls) -> %s",
                      a.object, b.o12.volumesJumped, b.o11.volumesJumped, b.o12.volumesLateCalls,
                      b.o11.volumesLateCalls, pass ? "PASS" : "CHECK");
        check(pass, line);
        hash11 = hash_floats(b.d11, hash11);
        // Control: the default limit pairs them all.
        call.in.volumeMaxMove = 0;
        Both d;
        for (int i = 0; i < 6; ++i) {
            simqvfr::vectors::frame_ended();
            d = run_both(rig, r12, h, call, tex12.Get());
        }
        const bool noneJump = d.o12.volumesJumped == 0 && d.o11.volumesJumped == 0 && d.o12.volumesPaired == 4;
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate the move limit control (the default limit): jumped D3D12 %d, D3D11 %d "
                      "(paired %d, %d) -> %s",
                      d.o12.volumesJumped, d.o11.volumesJumped, d.o12.volumesPaired, d.o11.volumesPaired,
                      noneJump ? "FAIL as it must (none jump)" : "PASSED (can't tell)");
        check(noneJump, line);
    }

    // 8. The head box on D3D12 (in the view space about the eye, as D3D12's world pass tests it): a volume inside it
    // keeps the head box's vectors; with SQVFR_VOLUME_OVER_HEAD_BOX it takes its own motion.
    {
        TView still = t;
        still.Vb = still.V;  // the camera still: the head box's vectors and the world's are 0
        std::vector<TVol> vols = {volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.3f, 0.2f, 0.3f,
                                         world_of(pose(10, 0, 0, 0.1, 1.15, -1.3)),
                                         world_of(pose(0, 0, 0, 0.2, 1.15, -1.4)))};
        const std::vector<float> depth = render_depth(still, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        const auto run12 = [&](uint32_t flags) {
            Call call;
            make_call(call, tex.Get(), still, vols, SQVFR_VECTORS_UPSCALER, 0, true);
            call.volumes[0].flags = flags;
            call.in.volumes = call.volumes.data();
            SqvfrVectorsView in = call.in;
            in.api = 1, in.depth = tex12.Get();
            in.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            in.headBoxOn = 1;
            for (float& b : in.headBox) b = 3.0f;
            in.projectionForward = 1;
            SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
            std::vector<float> got;
            if (h.vectors_make(&h, r12.list.Get(), &in, &out) == 1)
                got = r12.read(static_cast<ID3D12Resource*>(out.motionTexture));
            return got;
        };
        const std::vector<float> over = run12(SQVFR_VOLUME_OVER_HEAD_BOX), under = run12(0);
        const Errors e = compare(over, still, vols, depth);
        std::vector<TVol> noVols;
        const Errors u = compare(under, still, noVols, depth);
        char also[64];
        std::snprintf(also, sizeof(also), " pixels=%d", e.objectPixels);
        vgate("volumes d3d12: over the head box (SQVFR_VOLUME_OVER_HEAD_BOX, D3D12)", e.object, e.objectLargest,
              e.objectPixels > 100 && e.objectLargest > 1, also);
        vgate("volumes d3d12: the head box wins (D3D12: the volume's pixels keep the box's 0)", u.all, 0.0,
              !under.empty());
        control("volumes d3d12: the head box wins", compare(under, still, vols, depth).object, e.objectLargest);
    }

    // 10. The internal entry (d3d12_volumes::apply) as the multi-view service's MSAA route calls it: onto a vector
    // texture of the caller's (the world's vectors already in it), the camera on the GPU (view and projection of both
    // frames in one buffer, the frame before's at other offsets), the matrices of both frames in one buffer (world at
    // +0, the frame before's at +64 of a 256-byte block). Against D3D12's own call with numbers (scene 1). Control:
    // the frame before's camera at this frame's offsets (this frame's camera stands for both).
    {
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        Call call;
        make_call(call, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 2, true);
        const Both ref = run_both(rig, r12, h, call, tex12.Get());  // (D3D12 with numbers: the reference)
        // The world's vectors without volumes, copied into a texture of ours that can be a render target.
        Call none = call;
        none.in.volumeCount = 0;
        SqvfrVectorsView in0 = none.in;
        in0.api = 1, in0.depth = tex12.Get(), in0.view = 3;
        in0.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        SqvfrVectorsOut o0 = sqvfr::sized<SqvfrVectorsOut>();
        h.vectors_make(&h, r12.list.Get(), &in0, &o0);
        auto* world = static_cast<ID3D12Resource*>(o0.motionTexture);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC md = world->GetDesc();
        md.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const auto ours = [&]() {
            ComPtr<ID3D12Resource> m;
            r12.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&m));
            r12.barrier(world, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            r12.list->CopyResource(m.Get(), world);
            r12.barrier(world, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            r12.barrier(m.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            return m;
        };
        // The camera: view now at 0, projection now at 64, view before at 128, projection before at 192 (floats).
        std::vector<float> cams(64 * 4, 0.0f);
        for (int i = 0; i < 16; ++i) {
            cams[i] = static_cast<float>(t.V[i]), cams[16 + i] = static_cast<float>(t.P[i]);
            cams[32 + i] = static_cast<float>(t.Vb[i]), cams[48 + i] = static_cast<float>(t.Pb[i]);
        }
        const ComPtr<ID3D12Resource> camBuf = r12.upload(cams.data(), cams.size() * 4);
        // The matrices: block i at i x 256, world at +0, the frame before's at +64.
        std::vector<float> blocks(vols.size() * 64, 0.0f);
        for (size_t v = 0; v < vols.size(); ++v)
            for (int i = 0; i < 16; ++i)
                blocks[v * 64 + i] = static_cast<float>(call.now[v * 16 + i]),
                                blocks[v * 64 + 16 + i] = static_cast<float>(call.before[v * 16 + i]);
        const ComPtr<ID3D12Resource> matBuf = r12.upload(blocks.data(), blocks.size() * 4);
        const auto applied = [&](bool beforeOffsets, simqvfr::d3d12_volumes::Result& res) {
            const ComPtr<ID3D12Resource> m = ours();
            SqvfrVectorsView in = call.in;
            in.api = 1, in.view = 2;
            in.depth = tex12.Get();
            in.depthState = in0.depthState;
            in.volumeMatrices = in.volumeMatricesBefore = nullptr;
            in.volumeBuffer = in.volumeBufferBefore = matBuf.Get();
            in.volumeOffset = 0, in.volumeStride = 256;
            in.cameraBuffer = camBuf.Get();
            in.viewOffset = 0, in.projectionOffset = 64;
            in.projectionForward = 1;
            for (double* mm : {in.viewMatrix, in.projection, in.viewMatrixBefore, in.projectionBefore})
                for (int i = 0; i < 16; ++i) mm[i] = NAN;  // (not read on this path)
            simqvfr::d3d12_volumes::Target tg;
            tg.list = r12.list.Get();
            tg.motion = m.Get();
            tg.motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            tg.frame = 1000, tg.serial = 0;
            tg.volumeOffsetBefore = 64;
            if (beforeOffsets)
                tg.viewOffsetBefore = 128, tg.projectionOffsetBefore = 192;
            else
                in.cameraBufferBefore = camBuf.Get();  // (at this frame's offsets: this frame's camera for both)
            simqvfr::d3d12_volumes::apply("a mod", in, tg, &res);
            return r12.read(m.Get());
        };
        simqvfr::d3d12_volumes::Result res;
        const std::vector<float> got = applied(true, res);
        const Errors e = compare(got, t, vols, depth);
        char also[64];
        std::snprintf(also, sizeof(also), " pixels=%d", e.objectPixels);
        vgate("volumes d3d12: apply() onto the caller's vectors, the camera on the GPU (one buffer, both frames)",
              e.object, e.objectLargest, res.drawn && res.taken == 4 && e.objectPixels > 400, also);
        const Apart a = apart(ref.d12, got, t, vols, depth);
        char line[300];
        const double tol = 0.01;  // (the GPU camera's floats against the numbers' two-float views)
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate apply() with GPU cameras against make() with numbers: maxDiff=%.6f px "
                      "tol=%.2f pixels=%d -> %s",
                      a.object, tol, a.objectPixels, a.object <= tol ? "PASS" : "CHECK");
        check(a.object <= tol && a.objectPixels > 400, line);
        simqvfr::d3d12_volumes::Result res2;
        const std::vector<float> same = applied(false, res2);
        control("volumes d3d12: apply() without the frame before's camera offsets",
                compare(same, t, vols, depth).object, e.objectLargest);
    }

    // 9. Bad input skips the volumes and leaves the vectors byte for byte as without them; no volume memory until a
    // call hands volumes that are taken.
    {
        simqvfr::vectors::session_ended();
        const std::vector<TVol> vols = four();
        const std::vector<float> depth = render_depth(t, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        Call none;
        make_call(none, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
        none.in.volumeCount = 0;
        const uint64_t vramBefore = simqvfr::d3d12_vectors::vram_bytes();
        const uint64_t volumesBefore = simqvfr::d3d12_volumes::vram_bytes();  // (retired objects, not yet let go)
        const Both n = run_both(rig, r12, h, none, tex12.Get());
        const bool noMemory = simqvfr::d3d12_volumes::vram_bytes() <= volumesBefore;
        Call bad;
        make_call(bad, tex.Get(), t, vols, SQVFR_VECTORS_UPSCALER, 0, true);
        bad.volumes[0].size = 8;  // an element size outside 40-4096: none taken
        bad.in.volumes = bad.volumes.data();
        const Both b = run_both(rig, r12, h, bad, tex12.Get());
        check(!n.d12.empty() && b.d12 == n.d12 && b.o12.volumesTaken == 0 && b.o12.volumesSkipped == 4 && noMemory &&
                  simqvfr::d3d12_volumes::vram_bytes() <= volumesBefore,
              "volumes d3d12: bad input (an element size of 8): none taken, the vectors byte for byte as without "
              "volumes, no volume memory");
        check(simqvfr::d3d12_vectors::vram_bytes() >= vramBefore,
              "volumes d3d12: the world's textures as without volumes");
        check(log_has(log,
                      "volumes: the first volume's size 8 (the array's stride) is outside 40 to 4096 bytes: none "
                      "taken"),
              "volumes d3d12: the bad input said, in D3D11's words");
    }

    // Scenes 11-17 go through d3d12_volumes::apply onto a texture of ours (the world's vectors copied in).
    const auto world_copy = [&](ID3D12Resource* depth12, const Call& base, D3D12_RESOURCE_FLAGS flags) {
        SqvfrVectorsView in0 = base.in;
        in0.api = 1, in0.depth = depth12, in0.view = 3, in0.purpose = SQVFR_VECTORS_UPSCALER, in0.volumeCount = 0;
        in0.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        SqvfrVectorsOut o0 = sqvfr::sized<SqvfrVectorsOut>();
        h.vectors_make(&h, r12.list.Get(), &in0, &o0);
        auto* world = static_cast<ID3D12Resource*>(o0.motionTexture);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC md = world->GetDesc();
        md.Flags = flags;
        ComPtr<ID3D12Resource> m;
        r12.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&m));
        r12.barrier(world, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        r12.list->CopyResource(m.Get(), world);
        r12.barrier(world, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        r12.barrier(m.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        return m;
    };
    int debugSeen = 0;  // the debug layer's errors of every scene but the control that makes one on purpose
    const D3D12_RESOURCE_FLAGS rtFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto as12 = [&](const Call& c, ID3D12Resource* depth12) {
        SqvfrVectorsView in = c.in;
        in.api = 1, in.depth = depth12;
        in.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return in;
    };
    const auto target = [&](ID3D12Resource* motion, unsigned long long frame) {
        simqvfr::d3d12_volumes::Target tg;
        tg.list = r12.list.Get();
        tg.motion = motion;
        tg.motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        tg.frame = frame;
        return tg;
    };
    const std::vector<TVol> fourVols = four();
    const std::vector<float> fourDepth = render_depth(t, fourVols, 0.97, bg);
    const ComPtr<ID3D11Texture2D> fourTex = depth_of(rig, L, fourDepth);
    const ComPtr<ID3D12Resource> fourTex12 = r12.depth(L, fourDepth);
    Call fourCall;
    make_call(fourCall, fourTex.Get(), t, fourVols, SQVFR_VECTORS_UPSCALER, 1, true);

    // 11. A list that isn't DIRECT (a compute list): none taken, said. Control: a direct list draws them.
    {
        ComPtr<ID3D12CommandAllocator> ca;
        ComPtr<ID3D12GraphicsCommandList> cc;
        r12.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&ca));
        r12.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, ca.Get(), nullptr, IID_PPV_ARGS(&cc));
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Target tg = target(m.Get(), 2000);
        tg.list = cc.Get();
        simqvfr::d3d12_volumes::Result rc, rd;
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), tg, &rc);
        cc->Close();
        tg.list = r12.list.Get();
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), tg, &rd);
        r12.flush();
        check(!rc.drawn && rc.taken == 0 &&
                  log_has(log, "the list isn't a DIRECT list (type 2): the volumes are graphics work: none taken"),
              "volumes d3d12: a compute list: none taken, said");
        check(rd.drawn, "volumes d3d12: a compute list control: a direct list draws them -> FAIL as it must");
    }

    // 12. A vectors' texture that can't be a render target: none taken, said. Control: the same with the flag.
    {
        const ComPtr<ID3D12Resource> plain =
            world_copy(fourTex12.Get(), fourCall, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        simqvfr::d3d12_volumes::Result ra, rb;
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), target(plain.Get(), 2001), &ra);
        const ComPtr<ID3D12Resource> rt = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), target(rt.Get(), 2002), &rb);
        r12.flush();
        check(!ra.drawn && log_has(log, "the vectors' texture can't take them"),
              "volumes d3d12: a vectors' texture without ALLOW_RENDER_TARGET: none taken, said");
        check(rb.drawn, "volumes d3d12: the vectors' texture control: with the flag they are drawn -> FAIL as it must");
    }

    // 13. The depth resting in DEPTH_WRITE (a real transition to a shader resource and back, not a read bit added):
    // the same vectors as from a depth resting as a shader resource, and the debug layer says nothing. Control: the
    // same depth handed as resting in PIXEL_SHADER_RESOURCE (a wrong state): the debug layer sees it.
    {
        debugSeen += (std::max)(0, r12.errors());  // (the scenes before)
        D3D12_RESOURCE_DESC dd = fourTex12->GetDesc();
        dd.Format = DXGI_FORMAT_R32_TYPELESS, dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        ComPtr<ID3D12Resource> dw;
        r12.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&dw));
        const D3D12_RESOURCE_STATES srvState =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        r12.barrier(fourTex12.Get(), srvState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        r12.list->CopyResource(dw.Get(), fourTex12.Get());
        r12.barrier(fourTex12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, srvState);
        r12.barrier(dw.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        r12.flush();
        const ComPtr<ID3D12Resource> ref = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Result r0, r1;
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), target(ref.Get(), 2003), &r0);
        const std::vector<float> want = r12.read(ref.Get());
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        SqvfrVectorsView in = as12(fourCall, dw.Get());
        in.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_DEPTH_WRITE);
        simqvfr::d3d12_volumes::apply("a mod", in, target(m.Get(), 2004), &r1);
        const std::vector<float> got = r12.read(m.Get());
        const int e = r12.errors();
        debugSeen += (std::max)(0, e);
        char line[260];
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate depth in DEPTH_WRITE: drawn=%d, the same vectors as from a shader-resource "
                      "depth=%d, debug layer errors=%d -> %s",
                      r1.drawn ? 1 : 0, got == want ? 1 : 0, e,
                      r1.drawn && !got.empty() && got == want && e == 0 ? "PASS" : "CHECK");
        check(r1.drawn && !got.empty() && got == want && e == 0, line);
        const ComPtr<ID3D12Resource> m2 = world_copy(fourTex12.Get(), fourCall, rtFlags);
        in.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);  // (a wrong state)
        simqvfr::d3d12_volumes::apply("a mod", in, target(m2.Get(), 2005), &r1);
        r12.flush();
        const int ce = r12.errors();
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate depth in DEPTH_WRITE control (handed as PIXEL_SHADER_RESOURCE): debug layer "
                      "errors=%d -> %s",
                      ce, ce > 0 ? "FAIL as it must" : "PASSED (can't tell)");
        check(ce > 0, line);
    }

    // 14. The rings with the frame counter not moving: calls on one list in one frame write the constants and
    // descriptor rings until the next would overwrite what a call that may still be running reads: refused, said.
    // With the caller's fence the entries come back once it passed (the frame still not moving); without one
    // they don't (the control).
    {
        const auto many = [&](const simqvfr::d3d12_volumes::Target& tg, int n, int& drawn) {
            drawn = 0;
            for (int i = 0; i < n; ++i) {
                simqvfr::d3d12_volumes::Result rr;
                simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), tg, &rr);
                drawn += rr.drawn ? 1 : 0;
            }
        };
        simqvfr::vectors::session_ended();
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        int drawn = 0, after = 0;
        many(target(m.Get(), 5000), 400, drawn);
        r12.flush();
        many(target(m.Get(), 5000), 1, after);
        const bool said = log_has(log, "the constants or descriptor ring would be overwritten");
        char line[260];
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate rings, frame not moving, no fence: %d of 400 calls drawn, refused said=%d; "
                      "after the list ran %d drawn -> %s",
                      drawn, said ? 1 : 0, after, drawn > 0 && drawn < 400 && said && after == 0 ? "PASS" : "CHECK");
        check(drawn > 0 && drawn < 400 && said && after == 0, line);
        simqvfr::vectors::session_ended();
        const ComPtr<ID3D12Resource> m2 = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Target tg = target(m2.Get(), 6000);
        tg.fence = r12.fence.Get(), tg.fenceValue = r12.value + 1;  // (what the next flush signals)
        int fenced = 0, fencedAfter = 0;
        many(tg, 400, fenced);
        r12.flush();
        tg.fenceValue = r12.value + 1;
        many(tg, 1, fencedAfter);
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate rings with the caller's fence: %d of 400 calls drawn before it passed, after "
                      "it passed %d drawn (the frame not moving) -> %s",
                      fenced, fencedAfter, fenced < 400 && fencedAfter == 1 ? "PASS" : "CHECK");
        check(fenced < 400 && fencedAfter == 1, line);
        r12.flush();
        simqvfr::vectors::session_ended();
    }

    // 15. View sizes changing within one list (six sizes, four depth targets kept): the evicted ones are retired, not
    // let go, while the list may still run (the bytes held grow); let go once the frames are past (they shrink), and
    // the list runs without a debug layer error. Control: one frame on, nothing is let go yet.
    {
        debugSeen += (std::max)(0, r12.errors());  // (the scenes before, but 13's control)
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        uint64_t b4 = 0;
        for (int i = 0; i < 6; ++i) {
            SqvfrVectorsView in = as12(fourCall, fourTex12.Get());
            in.rect[2] = static_cast<int32_t>(L.w) - 10 * i, in.rect[3] = static_cast<int32_t>(L.h) - 8 * i;
            simqvfr::d3d12_volumes::Result rr;
            simqvfr::d3d12_volumes::apply("a mod", in, target(m.Get(), 7000), &rr);
            if (i == 3) b4 = simqvfr::d3d12_volumes::vram_bytes();
        }
        const uint64_t b6 = simqvfr::d3d12_volumes::vram_bytes();
        const bool ran = r12.flush() && r12.device->GetDeviceRemovedReason() == S_OK;
        const int e = r12.errors();
        debugSeen += (std::max)(0, e);
        simqvfr::d3d12_volumes::Result rr;
        simqvfr::vectors::frame_ended();  // (one core frame on)
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), target(m.Get(), 7001), &rr);
        const uint64_t oneOn = simqvfr::d3d12_volumes::vram_bytes();
        for (int f = 0; f < 8; ++f) simqvfr::vectors::frame_ended();  // (past the 8 frames)
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), target(m.Get(), 7009), &rr);
        const uint64_t past = simqvfr::d3d12_volumes::vram_bytes();
        r12.flush();
        char line[300];
        const bool pass = b6 > b4 && ran && e == 0 && past < oneOn;
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate view sizes changing in one list: bytes after 4 sizes %llu, after 6 %llu "
                      "(evicted kept), the list ran=%d, debug errors=%d; one frame on %llu, past the frames %llu -> %s",
                      static_cast<unsigned long long>(b4), static_cast<unsigned long long>(b6), ran ? 1 : 0, e,
                      static_cast<unsigned long long>(oneOn), static_cast<unsigned long long>(past),
                      pass ? "PASS" : "CHECK");
        check(pass, line);
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate view sizes control: one frame on, nothing let go (%llu >= %llu) -> %s",
                      static_cast<unsigned long long>(oneOn), static_cast<unsigned long long>(b6),
                      oneOn >= b6 ? "FAIL as it must (still held)" : "PASSED (let go too early)");
        check(oneOn >= b6, line);
    }

    // 18. A fence value that has already passed (here the one the last flush signalled) can't tell when the list is
    // done: the call counts by frames (said once), so with the frame not moving the rings stay refused after the list
    // ran. Control: a pending value (the next flush's) is let go once the list ran.
    {
        const auto many = [&](const simqvfr::d3d12_volumes::Target& tg, int n, int& drawn, bool& byFence) {
            drawn = 0, byFence = false;
            for (int i = 0; i < n; ++i) {
                simqvfr::d3d12_volumes::Result rr;
                simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), tg, &rr);
                drawn += rr.drawn ? 1 : 0, byFence = byFence || rr.byFence;
            }
        };
        int drawn = 0, after = 0;
        bool fenced = true, fencedAfter = true;
        simqvfr::vectors::session_ended();
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Target tg = target(m.Get(), 9000);
        tg.fence = r12.fence.Get(), tg.fenceValue = r12.value;  // (passed)
        many(tg, 400, drawn, fenced);
        r12.flush();
        many(tg, 1, after, fencedAfter);
        const bool said = log_has(log, "has already passed (completed");
        char line[300];
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate a fence value already passed: by the fence=%d, %d of 400 drawn, after the "
                      "list ran %d drawn (the frame not moving), said=%d -> %s",
                      fenced ? 1 : 0, drawn, after, said ? 1 : 0,
                      !fenced && drawn < 400 && after == 0 && said ? "PASS" : "CHECK");
        check(!fenced && drawn < 400 && after == 0 && said, line);
        simqvfr::vectors::session_ended();
        const ComPtr<ID3D12Resource> m2 = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Target tp = target(m2.Get(), 9100);
        tp.fence = r12.fence.Get(), tp.fenceValue = r12.value + 1;  // (pending: the next flush's)
        many(tp, 400, drawn, fenced);
        r12.flush();
        tp.fenceValue = r12.value + 1;
        many(tp, 1, after, fencedAfter);
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate a fence value already passed control (a pending one): by the fence=%d, "
                      "after the list ran %d drawn -> %s",
                      fenced ? 1 : 0, after,
                      fenced && after == 1 ? "FAIL as it must (let go by the fence)" : "PASSED (can't tell)");
        check(fenced && after == 1, line);
        r12.flush();
    }

    // 19. Eight pending fences kept: a ninth while none of them passed counts by frames (said). Control: once one of
    // the eight passed, a new fence takes its place (counted by its fence).
    {
        simqvfr::vectors::session_ended();
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        std::vector<ComPtr<ID3D12Fence>> fences(10);
        for (auto& f : fences) r12.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
        simqvfr::d3d12_volumes::Result rr;
        bool eightFenced = true;
        for (int i = 0; i < 9; ++i) {
            simqvfr::d3d12_volumes::Target tg = target(m.Get(), 9200);
            tg.fence = fences[i].Get(), tg.fenceValue = 1;
            simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), tg, &rr);
            if (i < 8) eightFenced = eightFenced && rr.byFence;
        }
        const bool ninth = !rr.byFence && rr.drawn;
        const bool said = log_has(log, "a ninth fence while the eight kept are all still pending");
        char line[260];
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate a ninth pending fence: the eight by their fences=%d, the ninth by frames=%d, "
                      "said=%d -> %s",
                      eightFenced ? 1 : 0, ninth ? 1 : 0, said ? 1 : 0,
                      eightFenced && ninth && said ? "PASS" : "CHECK");
        check(eightFenced && ninth && said, line);
        fences[0]->Signal(1);  // (one of the eight passed)
        simqvfr::d3d12_volumes::Target tg = target(m.Get(), 9200);
        tg.fence = fences[9].Get(), tg.fenceValue = 1;
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), tg, &rr);
        std::snprintf(
            line, sizeof(line),
            "volumes d3d12 gate a ninth pending fence control: one of the eight passed, the new fence kept=%d "
            "-> %s",
            rr.byFence ? 1 : 0, rr.byFence ? "FAIL as it must" : "PASSED (can't tell)");
        check(rr.byFence, line);
        for (auto& f : fences) f->Signal(1);
        r12.flush();
    }

    // 20. The GPU cameras' copies in steady state without a fence: a call a frame for 40 frames, each drawn but the
    // first (no camera before), the pool reused. Control: the same 40 calls with the core's frames not moving: the
    // copies can't come back, and the pool runs out (said).
    {
        std::vector<float> cams(64 * 4, 0.0f);
        for (int i = 0; i < 16; ++i) {
            cams[i] = static_cast<float>(t.V[i]), cams[16 + i] = static_cast<float>(t.P[i]);
            cams[32 + i] = static_cast<float>(t.Vb[i]), cams[48 + i] = static_cast<float>(t.Pb[i]);
        }
        const ComPtr<ID3D12Resource> camBuf = r12.upload(cams.data(), cams.size() * 4);
        const auto calls = [&](int view, bool frames) {
            simqvfr::vectors::session_ended();
            const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
            int drawn = 0;
            for (int i = 0; i < 40; ++i) {
                if (frames) simqvfr::vectors::frame_ended();
                SqvfrVectorsView in = as12(fourCall, fourTex12.Get());
                in.view = view, in.purpose = SQVFR_VECTORS_FRAMEGEN;
                in.cameraBuffer = camBuf.Get(), in.viewOffset = 0, in.projectionOffset = 64, in.projectionForward = 1;
                simqvfr::d3d12_volumes::Result rr;
                simqvfr::d3d12_volumes::apply("a mod", in, target(m.Get(), 9300 + static_cast<unsigned>(i)), &rr);
                drawn += rr.drawn ? 1 : 0;
                if (i % 8 == 7) r12.flush();
            }
            r12.flush();
            return drawn;
        };
        const int steady = calls(1, true);
        const int stuck = calls(0, false);
        const bool said = log_has(log, "the GPU cameras' copies couldn't be had (32 in use?)");
        char line[260];
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate camera copies in steady state, no fence: %d of 40 drawn -> %s", steady,
                      steady == 39 ? "PASS" : "CHECK");
        check(steady == 39, line);
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate camera copies control (the frames not moving): %d of 40 drawn, the pool ran "
                      "out said=%d -> %s",
                      stuck, said ? 1 : 0, stuck < 39 && said ? "FAIL as it must" : "PASSED (can't tell)");
        check(stuck < 39 && said, line);
    }

    // 21. The memory guard's shed, twice, and the session's end. A shed retires what is live (live 0, the bytes kept
    // until the GPU is done); a second shed changes nothing (no growth). The session's end retires everything; let go
    // after the 8 frames. Controls: before the shed there is something live; one frame after the end it still waits.
    {
        simqvfr::vectors::session_ended();
        for (int f = 0; f < 9; ++f) simqvfr::vectors::frame_ended();  // (what earlier scenes retired, let go)
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Result rr;
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), target(m.Get(), 9400), &rr);
        r12.flush();
        const uint64_t live0 = simqvfr::d3d12_volumes::live_bytes(), all0 = simqvfr::d3d12_volumes::vram_bytes();
        simqvfr::d3d12_vectors::shed_memory();
        const uint64_t live1 = simqvfr::d3d12_volumes::live_bytes(), all1 = simqvfr::d3d12_volumes::vram_bytes();
        simqvfr::d3d12_vectors::shed_memory();
        const uint64_t all2 = simqvfr::d3d12_volumes::vram_bytes();
        char line[320];
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate shed twice: live %llu -> %llu, held %llu -> %llu -> %llu (the second shed "
                      "the same) -> %s",
                      static_cast<unsigned long long>(live0), static_cast<unsigned long long>(live1),
                      static_cast<unsigned long long>(all0), static_cast<unsigned long long>(all1),
                      static_cast<unsigned long long>(all2),
                      live1 == 0 && all2 == all1 && all1 <= all0 ? "PASS" : "CHECK");
        check(live1 == 0 && all2 == all1 && all1 <= all0, line);
        std::snprintf(line, sizeof(line), "volumes d3d12 gate shed control: before it %llu bytes live -> %s",
                      static_cast<unsigned long long>(live0), live0 > 0 ? "FAIL as it must" : "PASSED (can't tell)");
        check(live0 > 0, line);
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), target(m.Get(), 9401), &rr);
        r12.flush();
        simqvfr::vectors::session_ended();
        const uint64_t waiting = simqvfr::d3d12_volumes::vram_bytes(), liveEnd = simqvfr::d3d12_volumes::live_bytes();
        simqvfr::vectors::frame_ended();
        const uint64_t oneOn = simqvfr::d3d12_volumes::vram_bytes();
        for (int f = 0; f < 8; ++f) simqvfr::vectors::frame_ended();
        const uint64_t gone = simqvfr::d3d12_volumes::vram_bytes();
        std::snprintf(
            line, sizeof(line), "volumes d3d12 gate session end: live %llu, waiting %llu; past the frames %llu -> %s",
            static_cast<unsigned long long>(liveEnd), static_cast<unsigned long long>(waiting),
            static_cast<unsigned long long>(gone), liveEnd == 0 && waiting > 0 && gone == 0 ? "PASS" : "CHECK");
        check(liveEnd == 0 && waiting > 0 && gone == 0, line);
        std::snprintf(
            line, sizeof(line), "volumes d3d12 gate session end control: one frame on %llu still waiting -> %s",
            static_cast<unsigned long long>(oneOn), oneOn == waiting ? "FAIL as it must" : "PASSED (let go early)");
        check(oneOn == waiting, line);
    }

    // 22. A typed depth (D32_FLOAT) takes no shader view: refused, said. Control: the same as R32_TYPELESS is drawn.
    {
        const auto depthOf = [&](DXGI_FORMAT f) {
            D3D12_RESOURCE_DESC dd = fourTex12->GetDesc();
            dd.Format = f, dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_CLEAR_VALUE c{};
            c.Format = DXGI_FORMAT_D32_FLOAT, c.DepthStencil.Depth = 0;
            ComPtr<ID3D12Resource> d;
            r12.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                f == DXGI_FORMAT_D32_FLOAT ? &c : nullptr, IID_PPV_ARGS(&d));
            return d;
        };
        const ComPtr<ID3D12Resource> typed = depthOf(DXGI_FORMAT_D32_FLOAT),
                                     typeless = depthOf(DXGI_FORMAT_R32_TYPELESS);
        {  // (the typeless one filled from the scene's depth, as scene 13's)
            const D3D12_RESOURCE_STATES srvState =
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            r12.barrier(typeless.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_DEST);
            r12.barrier(fourTex12.Get(), srvState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            r12.list->CopyResource(typeless.Get(), fourTex12.Get());
            r12.barrier(fourTex12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, srvState);
            r12.barrier(typeless.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        }
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Result ra, rb;
        SqvfrVectorsView in = as12(fourCall, typed.Get());
        in.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_DEPTH_WRITE);
        simqvfr::d3d12_volumes::apply("a mod", in, target(m.Get(), 9500), &ra);
        in.depth = typeless.Get();
        simqvfr::d3d12_volumes::apply("a mod", in, target(m.Get(), 9501), &rb);
        r12.flush();
        check(!ra.drawn && log_has(log, "the depth can't be read (format 40,"),
              "volumes d3d12: a typed D32_FLOAT depth: refused, said");
        check(rb.drawn, "volumes d3d12: a typed depth control: R32_TYPELESS is drawn -> FAIL as it must");
    }

    // 16. A matrix of NaNs on the GPU (not seen on the CPU): the late line says it can't be used (the probe's
    // sentinels are fields the shaders always write finite). Control: the same set without the NaN says 0.
    {
        const auto run16 = [&](int view, bool nan) {
            for (int frame = 0; frame < 5; ++frame) {
                simqvfr::vectors::frame_ended();
                Call c = fourCall;
                std::vector<float> nowF = matrix_bytes(c.now, 0, 64, false),
                                   beforeF = matrix_bytes(c.before, 0, 64, false);
                if (nan)
                    for (int i = 0; i < 16; ++i) nowF[32 + i] = NAN;  // (volume 2's world matrix)
                const ComPtr<ID3D12Resource> bn = r12.upload(nowF.data(), nowF.size() * 4),
                                             bb = r12.upload(beforeF.data(), beforeF.size() * 4);
                SqvfrVectorsView in = as12(c, fourTex12.Get());
                in.view = view, in.purpose = SQVFR_VECTORS_FRAMEGEN;
                in.volumes = c.volumes.data();
                in.volumeMatrices = in.volumeMatricesBefore = nullptr;
                in.volumeBuffer = bn.Get(), in.volumeBufferBefore = bb.Get(), in.volumeStride = 64;
                SqvfrVectorsOut o = sqvfr::sized<SqvfrVectorsOut>();
                h.vectors_make(&h, r12.list.Get(), &in, &o);
                r12.keep.push_back(bn), r12.keep.push_back(bb);
                r12.flush();
            }
        };
        simqvfr::vectors::session_ended();  // (the scenes above counted frames of their own on apply's path)
        run16(3, true);
        run16(2, false);
        const bool said =
            log_line_has(log, "view 3 (frame generation): volumes (read back", "1 with a matrix that can't be used");
        check(said, "volumes d3d12: a matrix of NaNs on the GPU: the late line says 1 can't be used");
        const bool none =
            log_line_has(log, "view 2 (frame generation): volumes (read back", "0 with a matrix that can't be used");
        check(none, "volumes d3d12: the late line control: the same without the NaN says 0 -> FAIL as it must");
    }

    // 17. apply() with the head: (a) its motion taken out (headRel, headInv; the head here is the camera, so the
    // objects' vectors less the world's); control: without them the world's motion is left in. (b) the box in the
    // tracking space (headInv, headPos; x right, y up, z back): a volume 1 unit ahead inside a box reaching 1.5 to the
    // front keeps the vectors handed (0, a still camera); with SQVFR_VOLUME_OVER_HEAD_BOX it takes its own motion;
    // control: the box reaching 1.5 to the back instead (the volume ahead is outside it) gives the volume's motion.
    {
        M4 inv;
        dlss::invert(t.V, inv);
        const M4 rel = dlss::mul(inv, t.Vb);
        const ComPtr<ID3D12Resource> m = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Target tg = target(m.Get(), 8000);
        tg.headRel = rel.data(), tg.headInv = inv.data();
        for (int i = 0; i < 3; ++i) tg.headPos[i] = inv[12 + i];
        simqvfr::d3d12_volumes::Result ra;
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), tg, &ra);
        const Errors e = compare(r12.read(m.Get()), t, fourVols, fourDepth, true);
        char also[64];
        std::snprintf(also, sizeof(also), " pixels=%d", e.objectPixels);
        vgate("volumes d3d12: apply() with the head's motion taken out", e.object, e.objectLargest,
              ra.drawn && e.objectPixels > 400 && e.objectLargest > 1, also);
        const ComPtr<ID3D12Resource> m2 = world_copy(fourTex12.Get(), fourCall, rtFlags);
        simqvfr::d3d12_volumes::Result rb;
        simqvfr::d3d12_volumes::apply("a mod", as12(fourCall, fourTex12.Get()), target(m2.Get(), 8001), &rb);
        control("volumes d3d12: apply() with the head's motion taken out",
                compare(r12.read(m2.Get()), t, fourVols, fourDepth, true).object, e.objectLargest);

        TView still = t;
        still.Vb = still.V;
        std::vector<TVol> vols = {volume(SQVFR_VOLUME_BOX, 0, 0, 0, 0.3f, 0.2f, 0.3f,
                                         world_of(pose(10, 0, 0, 0.1, 1.15, -1.3)),
                                         world_of(pose(0, 0, 0, 0.2, 1.15, -1.4)))};
        const std::vector<float> depth = render_depth(still, vols, 0.97, bg);
        const ComPtr<ID3D11Texture2D> tex = depth_of(rig, L, depth);
        const ComPtr<ID3D12Resource> tex12 = r12.depth(L, depth);
        M4 sinv;
        dlss::invert(still.V, sinv);
        const auto boxed = [&](uint32_t flags, float front, float back, unsigned long long frame) {
            Call c;
            make_call(c, tex.Get(), still, vols, SQVFR_VECTORS_UPSCALER, 2, true);
            c.volumes[0].flags = flags;
            c.in.volumes = c.volumes.data();
            const ComPtr<ID3D12Resource> mm = world_copy(tex12.Get(), c, rtFlags);
            SqvfrVectorsView in = as12(c, tex12.Get());
            in.headBoxOn = 1;
            in.headBox[0] = in.headBox[1] = in.headBox[2] = in.headBox[3] = 3.0f;
            in.headBox[4] = front, in.headBox[5] = back;
            simqvfr::d3d12_volumes::Target bt = target(mm.Get(), frame);
            bt.headInv = sinv.data();
            for (int i = 0; i < 3; ++i) bt.headPos[i] = sinv[12 + i];
            simqvfr::d3d12_volumes::Result rr;
            simqvfr::d3d12_volumes::apply("a mod", in, bt, &rr);
            return r12.read(mm.Get());
        };
        const std::vector<float> under = boxed(0, 1.5f, 0.2f, 8100),
                                 over = boxed(SQVFR_VOLUME_OVER_HEAD_BOX, 1.5f, 0.2f, 8101),
                                 behind = boxed(0, 0.2f, 1.5f, 8102);
        const Errors eo = compare(over, still, vols, depth);
        std::snprintf(also, sizeof(also), " pixels=%d", eo.objectPixels);
        vgate("volumes d3d12: apply(), the tracking-space head box: over it (SQVFR_VOLUME_OVER_HEAD_BOX)", eo.object,
              eo.objectLargest, eo.objectPixels > 100 && eo.objectLargest > 1, also);
        const std::vector<TVol> noVols;
        vgate("volumes d3d12: apply(), the tracking-space head box wins (the vectors handed kept)",
              compare(under, still, noVols, depth).all, 0.0, !under.empty());
        control("volumes d3d12: apply(), the tracking-space head box reaching to the back",
                compare(behind, still, noVols, depth).all, eo.objectLargest);
    }

    // The D3D12 debug layer over every scene above (the states handed, our barriers, the bindings).
    {
        const int last = r12.errors();
        const int e = last < 0 ? -1 : debugSeen + last;
        char line[200];
        std::snprintf(line, sizeof(line),
                      "volumes d3d12 gate debug layer: errors=%d over every scene (but 13's control) -> %s", e,
                      e == 0  ? (r12.gpuValidation ? "PASS (GPU-based validation on)" : "PASS")
                      : e < 0 ? "CHECK (no debug layer on this PC: nothing seen)"
                              : "CHECK");
        check(e == 0, line);
    }
    // The D3D11 output over every scene above, bit for bit as before the D3D12 volumes.
    {
        char line[200];
        std::snprintf(line, sizeof(line), "volumes d3d12 gate D3D11 unchanged: hash=%016llx want=%016llx -> %s",
                      static_cast<unsigned long long>(hash11), static_cast<unsigned long long>(kD3d11Hash),
                      hash11 == kD3d11Hash ? "PASS" : "CHECK (D3D11's volume output changed)");
        check(hash11 == kD3d11Hash, line);
    }
    simqvfr::vectors::session_ended();
    return test_result();
}
