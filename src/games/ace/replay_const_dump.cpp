// ACE's pass constants (renderPassData, root 1 of its scene root signature) by ACE version, and what reads them raw.
//
// The rows: ACE 0.10 moved every renderPassData row from 72 on (aceport-diag2 run G, against the 0.9
// dump of session-20261202-082920): 0.9's 72-90 by +14 (the viewport 84 -> 98, jitter 85 -> 99, the bindless map
// indices 72-78 -> 86-92), its right-eye block 91-112 by +15 (projectionRight 95 -> 110 ... eyeHalfWidthPixels 112 ->
// 127). Rows 0-38 kept their places. The layout is 0.10's when ACE's single pass stereo is its video setting
// (stereo_flag.h). Every shader that names these rows takes them from pass_rows_macros.
//
// pass_constants (a fingerprint, fingerprint_gate.h): the first stereo scene list's constants read back and checked
// against the layout in use (the current projections' w rows (0,0,-1,0), the stereo row's singlePassStereoPS 1 and
// eyeHalfWidthPixels the viewport row's width). A mismatch (an ACE update that moved them again)
// closes the gate: the API path off, as without Sim-QVFR, instead of drawing with wrong rows.
//
// [experiment] replay_const_dump=N (a diagnostic): ACE's root-1 constants as ACE gave them, 4096 bytes (256 rows), from
// one stereo scene list and one per-eye list a dump frame, logged row by row a few frames later; N dump frames, the
// first at replay_const_dump_first (default 3600), then every 900. Rows shaped like a projection's w row are flagged.
// Also the first two stereo scene vertex shaders' containers saved and their parts listed (const_dump_note_vs).
#include "replay_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <utility>

#include <d3dcompiler.h>

#include "../../log.h"
#include "fingerprint_gate.h"
#include "index_remap.h"
#include "stereo_flag.h"

