// [experiment] ace_object_motion: the game's moving draws as volumes on the MSAA camera route's vectors. See
// object_volumes.h. (recon: ace/object-motion)
#include "engine/multiview/object_volumes.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/logic_object_motion.h"
#include "engine/multiview/object_volumes_tests.h"
#include "engine/d3d12_volumes.h"
#include "engine/periphery_mip.h"
#include "engine/multiview/msaa_vectors_shader.h"

#include "log.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace simqvfr::mv12 {
namespace impl {

extern SRWLOCK liveBufLock;         // (live_consts.cpp: the game's buffers as made, live eyes on)
extern std::atomic<bool> objLogOn;  // (object_motion.cpp: ace_object_motion_log)
extern std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS, uint8_t> liveBufHeaps;  // (its heap type, while watched)
std::atomic<bool> volOn{false};
bool volAnyPassForTests = false;  // (the tests' draws bind no room)
std::atomic<int> volMode{0};      // 1 the volumes, 2 the copies and proofs with the volumes held off
std::atomic<bool> volOwn{false};  // our own car's parts as volumes (else the route's cockpit rule keeps them)
std::atomic<uint32_t> objVolArmed{0};

namespace {

constexpr uint32_t kVolSlots = 2048;  // draws a frame (more: counted, not copied)
constexpr uint32_t kVolLists = 32;    // the game's lists a frame whose submissions are followed (more: not copied)
constexpr uint32_t kVolRing = 3;      // read-backs in flight
constexpr uint32_t kVolRecent = 60;   // a mesh that moved within this many frames is a candidate
constexpr uint32_t kVolMost = SQVFR_VECTORS_MAX_VOLUMES;
constexpr uint32_t kVolPerPart = 160;  // the share of volumes given part by part to the objects largest on screen
constexpr UINT64 kVolBlocksBytes = static_cast<UINT64>(kVolSlots) * kObjSlotBytes;
constexpr UINT64 kVolRowsMost = 4096;  // the rows copied beside the blocks (the camera, the current block's check)

// The entry that draws volumes onto a vector texture (d3d12_volumes::apply; the tests may hand their own; null:
// nothing copied, the volumes off with a line).
using ApplyFn = bool (*)(const char*, const SqvfrVectorsView&, const d3d12_volumes::Target&, d3d12_volumes::Result*);
ApplyFn volApply = &d3d12_volumes::apply;

// A game list holding this frame's copies: how often and where it was submitted since (its recording, by recordGen).
struct VolList {
    const void* list = nullptr;
    uint64_t gen = 0;
    uint32_t submits = 0;
    const void* queue = nullptr;
    bool otherQueue = false;
};
struct VolFrame {  // the draws of one frame stamp being recorded (by its parity)
    std::atomic<uint32_t> stamp{0};
    std::atomic<uint32_t> slots{0}, overflow{0}, unseen{0}, inPass{0}, inBundle{0}, listsFull{0}, otherPass{0},
        predicated{0};
    uint64_t mesh[kVolSlots] = {};
    uint8_t listOf[kVolSlots] = {};
    SRWLOCK listLock = SRWLOCK_INIT;  // (lists: a new one added by a draw, submissions counted)
    VolList lists[kVolLists];
    uint32_t listN = 0;
    ComPtr<ID3D12Resource> blocks;  // default heap, resting COMMON (the game's lists copy into it: promoted, decayed)
    std::atomic<ID3D12Resource*> blocksNow{nullptr};
    bool used = false, clean = true;  // (clean: every list holding its copies was proven: none can write it later)
};
struct VolDumpOut {  // a dumped frame's text, written outside vol.lock
    uint64_t dump = 0;
    uint32_t stamp = 0;
    size_t blocks = 0;
    std::string text;
};
struct VolBack {  // a frame's blocks and rows read back
    ComPtr<ID3D12Resource> rb;
    uint32_t stamp = 0, slots = 0;
    std::vector<uint64_t> mesh;
    std::vector<uint8_t> ok;  // (the slot's list proven: its block is this frame's)
    uint64_t fenceValue = 0;
    bool pending = false;
    uint32_t inverseRow = 0;
    int offsetRow = -1, offsetComp = 0;  // (each eye's viewport offset in its slot's rows)
    uint64_t roomGen = 0;                // (the depth room it was read from)
};
struct Vol {
    std::mutex lock;  // (the frame end; the hook touches the frames by their atomics, its own slot and listLock)
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    VolFrame frames[2];
    VolBack back[kVolRing];
    uint32_t nextBack = 0;
    ComPtr<ID3D12Resource> identityUp;  // an identity matrix (upload), copied into our rows buffer at each call
    std::unordered_map<uint64_t, ObjMesh> meshes;
    std::vector<ObjDraw> lastDraws;  // the last frame read back (the next one's checks against it)
    std::vector<uint64_t> lastMesh;
    // (take_back's working vectors, kept between read-backs: their room made once, none a read-back)
    std::vector<ObjDraw> nextDraws, movingNow, movingBefore;
    std::vector<uint64_t> nextMesh;
    uint32_t lastStamp = 0;
    float lastCamera[3] = {};
    bool proven = false, columns = false, currentOk = false, currentSaid = false, spaceOk = false;
    bool relative = false;  // the worlds relative to the camera of the frame now (ACE's): T(camera) the view
    uint32_t provenPairs = 0;
    float camera[3] = {};
    float forward[3] = {0, 0, 1};
    uint32_t planSaidAt = 0;  // (the budget's line: at most once every 300 frames)
    float eyeAt[2][2] = {};   // each eye's place in the depth copy (its viewport offset, from the read-back rows)
    bool eyeKnown[2] = {};
    uint64_t eyeGen = 0;                                // (the room generation those places were read in)
    std::unordered_map<uint64_t, ObjLevelMemo> levels;  // (each object's budget level, held a while)
    std::vector<std::pair<uint32_t, uint64_t>> dumps;   // (frames the paced generator dumped: stamp, dump number)
    std::vector<VolDumpOut> dumpOut;                    // (their text, written outside the lock)
    uint32_t cutAt = 0;                                 // (the last camera cut's frame: nothing learnt from before it)
    bool waitCut = false;                               // (no volumes until a read-back from after the cut)
    ULONGLONG moveSaidAt = 0;                           // (the move limit's line: at most once in 10 s)
    struct Second {                                     // (the once-a-second line's counts)
        ULONGLONG at = 0;
        uint32_t frames = 0, copied = 0, overflow = 0, listsFull = 0, unseen = 0, inPass = 0, inBundle = 0,
                 otherPass = 0, predicated = 0;
        uint32_t calls = 0, unprovenFrames = 0, retired = 0, readBacks = 0;
        double learnUs = 0;
    } sec;
    const char* offWhy = "not proven yet: the session's read-backs haven't shown the block's layout and prevWorld";
    const char* saidWhy = nullptr;
    ULONGLONG saidAt = 0;
    bool upSaid = false;
    bool currentSaidOk = false;  // (the current block's verdict last logged, when, and the changes since)
    ULONGLONG currentSaidAt = 0;
    uint32_t currentFlips = 0;
    LONGLONG frameAt = 0;  // (the last frame's QPC time; the smoothed frame time; the move limit last said)
    float frameS = 0, moveSaid = 0;
    float frameForTests = 0;         // (the tests' frame time for the move limit: 0 the measured one)
    uint32_t secMask = 0xffffffffu;  // (the second's line without the log key: its counts that weren't zero)
    VolumesTestCounts counts;
    std::vector<SqvfrVectorsVolume> volumes;
};
Vol vol;

void say_off(const char* why) {
    vol.offWhy = why;
    if (vol.saidWhy == why) return;  // (each reason once while it stays; a new one at most once a second)
    const ULONGLONG ms = GetTickCount64();
    if (vol.saidAt && ms - vol.saidAt < 1000) return;
    vol.saidWhy = why, vol.saidAt = ms;
    logf("d3d12 multiview: object motion: volumes kept off: %s (the camera's vectors as they are)", why);
}

// Every object of ours let go: retired (kept alive for kGraveFrames frames: lists in flight may still copy into the
// blocks or our list into a read-back). The key off, a new device, the session's route gone. (vol.lock)
void vol_release(const char* why) {
    if (!vol.device && !vol.fence) return;
    objVolArmed.store(0);
    for (VolFrame& f : vol.frames)
        f.blocksNow.store(nullptr), bury(std::move(f.blocks)), f.used = false, f.clean = true, f.stamp.store(0);
    for (VolBack& b : vol.back) bury(std::move(b.rb)), b = VolBack{};
    bury(std::move(vol.identityUp));
    vol.fence.Reset();  // (our Signal on it held by the queue's own reference until it ran)
    vol.device = nullptr, vol.nextBack = 0;
    vol.meshes.clear(), vol.lastDraws.clear(), vol.lastMesh.clear(), vol.lastStamp = 0;
    vol.proven = vol.spaceOk = vol.currentOk = vol.currentSaid = false, vol.provenPairs = 0;
    ++vol.counts.released;
    logf("d3d12 multiview: object motion: our buffers let go (%s)", why);
}

bool make_buffer(D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES st, ComPtr<ID3D12Resource>& out) {
    const D3D12_HEAP_PROPERTIES hp{type};
    const D3D12_RESOURCE_DESC d{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    Own own;
    return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&out)));
}

