#include "mod_trust.h"

#include <windows.h>
#include <wincrypt.h>
#include <softpub.h>
#include <wintrust.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

#include "../json.h"
#include "../sha256_file.h"

namespace simqvfr::mod_api {

namespace {

// Certum code signing, until 2027-11-04 (package.ps1 -CertificateThumbprint).
constexpr const wchar_t* kOfficialThumbprints[] = {L"4683DA63C881A76D5A1E803751B481F621ADF9C1"};

std::string narrow(const std::wstring& w) {
    std::string out;
    for (wchar_t c : w)
        out += c < 0x80 ? static_cast<char>(c) : '?';
    return out;
}

std::wstring upper_hex(const BYTE* bytes, DWORD n) {
    std::wstring hex;
    wchar_t h[3];
    for (DWORD i = 0; i < n; ++i) {
        swprintf_s(h, L"%02X", bytes[i]);
        hex += h;
    }
    return hex;
}

std::wstring cert_name(PCCERT_CONTEXT cert) {
    wchar_t name[256] = {};
    CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, static_cast<DWORD>(std::size(name)));
    return name;
}

std::wstring module_path(const void* addressInModule) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(addressInModule), &module);
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(path) : std::wstring();
}

}  // namespace

bool official_thumbprint(const std::wstring& thumbprint) {
    if (thumbprint.empty())
        return false;
    for (const wchar_t* pinned : kOfficialThumbprints)
        if (_wcsicmp(pinned, thumbprint.c_str()) == 0)
            return true;
    return false;
}

bool first_party_mod(const std::wstring& id) {
    return _wcsicmp(id.c_str(), L"scs") == 0 || _wcsicmp(id.c_str(), L"xplane") == 0 || _wcsicmp(id.c_str(), L"ace") == 0 ||
           _wcsicmp(id.c_str(), L"lmu") == 0 || _wcsicmp(id.c_str(), L"rf2") == 0 ||
           _wcsicmp(id.c_str(), L"acc") == 0;
}

bool shipped_by_package(const std::wstring& dllPath, const std::string& sha256) {
    namespace fs = std::filesystem;
    if (sha256.size() != 64)
        return false;
    const fs::path dll = dllPath, folder = dll.parent_path(), mods = folder.parent_path(), package = mods.parent_path();
    if (_wcsicmp(mods.filename().c_str(), L"mods") != 0)
        return false;
    std::error_code ec;
    const fs::path list = package / L"SHA256.txt";
    if (!fs::exists(list, ec))
        return !ec;  // a build tree (no package manifest): the path decides
    std::ifstream in(list, std::ios::binary);
    if (!in)
        return false;
    // Each line: "<64 hex>  <relative/path>", as package.ps1 writes it.
    const std::wstring wanted = L"mods/" + folder.filename().wstring() + L"/" + dll.filename().wstring();
    std::string line;
    int lines = 0;
    while (std::getline(in, line) && ++lines < 4096) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() < 67 || line.compare(64, 2, "  ") != 0)
            continue;
        std::wstring rel;
        for (size_t i = 66; i < line.size(); ++i)
            rel += static_cast<unsigned char>(line[i]) < 0x80 ? static_cast<wchar_t>(line[i]) : L'?';
        if (_wcsicmp(rel.c_str(), wanted.c_str()) == 0)
            return _strnicmp(line.c_str(), sha256.c_str(), 64) == 0;
    }
    return false;  // the package lists no such file: it isn't ours
}

ManifestFlags read_manifest_flags(const std::wstring& modFolder) {
    namespace fs = std::filesystem;
    ManifestFlags out;
    std::error_code ec;
    const fs::path manifest = fs::path(modFolder) / L"mod.json";
    if (modFolder.empty() || !fs::is_regular_file(manifest, ec) || fs::file_size(manifest, ec) > 256 * 1024)
        return out;
    std::ifstream in(manifest, std::ios::binary);
    if (!in)
        return out;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    json::Value root;
    if (text.empty() || !json::parse(text, root) || root.type != json::Value::Type::Object)
        return out;
    out.readable = true;
    const json::Value* flag = root.find("patchesGameCode");
    if (flag && flag->type != json::Value::Type::Bool)
        out.readable = false;  // a flag that isn't true or false: not a manifest to trust
    out.patchesGameCode = flag && flag->type == json::Value::Type::Bool && flag->boolean;
    return out;
}

