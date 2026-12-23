// mod_api_test: the trust rules, the patching services and the "patches game code" tier, a mod made for a newer
// core, and a community mod in a launch its game's anti-cheat protects.

#include "common.h"

namespace mod_api_test_impl {

// The trust rules (mod_api/mod_trust.h, option A): official only by the pinned certificate; a third-party mod only
// with the user's approval of that exact file; online (an anti-cheat running) only with its author's own trusted
// signature and the user's Allow online; nothing in an unsigned build lends a signature.
void trust_rules() {
    using simqvfr::mod_api::decide_mod_trust;
    using simqvfr::mod_api::ModTrust;
    using simqvfr::mod_api::TrustInput;
    const std::string hash(64, 'a'), other(64, 'b');
    const std::wstring official = L"4683DA63C881A76D5A1E803751B481F621ADF9C1";
    const std::wstring author = L"0123456789ABCDEF0123456789ABCDEF01234567";

    check(simqvfr::mod_api::official_thumbprint(official) &&
              simqvfr::mod_api::official_thumbprint(L"4683da63c881a76d5a1e803751b481f621adf9c1") &&
              !simqvfr::mod_api::official_thumbprint(author) && !simqvfr::mod_api::official_thumbprint(L""),
          "trust: only the pinned certificate is official");

    TrustInput in;
    in.mod.sha256 = hash;
    in.mod.signatureTrusted = true;
    in.mod.thumbprint = official;
    in.coreOfficial = true;
    in.firstPartyId = true;  // one of Sim-QVFR's own mod ids (under a community id: online_path_fails_closed)
    check(decide_mod_trust(in).trust == ModTrust::Official, "trust: the maintainer's signature is official");
    in.onlineLaunch = true;
    check(decide_mod_trust(in).trust == ModTrust::Official, "trust: and official online too, without an approval");

    // Someone else's DLL, even in the official mod's folder of a signed release: never official.
    TrustInput c;
    c.mod.sha256 = hash;
    c.coreOfficial = true;
    c.firstPartyPath = true;
    check(decide_mod_trust(c).trust == ModTrust::Refused, "trust: an unsigned DLL in a signed release isn't first-party");
    c.mod.signatureTrusted = true;
    c.mod.thumbprint = author;
    c.mod.signer = L"Some Author";
    check(decide_mod_trust(c).trust == ModTrust::Refused, "trust: another signer, not approved: refused");
    // A trust check that Windows failed can't pass for official because of a copied thumbprint.
    TrustInput forged = c;
    forged.mod.signatureTrusted = false;
    forged.mod.thumbprint = official;
    check(decide_mod_trust(forged).trust == ModTrust::Refused, "trust: the pinned thumbprint without a trusted signature isn't official");

    c.approval.sha256 = other;
    check(decide_mod_trust(c).trust == ModTrust::Refused &&
              decide_mod_trust(c).why.find("changed") != std::string::npos,
          "trust: a file changed since it was approved is refused");
    c.approval.sha256 = hash;
    const auto community = decide_mod_trust(c);
    check(community.trust == ModTrust::Community && community.why.find("not made by Sim-QVFR") != std::string::npos &&
              community.why.find("Some Author") != std::string::npos,
          "trust: approved, it loads as third-party, named by its author");

    c.onlineLaunch = true;
    check(decide_mod_trust(c).trust == ModTrust::Refused, "trust: online needs the user's Allow online");
    c.approval.online = true;
    check(decide_mod_trust(c).trust == ModTrust::Community, "trust: author-signed + Allow online: it loads online");
    c.mod.signatureTrusted = false;
    c.mod.signer.clear();
    c.mod.thumbprint.clear();
    check(decide_mod_trust(c).trust == ModTrust::Refused, "trust: unsigned never loads online, whatever the user allowed");
    c.onlineLaunch = false;
    check(decide_mod_trust(c).trust == ModTrust::Community, "trust: unsigned but approved loads offline");

    // An update (a changed file) of an approved community mod: approved again only by the user, unless its author signed
    // it with the certificate of the approved file (kSignedUpdatesKeepApproval).
    {
        TrustInput u;
        u.mod.sha256 = other;  // the update
        u.mod.signatureTrusted = true;
        u.mod.thumbprint = author;
        u.mod.signer = L"Some Author";
        u.approval.sha256 = hash;  // the approved file
        u.approval.signer = author;
        const auto kept = decide_mod_trust(u);
        check(kept.trust == (simqvfr::mod_api::kSignedUpdatesKeepApproval ? ModTrust::Community : ModTrust::Refused),
              "trust: an update signed by the approved file's author keeps the approval (the rule as set)");
        if (simqvfr::mod_api::kSignedUpdatesKeepApproval)
            check(kept.why.find("an update signed by the author") != std::string::npos, "trust: and the log says why");
        u.mod.thumbprint = L"1111111111111111111111111111111111111111";
        check(decide_mod_trust(u).trust == ModTrust::Refused, "trust: an update signed by someone else: approve it again");
        u.mod.thumbprint = author;
        u.mod.signatureTrusted = false;  // Windows doesn't trust the signature (or it is unsigned)
        check(decide_mod_trust(u).trust == ModTrust::Refused, "trust: an untrusted signature never keeps the approval");
        u.mod.signatureTrusted = true;
        u.approval.signer.clear();  // the approved file was unsigned
        check(decide_mod_trust(u).trust == ModTrust::Refused, "trust: an approval of an unsigned file never follows a signer");
        u.approval.signer = author;
        u.onlineLaunch = true;
        check(decide_mod_trust(u).trust == ModTrust::Refused, "trust: a kept approval still needs Allow online online");
        u.approval.online = true;
        check(decide_mod_trust(u).trust ==
                  (simqvfr::mod_api::kSignedUpdatesKeepApproval ? ModTrust::Community : ModTrust::Refused),
              "trust: and with it, the signed update runs online");
    }
    {  // the approval's signer is kept in the ini, and taken away with the approval
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring ini = std::wstring(temp) + L"sqvfr-approval-signer-test.ini";
        DeleteFileW(ini.c_str());
        simqvfr::mod_api::ModApproval a;
        a.sha256 = hash;
        a.signer = author;
        check(simqvfr::mod_api::write_mod_approval(ini, L"cool", a) &&
                  simqvfr::mod_api::read_mod_approval(ini, L"cool").signer == author,
              "trust: the approved file's signer is saved and read");
        simqvfr::mod_api::write_mod_approval(ini, L"cool", {});
        check(simqvfr::mod_api::read_mod_approval(ini, L"cool").signer.empty(), "trust: taking the approval back clears it");
        DeleteFileW(ini.c_str());
    }

    // An unsigned build (development, nightly): the package's own mods, offline only.
    TrustInput dev;
    dev.mod.sha256 = hash;
    dev.firstPartyPath = true;
    check(decide_mod_trust(dev).trust == ModTrust::FirstPartyUnsignedBuild, "trust: an unsigned build loads its own mods");
    dev.onlineLaunch = true;
    check(decide_mod_trust(dev).trust == ModTrust::Refused, "trust: but not while an anti-cheat runs");
    dev.onlineLaunch = false;
    dev.firstPartyPath = false;
    check(decide_mod_trust(dev).trust == ModTrust::Refused, "trust: and only its own (another path needs approval)");
    dev.mod.sha256.clear();
    dev.firstPartyPath = true;
    check(decide_mod_trust(dev).trust == ModTrust::Refused, "trust: a file that can't be read is refused");

    // Developer mode: a build in the developer's folder loads without approval, offline only, still third-party.
    {
        TrustInput d;
        d.mod.sha256 = hash;
        d.developerFolder = true;
        const auto offline = decide_mod_trust(d);
        check(offline.trust == ModTrust::Community && offline.why.find("developer folder") != std::string::npos,
              "trust: developer mode loads the developer's build without approval, as third-party");
        d.onlineLaunch = true;
        check(decide_mod_trust(d).trust == ModTrust::Refused, "trust: developer mode never runs online");
        d.approval.sha256 = hash;
        d.approval.online = true;
        d.mod.signatureTrusted = true;
        d.mod.thumbprint = author;
        d.mod.signer = L"Some Author";
        check(decide_mod_trust(d).trust == ModTrust::Refused,
              "trust: not even signed, approved and allowed online, from the developer folder");
        d.mod.thumbprint = official;
        d.firstPartyId = true;
        check(decide_mod_trust(d).trust == ModTrust::Refused, "trust: the maintainer's signature from there: never online");
        d.onlineLaunch = false;
        check(decide_mod_trust(d).trust == ModTrust::Official, "trust: the maintainer's signature stays official there offline");
    }
    {  // the folder setting: nightly builds only, a full path to a folder that exists; files inside it
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path root = fs::path(tmp) / L"sim-qvfr-devmode-test";
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root / L"build" / L"mods" / L"Release" / L"mymod", ec);
        const std::wstring ini = (root / L"sim-qvfr.ini").wstring();
        const std::wstring folder = (root / L"build" / L"mods" / L"Release").wstring();
        WritePrivateProfileStringW(L"mods", L"developer_folder", folder.c_str(), ini.c_str());
        check(simqvfr::mod_api::developer_folder(ini).empty(), "developer mode: off unless developer_mode=1");
        WritePrivateProfileStringW(L"mods", L"developer_mode", L"1", ini.c_str());
        const std::wstring got = simqvfr::mod_api::developer_folder(ini);
        {
            check(!got.empty(), "developer mode: on in every build (stable too), the folder named");
            const std::wstring dll = (fs::path(folder) / L"mymod" / L"sim-qvfr-mymod.dll").wstring();
            check(simqvfr::mod_api::in_developer_folder(dll, got), "developer mode: a mod built in it is in it");
            check(!simqvfr::mod_api::in_developer_folder((root / L"other" / L"x.dll").wstring(), got) &&
                      !simqvfr::mod_api::in_developer_folder(folder + L"-other\\x.dll", got) &&
                      !simqvfr::mod_api::in_developer_folder(dll, L""),
                  "developer mode: a file elsewhere (or a folder that only starts the same) isn't");
            WritePrivateProfileStringW(L"mods", L"developer_folder", L"relative\\folder", ini.c_str());
            check(simqvfr::mod_api::developer_folder(ini).empty(), "developer mode: a relative folder is no folder");
            WritePrivateProfileStringW(L"mods", L"developer_folder", (root / L"missing").wstring().c_str(), ini.c_str());
            check(simqvfr::mod_api::developer_folder(ini).empty(), "developer mode: a folder that isn't there is none");
        }
        fs::remove_all(root, ec);
    }