namespace simqvfr::replay_detail {
namespace {

constexpr PassRows kRows09{"0.9", 84, 85, 90, 112, 73, 75, 76, 91, 99, 95, 103, 107};
// 0.10's rows from its shaders' reflection (renderPassData): globalMaterialMipBias at 105.x.
constexpr UINT kNoRow = 0xffff;
constexpr PassRows kRows010{"0.10", 98, 99, 105, 127, 87, 89, 90, 106, 114, 110, 118, 122};

constexpr UINT kRows = 256;
constexpr UINT kBytes = kRows * 16;
constexpr int kDumpSlots = 32;           // dump frames x (stereo, per-eye) x the four kinds below
constexpr int kCheckSlot = kDumpSlots;   // pass_constants: the first stereo scene list's
constexpr int kSlots = kDumpSlots + 1;
constexpr uint64_t kCheckFirst = 300, kCheckEvery = 300;
constexpr int kCheckTries = 3;

constexpr char kRawShader[] = R"(
cbuffer Source : register(b0) { float4 src[256]; };
RWByteAddressBuffer dst : register(u0);
[numthreads(64, 1, 1)] void main(uint i : SV_DispatchThreadID) {
    if (i < 256) dst.Store4(i * 16, asuint(src[i]));
}
)";

struct ConstDump {
    std::atomic<uint32_t> count{0};  // dump frames asked for (replay_const_dump)
    uint64_t first = 3600;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> raw, read;
    const uint8_t* mapped = nullptr;
    // per slot: the frame recorded at + 1 (0 free), what it was
    std::atomic<uint64_t> at[kSlots] = {};
    bool stereo[kSlots] = {};
    int kind[kSlots] = {};  // kKinds below
    UINT64 va[kSlots] = {};
    std::atomic<int> next{0};
    // pass_constants: sampled from the replays' frame kCheckFirst on, again kCheckEvery frames later while a sample
    // doesn't match, judged FAILED only when kCheckTries samples in a row don't (a list at a scene change, the first
    // frames' constants: not enough on its own).
    std::atomic<bool> checkPending{false}, checkDone{false};
    std::atomic<uint64_t> checkNext{0};
    int checkMisses = 0;
    // per dump frame, kind and stereo / per-eye: taken yet
    std::atomic<uint64_t> takenFrame[8][2] = {};
    std::atomic<int> vsSaved{0};
} dump;

// The game's bytecode copied out (a bad pointer: false), in a function of its own: __try can't sit beside objects that
// unwind.
bool copy_bytes(const void* from, size_t size, char* to) {
    __try {
        std::memcpy(to, from, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool dump_frame(uint64_t frame) {
    const uint32_t n = dump.count.load(std::memory_order_relaxed);
    return n && frame >= dump.first && (frame - dump.first) % 900 == 0 && (frame - dump.first) / 900 < n;
}

// The raw copy of `va` into `slot`, then to readback (the patch root signature set; patchPso set again after).
void record_slot(List* l, D3D12_GPU_VIRTUAL_ADDRESS va, int slot, bool stereo, uint64_t frame, int kind = 0) {
    l->SetPipelineState(dump.pso.Get());
    l->SetComputeRootConstantBufferView(0, va);
    l->SetComputeRootUnorderedAccessView(2, dump.raw->GetGPUVirtualAddress() + UINT64(slot) * kBytes);
    l->Dispatch(kRows / 64, 1, 1);
    barrier(l, dump.raw.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(dump.read.Get(), UINT64(slot) * kBytes, dump.raw.Get(), UINT64(slot) * kBytes, kBytes);
    barrier(l, dump.raw.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    l->SetPipelineState(focus.patchPso.Get());
    dump.stereo[slot] = stereo;
    dump.kind[slot] = kind;
    dump.va[slot] = va;
    dump.at[slot].store(frame + 1);
}

bool w_row(const float* f, UINT r) {
    const float* v = f + r * 4;
    return v[0] == 0 && v[1] == 0 && v[2] == -1 && v[3] == 0;
}

// pass_constants: a stereo scene list's rows against the layout in use. Empty: they match.
std::string mismatch(const float* f, const PassRows& rows) {
    std::string why;
    char text[160];
    // The current projections only (projection, projectionUnjittered, each eye): the previous frame's (left 24/28, right
    // rightPrev) hold an identity before ACE's first frame of a scene (row 24 0,0,0,1 at the first
    // list, a false failure).
    for (const UINT r : {16u, 20u, rows.rightProj + 3, rows.rightUnjit + 3})
        if (!w_row(f, r)) {
            const float* v = f + r * 4;
            std::snprintf(text, sizeof(text), "row %u (a projection's w) is %g,%g,%g,%g, not 0,0,-1,0; ", r, v[0], v[1], v[2],
                          v[3]);
            why += text;
        }
    // ACE's own rows against each other (the live periphery changes the eye's viewports, not ACE's constants): the
    // stereo row's singlePassStereoPS 1 and eyeHalfWidthPixels the viewport row's width, a viewport of some size.
    uint32_t sps = 0;
    std::memcpy(&sps, f + rows.half * 4, 4);
    const float halfW = f[rows.half * 4 + 2];
    const float* vp = f + rows.viewport * 4;
    if (sps != 1 || !(vp[2] >= 16 && vp[3] >= 16) || std::fabs(halfW - vp[2]) > 1) {
        std::snprintf(text, sizeof(text), "row %u (singlePassStereoPS, eyeHalfWidthPixels) is %u, %g and row %u (the viewport) "
                      "%g,%g,%g,%g: not 1 and the viewport's width; ", rows.half, sps, halfW, rows.viewport, vp[0], vp[1], vp[2], vp[3]);
        why += text;
    }
    return why;
}

// Once, from the first pass_constants sample: the bindless map rows as uints (the screen-space shadow's index is
// R_MAPS + 1 .x by 0.9's reflection; screen_shadow.h) and rows 56-71 as read (0.9's screenSpaceShadowEnabled is 62.x;
// 0.10's row not confirmed), so a run's log shows both.
void log_map_rows(const float* f, const PassRows& rows) {
    uint32_t u[8];
    std::memcpy(u, f + rows.maps * 4, sizeof(u));
    logf(
        "replay rows: the first stereo scene list's map indices (ACE %s): row %u = %u,%u,%u,%u; row %u = %u,%u,%u,%u "
        "(screenSpaceShadowMapIndex expected at %u.x)",
        rows.name, rows.maps, u[0], u[1], u[2], u[3], rows.maps + 1, u[4], u[5], u[6], u[7], rows.maps + 1);
    // The fields kPatchShader's index pairs look at: an index of -1 (a map ACE has off) is left alone (index_remap.h).
    const std::pair<UINT, int> fields[] = {
        {0u, 0},        {rows.half, 1},     {rows.maps, 0},     {rows.maps, 1},     {rows.maps, 2},
        {rows.maps, 3}, {rows.maps + 1, 0}, {rows.maps + 1, 1}, {rows.maps + 1, 2}, {rows.maps + 1, 3}};
    for (const auto& [row, c] : fields) {
        uint32_t v;
        std::memcpy(&v, f + row * 4 + c, 4);
        if (v == kNoIndexPair)
            logf(
                "replay focus: constants: ACE's map index -1 at row %u.%c stays -1 in the focus copy (was rewritten "
                "to 0 before this fix)",
                row, "xyzw"[c]);
    }
    for (UINT r0 = 56; r0 < 72; r0 += 8) {
        std::string line;
        for (UINT r = r0; r < r0 + 8; ++r) {
            uint32_t v[4];
            std::memcpy(v, f + r * 4, sizeof(v));
            char cell[160];
            std::snprintf(cell, sizeof(cell), " %u:%g,%g,%g,%g (0x%x,0x%x,0x%x,0x%x)", r, f[r * 4], f[r * 4 + 1],
                          f[r * 4 + 2], f[r * 4 + 3], v[0], v[1], v[2], v[3]);
            line += cell;
        }
        logf("replay rows: the first stereo scene list's rows%s", line.c_str());
    }
}

}  // namespace

const PassRows& pass_rows() {
    static const PassRows& rows = ace_single_pass_stereo_is_setting() ? kRows010 : kRows09;
    return rows;
}

const D3D_SHADER_MACRO* pass_rows_macros() {
    struct Macros {
        std::string text[16];
        D3D_SHADER_MACRO list[17] = {};
    };
    static const Macros* macros = [] {
        auto* m = new Macros;
        const PassRows& r = pass_rows();
        const std::pair<const char*, UINT> rows[] = {{"R_VP", r.viewport},      {"R_JIT", r.jitter},       {"R_MIP", r.mipBias},
                                                     {"R_HALF", r.half},        {"R_ATMO", r.atmo},        {"R_SKY", r.sky},
                                                     {"R_MAPS", r.maps},        {"R_RVIEW", r.rightView},  {"R_RPVIEW", r.rightPrevView},
                                                     {"R_RPROJ", r.rightProj},  {"R_RUNJ", r.rightUnjit},  {"R_RPREV", r.rightPrev}};
        int n = 0;
        for (const auto& [name, row] : rows) {
            m->text[n] = std::to_string(row);
            m->list[n] = {name, m->text[n].c_str()};
            ++n;
        }
        m->text[n] = &r == &kRows010 ? "1" : "0";  // ACE 0.10 (the other passes' layouts: ACE_010; not by the mip bias row)
        m->list[n] = {"ACE_010", m->text[n].c_str()};
        ++n;
        m->list[n] = {nullptr, nullptr};
        logf("replay rows: ACE %s layout of its pass constants: viewport %u, jitter %u, half width %u, atmosphere %u, sky "
             "%u, map indices %u-%u, right eye view %u / previous %u, projection %u / unjittered %u / previous %u, mip "
             "bias %s",
             r.name, r.viewport, r.jitter, r.half, r.atmo, r.sky, r.maps, r.maps + 1, r.rightView, r.rightPrevView,
             r.rightProj, r.rightUnjit, r.rightPrev, r.mipBias == kNoRow ? "none (not confirmed)" : std::to_string(r.mipBias).c_str());
        return m;
    }();
    return macros->list;
}

void const_dump_setup(uint32_t count, uint64_t first) {
    if (!device || !focus.patchRoot)
        return;
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kRawShader, sizeof(kRawShader) - 1, "const-dump", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &code, &errors))) {
        logf("replay rows: the readback shader did not compile: %s",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = focus.patchRoot.Get();
    pso.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT}, readHeap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64{kSlots} * kBytes, 1, 1, 1,
                               DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC read = buffer;
    read.Flags = D3D12_RESOURCE_FLAG_NONE;
    void* mapped = nullptr;
    const D3D12_RANGE all{0, 0};
    if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&dump.pso))) ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               nullptr, IID_PPV_ARGS(&dump.raw))) ||
        FAILED(device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &read, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&dump.read))) ||
        FAILED(dump.read->Map(0, &all, &mapped)) || !mapped) {
        log_line("replay rows: the readback pipeline or buffers could not be made: pass_constants not checked, no dumps");
        dump.pso.Reset();
        return;
    }
    dump.mapped = static_cast<const uint8_t*>(mapped);
    dump.first = first;
    dump.count.store(count);
    if (count)
        logf("replay const dump: on: ACE's root-1 pass constants, %u bytes (%u rows) from one stereo and one per-eye list "
             "at frames %llu, then every 900, %u times",
             kBytes, kRows, static_cast<unsigned long long>(first), count);
}