bool manifest_patches_game_code(const std::wstring& modFolder) { return read_manifest_flags(modFolder).patchesGameCode; }

std::vector<std::wstring> companion_files(const std::wstring& dllPath, bool& listed) {
    namespace fs = std::filesystem;
    std::vector<std::wstring> out;
    std::error_code ec;
    const fs::path dll(dllPath);
    fs::directory_iterator it(dll.parent_path(), ec), end;
    listed = !ec;
    for (; !ec && it != end; it.increment(ec)) {
        const fs::path p = it->path();
        std::error_code e;
        if (!fs::is_regular_file(p, e) || _wcsicmp(p.filename().c_str(), dll.filename().c_str()) == 0)
            continue;
        bool code = _wcsicmp(p.extension().c_str(), L".dll") == 0;
        if (!code) {
            char head[2] = {};
            std::ifstream f(p, std::ios::binary);
            code = f.read(head, 2) && head[0] == 'M' && head[1] == 'Z';
        }
        if (code)
            out.push_back(p.wstring());
    }
    if (ec)
        listed = false;
    return out;
}

std::wstring foreign_companion_dll(const std::wstring& dllPath, const std::wstring& thumbprint) {
    bool listed = false;
    const std::vector<std::wstring> files = companion_files(dllPath, listed);
    if (!listed)
        return L"(the folder can't be listed)";
    for (const std::wstring& file : files) {
        const ModFacts f = read_mod_facts(file);
        if (thumbprint.empty() || !f.signatureTrusted || _wcsicmp(f.thumbprint.c_str(), thumbprint.c_str()) != 0)
            return std::filesystem::path(file).filename().wstring();
    }
    return {};
}

namespace {

TrustVerdict decide_tier_blind(const TrustInput& in);

}  // namespace

TrustVerdict decide_mod_trust(const TrustInput& in) {
    TrustVerdict v;
    if (in.mod.sha256.empty()) {
        v.why = "the file can't be read";
        return v;
    }
    // Sim-QVFR's maintainer's signature is first-party only under one of Sim-QVFR's own mod ids: a copy of an official
    // DLL in a community mod's folder is refused, online or not. From the developer folder it stays offline only.
    if (in.mod.signatureTrusted && official_thumbprint(in.mod.thumbprint) &&
        (!in.firstPartyId || in.modAddedGame || (in.developerFolder && in.onlineLaunch))) {
        v.why = in.firstPartyId && !in.modAddedGame
                    ? "signed by Sim-QVFR's maintainer, from the developer folder: it never runs while the anti-cheat runs"
                    : "signed by Sim-QVFR's maintainer, but in a community mod's folder (or for a game a mod adds): "
                      "refused (a community mod is never first-party)";
        return v;
    }
    // A mod that patches the game's code never runs while an anti-cheat runs: no tier, signature or Allow online
    // changes that.
    if (in.patchesGameCode && in.onlineLaunch) {
        v.why = "it patches game code (mod.json patchesGameCode): it never runs while the anti-cheat runs";
        return v;
    }
    // Online, what can't be checked refuses: a mod.json that can't be read (patchesGameCode unknown), or another DLL in
    // its folder that isn't its author's (Windows would load it with the mod).
    if (in.onlineLaunch && in.manifestUnreadable) {
        v.why = "its mod.json can't be read: it can't run while the anti-cheat runs";
        return v;
    }
    v = decide_tier_blind(in);
    // A community mod online, whatever else allowed it: every other file in its folder that Windows could load with it
    // must be signed by its own certificate (after the tier, so an unsigned mod is named for its own signature first).
    // Sim-QVFR's own (Official) mods are the package's: not looked at.
    if (v.trust == ModTrust::Community && in.onlineLaunch && !in.foreignCompanion.empty()) {
        v.trust = ModTrust::Refused;
        v.why = "its folder has " + in.foreignCompanion +
                ", code not signed by the mod's own certificate: it can't run while the anti-cheat runs (an online "
                "mod is one DLL, or all signed by its author)";
        return v;
    }
    if (in.patchesGameCode && v.trust != ModTrust::Refused)
        v.why += "; patches game code (mod.json patchesGameCode): offline only";
    return v;
}