bool vol_setup() {
    if (!device) return false;
    if (vol.device == device.Get() && vol.fence) return true;
    if (vol.device) vol_release("a new device");
    Own own;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&vol.fence)))) return false;
    bool ok = make_buffer(D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ, vol.identityUp);
    for (VolFrame& f : vol.frames)
        ok = ok && make_buffer(D3D12_HEAP_TYPE_DEFAULT, kVolBlocksBytes, D3D12_RESOURCE_STATE_COMMON, f.blocks);
    for (VolBack& b : vol.back)
        ok = ok && make_buffer(D3D12_HEAP_TYPE_READBACK, kVolBlocksBytes + kVolRowsMost, D3D12_RESOURCE_STATE_COPY_DEST,
                               b.rb);
    float* m = nullptr;
    if (!ok || FAILED(vol.identityUp->Map(0, nullptr, reinterpret_cast<void**>(&m)))) {
        vol.device = device.Get();  // (what was made let go the same way)
        vol_release("not all made");
        return false;
    }
    const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::memcpy(m, id, sizeof(id));
    vol.identityUp->Unmap(0, nullptr);
    vol.device = device.Get();
    log_line(
        "d3d12 multiview: object motion: set up (2 x 512 KB of blocks a frame, 3 read-backs; the volumes off until the "
        "session proves the block's layout, prevWorld, the space and the resolve's current block)");
    return true;
}

// The current block (right after the inverse) checked against the inverse, and the camera's place, from a slot's rows
// as read back. (vol.lock)
void check_rows(const float* slot, uint32_t inverseRow) {
    if (inverseRow + 8 > 32) {  // (the inverse and the current block within a slot's 32 rows)
        if (vol.currentOk || !vol.currentSaid)
            logf(
                "d3d12 multiview: object motion: the resolve's inverse block at row %u leaves no current block within "
                "a slot's 32 rows: the volumes off",
                inverseRow);
        vol.currentOk = false, vol.currentSaid = true;
        return;
    }
    const float* r2 = slot + 4 + 4 * (inverseRow + 2);  // (the camera: (0, 0, 1, 0) through the inverse, row vectors)
    if (std::fabs(r2[3]) > 1e-12f)
        for (int k = 0; k < 3; ++k) vol.camera[k] = r2[k] / r2[3];
    {  // (where it looks: the view's centre at half depth through the inverse, less the camera)
        const float* r3 = slot + 4 + 4 * (inverseRow + 3);
        float p[4];
        for (int j = 0; j < 4; ++j) p[j] = 0.5f * r2[j] + r3[j];
        if (std::fabs(p[3]) > 1e-12f) {
            float f[3], n = 0;
            for (int k = 0; k < 3; ++k) f[k] = p[k] / p[3] - vol.camera[k], n += f[k] * f[k];
            n = std::sqrt(n);
            if (n > 1e-6f && std::isfinite(n))
                for (int k = 0; k < 3; ++k) vol.forward[k] = f[k] / n;
        }
    }
    if (!vol.upSaid) {  // (the floor cut takes y as up: the rows' camera says whether it is)
        const float* r1 = slot + 4 + 4 * (inverseRow + 1);
        const float* r3 = slot + 4 + 4 * (inverseRow + 3);
        float u[4], up[3], n = 0;
        for (int j = 0; j < 4; ++j) u[j] = r1[j] + 0.5f * r2[j] + r3[j];
        if (std::fabs(u[3]) > 1e-12f && std::fabs(r2[3]) > 1e-12f) {
            for (int k = 0; k < 3; ++k) up[k] = u[k] / u[3] - r2[k] / r2[3], n += up[k] * up[k];
            n = std::sqrt(n);
            if (n > 1e-6f && std::isfinite(n)) {
                vol.upSaid = true;
                logf("d3d12 multiview: object motion: the rows' camera up %.3f %.3f %.3f: %s", up[0] / n, up[1] / n,
                     up[2] / n,
                     std::fabs(up[1] / n) >= 0.5f ? "the world's up is y (the floor cut's axis)"
                                                  : "the world's up is NOT y here: the floor cut may cut a side");
            }
        }
    }
    const float* inv = slot + 4 + 4 * inverseRow;
    const float* cur = inv + 16;
    // (each element against the float rounding its own terms carry: positions far from the origin round more)
    double ratio = 0, worst = 0;
    const bool ok = obj_current_check(inv, cur, &ratio, &worst);
    if (ok != vol.currentOk) ++vol.currentFlips;
    const ULONGLONG ms = GetTickCount64();
    // (the first verdict and a change at once; changes after that at most once a second, with their count)
    if (!vol.currentSaid || (ok != vol.currentSaidOk && ms - vol.currentSaidAt >= 1000)) {
        logf(
            "d3d12 multiview: object motion: the resolve's current block (rows %u-%u) x its inverse block = the "
            "identity within %.3g (%.2f of its rounding bound) -> %s (%u changes since the last line)",
            inverseRow + 4, inverseRow + 7, worst, ratio,
            ok ? "taken as the view-projection of now" : "NOT the view-projection of now: the volumes off",
            vol.currentFlips);
        vol.currentSaidOk = ok, vol.currentSaidAt = ms, vol.currentFlips = 0;
    }
    vol.currentOk = ok, vol.currentSaid = true;
}