// In the focus constants step (replay_focus.cpp), with the patch root signature and patchPso set: the first stereo
// list's root-1 constants (pass_constants), and on a dump frame the first stereo and per-eye list's, copied raw.
void const_dump_record(List* l, D3D12_GPU_VIRTUAL_ADDRESS va, bool stereo) {
    if (!dump.pso || !dump.mapped)
        return;
    const uint64_t frame = focus.frame.load(std::memory_order_relaxed);
    bool expected = false;
    if (stereo && !dump.checkDone.load(std::memory_order_relaxed) && frame >= std::max(kCheckFirst, dump.checkNext.load()) &&
        dump.checkPending.compare_exchange_strong(expected, true))
        record_slot(l, va, kCheckSlot, true, frame);
    const_dump_record_kind(l, va, stereo, 0);
}

// On a dump frame, the first list's (stereo, per-eye) constants of `kind` copied raw: 1 ACE's root 0 (frameData), 2 / 3
// our copies of root 1 / root 0 (after they are made: the constants buffer in its constant-buffer state).
void const_dump_record_kind(List* l, D3D12_GPU_VIRTUAL_ADDRESS va, bool stereo, int kind) {
    if (!dump.pso || !dump.mapped || kind < 0 || kind > 7)
        return;
    const uint64_t frame = focus.frame.load(std::memory_order_relaxed);
    if (!dump_frame(frame))
        return;
    std::atomic<uint64_t>& taken = dump.takenFrame[kind][stereo ? 0 : 1];
    uint64_t was = taken.load();
    if (was == frame + 1 || !taken.compare_exchange_strong(was, frame + 1))
        return;
    const int slot = dump.next.fetch_add(1);
    if (slot >= kDumpSlots)
        return;
    record_slot(l, va, slot, stereo, frame, kind);
}

