// mod_api_test: the moving volumes on D3D12 (api 1) as a mod built before them meets them. Volumes on D3D12 came with
// SqvfrVectorsView's D3D12 buffer states (volumeBufferState, volumeBufferBeforeState; appended 2026-12-29): a struct cut
// at their offset (1016 bytes) gets what it got before, its volumes ignored (the vectors byte for byte as without them,
// every count as then, nothing made). Control: this SDK's struct (1024 bytes) draws them.

#include <d3d12.h>
#include <dxgi1_4.h>

#include "common.h"
#include "engine/d3d12_volumes.h"

using namespace mod_api_test_impl;
using Microsoft::WRL::ComPtr;

namespace {

struct List12 {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0;
    bool init() {
        ComPtr<IDXGIFactory4> f;
        ComPtr<IDXGIAdapter> warp;
        D3D12_COMMAND_QUEUE_DESC qd{};
        return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && SUCCEEDED(f->EnumWarpAdapter(IID_PPV_ARGS(&warp))) &&
               SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) &&
               SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
               SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
               SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                                   IID_PPV_ARGS(&list))) &&
               SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    // Closed, run and waited for; false when the list couldn't be closed (it is reset either way).
    bool run() {
        const bool closed = SUCCEEDED(list->Close());
        if (closed) {
            ID3D12CommandList* lists[] = {list.Get()};
            queue->ExecuteCommandLists(1, lists);
            queue->Signal(fence.Get(), ++value);
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(value, e);
            WaitForSingleObject(e, 30000);
            CloseHandle(e);
        }
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        return closed;
    }
    ComPtr<ID3D12Resource> resource(const D3D12_RESOURCE_DESC& rd, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES s) {
        D3D12_HEAP_PROPERTIES hp{type};
        ComPtr<ID3D12Resource> r;
        device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, s, nullptr, IID_PPV_ARGS(&r));
        return r;
    }
    ComPtr<ID3D12Resource> buffer(UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES s) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes, rd.Height = 1, rd.DepthOrArraySize = 1, rd.MipLevels = 1, rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return resource(rd, type, s);
    }
    void barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER br{};
        br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        br.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
        list->ResourceBarrier(1, &br);
    }
    // `bytes` into a default-heap resource of ours through an upload buffer: buffer `dst` gets them at 0, a texture
    // through `footprint`.
    void fill(ID3D12Resource* dst, const void* data, UINT64 bytes, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* footprint,
              std::vector<ComPtr<ID3D12Resource>>& keep) {
        ComPtr<ID3D12Resource> up =
            buffer((bytes + 255) / 256 * 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* p = nullptr;
        const D3D12_RANGE none{0, 0};
        up->Map(0, &none, &p);
        std::memcpy(p, data, bytes);
        up->Unmap(0, nullptr);
        if (footprint) {
            D3D12_TEXTURE_COPY_LOCATION d{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION s{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            s.PlacedFootprint = *footprint;
            list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        } else {
            list->CopyBufferRegion(dst, 0, up.Get(), 0, bytes);
        }
        keep.push_back(up);
    }
};

}  // namespace

void host_vectors_volumes_d3d12_older_mod() {
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    List12 g;
    if (!g.init()) {
        check(false, "vectors_make d3d12 volumes older mod: a D3D12 WARP device");
        return;
    }
    check(simqvfr::d3d12_volumes::shaders_wait(30000), "vectors_make d3d12 volumes older mod: the shaders compiled");
    constexpr UINT W = 64, H = 64;
    std::vector<ComPtr<ID3D12Resource>> keep;
    // The depth: an object 5 m ahead in the middle, the background 50 m (reversed infinite: d = 0.1 / z).
    std::vector<float> d(W * H);
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) d[y * W + x] = 0.1f / (x >= 16 && x < 48 && y >= 16 && y < 48 ? 5.0f : 50.0f);
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = W, td.Height = H, td.DepthOrArraySize = 1, td.MipLevels = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    ComPtr<ID3D12Resource> depth = g.resource(td, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{0, {DXGI_FORMAT_R32_FLOAT, W, H, 1, W * 4}};
    g.fill(depth.Get(), d.data(), d.size() * 4, &fp, keep);
    g.barrier(depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // One box volume over the object, moved 0.2 m along x since the frame before: its matrices in a default buffer
    // resting in COMMON (now at 0, before at 64).
    const float now[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 5, 1};
    const float before[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -0.2f, 0, 5, 1};
    ComPtr<ID3D12Resource> mNow = g.buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    ComPtr<ID3D12Resource> mBefore = g.buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    g.fill(mNow.Get(), now, sizeof(now), nullptr, keep);
    g.fill(mBefore.Get(), before, sizeof(before), nullptr, keep);
    g.barrier(mNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    g.barrier(mBefore.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    g.run();
    keep.clear();

    SqvfrVectorsVolume vol = sqvfr::sized<SqvfrVectorsVolume>();
    vol.shape = SQVFR_VOLUME_BOX;
    vol.extents[0] = vol.extents[1] = 2.0f, vol.extents[2] = 0.5f;
    SqvfrVectorsView in = sqvfr::sized<SqvfrVectorsView>();
    in.api = 1, in.view = 0, in.purpose = SQVFR_VECTORS_UPSCALER;
    in.depth = depth.Get();
    in.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    in.rect[2] = W, in.rect[3] = H;
    in.depthTerms[1] = 0.1;
    const double ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const double proj[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0.1, 0};  // w = z, depth = 0.1 / z
    std::memcpy(in.viewMatrix, ident, sizeof(ident));
    std::memcpy(in.viewMatrixBefore, ident, sizeof(ident));
    std::memcpy(in.projection, proj, sizeof(proj));
    std::memcpy(in.projectionBefore, proj, sizeof(proj));
    in.volumes = &vol, in.volumeCount = 1;
    in.volumeBuffer = mNow.Get(), in.volumeBufferBefore = mBefore.Get();
    in.volumeStride = 64;

    // The vectors' bytes after one call (their list run); empty when the list couldn't be closed.
    SqvfrVectorsOut lastOut = sqvfr::sized<SqvfrVectorsOut>();
    const auto call = [&](const SqvfrVectorsView& v, int32_t& taken, int32_t& drawnX) {
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        std::vector<unsigned char> bytes;
        taken = -1;
        if (h.vectors_make(&h, g.list.Get(), &v, &out) != 1) return g.run(), bytes;
        taken = out.volumesTaken;
        lastOut = out;
        auto* m = static_cast<ID3D12Resource*>(out.motionTexture);
        ComPtr<ID3D12Resource> rb = g.buffer(256 * H, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        g.barrier(m, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION s{m, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION dl{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dl.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16_FLOAT, W, H, 1, 256};
        g.list->CopyTextureRegion(&dl, 0, 0, 0, &s, nullptr);
        g.barrier(m, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (!g.run()) return bytes;
        void* p = nullptr;
        const D3D12_RANGE all{0, 256 * H};
        rb->Map(0, &all, &p);
        bytes.assign(static_cast<unsigned char*>(p), static_cast<unsigned char*>(p) + 256 * H);
        const D3D12_RANGE none{0, 0};
        rb->Unmap(0, &none);
        // the vector at the object's centre, x in tenths of a pixel (half float)
        const uint16_t hx = *reinterpret_cast<const uint16_t*>(&bytes[32 * 256 + 32 * 4]);
        drawnX = hx;
        return bytes;
    };
    const auto logged = [](const char* text) {
        std::ifstream f(simqvfr::log_file(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), {}).find(text) != std::string::npos;
    };
    int32_t takenWhole = 0, takenCut = 0, takenNone = 0, cx = 0;
    simqvfr::vectors::session_ended();
    SqvfrVectorsView noVolumes = in;
    noVolumes.volumeCount = 0;
    const std::vector<unsigned char> none = call(noVolumes, takenNone, cx);
    const SqvfrVectorsOut noneOut = lastOut;
    // A mod built before the D3D12 volumes (its struct ends at 1016 bytes, garbage past it): its volumes are ignored
    // on D3D12 as they were then: the same vectors as without them, every count as before, nothing made.
    SqvfrVectorsView cut = in;
    cut.size = static_cast<uint32_t>(offsetof(SqvfrVectorsView, volumeBufferState));
    cut.volumeBufferState = cut.volumeBufferBeforeState = 0x7fffffff;  // (past its size: never read)
    const std::vector<unsigned char> older = call(cut, takenCut, cx);
    const SqvfrVectorsOut cutOut = lastOut;
    const bool nothingMade = simqvfr::d3d12_volumes::vram_bytes() == 0;
    const bool said = logged("built before the D3D12 volumes (1024 bytes): ignored on D3D12, as before");
    const bool asBefore = !older.empty() && older == none && cutOut.volumesTaken == 0 && cutOut.volumesSkipped == 0 &&
                          cutOut.volumesWithBefore == 0 && cutOut.volumesPaired == 0 && cutOut.volumesLateCalls == -1 &&
                          noneOut.volumesLateCalls == -1 && nothingMade;
    std::printf(
        "mod_api gate d3d12 volumes older mod: cut at %u bytes: the vectors as without volumes=%d, taken=%d skipped=%d "
        "late=%d, volume objects made=%d, said=%d -> %s\n",
        cut.size, older == none ? 1 : 0, cutOut.volumesTaken, cutOut.volumesSkipped, cutOut.volumesLateCalls,
        nothingMade ? 0 : 1, said ? 1 : 0, asBefore && said ? "PASS" : "CHECK");
    check(
        cut.size == 1016 && asBefore && said,
        "vectors_make d3d12 volumes: a view struct cut before the D3D12 volumes (1016 bytes) gets what it got before: "
        "its volumes ignored, the vectors byte for byte as without them, the counts 0 and late -1, nothing made");
    // Control: the struct of this SDK (1024 bytes) draws them.
    const std::vector<unsigned char> whole = call(in, takenWhole, cx);
    const bool drawn = !whole.empty() && whole != none && takenWhole == 1;
    std::printf(
        "mod_api gate d3d12 volumes older mod control: the whole struct (1024 bytes) taken=%d, its vectors "
        "differ=%d -> %s\n",
        takenWhole, whole != none ? 1 : 0, drawn ? "FAIL as it must (drawn)" : "PASSED (can't tell)");
    check(drawn, "vectors_make d3d12 volumes control: the whole struct's volumes drawn");
    // Its buffers' states read: COMMON (0) said as promoted, no barrier.
    check(logged("D3D12: the matrices copied on the list from the volume buffer in state 0x0 (COMMON: promoted, no "
                 "barrier); the frame before's in state 0x0"),
          "vectors_make d3d12 volumes: the buffers in COMMON copied by promotion, said");
    simqvfr::vectors::session_ended();
}
