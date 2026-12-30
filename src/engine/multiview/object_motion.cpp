// [experiment] ace_object_motion_log (live, 0 by default): a recorder of the game's per-draw object blocks, numbers
// only (recon: ace/object-motion). See object_motion.h.
#include "engine/multiview/object_motion.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/logic_object_motion.h"
#include "engine/periphery_mip.h"
#include "engine/multiview/object_motion_tests.h"
#include "engine/multiview/msaa_vectors.h"
#include "engine/multiview/msaa_vectors_shader.h"
#include <chrono>
#include <cmath>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace simqvfr::mv12 {
namespace impl {

extern SRWLOCK liveBufLock;  // (live_consts.cpp: the game's buffers as made, live eyes on)
extern std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS, uint8_t> liveBufHeaps;  // (its heap type, while watched)

std::atomic<bool> objLogOn{false};
std::atomic<uint32_t> objArmed{0};  // the frame stamp being recorded (0: none): the draw hook's only load otherwise

namespace {

constexpr uint32_t kObjSlots = 2048;      // blocks a sampled frame (more: counted as overflow)
constexpr ULONGLONG kObjEveryMs = 10000;  // a pair of consecutive frames every 10 s
constexpr int kObjPairsMost = 24;         // pairs logged a session (each a handful of lines)
constexpr int kObjGroupLines = 12;        // moving groups named per frame
// One-instance draws (ACE's tyres): each root parameter of the first 4 a frame, CBVs' first 256 bytes copied too.
constexpr uint32_t kObjTyres = 4, kObjTyreParams = 8, kObjTyreBytes = 256;
constexpr UINT64 kObjTyreAt = static_cast<UINT64>(kObjSlots) * kObjSlotBytes;  // (their place in the read-back)
// The MSAA route's rows (the camera: the cars' distance), copied at the pair's second frame end, after the tyres.
constexpr UINT64 kObjRowsAt = kObjTyreAt + kObjTyres * kObjTyreParams * kObjTyreBytes;
constexpr UINT64 kObjRbBytes = kObjRowsAt + kMvvRowsBytes;
constexpr int kObjCarLines = 16;  // objects named per frame

struct ObjMeta {
    uint64_t vs = 0, ps = 0;
    uint32_t indices = 0, instances = 0;
    bool eyePass = false;  // (its pass binds the eye rooms)
};
struct ObjTyre {
    uint64_t vs = 0, ps = 0;
    uint32_t indices = 0;
    uint8_t kind[kObjTyreParams] = {};  // 0 none, 1 table, 2 constants, 3 CBV (copied), 4 SRV/UAV, 5 CBV not copied
    uint64_t va[kObjTyreParams] = {};
    uint32_t constants[kObjTyreParams] = {};
    uint32_t value[kObjTyreParams][16] = {};
};
struct ObjFrame {
    std::atomic<uint32_t> stamp{0};  // (the hooks read it after objArmed's acquire)
    std::atomic<uint32_t> tyres{0};
    ObjTyre tyre[kObjTyres];
    std::atomic<uint32_t> slots{0};
    std::atomic<uint32_t> overflow{0}, unseen{0}, notUpload{0}, noRoot2{0}, indirect{0};
    std::atomic<uint32_t> inPass{0}, inBundle{0}, predicated{0};  // (not copied; copied, predicated with the draw)
    ObjMeta meta[kObjSlots];
    ComPtr<ID3D12Resource> rb;                    // read-back heap (the copies land here, in the game's lists)
    std::atomic<ID3D12Resource*> rbNow{nullptr};  // (the hooks' copy of it: set before arming)
    uint64_t fenceValue = 0;
    bool used = false;  // armed since its last fence passed: lists of ours may still write it
    std::atomic<bool> closed{false};
};
struct Obj {
    std::mutex lock;  // (the frame end only: the hook touches the frames by their atomics and its own slot)
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> rowsAl;  // (our list copying the route's rows into the read-back)
    ComPtr<ID3D12GraphicsCommandList> rowsList;
    uint64_t rowsListValue = 0;  // the fence value after its last use
    int rowsInverse = -1;        // the inverse block's row in the copied rows (-1: not copied this pair)
    uint64_t fenceValue = 0;
    ObjFrame frames[2];  // the pair (by the stamp's parity)
    uint32_t pairFirst = 0;
    int state = 0;  // 0 idle, 1 arming (frames pairFirst, pairFirst + 1), 2 waiting for the read-back
    ULONGLONG lastPair = 0;
    int pairsLogged = 0;
    uint32_t retired = 0;   // read-backs retired at a re-arm
    uint32_t notArmed = 0;  // pairs not armed (a read-back not made)
    uint32_t remade = 0;    // read-backs made again at a later pair
    bool saidHooks = false, saidUnready = false;
    uint32_t tyreLines = 0;       // (a cap a session)
    ObjectMotionTestResult last;  // (the tests: the last pair's verdicts)
};
Obj obj;

bool make_rb(ComPtr<ID3D12Resource>& rb);

// Before a frame is armed: a read-back that lists may still write (armed, its fence not passed, or never closed: the
// key switched inside a pair) is retired (kept alive for kGraveFrames frames) and a new one made.
void reset_frame(ObjFrame& f, uint32_t stamp) {
    if (!f.rb && make_rb(f.rb)) ++obj.remade;  // (one not made at an earlier pair: asked again)
    const uint64_t done = obj.fence ? obj.fence->GetCompletedValue() : 0;
    if (f.used && (!f.closed.load() || !f.fenceValue || done == UINT64_MAX || done < f.fenceValue)) {
        f.rbNow.store(nullptr);
        bury(std::move(f.rb));
        if (!make_rb(f.rb)) f.rb.Reset();  // (then the pair isn't armed: the frame end says so)
        ++obj.retired;
    }
    f.used = true, f.fenceValue = 0;
    f.stamp.store(stamp);
    f.inPass.store(0), f.inBundle.store(0), f.predicated.store(0);
    f.slots.store(0), f.overflow.store(0), f.unseen.store(0), f.notUpload.store(0), f.noRoot2.store(0);
    f.indirect.store(0), f.tyres.store(0);
    f.closed.store(false);
    f.rbNow.store(f.rb.Get());
    if (f.rb) {  // (blocks never copied read back as zeros: not landed)
        void* p = nullptr;
        const D3D12_RANGE none{0, 0};
        if (SUCCEEDED(f.rb->Map(0, &none, &p))) {
            std::memset(p, 0, static_cast<size_t>(kObjRbBytes));
            f.rb->Unmap(0, nullptr);
        }
    }
}

// Our objects on the session's device (made at the frame's end only). (under obj.lock)
bool obj_setup() {
    if (!device) return false;
    if (obj.device == device.Get() && obj.fence) return true;
    // (a new device: everything of the old one let go; its read-backs never read)
    obj.fence.Reset();
    for (ObjFrame& f : obj.frames) f.rbNow.store(nullptr), bury(std::move(f.rb)), f.used = false;
    obj.fenceValue = 0, obj.state = 0;
    objArmed.store(0);
    Own own;
    obj.rowsAl.Reset(), obj.rowsList.Reset(), obj.rowsListValue = 0;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&obj.fence)))) return false;
    if (SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&obj.rowsAl))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, obj.rowsAl.Get(), nullptr,
                                            IID_PPV_ARGS(&obj.rowsList))))
        obj.rowsList->Close();
    else
        obj.rowsAl.Reset(), obj.rowsList.Reset();  // (the cars' distance not known; the rest as before)
    for (ObjFrame& f : obj.frames)
        if (!make_rb(f.rb)) return obj.fence.Reset(), false;
    obj.device = device.Get();
    return true;
}