namespace {

TrustVerdict decide_tier_blind(const TrustInput& in) {
    TrustVerdict v;
    if (in.mod.signatureTrusted && official_thumbprint(in.mod.thumbprint)) {
        v.trust = ModTrust::Official;
        v.why = "signed by Sim-QVFR's maintainer";
        return v;
    }
    if (!in.coreOfficial && in.firstPartyPath && !in.onlineLaunch) {
        v.trust = ModTrust::FirstPartyUnsignedBuild;
        v.why = "shipped with this unsigned (development or nightly) build; nothing in it is signed";
        return v;
    }
    // Developer mode: the user's own builds, from the folder they named; never while an anti-cheat runs.
    if (in.developerFolder) {
        if (in.onlineLaunch) {
            v.why = "third-party from the developer folder (developer mode): it never runs while the anti-cheat runs";
            return v;
        }
        v.trust = ModTrust::Community;
        v.why = "third-party, from the developer folder (developer mode): it loads without approval, offline only";
        return v;
    }
    const std::string signer = in.mod.signatureTrusted && !in.mod.signer.empty() ? narrow(in.mod.signer) : "";
    if (in.approval.sha256.empty()) {
        v.why = "third-party and not approved: approve it in the launcher ([mods] <id>_sha256)";
        return v;
    }
    const bool sameFile = _stricmp(in.approval.sha256.c_str(), in.mod.sha256.c_str()) == 0;
    // An update its author signed with the certificate of the approved file (kSignedUpdatesKeepApproval).
    const bool sameSigner = kSignedUpdatesKeepApproval && !sameFile && !in.approval.signer.empty() &&
                            in.mod.signatureTrusted && _wcsicmp(in.approval.signer.c_str(), in.mod.thumbprint.c_str()) == 0;
    if (!sameFile && !sameSigner) {
        v.why = in.approval.signer.empty() || !kSignedUpdatesKeepApproval
                    ? "third-party and changed since it was approved: approve it again"
                    : "third-party and changed since it was approved, not signed by the same author: approve it again";
        return v;
    }
    if (in.onlineLaunch) {
        if (!in.approval.online) {
            v.why = "third-party, and Allow online is off for it while the anti-cheat runs";
            return v;
        }
        if (!in.mod.signatureTrusted) {
            v.why = "third-party and not signed by its author: it can't run while the anti-cheat runs";
            return v;
        }
    }
    v.trust = ModTrust::Community;
    v.why = "third-party, not made by Sim-QVFR; approved by the user" +
            std::string(sameSigner ? " (an update signed by the author of the approved file)" : "") +
            std::string(in.onlineLaunch ? ", allowed online by the user" : "") +
            (signer.empty() ? std::string(", unsigned") : ", signed by its author " + signer);
    return v;
}

}  // namespace

const char* trust_label(ModTrust trust) {
    switch (trust) {
        case ModTrust::Official: return "official";
        case ModTrust::FirstPartyUnsignedBuild: return "first-party, unsigned build";
        case ModTrust::Community: return "third-party";
        case ModTrust::Refused: break;
    }
    return "refused";
}

