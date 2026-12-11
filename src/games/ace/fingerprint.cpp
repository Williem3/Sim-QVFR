// fingerprint_gate.h: the gate at run time. fingerprint.h holds what is compared (pure); here, where the facts come from
// (the exe, the stereo flag scan, ACE's root signatures as it makes them), the log, and a failure remembered per exe.
#include "fingerprint_gate.h"

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../dev_build.h"
#include "../../engine/code_patch.h"
#include "../../log.h"
#include "../../module_path.h"
#include "../qvfr_off.h"
#include "fingerprint.h"
#include "game.h"
#include "stereo_flag.h"

extern "C" size_t simqvfr_slot_CreateRootSignature(void);

namespace simqvfr {
namespace {

using Microsoft::WRL::ComPtr;
using ace_fp::Gate;
using ace_fp::RootLayout;

// 0 pending (not every fingerprint known yet: nothing recorded or bound), 1 open, 2 closed.
std::atomic<int> gateState{0};
std::atomic<bool> noticeDue{false};
SRWLOCK lock = SRWLOCK_INIT;  // everything below
Gate gate;
bool verified = false;  // a build Sim-QVFR was tested on
bool testing = false;   // offline tests, or a verified build run as unverified: no failure remembered
int forced = -1;        // [experiment] ace_fingerprint_fail
bool hotkey = false;    // [experiment] ace_fingerprint_hotkey=1 (development builds): Ctrl+Alt+Shift+X fails pass_layout
bool hotkeyDown = false;
// [experiment] ace_fingerprint_fail_after_s=N (a test, development builds): pass_layout fails N seconds after the gate
// opened, with no key to press (a headset run where the keyboard doesn't reach the game).
ULONGLONG failAfterMs = 0, openedAt = 0;
std::string exeSha;
std::unordered_map<ID3D12RootSignature*, RootLayout> layouts;  // every root signature made since the hook
size_t rootsSeen = 0, candidates = 0;
std::string candidateMismatch;  // the last scene candidate's difference (when none matched)
struct PassChecked {
    ID3D12RootSignature* root;
    int kind;
    bool ok;
};
std::vector<PassChecked> passesChecked;
bool passLayoutLogged[32] = {};
// The root signatures that matched the scene layout (lock-free reads: SetGraphicsRootDescriptorTable(18) asks).
constexpr int kSceneRoots = 8;
std::atomic<ID3D12RootSignature*> sceneRoots[kSceneRoots] = {};

using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
CreateRootFn createRootOriginal = nullptr;
using DeserializerFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
DeserializerFn deserializer = nullptr;
bool hooked = false;

constexpr uint64_t kSceneWaitFrames = 900;  // frames after the replay's start the scene root signature must be seen in

std::wstring remembered_path() {
    return (std::filesystem::path(module_folder(reinterpret_cast<const void*>(&remembered_path))) / L"ace-fingerprints.ini")
        .wstring();
}

// Under lock. The gate's state again after a change, the log lines that go with it.
void settle() {
    const int before = gateState.load();
    const int now = gate.closed() ? 2 : gate.open() ? 1 : 0;
    if (now == before)
        return;
    gateState.store(now);
    if (now == 1)
        openedAt = GetTickCount64();
    if (now == 1)
        logf("ace fingerprint: all OK (%s build): the API path runs", verified ? "verified" : "unverified");
    if (now == 2 && before == 1)
        noticeDue.store(true);  // (a failure at the start has its notice from the layer's own start)
}

// Under lock. One fingerprint's result. `remember`: a failure that is about the build (not a test, nothing missing
// that could just not have come yet) is kept for this exe, so the next launch starts as without Sim-QVFR.
void record(int id, bool ok, const std::string& why, bool remember) {
    const bool forcedHere = forced == id && !ok;
    if (!gate.set(id, ok, why))
        return;
    if (ok) {
        logf("ace fingerprint: %s OK (%s)", ace_fp::name(id), why.c_str());
    } else {
        logf("ace fingerprint: %s FAILED (%s)%s: the API path is off, the game renders as without Sim-QVFR",
             ace_fp::name(id), why.c_str(), forcedHere ? " [forced: ace_fingerprint_fail]" : "");
        if (remember && !forcedHere && !verified && !testing && !exeSha.empty()) {
            const std::wstring value = std::to_wstring(ace_fp::kRevision) + L" " +
                                       std::wstring(ace_fp::name(id), ace_fp::name(id) + strlen(ace_fp::name(id)));
            const std::wstring key(exeSha.begin(), exeSha.end());
            if (WritePrivateProfileStringW(L"failed", key.c_str(), value.c_str(), remembered_path().c_str()))
                logf("ace fingerprint: remembered for this exe (ace-fingerprints.ini next to the layer): its next launches "
                     "start as without Sim-QVFR until a Sim-QVFR with other fingerprints (or delete that file)");
        }
    }
    settle();
}

// A mismatch on a build Sim-QVFR was tested on is the expectation's mistake, not the game's: logged, and the API path
// runs as it was tested (a forced failure still fails).
bool trusted_anyway(int id, const std::string& why) {
    if (!verified || forced == id)
        return false;
    logf("ace fingerprint: %s does NOT match on this verified build (%s): the expectation is wrong (Sim-QVFR's, not "
         "the game's); the API path runs as tested. Please report this log.",
         ace_fp::name(id), why.c_str());
    return true;
}

void remember_scene(ID3D12RootSignature* root, bool matches) {
    for (auto& slot : sceneRoots) {  // (an address reused by a root signature of another layout leaves the list)
        ID3D12RootSignature* expected = root;
        if (!matches && slot.compare_exchange_strong(expected, nullptr))
            return;
    }
    if (!matches)
        return;
    for (auto& slot : sceneRoots)
        if (slot.load() == root)
            return;
    for (auto& slot : sceneRoots) {
        ID3D12RootSignature* empty = nullptr;
        if (slot.compare_exchange_strong(empty, root))
            return;
    }
}

HRESULT STDMETHODCALLTYPE createRootHook(ID3D12Device* d, UINT mask, const void* blob, SIZE_T size, REFIID riid, void** out) {
    const HRESULT hr = createRootOriginal(d, mask, blob, size, riid, out);
    if (SUCCEEDED(hr) && out && *out && riid == __uuidof(ID3D12RootSignature))
        ace_fingerprint_root_created(static_cast<ID3D12RootSignature*>(*out), blob, size);
    return hr;
}

}  // namespace

bool ace_fingerprints_start(const wchar_t* ini, std::string* why) {
    AcquireSRWLockExclusive(&lock);
    gate = Gate{};
    gateState.store(0);
    testing = false;
    wchar_t text[64] = {};
    GetPrivateProfileStringW(L"experiment", L"ace_fingerprint_fail", L"", text, 64, ini ? ini : L"");
    forced = ace_fp::parse_forced(text);
    if (text[0])
        logf("ace fingerprint: ace_fingerprint_fail=%ls (a test): %s", text,
             forced >= 0 ? "that fingerprint acts as failed" : "not a fingerprint's name, ignored (exe, stereo_flag, "
                                                               "scene_root_signature, pass_layout)");
    // Tests of a build Sim-QVFR was tested on: as an unverified one (the fingerprints alone decide, nothing remembered),
    // and a hotkey that fails pass_layout while running (development builds).
    const bool asUnverified = GetPrivateProfileIntW(L"experiment", L"ace_fingerprint_unverified", 0, ini ? ini : L"") != 0;
    hotkey = kDevBuild && GetPrivateProfileIntW(L"experiment", L"ace_fingerprint_hotkey", 0, ini ? ini : L"") != 0;
    hotkeyDown = false;
    if (hotkey)
        log_line("ace fingerprint: ace_fingerprint_hotkey=1 (a test): Ctrl+Alt+Shift+X fails pass_layout while running");
    failAfterMs = kDevBuild ? 1000ull * GetPrivateProfileIntW(L"experiment", L"ace_fingerprint_fail_after_s", 0, ini ? ini : L"")
                            : 0;
    // [experiment] qvfr_off_test, every game's forced pass-through (games/qvfr_off.h; development builds): 1 as
    // ace_fingerprint_fail=stereo_flag (at the start), N >= 2 as ace_fingerprint_fail_after_s=N, unless those are set.
    if (forced < 0 && !text[0] && games::qvfr_off_test_start()) {
        forced = ace_fp::kStereoFlag;
        log_line("ace fingerprint: qvfr_off_test=1 (a test): stereo_flag acts as failed");
    }
    if (!failAfterMs && games::qvfr_off_test_value() >= 2)
        failAfterMs = 1000ull * static_cast<unsigned>(games::qvfr_off_test_value());
    openedAt = 0;
    if (failAfterMs)
        logf("ace fingerprint: ace_fingerprint_fail_after_s=%llu (a test): pass_layout fails that long after the gate opens",
             failAfterMs / 1000);
    ReleaseSRWLockExclusive(&lock);
    std::string sha;
    const bool isAce = ace_process_is_ace();
    bool v = isAce && ace_verified_build(&sha);
    if (v && asUnverified) {
        log_line("ace fingerprint: ace_fingerprint_unverified=1 (a test): this verified build is run as an unverified one "
                 "(its fingerprints alone decide; no failure remembered)");
        v = false;
    }
    std::string stereoWhy;
    const bool stereo = isAce && forced != ace_fp::kStereoFlag && ace_stereo_flag_found(&stereoWhy);
    AcquireSRWLockExclusive(&lock);
    verified = v;
    testing = asUnverified;
    exeSha = sha;
    if (!isAce || forced == ace_fp::kExe)
        record(ace_fp::kExe, false, isAce ? "AssettoCorsaEVO.exe" : "not AssettoCorsaEVO.exe", false);
    else
        record(ace_fp::kExe, true, std::string("AssettoCorsaEVO.exe, ") + (v ? "verified build" : "unverified build"), false);
    // A failure found on this exe in an earlier launch (by the fingerprints of this revision).
    if (!gate.closed() && !v && !sha.empty()) {
        wchar_t was[128] = {};
        const std::wstring key(sha.begin(), sha.end());
        GetPrivateProfileStringW(L"failed", key.c_str(), L"", was, 128, remembered_path().c_str());
        int revision = 0;
        wchar_t which[64] = {};
        if (was[0] && swscanf_s(was, L"%d %63ls", &revision, which, static_cast<unsigned>(std::size(which))) == 2 &&
            revision == ace_fp::kRevision) {
            const int id = ace_fp::parse_forced(which);
            std::string name;  // a fingerprint's name (ASCII): each wide character narrowed on its own
            for (const wchar_t* c = which; *c; ++c)
                name.push_back(*c < 0x80 ? static_cast<char>(*c) : '?');
            record(id >= 0 ? id : ace_fp::kSceneRootSignature, false,
                   "failed in an earlier launch of this exe: " + name + "; ace-fingerprints.ini next to the layer", false);
        }
    }
    if (!gate.closed()) {
        if (forced == ace_fp::kStereoFlag)
            record(ace_fp::kStereoFlag, false, "single_pass_stereo", false);
        else
            // (ACE 0.10's setting off, or its file unread: the player's setting, not the build: never remembered, so the
            // next launch after turning it on runs)
            record(ace_fp::kStereoFlag, stereo, stereo ? stereoWhy : "single_pass_stereo: " + stereoWhy,
                   !ace_single_pass_stereo_is_setting());
    }
    const bool ok = !gate.closed();
    if (why && !ok) {
        const int id = gate.failed();
        *why = std::string(ace_fp::name(id)) + ": " + gate.detail[id];
    }
    ReleaseSRWLockExclusive(&lock);
    return ok;
}

void ace_fingerprints_early_hooks() {
    if (hooked)
        return;
    // The loaded one, else only System32's (never a d3d12.dll planted beside the game or on the search path).
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12)
        d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto create = d3d12 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    deserializer = d3d12 ? reinterpret_cast<DeserializerFn>(GetProcAddress(d3d12, "D3D12CreateVersionedRootSignatureDeserializer"))
                         : nullptr;
    ComPtr<ID3D12Device> d;
    if (!create || !deserializer || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)))) {
        log_line("ace fingerprint: no early D3D12 device: ACE's root signatures can't be read (scene_root_signature waits, "
                 "then fails)");
        return;
    }
    hooked = vtable_hook(*reinterpret_cast<void***>(d.Get()), simqvfr_slot_CreateRootSignature(), &createRootHook,
                         &createRootOriginal);
    logf("ace fingerprint: root signature creation hook %s at instance creation", hooked ? "installed" : "FAILED");
}

