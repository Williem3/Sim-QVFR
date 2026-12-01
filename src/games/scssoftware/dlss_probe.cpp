// The SCS games' DLSS probe (dlss_probe.h): log only. The render thread's part runs inside the corner's (or the pass
// probe's) D3D11 observers, so its own calls on the context go straight through; the OpenXR part runs on the threads
// that locate views and end frames; the shaders' reflection on the threads that make them.
#include "dlss_probe.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../log.h"
#include "dlss_probe_math.h"
#include "pass_probe.h"

namespace scs {

namespace {

using Microsoft::WRL::ComPtr;
namespace ch = simqvfr::context_hooks;
namespace pm = probe_math;

// The probe's id on a game shader (a uint64: its DXBC checksum's first two words, as the shader dump names it).
constexpr GUID kProbeIdGuid = {0x4e1d7a93, 0x2c58, 0x4b06, {0x9f, 0x31, 0x6a, 0xd2, 0x08, 0xe7, 0x5b, 0x14}};

constexpr int kEarlyFrames = 5;          // detailed frames, back to back, from the first frame with two eye passes
constexpr double kDetailEveryS = 10;     // then one every 10 s
constexpr uint64_t kSummaryFrames = 900;
constexpr uint64_t kTrackDraw = 96;      // the eye pass's indexed scene draw whose constants are copied every frame
constexpr UINT kTrackBytes = 512;        // 32 rows
constexpr UINT kCopyBytes = 4096;        // a census copy's most (256 rows)
constexpr size_t kPoolMax = 768;
constexpr int kNudgeFrames = 120;
constexpr double kNudgeAfterS = 60;
constexpr int kSampledVs = 20, kSampledEvery = 150, kSampledEveryMax = 10;
constexpr int kListLines = 64;           // full-screen draws listed per detailed frame
constexpr int kHitLines = 160;           // matrix lines per detailed frame

std::atomic<bool> wantedOn{false};
bool nudgeWanted = false;

uint64_t now_ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<uint64_t>(t.QuadPart);
}
double tick_freq() {
    static const double f = [] {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        return static_cast<double>(q.QuadPart);
    }();
    return f;
}
double now_s() { return static_cast<double>(now_ticks()) / tick_freq(); }

uint64_t shader_id(ID3D11DeviceChild* s) {
    if (!s)
        return 0;
    uint64_t id = 0;
    UINT size = sizeof(id);
    if (SUCCEEDED(s->GetPrivateData(kProbeIdGuid, &size, &id)) && size == sizeof(id))
        return id;
    return reinterpret_cast<uintptr_t>(s);  // made before the probe saw it: its address
}

uint64_t fnv(const void* data, size_t size, uint64_t h = 1469598103934665603ull) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

const char* map_name(int type) {
    switch (type) {
        case D3D11_MAP_READ: return "READ";
        case D3D11_MAP_WRITE: return "WRITE";
        case D3D11_MAP_READ_WRITE: return "READ_WRITE";
        case D3D11_MAP_WRITE_DISCARD: return "WRITE_DISCARD";
        case D3D11_MAP_WRITE_NO_OVERWRITE: return "WRITE_NO_OVERWRITE";
        default: return "?";
    }
}

const char* usage_name(int u) {
    switch (u) {
        case D3D11_USAGE_DEFAULT: return "DEFAULT";
        case D3D11_USAGE_IMMUTABLE: return "IMMUTABLE";
        case D3D11_USAGE_DYNAMIC: return "DYNAMIC";
        case D3D11_USAGE_STAGING: return "STAGING";
        default: return "?";
    }
}

int space_index(int type) {
    switch (type) {
        case XR_REFERENCE_SPACE_TYPE_VIEW: return 1;
        case XR_REFERENCE_SPACE_TYPE_LOCAL: return 2;
        case XR_REFERENCE_SPACE_TYPE_STAGE: return 3;
        default: return type ? 4 : 0;
    }
}
const char* space_name(int index) {
    static const char* const kNames[] = {"unknown", "VIEW", "LOCAL", "STAGE", "other"};
    return kNames[std::clamp(index, 0, 4)];
}

const char* pass_name(int segment) {
    switch (segment) {
        case 0: return "eye A";
        case 1: return "eye B";
        case PassTracker::kMaxPasses: return "post";
        case -1: return "shared";
        default: return "eye pass 3+";
    }
}

// ---- Reflection (the threads that make shaders) ----

struct Reflection {
    std::mutex mutex;
    std::unordered_map<uint64_t, std::string> textures;  // a pixel shader's bound textures by name
    std::unordered_set<uint64_t> layouts;                // constant buffer layouts seen (a hash)
    std::unordered_set<std::string> keywordVars;         // keyword variables logged
    uint64_t shaders = 0, reflected = 0, named = 0, failed = 0, withCbs = 0;
    int layoutLines = 0, keywordLines = 0;
} refl;

bool camera_word(const std::string& name) {
    std::string n = name;
    for (char& c : n)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const char* const kWords[] = {"view", "proj", "jitter", "prev", "motion", "veloc", "taa",  "history",
                                         "clip", "camera", "eye",  "reproj", "inv",   "frustum", "fov", "temporal"};
    for (const char* w : kWords)
        if (n.find(w) != std::string::npos)
            return true;
    return false;
}

// ---- OpenXR (the threads that locate views and end frames) ----

struct Locate {
    uint64_t seq = 0;
    XrTime time = 0;
    float tan[2][4] = {};     // as located (left, right, down, up)
    float nudged[2][4] = {};  // as the game got them
    int sign = 0;             // the nudge: +1 / -1 a half pixel right (up) / left (down), 0 none
    int axis = 0;             // the axis it moved: 0 x (the test's first half), 1 y (its second)
};

struct Xr {
    std::mutex mutex;
    static constexpr int kRing = 256;
    Locate ring[kRing];
    uint64_t seq = 0;
    XrTime lastTime = 0;
    std::unordered_map<XrSpace, int> spaces;
    uint64_t locates = 0, bySpace[5] = {};
    bool spaceSeen[5] = {};
    float loggedFov[2][4] = {};
    int fovLines = 0;
    // The nudge: 0 waiting, 1 asked by the render thread, 2 running, 3 done.
    int nudgeLeft = 0;
    uint32_t nudgeLfsr = 0;  // the signs' sequence (probe_math::nudge_sign)
    // Submissions.
    uint64_t submits = 0, subBySpace[5] = {}, fovReal = 0, fovNudged = 0, fovOther = 0, fovNudgedDuring = 0;
    uint64_t subSig = 0;
    int subLines = 0;
} xr;
std::atomic<int> nudgeState{0};
std::atomic<uint64_t> latestSeq{0};
std::atomic<uint32_t> eyeSize{0};  // the eye targets' width << 16 | height (the render thread's)

bool locate_of(uint64_t seq, Locate& out) {  // under xr.mutex
    if (!seq)
        return false;
    const Locate& l = xr.ring[seq % Xr::kRing];
    if (l.seq != seq)
        return false;
    out = l;
    return true;
}

// ---- The render thread ----

struct Copy {
    ComPtr<ID3D11Buffer> staging;
    bool busy = false;
    enum Kind { track, census, taa } kind = census;
    uint64_t frame = 0, seq = 0, shader = 0, draw = 0;
    int segment = 0, stage = 0, occurrence = 0;  // stage 0 vertex, 1 pixel; occurrence: the shader's nth draw this frame
    UINT slot = 0, first = 0, num = 0, bytes = 0;
    bool truncated = false, fullScreen = false, indexed = false;
    UINT vertices = 0;
};

struct SlotStat {
    uint64_t draws = 0, unranged = 0;
    std::vector<ComPtr<ID3D11Buffer>> buffers;  // distinct (held until the frame's report)
    UINT minWidth = ~0u, maxWidth = 0, minNum = ~0u, maxNum = 0, minFirst = ~0u, maxFirst = 0;
    int usage = -1;
    UINT cpu = 0;
    bool mixed = false;
};

struct MapNote {
    ID3D11Resource* resource;  // compared only, never used (may be gone by the report)
    int type;
    DWORD thread;
    bool cb;
    UINT width;
};

struct Group {  // one matrix place in one segment of a detailed frame
    uint64_t draws = 0;
    std::vector<uint64_t> values;
    std::string first;
    int view = -1;  // the located view whose FOV it has (-1 none or not a camera)
};

struct Report {
    uint64_t frame = 0;
    int outstanding = 0;
    int hitLines = 0;
    std::map<std::string, Group> groups;  // "segment stage slot row kind"
};

struct Render {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext1> context;
    bool on = false;
    DWORD thread = 0;
    uint64_t otherThreadBinds = 0;
    PassTracker tracker;
    std::atomic<uint64_t> ends{0};
    uint64_t seenEnds = 0, frame = 0, stereoFrames = 0;
    double firstStereo = -1;
    int lastPasses = 0;
    // This frame.
    bool detailed = false, census = false, depthTime = false, detailedNext = false;
    int earlyLeft = kEarlyFrames, detailedCount = 0;
    double nextDetail = 0;
    uint64_t frameSeq = 0;
    Locate frameLocate;
    bool haveLocate = false;
    uint64_t drawInFrame = 0, drawInPass = 0, fullScreenInFrame = 0, listed = 0;
    bool trackedThisPass = false;
    int sampledVs = 0, sampledEvery = 0;
    std::vector<uint64_t> vsSeen;
    std::unordered_map<uint64_t, int> occurrences;  // full-screen shaders' draws this frame
    // The bind.
    UINT rtvCount = 0;
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11Resource* rt0 = nullptr;
    D3D11_TEXTURE2D_DESC rt0Desc{};
    bool depthBound = false;
    ID3D11DepthStencilView* dsv = nullptr;
    // Each eye pass: its depth, the target its last draw wrote (its scene before post), its CB stats.
    ComPtr<ID3D11Texture2D> passDepth[2];
    ID3D11Resource* lastRt[2] = {};
    D3D11_TEXTURE2D_DESC lastRtDesc[2] = {};
    const void* scene[2] = {};
    D3D11_TEXTURE2D_DESC sceneDesc[2] = {};
    bool sceneRead[2] = {};
    bool eyeAReadInB = false;
    SlotStat slots[2][2][4];  // pass, stage, slot 0-3
    uint64_t gbufferSig = 0;
    // The post chain.
    pm::WriteLog writes;
    uint64_t postSig = 0, lastPostSig = 0;
    uint64_t postFullScreen = 0, lastPostFullScreen = 0, postChanges = 0;
    uint64_t taaPs = 0;
    bool taaDrawn = false;  // this frame
    int taaLines = 0;
    std::unordered_map<const void*, int> texIds;
    // Readbacks.
    std::vector<Copy> pool;
    uint64_t poolMisses = 0, copiesDone = 0, copiesLost = 0;
    std::deque<Report> reports;
    // The full-screen draws' ranges by draw, with their frame: the rows that change from one detailed frame to the next.
    std::map<std::string, std::pair<uint64_t, std::vector<float>>> lastRanges;
    // The jitter.
    pm::Series jitter[2][2], widthRatio[2];
    uint64_t eyeMatch[2][3] = {};  // pass A/B matched view 0, view 1, neither
    std::deque<double> recent[2];
    pm::NudgeStats nudge, nudgeAxis[2];  // all of it; the half that moved x alone, y alone
    uint64_t nudgeSamples = 0;
    bool nudgeReported = false;
    uint64_t nudgeDoneFrame = 0;
    // TAA's constants frame to frame (its pixel range per occurrence).
    std::vector<float> taaPrev[2];
    std::vector<uint64_t> taaChanges[2];
    uint64_t taaFrames[2] = {};
    // The depth copy, timed.
    ComPtr<ID3D11Texture2D> depthCopy;
    D3D11_TEXTURE2D_DESC depthCopyDesc{};
    ComPtr<ID3D11Query> disjoint, stamps[2][2];
    bool disjointOpen = false, queryPending = false, stamped[2] = {};
    pm::Series depthMs[2];
    bool depthFailedSaid = false;
    // CPU writes.
    std::atomic<bool> mapCensus{false};
    std::mutex mapMutex;
    std::vector<MapNote> maps;
    std::atomic<uint64_t> mapCount[5] = {}, mapOther{0}, updates{0}, updatesOther{0}, lists{0};
    int updateLines = 0;
} r;

// The texture behind a view, raw (the game holds it while bound).
ID3D11Resource* resource_of(ID3D11View* v) {
    if (!v)
        return nullptr;
    ID3D11Resource* res = nullptr;
    v->GetResource(&res);
    if (res)
        res->Release();  // the view holds it
    return res;
}

bool tex_desc(ID3D11Resource* res, D3D11_TEXTURE2D_DESC& d) {
    if (!res)
        return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return false;
    static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
    return true;
}

int tex_id(const void* t) {
    if (!t)
        return 0;
    const auto it = r.texIds.find(t);
    if (it != r.texIds.end())
        return it->second;
    const int id = static_cast<int>(r.texIds.size()) + 1;
    if (r.texIds.size() < 100000)
        r.texIds[t] = id;
    return id;
}

std::string tex_line(const void* t, const D3D11_TEXTURE2D_DESC& d) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "#%d %s %ux%u%s%s%s", tex_id(t), pm::format_name(d.Format), d.Width, d.Height,
                  d.SampleDesc.Count > 1 ? " MSAA x" : "", d.SampleDesc.Count > 1 ? std::to_string(d.SampleDesc.Count).c_str() : "",
                  d.ArraySize > 1 ? " array" : "");
    return buf;
}

