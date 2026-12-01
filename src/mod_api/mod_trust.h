// Which game mods may load, and as what (docs/architecture/mod-manager-plan.md "Signing and trust", option A).
//
// A signature belongs to one file: Windows and anti-cheats judge each DLL by its own. So the maintainer's signature
// never covers a mod someone else built, whether it loads through the launcher or not. The core only decides whether
// a mod may load into this launch, and labels it:
//   - Official: Windows trusts its Authenticode signature, and the signing certificate is one pinned below
//     (kOfficialThumbprints). Only the maintainer can sign that way.
//   - First-party, unsigned build: a development or nightly build whose core isn't officially signed either, loading a
//     mod the package itself ships (its path is one of the first-party ones). No signature is lent: there is none.
//     Never in a launch protected by an anti-cheat.
//   - Community (third-party, not made by Sim-QVFR): the user approved this exact file (its SHA-256 in [mods] of
//     sim-qvfr.ini). In a launch protected by an anti-cheat it also needs the author's OWN trusted signature and the
//     user's "Allow online" for that mod ([mods] <id>_online=1): the anti-cheat then sees the author's name, not the
//     maintainer's, and the user chose the risk.
//   - Developer folder (developer mode; nightly builds only, compiled out of a stable one): a mod built in the folder
//     the user named as theirs ([mods] developer_mode=1, developer_folder=<a folder of mod folders, such as a mod
//     project's build\mods\Release>) loads straight from there without its file's approval, so each rebuild runs at the
//     next launch. Offline only, whatever its signature and "Allow online"; still labelled third-party.
//   - Refused: anything else; the game then runs with its identity alone (the layer only logs).
// A mod whose mod.json says "patchesGameCode": true (it changes the game's own code or memory, beyond the API calls
// the core's services observe) is refused in every launch an anti-cheat protects, whatever its tier, signature or
// "Allow online": nothing overrides it. It is never curated (may_be_curated). The core's own hooking services stay
// first-party only, as before (host_services.cpp): the tier says what the mod does by its own means.
#pragma once

#include <string>
#include <vector>

#include "source_link.h"