ModApproval read_mod_approval(const std::wstring& ini, const std::wstring& id) {
    ModApproval a;
    if (ini.empty() || id.empty())
        return a;
    wchar_t hash[128] = {};
    GetPrivateProfileStringW(L"mods", (id + L"_sha256").c_str(), L"", hash, static_cast<DWORD>(std::size(hash)),
                             ini.c_str());
    const std::wstring h = hash;
    bool hex = h.size() == 64;
    for (wchar_t c : h)
        hex &= iswxdigit(c) != 0;
    if (hex)
        a.sha256 = narrow(h);
    a.online = GetPrivateProfileIntW(L"mods", (id + L"_online").c_str(), 0, ini.c_str()) == 1;
    wchar_t signer[64] = {};
    GetPrivateProfileStringW(L"mods", (id + L"_signer").c_str(), L"", signer, static_cast<DWORD>(std::size(signer)),
                             ini.c_str());
    const std::wstring s = signer;
    bool thumb = s.size() == 40 && !a.sha256.empty();
    for (wchar_t c : s)
        thumb &= iswxdigit(c) != 0;
    if (thumb)
        a.signer = s;
    return a;
}

bool write_mod_approval(const std::wstring& ini, const std::wstring& id, const ModApproval& approval) {
    if (ini.empty() || id.empty())
        return false;
    const std::wstring hash(approval.sha256.begin(), approval.sha256.end());
    bool ok = WritePrivateProfileStringW(L"mods", (id + L"_sha256").c_str(), hash.empty() ? nullptr : hash.c_str(),
                                         ini.c_str()) != 0;
    ok &= WritePrivateProfileStringW(L"mods", (id + L"_online").c_str(),
                                     !hash.empty() && approval.online ? L"1" : nullptr, ini.c_str()) != 0;
    ok &= WritePrivateProfileStringW(L"mods", (id + L"_signer").c_str(),
                                     !hash.empty() && !approval.signer.empty() ? approval.signer.c_str() : nullptr,
                                     ini.c_str()) != 0;
    return ok;
}

bool developer_mode_built() {
#if defined(SIM_QVFR_NIGHTLY)
    return true;
#else
    return false;
#endif
}

std::wstring developer_folder(const std::wstring& ini) {
    if (!developer_mode_built() || ini.empty() || GetPrivateProfileIntW(L"mods", L"developer_mode", 0, ini.c_str()) != 1)
        return {};
    wchar_t buffer[MAX_PATH] = {};
    GetPrivateProfileStringW(L"mods", L"developer_folder", L"", buffer, MAX_PATH, ini.c_str());
    namespace fs = std::filesystem;
    const fs::path folder = buffer;
    std::error_code ec;
    if (folder.empty() || !folder.is_absolute() || !fs::is_directory(folder, ec))
        return {};
    const fs::path canonical = fs::weakly_canonical(folder, ec);
    return ec ? folder.wstring() : canonical.wstring();
}