bool full_size(const D3D11_TEXTURE2D_DESC& d) {
    return r.tracker.eye_width() && d.Width == r.tracker.eye_width() && d.Height == r.tracker.eye_height();
}

// ---- The readback pool ----

Copy* take_slot() {
    for (Copy& c : r.pool)
        if (!c.busy)
            return &c;
    if (r.pool.size() >= kPoolMax) {
        ++r.poolMisses;
        return nullptr;
    }
    const D3D11_BUFFER_DESC d = {kCopyBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    Copy c;
    if (FAILED(r.device->CreateBuffer(&d, nullptr, &c.staging))) {
        ++r.poolMisses;
        return nullptr;
    }
    r.pool.push_back(std::move(c));
    return &r.pool.back();
}

Report* report_of(uint64_t frame) {
    for (Report& rep : r.reports)
        if (rep.frame == frame)
            return &rep;
    return nullptr;
}

// Copies `limit` bytes at most of the range bound in `slot` of `stage` (0 vertex, 1 pixel) into a staging buffer.
Copy* copy_bound(int stage, UINT slot, Copy::Kind kind, UINT limit) {
    ID3D11Buffer* buf = nullptr;
    UINT first = 0, num = 0;
    if (stage == 0)
        r.context->VSGetConstantBuffers1(slot, 1, &buf, &first, &num);
    else
        r.context->PSGetConstantBuffers1(slot, 1, &buf, &first, &num);
    if (!buf)
        return nullptr;
    D3D11_BUFFER_DESC bd;
    buf->GetDesc(&bd);
    const UINT total = bd.ByteWidth / 16;
    const bool unranged = num == 0;
    if (unranged) {
        first = 0;
        num = total;
    }
    Copy* c = nullptr;
    if (first < total && (c = take_slot()) != nullptr) {
        const UINT rows = std::min(num, total - first);
        const UINT bytes = std::min(rows * 16, std::min(limit, kCopyBytes));
        const D3D11_BOX box{first * 16, 0, 0, first * 16 + bytes, 1, 1};
        r.context->CopySubresourceRegion(c->staging.Get(), 0, 0, 0, 0, buf, 0, &box);
        c->busy = true;
        c->kind = kind;
        c->frame = r.frame;
        c->seq = r.frameSeq;
        c->stage = stage;
        c->slot = slot;
        c->first = first;
        c->num = unranged ? 0 : num;
        c->bytes = bytes;
        c->truncated = bytes < rows * 16;
        if (kind == Copy::census)
            if (Report* rep = report_of(r.frame))
                ++rep->outstanding;
    }
    buf->Release();
    return c;
}

// ---- Logging helpers ----

std::string fov_line(const float (&f)[4]) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%.4f/%.4f/%.4f/%.4f", f[0], f[1], f[2], f[3]);
    return buf;
}

// Which located view a camera's tangents are (as they are, no mirroring; the nudge moves them a hair): 0, 1, or -1.
int view_of(const double (&tan)[4], const Locate& loc, double tol = 0.01) {
    if (!loc.seq)
        return -1;
    int best = -1;
    double worst = 1e30;
    for (int e = 0; e < 2; ++e) {
        double w = 0;
        for (int i = 0; i < 4; ++i)
            w = std::max(w, std::fabs(tan[i] - loc.tan[e][i]));
        if (w < worst) {
            worst = w;
            best = e;
        }
    }
    return worst < tol ? best : -1;
}

Locate locate_at(uint64_t seq) {
    Locate loc;
    std::lock_guard lock(xr.mutex);
    if (!locate_of(seq, loc))
        loc = Locate{};
    return loc;
}

// ---- Processing what came back ----

int trackLines = 0;

void process_track(const Copy& c, const float* data) {
    const int pass = c.segment;
    if (pass < 0 || pass > 1)
        return;
    const std::vector<pm::Hit> hits = pm::scan_rows(data, c.bytes / 16);
    Locate loc;
    bool have = false;
    int signs[pm::NudgeStats::kLags] = {};
    int axisSigns[2][pm::NudgeStats::kLags] = {};  // the same, by the axis each locate moved
    {
        std::lock_guard lock(xr.mutex);
        have = locate_of(c.seq, loc);
        for (int l = 0; l < pm::NudgeStats::kLags; ++l) {
            Locate old;
            if (c.seq > static_cast<uint64_t>(l) && locate_of(c.seq - l, old)) {
                signs[l] = old.sign;
                axisSigns[old.axis & 1][l] = old.sign;
            }
        }
    }
    if (!have)
        return;
    // Which eye this pass is: the located view whose FOV the camera has.
    const pm::Hit* camera = nullptr;
    for (const pm::Hit& hit : hits)
        if (hit.shape.kind == pm::Kind::clip || hit.shape.kind == pm::Kind::projection) {
            camera = &hit;
            break;
        }
    const int view = camera ? view_of(camera->shape.tan, loc, 0.02) : -1;
    ++r.eyeMatch[pass][view < 0 ? 2 : view];
    const int e = view < 0 ? pass : view;
    const pm::Shape* used = nullptr;
    double px[2];
    const unsigned w = r.tracker.eye_width(), h = r.tracker.eye_height();
    if (!pm::centre_offset_px(hits, loc.tan[e], w, h, px, &used) || !used)
        return;
    r.jitter[pass][0].add(px[0]);
    r.jitter[pass][1].add(px[1]);
    const double locatedWidth = static_cast<double>(loc.tan[e][1]) - loc.tan[e][0];
    if (locatedWidth > 0)
        r.widthRatio[pass].add((used->tan[1] - used->tan[0]) / locatedWidth);
    r.recent[pass].push_back(px[0]);
    if (r.recent[pass].size() > 16)
        r.recent[pass].pop_front();
    bool any = false;
    for (int s : signs)
        any = any || s != 0;
    if (any) {
        r.nudge.add(signs, px);
        r.nudgeAxis[0].add(axisSigns[0], px);
        r.nudgeAxis[1].add(axisSigns[1], px);
        ++r.nudgeSamples;
    }
    // The first frames' terms one by one (the game's own jitter sequence, if any), and every sample of the nudge test.
    if (trackLines < 24 || any) {
        ++trackLines;
        simqvfr::logf("scs dlss probe: jitter: frame %llu %s (view %d by its FOV, locate seq %llu, nudge signs by lag "
                      "%+d %+d %+d %+d): the scene camera's centre %.6f,%.6f, against the located FOV's %+.4f,%+.4f px (draw "
                      "#%llu, row %d of its vertex range: %s)",
                      static_cast<unsigned long long>(c.frame), pass_name(pass), view, static_cast<unsigned long long>(c.seq),
                      signs[0], signs[1], signs[2], signs[3], used->centre[0], used->centre[1], px[0], px[1],
                      static_cast<unsigned long long>(c.draw), camera ? camera->row : -1, pm::describe(*used).c_str());
    }
}

void process_taa(const Copy& c, const float* data) {
    const int k = std::min(c.occurrence, 1);
    const size_t n = c.bytes / 4;
    std::vector<float> now(data, data + n);
    std::vector<float>& prev = r.taaPrev[k];
    if (prev.size() == n) {
        if (r.taaChanges[k].size() != n / 4)
            r.taaChanges[k].assign(n / 4, 0);
        for (size_t row = 0; row < n / 4; ++row)
            if (std::memcmp(&now[row * 4], &prev[row * 4], 16) != 0)
                ++r.taaChanges[k][row];
        ++r.taaFrames[k];
    }
    prev = std::move(now);
}