// Each frame (the focus constants step): the check, and dumps recorded at least 8 frames ago logged.
void const_dump_poll() {
    if (!dump.mapped)
        return;
    const uint64_t frame = focus.frame.load(std::memory_order_relaxed);
    for (int k = 0; k < kSlots; ++k) {
        uint64_t at = dump.at[k].load();
        const uint64_t taken = at;
        if (!at || frame < at + 8 || !dump.at[k].compare_exchange_strong(at, 0))
            continue;
        at = taken;
        const float* f = reinterpret_cast<const float*>(dump.mapped + size_t(k) * kBytes);
        if (k == kCheckSlot) {
            const PassRows& rows = pass_rows();
            if (static bool said = false; !said) {
                said = true;
                log_map_rows(f, rows);
            }
            const std::string why = mismatch(f, rows);
            char text[220];
            std::snprintf(text, sizeof(text), "ACE %s layout: projection w rows 16/20 and %u/%u, stereo row %u, viewport %u (frame %llu, sample %d)",
                          rows.name, rows.rightProj + 3, rows.rightUnjit + 3, rows.half, rows.viewport,
                          static_cast<unsigned long long>(at - 1), dump.checkMisses + 1);
            if (why.empty() || ++dump.checkMisses >= kCheckTries) {
                dump.checkDone.store(true);
                ace_fingerprint_pass_constants(why.empty(), why.empty() ? std::string(text) : std::string(text) + ": " + why);
            } else {
                logf("ace fingerprint: pass_constants not matched yet (%s: %s): sampled again from frame %llu", text, why.c_str(),
                     static_cast<unsigned long long>(frame + kCheckEvery));
                dump.checkNext.store(frame + kCheckEvery);
            }
            dump.checkPending.store(false);
            continue;
        }
        std::string flagged;
        for (UINT r = 0; r < kRows; ++r) {
            const float* v = f + r * 4;
            if (v[0] == 0 && v[1] == 0 && std::fabs(v[2]) == 1 && v[3] == 0)
                flagged += " " + std::to_string(r) + (v[2] < 0 ? "(-1)" : "(+1)");
        }
        static const char* const kKinds[8] = {"ACE's root 1 (renderPassData)", "ACE's root 0 (frameData)",
                                              "OUR copy of root 1", "OUR copy of root 0",
                                              "ACE's deferredShadows root 5 (eye 0)", "ACE's normalReconstruction root 2",
                                              "OUR deferredShadows root 5 (eye 0)", "OUR normalReconstruction root 2"};
        static const char* const kTags[8] = {"", "frameData ", "ours ", "ours frameData ", "shadow ", "normals ",
                                             "ours shadow ", "ours normals "};
        const int kind = dump.kind[k];
        logf("replay const dump: frame %llu, %s list, %s at 0x%llx: projection-like w rows (0,0,+-1,0):%s",
             static_cast<unsigned long long>(at - 1), dump.stereo[k] ? "a stereo scene" : "a per-eye", kKinds[kind],
             static_cast<unsigned long long>(dump.va[k]), flagged.empty() ? " none" : flagged.c_str());
        for (UINT r0 = 0; r0 < kRows; r0 += 8) {
            std::string line;
            char cell[120];
            for (UINT r = r0; r < r0 + 8; ++r) {
                const float* v = f + r * 4;
                uint32_t u[4];
                std::memcpy(u, v, 16);
                // a value that reads as a small integer (an index) shown as one, else as a float
                const auto one = [&](int c) {
                    char b[32];
                    if (u[c] != 0 && u[c] < 0x00800000u)
                        std::snprintf(b, sizeof(b), "#%u", u[c]);
                    else
                        std::snprintf(b, sizeof(b), "%.6g", v[c]);
                    return std::string(b);
                };
                std::snprintf(cell, sizeof(cell), " %u:%s,%s,%s,%s", r, one(0).c_str(), one(1).c_str(), one(2).c_str(),
                              one(3).c_str());
                line += cell;
            }
            logf("replay const dump:   %s%s rows%s", kTags[kind], dump.stereo[k] ? "stereo" : "per-eye", line.c_str());
        }
    }
}

