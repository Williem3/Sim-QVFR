// The flag search follows the approach of ACEvoPerf's engine-flag scan (MIT licence, copyright 2026 ecstra), narrowed
// to one flag and written anew here.
#include "stereo_flag.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include "game.h"
#include "vr_settings.h"
#include "../../log.h"
#include "../../sha256_file.h"

namespace simqvfr {
namespace {

struct Range {
    const uint8_t* lo = nullptr;
    const uint8_t* hi = nullptr;
    bool has(const void* p, size_t n = 1) const {
        const auto* b = static_cast<const uint8_t*>(p);
        return b >= lo && b + n <= hi;
    }
};

// A flag's registration: `lea rdx, [name]` ... `lea rax, [storage]; mov [rsp+20h], rax` (the current value; [rsp+28h]
// the default) ... `call` the registration constructor (one per flag type).
struct Registration {
    const uint8_t* constructor = nullptr;
    uint8_t* storage[2] = {};
};

const uint8_t* rip_target(const uint8_t* insn, size_t length) {
    int32_t disp;
    std::memcpy(&disp, insn + length - 4, 4);
    return insn + length + disp;
}

// The registration whose name load points at `name`.
bool find_registration(const Range& text, const Range& image, const uint8_t* name, Registration& out) {
    for (const uint8_t* p = text.lo; p + 7 <= text.hi; ++p) {
        if (p[0] != 0x48 || p[1] != 0x8D || p[2] != 0x15 || rip_target(p, 7) != name)  // lea rdx, [rip+x]
            continue;
        // The registration call after the name load; the values' addresses are set up in the bytes before it.
        const uint8_t* call = nullptr;
        for (const uint8_t* q = p + 7; q + 5 <= text.hi && q < p + 240; ++q)
            if (q[0] == 0xE8) {
                call = q;
                break;
            }
        if (!call || !text.has(rip_target(call, 5)))
            continue;
        Registration r;
        r.constructor = rip_target(call, 5);
        const uint8_t* from = call - text.lo > 220 ? call - 220 : text.lo;
        for (const uint8_t* q = from; q + 7 <= call; ++q) {
            if (q[0] != 0x48 || q[1] != 0x8D || q[2] != 0x05)  // lea rax, [rip+x]
                continue;
            const uint8_t* target = rip_target(q, 7);
            for (const uint8_t* m = q + 7; m < q + 15 && m + 5 <= call; ++m)
                if (m[0] == 0x48 && m[1] == 0x89 && m[2] == 0x44 && m[3] == 0x24 && (m[4] == 0x20 || m[4] == 0x28)) {
                    if (image.has(target))  // the last before the call wins
                        r.storage[m[4] == 0x20 ? 0 : 1] = const_cast<uint8_t*>(target);
                    break;
                }
        }
        if (r.storage[0]) {
            out = r;
            return true;
        }
    }
    return false;
}

const uint8_t* find_string(const Range& rdata, std::string_view s) {
    for (const uint8_t* p = rdata.lo; p + s.size() + 1 <= rdata.hi; ++p)
        if (*p == static_cast<uint8_t>(s[0]) && std::memcmp(p, s.data(), s.size()) == 0 && p[s.size()] == 0 &&
            (p == rdata.lo || p[-1] == 0))
            return p;
    return nullptr;
}

bool writable(const void* p) {
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(p, &m, sizeof(m)) || m.State != MEM_COMMIT)
        return false;
    const DWORD protect = m.Protect & 0xFF;
    return protect == PAGE_READWRITE || protect == PAGE_WRITECOPY || protect == PAGE_EXECUTE_READWRITE ||
           protect == PAGE_EXECUTE_WRITECOPY;
}

}  // namespace