void process_census(const Copy& c, const float* data) {
    Report* rep = report_of(c.frame);
    const size_t rows = c.bytes / 16;
    const std::vector<pm::Hit> hits = pm::scan_rows(data, rows);
    // The full-screen draws' ranges on the early frames: which rows change frame to frame (jitter terms, history).
    if (c.fullScreen) {
        char key[96];
        std::snprintf(key, sizeof(key), "%s %s %016llx #%d", pass_name(c.segment), c.stage ? "PS" : "VS",
                      static_cast<unsigned long long>(c.shader), c.occurrence);
        auto& last = r.lastRanges[key];
        const bool before = last.first + 1 == c.frame && last.second.size() == rows * 4;
        const std::vector<float> prev = before ? last.second : std::vector<float>{};
        last.first = c.frame;
        last.second.assign(data, data + rows * 4);
        if (before && rep && rep->hitLines < kHitLines) {
            std::string changed;
            int n = 0;
            for (size_t row = 0; row < rows; ++row)
                if (std::memcmp(&prev[row * 4], data + row * 4, 16) != 0) {
                    if (n++ < 8) {
                        char b[160];
                        std::snprintf(b, sizeof(b), " r%zu %.6g,%.6g,%.6g,%.6g->%.6g,%.6g,%.6g,%.6g", row, prev[row * 4],
                                      prev[row * 4 + 1], prev[row * 4 + 2], prev[row * 4 + 3], data[row * 4],
                                      data[row * 4 + 1], data[row * 4 + 2], data[row * 4 + 3]);
                        changed += b;
                    }
                }
            if (n) {
                ++rep->hitLines;
                simqvfr::logf("scs dlss probe: frame %llu %s draw #%llu %s %016llx: %d of %zu rows changed since the frame "
                              "before:%s%s",
                              static_cast<unsigned long long>(c.frame), pass_name(c.segment),
                              static_cast<unsigned long long>(c.draw), c.stage ? "PS" : "VS",
                              static_cast<unsigned long long>(c.shader), n, rows, changed.c_str(), n > 8 ? " ..." : "");
            }
        }
    }
    if (!rep)
        return;
    const Locate loc = locate_at(c.seq);
    std::string line;
    for (const pm::Hit& h : hits) {
        char key[96];
        std::snprintf(key, sizeof(key), "%s %s b%u row %d %s", pass_name(c.segment), c.stage ? "PS" : "VS", c.slot, h.row,
                      pm::kind_name(h.shape.kind));
        Group& g = rep->groups[key];
        ++g.draws;
        const uint64_t v = fnv(data + h.row * 4, static_cast<size_t>(h.shape.rowCount) * 16);
        if (g.values.size() < 64 && std::find(g.values.begin(), g.values.end(), v) == g.values.end())
            g.values.push_back(v);
        const int view = (h.shape.kind == pm::Kind::clip || h.shape.kind == pm::Kind::projection) ? view_of(h.shape.tan, loc) : -1;
        if (g.first.empty()) {
            g.first = pm::describe(h.shape);
            g.view = view;
        }
        char b[420];
        std::snprintf(b, sizeof(b), " | row %d %s%s", h.row, pm::describe(h.shape).c_str(),
                      view >= 0 ? (view ? ", view 1's FOV" : ", view 0's FOV")
                      : (h.shape.kind == pm::Kind::clip || h.shape.kind == pm::Kind::projection) ? ", no located view's FOV" : "");
        line += b;
    }
    if ((!hits.empty() || c.fullScreen) && rep->hitLines < kHitLines) {
        ++rep->hitLines;
        char what[96];
        if (c.indexed)
            std::snprintf(what, sizeof(what), "indexed draw #%llu", static_cast<unsigned long long>(c.draw));
        else
            std::snprintf(what, sizeof(what), "draw #%llu (%u vertices)", static_cast<unsigned long long>(c.draw), c.vertices);
        simqvfr::logf("scs dlss probe: frame %llu %s %s %s %016llx b%u range %u+%u (%u B%s): %s%s",
                      static_cast<unsigned long long>(c.frame), pass_name(c.segment), what, c.stage ? "PS" : "VS",
                      static_cast<unsigned long long>(c.shader), c.slot, c.first, c.num, c.bytes,
                      c.truncated ? ", the rest not copied" : "", hits.empty() ? "no 4x4 or 3x4 matrix" : "matrices",
                      line.c_str());
    }
}

// A detailed frame's readbacks all in (or given up): its matrices by place, per view or per object.
void finish_report(const Report& rep) {
    if (rep.groups.empty()) {
        simqvfr::logf("scs dlss probe: frame %llu: no matrices found in the copied ranges", static_cast<unsigned long long>(rep.frame));
        return;
    }
    int lines = 0;
    for (const auto& [key, g] : rep.groups) {
        if (++lines > 60)
            break;
        const char* how = g.draws < 2                       ? "one draw"
                          : g.values.size() == 1            ? "PER VIEW (the same in every draw)"
                          : g.values.size() >= g.draws      ? "per object (different in every draw)"
                                                            : "mixed";
        simqvfr::logf("scs dlss probe: frame %llu %s: %llu draws, %zu%s distinct values: %s; first %s%s",
                      static_cast<unsigned long long>(rep.frame), key.c_str(), static_cast<unsigned long long>(g.draws),
                      g.values.size(), g.values.size() >= 64 ? "+" : "", how, g.first.c_str(),
                      g.view >= 0 ? (g.view ? " (view 1's FOV)" : " (view 0's FOV)") : "");
    }
}

void process_readbacks() {
    // Oldest first: a draw's rows are compared with the frame before's.
    std::vector<Copy*> ready;
    for (Copy& c : r.pool)
        if (c.busy && c.frame + 2 <= r.frame)
            ready.push_back(&c);
    std::sort(ready.begin(), ready.end(), [](const Copy* a, const Copy* b) { return a->frame < b->frame; });
    int done = 0;
    for (Copy* cp : ready) {
        Copy& c = *cp;
        if (done > 400)
            break;
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = r.context->Map(c.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && c.frame + 120 > r.frame)
            continue;
        if (SUCCEEDED(hr)) {
            std::vector<float> data(c.bytes / 4);
            std::memcpy(data.data(), m.pData, c.bytes & ~3u);  // our own staging buffer (cached): not the game's memory
            r.context->Unmap(c.staging.Get(), 0);
            ++r.copiesDone;
            ++done;
            switch (c.kind) {
                case Copy::track: process_track(c, data.data()); break;
                case Copy::taa: process_taa(c, data.data()); break;
                case Copy::census: process_census(c, data.data()); break;
            }
        } else {
            ++r.copiesLost;
        }
        if (c.kind == Copy::census)
            if (Report* rep = report_of(c.frame))
                --rep->outstanding;
        c.busy = false;
    }
    while (!r.reports.empty() && (r.reports.front().outstanding <= 0 || r.reports.front().frame + 150 < r.frame)) {
        finish_report(r.reports.front());
        r.reports.pop_front();
    }
}

// ---- The depth copy, timed ----

DXGI_FORMAT typeless_of(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32G8X24_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_TYPELESS;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

void timed_depth_copy(int pass) {
    if (pass < 0 || pass > 1 || !r.passDepth[pass])
        return;
    D3D11_TEXTURE2D_DESC d;
    r.passDepth[pass]->GetDesc(&d);
    const DXGI_FORMAT f = typeless_of(d.Format);
    if (f == DXGI_FORMAT_UNKNOWN || d.MipLevels != 1)
        return;
    if (!r.depthCopy || r.depthCopyDesc.Width != d.Width || r.depthCopyDesc.Height != d.Height ||
        r.depthCopyDesc.Format != f || r.depthCopyDesc.SampleDesc.Count != d.SampleDesc.Count ||
        r.depthCopyDesc.ArraySize != d.ArraySize) {
        r.depthCopy.Reset();
        D3D11_TEXTURE2D_DESC c = d;
        c.Format = f;
        c.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        c.MiscFlags = 0;
        c.CPUAccessFlags = 0;
        c.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(r.device->CreateTexture2D(&c, nullptr, &r.depthCopy))) {
            if (!r.depthFailedSaid)
                simqvfr::logf("scs dlss probe: no texture for a copy of the depth (%ux%u %s): not timed", d.Width, d.Height,
                              pm::format_name(f));
            r.depthFailedSaid = true;
            return;
        }
        r.depthCopyDesc = c;
        simqvfr::logf("scs dlss probe: depth copies timed into one of ours: %ux%u %s x%u (%.0f MB)", d.Width, d.Height,
                      pm::format_name(f), d.SampleDesc.Count,
                      d.Width * static_cast<double>(d.Height) * d.SampleDesc.Count * d.ArraySize *
                          (f == DXGI_FORMAT_R32G8X24_TYPELESS ? 8 : f == DXGI_FORMAT_R16_TYPELESS ? 2 : 4) / 1048576.0);
    }
    if (!r.disjoint) {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC t{D3D11_QUERY_TIMESTAMP, 0};
        bool ok = SUCCEEDED(r.device->CreateQuery(&q, &r.disjoint));
        for (auto& pair : r.stamps)
            for (auto& s : pair)
                ok = ok && SUCCEEDED(r.device->CreateQuery(&t, &s));
        if (!ok) {
            r.disjoint.Reset();
            return;
        }
    }
    if (r.queryPending)
        return;
    if (!r.disjointOpen) {
        r.context->Begin(r.disjoint.Get());
        r.disjointOpen = true;
        r.stamped[0] = r.stamped[1] = false;
    }
    r.context->End(r.stamps[pass][0].Get());
    r.context->CopyResource(r.depthCopy.Get(), r.passDepth[pass].Get());
    r.context->End(r.stamps[pass][1].Get());
    r.stamped[pass] = true;
}

void close_depth_queries() {
    if (!r.disjointOpen)
        return;
    r.context->End(r.disjoint.Get());
    r.disjointOpen = false;
    r.queryPending = true;
}

