// Offline check of the launcher's update check (update_check.h) and install (install.h): versions compared, the
// newest release, the hash lists, a staged release installed into a folder and put back on a failure.
#include "lang.h"  // before the kit: its parameter names would hide the kit's globals
#include "launcher_test_kit.h"
#include "launcher/game_picker.h"
#include "launcher/mod_catalog.h"
#include "launcher/mod_update.h"
#include "launcher/zip_reader.h"
#include "mod_api/mod_trust.h"
#include "sha256_file.h"
#include <cstdlib>
#include <utility>
#include <vector>

#include <miniz.h>

namespace {

// A zip of `entries` (name, bytes; a name ending in '/' is a folder) written to `file` by miniz's writer, so the tests
// need no binary fixture. False when miniz refuses a name.
bool write_zip(const fs::path& file, const std::vector<std::pair<std::string, std::string>>& entries) {
    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, 0))
        return false;
    bool ok = true;
    for (const auto& [name, bytes] : entries)
        ok = ok && mz_zip_writer_add_mem(&zip, name.c_str(), bytes.data(), bytes.size(), MZ_DEFAULT_LEVEL);
    void* data = nullptr;
    size_t size = 0;
    ok = ok && mz_zip_writer_finalize_heap_archive(&zip, &data, &size);
    if (ok) {
        std::ofstream out(file, std::ios::binary);
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        ok = out.good();
    }
    mz_free(data);
    mz_zip_writer_end(&zip);
    return ok;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    folder = temp_path(L"simqvfr-launcher-install-test");
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder);

    // The update check (update_check.h): versions compared by their numbers, the newest release in GitHub's list.
    {
        check(compare_versions(L"v2026.11.3.3-alpha", L"2026.11.3.3-alpha (1a2b3c4)") == 0 &&
                  compare_versions(L"v2026.11.4.1-alpha", L"2026.11.3.3-alpha (1a2b3c4)") > 0 &&
                  compare_versions(L"v2026.11.3.10-alpha", L"v2026.11.3.9-alpha") > 0 &&
                  compare_versions(L"v2026.11.3", L"2026.11.3.1") < 0 && compare_versions(L"v2027.1.1.1", L"dev") == 0,
              "update: versions by their numbers, a suffix or commit ignored, 10 after 9");
        check(known_version(L"2026.11.3.3-alpha (abc)") && !known_version(L"dev") && !known_version(L""),
              "update: a development build has no version to compare");
        check(skipped_release(L"v1.2.0-beta", L"1.2.0-beta") && skipped_release(L"v1.2.0-beta", L"v1.2.0-beta") &&
                  !skipped_release(L"v1.2.1-beta", L"1.2.0-beta") && !skipped_release(L"v1.2.0-beta", L"") &&
                  !skipped_release(L"dev", L"dev"),
              "update: a skipped release is that version only; a newer one, or none skipped, is offered");
        const auto zip = [](const char* name) {
            return std::string(R"("assets": [{"name": ")") + name +
                   R"(", "size": 3, "digest": "sha256:00", "browser_download_url": "u"}])";
        };
        const std::string releases = std::string("[") +
            R"({"tag_name": "v1.1.0-sim-qvfr-beta", "html_url": "draft", "draft": true, )" + zip("sim-qvfr-1.1.0.zip") + "}," +
            R"({"tag_name": "v1.0.0-sim-qvfr-beta", "html_url": "a", "draft": false, "prerelease": true, )" +
            zip("sim-qvfr-1.0.0.zip") + "}," +
            R"({"tag_name": "v1.0.1-sim-qvfr-beta", "html_url": "https://github.com/Williem3/Sim-QVFR/releases/tag/v1.0.1-sim-qvfr-beta",
                "draft": false, "prerelease": true, )" + zip("sim-qvfr-1.0.1.zip") + "}," +
            R"({"tag_name": "v2026.11.4.1-alpha", "html_url": "old", "draft": false, "prerelease": true, )" +
            zip("ace-quadview-2026.11.4.1-alpha.zip") + "}," +
            R"({"tag_name": "v1.2.0", "html_url": "notes only", "draft": false})" + "]";
        Release release;
        check(newest_release(releases, release) && release.tag == L"v1.0.1-sim-qvfr-beta" &&
                  release.url == L"https://github.com/Williem3/Sim-QVFR/releases/tag/v1.0.1-sim-qvfr-beta",
              "update: the highest Sim-QVFR release that isn't a draft, pre-releases counted; the old ace-quadview "
              "alphas and releases without a package ignored");
        check(!newest_release("[]", release) && !newest_release("{\"message\": \"rate limited\"}", release) &&
                  !newest_release("not json", release) && !newest_release(R"([{"tag_name": "v1", "draft": true}])", release),
              "update: no release in an empty list, an error answer, garbage or drafts only");

        // The nightly channel (update_check.h Channel): each launcher looks only at its own channel's packages, and a
        // nightly's date makes a later nightly of the same release newer.
        check(compare_versions(L"v1.3.0-nightly.20261125", L"1.3.0-nightly.20261124 (abc1234)") > 0 &&
                  compare_versions(L"v1.3.0-nightly.20261124", L"1.3.0-nightly.20261124 (abc1234)") == 0 &&
                  compare_versions(L"v1.4.0-nightly.20261101", L"1.3.0-nightly.20261124") > 0 &&
                  compare_versions(L"v1.3.0-beta", L"1.3.0") == 0 && compare_versions(L"1.3.0 (abc)-nightly.5", L"1.3.0") == 0,
              "update: a nightly's date counts after the release's numbers; only right after them");
        check(compare_versions(L"v2.0.1-nightly", L"2.0.0-nightly (abc1234)") > 0 &&
                  compare_versions(L"v2.0.0-nightly", L"2.0.0-nightly (abc1234)") == 0 &&
                  compare_versions(L"v2.0.0-nightly", L"1.2.4-nightly.20261129 (abc1234)") > 0 &&
                  compare_versions(L"v2.0.0-nightly", L"2.0.1-nightly") < 0,
              "update: nightlies numbered by hand: 2.0.1-nightly after 2.0.0-nightly, which is after the dated ones");
        check(channel_named("nightly") == Channel::Nightly && channel_named("Nightly") == Channel::Nightly &&
                  channel_named("stable") == Channel::Stable && channel_named("") == Channel::Stable &&
                  channel_named(nullptr) == Channel::Stable,
              "update: the build's channel from SIM_QVFR_CHANNEL; anything but nightly is stable");
        const std::string mixed = std::string("[") +
            R"({"tag_name": "v1.3.0-nightly.20261125", "html_url": "n2", "draft": false, "prerelease": true, )" +
            zip("sqvfr-nightly-1.3.0.20261125.zip") + "}," +
            R"({"tag_name": "v1.3.0-nightly.20261124", "html_url": "n1", "draft": false, "prerelease": true, )" +
            zip("sqvfr-nightly-1.3.0.20261124.zip") + "}," +
            R"({"tag_name": "v1.2.3-beta", "html_url": "s1", "draft": false, "prerelease": true, )" +
            zip("sim-qvfr-1.2.3-beta.zip") + "}]";
        Release stable, nightly;
        check(newest_release(mixed, stable) && stable.tag == L"v1.2.3-beta" &&
                  newest_release(mixed, stable, Channel::Stable) && stable.tag == L"v1.2.3-beta",
              "update: a stable launcher never picks a nightly, however new");
        check(newest_release(mixed, nightly, Channel::Nightly) && nightly.tag == L"v1.3.0-nightly.20261125" &&
                  nightly.url == L"n2",
              "update: a nightly launcher picks the newest nightly and never a stable package");
        check(!newest_release(releases, nightly, Channel::Nightly),
              "update: a nightly launcher finds nothing in a list of stable packages only");
        // Go back to the previous release: the highest stable package below this launcher's version; never a nightly's,
        // a draft, this version itself or a newer one; none for a development build.
        const std::string line = std::string("[") +
            R"({"tag_name": "v2.0.1", "html_url": "c", "draft": false, "prerelease": false, )" + zip("sim-qvfr-2.0.1.zip") + "}," +
            R"({"tag_name": "mod-lmu-v1.0.1", "html_url": "m", "draft": false, "prerelease": true, )" +
            zip("sqvfr-mod-lmu-1.0.1.zip") + "}," +
            R"({"tag_name": "v2.0.0", "html_url": "b", "draft": false, "prerelease": false, )" + zip("sim-qvfr-2.0.0.zip") + "}," +
            R"({"tag_name": "v2.0.0-nightly", "html_url": "n", "draft": false, "prerelease": true, )" +
            zip("sqvfr-nightly-2.0.0.zip") + "}," +
            R"({"tag_name": "v1.2.5-beta", "html_url": "d", "draft": true, "prerelease": false, )" +
            zip("sim-qvfr-1.2.5-beta.zip") + "}," +
            R"({"tag_name": "v1.2.4-beta", "html_url": "a", "draft": false, "prerelease": false, )" +
            zip("sim-qvfr-1.2.4-beta.zip") + "}]";
        Release before;
        check(previous_release(line, before, L"2.0.1 (abc1234)") && before.tag == L"v2.0.0" && before.url == L"b" &&
                  !before.zipSha256.empty(),
              "go back: from 2.0.1, the release before it is 2.0.0");
        check(previous_release(line, before, L"2.0.0 (abc1234)") && before.tag == L"v1.2.4-beta",
              "go back: from 2.0.0, the release before it is 1.2.4-beta (no nightly, no draft, no mod's release)");
        check(previous_release(line, before, L"2.0.0-nightly (abc1234)") && before.tag == L"v1.2.4-beta",
              "go back: a nightly of 2.0.0 goes back to 1.2.4-beta too, never to the 2.0.0 it is a build of");
        check(!previous_release(line, before, L"1.2.4-beta") && !previous_release(line, before, L"dev") &&
                  !previous_release("not json", before, L"2.0.0"),
              "go back: nothing before the oldest release, for a development build, or in a list that doesn't read");
        check(before_mods(L"v1.2.4-beta") && !before_mods(L"v2.0.0") && !before_mods(L"v2.0.1") && !before_mods(L"dev"),
              "go back: a release below 2.0.0 has its games built in; 2.0.0 and later have them as mods");
        // A second nightly of a day comes after the first; the next day's after both.
        check(compare_versions(L"v1.3.0-nightly.20261125.2", L"1.3.0-nightly.20261125 (abc)") > 0 &&
                  compare_versions(L"v1.3.0-nightly.20261125.3", L"v1.3.0-nightly.20261125.2") > 0 &&
                  compare_versions(L"v1.3.0-nightly.20261126", L"v1.3.0-nightly.20261125.9") > 0,
              "update: a same-day nightly's count orders it after that day's earlier ones");
        // The rolling unsigned build (tag nightly-unsigned) is never offered, even with an asset named like a nightly.
        const std::string rolling = std::string("[") +
            R"({"tag_name": "nightly-unsigned", "html_url": "u", "draft": false, "prerelease": true, )" +
            zip("sqvfr-nightly-9.9.9.20991231.zip") + "}," +
            R"({"tag_name": "v1.3.0-nightly.20261124", "html_url": "n1", "draft": false, "prerelease": true, )" +
            zip("sqvfr-nightly-1.3.0.20261124.zip") + "}]";
        check(newest_release(rolling, nightly, Channel::Nightly) && nightly.tag == L"v1.3.0-nightly.20261124",
              "update: the rolling unsigned build is never an update");
        // A nightly launcher installs only what Sim-QVFR signed: this test program isn't.
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path selfPath(self);
        check(unofficial_binary(selfPath.parent_path().wstring(), {selfPath.filename().wstring()}) ==
                      selfPath.filename().wstring() &&
                  unofficial_binary(selfPath.parent_path().wstring(), {L"no-such-file.dll"}) == L"no-such-file.dll" &&
                  unofficial_binary(selfPath.parent_path().wstring(), {}).empty(),
              "update: an unsigned (or missing) binary is refused by a launcher that installs only signed releases");
    }

    // Install (install.h): the hash lists, what to replace and keep, the downloads trusted, a staged release
    // installed into a folder (the user's settings and changed files kept, a backup), and put back on a failure.
    {
        const std::string hexA(64, 'a'), hexB(64, 'b'), hexC(64, 'c');
        const auto list = parse_sha256_list(std::string(64, 'A') + "  layer/sim-qvfr.dll\r\n" + hexB + "  README.txt\n" +
                                            hexC + "  ../evil.dll\n" + hexC + "  C:/evil.dll\n" + "nothex  x\n" + hexC +
                                            "  /root.dll\n");
        check(list.size() == 2 && list.at(L"layer\\sim-qvfr.dll") == hexA && list.at(L"README.txt") == hexB,
              "install: SHA256.txt read, lowercase, backslashes; no path out of the folder");

        const std::map<std::wstring, std::string> release = {
            {L"sim-qvfr-launcher.exe", hexA}, {L"sim-qvfr.ini", hexA}, {L"layer\\helmet\\top.png", hexB},
            {L"layer\\helmet\\visor.png", hexB},     {L"README.txt", hexC},       {L"NEW.txt", hexA}};
        const std::map<std::wstring, std::string> oldRelease = {
            {L"sim-qvfr-launcher.exe", hexC}, {L"layer\\helmet\\top.png", hexC}, {L"layer\\helmet\\visor.png", hexC}};
        const std::map<std::wstring, std::string> installed = {
            {L"sim-qvfr-launcher.exe", hexC}, {L"sim-qvfr.ini", hexB},  // the user's settings
            {L"layer\\helmet\\top.png", hexC},                                   // as the old release had it
            {L"layer\\helmet\\visor.png", hexA},                                 // the user's own image
            {L"README.txt", hexC}};                                            // already the new one
        const auto steps = plan_install(release, oldRelease, [&](const std::wstring& p) {
            const auto it = installed.find(p);
            return it == installed.end() ? std::string() : it->second;
        });
        const auto action = [&](const wchar_t* p) {
            for (const InstallStep& s : steps)
                if (s.path == p)
                    return s.action;
            return InstallAction::Same;
        };
        check(action(L"sim-qvfr-launcher.exe") == InstallAction::Replace && action(L"sim-qvfr.ini") == InstallAction::KeepSettings &&
                  action(L"layer\\helmet\\top.png") == InstallAction::Replace && action(L"layer\\helmet\\visor.png") == InstallAction::KeepChanged &&
                  action(L"README.txt") == InstallAction::Same && action(L"NEW.txt") == InstallAction::Add,
              "install: replace the old release's files, keep the settings and the user's own, add new ones");
        const auto noList = plan_install(release, {}, [&](const std::wstring& p) {
            const auto it = installed.find(p);
            return it == installed.end() ? std::string() : it->second;
        });
        bool helmetKept = false, exeReplaced = false;
        for (const InstallStep& s : noList) {
            helmetKept |= s.path == L"layer\\helmet\\top.png" && s.action == InstallAction::KeepChanged;
            exeReplaced |= s.path == L"sim-qvfr-launcher.exe" && s.action == InstallAction::Replace;
        }
        check(helmetKept && exeReplaced, "install: without the old release's list, helmet images stay and program files go");

        // Sim-QVFR's own mod updated from its release on an unsigned build (mod_update.h record_mod_update): its DLL,
        // as the release's SHA256.txt lists it, recorded as first-party; a community mod's never.
        {
            const fs::path mods = folder / L"fp-mods";
            fs::create_directories(mods / L"scs");
            fs::create_directories(mods / L"hello");
            const std::wstring ini = (folder / L"fp.ini").wstring();
            const std::string dll = "an updated SCS mod";
            for (const wchar_t* id : {L"scs", L"hello"}) {
                std::ofstream(mods / id / L"sim-qvfr-mod.dll", std::ios::binary) << dll;
                const std::string hash = sha256_file((mods / id / L"sim-qvfr-mod.dll").c_str());
                std::ofstream(mods / id / L"SHA256.txt", std::ios::binary) << hash << "  sim-qvfr-mod.dll\r\n";
            }
            const std::string hash = sha256_file((mods / L"scs" / L"sim-qvfr-mod.dll").c_str());
            check(record_mod_update(ini, mods.wstring(), L"scs") == 1 &&
                      mod_api::recorded_first_party_update(ini, L"scs", hash),
                  "mod update: our own mod's update recorded as first-party");
            check(record_mod_update(ini, mods.wstring(), L"hello") == 0 &&
                      !mod_api::recorded_first_party_update(ini, L"hello", hash),
                  "mod update: never a community mod's");
            std::ofstream(mods / L"scs" / L"sim-qvfr-mod.dll", std::ios::binary) << "changed after the check";
            check(record_mod_update(ini, mods.wstring(), L"scs") == 0, "mod update: a DLL not as its SHA256.txt lists isn't recorded");
            for (int i = 0; i < 6; ++i)
                mod_api::record_first_party_update(ini, L"scs", std::string(63, 'a') + static_cast<char>('0' + i));
            check(!mod_api::recorded_first_party_update(ini, L"scs", hash) &&
                      mod_api::recorded_first_party_update(ini, L"scs", std::string(63, 'a') + '5') &&
                      !mod_api::recorded_first_party_update(ini, L"scs", std::string(63, 'a') + '1'),
                  "mod update: only the newest few are kept");
        }
        // Going back to stable (install.h plan_drop): the nightly's own files stable lacks go into the backup, unless
        // the user changed them; the settings never.
        {
            const std::map<std::wstring, std::string> stable = {{L"sim-qvfr-launcher.exe", hexA}};
            const std::map<std::wstring, std::string> nightly = {{L"sim-qvfr-launcher.exe", hexC},
                                                                 {L"mods\\lmu\\sim-qvfr-lmu.dll", hexC},
                                                                 {L"mods\\lmu\\mod.json", hexB},
                                                                 {L"sim-qvfr.ini", hexC}};
            const std::map<std::wstring, std::string> now = {{L"sim-qvfr-launcher.exe", hexC},
                                                             {L"mods\\lmu\\sim-qvfr-lmu.dll", hexC},
                                                             {L"mods\\lmu\\mod.json", hexA},  // the user changed it
                                                             {L"sim-qvfr.ini", hexC}};
            const auto drop = plan_drop(stable, nightly, [&](const std::wstring& p) {
                const auto it = now.find(p);
                return it == now.end() ? std::string() : it->second;
            });
            check(drop.size() == 1 && drop[0] == L"mods\\lmu\\sim-qvfr-lmu.dll",
                  "back to stable: the nightly's own files stable lacks are dropped, a changed one and the settings stay");
        }
        // Each game's nightly copy carried to the place stable reads (settings_per_game carry_game_settings_to_legacy).
        {
            const fs::path pkg = folder / L"carry";
            fs::create_directories(pkg / L"games" / L"ats");
            const std::wstring ini = (pkg / L"sim-qvfr.ini").wstring();
            std::ofstream(ini) << "[launcher]\n";
            std::ofstream(pkg / L"games" / L"ats" / L"sim-qvfr-ats.ini") << "[quad]\nfocus_percent=31\n";
            std::ofstream(pkg / L"games" / L"ats.ini") << "[quad]\nfocus_percent=20\n";
            const fs::path backup = pkg / L"update" / L"backup-nightly";
            const int carried = carry_game_settings_to_legacy(ini, backup.wstring());
            check(carried == 1 &&
                      GetPrivateProfileIntW(L"quad", L"focus_percent", 0, (pkg / L"games" / L"ats.ini").c_str()) == 31 &&
                      GetPrivateProfileIntW(L"quad", L"focus_percent", 0, (backup / L"games" / L"ats.ini").c_str()) == 20,
                  "back to stable: each game's settings carried to games\\<id>.ini, the older copy kept in the backup");
        }

        check(trusted_download("https://github.com/Williem3/Sim-QVFR/releases/download/v2026.11.4.1-alpha/sim-qvfr-2026.11.4.1-alpha.zip") &&
                  !trusted_download("http://github.com/Williem3/Sim-QVFR/releases/download/v1/a.zip") &&
                  !trusted_download("https://github.com/someone/else/releases/download/v1/a.zip") &&
                  !trusted_download("https://github.com/Williem3/Sim-QVFR/releases/download/../../evil.zip") &&
                  !trusted_download("https://github.com/Williem3/Sim-QVFR/releases/download/"),
              "install: only the repository's release downloads, over HTTPS");
        check(trusted_release_page(L"https://github.com/Williem3/Sim-QVFR/releases/tag/v1.1.1-beta") &&
                  trusted_release_page(L"https://github.com/Williem3/Sim-QVFR/releases/latest") &&
                  !trusted_release_page(L"https://github.com/Williem3/Sim-QVFR/releases/") &&
                  !trusted_release_page(L"https://github.com/someone/else/releases/tag/v1") &&
                  !trusted_release_page(L"http://github.com/Williem3/Sim-QVFR/releases/tag/v1") &&
                  !trusted_release_page(L"https://github.com/Williem3/Sim-QVFR/releases/../../evil") &&
                  !trusted_release_page(L"https://github.com/Williem3/Sim-QVFR/releases/tag/v1\r\nx") &&
                  !trusted_release_page(L"https://github.com/Williem3/Sim-QVFR/releases/tag/v1 \"x\"") &&
                  !trusted_release_page(L"https://github.com/Williem3/Sim-QVFR/releases/tag/v1%00") &&
                  !trusted_release_page(L"file:///C:/Windows/System32/calc.exe"),
              "update: only the repository's release pages are opened");

        const std::string withAsset = R"([{"tag_name": "v2026.11.4.1-alpha", "html_url": "https://github.com/x", "draft": false,
            "assets": [{"name": "notes.txt", "size": 5, "digest": "sha256:00"},
                       {"name": "sim-qvfr-2026.11.4.1-alpha.zip", "size": 12066130,
                        "digest": "sha256:6306eb9b219a7d78685f96fc82da6180c6bb53f88be44fea5b7400f1e482c11e",
                        "browser_download_url": "https://github.com/Williem3/Sim-QVFR/releases/download/v2026.11.4.1-alpha/sim-qvfr-2026.11.4.1-alpha.zip"}]}])";
        Release r;
        check(newest_release(withAsset, r) && r.zipSize == 12066130 &&
                  r.zipSha256 == "6306eb9b219a7d78685f96fc82da6180c6bb53f88be44fea5b7400f1e482c11e" && trusted_download(r.zipUrl),
              "install: the release's zip, its size and SHA-256 from GitHub's list");
        Release noDigest;
        check(!newest_release(R"([{"tag_name": "v1", "assets": [{"name": "sim-qvfr-1.zip", "size": 3, "browser_download_url": "u"}]}])",
                              noDigest),
              "install: a zip without a digest isn't offered to install");

        // A staged release over an installed one, on disk.
        const fs::path root = folder / "install", app = root / "app", staged = root / "staged";
        const auto put = [](const fs::path& p, const std::string& text) {
            fs::create_directories(p.parent_path());
            write_file(p.wstring(), text);
        };
        const auto hash_of = [](const fs::path& p) { return simqvfr::sha256_file(p.c_str()); };
        const auto list_of = [&](const fs::path& dir, std::vector<const char*> files) {
            std::string text;
            for (const char* f : files)
                text += hash_of(dir / f) + "  " + std::string(f) + "\r\n";
            write_file((dir / "SHA256.txt").wstring(), text);
        };
        put(app / "sim-qvfr-launcher.exe", "old launcher");
        put(app / "layer/sim-qvfr.dll", "old layer");
        put(app / "layer/helmet/top.png", "old top");
        put(app / "layer/helmet/visor.png", "old visor");
        put(app / "sim-qvfr.ini", "[shipped]");
        put(app / "VERSION.txt", "Sim-QVFR 1");
        list_of(app, {"sim-qvfr-launcher.exe", "layer/sim-qvfr.dll", "layer/helmet/top.png", "layer/helmet/visor.png",
                      "sim-qvfr.ini", "VERSION.txt"});
        put(app / "sim-qvfr.ini", "[mine]");          // the user's settings since
        put(app / "layer/helmet/visor.png", "my visor");    // and their own image
        put(app / "profiles/Night.ini", "[profile]");      // not in any release
        put(staged / "sim-qvfr-launcher.exe", "new launcher");
        put(staged / "layer/sim-qvfr.dll", "new layer");
        put(staged / "layer/helmet/top.png", "new top");
        put(staged / "layer/helmet/visor.png", "new visor");
        put(staged / "sim-qvfr.ini", "[shipped 2]");
        put(staged / "VERSION.txt", "Sim-QVFR 2");
        put(staged / "README.txt", "new readme");
        list_of(staged, {"sim-qvfr-launcher.exe", "layer/sim-qvfr.dll", "layer/helmet/top.png", "layer/helmet/visor.png",
                         "sim-qvfr.ini", "VERSION.txt", "README.txt"});
        check(packaged_install(app.wstring()) && !packaged_install(staged.parent_path().wstring()),
              "install: a packaged install has VERSION.txt and SHA256.txt");

        // A file in use (opened without sharing) can't be moved aside: nothing changes.
        std::string readBack;
        HANDLE locked = CreateFileW((app / "layer/sim-qvfr.dll").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        const InstallResult failed = install_staged(app.wstring(), staged.wstring(), L"1 (abc)", [](const InstallProgress&) {});
        CloseHandle(locked);
        check(!failed.ok && failed.error.find(L"sim-qvfr.dll") != std::wstring::npos &&
                  read_file((app / "sim-qvfr-launcher.exe").wstring(), readBack) && readBack == "old launcher" &&
                  read_file((app / "layer/sim-qvfr.dll").wstring(), readBack) && readBack == "old layer" &&
                  !fs::exists(app / "README.txt"),
              "install: a file in use stops it, and the files already replaced go back");

        int steps2 = 0;
        const InstallResult done = install_staged(app.wstring(), staged.wstring(), L"1 (abc)", [&](const InstallProgress&) { ++steps2; });
        std::string launcher, layer, visor, ini, top, backupLauncher, readme;
        read_file((app / "sim-qvfr-launcher.exe").wstring(), launcher);
        read_file((app / "layer/sim-qvfr.dll").wstring(), layer);
        read_file((app / "layer/helmet/visor.png").wstring(), visor);
        read_file((app / "layer/helmet/top.png").wstring(), top);
        read_file((app / "sim-qvfr.ini").wstring(), ini);
        read_file((app / "README.txt").wstring(), readme);
        read_file((app / "update/backup-1/sim-qvfr-launcher.exe").wstring(), backupLauncher);
        check(done.ok && launcher == "new launcher" && layer == "new layer" && top == "new top" && readme == "new readme" &&
                  steps2 > 0,
              "install: the new release's program files in place, new ones added");
        check(ini == "[mine]" && visor == "my visor" && fs::exists(app / "profiles/Night.ini") && done.kept == 2,
              "install: the user's settings, own helmet image and profiles kept");
        check(backupLauncher == "old launcher" && done.backup == (app / "update" / "backup-1").wstring() &&
                  parse_sha256_list((read_file((app / "SHA256.txt").wstring(), readBack), readBack)).count(L"README.txt"),
              "install: the old files in update\\backup-<version>, the new SHA256.txt in place");

        fs::create_directories(app / "update/staged");
        write_file((app / "update/release.zip").wstring(), "zip");
        fs::create_directories(app / "update/backup-0");
        Sleep(20);
        fs::last_write_time(app / "update/backup-1", fs::file_time_type::clock::now());
        clean_update_folder(app.wstring());
        check(!fs::exists(app / "update/staged") && !fs::exists(app / "update/release.zip") && fs::exists(app / "update/backup-1") &&
                  !fs::exists(app / "update/backup-0"),
              "install: the next start clears update\\ but the newest backup");

        put(staged / "layer/sim-qvfr.dll", "tampered");
        const InstallResult tampered = install_staged(app.wstring(), staged.wstring(), L"2", [](const InstallProgress&) {});
        check(!tampered.ok && tampered.error.find(L"SHA256") != std::wstring::npos, "install: a file that doesn't match its list stops it");

        // Go back (restore_backup): what each file does, then backup-1 put back over release 2 and forward again.
        {
            const std::map<std::wstring, std::string> mine = {{L"a.dll", hexA}, {L"b.png", hexA}, {L"new.txt", hexA},
                                                              {L"changed.txt", hexA}, {L"sim-qvfr.ini", hexA}};
            const std::map<std::wstring, std::string> previous = {{L"a.dll", hexB}, {L"b.png", hexB}, {L"gone.txt", hexB}};
            const std::map<std::wstring, std::string> now = {{L"a.dll", hexA}, {L"b.png", hexC}, {L"new.txt", hexA},
                                                             {L"changed.txt", hexC}, {L"sim-qvfr.ini", hexC}, {L"gone.txt", hexB}};
            const auto plan = plan_restore(
                previous, mine, [](const std::wstring& p) { return p == L"a.dll" || p == L"b.png"; },
                [&](const std::wstring& p) {
                    const auto it = now.find(p);
                    return it == now.end() ? std::string() : it->second;
                });
            const auto act = [&](const wchar_t* p) {
                for (const RestoreStep& s : plan)
                    if (s.path == p)
                        return static_cast<int>(s.action);
                return -1;
            };
            check(act(L"a.dll") == static_cast<int>(RestoreAction::Restore) && act(L"b.png") == static_cast<int>(RestoreAction::Keep) &&
                      act(L"new.txt") == static_cast<int>(RestoreAction::Remove) &&
                      act(L"changed.txt") == static_cast<int>(RestoreAction::Keep) && act(L"sim-qvfr.ini") == -1 &&
                      act(L"gone.txt") == -1,
                  "go back: the backup's files back, added ones removed, the user's changes and settings kept");
        }
        Backup backup;
        check(find_backup(app.wstring(), backup) && backup.version == L"1" &&
                  fs::equivalent(backup.folder, app / "update/backup-1"),
              "go back: the newest backup found, its version from its VERSION.txt");
        put(app / "layer/helmet/top.png", "my top");  // changed by the user after the update

        HANDLE inUse = CreateFileW((app / "layer/sim-qvfr.dll").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        const InstallResult blocked = restore_backup(app.wstring(), backup, L"2 (def)", [](const InstallProgress&) {});
        CloseHandle(inUse);
        check(!blocked.ok && blocked.error.find(L"sim-qvfr.dll") != std::wstring::npos &&
                  read_file((app / "sim-qvfr-launcher.exe").wstring(), readBack) && readBack == "new launcher" &&
                  read_file((app / "update/backup-1/sim-qvfr-launcher.exe").wstring(), readBack) && readBack == "old launcher" &&
                  fs::exists(app / "README.txt") && !fs::exists(app / "update/backup-2"),
              "go back: a file in use stops it, and everything moved goes back");

        const InstallResult back = restore_backup(app.wstring(), backup, L"2 (def)", [](const InstallProgress&) {});
        std::string version;
        read_file((app / "sim-qvfr-launcher.exe").wstring(), launcher);
        read_file((app / "layer/sim-qvfr.dll").wstring(), layer);
        read_file((app / "layer/helmet/top.png").wstring(), top);
        read_file((app / "layer/helmet/visor.png").wstring(), visor);
        read_file((app / "sim-qvfr.ini").wstring(), ini);
        read_file((app / "VERSION.txt").wstring(), version);
        check(back.ok && launcher == "old launcher" && layer == "old layer" && version == "Sim-QVFR 1" &&
                  !fs::exists(app / "README.txt") &&
                  !parse_sha256_list((read_file((app / "SHA256.txt").wstring(), readBack), readBack)).count(L"README.txt"),
              "go back: the old release's files and SHA256.txt back, the file release 2 added gone");
        check(top == "my top" && visor == "my visor" && ini == "[mine]" && fs::exists(app / "profiles/Night.ini") && back.kept == 1,
              "go back: the user's settings, profiles and changed files kept");
        Backup forward;
        check(!fs::exists(app / "update/backup-1") && find_backup(app.wstring(), forward) && forward.version == L"2" &&
                  back.backup == (app / "update" / "backup-2").wstring(),
              "go back: release 2 is now the backup");

        const InstallResult again = restore_backup(app.wstring(), forward, L"1", [](const InstallProgress&) {});
        read_file((app / "sim-qvfr-launcher.exe").wstring(), launcher);
        read_file((app / "VERSION.txt").wstring(), version);
        check(again.ok && launcher == "new launcher" && version == "Sim-QVFR 2" && fs::exists(app / "README.txt") &&
                  find_backup(app.wstring(), backup) && backup.version == L"1",
              "go back: going back is undone the same way");

        put(app / "update/backup-1/layer/sim-qvfr.dll", "tampered");
        const InstallResult damaged = restore_backup(app.wstring(), backup, L"2", [](const InstallProgress&) {});
        check(!damaged.ok && damaged.error.find(L"SHA256") != std::wstring::npos &&
                  read_file((app / "sim-qvfr-launcher.exe").wstring(), readBack) && readBack == "new launcher",
              "go back: a backup file that doesn't match its list stops it");
        check(!restore_backup(app.wstring(), backup, L"1", [](const InstallProgress&) {}).ok,
              "go back: never into the backup it reads from");

        // A backup without its launcher (deleted by hand, quarantined): refused, nothing moved.
        put(app / "update/backup-1/layer/sim-qvfr.dll", "old layer");
        fs::remove(app / "update/backup-1/sim-qvfr-launcher.exe", ec);
        const InstallResult partial = restore_backup(app.wstring(), backup, L"2", [](const InstallProgress&) {});
        check(!partial.ok && partial.error.find(L"launcher") != std::wstring::npos &&
                  read_file((app / "sim-qvfr-launcher.exe").wstring(), readBack) && readBack == "new launcher" &&
                  read_file((app / "VERSION.txt").wstring(), version) && version == "Sim-QVFR 2",
              "go back: a backup missing its launcher or layer is refused");

        // The mod line: each mod installed and updated on its own (mod_update.h), so a package install over an install
        // with mods, and Go back, leave mods\ exactly as it is. Going back to stable still moves the mods away.
        {
            const fs::path app2 = root / "app-mods", staged2 = root / "staged-mods";
            put(app2 / "sim-qvfr-launcher.exe", "old launcher");
            put(app2 / "layer/sim-qvfr.dll", "old layer");
            put(app2 / "VERSION.txt", "Sim-QVFR 1");
            put(app2 / "mods/lmu/sim-qvfr-lmu.dll", "lmu 1.0");
            put(app2 / "mods/lmu/mod.json", "{\"version\": \"1.0.0\"}");
            put(app2 / "mods/scs/sim-qvfr-scs.dll", "scs 1.0");
            list_of(app2, {"sim-qvfr-launcher.exe", "layer/sim-qvfr.dll", "VERSION.txt", "mods/lmu/sim-qvfr-lmu.dll",
                           "mods/lmu/mod.json", "mods/scs/sim-qvfr-scs.dll"});
            const std::string lmuPackaged = hash_of(app2 / "mods/lmu/sim-qvfr-lmu.dll");
            put(app2 / "mods/lmu/sim-qvfr-lmu.dll", "lmu 1.1");  // updated on its own since
            fs::remove_all(app2 / "mods/scs", ec);              // removed by the user
            put(staged2 / "sim-qvfr-launcher.exe", "new launcher");
            put(staged2 / "layer/sim-qvfr.dll", "new layer");
            put(staged2 / "VERSION.txt", "Sim-QVFR 2");
            put(staged2 / "mods/lmu/sim-qvfr-lmu.dll", "lmu 1.0.1");
            put(staged2 / "mods/lmu/mod.json", "{\"version\": \"1.0.1\"}");
            put(staged2 / "mods/scs/sim-qvfr-scs.dll", "scs 1.0.1");
            put(staged2 / "mods/acc/sim-qvfr-acc.dll", "acc 1.0");
            list_of(staged2, {"sim-qvfr-launcher.exe", "layer/sim-qvfr.dll", "VERSION.txt", "mods/lmu/sim-qvfr-lmu.dll",
                              "mods/lmu/mod.json", "mods/scs/sim-qvfr-scs.dll", "mods/acc/sim-qvfr-acc.dll"});

            const auto plan = plan_install(
                parse_sha256_list((read_file((staged2 / "SHA256.txt").wstring(), readBack), readBack)),
                parse_sha256_list((read_file((app2 / "SHA256.txt").wstring(), readBack), readBack)),
                [&](const std::wstring& p) { return fs::exists(app2 / p) ? hash_of(app2 / p) : std::string(); }, true);
            bool modStep = false;
            for (const InstallStep& s : plan)
                modStep |= mod_path(s.path);
            check(!modStep && plan.size() == 3, "install, mod line: no step for any file under mods\\");

            const InstallResult up = install_staged(app2.wstring(), staged2.wstring(), L"1", [](const InstallProgress&) {});
            std::string lmu, json, listText;
            read_file((app2 / "mods/lmu/sim-qvfr-lmu.dll").wstring(), lmu);
            read_file((app2 / "mods/lmu/mod.json").wstring(), json);
            read_file((app2 / "sim-qvfr-launcher.exe").wstring(), launcher);
            read_file((app2 / "SHA256.txt").wstring(), listText);
            const auto upList = parse_sha256_list(listText);
            check(up.ok && launcher == "new launcher" && lmu == "lmu 1.1" && json == "{\"version\": \"1.0.0\"}",
                  "install, mod line: a mod that differs from the package's copy is untouched");
            check(!fs::exists(app2 / "mods/scs") && !fs::exists(app2 / "mods/acc") && !fs::exists(app2 / "update/backup-1/mods"),
                  "install, mod line: a mod the user removed isn't brought back, a new one isn't added, none goes to the backup");
            check(upList.count(L"mods\\lmu\\sim-qvfr-lmu.dll") && upList.at(L"mods\\lmu\\sim-qvfr-lmu.dll") == lmuPackaged &&
                      !upList.count(L"mods\\acc\\sim-qvfr-acc.dll") && upList.at(L"VERSION.txt") == hash_of(staged2 / "VERSION.txt") &&
                      listText.find("mods/lmu/sim-qvfr-lmu.dll") != std::string::npos &&
                      !fs::exists(app2 / "update/SHA256.next.txt"),
                  "install, mod line: the new SHA256.txt keeps the old one's mods lines as written");

            put(app2 / "mods/lmu/notes.txt", "mine");  // a file of the user's in a mod
            Backup previous;
            check(find_backup(app2.wstring(), previous), "go back, mod line: the backup found");
            const InstallResult down = restore_backup(app2.wstring(), previous, L"2", [](const InstallProgress&) {});
            read_file((app2 / "mods/lmu/sim-qvfr-lmu.dll").wstring(), lmu);
            read_file((app2 / "sim-qvfr-launcher.exe").wstring(), launcher);
            read_file((app2 / "SHA256.txt").wstring(), listText);
            const auto backList = parse_sha256_list(listText);
            check(down.ok && launcher == "old launcher" && lmu == "lmu 1.1" && fs::exists(app2 / "mods/lmu/notes.txt") &&
                      !fs::exists(app2 / "mods/scs") && !fs::exists(app2 / "mods/acc") &&
                      !fs::exists(app2 / "update/backup-2/mods") && !fs::exists(app2 / "update/SHA256.next.txt"),
                  "go back, mod line: mods\\ left as it is");
            check(backList.at(L"sim-qvfr-launcher.exe") == hash_of(app2 / "sim-qvfr-launcher.exe") &&
                      backList.count(L"mods\\lmu\\mod.json"),
                  "go back, mod line: the old SHA256.txt back, the mods lines of the release that was in place kept");

            // Going back to stable (dropOld): the nightly's own mod files, as its list has them, still into the backup.
            const fs::path stable = root / "staged-stable";
            put(stable / "sim-qvfr-launcher.exe", "stable launcher");
            put(stable / "layer/sim-qvfr.dll", "stable layer");
            put(stable / "VERSION.txt", "Sim-QVFR 1.2.4-beta");
            list_of(stable, {"sim-qvfr-launcher.exe", "layer/sim-qvfr.dll", "VERSION.txt"});
            const InstallResult toStable =
                install_staged(app2.wstring(), stable.wstring(), L"1", [](const InstallProgress&) {}, true);
            read_file((app2 / "SHA256.txt").wstring(), listText);
            check(toStable.ok && !fs::exists(app2 / "mods/lmu/mod.json") && fs::exists(app2 / "update/backup-1/mods/lmu/mod.json") &&
                      !lists_mods(parse_sha256_list(listText)),
                  "back to stable: the nightly's mods still move into the backup");
        }

        // A core-only nightly (its list names no mods: each came from its own release) going back to stable: Sim-QVFR's
        // own mods as installed go into the backup and onto its list, so Go back brings them back; community mods stay.
        {
            const fs::path app4 = root / "app-core-only", stable4 = root / "staged-stable4";
            put(app4 / "sim-qvfr-launcher.exe", "nightly launcher");
            put(app4 / "layer/sim-qvfr.dll", "nightly layer");
            put(app4 / "VERSION.txt", "Sim-QVFR 2.0.0-nightly");
            list_of(app4, {"sim-qvfr-launcher.exe", "layer/sim-qvfr.dll", "VERSION.txt"});
            put(app4 / "mods/lmu/sim-qvfr-lmu.dll", "lmu from its release");
            put(app4 / "mods/lmu/mod.json", "{\"id\": \"lmu\"}");
            put(app4 / "mods/scs/sim-qvfr-scs.dll", "scs from its release");
            put(app4 / "mods/hello/hello.dll", "a community mod");
            put(app4 / "mods/.backup/lmu-0.9.0/mod.json", "an older lmu");
            check(first_party_mod_files(app4.wstring()) ==
                      std::vector<std::wstring>{L"mods\\lmu\\mod.json", L"mods\\lmu\\sim-qvfr-lmu.dll", L"mods\\scs\\sim-qvfr-scs.dll"},
                  "back to stable: Sim-QVFR's own mods' files found, not a community mod's or a backup's");
            put(stable4 / "sim-qvfr-launcher.exe", "stable launcher");
            put(stable4 / "layer/sim-qvfr.dll", "stable layer");
            put(stable4 / "VERSION.txt", "Sim-QVFR 1.2.5-beta");
            list_of(stable4, {"sim-qvfr-launcher.exe", "layer/sim-qvfr.dll", "VERSION.txt"});
            const InstallResult toStable4 =
                install_staged(app4.wstring(), stable4.wstring(), L"2.0.0-nightly", [](const InstallProgress&) {}, true);
            const fs::path backup4 = app4 / "update" / "backup-2.0.0-nightly";
            std::string listText4;
            read_file((backup4 / "SHA256.txt").wstring(), listText4);
            const auto backupList4 = parse_sha256_list(listText4);
            check(toStable4.ok && fs::exists(backup4 / "mods/lmu/sim-qvfr-lmu.dll") &&
                      fs::exists(backup4 / "mods/scs/sim-qvfr-scs.dll") && !fs::exists(app4 / "mods/lmu") &&
                      !fs::exists(app4 / "mods/scs"),
                  "back to stable: Sim-QVFR's own mods into the backup, their folders gone");
            check(backupList4.count(L"mods\\lmu\\sim-qvfr-lmu.dll") &&
                      backupList4.at(L"mods\\lmu\\sim-qvfr-lmu.dll") == hash_of(backup4 / "mods/lmu/sim-qvfr-lmu.dll"),
                  "back to stable: the moved mods on the backup's SHA256.txt");
            check(fs::exists(app4 / "mods/hello/hello.dll") && fs::exists(app4 / "mods/.backup/lmu-0.9.0/mod.json"),
                  "back to stable: a community mod and the mods' own backups stay");
            Backup nightly4;
            check(find_backup(app4.wstring(), nightly4), "back to stable: the nightly is the backup");
            const InstallResult again4 = restore_backup(app4.wstring(), nightly4, L"1.2.5-beta", [](const InstallProgress&) {});
            std::string lmu4;
            read_file((app4 / "mods/lmu/sim-qvfr-lmu.dll").wstring(), lmu4);
            check(again4.ok && lmu4 == "lmu from its release" && fs::exists(app4 / "mods/scs/sim-qvfr-scs.dll") &&
                      fs::exists(app4 / "mods/lmu/mod.json") && fs::exists(app4 / "mods/hello/hello.dll"),
                  "back to stable, then Go back: the nightly's own mods back as they were, the community mod untouched");
        }
    }

    // Sim-QVFR's own mods' updates (mod_update.h): their releases among the app's, a staged mod checked, Go back.
    {
        const auto put = [](const fs::path& p, const std::string& text) {
            fs::create_directories(p.parent_path());
            write_file(p.wstring(), text);
        };
        const auto asset = [](const std::string& name, const std::string& url) {
            return R"({"name": ")" + name + R"(", "size": 10, "digest": "sha256:)" + std::string(64, 'A') +
                   R"(", "browser_download_url": ")" + url + R"("})";
        };
        const std::string dl = "https://github.com/Williem3/Sim-QVFR/releases/download/";
        const std::string releases = "[" +
            std::string(R"({"tag_name": "v1.3.0", "assets": [)") + asset("sim-qvfr-1.3.0.zip", dl + "v1.3.0/sim-qvfr-1.3.0.zip") + "]}," +
            R"({"tag_name": "mod-scs-v1.2.0", "assets": [)" + asset("sqvfr-mod-scs-1.2.0.zip", dl + "mod-scs-v1.2.0/sqvfr-mod-scs-1.2.0.zip") + "]}," +
            R"({"tag_name": "mod-scs-v1.4.0", "draft": true, "assets": [)" + asset("sqvfr-mod-scs-1.4.0.zip", dl + "x/sqvfr-mod-scs-1.4.0.zip") + "]}," +
            R"({"tag_name": "mod-scs-v1.3.0-nightly.20261124", "prerelease": true, "assets": [)" +
                asset("sqvfr-mod-scs-1.3.0-nightly.20261124.zip", dl + "y/sqvfr-mod-scs-1.3.0-nightly.20261124.zip") + "]}," +
            R"({"tag_name": "mod-scs-v9.0.0", "assets": [)" + asset("sqvfr-mod-scs-9.0.0.zip", "https://evil.example/x.zip") + "]}," +
            R"({"tag_name": "mod-scsx-v5.0.0", "assets": [)" + asset("sqvfr-mod-scsx-5.0.0.zip", dl + "z/sqvfr-mod-scsx-5.0.0.zip") + "]}" +
            "]";
        ModRelease r;
        check(newest_mod_release(releases, L"scs", false, r) && r.version == L"1.2.0" && r.zipSize == 10 &&
                  r.zipSha256 == std::string(64, 'a'),
              "mod update: the newest stable release of that mod (not a draft, another mod, or a download elsewhere)");
        check(newest_mod_release(releases, L"scs", true, r) && r.version == L"1.3.0-nightly.20261124",
              "mod update: a nightly launcher also sees pre-releases");
        check(!newest_mod_release(releases, L"ace", true, r), "mod update: a mod without releases has none");
        check(compare_mod_versions(L"dev", L"1.0.0") < 0 && compare_mod_versions(L"1.2.0", L"1.2.0") == 0 &&
                  compare_mod_versions(L"1.3.0", L"1.2.0") > 0,
              "mod update: a development mod is older than any release");

        const fs::path mods = folder / "mods";
        const fs::path staged = mods / ".update" / "scs-staged";
        put(staged / "mod.json", R"({"id":"scs","version":"1.2.0","dll":"sim-qvfr-scs.dll"})");
        put(staged / "sim-qvfr-scs.dll", "new dll");
        put(staged / "SHA256.txt", simqvfr::sha256_file((staged / "mod.json").c_str()) + "  mod.json\r\n" +
                                       simqvfr::sha256_file((staged / "sim-qvfr-scs.dll").c_str()) + "  sim-qvfr-scs.dll\r\n");
        check(check_staged_mod(staged.wstring(), L"scs").empty(), "mod update: a staged mod as its SHA256.txt says passes");
        check(!check_staged_mod(staged.wstring(), L"ace").empty(), "mod update: another mod's zip is refused");
        put(staged / "extra.dll", "not listed");
        check(!check_staged_mod(staged.wstring(), L"scs").empty(), "mod update: a file its SHA256.txt doesn't list is refused");
        fs::remove(staged / "extra.dll", ec);
        put(staged / "sim-qvfr-scs.dll", "changed");
        check(!check_staged_mod(staged.wstring(), L"scs").empty(), "mod update: a file that doesn't match is refused");

        // Go back: the backup swapped in, the version in place kept as the new backup.
        put(mods / "scs" / "mod.json", R"({"id":"scs","version":"1.2.0","dll":"sim-qvfr-scs.dll"})");
        put(mods / ".backup" / "scs-1.1.0" / "mod.json", R"({"id":"scs","version":"1.1.0","dll":"sim-qvfr-scs.dll"})");
        std::wstring backupFolder, backupVersion;
        check(find_mod_backup(mods.wstring(), L"scs", backupFolder, backupVersion) && backupVersion == L"1.1.0",
              "mod update: the backup and its version are found");
        const InstallResult back = restore_mod_backup(mods.wstring(), L"scs", L"1.2.0");
        std::string text;
        check(back.ok && read_file((mods / "scs" / "mod.json").wstring(), text) && text.find("1.1.0") != std::string::npos &&
                  find_mod_backup(mods.wstring(), L"scs", backupFolder, backupVersion) && backupVersion == L"1.2.0",
              "mod update: Go back puts 1.1.0 in place and keeps 1.2.0 as the backup");

        // keepFiles: files the player added (nvngx_dlssnr.dll) carried over by an update and by Go back; the new
        // version's own files win, the mod's package files are never carried.
        check(valid_keep_pattern(L"nvngx_dlssnr.dll") && valid_keep_pattern(L"*.cfg") && !valid_keep_pattern(L"*") &&
                  !valid_keep_pattern(L"..\\x.dll") && !valid_keep_pattern(L"bin\\x.dll") && !valid_keep_pattern(L"x?.dll") &&
                  !valid_keep_pattern(L""),
              "keepFiles: a file name with * wildcards, never a folder or everything");
        check(keep_file_match(L"NVNGX_*.dll", L"nvngx_dlssnr.dll") && keep_file_match(L"*.cfg", L"user.cfg") &&
                  !keep_file_match(L"*.cfg", L"user.cfg.bak") && keep_file_match(L"a*b*c", L"aXXbYc") &&
                  !keep_file_match(L"a*b", L"ac") && keep_file_match(L"x*", L"x"),
              "keepFiles: * matches any run, any case");
        {
            put(mods / "keep" / "mod.json",
                R"({"id":"keep","version":"1.0.0","dll":"keep.dll","keepFiles":["nvngx_dlssnr.dll","*.cfg","*.json","*.dll"]})");
            put(mods / "keep" / "keep.dll", "old dll");
            put(mods / "keep" / "settings.json", "old settings");
            put(mods / "keep" / "nvngx_dlssnr.dll", "the player's");
            put(mods / "keep" / "user.cfg", "old cfg");
            put(mods / "keep" / "notes.txt", "not kept");
            const fs::path next = mods / ".update" / "add";
            fs::remove_all(next, ec);
            put(next / "mod.json", R"({"id":"keep","version":"1.1.0","dll":"keep.dll"})");
            put(next / "keep.dll", "new dll");
            put(next / "user.cfg", "the release's cfg");
            StagedMod stagedMod;
            stagedMod.folder = next.wstring();
            stagedMod.id = L"keep";
            const InstallResult up = add_staged_mod(mods.wstring(), stagedMod, L"1.0.0");
            const fs::path k = mods / "keep";
            check(up.ok && up.kept == 1 && read_text((k / "nvngx_dlssnr.dll").wstring()) == "the player's" &&
                      read_text((k / "keep.dll").wstring()) == "new dll" && read_text((k / "user.cfg").wstring()) == "the release's cfg",
                  "keepFiles: an update carries the player's DLL over (the old mod.json's list); the release's own files win");
            check(!fs::exists(k / "settings.json") && !fs::exists(k / "notes.txt"),
                  "keepFiles: the mod's package files and unnamed files stay behind");
            check(read_text((fs::path(up.backup) / "nvngx_dlssnr.dll").wstring()) == "the player's",
                  "keepFiles: the backup keeps them too (Go back has them)");
            put(k / "late.cfg", "added since");
            const InstallResult down = restore_mod_backup(mods.wstring(), L"keep", L"1.1.0");
            check(down.ok && down.kept == 1 && read_text((k / "late.cfg").wstring()) == "added since" &&
                      read_text((k / "keep.dll").wstring()) == "old dll" && read_text((k / "user.cfg").wstring()) == "old cfg",
                  "keepFiles: Go back carries what was added since; the older version's own files stay its own");
        }

        // A mod's floor (mod.json minSimQvfr): none, a development core, or a core at least that new runs it.
        check(needs_newer_core(L"", L"1.0.0").empty() && needs_newer_core(L"1.2.4-nightly.20261126", L"dev").empty() &&
                  needs_newer_core(L"1.2.4-nightly.20261126", L"1.2.4-nightly.20261126 (05923e0)").empty() &&
                  needs_newer_core(L"1.2.4-nightly.20261126", L"1.2.5-nightly.20261201").empty(),
              "mod floor: met");
        check(needs_newer_core(L"1.2.4-nightly.20261126", L"1.2.4-nightly.20261125").find(L"1.2.4-nightly.20261126") !=
                  std::wstring::npos &&
                  !needs_newer_core(L"1.3.0", L"1.2.4-nightly.20261126").empty(),
              "mod floor: an older Sim-QVFR says which it needs");

        // The mods index (mod_update.h parse_mods_index, pick_mod_release): Sim-QVFR's own mods' releases in one file.
        {
            const auto rel = [](const std::string& id, const std::string& version, const std::string& floor) {
                const std::string tag = "mod-" + id + "-v" + version, asset = "sqvfr-mod-" + id + "-" + version + ".zip";
                return R"({"version":")" + version + R"(","tag":")" + tag + R"(","asset":")" + asset +
                       R"(","url":"https://github.com/Williem3/Sim-QVFR/releases/download/)" + tag + "/" + asset +
                       R"(","size":524288,"sha256":")" + std::string(64, 'A') + R"(","minSimQvfr":")" + floor + R"("})";
            };
            const std::string good = R"({"schema":1,"updated":"2026-11-30T20:00:00Z","mods":[{"id":"lmu","name":"Le Mans Ultimate",)"
                                     R"("game":"lmu","description":"Sim-QVFR's own LMU mod","latest":)" +
                                     rel("lmu", "1.2.0", "2.1.0") + R"(,"history":[)" + rel("lmu", "1.1.0", "2.0.0") + "," +
                                     rel("lmu", "1.0.0", "2.0.0") + "]}]}";
            ModsIndex index;
            std::wstring why;
            check(parse_mods_index(good, index, why) && index.mods.size() == 1 && index.mods[0].name == L"Le Mans Ultimate" &&
                      index.mods[0].history.size() == 2 && index.mods[0].latest.sha256 == std::string(64, 'a') &&
                      index.mods[0].latest.size == 524288 && index.updated == L"2026-11-30T20:00:00Z",
                  "mods index: read, the SHA-256 lowercased");
            ModsIndex bad;
            std::wstring badWhy;
            const std::string otherUrl = R"({"schema":1,"mods":[{"id":"lmu","latest":)" +
                                         [&] {
                                             std::string r = rel("lmu", "1.2.0", "2.0.0");
                                             r.replace(r.find("Williem3/Sim-QVFR"), 17, "someone/elsewhere");
                                             return r;
                                         }() + "}]}";
            check(!parse_mods_index(otherUrl, bad, badWhy) && !badWhy.empty() && bad.mods.empty(),
                  "mods index: a release downloaded from anywhere but Sim-QVFR's releases is refused");
            check(!parse_mods_index(R"({"schema":2,"mods":[]})", bad, badWhy) &&
                      !parse_mods_index(R"({"schema":1,"mods":[{"id":"lmu","latest":)" + rel("scs", "1.0.0", "") + "}]}", bad, badWhy) &&
                      !parse_mods_index(R"({"schema":1,"mods":[{"id":"lmu","latest":)" + rel("lmu", "dev", "") + "}]}", bad, badWhy) &&
                      !parse_mods_index(R"({"schema":1,"mods":[{"id":"lmu","latest":)" + rel("lmu", "1.0.0", "next") + "}]}", bad, badWhy) &&
                      !parse_mods_index("not json", bad, badWhy),
                  "mods index: another schema, another mod's release, no version, a floor that isn't one, not JSON: refused");
            std::string oversized = good;
            oversized.insert(oversized.size() - 1, R"(,"pad":")" + std::string(kModsIndexMaxBytes, 'x') + "\"");
            check(!parse_mods_index(oversized, bad, badWhy) && badWhy.find(L"KB") != std::wstring::npos,
                  "mods index: larger than 256 KB is refused");
            // Missing (GitHub's 404 page, nothing at all): it doesn't read, so the update check takes the releases list.
            check(!parse_mods_index("", bad, badWhy) && !parse_mods_index("Not Found", bad, badWhy),
                  "mods index: missing, it doesn't read (the releases list stands in)");

            const ModIndexPick onTwo = pick_mod_release(index, L"lmu", L"2.0.0-nightly (abc1234)");
            check(onTwo.found && onTwo.release.version == L"1.1.0" && onTwo.release.tag == L"mod-lmu-v1.1.0" &&
                      onTwo.release.zipSha256 == std::string(64, 'a') && onTwo.release.zipSize == 524288 &&
                      trusted_download(onTwo.release.zipUrl),
                  "mods index: the newest release this Sim-QVFR can run (1.1.0 of 1.2.0, 1.1.0, 1.0.0)");
            check(onTwo.blocked && onTwo.blockedVersion == L"1.2.0" && onTwo.blockedNeeds == L"2.1.0" &&
                      needs_newer_core_notice(L"Le Mans Ultimate", onTwo.blockedVersion, onTwo.blockedNeeds) ==
                          L"Le Mans Ultimate 1.2.0 needs Sim-QVFR 2.1.0. Update Sim-QVFR first.",
                  "mods index: a newer one that needs a newer Sim-QVFR is named, and what it needs");
            const ModIndexPick onNewer = pick_mod_release(index, L"lmu", L"2.1.0-nightly");
            check(onNewer.found && onNewer.release.version == L"1.2.0" && !onNewer.blocked,
                  "mods index: a new enough Sim-QVFR gets the latest");
            const ModIndexPick onDev = pick_mod_release(index, L"lmu", L"dev");
            check(onDev.found && onDev.release.version == L"1.2.0" && !onDev.blocked,
                  "mods index: a development build isn't held back by floors");
            const ModIndexPick onOld = pick_mod_release(index, L"lmu", L"1.2.4-nightly.20261129");
            check(!onOld.found && onOld.blocked && onOld.blockedVersion == L"1.2.0",
                  "mods index: nothing this Sim-QVFR can run: none offered, the newest named");
            check(!pick_mod_release(index, L"scs", L"2.0.0").found, "mods index: a mod it doesn't list: none");

            // GitHub's own release vouches for an index pick too (check_against_github): match, mismatch, no digest.
            check(onTwo.release.fromIndex && mod_release_api_path(onTwo.release.tag) ==
                                                 L"/repos/Williem3/Sim-QVFR/releases/tags/mod-lmu-v1.1.0",
                  "mods index: a pick is checked with GitHub's release of its tag");
            const auto github = [&](const std::string& digest, const std::string& size) {
                return R"({"tag_name":"mod-lmu-v1.1.0","draft":false,"prerelease":true,"assets":[{"name":"sqvfr-mod-lmu-1.1.0.zip",)"
                       R"("browser_download_url":")" + onTwo.release.zipUrl + R"(","size":)" + size +
                       (digest.empty() ? std::string() : R"(,"digest":")" + digest + "\"") + "}]}";
            };
            check(check_against_github(github("sha256:" + std::string(64, 'A'), "524288"), onTwo.release).empty(),
                  "GitHub check: the same SHA-256 and size: vouched for");
            check(!check_against_github(github("sha256:" + std::string(64, 'b'), "524288"), onTwo.release).empty() &&
                      !check_against_github(github("sha256:" + std::string(64, 'a'), "524289"), onTwo.release).empty(),
                  "GitHub check: another SHA-256 or size: refused");
            check(!check_against_github(github("", "524288"), onTwo.release).empty(), "GitHub check: no digest: refused");
            check(!check_against_github(R"({"tag_name":"mod-lmu-v1.2.0","assets":[]})", onTwo.release).empty() &&
                      !check_against_github("Not Found", onTwo.release).empty(),
                  "GitHub check: another release, or none: refused");
        }

        // The game picker (game_picker.h): when it shows, its rows, Select found games; More games' list; Remove.
        {
            const fs::path pkg = folder / "picker", pmods = pkg / "mods";
            fs::create_directories(pmods);
            const std::wstring pini = (pkg / "sim-qvfr.ini").wstring();
            write_file(pini, "[launcher]\r\n");
            check(picker_start(pini, pmods.wstring()) == PickerStart::Show, "picker: a fresh install shows it");
            fs::create_directories(pmods / ".backup" / "lmu-1.0.0");
            write_file((pmods / ".backup" / "lmu-1.0.0" / "mod.json").wstring(), "{}");
            fs::create_directories(pmods / "hello");
            write_file((pmods / "hello" / "mod.json").wstring(), "{}");
            check(picker_start(pini, pmods.wstring()) == PickerStart::Show && installed_first_party_mods(pmods.wstring()).empty(),
                  "picker: a backup or a community mod doesn't count as installed games");
            fs::create_directories(pmods / "acc");
            write_file((pmods / "acc" / "mod.json").wstring(), R"({"id":"acc","version":"1.0.0"})");
            check(picker_start(pini, pmods.wstring()) == PickerStart::Silent && installed_first_party_mods(pmods.wstring()) ==
                                                                                       std::set<std::wstring>{L"acc"},
                  "picker: mods already there (an install from before it): not shown, picked set silently");
            check(mark_picked(pini) && picker_start(pini, pmods.wstring()) == PickerStart::No,
                  "picker: [mods] picked set: never again");
            fs::remove_all(pmods / "acc");
            check(picker_start(pini, pmods.wstring()) == PickerStart::No, "picker: picked stays picked when mods are removed");

            const auto rel = [](const std::string& id, const std::string& version, const std::string& floor) {
                const std::string tag = "mod-" + id + "-v" + version, asset = "sqvfr-mod-" + id + "-" + version + ".zip";
                return R"({"version":")" + version + R"(","tag":")" + tag + R"(","asset":")" + asset +
                       R"(","url":"https://github.com/Williem3/Sim-QVFR/releases/download/)" + tag + "/" + asset +
                       R"(","size":2097152,"sha256":")" + std::string(64, 'c') + R"(","minSimQvfr":")" + floor + R"("})";
            };
            const auto entry = [&](const std::string& id, const std::string& name, const std::string& latest) {
                return R"({"id":")" + id + R"(","name":")" + name + R"(","game":")" + id +
                       R"(","description":"Williem3's (Honest) own mod for )" + name + R"(","latest":)" + latest + "}";
            };
            ModsIndex games;
            std::wstring why;
            check(parse_mods_index(R"({"schema":1,"mods":[)" + entry("lmu", "Le Mans Ultimate", rel("lmu", "1.0.0", "2.0.0")) +
                                       "," + entry("scs", "Truck simulators", rel("scs", "1.0.0", "2.0.0")) + "," +
                                       entry("acc", "Assetto Corsa Competizione", rel("acc", "1.0.0", "2.0.0")) + "," +
                                       entry("rf2", "rFactor 2", rel("rf2", "1.0.0", "9.0.0")) + "]}",
                                   games, why),
                  "picker: the test index reads");
            fs::create_directories(pkg / "games");
            write_file((pkg / "games" / "lmu.ini").wstring(), "[quad]\r\n");  // the stable release's settings for LMU
            const auto found = [](const std::wstring& g) { return g == L"ets2" || g == L"rf2"; };
            std::vector<PickerEntry> rows = picker_entries(games, {L"acc"}, L"2.0.0-nightly (abc)", found, pkg.wstring());
            const auto row = [&](const wchar_t* id) -> const PickerEntry* {
                for (const PickerEntry& e : rows)
                    if (e.id == id)
                        return &e;
                return nullptr;
            };
            check(rows.size() == 3 && !row(L"acc") && rows[0].id == L"lmu" && rows[1].id == L"scs" && rows[2].id == L"rf2",
                  "picker: the index's mods in its order, an installed one left out (More games lists the same)");
            check(row(L"lmu") && row(L"lmu")->used && !row(L"lmu")->found && row(L"scs") && row(L"scs")->found &&
                      !row(L"scs")->used && row(L"scs")->games == std::vector<std::wstring>{L"ats", L"ets2"},
                  "picker: You used this from the stable release's games\\<id>.ini; Found on this PC for any of its games");
            check(row(L"lmu")->release.fromIndex && row(L"lmu")->size == 2097152 && download_size(row(L"lmu")->size) == L"2.0 MB" &&
                      download_size(1000) == L"1 KB" && row(L"lmu")->description == L"Williem3's (Honest) own mod for Le Mans Ultimate",
                  "picker: a row's release, size and description");
            check(row(L"rf2") && row(L"rf2")->release.tag.empty() && !row(L"rf2")->needsNewer.empty() && row(L"rf2")->found,
                  "picker: a mod only for a newer Sim-QVFR is listed, saying so, with nothing to install");
            bool noneTicked = true;
            for (const PickerEntry& e : rows)
                noneTicked = noneTicked && !e.ticked;
            check(noneTicked, "picker: nothing ticked at first");
            check(select_found(rows) == 1 && row(L"scs")->ticked && !row(L"lmu")->ticked && !row(L"rf2")->ticked,
                  "picker: Select found games ticks the found ones it can install");

            // A nightly's rail (game_has_installed_mod): only the games whose mod is installed, SCS's two with its one.
            const std::set<std::wstring> four = {L"ace", L"acc", L"lmu", L"scs"};
            check(game_has_installed_mod(L"ace", four) && game_has_installed_mod(L"acc", four) &&
                      game_has_installed_mod(L"lmu", four) && game_has_installed_mod(L"ats", four) &&
                      game_has_installed_mod(L"ets2", four) && !game_has_installed_mod(L"xplane", four) &&
                      !game_has_installed_mod(L"rf2", four),
                  "rail: ACE, ACC, LMU, ATS and ETS2 with those four mods; not X-Plane or rF2");
            check(!game_has_installed_mod(L"lmu", {L"ace", L"acc", L"scs"}) && !game_has_installed_mod(L"ats", {L"lmu"}) &&
                      !game_has_installed_mod(L"lmu", {}),
                  "rail: a removed mod's games go (LMU without its mod; ATS without SCS's)");
            // A community mod's game keeps its own path (games::mod_game, approved: pane_games.cpp game_available), and
            // the set only ever holds first-party ids (installed_first_party_mods leaves "hello" out, checked above).
            check(!game_has_installed_mod(L"demo", installed_first_party_mods(pmods.wstring())),
                  "rail: a community mod in mods\\ brings no first-party game");

            // Remove (Settings > Mods): Sim-QVFR's own mod into mods\.backup, its games' settings kept, Go back brings it.
            fs::create_directories(pmods / "lmu");
            write_file((pmods / "lmu" / "mod.json").wstring(), R"({"id":"lmu","version":"1.0.0"})");
            write_file((pmods / "lmu" / "sim-qvfr-lmu.dll").wstring(), "lmu");
            fs::create_directories(pkg / "games" / "lmu");
            write_file((pkg / "games" / "lmu" / "sim-qvfr-lmu.ini").wstring(), "[quad]\r\nfocus_percent=31\r\n");
            const InstallResult removed = remove_first_party_mod(pmods.wstring(), L"lmu", L"1.0.0");
            std::wstring lmuBackup, lmuBackupVersion;
            check(removed.ok && !fs::exists(pmods / "lmu") && fs::exists(pkg / "games" / "lmu" / "sim-qvfr-lmu.ini") &&
                      find_mod_backup(pmods.wstring(), L"lmu", lmuBackup, lmuBackupVersion) &&
                      fs::exists(fs::path(lmuBackup) / "sim-qvfr-lmu.dll"),
                  "remove: the mod into mods\\.backup, games\\lmu\\ kept");
            check(!remove_first_party_mod(pmods.wstring(), L"hello", L"0.1").ok && fs::exists(pmods / "hello"),
                  "remove: never a community mod this way");
            const InstallResult lmuBack = restore_mod_backup(pmods.wstring(), L"lmu", L"");
            check(lmuBack.ok && fs::exists(pmods / "lmu" / "sim-qvfr-lmu.dll"), "remove: Go back puts it in place again");
        }

        // Adding a mod from a zip (Settings > Mods: Add a mod…, or a zip dropped on the window).
        const fs::path source = folder / "zips" / "cool-mod";
        put(source / "mod.json", R"({"id":"cool","name":"Cool mod","author":"Someone","version":"0.3","dll":"cool.dll","source":"https://github.com/someone/demo","license":"MIT"})");
        put(source / "cool.dll", "a dll");
        const fs::path zip = folder / "zips" / "cool-mod.zip";
        const std::wstring pack = L"tar.exe -a -c -f \"" + zip.wstring() + L"\" -C \"" + (folder / "zips").wstring() + L"\" cool-mod";
        check(_wsystem(pack.c_str()) == 0 && fs::is_regular_file(zip, ec), "mod add: the test zip is made");
        StagedMod add = stage_mod_zip(mods.wstring(), zip.wstring());
        check(add.error.empty() && add.id == L"cool" && add.name == L"Cool mod" && add.author == L"Someone" &&
                  add.version == L"0.3" && !add.replaces && add.license == L"MIT",
              "mod add: a zip with its mod in one folder is unpacked and read");
        const InstallResult added = add_staged_mod(mods.wstring(), add, L"");
        check(added.ok && fs::is_regular_file(mods / "cool" / "cool.dll", ec) && !fs::exists(mods / ".update" / "add", ec),
              "mod add: it goes to mods\\<id>, nothing left behind");
        add = stage_mod_zip(mods.wstring(), zip.wstring());
        check(add.error.empty() && add.replaces, "mod add: the same mod again says it replaces the one in place");
        check(!stage_mod_zip(mods.wstring(), (source / "mod.json").wstring()).error.empty(), "mod add: not a .zip is refused");
        {  // a mod that needs a newer Sim-QVFR than this one: not added, and the reason names the version
            const fs::path newer = folder / "zips" / "newer-mod";
            put(newer / "mod.json", R"({"id":"newer","version":"2.0.0","minSimQvfr":"9.0.0","dll":"newer.dll","source":"https://github.com/someone/newer","license":"MIT"})");
            put(newer / "newer.dll", "a dll");
            const fs::path newerZip = folder / "zips" / "newer-mod.zip";
            const std::wstring packNewer = L"tar.exe -a -c -f \"" + newerZip.wstring() + L"\" -C \"" + (folder / "zips").wstring() + L"\" newer-mod";
            check(_wsystem(packNewer.c_str()) == 0, "mod add: the newer mod's zip is made");
            const StagedMod tooNew = stage_mod_zip(mods.wstring(), newerZip.wstring(), L"1.2.4-nightly.20261126");
            check(tooNew.error.find(L"9.0.0") != std::wstring::npos && tooNew.folder.empty(),
                  "mod add: a mod that needs a newer Sim-QVFR is refused");
            const StagedMod ok = stage_mod_zip(mods.wstring(), newerZip.wstring(), L"9.1.0");
            check(ok.error.empty() && ok.minSimQvfr == L"9.0.0", "mod add: on a new enough Sim-QVFR it is taken");
        }
        fs::remove(source / "cool.dll", ec);
        const fs::path noDll = folder / "zips" / "no-dll.zip";
        const std::wstring packNoDll = L"tar.exe -a -c -f \"" + noDll.wstring() + L"\" -C \"" + (folder / "zips").wstring() + L"\" cool-mod";
        check(_wsystem(packNoDll.c_str()) == 0 && !stage_mod_zip(mods.wstring(), noDll.wstring()).error.empty(),
              "mod add: a zip without the DLL its mod.json names is refused");

        // A zip that claims a first-party id ("scs") without the maintainer's signature: refused, never taken for ours.
        const fs::path fake = folder / "zips" / "fake-scs";
        put(fake / "mod.json", R"({"id":"scs","name":"Not ours","version":"9.9","dll":"sim-qvfr-scs.dll"})");
        put(fake / "sim-qvfr-scs.dll", "a stranger's dll");
        const fs::path fakeZip = folder / "zips" / "fake-scs.zip";
        const std::wstring packFake = L"tar.exe -a -c -f \"" + fakeZip.wstring() + L"\" -C \"" + (folder / "zips").wstring() + L"\" fake-scs";
        const StagedMod claimed = _wsystem(packFake.c_str()) == 0 ? stage_mod_zip(mods.wstring(), fakeZip.wstring()) : StagedMod{};
        check(claimed.error.find(L"scs") != std::wstring::npos && claimed.folder.empty(),
              "mod add: an unsigned zip that claims a first-party id is refused");
    }

    {  // A community mod's own releases (mod.json "updates"), from its repository; here from a local copy of it, as
       // developer mode's developer_releases folder serves them.
        using simqvfr::launcher::community_download;
        using simqvfr::launcher::install_community_release;
        using simqvfr::launcher::newest_community_release;
        using simqvfr::launcher::updates_repo;
        using simqvfr::launcher::valid_updates_asset;
        const auto put = [](const fs::path& p, const std::string& text) {
            fs::create_directories(p.parent_path());
            write_file(p.wstring(), text);
        };
        check(updates_repo("someone/demo-mod") == L"someone/demo-mod" &&
                  updates_repo("https://github.com/someone/demo-mod/") == L"someone/demo-mod" &&
                  updates_repo("someone").empty() && updates_repo("a/b/c").empty() && updates_repo("some one/x").empty() &&
                  updates_repo("someone/..").empty() && updates_repo("http://github.com/someone/x").empty(),
              "community updates: a repository is GitHub's owner/name");
        check(valid_updates_asset("community-demo-beta-*.zip") && !valid_updates_asset("demo-*.dll") &&
                  !valid_updates_asset("demo.zip") && !valid_updates_asset("demo-*-*.zip") && !valid_updates_asset("../*.zip"),
              "community updates: an asset is a zip's name with one * for the version");
        simqvfr::launcher::ModEntry m;
        std::wstring error;
        check(simqvfr::launcher::parse_mod_manifest(R"({"id":"demo","version":"0.1.0","dll":"demo.dll","source":"https://github.com/someone/demo-mod","license":"MIT",
                                     "updates":{"repo":"someone/demo-mod","asset":"community-demo-beta-*.zip","prerelease":true}})", m, error) &&
                  m.updatesRepo == L"someone/demo-mod" && m.updatesAsset == L"community-demo-beta-*.zip" && m.updatesPrerelease &&
                  m.updatesProblem.empty(),
              "community updates: mod.json's block is read");
        check(simqvfr::launcher::parse_mod_manifest(R"({"id":"demo","version":"0.1.0","dll":"demo.dll","source":"https://github.com/someone/demo-mod","license":"MIT",
                                     "updates":{"repo":"someone/demo-mod","asset":"demo.dll"}})", m, error) &&
                  m.updatesRepo.empty() && !m.updatesProblem.empty(),
              "community updates: a bad block is left out and said, the mod still reads");
        m = {};
        check(simqvfr::launcher::parse_mod_manifest(R"({"id":"scs","version":"1.0.0","dll":"sim-qvfr-scs.dll","updates":{"repo":"someone/x","asset":"x-*.zip"}})",
                                 m, error) && m.updatesRepo.empty(),
              "community updates: a first-party mod's come from Sim-QVFR's releases only");

        // "experimental" (appended to mod.json, optional): true marks the mod and its game; anything else is no marker
        // and never a reason to refuse the manifest (older launchers ignore the field).
        {
            const std::string head = R"({"id":"demo","version":"0.1.0","dll":"demo.dll","source":"https://github.com/someone/demo-mod","license":"MIT")";
            simqvfr::launcher::ModEntry e;
            check(simqvfr::launcher::parse_mod_manifest(head + R"(,"experimental":true})", e, error) && e.experimental,
                  "mod.json experimental: true marks it");
            e = {};
            check(simqvfr::launcher::parse_mod_manifest(head + R"(,"experimental":"yes"})", e, error) && !e.experimental,
                  "mod.json experimental: not true: no marker, the manifest still reads");
            e = {};
            check(simqvfr::launcher::parse_mod_manifest(head + "}", e, error) && !e.experimental, "mod.json experimental: absent: none");
            // Assetto Corsa's mod as built: experimental, its own version and floor, its game.
            wchar_t self[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, self, MAX_PATH);
            std::string text;
            e = {};
            const bool read = read_file((fs::path(self).parent_path() / L"mods" / L"ac" / L"mod.json").wstring(), text);
            check(read && simqvfr::launcher::parse_mod_manifest(text, e, error) && e.id == L"ac" && e.experimental &&
                      !e.minSimQvfr.empty() && e.games.size() == 1 && e.games[0] == L"ac" && e.version != L"dev" &&
                      text.find("\"description\"") != std::string::npos,
                  "mod.json experimental: Assetto Corsa's mod is marked experimental, with its version, floor and description");
        }
        const std::string dl = "https://github.com/someone/demo-mod/releases/download/";
        check(community_download(dl + "v0.2.0/community-demo-beta-0.2.0.zip", L"someone/demo-mod") &&
                  !community_download(dl + "v0.2.0/../x.zip", L"someone/demo-mod") &&
                  !community_download("https://github.com/other/demo-mod/releases/download/v1/x.zip", L"someone/demo-mod") &&
                  !community_download(dl + "a/b/c.zip", L"someone/demo-mod"),
              "community updates: downloads only from the mod's own repository's releases");

        // The release zip of version 0.2.0: the mod with a SHA256.txt.
        const fs::path repoFolder = folder / "dev-releases" / "someone" / "demo-mod";
        const fs::path build = folder / "community-build";
        put(build / "mod.json", R"({"id":"demo","name":"Demo","version":"0.2.0","dll":"demo.dll","source":"https://github.com/someone/demo-mod","license":"MIT","updates":{"repo":"someone/demo-mod","asset":"community-demo-beta-*.zip"}})");
        put(build / "demo.dll", "the 0.2.0 dll");
        put(build / "SHA256.txt", simqvfr::sha256_file((build / "mod.json").c_str()) + "  mod.json\r\n" +
                                      simqvfr::sha256_file((build / "demo.dll").c_str()) + "  demo.dll\r\n");
        const fs::path asset = repoFolder / "v0.2.0" / "community-demo-beta-0.2.0.zip";
        fs::create_directories(asset.parent_path(), ec);
        const std::wstring packRelease = L"tar.exe -a -c -f \"" + asset.wstring() + L"\" -C \"" + build.wstring() + L"\" mod.json demo.dll SHA256.txt";
        check(_wsystem(packRelease.c_str()) == 0, "community updates: the release zip is made");
        const std::string zipSha = simqvfr::sha256_file(asset.c_str());
        const std::string zipSize = std::to_string(fs::file_size(asset, ec));
        const auto rel = [&](const std::string& tag, const std::string& name, const std::string& extra) {
            return R"({"tag_name": ")" + tag + R"(", )" + extra + R"("assets": [{"name": ")" + name +
                   R"(", "size": )" + zipSize + R"(, "digest": "sha256:)" + zipSha + R"(", "browser_download_url": ")" +
                   dl + tag + "/" + name + R"("}]})";
        };
        const std::string releases = "[" + rel("v0.3.0-beta", "community-demo-beta-0.3.0.zip", R"("prerelease": true, )") + "," +
                                     rel("v0.2.0", "community-demo-beta-0.2.0.zip", "") + "," +
                                     rel("v0.9.0", "community-demo-beta-0.9.0.zip", R"("draft": true, )") + "," +
                                     rel("v0.8.0", "other-mod-0.8.0.zip", "") + "]";
        put(repoFolder / "releases.json", releases);
        ModRelease r;
        check(newest_community_release(releases, L"someone/demo-mod", L"community-demo-beta-*.zip", false, r) &&
                  r.version == L"0.2.0" && r.zipSha256 == zipSha && r.tag == L"v0.2.0",
              "community updates: the newest release with a matching asset (no draft, no pre-release, no other name)");
        ModRelease pre;
        check(newest_community_release(releases, L"someone/demo-mod", L"community-demo-beta-*.zip", true, pre) &&
                  pre.version == L"0.3.0",
              "community updates: pre-releases when the mod asks for them");
        std::string body;
        std::wstring fetchError;
        check(simqvfr::launcher::fetch_community_releases(L"someone/demo-mod", (folder / "dev-releases").wstring(), body,
                                                         fetchError) && body == releases,
              "community updates: the local copy's releases.json stands in for GitHub");

        // Installed over 0.1.0: the old one kept for Go back; never recorded as first-party.
        const fs::path cmods = folder / "community-mods";
        put(cmods / "demo" / "mod.json", R"({"id":"demo","name":"Demo","version":"0.1.0","dll":"demo.dll","source":"https://github.com/someone/demo-mod","license":"MIT"})");
        put(cmods / "demo" / "demo.dll", "the 0.1.0 dll");
        const InstallResult got = install_community_release(cmods.wstring(), L"demo", L"someone/demo-mod", r,
                                                            (folder / "dev-releases").wstring(), L"0.1.0",
                                                            [](const InstallProgress&) {}, L"1.2.4-nightly.20261126");
        std::string text;
        std::wstring backupFolder, backupVersion;
        check(got.ok && read_file((cmods / "demo" / "demo.dll").wstring(), text) && text == "the 0.2.0 dll" &&
                  find_mod_backup(cmods.wstring(), L"demo", backupFolder, backupVersion) && backupVersion == L"0.1.0",
              "community updates: installed, 0.1.0 kept for Go back");
        ModRelease wrong = r;
        wrong.zipSha256 = std::string(64, 'b');
        check(!install_community_release(cmods.wstring(), L"demo", L"someone/demo-mod", wrong, (folder / "dev-releases").wstring(),
                                         L"0.2.0", [](const InstallProgress&) {}).ok,
              "community updates: a zip that doesn't match GitHub's SHA-256 is refused");
        check(!install_community_release(cmods.wstring(), L"other", L"someone/demo-mod", r, (folder / "dev-releases").wstring(),
                                         L"0.2.0", [](const InstallProgress&) {}).ok,
              "community updates: a release of another mod isn't installed in its place");
        check(!install_community_release(cmods.wstring(), L"scs", L"someone/demo-mod", r, (folder / "dev-releases").wstring(),
                                         L"1.0.0", [](const InstallProgress&) {}).ok,
              "community updates: never over one of Sim-QVFR's own mods");
        ModRelease elsewhere = r;
        elsewhere.zipUrl = "https://evil.example/community-demo-beta-0.2.0.zip";
        check(!install_community_release(cmods.wstring(), L"demo", L"someone/demo-mod", elsewhere, (folder / "dev-releases").wstring(),
                                         L"0.2.0", [](const InstallProgress&) {}).ok,
              "community updates: a download from anywhere else is refused");
    }

    // The Apps entry's version after a self-update or Go back (install.h sync_apps_version), on a key of the test's own
    // (never the installer's real one).
    {
        const std::wstring key = L"Software\\Sim-QVFR-tests\\apps-entry-" + std::to_wstring(GetCurrentProcessId());
        const auto value = [&key](const wchar_t* name) {
            wchar_t buffer[512] = {};
            DWORD size = sizeof(buffer);
            return RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_SZ, nullptr, buffer, &size) == ERROR_SUCCESS
                       ? std::wstring(buffer)
                       : std::wstring();
        };
        const auto put_value = [&key](const wchar_t* name, const std::wstring& text) {
            RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, text.c_str(),
                            static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
        };
        const std::wstring app = L"C:\\Users\\someone\\AppData\\Local\\Programs\\Sim-QVFR";
        check(!sync_apps_version(app, L"2.0.1-nightly (abc1234)", key.c_str()) && value(L"DisplayVersion").empty(),
              "apps entry: no entry (a portable copy): nothing written, no key made");
        put_value(L"InstallLocation", app + L"\\");
        put_value(L"DisplayVersion", L"2.0.0-nightly");
        check(sync_apps_version(app, L"2.0.1-nightly (abc1234)", key.c_str()) && value(L"DisplayVersion") == L"2.0.1-nightly",
              "apps entry: an update in the installed folder shows its version, without the commit");
        check(!sync_apps_version(app, L"2.0.1-nightly (abc1234)", key.c_str()), "apps entry: already shown: not written again");
        check(sync_apps_version(L"c:/users/someone/appdata/local/programs/sim-qvfr/", L"1.2.4-beta (4aed39b)", key.c_str()) &&
                  value(L"DisplayVersion") == L"1.2.4-beta",
              "apps entry: Go back to stable shows the stable version (the same folder, however it is spelled)");
        check(!sync_apps_version(L"E:\\Games\\sqvfr-portable", L"2.0.2-nightly (def5678)", key.c_str()) &&
                  value(L"DisplayVersion") == L"1.2.4-beta",
              "apps entry: a portable copy elsewhere leaves the installed copy's entry alone");
        check(!sync_apps_version(L"C:\\Users\\someone\\AppData\\Local\\Programs\\Sim-QVFR-old", L"2.0.2-nightly", key.c_str()) &&
                  value(L"DisplayVersion") == L"1.2.4-beta",
              "apps entry: a folder that only starts like the installed one is another folder");
        check(!sync_apps_version(app, L"dev", key.c_str()) && value(L"DisplayVersion") == L"1.2.4-beta",
              "apps entry: a development build changes nothing");
        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Sim-QVFR-tests");
    }

    // The built-in zip reader (zip_reader.h), for where tar.exe can't start (Wine and Proton have none): byte-exact,
    // and as careful as tar: an entry that would land outside the folder refuses the whole zip, nothing written.
    {
        const fs::path zips = folder / L"builtin-zips";
        fs::create_directories(zips);
        std::string big(200000, '\0');
        for (size_t i = 0; i < big.size(); ++i)
            big[i] = static_cast<char>((i * 7919) % 251);
        const fs::path good = zips / L"good.zip", into = zips / L"good";
        std::wstring error;
        const bool wrote = write_zip(good, {{"mod.json", "{\"id\": \"cool\"}"},
                                            {"sub/", ""},
                                            {"sub/deeper/big.bin", big},
                                            {"./dot/file.txt", "dot"},
                                            {"empty.txt", ""}});
        const bool unpacked = wrote && unpack_zip_builtin(good.wstring(), into.wstring(), error);
        check(unpacked && read_text((into / L"mod.json").wstring()) == "{\"id\": \"cool\"}" &&
                  read_text((into / L"sub" / L"deeper" / L"big.bin").wstring()) == big &&
                  read_text((into / L"dot" / L"file.txt").wstring()) == "dot" && fs::is_directory(into / L"sub") &&
                  fs::exists(into / L"empty.txt") && fs::file_size(into / L"empty.txt") == 0,
              "zip reader: files and folders byte-exact, folders made as needed");

        // Each refused zip: a decoy first (it would be written if checks ran per entry), then the bad entry.
        const auto refused = [&](const std::string& bad, const char* label) {
            const fs::path zip = zips / (std::wstring(L"bad-") + std::to_wstring(GetTickCount64()) + L".zip");
            const fs::path target = zips / L"bad" / L"inner";
            std::error_code e;
            fs::remove_all(zips / L"bad", e);
            fs::remove(zips / L"evil.txt", e);
            std::wstring why;
            const bool made = write_zip(zip, {{"decoy.txt", "x"}, {bad, "evil"}});
            const bool ok = made && !unpack_zip_builtin(zip.wstring(), target.wstring(), why) && !why.empty() &&
                            !fs::exists(target / L"decoy.txt") && !fs::exists(zips / L"evil.txt") &&
                            !fs::exists(zips / L"bad" / L"evil.txt");
            check(ok, label);
        };
        refused("../evil.txt", "zip reader: a ../ entry refuses the zip, nothing written in or outside the folder");
        refused("..\\evil.txt", "zip reader: a ..\\ entry refused the same");
        refused("sub/../../evil.txt", "zip reader: a .. further in refused");
        refused("C:/evil.txt", "zip reader: a drive path refused");
        refused("\\evil.txt", "zip reader: a rooted (backslash) path refused");
        refused("ok.txt:stream", "zip reader: an alternate data stream (':') refused");
        refused("NUL.txt", "zip reader: a device name refused");
        refused("NUL .txt", "zip reader: a device name with spaces before its extension refused");
        refused("sub/COM1 .log", "zip reader: COM1 with a space before its extension refused");
        refused("COM\u00B9.txt", "zip reader: COM with a superscript one refused");
        refused("LPT\u00B3", "zip reader: LPT with a superscript three refused");
        refused(".. /evil.txt", "zip reader: a part Windows would trim to .. refused");

        std::wstring relative;
        check(zip_entry_path(L"a\\b/c.txt", relative) && relative == L"a\\b\\c.txt" &&
                  zip_entry_path(L"./", relative) && relative.empty() && !zip_entry_path(L"/abs.txt", relative) &&
                  !zip_entry_path(L"", relative),
              "zip reader: either separator, '.' dropped, absolute and empty refused");

        // The fallback's lines in logs\install.log beside this program (install.cpp log_install).
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const std::wstring installLog = (fs::path(exe).parent_path() / L"logs" / L"install.log").wstring();
        const auto fallback_lines = [&installLog] {
            const std::string text = read_text(installLog);
            size_t n = 0;
            for (size_t at = text.find("install: tar.exe couldn't start"); at != std::string::npos;
                 at = text.find("install: tar.exe couldn't start", at + 1))
                ++n;
            return n;
        };

        // The fallback itself: a tar.exe that can't start (not there) unpacks with the built-in reader; logged.
        const fs::path fallback = zips / L"fallback";
        size_t before = fallback_lines();
        error.clear();
        check(unpack_zip_using((zips / L"no-tar.exe").wstring(), good.wstring(), fallback.wstring(), error) &&
                  read_text((fallback / L"sub" / L"deeper" / L"big.bin").wstring()) == big &&
                  fallback_lines() == before + 1,
              "zip reader: unpack_zip falls back to it when tar.exe can't start, one install.log line");
        // Windows' tar.exe still does the work where it is: no fallback line logged.
        const fs::path withTar = zips / L"with-tar";
        fs::create_directories(withTar);
        before = fallback_lines();
        error.clear();
        check(unpack_zip(good.wstring(), withTar.wstring(), error) &&
                  read_text((withTar / L"mod.json").wstring()) == "{\"id\": \"cool\"}" && fallback_lines() == before,
              "zip reader: Windows' tar.exe used first where it is (no fallback line)");
        // A tar that started and failed keeps its own error (no fallback): a zip that isn't one.
        const fs::path junk = zips / L"junk.zip";
        std::ofstream(junk, std::ios::binary) << "not a zip";
        before = fallback_lines();
        error.clear();
        check(!unpack_zip(junk.wstring(), withTar.wstring(), error) &&
                  error == simqvfr::lang::tr(L"the zip couldn't be unpacked") && fallback_lines() == before,
              "zip reader: a tar that ran and failed keeps its error");
    }

    fs::remove_all(folder, ec);
    return test_result();
}