void ace_fingerprint_root_created(ID3D12RootSignature* root, const void* blob, size_t size) {
    if (!root || !blob || !size)
        return;
    if (!deserializer) {
        HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        deserializer = d3d12 ? reinterpret_cast<DeserializerFn>(
                                   GetProcAddress(d3d12, "D3D12CreateVersionedRootSignatureDeserializer"))
                             : nullptr;
        if (!deserializer)
            return;
    }
    ComPtr<ID3D12VersionedRootSignatureDeserializer> reader;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    if (FAILED(deserializer(blob, size, IID_PPV_ARGS(&reader))) ||
        FAILED(reader->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc)) || !desc)
        return;
    RootLayout layout = ace_fp::layout_of(*desc);
    const bool candidate = layout.params.size() > ace_fp::kBindlessRoot &&
                           layout.params[ace_fp::kBindlessRoot].kind == ace_fp::Kind::Table && ace_fp::scene_candidate(layout);
    std::string why = candidate ? ace_fp::scene_mismatch(layout) : std::string();
    AcquireSRWLockExclusive(&lock);
    ++rootsSeen;
    std::erase_if(passesChecked, [&](const PassChecked& p) { return p.root == root; });  // (an address made again)
    if (candidate) {
        ++candidates;
        if (forced == ace_fp::kSceneRootSignature && why.empty())
            why = "forced";
        const bool matches = why.empty() || trusted_anyway(ace_fp::kSceneRootSignature, why);
        remember_scene(root, matches);
        if (matches) {
            char text[160];
            std::snprintf(text, sizeof(text), "root signature %p: %zu parameters, root 0/1 CBVs, root 4 a table, root 18 "
                          "%u SRVs in space %u",
                          static_cast<void*>(root), layout.params.size(), ace_fp::kBindlessDescriptors, ace_fp::kBindlessSpace);
            record(ace_fp::kSceneRootSignature, true, text, false);
        } else {
            candidateMismatch = why;
            logd("ace fingerprint: root signature %p has root 18 in the bindless space but not the scene layout: %s",
                 static_cast<void*>(root), why.c_str());
        }
    } else {
        remember_scene(root, false);
    }
    layouts[root] = std::move(layout);
    ReleaseSRWLockExclusive(&lock);
}