    // First-party is the package's own file, not the id: shipped_by_package checks the package's SHA256.txt.
    {
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path package = fs::path(tmp) / L"sim-qvfr-shipped-test";
        std::error_code ec;
        fs::remove_all(package, ec);
        fs::create_directories(package / L"mods" / L"scs", ec);
        const std::wstring dll = (package / L"mods" / L"scs" / L"sim-qvfr-scs.dll").wstring();
        check(simqvfr::mod_api::shipped_by_package(dll, hash), "shipped: a build tree (no SHA256.txt) goes by the path");
        {
            std::ofstream list(package / L"SHA256.txt", std::ios::binary);
            list << "ABC" << std::string(61, '0') << "  sim-qvfr-launcher.exe\r\n" << hash << "  mods/scs/sim-qvfr-scs.dll\r\n";
        }
        check(simqvfr::mod_api::shipped_by_package(dll, hash), "shipped: the hash the package lists is ours");
        check(!simqvfr::mod_api::shipped_by_package(dll, other), "shipped: another file in its place isn't");
        check(!simqvfr::mod_api::shipped_by_package((package / L"mods" / L"scs" / L"other.dll").wstring(), hash),
              "shipped: a file the package doesn't list isn't");
        check(!simqvfr::mod_api::shipped_by_package((package / L"x" / L"scs" / L"sim-qvfr-scs.dll").wstring(), hash),
              "shipped: only under mods\\");
        fs::remove_all(package, ec);
    }