namespace {
std::atomic<int> verifiedForTests{-1};

// ACE 0.10's VirtualReality message descriptor names single_pass_stereo as its field 19, a bool ("\x12" the name's
// length 18, "\x18\x13" field number 19): the setting, where builds before it had the engine flag.
// The pattern is kept XORed (0x5a) so it never sits in this module's own read-only data: where this code is linked into
// the process's exe (the offline tests) the search would find itself there and take any exe for ACE 0.10.
bool has_setting_descriptor(const Range& rdata) {
    static const uint8_t kHidden[] = {0x12 ^ 0x5a, 's' ^ 0x5a, 'i' ^ 0x5a, 'n' ^ 0x5a, 'g' ^ 0x5a, 'l' ^ 0x5a, 'e' ^ 0x5a,
                                      '_' ^ 0x5a,  'p' ^ 0x5a, 'a' ^ 0x5a, 's' ^ 0x5a, 's' ^ 0x5a, '_' ^ 0x5a, 's' ^ 0x5a,
                                      't' ^ 0x5a,  'e' ^ 0x5a, 'r' ^ 0x5a, 'e' ^ 0x5a, 'o' ^ 0x5a, 0x18 ^ 0x5a, 0x13 ^ 0x5a};
    constexpr size_t n = sizeof(kHidden);
    uint8_t field[n];
    for (size_t i = 0; i < n; ++i)
        field[i] = static_cast<uint8_t>(kHidden[i] ^ 0x5a);
    for (const uint8_t* p = rdata.lo; p + n <= rdata.hi; ++p)
        if (*p == 0x12 && std::memcmp(p, field, n) == 0)
            return true;
    return false;
}

// Saved Games\ACE\vr.videosettings (ACE 0.10's VR video settings), read and parsed; `why` when not.
ace_vr::VrSettings read_vr_settings(std::string& why) {
    PWSTR saved = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &saved)) || !saved) {
        CoTaskMemFree(saved);
        why = "the Saved Games folder was not found";
        return {};
    }
    const std::wstring path = std::wstring(saved) + L"\\ACE\\vr.videosettings";
    CoTaskMemFree(saved);
    std::vector<uint8_t> bytes;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 20)) {
            bytes.resize(static_cast<size_t>(size.QuadPart));
            DWORD got = 0;
            if (!ReadFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) || got != bytes.size())
                bytes.clear();
        }
        CloseHandle(h);
    }
    if (bytes.empty()) {
        why = "Saved Games\\ACE\\vr.videosettings could not be read (ACE not started with VR yet?)";
        return {};
    }
    const ace_vr::VrSettings vr = ace_vr::parse(bytes.data(), bytes.size());
    if (!vr.parsed)
        why = "Saved Games\\ACE\\vr.videosettings is not in the format this version knows";
    return vr;
}

// The flag's registration as found in the running exe (found once: the image does not change).
struct Found {
    bool ok = false;
    std::string why;  // when not
    uint8_t* storage[2] = {};
    ULONGLONG ms = 0;
    // ACE 0.10 and later: single_pass_stereo is a VR video setting (vr_settings.h), not an engine flag: nothing written,
    // the user's setting read from the file instead.
    bool setting = false;
    ace_vr::VrSettings vr;
};

Found find_flag() {
    Found f;
    const ULONGLONG t0 = GetTickCount64();
    auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    Range image{base, base + nt->OptionalHeader.SizeOfImage}, text, rdata;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const Range r{base + sec[i].VirtualAddress, base + sec[i].VirtualAddress + sec[i].Misc.VirtualSize};
        if (std::memcmp(sec[i].Name, ".text", 6) == 0)
            text = r;
        else if (std::memcmp(sec[i].Name, ".rdata", 7) == 0)
            rdata = r;
    }
    const auto refuse = [&](const char* why) {
        f.why = why;
        f.ms = GetTickCount64() - t0;
        return f;
    };
    if (!text.lo || !rdata.lo)
        return refuse("the exe's sections were not found");
    // ACE 0.10 and later: the user's VR video setting, read once (ACE reads it when it makes its renderer, after this).
    if (has_setting_descriptor(rdata)) {
        f.setting = true;
        std::string why;
        f.vr = read_vr_settings(why);
        if (!f.vr.parsed)
            return refuse(("ACE's single pass stereo setting: " + why).c_str());
        if (f.vr.singlePassStereo != 1)
            return refuse("ACE's Single pass stereo video setting is off (turn it on in ACE's VR video settings)");
        f.ok = true;
        f.ms = GetTickCount64() - t0;
        return f;
    }
    const uint8_t* name = find_string(rdata, "single_pass_stereo");
    const uint8_t* known = find_string(rdata, "no_intro");  // a bool flag: its registration names the bool type
    if (!name || !known)
        return refuse("its flag name is not in this build");
    Registration flag, boolean;
    if (!find_registration(text, image, name, flag) || !find_registration(text, image, known, boolean))
        return refuse("its registration was not found");
    if (flag.constructor != boolean.constructor)
        return refuse("it is not registered as a bool in this build");
    int usable = 0;
    for (int i = 0; i < 2; ++i)
        if (flag.storage[i] && writable(flag.storage[i]) && *flag.storage[i] <= 1) {
            f.storage[i] = flag.storage[i];
            ++usable;
        }
    if (!usable)
        return refuse("its value is not writable");
    f.ok = true;
    f.ms = GetTickCount64() - t0;
    return f;
}