bool ace_fingerprints_open() { return gateState.load(std::memory_order_relaxed) == 1; }
bool ace_fingerprints_closed() { return gateState.load(std::memory_order_relaxed) == 2; }

bool ace_fingerprint_scene_root(ID3D12RootSignature* root) {
    if (!root)
        return false;
    for (const auto& slot : sceneRoots)
        if (slot.load(std::memory_order_relaxed) == root)
            return true;
    return false;
}

bool ace_fingerprint_pass(int kind, ID3D12RootSignature* root) {
    if (!ace_fingerprints_open())
        return false;
    if (!root || ace_fp::pass_expectations(kind).empty())
        return true;
    AcquireSRWLockShared(&lock);
    int known = -1;
    for (const PassChecked& p : passesChecked)
        if (p.root == root && p.kind == kind) {
            known = p.ok ? 1 : 0;
            break;
        }
    ReleaseSRWLockShared(&lock);
    if (known >= 0)
        return known == 1 && ace_fingerprints_open();
    AcquireSRWLockExclusive(&lock);
    const auto it = layouts.find(root);
    std::string why;
    bool ok = true;
    if (forced == ace_fp::kPassLayout) {
        why = "forced", ok = false;
    } else if (it == layouts.end()) {
        if (kind >= 0 && kind < 32 && !passLayoutLogged[kind]) {
            passLayoutLogged[kind] = true;
            logf("ace fingerprint: pass_layout of pass kind %d not checked: its root signature %p was made before the "
                 "creation hook",
                 kind, static_cast<void*>(root));
        }
    } else if (why = ace_fp::pass_mismatch(kind, it->second); !why.empty()) {
        ok = trusted_anyway(ace_fp::kPassLayout, "pass kind " + std::to_string(kind) + ": " + why);
    }
    passesChecked.push_back({root, kind, ok});
    if (ok && it != layouts.end() && kind >= 0 && kind < 32 && !passLayoutLogged[kind]) {
        passLayoutLogged[kind] = true;
        logf("ace fingerprint: pass_layout OK for pass kind %d (root signature %p, %zu parameters)", kind,
             static_cast<void*>(root), it->second.params.size());
    }
    if (!ok)
        record(ace_fp::kPassLayout, false, "pass kind " + std::to_string(kind) + ": " + why, true);
    ReleaseSRWLockExclusive(&lock);
    return ok && ace_fingerprints_open();
}