std::atomic<int> objMakeFailsForTests{0};  // (the tests: the next n read-backs not made)
bool make_rb(ComPtr<ID3D12Resource>& rb) {
    if (objMakeFailsForTests.load() > 0 && objMakeFailsForTests.fetch_sub(1) > 0) return false;
    const D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 kObjRbBytes,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    Own own;
    return SUCCEEDED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&rb)));
}

// The one-instance draws' parameters (their CBVs' first 256 bytes as read back): a line each, and where a matrix is.
constexpr uint32_t kObjTyreLinesMost = 32;  // a session (a pair logs up to 8)
void log_tyres(const ObjFrame& f, const uint8_t* rb) {
    const uint32_t n = std::min(f.tyres.load(), kObjTyres);
    for (uint32_t t = 0; t < n && obj.tyreLines < kObjTyreLinesMost; ++t, ++obj.tyreLines) {
        const ObjTyre& y = f.tyre[t];
        std::string text;
        bool matrix = false;
        for (uint32_t i = 0; i < kObjTyreParams; ++i) {
            char one[160];
            if (y.kind[i] == 1) {
                std::snprintf(one, sizeof(one), "; p%u table %llx", i, static_cast<unsigned long long>(y.va[i]));
                text += one;
            } else if (y.kind[i] == 2) {
                std::snprintf(one, sizeof(one), "; p%u %u constants:", i, y.constants[i]);
                text += one;
                for (uint32_t k = 0; k < y.constants[i]; ++k) {
                    float fv;
                    std::memcpy(&fv, &y.value[i][k], 4);
                    std::snprintf(one, sizeof(one), " %u(%.4g)", y.value[i][k], fv);
                    text += one;
                }
            } else if (y.kind[i] == 3 || y.kind[i] == 5) {
                std::snprintf(one, sizeof(one), "; p%u CBV %llx%s", i, static_cast<unsigned long long>(y.va[i]),
                              y.kind[i] == 5 ? " (not copied: its buffer not followed)" : ":");
                text += one;
                if (y.kind[i] == 3) {
                    float v[64];
                    std::memcpy(v, rb + kObjTyreAt + (t * kObjTyreParams + i) * kObjTyreBytes, sizeof(v));
                    for (int k = 0; k < 64; ++k) {
                        std::snprintf(one, sizeof(one), " %.4g", v[k]);
                        text += one;
                    }
                    for (int k = 0; k + 16 <= 64; k += 4)
                        if (obj_orientation(v + k)) {
                            std::snprintf(one, sizeof(one), " [an affine matrix at float %d]", k);
                            text += one, matrix = true;
                        }
                }
            } else if (y.kind[i] == 4) {
                std::snprintf(one, sizeof(one), "; p%u root SRV/UAV", i);
                text += one;
            }
        }
        char head[224];  // (the line can run long: log_line takes it whole)
        std::snprintf(head, sizeof(head),
                      "d3d12 multiview: object motion log: frame %u one-instance draw %u (shader %016llx %016llx, %u "
                      "indices): root parameters",
                      f.stamp.load(), t, static_cast<unsigned long long>(y.vs), static_cast<unsigned long long>(y.ps),
                      y.indices);
        const std::string line = head + text + " -> " +
                                 (matrix ? "an affine matrix in its root CBVs"
                                         : "no matrix in its root CBVs (behind a bindless index: the constants above): "
                                           "not reached");
        log_line(line.c_str());
    }
}