// A dumped frame's blocks and rows as text, beside the paced frame generator's dump (framegen-paced-dump-N): the
// offline object-box script lays each car's box into the dumped depth with them. (vol.lock)
void write_dump(uint64_t dump, const VolBack& b, const uint8_t* p, const std::vector<ObjDraw>& draws,
                const std::vector<uint64_t>& mesh) {
    VolDumpOut o;
    o.dump = dump, o.stamp = b.stamp, o.blocks = draws.size();
    std::string& out = o.text;
    out.reserve(4096 + draws.size() * 560);
    char t[512];
    std::snprintf(t, sizeof(t),
                  "multiview frame %u\nspace %s\nlayout %s\ninverseRow %u\nviewport row %d component %d\n", b.stamp,
                  vol.relative ? "relative" : "absolute", vol.columns ? "columns" : "rows", b.inverseRow, b.offsetRow,
                  b.offsetComp);
    out += t;
    for (int e = 0; e < 2; ++e) {  // (each eye's slot of this stamp's parity: the resolve's 32 rows)
        const float* rows =
            reinterpret_cast<const float*>(p + kVolBlocksBytes + (e * 2 + (b.stamp & 1)) * kMvvSlotBytes) + 4;
        out += "eye " + std::to_string(e) + " rows";
        for (int i = 0; i < 32 * 4; ++i) {
            std::snprintf(t, sizeof(t), " %.9g", rows[i]);
            out += t;
        }
        out += "\n";
    }
    for (size_t i = 0; i < draws.size(); ++i) {  // (the eyes' passes only: the others aren't copied)
        const ObjDraw& d = draws[i];
        uint32_t id;
        std::memcpy(&id, d.f + 32, 4);
        std::snprintf(t, sizeof(t), "draw %zu mesh %016llx landed %d orientation %d id %u pass eye block", i,
                      static_cast<unsigned long long>(mesh[i]), d.landed ? 1 : 0, obj_orientation(d.f), id);
        out += t;
        for (int k = 0; k < 48; ++k) {
            std::snprintf(t, sizeof(t), " %.9g", d.f[k]);
            out += t;
        }
        out += "\n";
    }
    vol.dumpOut.push_back(std::move(o));  // (written by vol_frame once vol.lock is let go)
}
// The dumps' text into their folders, outside vol.lock (on the game's thread at its frame's end: the time is said).
void flush_dumps() {
    std::vector<VolDumpOut> out;
    {
        std::lock_guard<std::mutex> lock(vol.lock);
        out.swap(vol.dumpOut);
    }
    for (const VolDumpOut& o : out) {
        const auto t0 = std::chrono::steady_clock::now();
        const std::wstring folder = log_directory() + L"\\framegen-paced-dump-" + std::to_wstring(o.dump);
        CreateDirectoryW(folder.c_str(), nullptr);
        std::ofstream f(folder + L"\\object_motion.txt", std::ios::binary);
        const bool opened = f.is_open();
        if (opened) f.write(o.text.data(), static_cast<std::streamsize>(o.text.size())), f.close();
        const bool ok = opened && !f.fail();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ok)
            logf(
                "d3d12 multiview: object motion: dump %llu (multiview frame %u): %zu blocks and both eyes' rows "
                "written (%zu KB in %.1f ms, on the game's thread)",
                static_cast<unsigned long long>(o.dump), o.stamp, o.blocks, o.text.size() / 1024, ms);
        else
            logf("d3d12 multiview: object motion: dump %llu (multiview frame %u): object_motion.txt NOT written (%s)",
                 static_cast<unsigned long long>(o.dump), o.stamp, opened ? "a write failed" : "not opened");
    }
}