void ace_fingerprint_log_root(ID3D12RootSignature* root, const char* label) {
    const std::string text = ace_fingerprint_root_text(root);
    logd("ace root signature %p (%s):%s", static_cast<void*>(root), label, text.empty() ? " not read (made before the hook)" : text.c_str());
}
std::string ace_fingerprint_root_text(ID3D12RootSignature* root) {
    static const char* const kKinds[] = {"table", "constants", "CBV", "SRV", "UAV"};
    static const char* const kRanges[] = {"SRV", "UAV", "CBV", "sampler"};
    std::string text;
    AcquireSRWLockShared(&lock);
    const auto it = layouts.find(root);
    if (it != layouts.end())
        for (size_t i = 0; i < it->second.params.size(); ++i) {
            const ace_fp::Param& p = it->second.params[i];
            char cell[96];
            std::snprintf(cell, sizeof(cell), " [%zu] %s", i, kKinds[static_cast<int>(p.kind)]);
            text += cell;
            for (const ace_fp::Range& r : p.ranges) {
                std::snprintf(cell, sizeof(cell), " %s x%u at %u space %u", r.type <= 3 ? kRanges[r.type] : "?", r.count, r.reg, r.space);
                text += cell;
            }
            if (p.kind == ace_fp::Kind::Constants) {
                std::snprintf(cell, sizeof(cell), " x%u", p.constants);
                text += cell;
            }
        }
    ReleaseSRWLockShared(&lock);
    return text;
}
void ace_fingerprint_pass_constants(bool ok, const std::string& why) {
    AcquireSRWLockExclusive(&lock);
    if (forced == ace_fp::kPassConstants)
        ok = false;
    else if (!ok)
        ok = trusted_anyway(ace_fp::kPassConstants, why);
    // (not remembered for the exe: checked again every launch, a few samples deep; a false failure must not stick)
    record(ace_fp::kPassConstants, ok, forced == ace_fp::kPassConstants ? "forced" : why, false);
    ReleaseSRWLockExclusive(&lock);
}