void read_depth_queries() {
    if (!r.queryPending)
        return;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (r.context->GetData(r.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return;
    double ms[2] = {-1, -1};
    for (int p = 0; p < 2; ++p) {
        if (!r.stamped[p])
            continue;
        UINT64 t0 = 0, t1 = 0;
        if (r.context->GetData(r.stamps[p][0].Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            r.context->GetData(r.stamps[p][1].Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            return;
        if (!dj.Disjoint && dj.Frequency && t1 >= t0) {
            ms[p] = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(dj.Frequency);
            r.depthMs[p].add(ms[p]);
        }
    }
    r.queryPending = false;
    simqvfr::logf("scs dlss probe: a whole copy of the eye's depth on the GPU: eye A %.3f ms, eye B %.3f ms%s", ms[0], ms[1],
                  dj.Disjoint ? " (disjoint: not timed)" : "");
}

// ---- Per pass and per frame ----

void log_gbuffer(UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    std::string line;
    uint64_t sig = 0;
    for (UINT i = 0; i < count && rtvs; ++i) {
        D3D11_TEXTURE2D_DESC d{};
        if (!rtvs[i] || !tex_desc(resource_of(rtvs[i]), d))
            continue;
        D3D11_RENDER_TARGET_VIEW_DESC vd;
        rtvs[i]->GetDesc(&vd);
        sig = fnv(&d.Format, sizeof(d.Format), fnv(&vd.Format, sizeof(vd.Format), sig + i));
        char b[160];
        std::snprintf(b, sizeof(b), " RT%u %s (view %s) %ux%u x%u%s;", i, pm::format_name(d.Format), pm::format_name(vd.Format),
                      d.Width, d.Height, d.SampleDesc.Count, pm::velocity_like(vd.Format) ? " MOTION-VECTOR-LIKE" : "");
        line += b;
    }
    D3D11_TEXTURE2D_DESC dd{};
    if (dsv && tex_desc(resource_of(dsv), dd)) {
        D3D11_DEPTH_STENCIL_VIEW_DESC vd;
        dsv->GetDesc(&vd);
        sig = fnv(&dd, sizeof(dd.Format) + sizeof(dd.BindFlags), sig);
        char b[200];
        std::snprintf(b, sizeof(b), " depth %s (view %s) %ux%u x%u, bind 0x%x%s%s", pm::format_name(dd.Format),
                      pm::format_name(vd.Format), dd.Width, dd.Height, dd.SampleDesc.Count, dd.BindFlags,
                      dd.BindFlags & D3D11_BIND_SHADER_RESOURCE ? " (shader-readable)" : " (no shader binding: a copy needed)",
                      vd.Flags ? " read-only view" : "");
        line += b;
    }
    if (sig != r.gbufferSig) {
        r.gbufferSig = sig;
        simqvfr::logf("scs dlss probe: the eye passes' G-buffer:%s", line.c_str());
    }
}

void pass_cb_census(int pass) {
    for (int stage = 0; stage < 2; ++stage)
        for (int slot = 0; slot < 4; ++slot) {
            SlotStat& s = r.slots[pass][stage][slot];
            if (!s.draws)
                continue;
            // How the CPU filled these buffers (the map notes of this frame and the one before).
            uint64_t byType[6] = {}, other = 0;
            {
                std::lock_guard lock(r.mapMutex);
                for (const MapNote& n : r.maps)
                    for (const ComPtr<ID3D11Buffer>& b : s.buffers)
                        if (n.resource == static_cast<ID3D11Resource*>(b.Get())) {
                            ++byType[std::clamp(n.type, 0, 5)];
                            other += n.thread != r.thread ? 1 : 0;
                        }
            }
            simqvfr::logf("scs dlss probe: frame %llu %s %s b%d: %llu draws, %zu buffer(s) %u..%u B %s%s cpu 0x%x, ranges at %u..%u "
                          "+%u..%u vectors, %llu whole-buffer binds; filled (this frame and the one before) by Map "
                          "WRITE_DISCARD %llu, WRITE_NO_OVERWRITE %llu, WRITE %llu (%llu of them on other threads)",
                          static_cast<unsigned long long>(r.frame), pass_name(pass), stage ? "PS" : "VS", slot,
                          static_cast<unsigned long long>(s.draws), s.buffers.size(), s.minWidth, s.maxWidth,
                          usage_name(s.usage), s.mixed ? " (mixed usages)" : "", s.cpu, s.minFirst, s.maxFirst, s.minNum,
                          s.maxNum, static_cast<unsigned long long>(s.unranged),
                          static_cast<unsigned long long>(byType[D3D11_MAP_WRITE_DISCARD]),
                          static_cast<unsigned long long>(byType[D3D11_MAP_WRITE_NO_OVERWRITE]),
                          static_cast<unsigned long long>(byType[D3D11_MAP_WRITE]), static_cast<unsigned long long>(other));
        }
}

void maps_census() {
    std::vector<MapNote> notes;
    {
        std::lock_guard lock(r.mapMutex);
        notes.swap(r.maps);
    }
    if (notes.empty())
        return;
    uint64_t cb[6] = {}, other[6] = {}, cbOther = 0;
    std::unordered_set<const void*> distinct, distinctCb;
    std::map<DWORD, uint64_t> threads;
    for (const MapNote& n : notes) {
        distinct.insert(n.resource);
        ++threads[n.thread];
        const int t = std::clamp(n.type, 0, 5);
        if (n.cb) {
            ++cb[t];
            distinctCb.insert(n.resource);
            cbOther += n.thread != r.thread ? 1 : 0;
        } else {
            ++other[t];
        }
    }
    std::string th;
    for (const auto& [id, n] : threads) {
        char b[64];
        std::snprintf(b, sizeof(b), " %lu%s:%llu", static_cast<unsigned long>(id), id == r.thread ? "(render)" : "",
                      static_cast<unsigned long long>(n));
        th += b;
    }
    simqvfr::logf("scs dlss probe: frame %llu and the one before: %zu Maps of %zu resources; constant buffers (%zu): "
                  "WRITE_DISCARD %llu, WRITE_NO_OVERWRITE %llu, WRITE %llu, other %llu, %llu on threads other than the "
                  "render thread; others: DISCARD %llu NO_OVERWRITE %llu READ %llu; by thread:%s; command lists executed "
                  "so far %llu (deferred contexts: none used if 0)",
                  static_cast<unsigned long long>(r.frame), notes.size(), distinct.size(), distinctCb.size(),
                  static_cast<unsigned long long>(cb[D3D11_MAP_WRITE_DISCARD]),
                  static_cast<unsigned long long>(cb[D3D11_MAP_WRITE_NO_OVERWRITE]),
                  static_cast<unsigned long long>(cb[D3D11_MAP_WRITE]),
                  static_cast<unsigned long long>(cb[D3D11_MAP_READ] + cb[D3D11_MAP_READ_WRITE]),
                  static_cast<unsigned long long>(cbOther), static_cast<unsigned long long>(other[D3D11_MAP_WRITE_DISCARD]),
                  static_cast<unsigned long long>(other[D3D11_MAP_WRITE_NO_OVERWRITE]),
                  static_cast<unsigned long long>(other[D3D11_MAP_READ]), th.c_str(),
                  static_cast<unsigned long long>(r.lists.load()));
}

void summary() {
    std::string eyes;
    for (int p = 0; p < 2; ++p) {
        char b[700];
        std::string recent;
        for (double v : r.recent[p]) {
            char x[24];
            std::snprintf(x, sizeof(x), " %+.3f", v);
            recent += x;
        }
        std::snprintf(b, sizeof(b), " | %s (view 0 %llu, view 1 %llu, neither %llu): x %s; y %s; width/located %s; last x:%s",
                      pass_name(p), static_cast<unsigned long long>(r.eyeMatch[p][0]),
                      static_cast<unsigned long long>(r.eyeMatch[p][1]), static_cast<unsigned long long>(r.eyeMatch[p][2]),
                      r.jitter[p][0].line("px").c_str(), r.jitter[p][1].line("px").c_str(),
                      r.widthRatio[p].line("").c_str(), recent.c_str());
        eyes += b;
    }
    const bool jittered = r.jitter[0][0].n > 10 && (r.jitter[0][0].stddev() > 0.02 || r.jitter[0][1].stddev() > 0.02);
    simqvfr::logf("scs dlss probe: summary at frame %llu (%llu stereo): the scene camera's centre against the located FOV "
                  "(the game's own jitter: %s)%s",
                  static_cast<unsigned long long>(r.frame), static_cast<unsigned long long>(r.stereoFrames),
                  jittered ? "YES, it moves frame to frame" : r.jitter[0][0].n ? "none seen" : "no samples", eyes.c_str());
    std::string taa = "none found (no full-screen draw read its own earlier output)";
    if (r.taaPs) {
        char b[96];
        std::snprintf(b, sizeof(b), "PS %016llx", static_cast<unsigned long long>(r.taaPs));
        taa = b;
        for (int k = 0; k < 2; ++k) {
            if (!r.taaFrames[k])
                continue;
            std::string rows;
            for (size_t i = 0; i < r.taaChanges[k].size(); ++i)
                if (r.taaChanges[k][i] * 2 > r.taaFrames[k]) {
                    char x[200];
                    const float* v = r.taaPrev[k].size() >= (i + 1) * 4 ? &r.taaPrev[k][i * 4] : nullptr;
                    std::snprintf(x, sizeof(x), " r%zu(%llu/%llu: %.6g,%.6g,%.6g,%.6g)", i,
                                  static_cast<unsigned long long>(r.taaChanges[k][i]),
                                  static_cast<unsigned long long>(r.taaFrames[k]), v ? v[0] : 0, v ? v[1] : 0,
                                  v ? v[2] : 0, v ? v[3] : 0);
                    rows += x;
                }
            taa += k ? "; its 2nd draw's" : "; its 1st draw's";
            taa += " pixel constants changing most frames:";
            taa += rows.empty() ? " none" : rows;
            r.taaChanges[k].clear();
            r.taaFrames[k] = 0;
        }
    }
    simqvfr::logf("scs dlss probe: the TAA pass (reads its own previous output): %s; post chain %llu full-screen draws a "
                  "frame, its shaders changed %llu times so far (an in-game AA change shows here)",
                  taa.c_str(), static_cast<unsigned long long>(r.lastPostFullScreen),
                  static_cast<unsigned long long>(r.postChanges));
    uint64_t maps[5];
    for (int i = 0; i < 5; ++i)
        maps[i] = r.mapCount[i].load(std::memory_order_relaxed);
    simqvfr::logf("scs dlss probe: CPU writes so far: Map READ %llu, WRITE %llu, READ_WRITE %llu, WRITE_DISCARD %llu, "
                  "WRITE_NO_OVERWRITE %llu (%llu on other threads); UpdateSubresource %llu (%llu on other threads); "
                  "command lists %llu; G-buffer binds on other threads %llu; readbacks %llu done, %llu lost, %llu not "
                  "made (pool full), pool %zu",
                  static_cast<unsigned long long>(maps[0]), static_cast<unsigned long long>(maps[1]),
                  static_cast<unsigned long long>(maps[2]), static_cast<unsigned long long>(maps[3]),
                  static_cast<unsigned long long>(maps[4]), static_cast<unsigned long long>(r.mapOther.load()),
                  static_cast<unsigned long long>(r.updates.load()), static_cast<unsigned long long>(r.updatesOther.load()),
                  static_cast<unsigned long long>(r.lists.load()), static_cast<unsigned long long>(r.otherThreadBinds),
                  static_cast<unsigned long long>(r.copiesDone), static_cast<unsigned long long>(r.copiesLost),
                  static_cast<unsigned long long>(r.poolMisses), r.pool.size());
    {
        std::lock_guard lock(xr.mutex);
        const uint32_t size = eyeSize.load(std::memory_order_relaxed);
        simqvfr::logf("scs dlss probe: OpenXR so far: %llu stereo locates (unknown %llu, VIEW %llu, LOCAL %llu, STAGE %llu, "
                      "other %llu); %llu frames submitted (projection layer in unknown %llu, VIEW %llu, LOCAL %llu, STAGE "
                      "%llu, other %llu); submitted FOV = the located %llu, = the nudged %llu (during the test %llu), other "
                      "%llu; eye targets %ux%u",
                      static_cast<unsigned long long>(xr.locates), static_cast<unsigned long long>(xr.bySpace[0]),
                      static_cast<unsigned long long>(xr.bySpace[1]), static_cast<unsigned long long>(xr.bySpace[2]),
                      static_cast<unsigned long long>(xr.bySpace[3]), static_cast<unsigned long long>(xr.bySpace[4]),
                      static_cast<unsigned long long>(xr.submits), static_cast<unsigned long long>(xr.subBySpace[0]),
                      static_cast<unsigned long long>(xr.subBySpace[1]), static_cast<unsigned long long>(xr.subBySpace[2]),
                      static_cast<unsigned long long>(xr.subBySpace[3]), static_cast<unsigned long long>(xr.subBySpace[4]),
                      static_cast<unsigned long long>(xr.fovReal), static_cast<unsigned long long>(xr.fovNudged),
                      static_cast<unsigned long long>(xr.fovNudgedDuring), static_cast<unsigned long long>(xr.fovOther),
                      size >> 16, size & 0xffff);
    }
    {
        std::lock_guard lock(refl.mutex);
        simqvfr::logf("scs dlss probe: shaders made %llu: reflected %llu (%llu with constant buffers, %llu with variable "
                      "names), not reflected %llu; %zu distinct constant-buffer layouts",
                      static_cast<unsigned long long>(refl.shaders), static_cast<unsigned long long>(refl.reflected),
                      static_cast<unsigned long long>(refl.withCbs), static_cast<unsigned long long>(refl.named),
                      static_cast<unsigned long long>(refl.failed), refl.layouts.size());
    }
    if (r.depthMs[0].n || r.depthMs[1].n)
        simqvfr::logf("scs dlss probe: the depth's whole copy on the GPU: eye A %s; eye B %s", r.depthMs[0].line("ms").c_str(),
                      r.depthMs[1].line("ms").c_str());
    for (int p = 0; p < 2; ++p) {
        r.jitter[p][0] = r.jitter[p][1] = r.widthRatio[p] = pm::Series{};
        r.eyeMatch[p][0] = r.eyeMatch[p][1] = r.eyeMatch[p][2] = 0;
    }
}

void nudge_report() {
    // Each axis's half of the test on its own (the first 60 frames move x alone, the next 60 y alone): the axis moved per
    // lag, and the other axis (cross-talk: what the run of 2026-11-30 couldn't tell apart, y only ~55% followed).
    for (int axis = 0; axis < 2; ++axis) {
        const pm::NudgeStats& s = r.nudgeAxis[axis];
        char lags[600] = "";
        int at = 0;
        for (int l = 0; l < pm::NudgeStats::kLags && at < static_cast<int>(sizeof(lags)) - 120; ++l)
            at += std::snprintf(lags + at, sizeof(lags) - at, " lag %d: x %+.4f y %+.4f px over %llu;", l, s.mean(l, 0),
                                s.mean(l, 1), static_cast<unsigned long long>(s.n[l]));
        double sum = 0;
        int best = -1;
        double bestSize = -1;
        for (int l = 0; l < pm::NudgeStats::kLags; ++l) {
            sum += s.mean(l, axis);
            if (s.n[l] && std::fabs(s.mean(l, axis)) > bestSize) {
                bestSize = std::fabs(s.mean(l, axis));
                best = l;
            }
        }
        simqvfr::logf("scs dlss probe: nudge test, %s moved alone: sign x the scene camera's centre per locate lag:%s best lag "
                      "%d (%+.4f px), over lags 0-3 %+.4f px of the -0.5 expected (%.0f%% followed)",
                      axis ? "y" : "x", lags, best, best >= 0 ? s.mean(best, axis) : 0.0, sum, sum / -0.5 * 100);
    }
}

// The render thread takes the frame xrEndFrame closed.
void take_frame_end(double t) {
    const uint64_t ends = r.ends.load(std::memory_order_acquire);
    if (ends == r.seenEnds)
        return;
    r.seenEnds = ends;
    const int segment = r.tracker.segment();
    if (segment >= 0 && segment <= 1) {  // a pass open at the frame's end: its scene and depth as at a close
        r.scene[segment] = r.lastRt[segment];
        r.sceneDesc[segment] = r.lastRtDesc[segment];
        if (r.depthTime)
            timed_depth_copy(segment);
    }
    close_depth_queries();
    const PassTracker::Frame f = r.tracker.end_frame(t);
    eyeSize.store(r.tracker.eye_width() << 16 | (r.tracker.eye_height() & 0xffff), std::memory_order_relaxed);
    if (r.detailed) {
        char passes[400] = "";
        int at = 0;
        for (int p = 0; p < f.passes && at < 300; ++p)
            at += std::snprintf(passes + at, sizeof(passes) - at, " %s %llu draws ended by %s;", pass_name(p),
                                static_cast<unsigned long long>(f.pass[p].draws), PassTracker::end_name(f.end[p]));
        std::string scenes;
        for (int p = 0; p < 2 && p < f.passes; ++p) {
            scenes += p ? "; eye B's " : " eye A's ";
            scenes += r.scene[p] ? tex_line(r.scene[p], r.sceneDesc[p]) : "none";
            scenes += r.sceneRead[p] ? "" : " (not read by a full-screen draw after)";
        }
        simqvfr::logf("scs dlss probe: frame %llu detailed (%d): eye %ux%u, %d passes:%s post+rest %llu draws; the eyes' last "
                      "targets (scene before post):%s; eye A's scene read during eye B's pass: %s; located (seq %llu) view 0 "
                      "%s, view 1 %s%s",
                      static_cast<unsigned long long>(r.frame), r.detailedCount, f.eyeWidth, f.eyeHeight, f.passes, passes,
                      static_cast<unsigned long long>(f.post.draws), scenes.c_str(), r.eyeAReadInB ? "YES" : "no",
                      static_cast<unsigned long long>(r.frameSeq), fov_line(r.frameLocate.tan[0]).c_str(),
                      fov_line(r.frameLocate.tan[1]).c_str(), r.frameLocate.sign ? " (nudged)" : "");
        if (r.census) {
            for (int p = 0; p < 2; ++p)
                pass_cb_census(p);
            maps_census();
        }
    }
    // The post chain's shaders: a change (an AA setting) logged.
    if (f.passes >= 2) {
        if (r.lastPostSig && r.postSig != r.lastPostSig) {
            ++r.postChanges;
            if (r.postChanges <= 20)
                simqvfr::logf("scs dlss probe: frame %llu: the post chain's shaders changed: %llu full-screen passes (was "
                              "%llu); the TAA pass (PS %016llx) drawn this frame: %s",
                              static_cast<unsigned long long>(r.frame), static_cast<unsigned long long>(r.postFullScreen),
                              static_cast<unsigned long long>(r.lastPostFullScreen), static_cast<unsigned long long>(r.taaPs),
                              r.taaPs && r.taaDrawn ? "yes" : "no");
        }
        r.lastPostSig = r.postSig;
        r.lastPostFullScreen = r.postFullScreen;
    }
    for (auto& pass : r.slots)
        for (auto& stage : pass)
            for (SlotStat& s : stage)
                s = SlotStat{};
    ++r.frame;
    r.lastPasses = f.passes;
    if (f.passes >= 2) {
        ++r.stereoFrames;
        if (r.firstStereo < 0)
            r.firstStereo = t;
    }
    read_depth_queries();
    process_readbacks();
    // The next frame: detailed? (the map census runs from the frame before it)
    // The frame starting now: detailed? The first of the early frames and every periodic one also take the constant
    // buffers' census and time the depth copy; the early ones after it only list the full-screen draws (their rows
    // compared frame to frame).
    r.detailed = r.detailedNext;
    r.census = false;
    if (r.detailed) {
        const bool early = r.earlyLeft > 0;
        r.census = !early || r.earlyLeft == kEarlyFrames;
        if (early && --r.earlyLeft == 0)
            r.nextDetail = t + kDetailEveryS;
        ++r.detailedCount;
        r.reports.push_back(Report{r.frame, 0, 0, {}});
        if (r.reports.size() > 16) {
            finish_report(r.reports.front());
            r.reports.pop_front();
        }
    }
    r.depthTime = r.census;
    // And the one after it (decided a frame ahead: the map census covers the frame before a detailed one too).
    bool next = false;
    if (f.passes >= 2 || r.detailed) {
        if (r.earlyLeft > 0) {
            next = true;
        } else if (r.nextDetail > 0 && t >= r.nextDetail) {
            next = true;
            r.nextDetail = t + kDetailEveryS;
        }
    }
    r.detailedNext = next;
    r.mapCensus.store(next || r.detailed, std::memory_order_release);
    if (!(next || r.detailed)) {
        std::lock_guard lock(r.mapMutex);
        r.maps.clear();
    }
    // This frame's counters.
    r.drawInFrame = r.drawInPass = r.fullScreenInFrame = r.listed = 0;
    r.postSig = 0;
    r.postFullScreen = 0;
    r.taaDrawn = false;
    r.occurrences.clear();
    r.scene[0] = r.scene[1] = nullptr;
    r.lastRt[0] = r.lastRt[1] = nullptr;
    r.sceneRead[0] = r.sceneRead[1] = false;
    r.eyeAReadInB = false;
    r.passDepth[0].Reset();
    r.passDepth[1].Reset();
    // The nudge test: armed 60 s into driving; reported once its frames are in.
    if (nudgeWanted && r.firstStereo >= 0 && t - r.firstStereo >= kNudgeAfterS) {
        int idle = 0;
        if (nudgeState.compare_exchange_strong(idle, 1))
            simqvfr::logf("scs dlss probe: nudge test armed: the next %d frames' located FOV moves a half pixel right and up "
                          "or left and down, frame by frame (a +-1 pseudo-random sequence: the lag stays readable)",
                          kNudgeFrames);
    }
    if (nudgeState.load() == 3 && !r.nudgeReported) {
        if (!r.nudgeDoneFrame)
            r.nudgeDoneFrame = r.frame;
        else if (r.frame > r.nudgeDoneFrame + 10) {
            r.nudgeReported = true;
            nudge_report();
        }
    }
    if (r.frame % kSummaryFrames == 0 && r.stereoFrames)
        summary();
}

void pass_opened(int pass, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    r.drawInPass = 0;
    r.trackedThisPass = false;
    r.sampledVs = r.sampledEvery = 0;
    r.vsSeen.clear();
    if (dsv) {
        ComPtr<ID3D11Resource> res;
        dsv->GetResource(&res);
        res.As(&r.passDepth[pass]);
    }
    if (pass == 0) {
        r.frameSeq = latestSeq.load(std::memory_order_acquire);
        std::lock_guard lock(xr.mutex);
        r.haveLocate = locate_of(r.frameSeq, r.frameLocate);
        if (!r.haveLocate)
            r.frameLocate = Locate{};
    }
    log_gbuffer(count, rtvs, dsv);
}

void pass_closed(int pass) {
    if (pass < 0 || pass > 1)
        return;
    r.scene[pass] = r.lastRt[pass];
    r.sceneDesc[pass] = r.lastRtDesc[pass];
    if (r.depthTime)
        timed_depth_copy(pass);
}

// The SRVs a full-screen draw reads, for the listing; flags history, motion-vector-like inputs and the eyes' scenes.
std::string inputs_of(uint64_t ps, bool& history) {
    ID3D11ShaderResourceView* views[16] = {};
    r.context->PSGetShaderResources(0, 16, views);
    std::string s;
    history = false;
    for (UINT i = 0; i < 16; ++i) {
        if (!views[i])
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        views[i]->GetDesc(&vd);
        ID3D11Resource* res = resource_of(views[i]);
        D3D11_TEXTURE2D_DESC d{};
        char b[300];
        if (tex_desc(res, d)) {
            const pm::Writer w = r.writes.last(res);
            const bool hist = r.writes.history(res, r.frame, ps);
            history = history || hist;
            char by[96] = "";
            if (w.known && w.frame == r.frame)
                std::snprintf(by, sizeof(by), ", from this frame's full-screen draw #%llu", static_cast<unsigned long long>(w.draw));
            else if (w.known)
                std::snprintf(by, sizeof(by), ", last written %llu frame(s) ago by PS %016llx",
                              static_cast<unsigned long long>(r.frame - w.frame), static_cast<unsigned long long>(w.ps));
            const char* scene = res == r.scene[0] ? " = EYE A's SCENE" : res == r.scene[1] ? " = EYE B's SCENE" : "";
            if (res == r.scene[0])
                r.sceneRead[0] = true;
            if (res == r.scene[1])
                r.sceneRead[1] = true;
            std::snprintf(b, sizeof(b), " t%u %s (view %s)%s%s%s%s;", i, tex_line(res, d).c_str(), pm::format_name(vd.Format),
                          scene, pm::velocity_like(vd.Format) && full_size(d) ? " MOTION-VECTOR-LIKE" : "",
                          hist ? " HISTORY (its own output, an earlier frame)" : "", by);
        } else {
            std::snprintf(b, sizeof(b), " t%u (not a 2D texture: view %s);", i, pm::format_name(vd.Format));
        }
        s += b;
        views[i]->Release();
    }
    return s;
}

// The render targets bound now, from the context (held until the draw's handling ends).
struct BoundTargets {
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    BoundTargets() { r.context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, nullptr); }
    ~BoundTargets() {
        for (ID3D11RenderTargetView* v : rtv)
            if (v)
                v->Release();
    }
    BoundTargets(const BoundTargets&) = delete;
    BoundTargets& operator=(const BoundTargets&) = delete;
};

std::string targets_line(const BoundTargets& bound) {
    std::string s;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (!bound.rtv[i])
            continue;
        ID3D11Resource* res = resource_of(bound.rtv[i]);
        D3D11_TEXTURE2D_DESC d{};
        if (!tex_desc(res, d))
            continue;
        s += " RT" + std::to_string(i) + " " + tex_line(res, d) + ";";
    }
    return s.empty() ? " (no render target)" : s;
}

void full_screen_draw(int segment, ch::Entry entry, UINT count) {
    ID3D11PixelShader* psObj = nullptr;
    r.context->PSGetShader(&psObj, nullptr, nullptr);
    const uint64_t ps = shader_id(psObj);
    if (psObj)
        psObj->Release();
    const BoundTargets bound;
    const uint64_t n = ++r.fullScreenInFrame;
    const int occurrence = r.occurrences[ps]++;
    if (segment == PassTracker::kMaxPasses && count == 3) {  // the post chain's passes (a big triangle each), not UI quads
        r.postSig = fnv(&ps, sizeof(ps), r.postSig ? r.postSig : 1469598103934665603ull);
        ++r.postFullScreen;
    }
    // History: a full-screen draw reading what the same shader wrote in an earlier frame (checked on detailed frames; the
    // writes are kept on every frame).
    if (r.detailed && r.listed < kListLines) {
        ++r.listed;
        ID3D11VertexShader* vsObj = nullptr;
        r.context->VSGetShader(&vsObj, nullptr, nullptr);
        const uint64_t vs = shader_id(vsObj);
        if (vsObj)
            vsObj->Release();
        bool history = false;
        const std::string inputs = inputs_of(ps, history);
        if (history && ps != r.taaPs && occurrence == 0) {
            r.taaPs = ps;
            r.taaPrev[0].clear();
            r.taaPrev[1].clear();
            if (r.taaLines++ < 8)
                simqvfr::logf("scs dlss probe: frame %llu: the TAA pass: PS %016llx reads its own earlier output (%s); its "
                              "pixel constants are now copied every frame",
                              static_cast<unsigned long long>(r.frame), static_cast<unsigned long long>(ps), pass_name(segment));
        }
        if (segment == 1 && r.scene[0]) {
            // Eye A's scene read in eye B's pass: post before the second eye.
            ID3D11ShaderResourceView* views[16] = {};
            r.context->PSGetShaderResources(0, 16, views);
            for (ID3D11ShaderResourceView* v : views)
                if (v) {
                    r.eyeAReadInB = r.eyeAReadInB || resource_of(v) == r.scene[0];
                    v->Release();
                }
        }
        std::string names;
        {
            std::lock_guard lock(refl.mutex);
            const auto it = refl.textures.find(ps);
            if (it != refl.textures.end())
                names = it->second;
        }
        simqvfr::logf("scs dlss probe: frame %llu %s full-screen #%llu: PS %016llx VS %016llx %s %u ->%s <-%s%s%s",
                      static_cast<unsigned long long>(r.frame), pass_name(segment), static_cast<unsigned long long>(n),
                      static_cast<unsigned long long>(ps), static_cast<unsigned long long>(vs),
                      entry == ch::kDrawInstanced ? "DrawInstanced" : "Draw", count, targets_line(bound).c_str(),
                      inputs.empty() ? " nothing" : inputs.c_str(), names.empty() ? "" : "; its textures by name:",
                      names.c_str());
        for (int stage = 0; stage < 2; ++stage)
            if (Copy* c = copy_bound(stage, 0, Copy::census, kCopyBytes)) {
                c->segment = segment;
                c->shader = stage ? ps : vs;
                c->draw = n;
                c->occurrence = occurrence;
                c->fullScreen = true;
                c->vertices = count;
            }
    }
    if (r.taaPs && ps == r.taaPs) {
        r.taaDrawn = true;
        if (Copy* c = copy_bound(1, 0, Copy::taa, 1024)) {
            c->segment = segment;
            c->shader = ps;
            c->occurrence = occurrence;
        }
    }
    for (ID3D11RenderTargetView* v : bound.rtv)
        if (v)
            r.writes.wrote(resource_of(v), r.frame, n, ps);
}

void census_draw(int pass, bool indexed, UINT count) {
    // The constant buffers bound in slots 0-3 of both stages.
    for (int stage = 0; stage < 2; ++stage) {
        ID3D11Buffer* bufs[4] = {};
        UINT first[4] = {}, num[4] = {};
        if (stage == 0)
            r.context->VSGetConstantBuffers1(0, 4, bufs, first, num);
        else
            r.context->PSGetConstantBuffers1(0, 4, bufs, first, num);
        for (int slot = 0; slot < 4; ++slot) {
            if (!bufs[slot])
                continue;
            SlotStat& s = r.slots[pass][stage][slot];
            ++s.draws;
            D3D11_BUFFER_DESC d;
            bufs[slot]->GetDesc(&d);
            s.minWidth = std::min(s.minWidth, d.ByteWidth);
            s.maxWidth = std::max(s.maxWidth, d.ByteWidth);
            if (s.usage >= 0 && s.usage != static_cast<int>(d.Usage))
                s.mixed = true;
            s.usage = static_cast<int>(d.Usage);
            s.cpu |= d.CPUAccessFlags;
            if (!num[slot]) {
                ++s.unranged;
            } else {
                s.minFirst = std::min(s.minFirst, first[slot]);
                s.maxFirst = std::max(s.maxFirst, first[slot]);
                s.minNum = std::min(s.minNum, num[slot]);
                s.maxNum = std::max(s.maxNum, num[slot]);
            }
            bool have = false;
            for (const ComPtr<ID3D11Buffer>& b : s.buffers)
                have = have || b.Get() == bufs[slot];
            if (!have && s.buffers.size() < 16)
                s.buffers.emplace_back(bufs[slot]);
            bufs[slot]->Release();
        }
    }
    // The sampled draws: each shader's first, and every 150th; all their constant ranges copied.
    if (!indexed)
        return;
    ID3D11VertexShader* vsObj = nullptr;
    r.context->VSGetShader(&vsObj, nullptr, nullptr);
    const uint64_t vs = shader_id(vsObj);
    if (vsObj)
        vsObj->Release();
    bool sample = false;
    if (std::find(r.vsSeen.begin(), r.vsSeen.end(), vs) == r.vsSeen.end()) {
        r.vsSeen.push_back(vs);
        sample = r.sampledVs++ < kSampledVs;
    }
    if (!sample && r.drawInPass % kSampledEvery == 0 && r.sampledEvery < kSampledEveryMax) {
        ++r.sampledEvery;
        sample = true;
    }
    if (!sample)
        return;
    ID3D11PixelShader* psObj = nullptr;
    r.context->PSGetShader(&psObj, nullptr, nullptr);
    const uint64_t ps = shader_id(psObj);
    if (psObj)
        psObj->Release();
    for (int stage = 0; stage < 2; ++stage)
        for (UINT slot = 0; slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; ++slot)
            if (Copy* c = copy_bound(stage, slot, Copy::census, kCopyBytes)) {
                c->segment = pass;
                c->shader = stage ? ps : vs;
                c->draw = r.drawInPass;
                c->indexed = true;
                c->vertices = count;
            }
}

// ---- Observers ----

void on_map(ID3D11DeviceContext*, ID3D11Resource* resource, UINT, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE&) {
    if (!r.on)
        return;
    const DWORD self = GetCurrentThreadId();
    r.mapCount[std::clamp(static_cast<int>(type) - 1, 0, 4)].fetch_add(1, std::memory_order_relaxed);
    if (r.thread && self != r.thread)
        r.mapOther.fetch_add(1, std::memory_order_relaxed);
    if (!r.mapCensus.load(std::memory_order_relaxed) || !resource)
        return;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dim);
    bool cb = false;
    UINT width = 0;
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d;
        static_cast<ID3D11Buffer*>(resource)->GetDesc(&d);
        cb = (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
        width = d.ByteWidth;
    }
    std::lock_guard lock(r.mapMutex);
    if (r.maps.size() < 400000)
        r.maps.push_back({resource, static_cast<int>(type), self, cb, width});
}

void on_update(ID3D11DeviceContext*, ID3D11Resource* resource, UINT, const D3D11_BOX* box, const void* data, UINT, UINT) {
    if (!r.on)
        return;
    r.updates.fetch_add(1, std::memory_order_relaxed);
    const DWORD self = GetCurrentThreadId();
    if (r.thread && self != r.thread)
        r.updatesOther.fetch_add(1, std::memory_order_relaxed);
    if (!r.mapCensus.load(std::memory_order_relaxed) || !resource || !data || r.updateLines >= 24)
        return;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return;
    D3D11_BUFFER_DESC d;
    static_cast<ID3D11Buffer*>(resource)->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER))
        return;
    // The game's own CPU data, handed to d3d11 (its memory, not a mapped pointer): scanned as it is.
    const UINT bytes = box ? box->right - box->left : d.ByteWidth;
    const std::vector<pm::Hit> hits = pm::scan_rows(static_cast<const float*>(data), std::min<UINT>(bytes, 65536) / 16);
    std::string line;
    for (size_t i = 0; i < hits.size() && i < 6; ++i)
        line += " | row " + std::to_string(hits[i].row) + " " + pm::describe(hits[i].shape);
    ++r.updateLines;
    simqvfr::logf("scs dlss probe: UpdateSubresource of a %u-byte constant buffer (%u bytes at %u, thread %lu%s): %zu "
                  "matrices%s",
                  d.ByteWidth, bytes, box ? box->left : 0, static_cast<unsigned long>(self),
                  self == r.thread ? ", the render thread" : "", hits.size(), line.c_str());
}