    // Approvals in [mods].
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring ini = std::wstring(temp) + L"sim-qvfr-mod-trust-test.ini";
    DeleteFileW(ini.c_str());
    simqvfr::mod_api::ModApproval a;
    a.sha256 = hash;
    a.online = true;
    check(simqvfr::mod_api::write_mod_approval(ini, L"demo", a), "trust: an approval is written");
    const auto back = simqvfr::mod_api::read_mod_approval(ini, L"demo");
    check(back.sha256 == hash && back.online, "trust: and read back");
    check(simqvfr::mod_api::read_mod_approval(ini, L"other").sha256.empty(), "trust: another mod isn't approved");
    WritePrivateProfileStringW(L"mods", L"bad_sha256", L"not-a-hash", ini.c_str());
    check(simqvfr::mod_api::read_mod_approval(ini, L"bad").sha256.empty(), "trust: a malformed hash approves nothing");
    a.sha256.clear();
    simqvfr::mod_api::write_mod_approval(ini, L"demo", a);
    const auto gone = simqvfr::mod_api::read_mod_approval(ini, L"demo");
    check(gone.sha256.empty() && !gone.online, "trust: an approval taken away takes Allow online with it");
    DeleteFileW(ini.c_str());

    // This test program: unsigned, readable.
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const auto facts = simqvfr::mod_api::read_mod_facts(self);
    check(facts.sha256.size() == 64 && !facts.signatureTrusted && facts.thumbprint.empty(),
          "trust: an unsigned file's facts: its hash, no signature");
    check(!simqvfr::mod_api::module_officially_signed(reinterpret_cast<const void*>(&trust_rules)),
          "trust: a test build isn't officially signed");
}