// A frame read back: the meshes learnt (bounds, place, moved lately, moving with the camera), the layout, prevWorld
// and the space checked. Slots whose list wasn't proven are left out (their block may be another frame's). (vol.lock)
void take_back(VolBack& b) {
    const auto t0 = std::chrono::steady_clock::now();
    struct Timed {
        std::chrono::steady_clock::time_point t0;
        ~Timed() {
            const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
            vol.counts.learnUsMost = std::max(vol.counts.learnUsMost, static_cast<float>(us));
            vol.sec.learnUs += us;
        }
    } timed{t0};
    void* p = nullptr;
    const D3D12_RANGE all{0, static_cast<SIZE_T>(kVolBlocksBytes + kVolRowsMost)};
    if (!b.rb || FAILED(b.rb->Map(0, &all, &p))) return;
    std::vector<ObjDraw>& draws = vol.nextDraws;  // (swapped into lastDraws at the end)
    std::vector<uint64_t>& mesh = vol.nextMesh;
    draws.clear(), mesh.clear();
    draws.reserve(b.slots), mesh.reserve(b.slots);
    for (uint32_t i = 0; i < b.slots; ++i) {
        if (i < b.ok.size() && !b.ok[i]) continue;
        ObjDraw& d = draws.emplace_back();
        std::memcpy(d.f, static_cast<const uint8_t*>(p) + static_cast<size_t>(i) * kObjSlotBytes, kObjBlockBytes);
        bool any = false;
        for (float v : d.f) any = any || v != 0;
        d.landed = any;
        d.indices = static_cast<uint32_t>(b.mesh[i]), d.instances = 2, d.vs = b.mesh[i], d.ps = 0;
        mesh.push_back(b.mesh[i]);
    }
    for (int e = 0; e < 2 && b.offsetRow >= 0 && b.offsetRow < 32 && b.offsetComp >= 0 && b.offsetComp < 3; ++e) {
        const float* slot = reinterpret_cast<const float*>(static_cast<const uint8_t*>(p) + kVolBlocksBytes +
                                                           (e * 2 + (b.stamp & 1)) * kMvvSlotBytes);
        const float* row = slot + 4 + 4 * b.offsetRow + b.offsetComp;
        if (std::isfinite(row[0]) && std::isfinite(row[1]) && row[0] >= 0 && row[1] >= 0)
            vol.eyeAt[e][0] = row[0], vol.eyeAt[e][1] = row[1], vol.eyeKnown[e] = true, vol.eyeGen = b.roomGen;
    }
    // (a frame the paced frame generator dumped: its blocks and both eyes' rows into the dump's folder)
    for (size_t w = 0; w < vol.dumps.size(); ++w)
        if (vol.dumps[w].first == b.stamp) {
            write_dump(vol.dumps[w].second, b, static_cast<const uint8_t*>(p), draws, mesh);
            vol.dumps.erase(vol.dumps.begin() + static_cast<std::ptrdiff_t>(w));
            break;
        }
    // (eye 0's slot of this stamp's parity: its header, then the rows)
    check_rows(reinterpret_cast<const float*>(static_cast<const uint8_t*>(p) + kVolBlocksBytes +
                                              (b.stamp & 1) * kMvvSlotBytes),
               b.inverseRow);
    const D3D12_RANGE none{0, 0};
    b.rb->Unmap(0, &none);
    if (draws.empty() && b.slots)
        return;  // (none of its lists proven: nothing of this frame read; the proofs as they were)
    if (vol.waitCut && static_cast<int32_t>(b.stamp - vol.cutAt) <= 0)
        return;  // (from before the camera cut: its places about the old camera, nothing learnt)
    // (the layout judged block by block: the way most blocks store their world is taken, the others are left out
    // of everything below; refused only when no way holds half the blocks)
    uint32_t rowsN = 0, colsN = 0, landedN = 0;
    for (const ObjDraw& d : draws)
        if (d.landed) {
            ++landedN;
            const int o = obj_orientation(d.f);
            rowsN += o == 1 ? 1 : 0, colsN += o == 2 ? 1 : 0;
        }
    const int way = colsN > rowsN ? 2 : 1;
    const char* why = landedN < 8                            ? "fewer than 8 blocks read back"
                      : std::max(rowsN, colsN) * 2 < landedN ? "no way of storing the world holds half the blocks"
                                                             : nullptr;
    uint32_t otherWay = 0;
    for (ObjDraw& d : draws)
        if (d.landed && obj_orientation(d.f) != way) d.landed = false, ++otherWay;
    vol.counts.otherWay = otherWay;
    if (why) {
        vol.proven = false, vol.provenPairs = 0;
        say_off(why);
    }
    const bool consecutive = vol.lastStamp && b.stamp == vol.lastStamp + 1;
    float camMoved[3];
    for (int k = 0; k < 3; ++k) camMoved[k] = vol.camera[k] - vol.lastCamera[k];
    if (!why) {
        const ObjLearnt learnt = obj_learn(draws, mesh, b.stamp, vol.meshes);
        vol.counts.groups = static_cast<uint32_t>(learnt.groups),
        vol.counts.sharedMeshes = static_cast<uint32_t>(learnt.shared);
    }
    // (the proofs on every read-back until proven; once proven prevWorld and the share moving with the camera on
    // every read-back, the static draws' space on every 30th)
    const bool prove = !vol.proven || vol.counts.readBacks % 30 == 0;
    if (!why && consecutive) {
        std::vector<ObjDraw>&movingNow = vol.movingNow, &movingBefore = vol.movingBefore;
        movingNow.clear(), movingBefore.clear();
        uint32_t landed = 0;
        for (const ObjDraw& d : draws)
            if (d.landed) {
                ++landed;
                if (obj_moving_at(d.f)) movingNow.push_back(d);
            }
        for (const ObjDraw& d : vol.lastDraws)
            if (d.landed && obj_moving_at(d.f)) movingBefore.push_back(d);
        ObjSpaceKind kind{vol.relative ? 2 : 1, ""};
        if (prove || !vol.spaceOk) {
            kind = obj_space_kind(obj_space(vol.lastDraws, draws), camMoved, landed,
                                  static_cast<uint32_t>(movingNow.size()));
        } else {
            const float cm =
                std::sqrt(camMoved[0] * camMoved[0] + camMoved[1] * camMoved[1] + camMoved[2] * camMoved[2]);
            if (cm > 0.01f && landed >= 50 && movingNow.size() * 10 >= landed * 9)
                kind = {-1,
                        "nearly every draw's world moves as the camera moves: worlds about each frame's camera "
                        "with prevWorld about the frame before's (not ACE's way)"};
        }
        if (kind.kind > 0) {
            if (vol.spaceOk && (kind.kind == 2) != vol.relative) vol.proven = false, vol.provenPairs = 0;
            vol.spaceOk = true, vol.relative = kind.kind == 2;
        } else if (kind.kind < 0) {
            vol.spaceOk = false, vol.proven = false, vol.provenPairs = 0;
            say_off(kind.why);
        } else if (!vol.spaceOk) {
            say_off(kind.why);
        }
        // (prevWorld: the frame before's world, moved by the camera's step when the worlds are about the camera now)
        const ObjPrevVerdict v = obj_prev_verdict(movingBefore, movingNow, vol.relative ? camMoved : nullptr);
        if (v.movingMatched >= 8) {
            const bool right = v.movingPrevIsBefore * 100 >= v.movingMatched * 95;
            if (!right) {
                vol.proven = false, vol.provenPairs = 0;
                say_off(vol.relative ? "prevWorld isn't the frame before's world moved by the camera's step"
                                     : "prevWorld isn't the frame before's world (the last read-backs)");
            } else if (++vol.provenPairs >= 2 && vol.spaceOk && !vol.proven) {
                vol.proven = true;
                vol.columns = way == 2;
                vol.saidWhy = nullptr;
                logf(
                    "d3d12 multiview: object motion: volumes ON: the world stored as %s (%u blocks the other way left "
                    "out), prevWorld the frame before's world%s (%u of %u moving draws, two frames in a row), the "
                    "worlds %s",
                    vol.columns ? "columns" : "rows", otherWay, vol.relative ? " moved by the camera's step" : "",
                    v.movingPrevIsBefore, v.movingMatched,
                    vol.relative ? "relative to the camera of the frame now (T(camera) handed as the view)"
                                 : "in the rows' world");
            }
        }
    }
    if (vol.meshes.size() > 8192) vol.meshes.clear();  // (a bound: a long session's meshes learnt again)
    vol.lastDraws.swap(draws), vol.lastMesh.swap(mesh);  // (the old ones' room kept for the next read-back)
    vol.lastStamp = b.stamp;
    std::memcpy(vol.lastCamera, vol.camera, sizeof(vol.camera));
    if (vol.waitCut) {
        vol.waitCut = false;
        logf("d3d12 multiview: object motion: frame %u read back after the camera cut at %u: volumes again", b.stamp,
             vol.cutAt);
    }
    ++vol.counts.readBacks, ++vol.sec.readBacks;
}

// The frame's game list `l` (recording `gen`) in its table: its index, or -1 when the table is full. (thread-safe)
int list_index(VolFrame& f, const void* l, uint64_t gen) {
    AcquireSRWLockExclusive(&f.listLock);
    int at = -1;
    for (uint32_t i = 0; i < f.listN && at < 0; ++i)
        if (f.lists[i].list == l && f.lists[i].gen == gen) at = static_cast<int>(i);
    if (at < 0 && f.listN < kVolLists) at = static_cast<int>(f.listN), f.lists[f.listN++] = {l, gen, 0, nullptr, false};
    ReleaseSRWLockExclusive(&f.listLock);
    return at;
}

// Whether list i of the frame holds copies that ran before ours: submitted once, on our queue, by the frame's end.
bool list_proven(const VolList& e) {
    return e.submits == 1 && !e.otherQueue && e.queue == queue.Get();
}

}  // namespace