const Found& found() {
    static const Found f = find_flag();
    return f;
}

}  // namespace

// ACE's exe by name and its builds by hash, from ACE's own GameInfo (the same in the core and in ACE's mod, which has
// no game registry of the core's).
bool ace_process_is_ace() {
    wchar_t exe[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* slash = len && len < MAX_PATH ? wcsrchr(exe, L'\\') : nullptr;
    return slash && _wcsicmp(slash + 1, ace::kGame.exeName) == 0;
}

void ace_verified_build_for_tests(bool verified) { verifiedForTests.store(verified ? 1 : 0); }

bool ace_verified_build(std::string* sha256) {
    if (const int t = verifiedForTests.load(); t >= 0) {
        if (sha256)
            *sha256 = "(test)";
        return t != 0;
    }
    static std::string sha;
    static const bool verified = [] {
        if (!ace_process_is_ace())
            return false;
        const ULONGLONG t0 = GetTickCount64();
        std::vector<wchar_t> path(32768);
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        sha = n && n < path.size() ? sha256_file(path.data()) : std::string();
        bool v = false;
        for (std::size_t i = 0; i < ace::kGame.buildCount; ++i)
            v |= sha == ace::kGame.builds[i];
        logf("ace build: AssettoCorsaEVO.exe sha256=%s: %s (%llu ms)", sha.empty() ? "(unreadable)" : sha.c_str(),
             v ? "verified build (one Sim-QVFR was tested on)"
               : "unverified build (not one Sim-QVFR was tested on): the API path runs on its fingerprints",
             GetTickCount64() - t0);
        return v;
    }();
    if (sha256)
        *sha256 = sha;
    return verified;
}

bool ace_stereo_flag_found(std::string* why) {
    const Found& f = found();
    if (why)
        *why = !f.ok      ? f.why
               : f.setting ? "single_pass_stereo is ACE's VR video setting (0.10 and later), on in vr.videosettings" +
                                 std::string(f.vr.quadViews == 1 ? "; ACE's Quad views setting on too (unused: stereo "
                                                                   "unless quad views are offered)"
                                                                 : "")
                           : "single_pass_stereo found by its name, registered as a bool, its value writable";
    return f.ok;
}

bool ace_single_pass_stereo_is_setting() { return found().setting; }

bool ace_single_pass_stereo_on() {
    const Found& f = found();
    if (!f.ok) {
        logf("ace stereo: ACE's single-pass stereo NOT turned on (%s): no focus views on the API path", f.why.c_str());
        return false;
    }
    if (f.setting) {
        logf("ace stereo: ACE's single-pass stereo is its own VR video setting, on (vr.videosettings, read in %llu ms): "
             "nothing written",
             f.ms);
        return true;
    }
    int written = 0;
    bool was = false;
    for (uint8_t* storage : f.storage) {
        if (!storage || !writable(storage) || *storage > 1)
            continue;
        if (storage == f.storage[0])
            was = *storage != 0;
        *storage = 1;
        ++written;
    }
    if (!written) {
        log_line("ace stereo: ACE's single-pass stereo NOT turned on (its value is no longer writable): no focus views on "
                 "the API path");
        return false;
    }
    logf("ace stereo: ACE's single-pass stereo turned on (was %s; %d value(s) written, found in %llu ms)",
         was ? "already on" : "off", written, f.ms);
    return true;
}

}  // namespace simqvfr
