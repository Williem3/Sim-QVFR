// [experiment] ace_multiview_shadow_dump: the textures a mask producer's focus redraw reads and writes, read back twice
// a session (10 s after the focus views first draw at the launch size; 3 s after the eyes first stand live below a 90%
// share) and written into the logs folder's captures folder, each eye's focus version beside the eye's. Our own list on
// the queue the core knows, after the frame's work; each subresource in the state the list that closed last left it
// (closed_state), moved to the copy source state and back; nothing made or kept while the key is 0.
#include "engine/multiview/shadow_dump.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/d3d12_multiview.h"
#include "probe/d3d11_capture.h"
#include "log.h"

#include <cmath>
#include <filesystem>
#include <fstream>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> shadowDumpOn{false};
namespace {

std::mutex dumpLock;
ID3D12Resource* dumpTex[3] = {};  // the producer's mask room, the depth room its focus redraw reads, its normals
int dumpsDone = 0;
uint64_t focusSeenMs = 0, liveSeenMs = 0;

uint64_t now_ms() {
    return GetTickCount64();
}
// One subresource as an image: a grey or colour picture of its first channels (BGRA, 8 bits).
bool to_bgra(DXGI_FORMAT f, const uint8_t* row0, UINT pitch, UINT w, UINT h, std::vector<uint8_t>& out) {
    out.assign(size_t(w) * h * 4, 255);
    std::vector<float> v(size_t(w) * h * 3, 0.0f);
    auto half = [](uint16_t x) {
        const uint32_t s = (x >> 15) & 1, e = (x >> 10) & 31, m = x & 1023;
        const float mag = e == 0    ? std::ldexp(static_cast<float>(m), -24)
                          : e == 31 ? 65504.0f
                                    : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
        return s ? -mag : mag;
    };
    for (UINT y = 0; y < h; ++y) {
        const uint8_t* p = row0 + size_t(y) * pitch;
        for (UINT x = 0; x < w; ++x) {
            float* c = &v[(size_t(y) * w + x) * 3];
            switch (f) {
                case DXGI_FORMAT_R16G16_UNORM: {
                    const uint16_t* q = reinterpret_cast<const uint16_t*>(p) + 2 * x;
                    c[0] = q[0] / 65535.0f, c[1] = q[1] / 65535.0f, c[2] = c[0];
                    break;
                }
                case DXGI_FORMAT_R32_FLOAT:
                case DXGI_FORMAT_R32_TYPELESS: {
                    const float d = reinterpret_cast<const float*>(p)[x];
                    c[0] = c[1] = c[2] = d;
                    break;
                }
                case DXGI_FORMAT_R16G16B16A16_FLOAT: {
                    const uint16_t* q = reinterpret_cast<const uint16_t*>(p) + 4 * x;
                    c[0] = half(q[0]), c[1] = half(q[1]), c[2] = half(q[2]);
                    break;
                }
                case DXGI_FORMAT_R16G16_FLOAT: {
                    const uint16_t* q = reinterpret_cast<const uint16_t*>(p) + 2 * x;
                    c[0] = half(q[0]), c[1] = half(q[1]), c[2] = 0;
                    break;
                }
                case DXGI_FORMAT_R10G10B10A2_UNORM: {
                    const uint32_t q = reinterpret_cast<const uint32_t*>(p)[x];
                    c[0] = (q & 1023) / 1023.0f, c[1] = (q >> 10 & 1023) / 1023.0f, c[2] = (q >> 20 & 1023) / 1023.0f;
                    break;
                }
                case DXGI_FORMAT_R8G8B8A8_UNORM:
                case DXGI_FORMAT_R8G8B8A8_TYPELESS:
                    c[0] = p[4 * x] / 255.0f, c[1] = p[4 * x + 1] / 255.0f, c[2] = p[4 * x + 2] / 255.0f;
                    break;
                default:
                    return false;
            }
        }
    }
    // (a depth or a signed vector: stretched over what the image holds, so its shape shows)
    float lo = 1e30f, hi = -1e30f;
    for (const float x : v)
        if (std::isfinite(x)) lo = std::min(lo, x), hi = std::max(hi, x);
    const bool stretch = f != DXGI_FORMAT_R16G16_UNORM && f != DXGI_FORMAT_R8G8B8A8_UNORM && hi > lo;
    for (size_t i = 0; i < size_t(w) * h; ++i)
        for (int k = 0; k < 3; ++k) {
            float x = v[i * 3 + k];
            if (stretch) x = (x - lo) / (hi - lo);
            out[i * 4 + 2 - k] =
                static_cast<uint8_t>(std::lround(std::clamp(std::isfinite(x) ? x : 0.0f, 0.0f, 1.0f) * 255));
        }
    return true;
}

struct Shot {
    ID3D12Resource* res = nullptr;
    UINT sub = 0;
    std::string name, where;
};

// The shots read back on our own list, written out; each file said once.
void dump_now(const Geometry& g, const char* when) {
    ID3D12Resource* tex[3];
    {
        std::lock_guard<std::mutex> lock(dumpLock);
        std::memcpy(tex, dumpTex, sizeof(tex));
    }
    const LiveEyes le = live_of(g);
    std::vector<Shot> shots;
    char where[192];
    std::snprintf(where, sizeof(where),
                  "the eyes' region %ux%u at x eye x %u (launch %ux%u), each focus view %ux%u at x eye x %u in slice 1",
                  le.on() ? le.w : g.eyeW, le.on() ? le.h : g.eyeH, le.on() ? le.w : g.eyeW, g.eyeW, g.eyeH, g.focusW,
                  g.focusH, g.focusW);
    const char* names[3] = {"mask", "depth", "normals"};
    for (int k = 0; k < 3; ++k) {
        if (!tex[k]) continue;
        Room r{};
        if (room_of(tex[k], &r)) {
            const UINT mips = std::max(1u, r.mips);
            for (const UINT mip : {0u, 2u}) {
                if (mip && (k != 1 || mips <= 2)) continue;  // (mip 2: the depth's, when it has one)
                shots.push_back({tex[k], mip, std::string(names[k]) + "-eyes-mip" + std::to_string(mip), where});
                if (ID3D12Resource* ft = focus_texture_of(tex[k]))
                    shots.push_back({ft, mip, std::string(names[k]) + "-focus-texture-mip" + std::to_string(mip),
                                     "a focus texture: the focus views side by side at its top left"});
                else
                    shots.push_back(
                        {tex[k], mips + mip, std::string(names[k]) + "-slice1-mip" + std::to_string(mip), where});
            }
        } else {
            shots.push_back({tex[k], 0, std::string(names[k]) + "-atlas", where});
        }
    }
    if (shots.empty() || !device || !queue) {
        logf("d3d12 multiview: shadow dump %s: nothing to read (%s)", when,
             shots.empty() ? "no mask producer's focus redraw seen yet" : "no queue");
        return;
    }
    Own own;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> l;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&l))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        logf("d3d12 multiview: shadow dump %s: our list not made", when);
        return;
    }
    struct Back {
        Shot shot;
        ComPtr<ID3D12Resource> rb;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    std::vector<Back> backs;
    for (const Shot& sh : shots) {
        D3D12_RESOURCE_STATES st{};
        if (!closed_state(sh.res, sh.sub, st)) {
            logf("d3d12 multiview: shadow dump %s: %s (%p sub %u) not read: its state after the last list isn't known",
                 when, sh.name.c_str(), static_cast<void*>(sh.res), sh.sub);
            continue;
        }
        const D3D12_RESOURCE_DESC d = real_desc(sh.res);
        if (d.SampleDesc.Count != 1 || (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
            logf("d3d12 multiview: shadow dump %s: %s not read: multisampled or a depth-stencil texture", when,
                 sh.name.c_str());
            continue;
        }
        Back b;
        b.shot = sh;
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&d, sh.sub, 1, 0, &b.fp, nullptr, nullptr, &bytes);
        b.format = d.Format;
        const D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     bytes,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_NONE};
        if (FAILED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&b.rb))))
            continue;
        b.fp.Offset = 0;
        D3D12_RESOURCE_BARRIER bar{};
        bar.Transition = {sh.res, sh.sub, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
        const bool move = st != D3D12_RESOURCE_STATE_COPY_SOURCE && st != D3D12_RESOURCE_STATE_COMMON;
        if (move) barrierOriginal(l.Get(), 1, &bar);
        D3D12_TEXTURE_COPY_LOCATION to{b.rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            from{sh.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        to.PlacedFootprint = b.fp;
        from.SubresourceIndex = sh.sub;
        copyRegionOriginal(l.Get(), &to, 0, 0, 0, &from, nullptr);
        std::swap(bar.Transition.StateBefore, bar.Transition.StateAfter);
        if (move) barrierOriginal(l.Get(), 1, &bar);
        backs.push_back(std::move(b));
    }
    l->Close();
    ID3D12CommandList* ours[] = {l.Get()};
    queue->ExecuteCommandLists(1, ours);
    queue->Signal(fence.Get(), 1);
    const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, done);
    WaitForSingleObject(done, 2000);
    CloseHandle(done);
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    for (Back& b : backs) {
        if (fence->GetCompletedValue() < 1) break;
        uint8_t* p = nullptr;
        if (FAILED(b.rb->Map(0, nullptr, reinterpret_cast<void**>(&p)))) continue;
        const UINT w = b.fp.Footprint.Width, h = b.fp.Footprint.Height, pitch = b.fp.Footprint.RowPitch;
        const std::string stem = std::string("shadow-") + when + "-" + b.shot.name;
        std::vector<uint8_t> bgra;
        std::filesystem::path file = dir / (stem + ".png");
        bool written = false;
        if (to_bgra(b.format, p, pitch, w, h, bgra)) {
            written = write_png_bgra(file.wstring(), bgra, w, h);
        } else {  // (a format with no picture of ours: the rows as read, the header in the line)
            file = dir / (stem + ".raw");
            std::ofstream o(file, std::ios::binary);
            o.write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(size_t(pitch) * h));
            written = static_cast<bool>(o);
        }
        b.rb->Unmap(0, nullptr);
        logf(
            "d3d12 multiview: shadow dump %s: %s: %ls (texture %p %ux%u fmt %d sub %u, row pitch %u%s; %s; live %ux%u "
            "of "
            "%ux%u)",
            when, written ? "written" : "NOT written", file.filename().c_str(), static_cast<void*>(b.shot.res), w, h,
            static_cast<int>(b.format), b.shot.sub, pitch, file.extension() == ".raw" ? ", raw rows" : "",
            b.shot.where.c_str(), le.on() ? le.w : g.eyeW, le.on() ? le.h : g.eyeH, g.eyeW, g.eyeH);
    }
}

}  // namespace

