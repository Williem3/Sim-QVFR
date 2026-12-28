// [experiment] ace_multiview_shadow_dump: the textures of the focus views' shadow mask read back twice a session (10 s
// after the focus views first draw at the launch size; 3 s after the eyes first stand live below a 90% share) into the
// logs folder's captures folder. Read where each state is known by construction: in the mask producer's own list right
// after its focus redraw (its mask a render target there, its inputs in the states this list's barriers left them,
// our focus textures in the states we keep); when no producer draws for the focus views (MSAA with focus textures:
// they read the eye mask), on our own list after the frame, each subresource in the state the list that closed last
// left it. Nothing is made while the key is 0.
#include "engine/multiview/shadow_dump.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/d3d12_multiview.h"
#include "probe/d3d11_capture.h"
#include "log.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>

namespace simqvfr::mv12 {
namespace impl {

std::string pipeline_text(const void* pso);  // (slice1_fresh.cpp)
extern SRWLOCK liveBufLock;                  // (live_consts.cpp: the game's buffers as made)
std::atomic<bool> shadowDumpOn{false};
std::atomic<int> shadowDumpForTests{0};
std::atomic<int> shadowDumpNotRead{0};  // (the tests: 1 the launch dump now, 2 the live dump now)
namespace {

constexpr uint32_t kDepthMips = 5;  // (mips 0-4 of the depth the producer reads, as many as it has)

std::mutex dumpLock;
// the producer's mask room, the depth room its focus redraw reads, its normals; then what each mask slot's index named
// at a scene draw (3 + slot: the texture a focus view reads there, ours where the slot is resolved, else the eyes')
constexpr int kDumpTex = 3 + 8;
ID3D12Resource* dumpTex[kDumpTex] = {};
int dumpsDone = 0;
uint64_t focusSeenMs = 0, liveSeenMs = 0;
// The dump asked and not yet recorded: its name, the frame it was asked at, the eyes the producer recorded for.
const char* armed = nullptr;
bool afterFrameOnly = false;  // (the tests' control: read after the frame, as the dump did before, each state taken as
                              // not known, as the drive's were)
bool eyeOnlyOff = false;  // (the tests' control: no read after a refused producer's eye draw, as before it was added)
uint64_t armedFrame = 0;
bool eyeDone[2] = {};
struct Back {
    std::string name, where;
    ID3D12Resource* res = nullptr;
    UINT sub = 0;
    ComPtr<ID3D12Resource> rb;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT64 bytes = 0;  // (a buffer's: its rows as read)
    std::string why;   // (not read: why)
};
std::vector<Back> pending;  // recorded, read once the frames after them have run
// The pipelines that read a mask slot by index in the frame after the shots (their draws), for the written lines.
std::map<const void*, uint32_t> drawsAfter;
constexpr size_t kDrawsNamed = 32;
const char* pendingWhen = nullptr;
uint64_t pendingFrame = 0;
ComPtr<ID3D12CommandAllocator> pendingAlloc;  // (the end-of-frame dump's list, kept until it is read)
ComPtr<ID3D12GraphicsCommandList> pendingList;

uint64_t now_ms() {
    return GetTickCount64();
}
float half_float(uint16_t x) {
    const uint32_t s = (x >> 15) & 1, e = (x >> 10) & 31, m = x & 1023;
    const float mag = e == 0    ? std::ldexp(static_cast<float>(m), -24)
                      : e == 31 ? 65504.0f
                                : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -mag : mag;
}
// One subresource as an image: a grey or colour picture of its first channels (BGRA, 8 bits).
bool to_bgra(DXGI_FORMAT f, const uint8_t* row0, UINT pitch, UINT w, UINT h, std::vector<uint8_t>& out) {
    out.assign(size_t(w) * h * 4, 255);
    std::vector<float> v(size_t(w) * h * 3, 0.0f);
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
                    c[0] = half_float(q[0]), c[1] = half_float(q[1]), c[2] = half_float(q[2]);
                    break;
                }
                case DXGI_FORMAT_R16G16_FLOAT: {
                    const uint16_t* q = reinterpret_cast<const uint16_t*>(p) + 2 * x;
                    c[0] = half_float(q[0]), c[1] = half_float(q[1]), c[2] = 0;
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
                case DXGI_FORMAT_R32G32B32A32_FLOAT: {
                    const float* q = reinterpret_cast<const float*>(p) + 4 * x;
                    c[0] = q[0], c[1] = q[1], c[2] = q[2];
                    break;
                }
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
// Our readback buffer of `bytes`. (dumpLock)
ComPtr<ID3D12Resource> readback(UINT64 bytes) {
    ComPtr<ID3D12Resource> rb;
    const D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    Own own;
    if (FAILED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&rb))))
        rb.Reset();
    return rb;
}
// A subresource in `st` copied into a readback buffer on `l` (moved to the copy source state and back). (dumpLock)
void shot(ID3D12GraphicsCommandList* l, ID3D12Resource* res, UINT sub, D3D12_RESOURCE_STATES st, bool known,
          const std::string& name, const std::string& where) {
    Back b;
    b.name = name, b.where = where, b.res = res, b.sub = sub;
    const D3D12_RESOURCE_DESC d = res ? real_desc(res) : D3D12_RESOURCE_DESC{};
    if (!res) {
        b.why = "no texture";
    } else if (!known || afterFrameOnly) {
        b.why = "its state isn't known where it was read";
    } else if (d.SampleDesc.Count != 1) {
        b.why = "multisampled";
    } else if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        b.why = "a depth-stencil texture";
    } else if (sub >= static_cast<UINT>(d.MipLevels) * d.DepthOrArraySize) {
        b.why = "past its subresources";
    } else {
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&d, sub, 1, 0, &b.fp, nullptr, nullptr, &bytes);
        b.fp.Offset = 0;
        b.format = d.Format;
        b.rb = readback(bytes);
        if (!b.rb) {
            b.why = "our readback buffer not made";
        } else {
            Own own;
            D3D12_RESOURCE_BARRIER bar{};
            bar.Transition = {res, sub, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
            const bool move = st != D3D12_RESOURCE_STATE_COPY_SOURCE;
            if (move) barrierOriginal(l, 1, &bar);
            D3D12_TEXTURE_COPY_LOCATION to{b.rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                from{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            to.PlacedFootprint = b.fp;
            from.SubresourceIndex = sub;
            copyRegionOriginal(l, &to, 0, 0, 0, &from, nullptr);
            std::swap(bar.Transition.StateBefore, bar.Transition.StateAfter);
            if (move) barrierOriginal(l, 1, &bar);
        }
    }
    pending.push_back(std::move(b));
}
// A game texture's subresource state in this list (its barriers), else after the list that closed last.
bool state_of_sub(const ListState& s, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& st) {
    return state_in_list(s, r, sub, st) || closed_state(r, sub, st);
}
// Each slot's texture a scene draw's index named (mip 0, in the state known on `l`); a multisampled one is said and
// skipped (the focus views' reads by index are of single-sampled textures: a resolve of it). (dumpLock)
void slot_shots(ID3D12GraphicsCommandList* l, const ListState& s, const std::string& eyes) {
    for (int k = 3; k < kDumpTex; ++k) {
        ID3D12Resource* t = dumpTex[k];
        if (!t || !is_live(t)) continue;
        const D3D12_RESOURCE_DESC d = real_desc(t);
        const std::string name = "slot" + std::to_string(k - 3) + "-eyes-mip0 (a scene draw's index named it)";
        if (d.SampleDesc.Count != 1) {
            logf("d3d12 multiview: shadow dump %s: %s %p: multisampled (%u samples): not read, not counted", armed,
                 name.c_str(), static_cast<void*>(t), d.SampleDesc.Count);
            continue;
        }
        D3D12_RESOURCE_STATES st{};
        const bool known = state_in_list(s, t, 0, st) || closed_state(t, 0, st);
        shot(l, t, 0, st, known, name, eyes);
    }
}
std::string where_text(const Geometry& g, bool focus, bool comp) {
    const LiveEyes le = live_of(g);
    char t[200];
    if (focus)
        std::snprintf(t, sizeof(t), "the focus views, each %ux%u, at x eye x %u of %s", g.focusW, g.focusH, g.focusW,
                      comp ? "a focus texture" : "slice 1");
    else
        std::snprintf(t, sizeof(t), "the eyes, each region %ux%u at x eye x %u (launch %ux%u)", le.on() ? le.w : g.eyeW,
                      le.on() ? le.h : g.eyeH, le.on() ? le.w : g.eyeW, g.eyeW, g.eyeH);
    return t;
}
// The rows of the game's constant buffer at `va` the producer reads (copied when it is an upload heap's). (dumpLock)
void constants_shot(ID3D12GraphicsCommandList* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    Back b;
    b.name = "constants-root" + std::to_string(index);
    ID3D12Resource* buf = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS lo = 0, hi = 0;
    AcquireSRWLockShared(&liveBufLock);
    auto it = liveBufs.upper_bound(va);
    if (it != liveBufs.begin() && (--it)->second.end > va)
        buf = static_cast<ID3D12Resource*>(const_cast<void*>(it->second.buffer)), lo = it->first, hi = it->second.end;
    ReleaseSRWLockShared(&liveBufLock);
    D3D12_HEAP_PROPERTIES hp{};
    if (!buf) {
        b.why = "its buffer wasn't seen made";
    } else if (FAILED(buf->GetHeapProperties(&hp, nullptr)) || hp.Type != D3D12_HEAP_TYPE_UPLOAD) {
        b.why = "a buffer that isn't an upload heap's (its state isn't known: not read)";
    } else {
        b.bytes = std::min<UINT64>(hi - va, 64 * 16);
        b.rb = readback(b.bytes);
        if (b.rb) {
            Own own;
            l->CopyBufferRegion(b.rb.Get(), 0, buf, va - lo, b.bytes);  // (an upload heap's: always a copy source)
        } else {
            b.why = "our readback buffer not made";
        }
    }
    b.where = "the game's root CBV " + std::to_string(index);
    pending.push_back(std::move(b));
}

// The end-of-frame dump (no producer drew for the focus views): our own list on the queue the core knows, each
// subresource in the state after the list that closed last. (dumpLock)
void dump_after_frame(const Geometry& g) {
    Own own;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> l;
    if (!device || !queue ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&l))))
        return;
    const std::string eyes = where_text(g, false, false);
    for (int k = 0; k < 3; ++k) {
        static const char* kName[3] = {"mask", "depth", "normals"};
        ID3D12Resource* t = dumpTex[k];
        if (!t || !is_live(t)) continue;  // (one released since it was noted: not read)
        D3D12_RESOURCE_STATES st{};
        const bool known = closed_state(t, 0, st);
        shot(l.Get(), t, 0, st, known,
             std::string(kName[k]) +
                 (k == 0 ? "-eyes-mip0 (the focus views read it: no producer drew for them)" : "-eyes-mip0"),
             eyes);
    }
    l->Close();
    ID3D12CommandList* ours[] = {l.Get()};
    queue->ExecuteCommandLists(1, ours);
    pendingAlloc = alloc;
    pendingList = l;
}