// A stereo scene vertex shader (SV_InstanceID and SV_ViewportArrayIndex, replay_probe.cpp note_tyre_pso), while the
// dumps are on: the first two saved to logs\replay\stereo-vs-N.bin and their container's parts listed.
void const_dump_note_vs(const D3D12_SHADER_BYTECODE& vs) {
    if (!dump.count.load(std::memory_order_relaxed) || !vs.pShaderBytecode || vs.BytecodeLength < 32)
        return;
    const int n = dump.vsSaved.fetch_add(1);
    if (n >= 2)
        return;
    std::string parts;
    std::string bytes(vs.BytecodeLength, '\0');
    if (!copy_bytes(vs.pShaderBytecode, vs.BytecodeLength, bytes.data()))
        bytes.clear();
    if (bytes.size() >= 32 && std::memcmp(bytes.data(), "DXBC", 4) == 0) {
        uint32_t count = 0;
        std::memcpy(&count, bytes.data() + 28, 4);
        for (uint32_t i = 0; i < count && i < 32 && 32 + i * 4 + 4 <= bytes.size(); ++i) {
            uint32_t off = 0, size = 0;
            std::memcpy(&off, bytes.data() + 32 + i * 4, 4);
            if (off + 8 > bytes.size())
                break;
            std::memcpy(&size, bytes.data() + off + 4, 4);
            parts += " " + bytes.substr(off, 4) + ":" + std::to_string(size);
        }
    }
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"replay";
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path file = dir / (L"stereo-vs-" + std::to_wstring(n) + L".bin");
    std::ofstream(file, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    logf("replay const dump: stereo scene vertex shader %d: %zu bytes, container parts:%s; saved to %s", n, bytes.size(),
         parts.empty() ? " (not a DXBC container)" : parts.c_str(), file.string().c_str());
}

// ---- [experiment] replay_shader_capture=1 (a diagnostic): every distinct shader ACE makes a pipeline with saved to
// logs\replay\shaders\<fnv32>.bin, and each pipeline's stages logged ("replay shaders: pso P vs H"), so a pass the
// census names by its pipeline can be read offline (dxc -dumpbin).
namespace {
std::atomic<bool> captureOn{false};
SRWLOCK captureLock = SRWLOCK_INIT;
std::unordered_set<uint32_t> captured;  // under captureLock
}  // namespace

bool shader_capture_on() { return captureOn.load(std::memory_order_relaxed); }

void shader_capture_note(ID3D12PipelineState* pso, const char* stage, const D3D12_SHADER_BYTECODE& bc) {
    if (!captureOn.load(std::memory_order_relaxed) || !pso || !bc.pShaderBytecode || bc.BytecodeLength < 32 ||
        bc.BytecodeLength > (16u << 20))
        return;
    std::string bytes(bc.BytecodeLength, '\0');
    if (!copy_bytes(bc.pShaderBytecode, bc.BytecodeLength, bytes.data()))
        return;
    uint32_t h = 2166136261u;
    for (const char c : bytes)
        h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
    AcquireSRWLockExclusive(&captureLock);
    const bool fresh = captured.insert(h).second;
    ReleaseSRWLockExclusive(&captureLock);
    char name[16];
    std::snprintf(name, sizeof(name), "%08x", h);
    if (fresh) {
        std::error_code ec;
        const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"replay" / L"shaders";
        std::filesystem::create_directories(dir, ec);
        std::ofstream(dir / (std::string(name) + ".bin"), std::ios::binary)
            .write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    logd("replay shaders: pso %p %s %s (%zu B%s)", static_cast<void*>(pso), stage, name, bytes.size(), fresh ? ", saved" : "");
}

}  // namespace simqvfr::replay_detail

namespace simqvfr {
void replay_shader_capture_enable() {
    replay_detail::captureOn.store(true);
    log_line("replay shaders: capture on: every pipeline's shaders saved to logs\\replay\\shaders (replay_shader_capture=1)");
}
}  // namespace simqvfr