// The patching services (mod_ext.h sqvfr.game_code) only for a table the core marked first-party: a community mod's
// table, or a copy a mod made of a first-party one, gets null; a name or version the core hasn't, null too.
void game_code_first_party_only() {
    using simqvfr::mod_api::first_party_host;
    using simqvfr::mod_api::mark_first_party;
    static SqvfrHost community = simqvfr::mod_api::host_table();
    community.modId = "community";
    check(!first_party_host(&community) &&
              !community.extension(&community, SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION),
          "a community mod gets no game-code services");
    static SqvfrHost own = simqvfr::mod_api::host_table();
    own.modId = "own";
    mark_first_party(&own);
    const auto* code =
        static_cast<const SqvfrExtGameCode*>(own.extension(&own, SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION));
    check(code && code->size == sizeof(SqvfrExtGameCode) && code->hook && code->code_write && code->vtable_slot &&
              code->hook_create && code->readable,
          "a first-party mod gets them");
    if (code) {
        check(code->module_base() != 0 && std::strcmp(code->hook_status_name(0), "MH_OK") == 0, "they answer");
        int local = 0;
        check(code->readable(&local, sizeof(local)) == 1 && code->readable(nullptr, 4) == 0, "readable");
    }
    SqvfrHost forged = own;  // a mod's own copy of a first-party table
    check(!forged.extension(&forged, SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION),
          "a copy of a first-party table isn't first-party");
    check(!own.extension(&own, SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION + 1) &&
              !own.extension(&own, "sqvfr.nothing", 1) && !own.extension(&own, nullptr, 1),
          "another version, an unknown name: none");
}

}  // namespace mod_api_test_impl

using namespace mod_api_test_impl;

// The "patches game code" tier (mod.json "patchesGameCode"): never while an anti-cheat runs, whatever else the mod is;
// offline it loads as its tier says, the log saying it patches game code; never curated.
void patches_game_code_tier() {
    using simqvfr::mod_api::decide_mod_trust;
    using simqvfr::mod_api::ModTrust;
    using simqvfr::mod_api::TrustInput;
    const std::string hash(64, 'a');
    TrustInput c;
    c.mod.sha256 = hash;
    c.mod.signatureTrusted = true;
    c.mod.thumbprint = L"0123456789ABCDEF0123456789ABCDEF01234567";
    c.mod.signer = L"Some Author";
    c.approval.sha256 = hash;
    c.approval.online = true;
    c.patchesGameCode = true;
    const auto offline = decide_mod_trust(c);
    check(offline.trust == ModTrust::Community && offline.why.find("patches game code") != std::string::npos,
          "tier: approved, a mod that patches game code loads offline, and the log says it patches game code");
    c.onlineLaunch = true;
    const auto online = decide_mod_trust(c);
    check(online.trust == ModTrust::Refused && online.why.find("patches game code") != std::string::npos,
          "tier: never while an anti-cheat runs, even signed and allowed online");
    TrustInput official = c;
    official.mod.thumbprint = L"4683DA63C881A76D5A1E803751B481F621ADF9C1";
    official.coreOfficial = true;
    check(decide_mod_trust(official).trust == ModTrust::Refused, "tier: not even an official one");
    TrustInput developer = c;
    developer.developerFolder = true;
    developer.onlineLaunch = false;
    check(decide_mod_trust(developer).trust == ModTrust::Community, "tier: a developer's own build, offline: as before");
    c.patchesGameCode = false;
    check(decide_mod_trust(c).trust == ModTrust::Community && decide_mod_trust(c).why.find("patches") == std::string::npos,
          "tier: the same mod without the flag runs online as allowed");
    check(!simqvfr::mod_api::may_be_curated(true) && simqvfr::mod_api::may_be_curated(false),
          "tier: never curated");

    // mod.json's flag, as the core reads it beside the DLL.
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / L"sqvfr-tier-test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    const auto manifest = [&](const char* text) {
        std::ofstream(dir / L"mod.json", std::ios::binary) << text;
        return simqvfr::mod_api::manifest_patches_game_code(dir.wstring());
    };
    check(manifest(R"({"id":"x","patchesGameCode":true})"), "tier: the core reads patchesGameCode");
    check(!manifest(R"({"id":"x","patchesGameCode":false})") && !manifest(R"({"id":"x"})") &&
              !manifest(R"({"id":"x","patchesGameCode":"yes"})") && !manifest("not json"),
          "tier: false, absent, not a bool or no JSON: not that tier");
    std::filesystem::remove_all(dir, ec);
    check(!simqvfr::mod_api::manifest_patches_game_code(dir.wstring()), "tier: no mod.json: not that tier");
}