// The pending shots read and written, once the frames after them have run. (dumpLock)
void write_pending(const Geometry& g) {
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const LiveEyes le = live_of(g);
    int written = 0, notRead = 0;
    for (Back& b : pending) {
        const std::string stem = std::string("shadow-") + pendingWhen + "-" + b.name.substr(0, b.name.find(' '));
        if (!b.why.empty() || !b.rb) {
            ++notRead;
            logf("d3d12 multiview: shadow dump %s: %s not read: %s (%p sub %u)", pendingWhen, b.name.c_str(),
                 b.why.empty() ? "not recorded" : b.why.c_str(), static_cast<void*>(b.res), b.sub);
            continue;
        }
        uint8_t* p = nullptr;
        if (FAILED(b.rb->Map(0, nullptr, reinterpret_cast<void**>(&p)))) {
            ++notRead;
            logf("d3d12 multiview: shadow dump %s: %s not read: our readback didn't map", pendingWhen, b.name.c_str());
            continue;
        }
        if (b.bytes) {  // (a constant buffer: its rows in the line)
            std::string rows;
            const float* f = reinterpret_cast<const float*>(p);
            for (UINT r = 0; r * 16 < b.bytes; ++r) {
                char one[96];
                std::snprintf(one, sizeof(one), "%s%u: %g %g %g %g", rows.empty() ? "" : "; ", r, f[4 * r],
                              f[4 * r + 1], f[4 * r + 2], f[4 * r + 3]);
                rows += one;
            }
            b.rb->Unmap(0, nullptr);
            ++written;
            logf("d3d12 multiview: shadow dump %s: %s (%s, %llu B): %s", pendingWhen, b.name.c_str(), b.where.c_str(),
                 static_cast<unsigned long long>(b.bytes), rows.c_str());
            continue;
        }
        const UINT w = b.fp.Footprint.Width, h = b.fp.Footprint.Height, pitch = b.fp.Footprint.RowPitch;
        std::vector<uint8_t> bgra;
        std::filesystem::path file = dir / (stem + ".png");
        bool ok = false;
        if (to_bgra(b.format, p, pitch, w, h, bgra)) {
            ok = write_png_bgra(file.wstring(), bgra, w, h);
        } else {  // (a format with no picture of ours: the rows as read, the header in the line)
            file = dir / (stem + ".raw");
            std::ofstream o(file, std::ios::binary);
            o.write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(size_t(pitch) * h));
            ok = static_cast<bool>(o);
        }
        b.rb->Unmap(0, nullptr);
        ok ? ++written : ++notRead;
        logf(
            "d3d12 multiview: shadow dump %s: %s: %ls (%s: texture %p %ux%u fmt %d sub %u, row pitch %u%s; %s; live "
            "%ux%u of %ux%u)",
            pendingWhen, ok ? "written" : "NOT written", file.filename().c_str(), b.name.c_str(),
            static_cast<void*>(b.res), w, h, static_cast<int>(b.format), b.sub, pitch,
            file.extension() == ".raw" ? ", raw rows" : "", b.where.c_str(), le.on() ? le.w : g.eyeW,
            le.on() ? le.h : g.eyeH, g.eyeW, g.eyeH);
    }
    std::string named;
    for (const auto& [pso, n] : drawsAfter)
        named += (named.empty() ? "" : "; ") + pipeline_text(pso) + " draws " + std::to_string(n);
    logf(
        "d3d12 multiview: shadow dump %s: the frame after the one read: %zu pipeline(s) read a mask slot by index "
        "(pipeline, vs, ps, its draws): %s",
        pendingWhen, drawsAfter.size(), named.empty() ? "none" : named.c_str());
    drawsAfter.clear();
    logf("d3d12 multiview: shadow dump %s: done: %d file(s) or row sets written, %d not read", pendingWhen, written,
         notRead);
    shadowDumpNotRead.fetch_add(notRead);  // (the tests read it)
    pending.clear();
    pendingWhen = nullptr;
    pendingAlloc.Reset();
    pendingList.Reset();
}

}  // namespace

