// Offline check of the launcher's launch checks (preflight.h): the game build, Steam and the game, Cheeky's loader left behind,
// runtime and layer, OpenXR Toolkit's place and Turbo mode, eye tracking, and the files' hashes.
#include "launcher_test_kit.h"

#include "engine/dxc_files.h"

int SIM_QVFR_TEST_MAIN() {
    folder = temp_path(L"simqvfr-launcher-preflight-test");
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder);

    // Launch checks (preflight.h): the game build, Steam and ACE, Cheeky's loader left behind, Turbo modes,
    // eye tracking.
    {
        const auto find = [](const std::vector<Check>& checks, const char* id) -> const Check* {
            for (const Check& c : checks)
                if (c.id == id)
                    return &c;
            return nullptr;
        };
        PreflightInput in;
        in.gameExe = L"K:\\Steam\\steamapps\\common\\Assetto Corsa EVO\\AssettoCorsaEVO.exe";
        in.build = BuildState::Supported;
        std::vector<Check> checks = preflight_checks(in);
        check(worst_tone(checks) == CheckTone::Ok && find(checks, "build") && find(checks, "steam") &&
                  find(checks, "cheeky_loader") && !find(checks, "game_running"),
              "preflight: all clear: build, Steam and the game folder pass");

        // ACE's four views: the shader compiler's files beside Sim-QVFR (engine/dxc_files.h), read from the files
        // themselves. dxcompiler.dll missing, or not a DLL (a damaged copy): a Bad check that holds the launch for a
        // confirm and names the file; dxil.dll missing: a Warn; both there as x64 DLLs (control: a copy of
        // kernel32.dll under each name): Ok; not looked at (another game, the replay, Off): no check.
        {
            const fs::path dir = fs::path(folder) / L"dxc";
            fs::create_directories(dir, ec);
            const std::wstring compiler = (dir / L"dxcompiler.dll").wstring(),
                               validator = (dir / L"dxil.dll").wstring();
            auto run = [&]() {
                PreflightInput d = in;
                d.dxcompilerPath = compiler, d.dxilPath = validator;
                d.dxcompilerState = static_cast<int>(simqvfr::dxc::file_state(compiler));
                d.dxilState = static_cast<int>(simqvfr::dxc::file_state(validator));
                return preflight_checks(d);
            };
            const std::vector<Check> missing = run();
            const Check* m = find(missing, "shader-compiler");
            const bool missingOk = m && m->tone == CheckTone::Bad && m->confirm &&
                                   m->detail.find(L"dxcompiler.dll") != std::wstring::npos &&
                                   m->fix == CheckFix::OpenReleases;
            {
                std::ofstream junk(compiler, std::ios::binary);
                junk << "not a DLL";
            }
            const std::vector<Check> damaged = run();
            const Check* dm = find(damaged, "shader-compiler");
            const bool damagedOk = dm && dm->tone == CheckTone::Bad &&
                                   simqvfr::dxc::file_state(compiler) == simqvfr::dxc::FileState::NotDll;
            wchar_t sys[MAX_PATH] = {};
            GetSystemDirectoryW(sys, MAX_PATH);
            fs::copy_file(fs::path(sys) / L"kernel32.dll", compiler, fs::copy_options::overwrite_existing, ec);
            const std::vector<Check> noValidator = run();
            const Check* nv = find(noValidator, "shader-compiler");
            // (dxil.dll only checks and signs the twins' shaders: without it they are made unchecked, a Warn)
            const bool noValidatorOk =
                nv && nv->tone == CheckTone::Warn && !nv->confirm && nv->detail.find(L"dxil.dll") != std::wstring::npos;
            fs::copy_file(fs::path(sys) / L"kernel32.dll", validator, fs::copy_options::overwrite_existing, ec);
            const std::vector<Check> there = run();
            const Check* t = find(there, "shader-compiler");
            const bool thereOk = t && t->tone == CheckTone::Ok;
            const bool notLooked = !find(checks, "shader-compiler");
            const bool ok = missingOk && damagedOk && noValidatorOk && notLooked;
            std::printf(
                "launcher_preflight gate shader compiler: missing named=%d, damaged named=%d, dxil.dll missing "
                "a warning=%d, "
                "not looked at: no check=%d -> %s\n",
                missingOk ? 1 : 0, damagedOk ? 1 : 0, noValidatorOk ? 1 : 0, notLooked ? 1 : 0, ok ? "PASS" : "CHECK");
            check(ok, "preflight: the shader compiler's files missing or damaged: a Bad check naming the file");
            std::printf("launcher_preflight gate shader compiler control: both files there as x64 DLLs, Ok=%d -> %s\n",
                        thereOk ? 1 : 0, thereOk ? "FAIL as it must" : "CHECK");
            check(thereOk, "preflight: the control: the files there pass the check");
        }

        // Administrator rights: the game would inherit them and its OpenXR loader ignore the layer folder.
        check(find(checks, "elevated") && find(checks, "elevated")->tone == CheckTone::Ok,
              "preflight: a launcher with normal rights passes the administrator check");
        {
            PreflightInput e = in;
            e.elevated = true;
            e.parent = L"SimHub.exe";
            std::vector<Check> elevatedChecks = preflight_checks(e);
            const Check* elevated = find(elevatedChecks, "elevated");
            check(elevated && elevated->tone == CheckTone::Warn && !elevated->confirm &&
                      elevated->detail.find(L"machine-wide") != std::wstring::npos &&
                      elevated->detail.find(L"SimHub.exe") != std::wstring::npos,
                  "preflight: elevated, the launch registers its layers: a note, not held back, naming who started it");
            e.elevatedRegistration = false;
            elevatedChecks = preflight_checks(e);
            elevated = find(elevatedChecks, "elevated");
            check(elevated && elevated->tone == CheckTone::Bad && elevated->confirm &&
                      elevated->detail.find(L"SimHub.exe") != std::wstring::npos &&
                      elevated->detail.find(L"elevated_registration=0") != std::wstring::npos,
                  "preflight: elevated with registration off holds the launch back and names the program that started it");
            e.parent = L"explorer.exe";
            elevatedChecks = preflight_checks(e);
            elevated = find(elevatedChecks, "elevated");
            check(elevated && elevated->detail.find(L"Compatibility tab") != std::wstring::npos,
                  "preflight: elevated from Explorer: the answer is a normal double-click or the Compatibility tab");
            e.mode = LaunchMode::Off;
            elevatedChecks = preflight_checks(e);
            check(find(elevatedChecks, "elevated")->tone == CheckTone::Warn && !find(elevatedChecks, "elevated")->confirm,
                  "preflight: elevated with mode=off is only a warning");
        }
        std::printf("info preflight: this test runs %s (started by %ls)\n",
                    launcher_elevated() ? "as administrator" : "with normal rights", parent_process_name().c_str());

        in.build = BuildState::Unsupported;
        simqvfr::games::set_launcher_game(xplane::kGame);  // a game whose QVFR is pinned to its builds
        checks = preflight_checks(in);
        const Check* build = find(checks, "build");
        check(!xplane::kGame.anyBuild && build && build->tone == CheckTone::Bad && build->confirm &&
                  build->fix == CheckFix::OpenReleases && worst_tone(checks) == CheckTone::Bad &&
                  first_with(checks, CheckTone::Bad) == build,
              "preflight: an updated game holds the launch back and points at the releases");
        in.mode = LaunchMode::Off;
        checks = preflight_checks(in);
        build = find(checks, "build");
        check(build && build->tone == CheckTone::Warn && !build->confirm, "preflight: mode=off patches nothing: only a warning");
        in.mode = LaunchMode::Qvfr;
        simqvfr::games::set_launcher_game(ace::kGame);
        {  // ACE: its fingerprints decide at the start (games/ace/fingerprint.h): a note that says so, not a hold.
            checks = preflight_checks(in);
            build = find(checks, "build");
            check(ace::kGame.anyBuild && ace::kGame.fingerprinted && build && build->tone == CheckTone::Warn &&
                      !build->confirm && build->fix == CheckFix::OpenReleases &&
                      build->detail.find(L"checks the game when it starts") != std::wstring::npos,
                  "preflight: ACE on a build Sim-QVFR wasn't tested on: a warning that its start decides, not held back");
        }
        {  // A game whose QVFR runs on any build (LMU): an update or a beta branch is a note, not a hold.
            simqvfr::games::set_launcher_game(lmu::kGame);
            checks = preflight_checks(in);
            build = find(checks, "build");
            check(lmu::kGame.anyBuild && !lmu::kGame.fingerprinted && build && build->tone == CheckTone::Warn &&
                      !build->confirm && build->fix == CheckFix::OpenReleases &&
                      build->detail.find(L"Foveated rendering, DLSS and FSR still run") != std::wstring::npos,
                  "preflight: LMU on a build Sim-QVFR wasn't made for: a warning, the launch not held back");
            simqvfr::games::set_launcher_game(ace::kGame);
        }
        {  // Assetto Corsa: no build pinned at all (nothing of its code used): any build is fine, said as OK.
            simqvfr::games::set_launcher_game(ac::kGame);
            checks = preflight_checks(in);
            build = find(checks, "build");
            check(ac::kGame.anyBuild && ac::kGame.buildCount == 0 && build && build->tone == CheckTone::Ok &&
                      build->title.find(L"Any game build") != std::wstring::npos,
                  "preflight: Assetto Corsa (no build pinned): any build, OK");
            simqvfr::games::set_launcher_game(ace::kGame);
        }
        in.build = BuildState::Hashing;
        checks = preflight_checks(in);
        check(find(checks, "build")->tone == CheckTone::Pending && worst_tone(checks) == CheckTone::Ok,
              "preflight: still hashing holds nothing back");
        check(build_state("", true) == BuildState::Hashing && build_state("", false) == BuildState::Unknown &&
                  build_state("00", false) == BuildState::Unsupported &&
                  build_state(ace::kBuilds[0], false) == BuildState::Supported &&
                  build_state("3f92e5da45c940868adde809c1aed837bbf3f8dabf923ce87cddc6d0b84199d3", false) ==
                      BuildState::Supported &&
                  build_state("a8d671543a04dbe0797c00e762be70a70bd52400d491074c874dea899ce4b3a1", false) ==
                      BuildState::Supported,
              "preflight: build_state from the exe's hash");
        // The games: found by exe name in any case; the launcher starts ACE; ACC's build isn't ACE's.
        check(simqvfr::games::game_for_exe(L"AssettoCorsaEVO.exe") == &ace::kGame &&
                  simqvfr::games::game_for_exe(L"ac2-win64-shipping.EXE") == &acc::kGame &&
                  simqvfr::games::game_for_exe(L"x-plane.exe") == &xplane::kGame &&
                  simqvfr::games::game_for_exe(L"acc.exe") == nullptr && simqvfr::games::game_for_exe(nullptr) == nullptr &&
                  &simqvfr::games::launcher_game() == &ace::kGame &&
                  simqvfr::games::supported_build(acc::kGame, acc::kBuilds[0]) &&
                  !simqvfr::games::supported_build(ace::kGame, acc::kBuilds[0]) &&
                  simqvfr::games::supported_build(xplane::kGame, xplane::kBuilds[0]),
              "games: lookup by exe, the launcher's game, builds per game");
        in.build = BuildState::Supported;

        // The launcher's game ([launcher] game): by id in any case; ACC's launch and what it has so far.
        std::size_t count = 0;
        const simqvfr::games::GameInfo* const* all = simqvfr::games::all_games(count);
        check(count == 8 && all[5] == &ets2::kGame && all[6] == simqvfr::games::game_by_id("rf2") && all[7] == &ac::kGame &&
                  simqvfr::games::game_by_id("AC") == &ac::kGame && all[0] == &ace::kGame && all[1] == &acc::kGame && all[2] == &xplane::kGame &&
                  all[3] == &lmu::kGame && all[4] == &ats::kGame && simqvfr::games::game_by_id("ATS") == &ats::kGame && simqvfr::games::game_by_id("ACC") == &acc::kGame &&
                  simqvfr::games::game_by_id("XPlane") == &xplane::kGame && simqvfr::games::game_by_id("LMU") == &lmu::kGame &&
                  simqvfr::games::game_by_id("nope") == nullptr,
              "games: the launcher's list, found by id in any case");
        // Le Mans Ultimate: started as its own exe (not EasyAntiCheat's bootstrapper) in its own OpenXR, identity only;
        // its anti-cheat processes listed, none for the other games.
        {
            std::wstring found;
            const bool lmuAntiCheatListed =
                lmu::kGame.antiCheat && std::wstring(lmu::kGame.antiCheat[0]) == L"start_protected_game.exe" &&
                !ace::kGame.antiCheat && !acc::kGame.antiCheat && !xplane::kGame.antiCheat &&
                !simqvfr::games::anticheat_running(ace::kGame, found) && found.empty();
            check(std::wstring(lmu::kGame.exeName) == L"Le Mans Ultimate.exe" && std::wstring(lmu::kGame.launchArgs) == L"+XR" &&
                      lmu::kGame.openComposite == nullptr && lmu::kGame.features.fovCrop && lmu::kGame.features.helmet &&
                      lmu::kGame.features.liveResolution &&
                      simqvfr::games::game_for_exe(L"le mans ultimate.exe") == &lmu::kGame &&
                      simqvfr::games::supported_build(lmu::kGame, lmu::kBuilds[0]) &&
                      simqvfr::games::supported_build(
                          lmu::kGame, "1cfbeb123d0314589e18e4bb406278d0112754d6604fca8c3bab11417ad9eccc") &&
                      lmuAntiCheatListed,
                  "games: Le Mans Ultimate's identity (own OpenXR, +XR, FOV crop, helmet and live resolution, "
                  "anti-cheat listed)");
        }
        check(acc::kGame.openComposite && !ace::kGame.openComposite && std::wstring(acc::kGame.exeFolder) ==
                  L"AC2\\Binaries\\Win64" && std::wstring(ace::kGame.exeFolder).empty() &&
                  acc::kGame.features.helmet &&
                  acc::kGame.features.liveResolution && acc::kGame.features.fovCrop &&
                  ace::kGame.features.helmet && ace::kGame.features.liveResolution && ace::kGame.features.fovCrop,
              "games: ACC through OpenComposite, its exe in a subfolder, with the helmet, live resolution and FOV crop as ACE");
        check(ats::kGame.features.layerMultiView && ets2::kGame.features.layerMultiView && !ats::kGame.features.multiView &&
                  !ets2::kGame.features.multiView && !lmu::kGame.features.layerMultiView &&
                  !acc::kGame.features.layerMultiView && !ace::kGame.features.layerMultiView,
              "games: ATS and ETS2 draw their focus view by multi-view through the D3D11 layer (the launcher's wording), "
              "not by LMU's multi-view layout");
        check(!find(checks, "opencomposite"), "preflight: ACE needs no OpenComposite");
        simqvfr::games::set_launcher_game(acc::kGame);
        in.openComposite = OpenComposite::Valve;
        checks = preflight_checks(in);
        const Check* oc = find(checks, "opencomposite");
        check(oc && oc->tone == CheckTone::Bad && oc->confirm && oc->fix == CheckFix::OpenGuide &&
                  oc->fixTarget == kOpenCompositeGuideUrl,
              "preflight: ACC without OpenComposite holds the launch back and points at the guide");
        in.openComposite = OpenComposite::Installed;
        checks = preflight_checks(in);
        check(find(checks, "opencomposite") && find(checks, "opencomposite")->tone == CheckTone::Ok &&
                  worst_tone(checks) == CheckTone::Ok,
              "preflight: ACC with OpenComposite: all clear");
        in.openComposite = OpenComposite::Unknown;
        // A game a mod adds through OpenVR (mod.json "openvr"): OpenComposite the player puts in place (the guide:
        // Sim-QVFR ships and copies none), or the mod's own file, which the Fix puts in place; someone else's file named,
        // never replaced.
        {
            in.openvr.on = true;
            in.openvr.path = L"K:\\Games\\AMS2\\x64\\openvr_api.dll";
            in.openvr.found = OpenVrDll::Valve;
            checks = preflight_checks(in);
            const Check* vr = find(checks, "openvr");
            check(vr && vr->tone == CheckTone::Bad && vr->confirm && vr->fix == CheckFix::OpenGuide &&
                      vr->fixTarget == kOpenCompositeGuideUrl && !find(checks, "opencomposite") &&
                      vr->detail.find(in.openvr.path) != std::wstring::npos,
                  "preflight: OpenComposite wanted, SteamVR's there: the guide (the player replaces it), the path named");
            in.openvr.found = OpenVrDll::Other;
            checks = preflight_checks(in);
            vr = find(checks, "openvr");
            check(vr && vr->tone == CheckTone::Bad && vr->fix == CheckFix::ShowFile && vr->fixTarget == in.openvr.path &&
                      vr->detail.find(in.openvr.path) != std::wstring::npos,
                  "preflight: someone else's openvr_api.dll is named and shown, never installed over");
            in.openvr.found = OpenVrDll::OpenComposite;
            checks = preflight_checks(in);
            vr = find(checks, "openvr");
            check(vr && vr->tone == CheckTone::Ok, "preflight: OpenComposite in place: all clear");
            in.openvr.modProvides = true;
            in.openvr.found = OpenVrDll::Valve;
            in.openvr.source = L"K:\\Sim-QVFR\\mods\\ams2\\openvr_api.dll";
            checks = preflight_checks(in);
            vr = find(checks, "openvr");
            check(vr && vr->tone == CheckTone::Bad && vr->confirm && vr->fix == CheckFix::InstallOpenVr &&
                      vr->fixTarget == in.openvr.path && vr->detail.find(L"openvr_api.dll.sim-qvfr-backup") != std::wstring::npos,
                  "preflight: the mod ships its own, SteamVR's there: Use the mod's file, the backup named");
            in.openvr.found = OpenVrDll::OpenComposite;
            checks = preflight_checks(in);
            vr = find(checks, "openvr");
            check(vr && vr->tone == CheckTone::Warn && vr->fix == CheckFix::InstallOpenVr && !vr->confirm,
                  "preflight: another OpenComposite build than the mod's own: a note, and Use the mod's file");
            in.openvr.source.clear();
            in.openvr.found = OpenVrDll::Valve;
            checks = preflight_checks(in);
            vr = find(checks, "openvr");
            check(vr && vr->tone == CheckTone::Bad && vr->fix == CheckFix::None,
                  "preflight: the mod's file missing from its folder: no Fix to offer");
            in.openvr.found = OpenVrDll::Expected;
            checks = preflight_checks(in);
            vr = find(checks, "openvr");
            check(vr && vr->tone == CheckTone::Ok, "preflight: the mod's own file in place: all clear");
            in.openvr.found = OpenVrDll::Accepted;
            checks = preflight_checks(in);
            vr = find(checks, "openvr");
            const bool acceptedProvides = vr && vr->tone == CheckTone::Ok && vr->fix == CheckFix::None;
            in.openvr.modProvides = false;
            checks = preflight_checks(in);
            vr = find(checks, "openvr");
            check(acceptedProvides && vr && vr->tone == CheckTone::Ok && vr->fix == CheckFix::None,
                  "preflight: a file the mod accepts: all clear, no Fix (its own file or OpenComposite wanted)");
            in.openvr = {};
        }
        // openvr_dll.h on files: what is there, the Fix, and the mod's removal.
        {
            const fs::path vr = folder / "openvr-game";
            fs::create_directories(vr / "x64");
            const std::wstring dll = (vr / "x64" / "openvr_api.dll").wstring(), backup = dll + L".sim-qvfr-backup";
            const std::string valve = "MZ...OpenVR loader...Valve";
            std::string valveWide = "MZ...C\0o\0m\0p\0a\0n\0y\0N\0a\0m\0e\0...";
            valveWide += std::string("V\0a\0l\0v\0e\0 \0C\0o\0r\0p\0", 20);
            write_file((vr / "oc.dll").wstring(), std::string("MZ...OpenComposite...runtime"));
            write_file((vr / "mods.dll").wstring(), std::string("MZ...OpenComposite...the mod's own build"));
            write_file((vr / "proxy.dll").wstring(), std::string("MZ...someone else's proxy"));
            write_file((vr / "wide.dll").wstring(), valveWide);
            const std::wstring ocDll = (vr / "oc.dll").wstring(), mods = (vr / "mods.dll").wstring();
            check(classify_openvr_dll(dll) == OpenVrDll::Missing && classify_openvr_dll(ocDll) == OpenVrDll::OpenComposite &&
                      classify_openvr_dll((vr / "proxy.dll").wstring()) == OpenVrDll::Other &&
                      classify_openvr_dll((vr / "wide.dll").wstring()) == OpenVrDll::Valve &&
                      classify_openvr_dll(mods, mods) == OpenVrDll::Expected && classify_openvr_dll(ocDll, mods) == OpenVrDll::OpenComposite,
                  "openvr_dll: missing, OpenComposite's, someone else's, SteamVR's (its version resource), the mod's own");
            // OpenVR 0.9.12 (Automobilista 2's) names no Valve: known by its size and SHA-256.
            const std::string v0912 = "51fd601ca62cb40b55d73ec9436fc9bcf36d5c48f1d4fb65581b45a8c2ac6614";
            write_file((vr / "same-size.dll").wstring(), std::string(243200, 'x'));
            check(known_valve_openvr(243200, v0912) && !known_valve_openvr(243201, v0912) &&
                      !known_valve_openvr(243200, std::string(64, '0')) &&
                      classify_openvr_dll((vr / "same-size.dll").wstring()) == OpenVrDll::Other,
                  "openvr_dll: SteamVR's OpenVR 0.9.12 known by size and SHA-256; another file of its size isn't");
            write_file(dll, valve);
            check(!install_openvr_dll(dll, ocDll, {}).empty() && !install_openvr_dll(dll, ocDll, mods).empty() &&
                      read_text(dll) == valve && !fs::exists(backup),
                  "openvr_dll: nothing but the mod's own file is ever copied in (no OpenComposite of Sim-QVFR's)");
            check(install_openvr_dll(dll, mods, mods).empty() && classify_openvr_dll(dll, mods) == OpenVrDll::Expected &&
                      read_text(backup) == valve,
                  "openvr_dll: the mod's own file in, SteamVR's kept beside it");
            write_file(mods, "MZ...OpenComposite...the mod's next build");
            check(install_openvr_dll(dll, mods, mods).empty() && classify_openvr_dll(dll, mods) == OpenVrDll::Expected &&
                      read_text(backup) == valve,
                  "openvr_dll: the mod's updated file over its older one, the original backup kept");
            bool restored = false;
            check(restore_openvr_dll(dll, mods, restored).empty() && restored && read_text(dll) == valve &&
                      !fs::exists(backup),
                  "openvr_dll: the mod removed: SteamVR's back");
            check(restore_openvr_dll(dll, mods, restored).empty() && !restored, "openvr_dll: no backup, nothing to do");
            write_file(dll, "MZ...someone else's proxy");
            check(!install_openvr_dll(dll, mods, mods).empty() && read_text(dll) == "MZ...someone else's proxy" && !fs::exists(backup),
                  "openvr_dll: someone else's file is never installed over");
            write_file(backup, valve);
            check(!restore_openvr_dll(dll, {}, restored).empty() && !restored && read_text(dll) == "MZ...someone else's proxy" &&
                      fs::exists(backup),
                  "openvr_dll: removal leaves someone else's file, and SteamVR's beside it");
            // The mod's "accept": a standalone release's proxy that loads OpenComposite (so names it), by its text.
            const auto utf16 = [](std::string_view text) {
                std::string w;
                for (char c : text)
                    w += std::string{c, '\0'};
                return w;
            };
            const std::vector<std::string> accept = {"ams2_qvfr_proxy_mode"};
            const std::string proxy = "MZ...OpenComposite...ams2_qvfr_proxy_mode...";
            const std::string proxyWide = "MZ..." + utf16("OpenComposite") + "..." + utf16("ams2_qvfr_proxy_mode");
            write_file(dll, proxy);
            write_file((vr / "proxy-wide.dll").wstring(), proxyWide);
            check(classify_openvr_dll(dll, mods, accept) == OpenVrDll::Accepted &&
                      classify_openvr_dll((vr / "proxy-wide.dll").wstring(), mods, accept) == OpenVrDll::Accepted &&
                      classify_openvr_dll(dll, mods) == OpenVrDll::OpenComposite &&
                      classify_openvr_dll(mods, mods, {"MZ...OpenComposite"}) == OpenVrDll::Expected &&
                      openvr_dll_ready(OpenVrDll::Accepted, true) && openvr_dll_ready(OpenVrDll::Accepted, false),
                  "openvr_dll: an accepted file (ASCII or UTF-16) before OpenComposite's name, after the mod's own");
            check(!install_openvr_dll(dll, mods, mods, accept).empty() && read_text(dll) == proxy &&
                      read_text(backup) == valve,
                  "openvr_dll: a file the mod accepts is never installed over");
            check(restore_openvr_dll(dll, mods, restored, accept).empty() && !restored && read_text(dll) == proxy &&
                      read_text(backup) == valve,
                  "openvr_dll: removal leaves a file the mod accepts, SteamVR's beside it");
            check(restore_openvr_dll(dll, mods, restored).empty() && restored && read_text(dll) == valve,
                  "openvr_dll: without accept the proxy counts as OpenComposite: SteamVR's put back (as before)");
            std::error_code e;
            fs::remove_all(vr, e);
        }
        // A game started through another program beside its exe (a mod's launchExe: AMS2.exe starts AMS2AVX.exe).
        {
            simqvfr::games::GameInfo stub = ace::kGame;
            stub.launchExe = L"Starter.exe";
            simqvfr::games::set_launcher_game(stub);
            check(!find(preflight_checks(in), "launch_exe"), "preflight: the starting program beside the exe says nothing");
            in.launchExeFound = false;
            checks = preflight_checks(in);
            const Check* le = find(checks, "launch_exe");
            check(le && le->tone == CheckTone::Bad && le->fix == CheckFix::ChooseGameFolder &&
                      le->title.find(L"Starter.exe") != std::wstring::npos &&
                      le->detail.find(L"AssettoCorsaEVO.exe") != std::wstring::npos,
                  "preflight: the starting program missing: both files named, Choose folder");
            // Above the exe's folder (ACC's ..\..\..\acc.exe): named by its file name, no relative path.
            stub.launchExe = L"..\\..\\..\\Starter.exe";
            checks = preflight_checks(in);
            le = find(checks, "launch_exe");
            check(le && le->title.find(L"Starter.exe") != std::wstring::npos &&
                      le->title.find(L"..") == std::wstring::npos && le->detail.find(L"..") == std::wstring::npos,
                  "preflight: a starting program above the exe's folder is named by its file name");
            simqvfr::games::set_launcher_game(ace::kGame);
            check(!find(preflight_checks(in), "launch_exe"), "preflight: a game with no launchExe never checks one");
            in.launchExeFound = true;
        }
        simqvfr::games::set_launcher_game(ace::kGame);
        {
            // ACE 0.10's Single pass stereo (vr.videosettings): off holds the launch back; with the game's quad views on,
            // a warning (its own quad views run instead); on or unknown, no check.
            PreflightInput a = in;
            a.build = BuildState::Supported;
            check(!find(preflight_checks(a), "ace_single_pass_stereo"), "preflight: ACE's settings unknown: no stereo check");
            a.aceSinglePassStereo = 1;
            check(!find(preflight_checks(a), "ace_single_pass_stereo"), "preflight: ACE's Single pass stereo on: no check");
            a.aceSinglePassStereo = 0;
            a.aceQuadViews = 0;
            std::vector<Check> sps = preflight_checks(a);
            const Check* off = find(sps, "ace_single_pass_stereo");
            check(off && off->tone == CheckTone::Warn && !off->confirm &&
                      off->detail.find(L"turns it on") != std::wstring::npos && !find(sps, "ace_quad_views"),
                  "preflight: ACE's Single pass stereo off: a note that Launch turns it on, nothing held back");
            a.aceQuadViews = 1;
            sps = preflight_checks(a);
            const Check* quadViews = find(sps, "ace_quad_views");
            check(quadViews && quadViews->tone == CheckTone::Warn && !quadViews->confirm &&
                      quadViews->detail.find(L"turns them off") != std::wstring::npos,
                  "preflight: ACE's quad views on: a note that Launch turns them off, nothing held back");
            a.mode = LaunchMode::Off;
            check(!find(preflight_checks(a), "ace_single_pass_stereo"), "preflight: mode=off: no stereo check");
        }
        {
            // The game's mod older than this Sim-QVFR runs (version_compare.h first_party_mod_floor): held back, named.
            PreflightInput m = in;
            check(!find(preflight_checks(m), "mod_floor"), "preflight: the mod new enough: no mod check");
            m.modTooOldName = L"Le Mans Ultimate";
            m.modTooOldVersion = L"1.0.0";
            m.modFloor = L"1.0.1";
            const std::vector<Check> mc = preflight_checks(m);
            const Check* floor = find(mc, "mod_floor");
            check(floor && floor->tone == CheckTone::Bad && floor->confirm &&
                      floor->title.find(L"Le Mans Ultimate") != std::wstring::npos &&
                      floor->detail.find(L"1.0.1") != std::wstring::npos && floor->detail.find(L"1.0.0") != std::wstring::npos,
                  "preflight: the mod too old: a held-back check naming the mod, its version and the one needed");
        }
        write_file((folder / "valve_openvr.dll").wstring(), std::string("MZ...OpenVR Loader DLL...Valve"));
        write_file((folder / "oc_openvr.dll").wstring(), std::string("MZ...OpenComposite...runtime"));
        check(open_composite((folder / "valve_openvr.dll").wstring()) == OpenComposite::Valve &&
                  open_composite((folder / "oc_openvr.dll").wstring()) == OpenComposite::Installed &&
                  open_composite((folder / "missing_openvr.dll").wstring()) == OpenComposite::Missing,
              "open_composite: OpenComposite's names itself, Valve's doesn't, a missing one is missing");

        {
            // Sim-QVFR's own DLSS (LMU): multi-view rendering, then its nvngx_dlss.dll (the included one or the player's)
            // and its version.
            simqvfr::games::set_launcher_game(lmu::kGame);
            PreflightInput o = in;
            o.ownDlss = true;
            o.ownDlssIncluded = true;
            o.ownDlssFound = true;
            o.ownDlssPath = L"C:\\Sim-QVFR\\layer\\nvngx_dlss.dll";
            o.ownDlssVersion = L"310.9.1.0";
            std::vector<Check> ownChecks = preflight_checks(o);
            const Check* ready = find(ownChecks, "own_dlss");
            check(ready && ready->tone == CheckTone::Ok && ready->title.find(L"310.9.1.0") != std::wstring::npos &&
                      ready->detail.find(L"Sim-QVFR includes") != std::wstring::npos,
                  "preflight: the included DLSS 310 DLL is ready, its version named");
            o.ownDlssFound = false;
            o.ownDlssVersion.clear();
            ownChecks = preflight_checks(o);
            const Check* gone = find(ownChecks, "own_dlss");
            check(gone && gone->tone == CheckTone::Warn && gone->fix == CheckFix::OpenDlss &&
                      gone->detail.find(L"C:\\Sim-QVFR\\layer\\nvngx_dlss.dll") != std::wstring::npos &&
                      gone->detail.find(L"install Sim-QVFR again") != std::wstring::npos &&
                      gone->detail.find(L"without DLSS") != std::wstring::npos,
                  "preflight: the included DLL missing warns where it looked, to install again, and that DLSS won't run");
            o.ownDlssIncluded = false;
            o.ownDlssFound = true;
            o.ownDlssPath = L"K:\\ACE\\nvngx_dlss.dll";
            o.ownDlssVersion = L"310.9.16.0";
            ownChecks = preflight_checks(o);
            const Check* yours = find(ownChecks, "own_dlss");
            check(yours && yours->tone == CheckTone::Ok && yours->detail.find(L"Your nvngx_dlss.dll") != std::wstring::npos,
                  "preflight: a DLL the player chose is ready, named as theirs");
            o.ownDlssVersion = L"2.5.1.0";
            ownChecks = preflight_checks(o);
            const Check* older = find(ownChecks, "own_dlss");
            check(older && older->tone == CheckTone::Warn && older->fix == CheckFix::OpenDlss && !older->confirm,
                  "preflight: an older DLSS warns and opens the DLSS pane, without stopping the launch");
            o.ownDlssFound = false;
            o.ownDlssVersion.clear();
            ownChecks = preflight_checks(o);
            const Check* missing = find(ownChecks, "own_dlss");
            check(missing && missing->tone == CheckTone::Warn && missing->fix == CheckFix::OpenDlss &&
                      missing->detail.find(L"K:\\ACE\\nvngx_dlss.dll") != std::wstring::npos &&
                      missing->detail.find(L"the one Sim-QVFR includes") != std::wstring::npos,
                  "preflight: a chosen nvngx_dlss.dll gone warns where it looked, and that the included one is taken");
            check(dlss_dll_path(L"", L"C:\\Sim-QVFR\\layer") == L"C:\\Sim-QVFR\\layer\\nvngx_dlss.dll" &&
                      dlss_dll_path(L"K:\\ACE", L"C:\\Sim-QVFR\\layer") == L"K:\\ACE\\nvngx_dlss.dll" &&
                      dlss_dll_path(L"", L"").empty(),
                  "dlss_dll_path: the chosen folder's, else the included one beside the layer");
            o.ownDlss = false;
            check(!find(preflight_checks(o), "own_dlss"), "preflight: Sim-QVFR's DLSS off: no check");
            simqvfr::games::set_launcher_game(ace::kGame);
            check(version_major(L"310.9.1.0") == 310 && version_major(L"2.2.15.0") == 2 && version_major(L"") == -1 &&
                      version_major(L"x1") == -1,
                  "version_major: a file version's first number");
            check(!file_version(L"C:\\Windows\\System32\\kernel32.dll").empty() &&
                      file_version((folder / "missing.dll").wstring()).empty(),
                  "file_version: a system DLL has one, a missing file none");
        }

        in.steamRunning = false;
        in.gameRunning = true;
        checks = preflight_checks(in);
        check(find(checks, "steam")->tone == CheckTone::Bad && find(checks, "steam")->fix == CheckFix::StartSteam &&
                  find(checks, "game_running") && find(checks, "game_running")->tone == CheckTone::Bad,
              "preflight: Steam not running and ACE already running");
        in.gameHasLayer = true;
        checks = preflight_checks(in);
        check(find(checks, "game_running") && find(checks, "game_running")->tone == CheckTone::Ok && !find(checks, "game_running")->confirm,
              "preflight: ACE running with Sim-QVFR (launched from here) is no problem");
        in.gameHasLayer = false;
        in.gameStarting = true;
        checks = preflight_checks(in);
        check(find(checks, "game_running") && find(checks, "game_running")->tone == CheckTone::Ok &&
                  find(checks, "game_running")->title.find(L"is starting") != std::wstring::npos,
              "preflight: ACE launched from here, Sim-QVFR not loaded yet: starting, not running without it");
        in.gameStarting = false;
        in.steamRunning = true;
        in.gameRunning = false;
        in.gameExe.clear();
        checks = preflight_checks(in);
        check(find(checks, "game") && find(checks, "game")->tone == CheckTone::Bad && !find(checks, "build") &&
                  !find(checks, "cheeky_loader"),
              "preflight: no game: no build or game folder check");
        check(find(checks, "game")->fix == CheckFix::ChooseGameFolder && find(checks, "game")->fixLabel == L"Choose folder…" &&
                  find(checks, "game")->detail.find(L"game_dir") == std::wstring::npos,
              "preflight: no game: a Choose folder button, no ini key to edit by hand");
        in.gameExe = L"K:\\Steam\\steamapps\\common\\Assetto Corsa EVO\\AssettoCorsaEVO.exe";

        // Cheeky's loader: found by its name in the DLL, a different dxgi.dll left alone.
        const fs::path game = folder / "game";
        fs::create_directories(game);
        write_file((game / "dxgi.dll").wstring(), std::string("MZ\0\0CheekyFoveatedDLSS loader", 30));
        write_file((game / "version.dll").wstring(), "MZ some other proxy");
        in.cheekyLoaders = cheeky_loaders(game.wstring());
        checks = preflight_checks(in);
        const Check* loader = find(checks, "cheeky_loader");
        check(in.cheekyLoaders.size() == 1 && in.cheekyLoaders[0].ends_with(L"dxgi.dll") && loader &&
                  loader->tone == CheckTone::Bad && loader->fix == CheckFix::ShowFile && loader->fixTarget == in.cheekyLoaders[0],
              "preflight: Cheeky's dxgi.dll in the game folder; another version.dll left alone");
        check(cheeky_loaders((folder / "nowhere").wstring()).empty(), "preflight: no game folder files, no loaders");
        in.cheekyLoaders.clear();

        const auto moved = [](const char* name) {
            MovedLayer m;
            m.name = name;
            return m;
        };
        in.toolkitTurbo = 1;
        in.layers.below = {moved(kToolkitLayer), moved(kCheekyLayer)};
        // Sim-QVFR's own Turbo mode ([cpu] turbo): Toolkit's as well is two turbos stacked.
        check(!find(preflight_checks(in), "turbo_twice"), "preflight: Toolkit's Turbo alone is no stack");
        in.turbo = true;
        checks = preflight_checks(in);
        const Check* twice = find(checks, "turbo_twice");
        check(twice && twice->tone == CheckTone::Warn && twice->fix == CheckFix::TurboOff && !find(checks, "turbo_fg"),
              "preflight: Sim-QVFR's and Toolkit's Turbo modes both on");
        in.toolkitTurbo = 0;
        check(!find(preflight_checks(in), "turbo_twice"), "preflight: Toolkit's Turbo off: one turbo");
        in.toolkitTurbo = 1;
        in.layers.below = {moved(kCheekyLayer)};
        check(!find(preflight_checks(in), "turbo_twice"), "preflight: Toolkit not loaded: one turbo");
        in.layers.below = {moved(kCheekyLayer), moved(kFrameGenerationLayer)};
        const Check* vxr = find(preflight_checks(in), "turbo_vectorxr");
        check(vxr && vxr->tone == CheckTone::Warn, "preflight: Sim-QVFR's Turbo with VectorXR: it stays off");
        in.turbo = false;
        check(!find(preflight_checks(in), "turbo_vectorxr"), "preflight: VectorXR without Turbo: no note");
        in.layers.below = {moved(kCheekyLayer)};

        in.eyeTracker = EyeTracker::Missing;
        checks = preflight_checks(in);
        const Check* eye = find(checks, "eye_tracking");
        check(eye && eye->tone == CheckTone::Warn && worst_tone(checks) == CheckTone::Warn, "preflight: no eye tracking last time");
        check(eye && eye->detail.find(L"input focus") == std::wstring::npos, "preflight: the tracker blamed while focus is unknown");
        check(eye && eye->detail.find(L"checks again at every game start") != std::wstring::npos,
              "preflight: no eye tracking last time says when it is checked again");
        in.sessionFocus = 0;
        checks = preflight_checks(in);
        eye = find(checks, "eye_tracking");
        check(eye && eye->detail.find(L"never gave the game input focus") != std::wstring::npos,
              "preflight: no eye tracking with a session that never got input focus names the focus");
        in.sessionFocus = -1;
        in.eyeTracked = false;
        check(!find(preflight_checks(in), "eye_tracking"), "preflight: fixed foveation needs no eye tracker");

        const fs::path hashed = folder / "hash.txt";
        write_file(hashed.wstring(), "abc");
        check(simqvfr::sha256_file(hashed.c_str()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" &&
                  simqvfr::sha256_file((folder / "missing").c_str()).empty(),
              "sha256_file: a known digest; empty for a missing file");
    }

    // The guides: the package's own copy beside the launcher (package.ps1 docs\guides\*.md), else GitHub's.
    {
        const fs::path pkg = folder / "guide-pkg";
        check(local_guide(pkg.wstring(), kAcGuideUrl).empty() && local_guide(pkg.wstring(), kAcOpenCompositeGuideUrl).empty(),
              "guides: none in the folder, the links on GitHub");
        fs::create_directories(pkg / "docs" / "guides", ec);
        write_file((pkg / "docs" / "guides" / "assetto-corsa.md").wstring(), "# Assetto Corsa");
        const std::wstring local = (pkg / "docs" / "guides" / "assetto-corsa.md").wstring();
        check(local_guide(pkg.wstring(), kAcGuideUrl) == local && local_guide(pkg.wstring(), kAcOpenCompositeGuideUrl) == local,
              "guides: the package's Assetto Corsa guide, for the card's guide and its OpenComposite steps (anchor dropped)");
        check(local_guide(pkg.wstring(), kOpenCompositeGuideUrl).empty(),
              "guides: a doc the package doesn't ship (ACC's OpenComposite page) stays GitHub's");
        write_file((pkg / "docs" / "x.txt").wstring(), "x");
        check(local_guide(pkg.wstring(), L"https://github.com/Williem3/Sim-QVFR/blob/main/docs/x.txt").empty() &&
                  local_guide(pkg.wstring(), L"https://github.com/Williem3/Sim-QVFR/blob/main/docs/../README.md").empty() &&
                  local_guide(pkg.wstring(), L"https://github.com/Williem3/Sim-QVFR/blob/main/src/x.md").empty() &&
                  local_guide(pkg.wstring(), L"https://example.com/docs/guides/assetto-corsa.md").empty() &&
                  local_guide(L"", kAcGuideUrl).empty(),
              "guides: only a .md under docs of this repository's main branch, never out of the folder");
    }

    fs::remove_all(folder, ec);
    return test_result();
}