namespace simqvfr::mod_api {

// The maintainer's code-signing certificates (SHA-1 thumbprints, as package.ps1 -CertificateThumbprint): a renewed
// certificate is added here, an old one kept while builds signed with it are in use.
bool official_thumbprint(const std::wstring& thumbprint);

// A mod id the package itself ships (its folder under mods\): "scs", "xplane", "ace". The id alone proves nothing: anyone can
// write it in a mod.json. A mod counts as first-party only when its file is the package's own (shipped_by_package) or
// carries the maintainer's signature (Official).
bool first_party_mod(const std::wstring& id);

// Whether the mod DLL at `dllPath` (<package>\mods\<id>\<dll>) is the very file the package shipped: its SHA-256
// (`sha256`) is the one the package's own SHA256.txt (<package>\SHA256.txt, which Add a mod never writes) lists for
// mods/<id>/<dll>. A build tree has no SHA256.txt: there the path decides, as before.
bool shipped_by_package(const std::wstring& dllPath, const std::string& sha256);


// What the core found out about a mod's file.
struct ModFacts {
    bool signatureTrusted = false;  // Windows trusts its Authenticode signature
    std::wstring signer;            // the signing certificate's name; empty: unsigned or unknown
    std::wstring thumbprint;        // the signing certificate's SHA-1, uppercase hex; empty: unsigned or unknown
    std::string sha256;             // the file's SHA-256, lowercase hex; empty: it couldn't be read
};

// The user's approval of a mod, from [mods] of sim-qvfr.ini: <id>_sha256 and <id>_online.
struct ModApproval {
    std::string sha256;   // the approved file's SHA-256; empty: never approved
    bool online = false;  // "Allow online": it may load in a launch an anti-cheat protects
    // The certificate the approved file was signed with (its SHA-1 thumbprint, uppercase hex; [mods] <id>_signer);
    // empty: it wasn't signed. See kSignedUpdatesKeepApproval.
    std::wstring signer;
};

// The re-approval rule for a changed (updated) community mod: a file signed (Windows trusting the signature) with the
// same certificate as the approved one keeps the approval, Allow online included (same certificate, same author:
// Willie's decision, 2026-11-30). An unsigned mod, or one signed by another certificate, is approved again. false
// would make every changed file need the user's approval again.
inline constexpr bool kSignedUpdatesKeepApproval = true;

struct TrustInput {
    ModFacts mod;
    ModApproval approval;
    bool coreOfficial = false;   // the core DLL itself is officially signed (a release), not a development build
    bool firstPartyPath = false; // a first-party id and the package's own file (shipped_by_package)
    bool onlineLaunch = false;   // the game's anti-cheat protects this launch
    bool developerFolder = false; // developer mode: the file is in the user's developer folder (developer_folder)
    bool patchesGameCode = false; // its mod.json's "patchesGameCode" (manifest_patches_game_code)
    bool firstPartyId = false;    // its id is one of Sim-QVFR's own mods' (first_party_mod)
    bool modAddedGame = false;    // it is the mod of a game a mod.json adds (games/game.h mod_game): never first-party
    bool manifestUnreadable = false;  // its mod.json couldn't be read or parsed (read_manifest_flags)
    // Other DLLs in its folder (which Windows would load with it) not signed by its own certificate: the first one's
    // name, for the log; empty: none (foreign_companion_dll; looked at for an online launch).
    std::string foreignCompanion;
};

enum class ModTrust { Official, FirstPartyUnsignedBuild, Community, Refused };

struct TrustVerdict {
    ModTrust trust = ModTrust::Refused;
    std::string why;  // for the log: what it is, or why it was refused
};

TrustVerdict decide_mod_trust(const TrustInput& in);

// Whether the mod.json in `modFolder` says "patchesGameCode": true. False when it doesn't, or can't be read.
bool manifest_patches_game_code(const std::wstring& modFolder);
// The mod.json in `modFolder` read once: whether it could be read and parsed, and its "patchesGameCode".
struct ManifestFlags {
    bool readable = false;
    bool patchesGameCode = false;
};
ManifestFlags read_manifest_flags(const std::wstring& modFolder);
// The files in `dllPath`'s folder, other than it, that Windows could load as code with it: a .dll, or any file that
// starts with "MZ" (an import table may name any file). `listed` false: the folder couldn't be listed.
std::vector<std::wstring> companion_files(const std::wstring& dllPath, bool& listed);
// The first of those that isn't signed (Windows trusting the signature) with the certificate `thumbprint`: its file
// name; empty when there is none (or `thumbprint` is empty and there are no others); "(the folder can't be listed)"
// when it can't be looked at. Windows loads a mod's imports from its own folder, so online they must be its author's.
std::wstring foreign_companion_dll(const std::wstring& dllPath, const std::wstring& thumbprint);
// Whether a mod may ever be listed as Verified / curated by Sim-QVFR: never one that patches game code.
inline bool may_be_curated(bool patchesGameCode) { return !patchesGameCode; }
// "patches game code" for the log and reports, or "".
inline const char* tier_label(bool patchesGameCode) { return patchesGameCode ? "patches game code" : ""; }

// The label the log and the report use ("official", "first-party, unsigned build", "third-party", "refused").
const char* trust_label(ModTrust trust);

// The approval of mod `id` in `ini` ([mods] <id>_sha256, <id>_online).
ModApproval read_mod_approval(const std::wstring& ini, const std::wstring& id);
// Writes it (the launcher, when the user approves a mod). An empty sha256 takes the approval away.
bool write_mod_approval(const std::wstring& ini, const std::wstring& id, const ModApproval& approval);

// Developer mode ([mods] developer_mode=1 and developer_folder in `ini`): the folder whose mod folders load without
// approval, offline only. Empty when it is off, the folder isn't a full path to one that exists, or this isn't a
// nightly build (SIM_QVFR_NIGHTLY: a stable build never has it).
std::wstring developer_folder(const std::wstring& ini);
// The same from the ini the core and launcher read approvals from: SIM_QVFR_INI, else sim-qvfr.ini beside this module.
std::wstring developer_folder();
// Whether developer mode is compiled in (a nightly build).
bool developer_mode_built();
// Whether the file at `path` lies in `folder` (developer_folder's; empty: no).
bool in_developer_folder(const std::wstring& path, const std::wstring& folder);

// Sim-QVFR's own mods updated from its own releases (launcher/mod_update.h) on a build that isn't signed: the update
// is no longer the file the package's SHA256.txt lists, so the updater records its hash ([mods] <id>_update_sha256, up
// to kFirstPartyUpdatesKept, comma-separated, newest last) after checking it against the release's own SHA256.txt; the
// core then takes it as the package's. Only for a first-party id (first_party_mod): never a community mod's.
inline constexpr int kFirstPartyUpdatesKept = 4;
bool recorded_first_party_update(const std::wstring& ini, const std::wstring& id, const std::string& sha256);
bool record_first_party_update(const std::wstring& ini, const std::wstring& id, const std::string& sha256);

// Safe mode (launcher/safe_mode.h): the environment variable naming the community mods (their ids, comma-separated)
// the launcher leaves out of one launch, after two crashes in a row with them.
inline constexpr wchar_t kSafeModeEnv[] = L"SIM_QVFR_SAFE_MODE";
// Whether `value` (kSafeModeEnv's) names mod `id`, which isn't first-party: a first-party mod is never left out.
bool safe_mode_names(const std::wstring& value, const wchar_t* id, bool firstParty);
// The same for this process's kSafeModeEnv.
bool safe_mode_skips(const wchar_t* id, bool firstParty);

// The file's signature and SHA-256. Offline: only certificates Windows already has are used (no fetch from the game's
// process), and revocation isn't checked.
ModFacts read_mod_facts(const std::wstring& path);
// Whether the module holding `addressInModule` (the core) is officially signed.
bool module_officially_signed(const void* addressInModule);

}  // namespace simqvfr::mod_api