void on_execute(ID3D11DeviceContext*, ID3D11CommandList*) {
    if (r.on)
        r.lists.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

// ---- The API ----

void dlss_probe_wanted(bool on, bool nudge) {
    wantedOn.store(on, std::memory_order_release);
    nudgeWanted = on && nudge;
    if (on)
        simqvfr::logf("scs dlss probe: wanted ([experiment] scs_dlss_probe=1, log only; nudge test %s)",
                      nudgeWanted ? "ON (scs_dlss_probe_nudge=1): 60 s into driving" : "off");
}

bool dlss_probe_on() { return wantedOn.load(std::memory_order_acquire); }

uint32_t dlss_probe_entries() {
    if (!dlss_probe_on())
        return 0;
    return (1u << ch::kDrawIndexed) | (1u << ch::kDrawIndexedInstanced) | (1u << ch::kDraw) | (1u << ch::kDrawInstanced) |
           (1u << ch::kMap) | (1u << ch::kUpdateSubresource) | (1u << ch::kExecuteCommandList) |
           (1u << ch::kOMSetRenderTargets) | (1u << ch::kOMSetRenderTargetsAndUavs);
}

void dlss_probe_observers(ch::Observers& o) {
    if (!dlss_probe_on())
        return;
    if (!o.map)
        o.map = &on_map;
    if (!o.update)
        o.update = &on_update;
    if (!o.execute)
        o.execute = &on_execute;
}

void dlss_probe_start(ID3D11Device* device) {
    if (!dlss_probe_on() || !device || r.on)
        return;
    r.device = device;
    ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    if (FAILED(context.As(&r.context))) {
        simqvfr::log_line("scs dlss probe: no ID3D11DeviceContext1: off");
        r.device.Reset();
        return;
    }
    r.thread = 0;
    r.tracker = PassTracker{};
    r.seenEnds = r.ends.load();
    r.frame = r.stereoFrames = 0;
    r.firstStereo = -1;
    r.earlyLeft = kEarlyFrames;
    r.detailedCount = 0;
    r.detailed = r.detailedNext = r.census = r.depthTime = false;
    r.nextDetail = 0;
    r.pool.reserve(kPoolMax);  // the copies' pointers stay put
    r.on = true;
    simqvfr::logf("scs dlss probe: on (log only): %d detailed frames from the first with two eye passes, then one every "
                  "%.0f s; a summary every %llu frames",
                  kEarlyFrames, kDetailEveryS, static_cast<unsigned long long>(kSummaryFrames));
}

void dlss_probe_stop() {
    if (!r.on)
        return;
    if (r.stereoFrames)
        summary();
    r.on = false;
    r.mapCensus.store(false);
    {
        std::lock_guard lock(r.mapMutex);
        r.maps.clear();
    }
    r.pool.clear();
    r.reports.clear();
    r.lastRanges.clear();
    r.writes.forget();
    r.texIds.clear();
    for (auto& pass : r.slots)
        for (auto& stage : pass)
            for (SlotStat& s : stage)
                s = SlotStat{};
    r.passDepth[0].Reset();
    r.passDepth[1].Reset();
    r.depthCopy.Reset();
    r.disjoint.Reset();
    for (auto& pair : r.stamps)
        for (auto& s : pair)
            s.Reset();
    r.disjointOpen = r.queryPending = false;
    r.taaPs = 0;
    r.context.Reset();
    r.device.Reset();
    r.thread = 0;
    simqvfr::log_line("scs dlss probe: stopped at the session's end");
}

void dlss_probe_targets(UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (!r.on)
        return;
    const DWORD self = GetCurrentThreadId();
    if (r.thread && self != r.thread) {
        ++r.otherThreadBinds;
        return;
    }
    PassTracker::Bind b;
    b.depth = dsv != nullptr;
    for (UINT i = 0; i < count && rtvs; ++i)
        b.targets += rtvs[i] ? 1 : 0;
    ID3D11Resource* rt0 = count && rtvs && rtvs[0] ? resource_of(rtvs[0]) : nullptr;
    D3D11_TEXTURE2D_DESC d0{};
    if (tex_desc(rt0, d0)) {
        b.width = d0.Width;
        b.height = d0.Height;
    }
    b.first = count && rtvs ? rtvs[0] : nullptr;
    if (!r.thread) {
        if (!PassTracker::gbuffer_shape(b))
            return;
        r.thread = self;
        r.seenEnds = r.ends.load(std::memory_order_acquire);
        simqvfr::logf("scs dlss probe: following thread %lu (its first G-buffer bind, %ux%u)", static_cast<unsigned long>(self),
                      b.width, b.height);
    }
    const double t = now_s();
    take_frame_end(t);
    const int before = r.tracker.segment();
    r.tracker.bind(b, t);
    const int after = r.tracker.segment();
    if (after != before) {
        pass_closed(before);
        if (after >= 0 && after <= 1)
            pass_opened(after, count, rtvs, dsv);
    }
    r.rtvCount = std::min<UINT>(rtvs ? count : 0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        r.rtv[i] = i < r.rtvCount ? rtvs[i] : nullptr;
    r.rt0 = rt0;
    r.rt0Desc = d0;
    r.dsv = dsv;
    r.depthBound = dsv != nullptr;
    // Targets bound with a depth (geometry passes) count as written now (no shader of a full-screen draw): a history
    // read is one of what a full-screen draw wrote in an earlier frame and nothing bound since.
    if (dsv && after >= 0)
        for (UINT i = 0; i < r.rtvCount; ++i)
            if (r.rtv[i])
                r.writes.wrote(resource_of(r.rtv[i]), r.frame, 0, 0);
}

void dlss_probe_draw(ch::Entry entry, UINT count, UINT instances) {
    if (!r.on || !r.thread || GetCurrentThreadId() != r.thread)
        return;
    const int segment = r.tracker.segment();
    ++r.drawInFrame;
    const bool indexed = entry == ch::kDrawIndexed || entry == ch::kDrawIndexedInstanced ||
                         entry == ch::kDrawIndexedInstancedIndirect;
    const bool fullScreen = (entry == ch::kDraw || entry == ch::kDrawInstanced) && count <= 6 && instances <= 1;
    if (segment == 0 || segment == 1) {
        ++r.drawInPass;
        // The eye's scene before post: the last full-size HDR colour target its geometry (indexed draws: the forward
        // pass, transparents) drew into, not whatever its last full-screen draw wrote (a motion or depth target).
        const DXGI_FORMAT f = r.rt0Desc.Format;
        const bool hdr = f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT ||
                         f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS;
        if (r.rt0 && indexed && hdr && full_size(r.rt0Desc)) {
            r.lastRt[segment] = r.rt0;
            r.lastRtDesc[segment] = r.rt0Desc;
        }
        const bool scene = indexed && r.depthBound && full_size(r.rt0Desc);
        if (scene && !r.trackedThisPass && r.drawInPass >= kTrackDraw) {  // the jitter, every frame
            r.trackedThisPass = true;
            if (Copy* c = copy_bound(0, 0, Copy::track, kTrackBytes)) {
                c->segment = segment;
                c->draw = r.drawInPass;
            }
        }
        if (r.census)
            census_draw(segment, indexed, count);
    }
    if (fullScreen && segment >= 0)
        full_screen_draw(segment, entry, count);
}

void dlss_probe_command_list() {
    if (r.on)
        r.lists.fetch_add(1, std::memory_order_relaxed);
}

void dlss_probe_frame_end() {
    if (r.on)
        r.ends.fetch_add(1, std::memory_order_release);
}

void dlss_probe_space(XrSpace space, int type) {
    if (!dlss_probe_on())
        return;
    std::lock_guard lock(xr.mutex);
    xr.spaces[space] = type;
}

void dlss_probe_located(const XrViewLocateInfo* info, XrView* views, uint32_t count, int spaceType) {
    if (!dlss_probe_on() || !info || !views || count < 2)
        return;
    std::lock_guard lock(xr.mutex);
    if (!spaceType) {
        const auto it = xr.spaces.find(info->space);
        spaceType = it == xr.spaces.end() ? 0 : it->second;
    }
    const int si = space_index(spaceType);
    ++xr.locates;
    ++xr.bySpace[si];
    if (!xr.spaceSeen[si]) {
        xr.spaceSeen[si] = true;
        simqvfr::logf("scs dlss probe: the game locates its views in a %s space (first seen at locate %llu)", space_name(si),
                      static_cast<unsigned long long>(xr.locates));
    }
    if (info->displayTime != xr.lastTime || !xr.seq) {  // a new frame's views
        xr.lastTime = info->displayTime;
        Locate& l = xr.ring[++xr.seq % Xr::kRing];
        l = Locate{};
        l.seq = xr.seq;
        l.time = info->displayTime;
        for (int e = 0; e < 2; ++e) {
            l.tan[e][0] = std::tan(views[e].fov.angleLeft);
            l.tan[e][1] = std::tan(views[e].fov.angleRight);
            l.tan[e][2] = std::tan(views[e].fov.angleDown);
            l.tan[e][3] = std::tan(views[e].fov.angleUp);
        }
        int state = nudgeState.load();
        if (state == 1) {
            nudgeState.store(2);
            state = 2;
            xr.nudgeLeft = kNudgeFrames;
            xr.nudgeLfsr = 0;
            simqvfr::logf("scs dlss probe: nudge test: started at locate seq %llu", static_cast<unsigned long long>(xr.seq));
        }
        if (state == 2) {
            l.sign = pm::nudge_sign(xr.nudgeLfsr);
            l.axis = kNudgeFrames - xr.nudgeLeft < kNudgeFrames / 2 ? 0 : 1;  // x alone, then y alone
            if (--xr.nudgeLeft <= 0) {
                nudgeState.store(3);
                simqvfr::logf("scs dlss probe: nudge test: its %d frames located (last seq %llu)", kNudgeFrames,
                              static_cast<unsigned long long>(xr.seq));
            }
        }
        bool changed = false;
        for (int e = 0; e < 2; ++e)
            for (int i = 0; i < 4; ++i)
                changed = changed || std::fabs(l.tan[e][i] - xr.loggedFov[e][i]) > 1e-5f;
        if (changed && xr.fovLines < 12) {
            ++xr.fovLines;
            std::memcpy(xr.loggedFov, l.tan, sizeof(xr.loggedFov));
            simqvfr::logf("scs dlss probe: located FOV (tangents l/r/d/u) view 0 %s, view 1 %s (seq %llu, %s space)",
                          fov_line(l.tan[0]).c_str(), fov_line(l.tan[1]).c_str(), static_cast<unsigned long long>(l.seq),
                          space_name(si));
        }
        latestSeq.store(xr.seq, std::memory_order_release);
    }
    Locate& l = xr.ring[xr.seq % Xr::kRing];
    const uint32_t size = eyeSize.load(std::memory_order_relaxed);
    const double w = size >> 16 ? size >> 16 : 2048, h = size & 0xffff ? size & 0xffff : 2048;
    for (int e = 0; e < 2; ++e) {
        float* t = l.nudged[e];
        std::memcpy(t, l.tan[e], sizeof(l.tan[e]));
        if (!l.sign)
            continue;
        const double dx = l.axis == 0 ? 0.5 * (static_cast<double>(t[1]) - t[0]) / w * l.sign : 0.0;
        const double dy = l.axis == 1 ? 0.5 * (static_cast<double>(t[3]) - t[2]) / h * l.sign : 0.0;
        t[0] = static_cast<float>(t[0] + dx);
        t[1] = static_cast<float>(t[1] + dx);
        t[2] = static_cast<float>(t[2] + dy);
        t[3] = static_cast<float>(t[3] + dy);
        views[e].fov.angleLeft = std::atan(t[0]);
        views[e].fov.angleRight = std::atan(t[1]);
        views[e].fov.angleDown = std::atan(t[2]);
        views[e].fov.angleUp = std::atan(t[3]);
        // As the game will read them back (the angles' own rounding).
        t[0] = std::tan(views[e].fov.angleLeft);
        t[1] = std::tan(views[e].fov.angleRight);
        t[2] = std::tan(views[e].fov.angleDown);
        t[3] = std::tan(views[e].fov.angleUp);
    }
}

void dlss_probe_submitted(const XrFrameEndInfo* info) {
    if (!dlss_probe_on() || !info)
        return;
    const XrCompositionLayerProjection* proj = nullptr;
    for (uint32_t i = 0; i < info->layerCount && info->layers; ++i)
        if (info->layers[i] && info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            proj = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
            break;
        }
    std::lock_guard lock(xr.mutex);
    ++xr.submits;
    if (!proj || !proj->views || proj->viewCount < 1)
        return;
    const auto it = xr.spaces.find(proj->space);
    const int si = space_index(it == xr.spaces.end() ? 0 : it->second);
    ++xr.subBySpace[si];
    // The submitted FOV against the last few located (as located and as nudged).
    int real = 0, nudged = 0;
    bool during = false;
    for (uint32_t v = 0; v < proj->viewCount && v < 2; ++v) {
        const XrFovf& f = proj->views[v].fov;
        const float t[4] = {std::tan(f.angleLeft), std::tan(f.angleRight), std::tan(f.angleDown), std::tan(f.angleUp)};
        bool isReal = false, isNudged = false;
        for (uint64_t back = 0; back < 4 && back < xr.seq; ++back) {
            const Locate& l = xr.ring[(xr.seq - back) % Xr::kRing];
            float dr = 0, dn = 0;
            for (int i = 0; i < 4; ++i) {
                dr = std::max(dr, std::fabs(t[i] - l.tan[v][i]));
                dn = std::max(dn, std::fabs(t[i] - l.nudged[v][i]));
            }
            if (l.sign && dn < 1e-6f) {
                isNudged = true;
                during = true;
            } else if (dr < 1e-6f) {
                isReal = true;
            }
            if (l.sign)
                during = true;
        }
        real += isReal && !isNudged ? 1 : 0;
        nudged += isNudged ? 1 : 0;
    }
    if (nudged)
        ++xr.fovNudged;
    else if (real)
        ++xr.fovReal;
    else
        ++xr.fovOther;
    if (during && nudged)
        ++xr.fovNudgedDuring;
    // The submission's shape: logged when it changes.
    uint64_t sig = fnv(&si, sizeof(si), proj->viewCount);
    for (uint32_t v = 0; v < proj->viewCount && v < 4; ++v)
        sig = fnv(&proj->views[v].subImage.imageRect, sizeof(XrRect2Di), sig);
    if (sig != xr.subSig && xr.subLines < 16) {
        xr.subSig = sig;
        ++xr.subLines;
        const uint32_t size = eyeSize.load(std::memory_order_relaxed);
        std::string views;
        for (uint32_t v = 0; v < proj->viewCount && v < 4; ++v) {
            const XrRect2Di& rect = proj->views[v].subImage.imageRect;
            char b[200];
            std::snprintf(b, sizeof(b), " | view %u: %dx%d at %d,%d of swapchain %p array %u, FOV %.4f/%.4f/%.4f/%.4f (angles)", v,
                          rect.extent.width, rect.extent.height, rect.offset.x, rect.offset.y,
                          static_cast<void*>(proj->views[v].subImage.swapchain), proj->views[v].subImage.imageArrayIndex,
                          proj->views[v].fov.angleLeft, proj->views[v].fov.angleRight, proj->views[v].fov.angleDown,
                          proj->views[v].fov.angleUp);
            views += b;
        }
        const XrRect2Di& r0 = proj->views[0].subImage.imageRect;
        const double scaling = r0.extent.width > 0 && (size >> 16) ? 100.0 * (size >> 16) / r0.extent.width : 0;
        simqvfr::logf("scs dlss probe: submitted: a projection layer in a %s space, %u views, layer flags 0x%llx; the eye "
                      "targets %ux%u against view 0's image rectangle: Scaling %.0f%%%s",
                      space_name(si), proj->viewCount, static_cast<unsigned long long>(proj->layerFlags), size >> 16,
                      size & 0xffff, scaling, views.c_str());
    }
}

void dlss_probe_shader(bool pixel, const void* code, size_t size, ID3D11DeviceChild* shader) {
    if (!dlss_probe_on() || !code || size < 20 || !shader)
        return;
    uint32_t words[2];
    std::memcpy(words, static_cast<const uint8_t*>(code) + 4, sizeof(words));
    const uint64_t id = static_cast<uint64_t>(words[0]) << 32 | words[1];
    shader->SetPrivateData(kProbeIdGuid, sizeof(id), &id);
    ComPtr<ID3D11ShaderReflection> rf;
    std::lock_guard lock(refl.mutex);
    ++refl.shaders;
    if (FAILED(D3DReflect(code, size, IID_PPV_ARGS(&rf)))) {
        ++refl.failed;
        return;
    }
    ++refl.reflected;
    D3D11_SHADER_DESC desc{};
    if (FAILED(rf->GetDesc(&desc)))
        return;
    const char* kind = pixel ? "PS" : "VS";
    std::string layout;
    bool named = false;
    for (UINT i = 0; i < desc.ConstantBuffers; ++i) {
        ID3D11ShaderReflectionConstantBuffer* cb = rf->GetConstantBufferByIndex(i);
        D3D11_SHADER_BUFFER_DESC cd{};
        if (!cb || FAILED(cb->GetDesc(&cd)) || cd.Type != D3D_CT_CBUFFER)
            continue;
        D3D11_SHADER_INPUT_BIND_DESC bind{};
        const UINT slot = cd.Name && SUCCEEDED(rf->GetResourceBindingDescByName(cd.Name, &bind)) ? bind.BindPoint : 99;
        char head[160];
        std::snprintf(head, sizeof(head), "b%u '%s' %u B:", slot, cd.Name ? cd.Name : "", cd.Size);
        std::string vars;
        for (UINT v = 0; v < cd.Variables; ++v) {
            ID3D11ShaderReflectionVariable* var = cb->GetVariableByIndex(v);
            D3D11_SHADER_VARIABLE_DESC vd{};
            if (!var || FAILED(var->GetDesc(&vd)))
                continue;
            D3D11_SHADER_TYPE_DESC td{};
            if (ID3D11ShaderReflectionType* type = var->GetType())
                type->GetDesc(&td);
            const std::string name = vd.Name ? vd.Name : "";
            named = named || !name.empty();
            if (v < 40) {
                char b[160];
                std::snprintf(b, sizeof(b), " %s@%u(%u%s)", name.c_str(), vd.StartOffset, vd.Size,
                              td.Rows > 1 || td.Columns > 1 ? (td.Rows == 4 && td.Columns == 4 ? " 4x4" : td.Rows > 1 ? " mat" : "") : "");
                vars += b;
            }
            if (camera_word(name)) {
                const std::string key = std::string(cd.Name ? cd.Name : "") + "/" + name + "@" + std::to_string(vd.StartOffset);
                if (refl.keywordVars.insert(key).second && refl.keywordLines < 160) {
                    ++refl.keywordLines;
                    simqvfr::logf("scs dlss probe: reflection: %s %016llx b%u '%s': '%s' at byte %u, %u B (%ux%u%s)", kind,
                                  static_cast<unsigned long long>(id), slot, cd.Name ? cd.Name : "", name.c_str(),
                                  vd.StartOffset, vd.Size, td.Rows, td.Columns,
                                  vd.uFlags & D3D_SVF_USED ? ", read by the shader" : ", not read");
                }
            }
        }
        if (cd.Variables > 40)
            vars += " ...";
        layout += head + vars + "; ";
    }
    if (desc.ConstantBuffers)
        ++refl.withCbs;
    if (named)
        ++refl.named;
    if (!layout.empty()) {
        const uint64_t h = fnv(layout.data(), layout.size());
        if (refl.layouts.insert(h).second && refl.layoutLines < 48) {
            ++refl.layoutLines;
            simqvfr::logf("scs dlss probe: reflection: a new constant-buffer layout, %s %016llx: %s", kind,
                          static_cast<unsigned long long>(id), layout.c_str());
        }
    }
    if (pixel) {
        std::string textures;
        for (UINT i = 0; i < desc.BoundResources; ++i) {
            D3D11_SHADER_INPUT_BIND_DESC bd{};
            if (FAILED(rf->GetResourceBindingDesc(i, &bd)) || bd.Type != D3D_SIT_TEXTURE)
                continue;
            textures += " t" + std::to_string(bd.BindPoint) + ":" + (bd.Name ? bd.Name : "?");
        }
        if (!textures.empty() && refl.textures.size() < 20000)
            refl.textures[id] = textures;
    }
}

}  // namespace scs