void ace_fingerprints_frame_end(uint64_t framesSinceStart) {
    if ((hotkey || failAfterMs) && gateState.load(std::memory_order_relaxed) == 1) {
        const bool keys = hotkey && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                          (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState('X') & 0x8000);
        const bool timed = failAfterMs && openedAt && GetTickCount64() - openedAt >= failAfterMs;
        const bool down = keys || timed;
        if (down && !hotkeyDown) {
            AcquireSRWLockExclusive(&lock);
            const int was = forced;
            forced = ace_fp::kPassLayout;  // (a forced failure: never remembered)
            record(ace_fp::kPassLayout, false,
                   std::string(keys ? "Ctrl+Alt+Shift+X" : "ace_fingerprint_fail_after_s") + ", frame " +
                       std::to_string(framesSinceStart),
                   false);
            forced = was;
            ReleaseSRWLockExclusive(&lock);
        }
        hotkeyDown = down;
    }
    if (gateState.load(std::memory_order_relaxed) != 0 || framesSinceStart != kSceneWaitFrames)
        return;
    AcquireSRWLockExclusive(&lock);
    if (gate.state[ace_fp::kSceneRootSignature] == ace_fp::State::Unknown) {
        char text[200];
        if (candidates)
            std::snprintf(text, sizeof(text), "%zu root signature(s) with root 18 in space %u, none of the scene layout: %s",
                          candidates, ace_fp::kBindlessSpace, candidateMismatch.c_str());
        else
            std::snprintf(text, sizeof(text), "not among the %zu root signatures read in %llu frames%s", rootsSeen,
                          static_cast<unsigned long long>(framesSinceStart), hooked ? "" : " (no creation hook)");
        record(ace_fp::kSceneRootSignature, false, text, candidates > 0);
        noticeDue.store(true);
    }
    ReleaseSRWLockExclusive(&lock);
}

bool ace_fingerprints_take_notice() { return noticeDue.exchange(false); }

void ace_fingerprints_reset_for_tests(bool verifiedBuild, int forcedId) {
    AcquireSRWLockExclusive(&lock);
    gate = Gate{};
    gateState.store(0);
    testing = true;
    verified = verifiedBuild;
    forced = forcedId;
    exeSha = "(test)";
    layouts.clear();
    passesChecked.clear();
    std::fill(std::begin(passLayoutLogged), std::end(passLayoutLogged), false);
    rootsSeen = candidates = 0;
    candidateMismatch.clear();
    for (auto& slot : sceneRoots)
        slot.store(nullptr);
    noticeDue.store(false);
    record(ace_fp::kExe, forcedId != ace_fp::kExe, "test", false);
    record(ace_fp::kStereoFlag, forcedId != ace_fp::kStereoFlag, "test", false);
    ReleaseSRWLockExclusive(&lock);
}

void ace_fingerprints_open_for_tests() {
    ace_fingerprints_reset_for_tests(true);
    AcquireSRWLockExclusive(&lock);
    record(ace_fp::kSceneRootSignature, true, "test", false);
    ReleaseSRWLockExclusive(&lock);
}

}  // namespace simqvfr