// A mod made for a newer Sim-QVFR (mod.json minSimQvfr): the core refuses it at load, before the trust check, with the
// launcher's comparison (version_compare.h); a development core ("dev") and a mod without a floor load as before.
void core_refuses_newer_mods() {
    namespace fs = std::filesystem;
    using simqvfr::mod_api::mod_needs_newer_core;
    const fs::path dir = fs::temp_directory_path() / L"sqvfr-floor-test" / L"later";
    std::error_code ec;
    fs::remove_all(dir.parent_path(), ec);
    fs::create_directories(dir);
    std::ofstream(dir / L"mod.json", std::ios::binary) << R"({"id":"later","version":"1.0.0","minSimQvfr":"2.1.0","dll":"later.dll"})";
    std::ofstream(dir / L"later.dll", std::ios::binary) << "not loaded";
    const std::string why = mod_needs_newer_core(dir.wstring(), L"2.0.0-nightly (abc1234)");
    check(why.find("2.1.0") != std::string::npos && why.find("2.0.0-nightly") != std::string::npos,
          "floor: a mod that needs 2.1.0 on a 2.0.0-nightly core: refused, both versions said");
    check(mod_needs_newer_core(dir.wstring(), L"2.1.0").empty() && mod_needs_newer_core(dir.wstring(), L"2.1.1-nightly").empty() &&
              mod_needs_newer_core(dir.wstring(), L"dev").empty(),
          "floor: a core as new or newer, or a development core: loads");
    simqvfr::mod_api::TrustVerdict verdict;
    std::string loadWhy;
    const auto refused = simqvfr::mod_api::load_checked_mod((dir / L"later.dll").wstring(), L"later",
                                                            (dir.parent_path() / L"sim-qvfr.ini").wstring(), nullptr, false,
                                                            false, verdict, loadWhy, L"2.0.0-nightly (abc1234)");
    check(!refused && loadWhy.find("needs Sim-QVFR 2.1.0") != std::string::npos && verdict.why == loadWhy,
          "floor: load_checked_mod refuses it before the trust check, the reason for the log");
    std::ofstream(dir / L"mod.json", std::ios::binary) << R"({"id":"later","version":"1.0.0","dll":"later.dll"})";
    check(mod_needs_newer_core(dir.wstring(), L"2.0.0").empty(), "floor: none in mod.json: any core");
    // One of Sim-QVFR's own mods older than this core runs (version_compare.h first_party_mod_floor: LMU 1.0.1 since
    // 2.0.2): refused whatever the core's version; the floor's release and newer load.
    std::ofstream(dir / L"mod.json", std::ios::binary) << R"({"id":"lmu","version":"1.0.0","dll":"later.dll"})";
    const std::string old = mod_needs_newer_core(dir.wstring(), L"2.0.2");
    check(old.find("lmu mod 1.0.1") != std::string::npos && old.find("this is 1.0.0") != std::string::npos &&
              !mod_needs_newer_core(dir.wstring(), L"dev").empty(),
          "mod floor: LMU mod 1.0.0 refused, the floor and its version said");
    std::ofstream(dir / L"mod.json", std::ios::binary) << R"({"id":"lmu","version":"1.0.1","dll":"later.dll"})";
    check(mod_needs_newer_core(dir.wstring(), L"2.0.2").empty(), "mod floor: LMU mod 1.0.1 loads");
    check(simqvfr::mod_older_than_floor(L"lmu", L"1.0.0") && !simqvfr::mod_older_than_floor(L"lmu", L"1.0.1") &&
              !simqvfr::mod_older_than_floor(L"lmu", L"1.1.0") && !simqvfr::mod_older_than_floor(L"ace", L"1.0.0") &&
              !simqvfr::mod_older_than_floor(L"lmu", L"dev"),
          "mod floor: only LMU below 1.0.1; other mods and unversioned ones never");
    fs::remove_all(dir.parent_path(), ec);
}