void shadow_dump_note(int kind, ID3D12Resource* r) {
    if (!shadowDumpOn.load(std::memory_order_relaxed) || kind < 0 || kind > 2 || !r) return;
    std::lock_guard<std::mutex> lock(dumpLock);
    dumpTex[kind] = r;
}
void shadow_dump_frame(const Geometry& g) {
    if (!shadowDumpOn.load(std::memory_order_relaxed)) return;
    const char* when = nullptr;
    {
        std::lock_guard<std::mutex> lock(dumpLock);
        if (dumpsDone >= 2 || !dumpTex[0]) return;
        const LiveEyes le = live_of(g);
        const uint64_t t = now_ms();
        if (!le.on()) {
            if (!focusSeenMs) focusSeenMs = t;
            if (dumpsDone == 0 && t - focusSeenMs >= 10000) when = "launch", dumpsDone = 1;
        } else if (le.fx() < 0.9) {
            if (!liveSeenMs) liveSeenMs = t;
            if (dumpsDone < 2 && t - liveSeenMs >= 3000) when = "live", dumpsDone = 2;
        }
    }
    if (when) dump_now(g, when);
}

}  // namespace impl

void set_shadow_dump(bool on) {
    if (impl::shadowDumpOn.exchange(on) != on)
        logf("d3d12 multiview: shadow dump %s (ace_multiview_shadow_dump=%d)",
             on ? "on: twice a session (10 s after the focus views first draw at the launch size, 3 s after the eyes "
                  "first stand live below 90%): the mask producer's mask, depth and normals read back into "
                  "logs\\captures"
                : "off",
             on ? 1 : 0);
}

}  // namespace simqvfr::mv12