bool vol_wanted() {
    return volOn.load(std::memory_order_relaxed);
}
namespace {
void turn(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER rb{};
    rb.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    cl->ResourceBarrier(1, &rb);
}
}  // namespace
void vol_keep(ID3D12GraphicsCommandList* cl, ID3D12Resource* motion, ID3D12Resource* keep) {
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    turn(cl, motion, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
    turn(cl, keep, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(keep, motion);
    turn(cl, keep, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    turn(cl, motion, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
}
void vol_put_back(ID3D12GraphicsCommandList* cl, ID3D12Resource* motion, ID3D12Resource* keep, ID3D12Resource* word,
                  UINT64 offset, D3D12_RESOURCE_STATES wordRests) {
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // (an upload heap's word rests in GENERIC_READ, which holds PREDICATION already: no barrier for it)
    const bool wordTurns = (wordRests & D3D12_RESOURCE_STATE_PREDICATION) == 0;
    turn(cl, motion, rest, D3D12_RESOURCE_STATE_COPY_DEST);
    if (wordTurns) turn(cl, word, wordRests, D3D12_RESOURCE_STATE_PREDICATION);
    cl->SetPredication(word, offset, D3D12_PREDICATION_OP_EQUAL_ZERO);  // (skipped when 0: the frame proven)
    cl->CopyResource(motion, keep);
    cl->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    if (wordTurns) turn(cl, word, D3D12_RESOURCE_STATE_PREDICATION, wordRests);
    turn(cl, motion, D3D12_RESOURCE_STATE_COPY_DEST, rest);
    turn(cl, keep, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
}
void vol_cut(uint32_t stamp) {
    std::lock_guard<std::mutex> lock(vol.lock);
    if (!vol.fence) return;
    const bool fresh = !vol.waitCut;
    vol.meshes.clear(), vol.levels.clear(), vol.lastDraws.clear(), vol.lastMesh.clear(), vol.lastStamp = 0;
    vol.cutAt = stamp, vol.waitCut = true;
    if (fresh)
        logf(
            "d3d12 multiview: object motion: camera cut at frame %u: the meshes' places, the camera and the budget "
            "levels forgotten, no volumes until a frame from after it is read back",
            stamp);
}
bool vol_drawing() {
    return volOn.load(std::memory_order_relaxed) && volMode.load(std::memory_order_relaxed) != 2;
}

void vol_draw(List* l, ListState& s, UINT indices, UINT startIndex, INT baseVertex) {
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (objVolArmed.load(std::memory_order_acquire) != stamp) return;
    VolFrame& f = vol.frames[stamp & 1];
    ID3D12Resource* blocks = f.blocksNow.load(std::memory_order_acquire);
    if (f.stamp.load(std::memory_order_relaxed) != stamp || !blocks) return;
    const D3D12_GPU_VIRTUAL_ADDRESS va = s.gfxCbv[2];
    if (!va || !s.hasIb) return;
    // (no copy of ours inside a render pass or in a bundle: a bundle replayed later would write into our blocks)
    if (s.renderPass) return void(f.inPass.fetch_add(1, std::memory_order_relaxed));
    // (a predicated draw: our copy would be predicated with it and might not run, leaving an older block in the slot)
    if (s.predicated) return void(f.predicated.fetch_add(1, std::memory_order_relaxed));
    // (the eyes' passes only: they bind the eye rooms; shadow and mirror passes draw the cars again from other
    // origins)
    if (!s.targetRoomsN && !volAnyPassForTests) return void(f.otherPass.fetch_add(1, std::memory_order_relaxed));
    const D3D12_COMMAND_LIST_TYPE type = l->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE)
        return void(f.inBundle.fetch_add(1, std::memory_order_relaxed));
    ID3D12Resource* buf = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS lo = 0;
    uint8_t heap = 0;
    AcquireSRWLockShared(&liveBufLock);  // (the heap type as made, under the same lock as the range)
    auto it = liveBufs.upper_bound(va);
    if (it != liveBufs.begin() && (--it)->second.end >= va + kObjBlockBytes) {
        buf = static_cast<ID3D12Resource*>(const_cast<void*>(it->second.buffer)), lo = it->first;
        if (const auto h = liveBufHeaps.find(lo); h != liveBufHeaps.end()) heap = h->second;
    }
    ReleaseSRWLockShared(&liveBufLock);
    // (an upload heap's buffer is always a copy source; the game keeps it alive and unchanged for its own draw)
    if (!buf || heap != D3D12_HEAP_TYPE_UPLOAD) return void(f.unseen.fetch_add(1, std::memory_order_relaxed));
    thread_local const void* cacheList = nullptr;
    thread_local uint64_t cacheGen = 0;
    thread_local uint32_t cacheStamp = 0;
    thread_local int cacheAt = -1;
    if (cacheList != l || cacheGen != s.recordGen || cacheStamp != stamp)
        cacheAt = list_index(f, l, s.recordGen), cacheList = l, cacheGen = s.recordGen, cacheStamp = stamp;
    if (cacheAt < 0) return void(f.listsFull.fetch_add(1, std::memory_order_relaxed));
    const uint32_t slot = f.slots.fetch_add(1, std::memory_order_relaxed);
    if (slot >= kVolSlots) return void(f.overflow.fetch_add(1, std::memory_order_relaxed));
    const std::pair<uint64_t, uint64_t> h = pso_hashes(s.gamePso);
    f.mesh[slot] = obj_mesh_key(s.ib.BufferLocation, startIndex, indices, baseVertex, h.first, h.second);
    f.listOf[slot] = static_cast<uint8_t>(cacheAt);
    Own own;
    l->CopyBufferRegion(blocks, static_cast<UINT64>(slot) * kObjSlotBytes, buf, va - lo, kObjBlockBytes);
}

void vol_game_submitted(const void* q, UINT n, ID3D12CommandList* const* cmds) {
    if (!objVolArmed.load(std::memory_order_relaxed) || !cmds) return;
    for (VolFrame& f : vol.frames) {
        AcquireSRWLockExclusive(&f.listLock);
        for (uint32_t c = 0; c < f.listN; ++c) {
            VolList& e = f.lists[c];
            for (UINT i = 0; i < n; ++i) {
                if (cmds[i] != e.list) continue;
                uint64_t gen = 0;
                AcquireSRWLockShared(&listLock);
                if (const auto it = lists.find(reinterpret_cast<List*>(cmds[i])); it != lists.end() && it->second)
                    gen = it->second->recordGen;
                ReleaseSRWLockShared(&listLock);
                if (gen != e.gen) continue;  // (recorded again since: not the recording that holds the copies)
                if (e.submits++ && e.queue != q) e.otherQueue = true;
                if (!e.queue) e.queue = q;
            }
        }
        ReleaseSRWLockExclusive(&f.listLock);
    }
}

void vol_frame(uint32_t now, bool active) {
    if (!volOn.load(std::memory_order_relaxed) || !active) {
        objVolArmed.store(0);
        if (vol.device || vol.fence) {
            std::lock_guard<std::mutex> lock(vol.lock);
            vol_release(volOn.load() ? "the MSAA route not running" : "the key off");
        }
        return;
    }
    struct Flush {  // (destroyed after the lock below: the dumps written with vol.lock let go)
        ~Flush() { flush_dumps(); }
    } flush;
    std::lock_guard<std::mutex> lock(vol.lock);
    for (size_t w = 0; w < vol.dumps.size();)  // (a dumped frame never read back: let go, so later dumps still fit)
        if (static_cast<int32_t>(now - vol.dumps[w].first) > 16) {
            logf("d3d12 multiview: object motion: dump %llu (multiview frame %u): never read back: no blocks written",
                 static_cast<unsigned long long>(vol.dumps[w].second), vol.dumps[w].first);
            vol.dumps.erase(vol.dumps.begin() + static_cast<std::ptrdiff_t>(w));
        } else {
            ++w;
        }
    {  // (the game's frame time, smoothed: the most a car may move in a frame scales with it)
        LARGE_INTEGER t, hz;
        QueryPerformanceCounter(&t), QueryPerformanceFrequency(&hz);
        if (vol.frameAt) {
            const float s = static_cast<float>(t.QuadPart - vol.frameAt) / static_cast<float>(hz.QuadPart);
            vol.frameS = vol.frameS > 0 ? 0.9f * vol.frameS + 0.1f * std::min(s, kObjFrameSecondsMax) : s;
        }
        vol.frameAt = t.QuadPart;
        const float most = obj_max_move(vol.frameS);
        const ULONGLONG tick = GetTickCount64();
        if (vol.frameS > 0 && std::fabs(most - vol.moveSaid) > 0.25f * std::max(vol.moveSaid, 0.01f) &&
            (!vol.moveSaidAt || tick - vol.moveSaidAt >= 10000)) {
            vol.moveSaid = most, vol.moveSaidAt = tick;
            logf(
                "d3d12 multiview: object motion: a car may move %.2f m a frame (%.0f m/s over %.1f ms frames, 1.5 "
                "times for a late one): a jump further takes no volume",
                most, kObjMaxSpeedMps, 1000.0f * vol.frameS);
        }
    }
    const auto off = [&](const char* why) {
        objVolArmed.store(0);
        say_off(why);
    };
    if (!opts.liveEyes)  // (only a game's mod starts live eyes: the game's buffers are followed only with them)
        return off("nothing copied: live eyes aren't on (the game's mod starts them)");
    if (!volApply) return off("nothing copied: the volumes' entry isn't in this build");
    if (!mvvResolveSeen.load(std::memory_order_relaxed))
        return off("nothing copied: the MSAA route hasn't recorded the game's resolve this session");
    if (!aaStateHooked && !aa_state_hooks(true))
        return off("nothing copied: the list state hooks not on (the draws' root CBVs and index buffers)");
    if (!vol_setup()) return off("nothing copied: our buffers not made");
    const uint64_t done = vol.fence->GetCompletedValue();
    VolBack* order[kVolRing] = {};
    uint32_t n = 0;
    for (VolBack& b : vol.back)
        if (b.pending && b.fenceValue && done != UINT64_MAX && done >= b.fenceValue) order[n++] = &b;
    std::sort(order, order + n, [](const VolBack* a, const VolBack* b) { return a->stamp < b->stamp; });
    for (uint32_t i = 0; i < n; ++i) take_back(*order[i]), order[i]->pending = false;
    // (the next frame's draws copied: every list of it recorded after this frame's end). Its parity's blocks reused
    // only if every list that held copies into them was proven run: else they're retired and new ones made.
    VolFrame& f = vol.frames[(now + 1) & 1];
    f.blocksNow.store(nullptr);
    {  // (the frame two back that used these blocks: every list holding copies into them submitted on our queue by
        // now runs before the next frame's lists; one not submitted, or on another queue, may still write them)
        bool clean = true;
        AcquireSRWLockShared(&f.listLock);
        for (uint32_t i = 0; i < f.listN; ++i)
            clean = clean && f.lists[i].submits >= 1 && !f.lists[i].otherQueue && f.lists[i].queue == queue.Get();
        ReleaseSRWLockShared(&f.listLock);
        f.clean = clean && !f.listsFull.load();
        // (its counts into the second's line)
        vol.sec.copied += std::min(f.slots.load(), kVolSlots), vol.sec.overflow += f.overflow.load();
        vol.sec.listsFull += f.listsFull.load(), vol.sec.unseen += f.unseen.load();
        vol.sec.inPass += f.inPass.load(), vol.sec.inBundle += f.inBundle.load(),
            vol.sec.otherPass += f.otherPass.load(), vol.sec.predicated += f.predicated.load();
    }
    if (f.used && !f.clean) {
        bury(std::move(f.blocks));
        ++vol.counts.retired, ++vol.sec.retired;
        if (!make_buffer(D3D12_HEAP_TYPE_DEFAULT, kVolBlocksBytes, D3D12_RESOURCE_STATE_COMMON, f.blocks))
            return off("nothing copied: our blocks not made again");
    }
    f.used = true;
    f.slots.store(0), f.overflow.store(0), f.unseen.store(0), f.inPass.store(0), f.inBundle.store(0);
    f.listsFull.store(0), f.otherPass.store(0), f.predicated.store(0);
    AcquireSRWLockExclusive(&f.listLock);
    f.listN = 0;
    ReleaseSRWLockExclusive(&f.listLock);
    f.stamp.store(now + 1);
    f.blocksNow.store(f.blocks.Get());
    objVolArmed.store(now + 1);
    ++vol.sec.frames;
    const ULONGLONG ms = GetTickCount64();
    if (!vol.sec.at) vol.sec.at = ms;
    if (ms - vol.sec.at >= 1000) {  // (nothing capped or left out silently)
        const Vol::Second& s = vol.sec;
        // (every second with the log key on, ace_object_motion_log; else at the start and when what's counted changes)
        const uint32_t mask = (s.overflow ? 1 : 0) | (s.listsFull ? 2 : 0) | (s.unseen ? 4 : 0) | (s.inPass ? 8 : 0) |
                              (s.inBundle ? 16 : 0) | (s.otherPass ? 32 : 0) | (s.predicated ? 64 : 0) |
                              (s.calls ? 128 : 0) | (s.unprovenFrames ? 256 : 0) | (s.retired ? 512 : 0);
        const bool say = objLogOn.load(std::memory_order_relaxed) || mask != vol.secMask;
        vol.secMask = mask;
        const uint32_t fr = std::max(s.frames, 1u);
        if (say)
            logf(
                "d3d12 multiview: object motion: last second: %u frames, %u GPU copies a frame (each draw's block), "
                "not "
                "copied: past our %u slots %u, past our %u lists %u, buffer not followed or not an upload heap's %u, "
                "render pass %u, bundle %u, not an eye pass %u, predicated %u; volume calls %u%s, frames with a list "
                "not "
                "proven %u, "
                "blocks retired %u, "
                "read-backs %u learnt in %.0f us each (the most %.0f us)",
                s.frames, s.copied / fr, kVolSlots, s.overflow, kVolLists, s.listsFull, s.unseen, s.inPass, s.inBundle,
                s.otherPass, s.predicated, s.calls, volMode.load() == 2 ? " (held off: ace_object_motion=2)" : "",
                s.unprovenFrames, s.retired, s.readBacks, s.readBacks ? s.learnUs / s.readBacks : 0.0,
                vol.counts.learnUsMost);
        vol.sec = Vol::Second{};
        vol.sec.at = ms;
        vol.counts.learnUsMost = 0;
    }
}

bool vol_apply(const VolCall& c) {
    if (!volOn.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(vol.lock);
    if (!vol.fence) return false;
    VolFrame& f = vol.frames[c.now & 1];
    if (f.stamp.load() != c.now) return false;
    const uint32_t slots = std::min(f.slots.load(), kVolSlots);
    // (this frame's lists: each holding copies submitted once, on our queue, by now: their blocks are this frame's)
    bool listOk[kVolLists] = {};
    uint32_t unproven = 0;
    AcquireSRWLockShared(&f.listLock);
    for (uint32_t i = 0; i < f.listN; ++i) listOk[i] = list_proven(f.lists[i]), unproven += listOk[i] ? 0 : 1;
    ReleaseSRWLockShared(&f.listLock);
    if (c.eye == 0) {
        vol.counts.unprovenLists += unproven, vol.sec.unprovenFrames += unproven ? 1 : 0;
        if (unproven && !vol.counts.saidUnproven++)
            logf(
                "d3d12 multiview: object motion: frame %u: %u of the game's lists holding copies not submitted once "
                "on our queue by the frame's end: their draws left out this frame, the blocks retired before reuse",
                c.now, unproven);
    }
    if (!vol.proven) return say_off(vol.offWhy), false;
    if (!vol.currentOk) return say_off("the resolve's current block not proven the inverse's inverse"), false;
    if (!vol.eyeKnown[c.eye & 1] || vol.eyeGen != c.roomGen)
        return say_off("the eye's place in the depth copy not read back for this depth room yet"), false;
    if (!c.mayDraw)
        return say_off(
                   "held off (ace_object_motion=2 at the frame's start, or no copy of the camera's vectors to put "
                   "back after a cut): the copies, read-backs and proofs run, no volume handed"),
               false;
    if (vol.waitCut) return say_off("a camera cut: no volumes until a frame from after it is read back"), false;
    std::vector<uint64_t> meshes(f.mesh, f.mesh + slots);
    for (uint32_t s = 0; s < slots; ++s)
        if (!listOk[f.listOf[s]]) meshes[s] = 0;  // (no mesh: never picked)
    // (our own car's parts: volumes like any, or the route's cockpit rule keeps what is nearer than it)
    const float cockpit = volOwn.load(std::memory_order_relaxed) ? 0.0f : c.cockpitM;
    if (vol.levels.size() > 4096) vol.levels.clear();
    const float origin[3] = {0, 0, 0};  // (worlds about the camera now: the camera at their origin)
    const ObjPlan plan = obj_plan(meshes, vol.meshes, c.now, kVolRecent, vol.relative ? origin : vol.camera,
                                  vol.forward, kVolMost, kVolPerPart, cockpit, c.eye == 0 ? &vol.levels : nullptr, 15,
                                  vol.relative ? kObjRelativeMargin : 0.0f);  // (the floor above the wider margin)
    vol.volumes.clear();
    for (const ObjPlanVolume& pv : plan.v) {
        const ObjVolumeShape shape = obj_volume_shape(pv.lo, pv.hi, pv.spins);
        SqvfrVectorsVolume v{};
        v.size = sizeof(SqvfrVectorsVolume);
        v.shape = shape.shape;
        v.group = static_cast<uint32_t>(meshes[pv.slot]);
        std::memcpy(v.centre, shape.centre, sizeof(v.centre));
        std::memcpy(v.extents, shape.extents, sizeof(v.extents));
        if (vol.relative)  // (each eye's own camera as the worlds' origin: up to half the eyes' distance off)
            for (int k = 0; k < (shape.shape == 0 ? 3 : 2); ++k) v.extents[k] += kObjRelativeMargin;
        std::memcpy(v.axis, shape.axis, sizeof(v.axis));
        v.matrix = pv.slot + 1;
        vol.volumes.push_back(v);
    }
    vol.counts.plan = plan;
    if (c.eye == 0 && plan.objects && (!vol.planSaidAt || c.now - vol.planSaidAt >= 300)) {
        vol.planSaidAt = c.now;
        logf(
            "d3d12 multiview: object motion: volumes %zu of %u: moving objects %u (in view %u, by size on screen): a "
            "volume per part for %u (%u draws), per matrix group for %u (%u groups), one box for %u, left out %u "
            "(%u draws)",
            plan.v.size(), kVolMost, plan.objects, plan.inView, plan.perPart, plan.perPartDraws, plan.perGroup,
            plan.groups, plan.perObject, plan.leftOut, plan.leftOutDraws);
    }
    vol.counts.picked = static_cast<uint32_t>(vol.volumes.size());
    vol.counts.slots = slots;
    if (vol.volumes.empty()) return false;
    {  // (our rows buffer's identity, each call: 64 bytes, right whatever made the rows buffer; back in COMMON)
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {c.rows, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        Own own;
        c.list->ResourceBarrier(1, &x);
        c.list->CopyBufferRegion(c.rows, c.identityOffset, vol.identityUp.Get(), 0, 64);
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        c.list->ResourceBarrier(1, &x);
    }
    SqvfrVectorsView in{};
    in.size = sizeof(in);
    in.api = 1;
    in.view = c.eye;
    in.purpose = 0;
    in.depth = c.depth;
    std::memcpy(in.rect, c.rect, sizeof(in.rect));
    in.rect[0] = static_cast<int32_t>(vol.eyeAt[c.eye & 1][0] + 0.5f),
    in.rect[1] = static_cast<int32_t>(vol.eyeAt[c.eye & 1][1] + 0.5f);
    in.depthTerms[0] = c.terms[0], in.depthTerms[1] = c.terms[1];
    in.jitter[0] = c.jitter[0], in.jitter[1] = c.jitter[1];
    in.headBoxOn = 0;  // (our own car's parts are volumes like any: world and prevWorld give their motion)
    in.projectionForward = 1;
    in.cameraBuffer = c.rows;
    in.viewOffset = vol.relative ? c.cameraOffset : c.identityOffset;
    in.projectionOffset = c.nowOffset;
    in.cameraLayout = 0;  // (our rows: row-vector matrices, row-major)
    in.volumes = vol.volumes.data();
    in.volumeCount = static_cast<uint32_t>(vol.volumes.size());
    in.volumeLayout = vol.columns ? 1u : 0u;
    // (what a car can do in this frame: a jump beyond it is no motion)
    in.volumeMaxMove = obj_max_move(vol.frameForTests > 0 ? vol.frameForTests : vol.frameS);
    in.volumeBuffer = f.blocks.Get();
    in.volumeBufferBefore = f.blocks.Get();
    in.volumeOffset = 0;
    in.volumeStride = kObjSlotBytes;
    in.volumeMatrixCount = slots;
    in.depthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // (the blocks decayed to COMMON when the game's lists that copied into them completed, before ours)
    in.volumeBufferState = D3D12_RESOURCE_STATE_COMMON;
    in.volumeBufferBeforeState = D3D12_RESOURCE_STATE_COMMON;
    d3d12_volumes::Target t;
    t.list = c.list;
    t.motion = c.motion;
    t.motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    t.frame = c.now, t.serial = c.now;
    t.cameraState = D3D12_RESOURCE_STATE_COMMON;
    // (prevWorld about the camera now too: the same T; the camera's step comes in once, by the absolute previous VP)
    t.viewOffsetBefore = !vol.relative          ? c.identityOffset
                         : c.cameraBeforeOffset ? c.cameraBeforeOffset
                                                : c.cameraOffset;
    t.projectionOffsetBefore = c.beforeOffset;
    t.volumeOffsetBefore = 64;  // (prevWorld beside world in each copied block)
    t.fence = c.fence, t.fenceValue = c.fenceValue;
    d3d12_volumes::Result r;
    const bool ok = volApply("ace object motion", in, t, &r);
    ++vol.sec.calls;
    vol.counts.taken += static_cast<uint32_t>(std::max(r.taken, 0));
    vol.counts.drawn += r.drawn ? 1 : 0;
    return ok && r.drawn;
}

void vol_after(ID3D12GraphicsCommandList* cl, uint32_t now, ID3D12Resource* rows, uint32_t rowsBytes,
               uint32_t inverseRow, int offsetRow, int offsetComp, uint64_t roomGen) {
    if (!volOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(vol.lock);
    VolFrame& f = vol.frames[now & 1];
    VolBack& b = vol.back[vol.nextBack];
    if (!vol.fence || f.stamp.load() != now || b.pending || !b.rb || !f.blocks) return;
    const uint32_t slots = std::min(f.slots.load(), kVolSlots);
    D3D12_RESOURCE_BARRIER x[2] = {};
    x[0].Transition = {f.blocks.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    x[1].Transition = {rows, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    const UINT n = rows ? 2 : 1;
    Own own;
    cl->ResourceBarrier(n, x);
    if (slots) cl->CopyBufferRegion(b.rb.Get(), 0, f.blocks.Get(), 0, static_cast<UINT64>(slots) * kObjSlotBytes);
    if (rows) cl->CopyBufferRegion(b.rb.Get(), kVolBlocksBytes, rows, 0, std::min<UINT64>(rowsBytes, kVolRowsMost));
    for (D3D12_RESOURCE_BARRIER& y : x) std::swap(y.Transition.StateBefore, y.Transition.StateAfter);
    cl->ResourceBarrier(n, x);
    bool listOk[kVolLists] = {};
    AcquireSRWLockShared(&f.listLock);
    for (uint32_t i = 0; i < f.listN; ++i) listOk[i] = list_proven(f.lists[i]);
    ReleaseSRWLockShared(&f.listLock);
    b.stamp = now, b.slots = slots, b.mesh.assign(f.mesh, f.mesh + slots), b.inverseRow = inverseRow;
    b.offsetRow = offsetRow, b.offsetComp = offsetComp, b.roomGen = roomGen;
    b.ok.resize(slots);
    for (uint32_t s = 0; s < slots; ++s) b.ok[s] = listOk[f.listOf[s]] ? 1 : 0;
    b.pending = true, b.fenceValue = 0;  // (its value at the submission)
}

void vol_submitted(ID3D12CommandQueue* q, uint32_t now) {
    if (!volOn.load(std::memory_order_relaxed) || !q) return;
    std::lock_guard<std::mutex> lock(vol.lock);
    VolBack& b = vol.back[vol.nextBack];
    if (!vol.fence || !b.pending || b.stamp != now || b.fenceValue) return;
    b.fenceValue = ++vol.fenceValue;
    Own own;
    q->Signal(vol.fence.Get(), b.fenceValue);
    vol.nextBack = (vol.nextBack + 1) % kVolRing;
}

}  // namespace impl

void set_object_motion_mode(int mode, bool ownParts) {
    if (impl::volOwn.exchange(ownParts) != ownParts && mode)
        logf("d3d12 multiview: object motion: our own car's parts %s (ace_object_motion_own=%d)",
             ownParts ? "as volumes like any" : "kept to the route's cockpit rule (nearer than its cockpit distance)",
             ownParts ? 1 : 0);
    const int was = impl::volMode.exchange(mode);
    if (was != mode && mode == 2)
        log_line(
            "d3d12 multiview: object motion: held off (ace_object_motion=2): every draw's block copied and read back, "
            "the proofs logged, no volume handed (the copies' cost alone)");
    set_object_motion(mode != 0);
}
void set_object_motion(bool on) {
    if (impl::volOn.exchange(on) == on) return;
    if (!on) {
        impl::objVolArmed.store(0);  // (our buffers let go at the next frame's end)
        return log_line("d3d12 multiview: object motion off (ace_object_motion=0)");
    }
    {
        std::lock_guard<std::mutex> lock(impl::vol.lock);
        impl::vol.proven = false, impl::vol.provenPairs = 0, impl::vol.saidWhy = nullptr;
    }
    log_line(
        "d3d12 multiview: object motion ON (ace_object_motion=1, with framegen_msaa_vectors=1): the game's moving "
        "draws as volumes on the eyes' vectors once the session proves the block's layout, prevWorld and the space");
}

uint32_t object_motion_dump(uint64_t dump, uint64_t pictureFrame, uint32_t* counter) {
    // (the picture's own frame, from its ring entries; without one the frame already ended by the counter, right only
    // while the presenter takes a frame before the game ends the next. Start 18's dumps took the counter + 1: late.)
    const uint32_t now = static_cast<uint32_t>(impl::frames.load(std::memory_order_relaxed));
    if (counter) *counter = now;
    const uint32_t stamp = pictureFrame ? static_cast<uint32_t>(pictureFrame) : now;
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    if (!impl::vol.fence) {
        logf(
            "d3d12 multiview: object motion: dump %llu (multiview frame %u): no blocks (ace_object_motion off: 1 or 2 "
            "copies them)",
            static_cast<unsigned long long>(dump), stamp);
        return stamp;
    }
    if (impl::vol.dumps.size() < 8) impl::vol.dumps.push_back({stamp, dump});
    return stamp;
}
void object_volumes_any_pass_for_tests(bool on) {
    impl::volAnyPassForTests = on;
}
VolumesTestCounts object_volumes_counts_for_tests() {
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    VolumesTestCounts c = impl::vol.counts;
    c.proven = impl::vol.proven;
    c.meshes = static_cast<uint32_t>(impl::vol.meshes.size());
    c.offWhy = impl::vol.offWhy;
    c.held = impl::vol.fence != nullptr;
    c.relative = impl::vol.relative;
    c.moveLimit = obj_max_move(impl::vol.frameForTests > 0 ? impl::vol.frameForTests : impl::vol.frameS);
    return c;
}
void object_volumes_frame_seconds_for_tests(float seconds) {
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    impl::vol.frameForTests = seconds;
}
bool object_volumes_check_rows_for_tests(const float* slot, uint32_t inverseRow) {
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    impl::check_rows(slot, inverseRow);
    return impl::vol.currentOk;
}
void object_volumes_apply_for_tests(bool (*fn)(const char*, const SqvfrVectorsView&, const d3d12_volumes::Target&,
                                               d3d12_volumes::Result*)) {
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    impl::volApply = fn;
}
std::vector<SqvfrVectorsVolume> object_volumes_last_for_tests() {
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    return impl::vol.volumes;
}

}  // namespace simqvfr::mv12