// A community mod in a launch its game's anti-cheat protects (README.md section 9): the gate (games/game.h
// anticheat_gate, as adapters.cpp uses it) and the trust check (mod_trust.h), every combination.
void online_path_for_community_mods() {
    using simqvfr::games::anticheat_gate;
    using simqvfr::mod_api::decide_mod_trust;
    using simqvfr::mod_api::ModTrust;
    using simqvfr::mod_api::TrustInput;
    // Sim-QVFR's own games, as before: guarded while the anti-cheat runs unless chosen with a bootstrapper; the mod is
    // judged online exactly when the anti-cheat runs.
    for (int running = 0; running < 2; ++running)
        for (int chosen = 0; chosen < 2; ++chosen)
            for (int start = 0; start < 2; ++start) {
                const auto g = anticheat_gate(running != 0, chosen != 0, start != 0, false);
                check(g.guarded == (running && !(chosen && start)) && g.online == (running != 0),
                      "anti-cheat gate: Sim-QVFR's own games unchanged");
            }
    // A mod-added game: the same guard; through its bootstrapper it is judged online even before the process shows.
    check(anticheat_gate(true, false, true, true).guarded, "a mod's game: the anti-cheat runs, not chosen: only logs");
    check(anticheat_gate(true, true, false, true).guarded, "a mod's game without antiCheatStart: only logs, chosen or not");
    check(!anticheat_gate(true, true, true, true).guarded && anticheat_gate(true, true, true, true).online,
          "a mod's game run with its anti-cheat: its mod judged online");
    check(!anticheat_gate(false, true, true, true).guarded && anticheat_gate(false, true, true, true).online,
          "through the bootstrapper before the anti-cheat shows: still judged online (fails closed)");
    check(!anticheat_gate(false, false, true, true, true).online,
          "the launcher's direct start of a mod's game, no anti-cheat seen: offline");

    // The trust check online: only approved + signed by its author + Allow online + no game-code patching.
    const std::string hash(64, 'a');
    const std::wstring author = L"0123456789ABCDEF0123456789ABCDEF01234567";
    for (int signedByAuthor = 0; signedByAuthor < 2; ++signedByAuthor)
        for (int allowOnline = 0; allowOnline < 2; ++allowOnline)
            for (int patches = 0; patches < 2; ++patches)
                for (int online = 0; online < 2; ++online) {
                    TrustInput in;
                    in.mod.sha256 = hash;
                    in.mod.signatureTrusted = signedByAuthor != 0;
                    in.mod.thumbprint = signedByAuthor ? author : L"";
                    in.mod.signer = signedByAuthor ? L"Some Author" : L"";
                    in.approval.sha256 = hash;
                    in.approval.online = allowOnline != 0;
                    in.patchesGameCode = patches != 0;
                    in.onlineLaunch = online != 0;
                    in.coreOfficial = true;
                    const bool runs = decide_mod_trust(in).trust == ModTrust::Community;
                    const bool expected = online ? (signedByAuthor && allowOnline && !patches) : true;
                    check(runs == expected, "online path: signed x Allow online x patchesGameCode x anti-cheat");
                }
    {  // never online: the developer folder, or a file changed since its approval, or Allow online taken back
        TrustInput in;
        in.mod.sha256 = hash;
        in.mod.signatureTrusted = true;
        in.mod.thumbprint = author;
        in.approval.sha256 = hash;
        in.approval.online = true;
        in.onlineLaunch = true;
        in.developerFolder = true;
        check(decide_mod_trust(in).trust == ModTrust::Refused, "online path: never from the developer folder");
        in.developerFolder = false;
        in.approval.sha256 = std::string(64, 'b');
        check(decide_mod_trust(in).trust == ModTrust::Refused, "online path: a changed, unapproved file fails closed");
        in.approval.sha256 = hash;
        in.approval.online = false;
        check(decide_mod_trust(in).trust == ModTrust::Refused, "online path: Allow online taken back fails closed");
    }
    // Willie's decision: an update signed with the approved file's certificate keeps the approval and
    // Allow online (trust_rules tests the update itself).
    check(simqvfr::mod_api::kSignedUpdatesKeepApproval, "signed updates keep their approval (as decided)");
}