void shadow_dump_draw(const void* pso) {
    if (!shadowDumpOn.load(std::memory_order_relaxed) || !pso) return;
    std::lock_guard<std::mutex> lock(dumpLock);
    if (!pendingWhen || frames.load(std::memory_order_relaxed) != pendingFrame + 1) return;
    if (const auto it = drawsAfter.find(pso); it != drawsAfter.end())
        ++it->second;
    else if (drawsAfter.size() < kDrawsNamed)
        drawsAfter[pso] = 1;
}
void shadow_dump_note(int kind, ID3D12Resource* r) {
    if (!shadowDumpOn.load(std::memory_order_relaxed) || kind < 0 || kind >= impl::kDumpTex || !r) return;
    std::lock_guard<std::mutex> lock(dumpLock);
    dumpTex[kind] = r;
}
// The producer's focus redraw for `eye` just drawn on `l`: its mask (a render target here), the depth and normals it
// read (the states this list's barriers left them) and our focus textures' (ours), each eye's and the focus views'.
void shadow_dump_producer(List* l, ListState& s, int eye, const Geometry& g) {
    if (!shadowDumpOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(dumpLock);
    if (!armed || afterFrameOnly || eyeDone[eye & 1] || pendingWhen) return;
    const bool first = !eyeDone[0] && !eyeDone[1];  // (the eyes' textures once, the focus views' each eye)
    eyeDone[eye & 1] = true;
    const std::string e = eye ? "right" : "left";
    ID3D12Resource* mask = s.targetRoomsN ? s.targetRooms[0] : nullptr;
    Room mr{}, dr{};
    const bool maskRoom = mask && room_of(mask, &mr);
    const std::string eyes = where_text(g, false, false), focus = where_text(g, true, s.comp != nullptr);
    // (the mask: the draw's render target, slice 0 the game's and its focus views' ours)
    if (first) shot(l, mask, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, maskRoom, "mask-eyes-mip0", eyes);
    if (maskRoom) {
        if (Companion* c = s.comp ? comp_of(s, mask) : nullptr) {
            const D3D12_RESOURCE_STATES before = comp_state(s, c->tex.Get());
            comp_need(l, s, *c, D3D12_RESOURCE_STATE_COPY_SOURCE);
            shot(l, c->tex.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, true, "mask-focus-texture-mip0-" + e, focus);
            comp_need(l, s, *c, before);
        } else {
            shot(l, mask, std::max(1u, mr.mips), D3D12_RESOURCE_STATE_RENDER_TARGET, true, "mask-slice1-mip0-" + e,
                 focus);
        }
    }
    // (the depth it read: each mip 0-4 in the state this list left it; slice 1's follows slice 0's; ours, ours)
    ID3D12Resource* depth = dumpTex[1];
    if (depth && room_of(depth, &dr)) {
        const UINT mips = std::min(kDepthMips, std::max(1u, dr.mips));
        Companion* c = s.comp ? comp_of(s, depth) : nullptr;
        const D3D12_RESOURCE_STATES before = c ? comp_state(s, c->tex.Get()) : D3D12_RESOURCE_STATE_COMMON;
        if (c) comp_need(l, s, *c, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (UINT m = 0; m < mips; ++m) {
            D3D12_RESOURCE_STATES st{};
            const bool known = state_of_sub(s, depth, m, st);
            if (first) shot(l, depth, m, st, known, "depth-eyes-mip" + std::to_string(m), eyes);
            if (c) {
                if (m < c->tex->GetDesc().MipLevels)
                    shot(l, c->tex.Get(), m, D3D12_RESOURCE_STATE_COPY_SOURCE, true,
                         "depth-focus-texture-mip" + std::to_string(m) + "-" + e, focus);
            } else {
                shot(l, depth, std::max(1u, dr.mips) + m, st, known, "depth-slice1-mip" + std::to_string(m) + "-" + e,
                     focus);
            }
        }
        if (c) comp_need(l, s, *c, before);
    }
    // (the normals: the whole atlas, the eyes' packed region in it while live)
    if (ID3D12Resource* n = dumpTex[2]; n && first) {
        D3D12_RESOURCE_STATES st{};
        const bool known = state_of_sub(s, n, 0, st);
        shot(l, n, 0, st, known, "normals-atlas", eyes);
    }
    if (first) slot_shots(l, s, eyes);
    // (the constants the focus redraw reads: the game's root CBVs as bound, and our rows)
    for (UINT i = 0; i < 64; ++i)
        if (s.gfxCbv[i] && i != s.rootIndex && first) constants_shot(l, i, s.gfxCbv[i]);
    logf(
        "d3d12 multiview: shadow dump %s: the producer %s (eye %d): recorded in its own list after its focus redraw "
        "(its mask a render target there; the focus views in %s; live %ux%u of %ux%u; our rows: the focus view's "
        "transform rows 2-5, 7.xy the atlas %ux%u, 15.zw 1 - the live share %.4f, %.4f)",
        armed, pipeline_text(s.gamePso).c_str(), eye, s.comp ? "focus textures" : "slice 1",
        live_of(g).on() ? live_of(g).w : g.eyeW, live_of(g).on() ? live_of(g).h : g.eyeH, g.eyeW, g.eyeH, 2 * g.eyeW,
        g.eyeH, 1.0 - live_of(g).fx(), 1.0 - live_of(g).fy());
    if (eyeDone[0] && eyeDone[1]) {
        pendingWhen = armed;
        pendingFrame = frames.load(std::memory_order_relaxed);
        armed = nullptr;
    }
}
// The producer refused for the focus views (MSAA with focus textures): right after its eye draw on `l`, the eye mask
// the focus views read instead (this draw's render target), the depth and normals it read, in the states known here.
void shadow_dump_eye_only(List* l, ListState& s, const Geometry& g) {
    if (!shadowDumpOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(dumpLock);
    if (!armed || afterFrameOnly || eyeOnlyOff || pendingWhen || eyeDone[0] || eyeDone[1]) return;
    ID3D12Resource* mask = s.targetRoomsN ? s.targetRooms[0] : nullptr;
    Room mr{}, dr{};
    const std::string eyes = where_text(g, false, false);
    shot(l, mask, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, mask && room_of(mask, &mr),
         "mask-eyes-mip0 (the focus views read it: the producer refused for them)", eyes);
    if (ID3D12Resource* depth = dumpTex[1]; depth && real_desc(depth).SampleDesc.Count != 1) {
        logf("d3d12 multiview: shadow dump %s: depth-eyes %p: multisampled (%u samples): not read, not counted", armed,
             static_cast<void*>(depth), real_desc(depth).SampleDesc.Count);
    } else if (depth && room_of(depth, &dr)) {
        for (UINT m = 0; m < std::min(kDepthMips, std::max(1u, dr.mips)); ++m) {
            D3D12_RESOURCE_STATES st{};
            const bool known = state_of_sub(s, depth, m, st);
            shot(l, depth, m, st, known, "depth-eyes-mip" + std::to_string(m), eyes);
        }
    }
    if (ID3D12Resource* n = dumpTex[2]) {
        D3D12_RESOURCE_STATES st{};
        const bool known = state_of_sub(s, n, 0, st);
        shot(l, n, 0, st, known, "normals-atlas", eyes);
    }
    slot_shots(l, s, eyes);
    logf(
        "d3d12 multiview: shadow dump %s: the producer %s refused for the focus views: its eye draw's mask (which "
        "they read), depth, normals and each slot's texture recorded in its own list right after it",
        armed, pipeline_text(s.gamePso).c_str());
    pendingWhen = armed;
    pendingFrame = frames.load(std::memory_order_relaxed);
    armed = nullptr;
}
void shadow_dump_frame(const Geometry& g) {
    if (!shadowDumpOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(dumpLock);
    const uint64_t frame = frames.load(std::memory_order_relaxed);
    if (pendingWhen && frame >= pendingFrame + 8) write_pending(g);  // (the frames after it have run)
    if (pendingWhen) return;
    if (armed && (frame >= armedFrame + 60 ||
                  afterFrameOnly)) {  // (no producer drew for the focus views: the eye mask they read)
        logf(
            "d3d12 multiview: shadow dump %s: no mask producer drew for the focus views in 60 frames: the eye mask "
            "they read, after the frame on our own list",
            armed);
        dump_after_frame(g);
        afterFrameOnly = false;
        pendingWhen = armed;
        pendingFrame = frame;
        armed = nullptr;
        return;
    }
    const int test = shadowDumpForTests.exchange(0);
    if (armed || (dumpsDone >= 2 && !test)) return;
    const LiveEyes le = live_of(g);
    const uint64_t t = now_ms();
    const char* when = nullptr;
    if (test) {
        when = test == 1 ? "launch" : "live";
        afterFrameOnly = test == 3;
        eyeOnlyOff = test == 4;
    } else if (!le.on()) {
        if (!focusSeenMs) focusSeenMs = t;
        if (dumpsDone == 0 && t - focusSeenMs >= 10000) when = "launch", dumpsDone = 1;
    } else if (le.fx() < 0.9) {
        if (!liveSeenMs) liveSeenMs = t;
        if (t - liveSeenMs >= 3000) when = "live", dumpsDone = 2;
    }
    if (!when) return;
    armed = when;
    armedFrame = frame;
    eyeDone[0] = eyeDone[1] = false;
    logf(
        "d3d12 multiview: shadow dump %s: asked at frame %llu (live %ux%u of %ux%u): read at the producer's next "
        "focus redraws",
        when, static_cast<unsigned long long>(frame), le.on() ? le.w : g.eyeW, le.on() ? le.h : g.eyeH, g.eyeW, g.eyeH);
}

}  // namespace impl

void set_shadow_dump(bool on) {
    {
        std::lock_guard<std::mutex> lock(impl::dumpLock);  // (what was noted before: forgotten)
        for (ID3D12Resource*& t : impl::dumpTex) t = nullptr;
        impl::armed = nullptr;
    }
    if (impl::shadowDumpOn.exchange(on) != on)
        logf("d3d12 multiview: shadow dump %s (ace_multiview_shadow_dump=%d)",
             on ? "on: twice a session (10 s after the focus views first draw at the launch size, 3 s after the eyes "
                  "first stand live below 90%): the mask producer's mask, depth and normals read back into "
                  "logs\\captures"
                : "off",
             on ? 1 : 0);
}
void shadow_dump_for_tests(int when) {
    impl::shadowDumpForTests.store(when);
}
int shadow_dump_not_read_for_tests() {
    return impl::shadowDumpNotRead.load();
}

}  // namespace simqvfr::mv12