std::vector<ObjDraw> read_frame(ObjFrame& f) {
    std::vector<ObjDraw> out;
    const uint32_t n = std::min(f.slots.load(), kObjSlots);
    void* p = nullptr;
    const D3D12_RANGE all{0, static_cast<SIZE_T>(kObjRbBytes)};
    if (!f.rb || FAILED(f.rb->Map(0, &all, &p))) return out;
    log_tyres(f, static_cast<const uint8_t*>(p));
    out.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        ObjDraw& d = out[i];
        std::memcpy(d.f, static_cast<const uint8_t*>(p) + static_cast<size_t>(i) * kObjSlotBytes, kObjBlockBytes);
        bool any = false;
        for (float v : d.f) any = any || v != 0;
        d.landed = any;
        d.vs = f.meta[i].vs, d.ps = f.meta[i].ps, d.indices = f.meta[i].indices, d.instances = f.meta[i].instances;
        d.eyePass = f.meta[i].eyePass;
    }
    const D3D12_RANGE none{0, 0};
    f.rb->Unmap(0, &none);
    return out;
}

// One frame's counts line and its moving groups.
void log_frame(const ObjFrame& f, const std::vector<ObjDraw>& d, const std::vector<ObjGroup>& g) {
    uint32_t landed = 0, moving = 0, one = 0, oneMoving = 0, skinned = 0, skinnedMoving = 0;
    std::vector<uint32_t> ids;
    for (const ObjDraw& x : d) {
        if (!x.landed) continue;
        ++landed;
        const ObjBlock b = obj_block(x.f);
        const bool mv = b.orientation && obj_moving(b);
        moving += mv ? 1 : 0;
        if (x.instances == 1) ++one, oneMoving += mv ? 1 : 0;
        if (b.bones) ++skinned, skinnedMoving += mv ? 1 : 0;
        if (mv && std::find(ids.begin(), ids.end(), b.flagsId) == ids.end()) ids.push_back(b.flagsId);
    }
    uint32_t bodies = 0, wheels = 0;
    for (const ObjGroup& x : g)
        bodies += std::strcmp(x.kind, "a car body") == 0 ? 1 : 0, wheels += std::strcmp(x.kind, "a wheel") == 0 ? 1 : 0;
    logf(
        "d3d12 multiview: object motion log: frame %u: %u direct draws with a root-2 block copied (%u landed; %u past "
        "our %u slots; buffer not seen made %u, not an upload heap's %u; draws without a root CBV at 2: %u); moving "
        "(world != prevWorld) %u, distinct moving matrices %zu, distinct id words among them %zu, plausible car bodies "
        "%u, wheels %u; one-instance draws (tyre-like) %u (moving %u); with bones %u (moving %u); ExecuteIndirect "
        "calls %u (their objects not read: car parts could be among them); not copied: render pass %u / bundle %u; "
        "copied under predication %u (a copy is predicated with its draw: those may not land)",
        f.stamp.load(), std::min(f.slots.load(), kObjSlots), landed, f.overflow.load(), kObjSlots, f.unseen.load(),
        f.notUpload.load(), f.noRoot2.load(), moving, g.size(), ids.size(), bodies, wheels, one, oneMoving, skinned,
        skinnedMoving, f.indirect.load(), f.inPass.load(), f.inBundle.load(), f.predicated.load());
    for (size_t i = 0; i < g.size() && i < kObjGroupLines; ++i) {
        const ObjGroup& x = g[i];
        logf(
            "d3d12 multiview: object motion log: frame %u group %zu: %u draw(s) (one-instance %u, with bones %u; in "
            "passes that bind the eye rooms %u, in other passes %u), bounds %.2f x %.2f x %.2f, at %.1f %.1f %.1f, "
            "moved %.3f a frame, turned %.2f deg: %s",
            f.stamp.load(), i, x.draws, x.oneInstance, x.bones, x.draws - x.otherPass, x.otherPass, x.hi[0] - x.lo[0],
            x.hi[1] - x.lo[1], x.hi[2] - x.lo[2], x.world.m[3][0], x.world.m[3][1], x.world.m[3][2], x.moved, x.turned,
            x.kind);
    }
}