std::wstring developer_folder() {
    if (!developer_mode_built())
        return {};
    wchar_t env[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_INI", env, MAX_PATH);
    if (n > 0 && n < MAX_PATH && std::filesystem::path(env).is_absolute())
        return developer_folder(env);
    const std::wstring here = module_path(reinterpret_cast<const void*>(&developer_mode_built));
    if (here.empty())
        return {};
    return developer_folder((std::filesystem::path(here).parent_path() / L"sim-qvfr.ini").wstring());
}

namespace {

std::vector<std::string> update_hashes(const std::wstring& ini, const std::wstring& id) {
    wchar_t buffer[(64 + 1) * kFirstPartyUpdatesKept + 8] = {};
    GetPrivateProfileStringW(L"mods", (id + L"_update_sha256").c_str(), L"", buffer, static_cast<DWORD>(std::size(buffer)),
                             ini.c_str());
    std::vector<std::string> out;
    std::string cur;
    for (const wchar_t* c = buffer;; ++c) {
        if (*c == L',' || *c == 0) {
            if (cur.size() == 64)
                out.push_back(cur);
            cur.clear();
            if (*c == 0)
                break;
        } else if (iswxdigit(*c)) {
            cur += static_cast<char>(towlower(*c));
        }
    }
    return out;
}

}  // namespace

bool recorded_first_party_update(const std::wstring& ini, const std::wstring& id, const std::string& sha256) {
    if (!first_party_mod(id) || sha256.size() != 64 || ini.empty())
        return false;
    for (const std::string& h : update_hashes(ini, id))
        if (_stricmp(h.c_str(), sha256.c_str()) == 0)
            return true;
    return false;
}

bool record_first_party_update(const std::wstring& ini, const std::wstring& id, const std::string& sha256) {
    if (!first_party_mod(id) || sha256.size() != 64 || ini.empty())
        return false;
    std::vector<std::string> list = update_hashes(ini, id);
    std::string lowered;
    for (char c : sha256)
        lowered += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    list.erase(std::remove(list.begin(), list.end(), lowered), list.end());
    list.push_back(lowered);
    while (list.size() > static_cast<size_t>(kFirstPartyUpdatesKept))
        list.erase(list.begin());
    std::wstring value;
    for (const std::string& h : list)
        value += (value.empty() ? L"" : L",") + std::wstring(h.begin(), h.end());
    return WritePrivateProfileStringW(L"mods", (id + L"_update_sha256").c_str(), value.c_str(), ini.c_str()) != 0;
}

bool safe_mode_names(const std::wstring& value, const wchar_t* id, bool firstParty) {
    if (firstParty || !id || !*id)
        return false;
    size_t at = 0;
    while (at <= value.size()) {
        size_t end = value.find(L',', at);
        if (end == std::wstring::npos)
            end = value.size();
        std::wstring name = value.substr(at, end - at);
        while (!name.empty() && iswspace(name.front()))
            name.erase(name.begin());
        while (!name.empty() && iswspace(name.back()))
            name.pop_back();
        if (!name.empty() && _wcsicmp(name.c_str(), id) == 0)
            return true;
        at = end + 1;
    }
    return false;
}

bool safe_mode_skips(const wchar_t* id, bool firstParty) {
    wchar_t value[512] = {};
    const DWORD n = GetEnvironmentVariableW(kSafeModeEnv, value, 512);
    return n > 0 && n < 512 && safe_mode_names(value, id, firstParty);
}

bool in_developer_folder(const std::wstring& path, const std::wstring& folder) {
    if (folder.empty() || path.empty())
        return false;
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path file = fs::weakly_canonical(fs::path(path), ec);
    if (ec)
        file = path;
    const std::wstring f = file.wstring(), root = fs::path(folder).wstring();
    if (f.size() <= root.size() + 1 || _wcsnicmp(f.c_str(), root.c_str(), root.size()) != 0)
        return false;
    const wchar_t sep = f[root.size()];
    return sep == L'\\' || sep == L'/' || root.back() == L'\\' || root.back() == L'/';
}

ModFacts read_mod_facts(const std::wstring& path) {
    ModFacts f;
    f.sha256 = sha256_file(path.c_str());
    if (f.sha256.empty())
        return f;

    WINTRUST_FILE_INFO fileInfo{sizeof(fileInfo)};
    fileInfo.pcwszFilePath = path.c_str();
    WINTRUST_DATA data{sizeof(data)};
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;  // nothing fetched from the game's process
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    f.signatureTrusted = status == ERROR_SUCCESS;
    if (data.hWVTStateData) {
        if (CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(data.hWVTStateData))
            if (CRYPT_PROVIDER_SGNR* signer = WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0))
                if (signer->csCertChain > 0 && signer->pasCertChain && signer->pasCertChain[0].pCert) {
                    PCCERT_CONTEXT cert = signer->pasCertChain[0].pCert;
                    f.signer = cert_name(cert);
                    BYTE sha1[20];
                    DWORD n = sizeof(sha1);
                    if (CertGetCertificateContextProperty(cert, CERT_SHA1_HASH_PROP_ID, sha1, &n))
                        f.thumbprint = upper_hex(sha1, n);
                }
        data.dwStateAction = WTD_STATEACTION_CLOSE;
        WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    }
    if (!f.signatureTrusted) {  // a name or thumbprint from a signature Windows doesn't trust means nothing
        f.signer.clear();
        f.thumbprint.clear();
    }
    return f;
}

bool module_officially_signed(const void* addressInModule) {
    const std::wstring path = module_path(addressInModule);
    if (path.empty())
        return false;
    const ModFacts f = read_mod_facts(path);
    return f.signatureTrusted && official_thumbprint(f.thumbprint);
}

}  // namespace simqvfr::mod_api