// At the pair's second frame end, its game lists submitted: the route's rows of this frame copied into the read-back
// on our list (the camera for the cars' distance). Our list's allocator reused only once its last use passed.
void copy_rows(ObjFrame& f) {
    obj.rowsInverse = -1;
    int inverse = -1;
    const ComPtr<ID3D12Resource> rows = mvv_rows_for_log(inverse, f.stamp.load());
    if (!rows || !obj.rowsList || !f.rb || inverse < 0 || inverse + 8 > 32) return;
    const uint64_t done = obj.fence->GetCompletedValue();
    if (done == UINT64_MAX || done < obj.rowsListValue) return;  // (never waited for)
    Own own;
    if (FAILED(obj.rowsAl->Reset()) || FAILED(obj.rowsList->Reset(obj.rowsAl.Get(), nullptr))) return;
    obj.rowsList->CopyBufferRegion(f.rb.Get(), kObjRowsAt, rows.Get(), 0, kMvvRowsBytes);  // (COMMON: promoted)
    if (FAILED(obj.rowsList->Close())) return;
    ID3D12CommandList* l[] = {obj.rowsList.Get()};
    queue->ExecuteCommandLists(1, l);
    obj.rowsInverse = inverse;
}

// The objects (moving matrix groups joined by geometry) of a frame: one line each, nearest first, with what each
// has and lacks; `camera` null: the route's rows not copied (distance not known).
size_t log_cars(const ObjFrame& f, const std::vector<ObjGroup>& g, const float* camera) {
    std::vector<ObjCar> cars = obj_cars(g);
    const auto dist = [&](const ObjCar& c) {
        if (!camera) return -1.0f;
        float s = 0;
        for (int k = 0; k < 3; ++k) s += (c.place[k] - camera[k]) * (c.place[k] - camera[k]);
        return std::sqrt(s);
    };
    if (camera)
        std::sort(cars.begin(), cars.end(), [&](const ObjCar& a, const ObjCar& b) { return dist(a) < dist(b); });
    uint32_t noShape = 0, bones = 0;
    for (const ObjCar& c : cars) noShape += c.noShape, bones += c.bones;
    logf(
        "d3d12 multiview: object motion log: frame %u objects: %zu moving objects (moving matrix groups %zu joined "
        "by place inside a larger group's box), draws without a shape %u, skinned draws %u; not seen by this log: "
        "ExecuteIndirect calls %u (their objects not attributable), draws not copied (render pass %u, bundle %u, no "
        "root CBV at 2 %u, buffer not seen made %u, not an upload heap's %u), parts drawn without a direct draw "
        "(bindless tyres if not drawn directly, GPU-culled parts); distance %s",
        f.stamp.load(), cars.size(), g.size(), noShape, bones, f.indirect.load(), f.inPass.load(), f.inBundle.load(),
        f.noRoot2.load(), f.unseen.load(), f.notUpload.load(),
        camera ? "from the camera (the MSAA route's rows)" : "not known (the MSAA route's rows not recorded)");
    for (size_t i = 0; i < cars.size() && i < kObjCarLines; ++i) {
        const ObjCar& c = cars[i];
        const ObjGroup& body = g[c.body];
        logf(
            "d3d12 multiview: object motion log: frame %u object %zu: %.1f m away, first box %.2f x %.2f x %.2f m, "
            "moved %.3f a frame; parts (matrix groups) %u, draws %u: without a shape %u, skinned %u, one-instance "
            "(tyre-like) %u",
            f.stamp.load(), i, dist(c), c.extent[0], c.extent[1], c.extent[2], body.moved, c.parts, c.draws, c.noShape,
            c.bones, c.oneInstance);
    }
    return cars.size();
}

void analyse_pair() {
    if (!obj.frames[0].rb || !obj.frames[1].rb)
        return log_line("d3d12 multiview: object motion log: a pair's read-back gone: not read");
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<ObjDraw> a = read_frame(obj.frames[obj.pairFirst & 1]);
    std::vector<ObjDraw> b = read_frame(obj.frames[(obj.pairFirst + 1) & 1]);
    const ObjLayout la = obj_layout(a), lb = obj_layout(b);
    const char* why = obj_layout_refusal(la);
    if (!why) why = obj_layout_refusal(lb);
    std::string refusedText;  // (a refusal: what wasn't copied, in the same line)
    for (int k = 0; k < 2 && why; ++k) {
        const ObjFrame& f = obj.frames[(obj.pairFirst + k) & 1];
        char one[200];
        std::snprintf(one, sizeof(one),
                      "; frame %u not copied: render pass %u, bundle %u, not an upload heap's %u, buffer not seen made "
                      "%u, no root CBV at 2 %u",
                      obj.pairFirst + k, f.inPass.load(), f.inBundle.load(), f.notUpload.load(), f.unseen.load(),
                      f.noRoot2.load());
        refusedText += one;
    }
    logf(
        "d3d12 multiview: object motion log: pair %u/%u: layout %s%s (blocks landed %u/%u; world stored as rows %u, "
        "columns %u, neither %u; prevWorld the same way %u; bounds min <= max %u; plausible scale %u)%s; read and "
        "checked in %.1f ms",
        obj.pairFirst, obj.pairFirst + 1,
        why ? "NOT recognised: "
            : "recognised (world 0, prevWorld 64, id 128, bounds "
              "160/176)",
        why ? why : "", la.landed, lb.landed, lb.rows, lb.columns, lb.neither, lb.prevAgrees, lb.bounds, lb.scale,
        why ? refusedText.c_str() : "",
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    // (the groups once a frame, reused below)
    const std::vector<ObjGroup> ga = obj_groups(a), gb = obj_groups(b);
    log_frame(obj.frames[obj.pairFirst & 1], a, ga);
    log_frame(obj.frames[(obj.pairFirst + 1) & 1], b, gb);
    const ObjSpace space = why ? ObjSpace{} : obj_space(a, b);
    const bool relative = space.statics && space.shifted * 2 > space.statics;
    uint32_t carsSeen = 0;
    bool cameraSeen = false;
    {  // (the second frame's objects; the camera from its rows when copied)
        const ObjFrame& f = obj.frames[(obj.pairFirst + 1) & 1];
        float camera[3] = {};
        bool known = false;
        void* p = nullptr;
        const D3D12_RANGE rr{static_cast<SIZE_T>(kObjRowsAt), static_cast<SIZE_T>(kObjRbBytes)};
        if (obj.rowsInverse >= 0 && f.rb && SUCCEEDED(f.rb->Map(0, &rr, &p))) {
            const float* slot = reinterpret_cast<const float*>(static_cast<const uint8_t*>(p) + kObjRowsAt +
                                                               ((obj.pairFirst + 1) & 1) * kMvvSlotBytes);
            const float* r2 = slot + 4 + 4 * (obj.rowsInverse + 2);  // ((0, 0, 1, 0) through the inverse)
            if (std::isfinite(r2[3]) && std::fabs(r2[3]) > 1e-12f)
                for (int k = 0; k < 3; ++k) camera[k] = r2[k] / r2[3], known = std::isfinite(camera[k]);
            // (both eyes' cameras in the rows' world: against the same car drawn absolute in another pass, they tell
            // the camera-relative worlds' origin)
            const float* slot1 = reinterpret_cast<const float*>(static_cast<const uint8_t*>(p) + kObjRowsAt +
                                                                (2 + ((obj.pairFirst + 1) & 1)) * kMvvSlotBytes);
            const float* s2 = slot1 + 4 + 4 * (obj.rowsInverse + 2);
            if (known && std::isfinite(s2[3]) && std::fabs(s2[3]) > 1e-12f)
                logf(
                    "d3d12 multiview: object motion log: frame %u: the eyes' cameras in the rows' world at %.3f %.3f "
                    "%.3f and %.3f %.3f %.3f",
                    f.stamp.load(), camera[0], camera[1], camera[2], s2[0] / s2[3], s2[1] / s2[3], s2[2] / s2[3]);
            const D3D12_RANGE none{0, 0};
            f.rb->Unmap(0, &none);
        }
        // (worlds about the camera now, ACE's: the camera at their origin, the distance a place's length)
        const float origin[3] = {0, 0, 0};
        carsSeen = static_cast<uint32_t>(log_cars(f, gb, relative ? origin : known ? camera : nullptr));
        cameraSeen = known;
    }
    ObjectMotionTestResult& t = obj.last;
    t = ObjectMotionTestResult{};
    t.cars = carsSeen, t.cameraKnown = cameraSeen;
    t.pairs = obj.pairsLogged + 1;
    t.landed[0] = la.landed, t.landed[1] = lb.landed;
    t.slots[0] = obj.frames[obj.pairFirst & 1].slots.load();
    t.slots[1] = obj.frames[(obj.pairFirst + 1) & 1].slots.load();
    t.unseen = obj.frames[(obj.pairFirst + 1) & 1].unseen.load();
    t.inPass = obj.frames[(obj.pairFirst + 1) & 1].inPass.load();
    t.inBundle = obj.frames[(obj.pairFirst + 1) & 1].inBundle.load();
    t.retired = obj.retired, t.notArmed = obj.notArmed;
    t.layoutWhy = why;
    t.groups = static_cast<uint32_t>(gb.size());
    if (why) return;
    const ObjPrevVerdict v = obj_prev_verdict(a, b);
    logf(
        "d3d12 multiview: object motion log: pair %u/%u: prevWorld: of %u draws found once in both frames (%u keys "
        "more "
        "than once, not used), prevWorld == the frame before's world %u (moving ones %u of %u), == its own world while "
        "it moved %u, all zero %u, neither %u -> prevWorld %s",
        obj.pairFirst, obj.pairFirst + 1, v.matched, v.ambiguous, v.prevIsBefore, v.movingPrevIsBefore, v.movingMatched,
        v.prevIsOwn, v.zero, v.neither,
        v.movingMatched == 0                                 ? "NOT tested (nothing moved between the two frames)"
        : v.movingPrevIsBefore * 100 >= v.movingMatched * 95 ? "IS the frame before's world"
                                                             : "is NOT the frame before's world");
    t.matched = v.matched, t.movingMatched = v.movingMatched, t.movingPrevIsBefore = v.movingPrevIsBefore;
    t.prevIsOwn = v.prevIsOwn, t.zero = v.zero;
    const ObjSpace& s = space;
    t.statics = s.statics, t.staticsShifted = s.shifted;
    logf(
        "d3d12 multiview: object motion log: pair %u/%u: space: %u static draws (world == prevWorld) matched, the same "
        "world in both frames %u, shifted %u (median shift %.3f %.3f %.3f), median |translation| %.1f -> %s; the pair "
        "analysed in %.1f ms",
        obj.pairFirst, obj.pairFirst + 1, s.statics, s.same, s.shifted, s.shift[0], s.shift[1], s.shift[2],
        s.medianTranslation,
        !s.statics                  ? "not told (no static draw matched)"
        : s.shifted * 2 > s.statics ? "camera-relative (static objects move with the camera)"
                                    : "absolute (static objects keep their world)",
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

}  // namespace

// The upload buffer holding [va, va + need) and the offset there (null: not followed, or not an upload heap's).
ID3D12Resource* upload_at(D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 need, UINT64& offset, UINT64& left, bool& unseen) {
    ID3D12Resource* buf = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS lo = 0, hi = 0;
    uint8_t heap = 0;
    // (the heap type as the buffer was made, kept only while its sentinel watches it: read under the same lock as the
    // range, never asked of the buffer, which may be gone)
    AcquireSRWLockShared(&liveBufLock);
    auto it = liveBufs.upper_bound(va);
    if (it != liveBufs.begin() && (--it)->second.end >= va + need) {
        buf = static_cast<ID3D12Resource*>(const_cast<void*>(it->second.buffer)), lo = it->first, hi = it->second.end;
        if (const auto h = liveBufHeaps.find(lo); h != liveBufHeaps.end()) heap = h->second;
    }
    ReleaseSRWLockShared(&liveBufLock);
    unseen = !buf;
    if (!buf) return nullptr;
    offset = va - lo, left = hi - va;
    // (an upload heap's buffer is always a copy source; the game keeps it alive and unchanged until its own draw,
    // recorded right after our copy in the same list, has run: the same duty our copy relies on)
    return heap == D3D12_HEAP_TYPE_UPLOAD ? buf : nullptr;
}

// A one-instance draw (ACE's tyres): what its root parameters hold, CBVs copied, constants as set.
void obj_tyre(List* l, ListState& s, ObjFrame& f, ID3D12Resource* rb, UINT indices) {
    const std::shared_ptr<const RootShape> shape = s.gfxRoot ? shape_of(s.gfxRoot) : nullptr;
    if (!shape || f.tyres.load(std::memory_order_relaxed) >= kObjTyres) return;
    const uint32_t t = f.tyres.fetch_add(1, std::memory_order_relaxed);
    if (t >= kObjTyres) return;
    ObjTyre& y = f.tyre[t];
    y = ObjTyre{};
    const std::pair<uint64_t, uint64_t> h = pso_hashes(s.gamePso);
    y.vs = h.first, y.ps = h.second, y.indices = indices;
    for (uint32_t i = 0; i < shape->params.size() && i < kObjTyreParams; ++i) {
        const TableShape& ts = shape->params[i];
        if (ts.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            y.kind[i] = 1, y.va[i] = s.gfxTables[i];
        } else if (ts.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            y.kind[i] = 2, y.constants[i] = std::min<uint32_t>(ts.constants, 16);
            if (s.gfxConsts)
                for (uint32_t k = 0; k < y.constants[i]; ++k) y.value[i][k] = s.gfxConsts[i * 64 + k];
        } else if (ts.type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            y.va[i] = s.gfxCbv[i];
            UINT64 off = 0, left = 0;
            bool unseen = false;
            ID3D12Resource* buf = y.va[i] ? upload_at(y.va[i], 16, off, left, unseen) : nullptr;
            y.kind[i] = buf ? 3 : 5;
            if (buf) {
                Own own;
                l->CopyBufferRegion(rb, kObjTyreAt + (t * kObjTyreParams + i) * kObjTyreBytes, buf, off,
                                    std::min<UINT64>(left, kObjTyreBytes));
            }
        } else {
            y.kind[i] = 4;
        }
    }
}

void obj_draw(List* l, ListState& s, UINT indices, UINT instances) {
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (objArmed.load(std::memory_order_acquire) != stamp) return;  // (the frame end reset it before arming)
    ObjFrame& f = obj.frames[stamp & 1];
    ID3D12Resource* rb = f.rbNow.load(std::memory_order_acquire);
    if (f.stamp.load(std::memory_order_relaxed) != stamp || f.closed || !rb) return;
    // (no copy of ours inside a render pass or in a bundle: a bundle replayed later would write into our read-back)
    if (s.renderPass) return void(f.inPass.fetch_add(1, std::memory_order_relaxed));
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && l->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE)
        return void(f.inBundle.fetch_add(1, std::memory_order_relaxed));
    if (s.predicated) f.predicated.fetch_add(1, std::memory_order_relaxed);
    // (the tyres: one-instance draws on the cars' root signature only, the one with a block at root parameter 2)
    if (instances == 1 && s.gfxCbv[2]) obj_tyre(l, s, f, rb, indices);
    // (the block: root 2's CBV as the list set it; the list state hooks follow root CBVs)
    const D3D12_GPU_VIRTUAL_ADDRESS va = s.gfxCbv[2];
    if (!va) return void(f.noRoot2.fetch_add(1, std::memory_order_relaxed));
    UINT64 off = 0, left = 0;
    bool unseen = false;
    ID3D12Resource* buf = upload_at(va, kObjBlockBytes, off, left, unseen);
    if (unseen) return void(f.unseen.fetch_add(1, std::memory_order_relaxed));
    if (!buf) return void(f.notUpload.fetch_add(1, std::memory_order_relaxed));
    const uint32_t slot = f.slots.fetch_add(1, std::memory_order_relaxed);
    if (slot >= kObjSlots) return void(f.overflow.fetch_add(1, std::memory_order_relaxed));
    const std::pair<uint64_t, uint64_t> h = pso_hashes(s.gamePso);
    f.meta[slot] = {h.first, h.second, indices, instances, s.targetRoomsN != 0};
    Own own;
    l->CopyBufferRegion(rb, static_cast<UINT64>(slot) * kObjSlotBytes, buf, off, kObjBlockBytes);
}

void obj_indirect() {
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (objArmed.load(std::memory_order_relaxed) == stamp)
        obj.frames[stamp & 1].indirect.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace impl

void set_object_motion_log(bool on) {
    if (impl::objLogOn.exchange(on) == on) return;
    if (!on) impl::objArmed.store(0);
    if (on) {  // (each switch on: a fresh budget, the first pair at once)
        std::lock_guard<std::mutex> lock(impl::obj.lock);
        impl::obj.pairsLogged = 0, impl::obj.lastPair = 0;
        const uint32_t notArmed = impl::obj.notArmed;
        impl::obj.last = ObjectMotionTestResult{};  // (the tests: this switch's pairs from 1)
        impl::obj.last.notArmed = notArmed;
        if (impl::obj.state == 1) impl::obj.state = 0;
    }
    log_line(on ? "d3d12 multiview: object motion log ON (ace_object_motion_log=1): every 10 s two consecutive frames' "
                  "direct draws' root-2 blocks copied on the GPU and read back late, numbers only"
                : "d3d12 multiview: object motion log off (ace_object_motion_log=0)");
}

void object_motion_frame() {
    using namespace impl;
    if (!objLogOn.load(std::memory_order_relaxed)) return;
    if (!is_active() || !device || !queue) return;
    std::lock_guard<std::mutex> lock(obj.lock);
    if (!aaStateHooked && aaListVtable) {  // (root CBVs followed: the list state hooks)
        const bool stateOn = aa_state_hooks(true);
        if (!obj.saidHooks) {
            obj.saidHooks = true;
            logf("d3d12 multiview: object motion log: the list state hooks %s",
                 stateOn ? "on" : "NOT on: nothing read");
        }
    }
    if (!opts.liveEyes) {  // (only a game's mod starts live eyes, ACE's: without them nothing is armed)
        if (!obj.saidUnready)
            log_line(
                "d3d12 multiview: object motion log: nothing recorded: live eyes aren't on (the game's mod starts "
                "them; "
                "without them the game's per-draw buffers aren't followed)");
        obj.saidUnready = true;
        return;
    }
    if (!obj_setup()) return;
    const uint32_t now = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    const ULONGLONG ms = GetTickCount64();
    if (obj.state == 0) {
        if (obj.pairsLogged >= kObjPairsMost || (obj.lastPair && ms - obj.lastPair < kObjEveryMs)) return;
        obj.pairFirst = now + 2;  // (two frames on: every list of them recorded after this)
        reset_frame(obj.frames[obj.pairFirst & 1], obj.pairFirst);
        reset_frame(obj.frames[(obj.pairFirst + 1) & 1], obj.pairFirst + 1);
        if (!obj.frames[0].rb || !obj.frames[1].rb) {  // (a retired read-back not made again: asked at the next pair)
            ++obj.notArmed, obj.last.notArmed = obj.notArmed;
            obj.lastPair = ms;
            for (ObjFrame& f : obj.frames) f.used = false;  // (nothing armed: nothing of ours to wait for)
            return log_line(
                "d3d12 multiview: object motion log: a pair not armed: a read-back of ours couldn't be made (the "
                "next pair asks again)");
        }
        objArmed.store(obj.pairFirst);
        obj.state = 1;
        return;
    }
    if (obj.state == 1) {
        if (now == obj.pairFirst || now == obj.pairFirst + 1) {  // (the frame's lists submitted: our fence after them)
            ObjFrame& f = obj.frames[now & 1];
            if (now == obj.pairFirst + 1) copy_rows(f);
            f.fenceValue = ++obj.fenceValue;
            {
                Own own;
                queue->Signal(obj.fence.Get(), f.fenceValue);
            }
            if (obj.rowsInverse >= 0 && now == obj.pairFirst + 1) obj.rowsListValue = f.fenceValue;
            f.closed.store(true);
            objArmed.store(now == obj.pairFirst ? now + 1 : 0);
            if (now == obj.pairFirst + 1) obj.state = 2;
        } else if (now > obj.pairFirst + 1) {
            objArmed.store(0), obj.state = 0, obj.lastPair = ms;  // (frames skipped past the pair: given up)
        }
        return;
    }
    const uint64_t done = obj.fence->GetCompletedValue();
    if (done == UINT64_MAX) return void(obj.state = 0);
    if (done < obj.frames[(obj.pairFirst + 1) & 1].fenceValue) return;  // (never waited for)
    analyse_pair();
    ++obj.pairsLogged;
    obj.lastPair = ms;
    obj.state = 0;
}

}  // namespace simqvfr::mv12

namespace simqvfr::mv12 {
void object_motion_make_fails_for_tests(int n) {
    impl::objMakeFailsForTests.store(n);
}
ObjectMotionTestResult object_motion_last_for_tests() {
    std::lock_guard<std::mutex> lock(impl::obj.lock);
    return impl::obj.last;
}
void object_motion_every_for_tests(bool now) {  // (the tests: the next pair at once, not 10 s on)
    std::lock_guard<std::mutex> lock(impl::obj.lock);
    if (now) impl::obj.lastPair = 0;
}
bool object_motion_armed_for_tests() {
    return impl::objArmed.load() == static_cast<uint32_t>(impl::frames.load() + 1);
}
}  // namespace simqvfr::mv12
