// launcher_state_test: the OpenXR layer's explicit and implicit registrations, release preparation for Assetto
// Corsa, and the layer DLL's signature.
#include "common.h"

namespace launcher_state_test_impl {

// An elevated launch's registrations (explicit_layers.h), on a scratch key holding someone else's values: only ours
// are added and taken out, nothing else changes, the key stays, and only what the ledger lists comes out.
void explicit_layers_checks() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / L"simqvfr-explicit-test";
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"ledgers");
    const wchar_t* scratch = L"Software\\simqvfr-launcher-test-explicit";
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch);
    HKEY base = nullptr, key = nullptr, sub = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, scratch, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &base, nullptr);
    RegCreateKeyExW(base, L"Explicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
    const auto put = [&](const std::wstring& name, DWORD v) {
        RegSetValueExW(key, name.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    };
    const auto value = [&](const std::wstring& name, DWORD& v) {
        DWORD type = 0, size = sizeof(v);
        return RegQueryValueExW(key, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&v), &size) == ERROR_SUCCESS &&
               type == REG_DWORD;
    };
    // Every value of the key as stored (name, type, bytes), and its subkeys.
    const auto snapshot = [&]() {
        std::vector<std::wstring> out;
        for (DWORD i = 0;; ++i) {
            wchar_t name[1024];
            BYTE data[1024];
            DWORD nameLength = 1024, type = 0, size = sizeof(data);
            if (RegEnumValueW(key, i, name, &nameLength, nullptr, &type, data, &size) != ERROR_SUCCESS)
                break;
            std::wstring line = std::wstring(name, nameLength) + L"|" + std::to_wstring(type) + L"|";
            for (DWORD b = 0; b < size; ++b)
                line += std::to_wstring(data[b]) + L",";
            out.push_back(line);
        }
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD length = 256;
            if (RegEnumKeyExW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            out.push_back(L"[" + std::wstring(name, length) + L"]");
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    const auto key_exists = [&]() {
        HKEY k = nullptr;
        const bool there = RegOpenKeyExW(base, L"Explicit", 0, KEY_READ, &k) == ERROR_SUCCESS;
        if (there)
            RegCloseKey(k);
        return there;
    };

    // Someone else's: an enabled and a disabled layer, a string value and a subkey.
    const std::wstring theirs = L"C:\\Program Files\\Other\\layer.json", theirsOff = L"C:\\Other\\off.json";
    put(theirs, 0);
    put(theirsOff, 1);
    const std::wstring text = L"not a layer";
    RegSetValueExW(key, L"Note", 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                   static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    RegCreateKeyExW(key, L"Sub", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &sub, nullptr);
    RegCloseKey(sub);
    const std::vector<std::wstring> before = snapshot();

    const std::wstring ours = (dir / L"run-1" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                       below = (dir / L"run-1" / L"XR_APILAYER_MBUCCHIA_toolkit.json").wstring();
    const std::wstring ledger = (dir / L"ledgers" / L"run-1.txt").wstring(), backup = (dir / L"before.reg").wstring();
    std::vector<std::wstring> notes;
    std::wstring error;
    const bool registered = register_layers(base, L"Explicit", false, {ours, below, theirs}, ledger, backup, notes, error);
    DWORD v = 1;
    check(registered && value(ours, v) && v == 0 && value(below, v) && v == 0, "explicit: the launch's manifests added, enabled");
    std::string ledgerText;
    Ledger listed;
    check(read_file(ledger, ledgerText) && parse_ledger(ledgerText, listed) && listed.values == std::vector<std::wstring>{ours, below} &&
              listed.launcher == process_stamp(GetCurrentProcess()) && listed.game.pid == 0,
          "explicit: the ledger lists ours and this launcher; a value already there isn't ours, so it isn't listed");
    check(value(theirs, v) && v == 0 &&
              std::any_of(notes.begin(), notes.end(), [&](const std::wstring& n) { return n.find(L"not ours") != std::wstring::npos; }),
          "explicit: a manifest already registered is left as it is, and said");
    std::vector<std::wstring> now = snapshot();
    std::vector<std::wstring> others;
    std::copy_if(now.begin(), now.end(), std::back_inserter(others), [&](const std::wstring& line) {
        return line.rfind(ours + L"|", 0) != 0 && line.rfind(below + L"|", 0) != 0;
    });
    check(others == before, "explicit: every other value and the subkey unchanged, byte for byte");
    std::string reg;
    check(read_file(backup, reg) && reg.size() > 2 && reg[0] == '\xff' && reg[1] == '\xfe', "explicit: a .reg backup of the key as it was");

    const ProcessStamp game{4242, 99};
    check(ledger_game_started(ledger, game) && read_file(ledger, ledgerText) && parse_ledger(ledgerText, listed) && listed.game == game &&
              listed.values.size() == 2,
          "explicit: the game written into the ledger, the values kept");

    // The user switched one off meanwhile: that one is theirs now and stays.
    put(below, 1);
    notes.clear();
    check(unregister_layers(base, L"Explicit", ledger, notes) && !value(ours, v) && value(below, v) && v == 1 && !fs::exists(ledger),
          "explicit: ours taken out; one changed since is left as it is; the ledger goes");
    RegDeleteValueW(key, below.c_str());
    check(snapshot() == before && key_exists(), "explicit: after the launch the key holds exactly what it held, and stays");
    notes.clear();
    check(unregister_layers(base, L"Explicit", ledger, notes) && snapshot() == before, "explicit: no ledger, nothing to do");

    // A value that looks like ours but no ledger lists: never taken out.
    const std::wstring lookalike = (dir / L"run-0" / L"XR_APILAYER_SIM_qvfr.json").wstring();
    put(lookalike, 0);
    const std::wstring ledger2 = (dir / L"ledgers" / L"run-2.txt").wstring(), ledger3 = (dir / L"ledgers" / L"run-3.txt").wstring();
    const std::wstring ours2 = (dir / L"run-2" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                       ours3 = (dir / L"run-3" / L"XR_APILAYER_SIM_qvfr.json").wstring();
    notes.clear();
    check(register_layers(base, L"Explicit", false, {ours2}, ledger2, L"", notes, error) &&
              register_layers(base, L"Explicit", false, {ours3}, ledger3, L"", notes, error) &&
              ledger_game_started(ledger2, {1, 1}) && ledger_game_started(ledger3, {2, 2}),
          "explicit: two launches registered");
    write_file((dir / L"ledgers" / L"notes.txt").wstring(), "something else\r\nvalue " + narrow(lookalike) + "\r\n");
    // The sweep: launch 2's game still runs, launch 3's is gone.
    notes.clear();
    sweep_ledgers(base, L"Explicit", (dir / L"ledgers").wstring(), notes, [](const ProcessStamp& p) { return p.pid == 1; });
    check(value(ours2, v) && fs::exists(ledger2) && !value(ours3, v) && !fs::exists(ledger3),
          "explicit: the sweep takes out a finished launch's values only, and leaves a running one's");
    check(value(lookalike, v) && fs::exists(dir / L"ledgers" / L"notes.txt"),
          "explicit: a lookalike value no ledger lists stays, and a file that isn't a ledger is ignored");
    notes.clear();
    sweep_ledgers(base, L"Explicit", (dir / L"ledgers").wstring(), notes, [](const ProcessStamp&) { return false; });
    check(!value(ours2, v) && !fs::exists(ledger2) && value(lookalike, v), "explicit: once its game is gone, the other goes too");
    RegDeleteValueW(key, lookalike.c_str());
    check(snapshot() == before, "explicit: the key back to exactly what it held");

    // A ledger is a user-writable file read as administrator: only a .json straight in one of our run folders comes
    // out, whatever else it lists at DWORD 0.
    {
        const std::wstring climbs = (dir / L"run-5" / L".." / L"climbs.json").wstring(),
                           elsewhere = (dir / L"other" / L"layer.json").wstring(), notJson = (dir / L"run-5" / L"layer.dll").wstring(),
                           relative = L"run-5\\relative.json", real = (dir / L"run-5" / L"XR_APILAYER_SIM_qvfr.json").wstring();
        for (const std::wstring& forged : {climbs, elsewhere, notJson, relative, real})
            put(forged, 0);
        const std::wstring forgedLedger = (dir / L"ledgers" / L"run-5.txt").wstring();
        write_file(forgedLedger, ledger_text(Ledger{{}, {}, {theirs, climbs, elsewhere, notJson, relative, real}}));
        notes.clear();
        check(unregister_layers(base, L"Explicit", forgedLedger, notes) && !value(real, v) && value(theirs, v) && v == 0 &&
                  value(climbs, v) && value(elsewhere, v) && value(notJson, v) && value(relative, v) && !fs::exists(forgedLedger) &&
                  std::count_if(notes.begin(), notes.end(), [](const std::wstring& n) { return n.find(L"ignored") != std::wstring::npos; }) == 5,
              "explicit: a ledger's values outside our run folders are ignored, said, and left as they are");
        for (const std::wstring& forged : {climbs, elsewhere, notJson, relative})
            RegDeleteValueW(key, forged.c_str());
        check(snapshot() == before, "explicit: the key back to exactly what it held after a forged ledger");
    }

    // Since 2.0 a launch's run folder is <launcher>\games\<id>\logs\run-* (the ledgers stay in <launcher>\logs): those
    // values come out too, and a games\ folder that isn't a game's logs is still ignored.
    {
        const fs::path launcherDir = dir.parent_path();
        const std::wstring gameRun = (launcherDir / L"games" / L"lmu" / L"logs" / L"run-6" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           notLogs = (launcherDir / L"games" / L"lmu" / L"other" / L"run-6" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           noGame = (launcherDir / L"games" / L"logs" / L"run-6" / L"XR_APILAYER_SIM_qvfr.json").wstring();
        for (const std::wstring& name : {gameRun, notLogs, noGame})
            put(name, 0);
        const std::wstring gameLedger = (dir / L"ledgers" / L"run-6.txt").wstring();
        write_file(gameLedger, ledger_text(Ledger{{}, {}, {gameRun, notLogs, noGame}}));
        notes.clear();
        check(unregister_layers(base, L"Explicit", gameLedger, notes) && !value(gameRun, v) && value(notLogs, v) &&
                  value(noGame, v) && !fs::exists(gameLedger),
              "explicit: a run folder in a game's logs (2.0) is ours and comes out; other folders under games\\ don't");
        for (const std::wstring& name : {notLogs, noGame})
            RegDeleteValueW(key, name.c_str());
        check(snapshot() == before, "explicit: the key back to exactly what it held after a game's run folder");
    }

    // What 2.0.0 left (its ledgers gone, its values not): recover_unlisted takes out a value of ours no ledger lists, and
    // keeps one a live launch's ledger lists, one changed since (DWORD 1), and anything not in our run folders.
    {
        const fs::path launcherDir = dir.parent_path();
        const std::wstring orphan = (launcherDir / L"games" / L"lmu" / L"logs" / L"run-7" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           oldOrphan = (dir / L"run-7" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           live = (launcherDir / L"games" / L"acc" / L"logs" / L"run-8" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           switchedOff = (launcherDir / L"games" / L"lmu" / L"logs" / L"run-9" / L"XR_APILAYER_SIM_qvfr.json").wstring(),
                           foreign = (dir / L"other" / L"layer.json").wstring();
        for (const std::wstring& name : {orphan, oldOrphan, live, foreign})
            put(name, 0);
        put(switchedOff, 1);
        const std::wstring liveLedger = (dir / L"ledgers" / L"run-8.txt").wstring();
        write_file(liveLedger, ledger_text(Ledger{process_stamp(GetCurrentProcess()), {}, {live}}));
        notes.clear();
        recover_unlisted(base, L"Explicit", (dir / L"ledgers").wstring(), notes);
        check(!value(orphan, v) && !value(oldOrphan, v) && value(live, v) && v == 0 && value(switchedOff, v) && v == 1 &&
                  value(foreign, v) && value(theirs, v) && fs::exists(liveLedger) &&
                  std::count_if(notes.begin(), notes.end(), [](const std::wstring& n) { return n.find(L"recovered") != std::wstring::npos; }) == 2,
              "explicit: values of ours no ledger lists are recovered; a live launch's, a changed one and others' stay");
        for (const std::wstring& name : {live, switchedOff, foreign})
            RegDeleteValueW(key, name.c_str());
        fs::remove(liveLedger);
        check(snapshot() == before, "explicit: the key back to exactly what it held after the recovery");
    }

    // No key yet: created (never replaced), and it stays after, empty.
    RegCloseKey(key);
    RegDeleteTreeW(base, L"Explicit");
    notes.clear();
    const std::wstring ledger4 = (dir / L"ledgers" / L"run-4.txt").wstring();
    check(register_layers(base, L"Explicit", false, {ours}, ledger4, backup + L"2", notes, error) && key_exists() &&
              !fs::exists(backup + L"2") &&
              std::any_of(notes.begin(), notes.end(), [](const std::wstring& n) { return n.find(L"created") == 0; }),
          "explicit: a missing key is created (nothing to back up), and said");
    notes.clear();
    RegOpenKeyExW(base, L"Explicit", 0, KEY_ALL_ACCESS, &key);
    check(unregister_layers(base, L"Explicit", ledger4, notes) && key_exists() && snapshot().empty(),
          "explicit: the key it created stays, empty");
    RegCloseKey(key);

    // Ledger text and process stamps.
    Ledger round{{7, 8}, {9, 10}, {L"C:\\a b\\x.json", L"D:\\y.json"}}, back;
    check(parse_ledger(ledger_text(round), back) && back == round, "explicit: the ledger round trips");
    check(!parse_ledger("value C:\\x.json\r\n", back) && !parse_ledger(narrow(L"Sim-QVFR OpenXR registrations\r\nlauncher x\r\n"), back),
          "explicit: a file without the ledger's header, or a broken line, isn't a ledger");
    const ProcessStamp self = process_stamp(GetCurrentProcess());
    check(stamp_running(self) && !stamp_running({self.pid, self.created + 1}) && !stamp_running({}),
          "explicit: a process is known by its id and start time");

    RegCloseKey(base);
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch);
    fs::remove_all(dir, ec);
}

// The implicit registration (implicit_layer.h), on a scratch key holding someone else's values (and another install's
// Sim-QVFR): the ledger first, only this install's value added and taken out, every other value byte for byte as it was,
// twice is once, a value the user switched off or the ledger doesn't list stays, the key stays. Then the launcher's
// refusal to start a game another program starts.
void implicit_layer_checks() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / L"simqvfr-implicit-test";
    fs::remove_all(dir, ec);
    const fs::path pkg = dir / L"Sim-QVFR";
    fs::create_directories(pkg / L"layer");
    write_file((pkg / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring(), "{}");
    const std::wstring scratch = L"Software\\simqvfr-launcher-test-implicit-" + std::to_wstring(GetCurrentProcessId());
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    HKEY base = nullptr, machine = nullptr, key = nullptr, sub = nullptr, machineKey = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, scratch.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &base, nullptr);
    RegCreateKeyExW(base, L"Machine", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machine, nullptr);
    RegCreateKeyExW(base, L"Implicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
    RegCreateKeyExW(machine, L"Implicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machineKey, nullptr);
    const auto put = [](HKEY k, const std::wstring& name, DWORD v) {
        RegSetValueExW(k, name.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    };
    const auto value = [&](const std::wstring& name, DWORD& v) {
        DWORD type = 0, size = sizeof(v);
        return RegQueryValueExW(key, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&v), &size) == ERROR_SUCCESS &&
               type == REG_DWORD;
    };
    const auto snapshot = [&]() {
        std::vector<std::wstring> out;
        for (DWORD i = 0;; ++i) {
            wchar_t name[1024];
            BYTE data[1024];
            DWORD nameLength = 1024, type = 0, size = sizeof(data);
            if (RegEnumValueW(key, i, name, &nameLength, nullptr, &type, data, &size) != ERROR_SUCCESS)
                break;
            std::wstring line = std::wstring(name, nameLength) + L"|" + std::to_wstring(type) + L"|";
            for (DWORD b = 0; b < size; ++b)
                line += std::to_wstring(data[b]) + L",";
            out.push_back(line);
        }
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD length = 256;
            if (RegEnumKeyExW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            out.push_back(L"[" + std::wstring(name, length) + L"]");
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    const auto has = [](const std::vector<std::wstring>& notes, const wchar_t* text) {
        return std::any_of(notes.begin(), notes.end(), [&](const std::wstring& n) { return n.find(text) != std::wstring::npos; });
    };

    ImplicitTarget t = implicit_target(pkg.wstring(), (pkg / L"layer").wstring());
    check(t.manifest == (pkg / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring() &&
              t.ledger == (pkg / L"logs" / L"openxr-implicit" / L"HKCU.txt").wstring() && t.root == HKEY_CURRENT_USER &&
              t.subkey == kImplicitLayersKey,
          "implicit: this install's value is its layer's manifest, its ledger in logs\\openxr-implicit");
    const ImplicitTarget build = implicit_target(L"E:\\repo\\build\\Release", L"E:\\repo\\build\\Release");
    check(build.manifest == L"E:\\repo\\build\\Release\\XR_APILAYER_SIM_qvfr.json",
          "implicit: a build folder's manifest is the one beside its layer");
    t.root = base;
    t.subkey = L"Implicit";
    t.machineRoot = machine;

    // Someone else's: an enabled and a disabled layer, a string value, a subkey, another install's Sim-QVFR.
    const std::wstring theirs = L"C:\\Program Files\\Other\\layer.json", theirsOff = L"C:\\Other\\off.json",
                       otherInstall = L"D:\\Old Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json";
    put(key, theirs, 0);
    put(key, theirsOff, 1);
    put(key, otherInstall, 0);
    put(machineKey, L"C:\\Program Files\\Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json", 1);
    const std::wstring text = L"not a layer";
    RegSetValueExW(key, L"Note", 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                   static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    RegCreateKeyExW(key, L"Sub", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &sub, nullptr);
    RegCloseKey(sub);
    const std::vector<std::wstring> before = snapshot();

    ImplicitStatus s = implicit_status(t);
    check(s.manifestFound && !s.registered && !s.listed && s.others.size() == 2 && has(s.others, L"HKCU: D:\\Old Sim-QVFR") &&
              has(s.others, L"HKLM: C:\\Program Files\\Sim-QVFR") && has(s.others, L"(off)"),
          "implicit: status before: not registered; another install's registrations named, with their state");

    // The ledger is written before the value: a ledger that can't be written registers nothing.
    {
        ImplicitTarget blocked = t;
        blocked.ledger = (dir / L"blocked" / L"HKCU.txt").wstring();
        fs::create_directories(blocked.ledger);  // a folder where the ledger goes: it can't be written
        std::vector<std::wstring> notes;
        std::wstring error;
        check(!register_implicit(blocked, notes, error) && error.find(L"cannot write " + blocked.ledger) == 0 &&
                  snapshot() == before,
              "implicit: no ledger, no value: the key exactly as it was");
    }

    std::vector<std::wstring> notes;
    std::wstring error;
    DWORD v = 1;
    check(register_implicit(t, notes, error) && value(t.manifest, v) && v == 0, "implicit: registered, on (DWORD 0)");
    std::string ledgerText;
    Ledger listed;
    check(read_file(t.ledger, ledgerText) && parse_ledger(ledgerText, listed) &&
              listed.values == std::vector<std::wstring>{t.manifest} && ledgerText.find("Implicit") != std::string::npos,
          "implicit: the ledger lists this install's value, and names the key");
    std::vector<std::wstring> now = snapshot(), others;
    std::copy_if(now.begin(), now.end(), std::back_inserter(others),
                 [&](const std::wstring& line) { return line.rfind(t.manifest + L"|", 0) != 0; });
    check(others == before && now.size() == before.size() + 1,
          "implicit: every other value and the subkey unchanged, byte for byte");
    bool backedUp = false;
    for (fs::directory_iterator it(fs::path(t.ledger).parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        std::string reg;
        backedUp |= it->path().extension() == L".reg" && read_file(it->path().wstring(), reg) && reg.size() > 2 &&
                    reg[0] == '\xff' && reg[1] == '\xfe';
    }
    check(backedUp, "implicit: a .reg backup of the key as it was, beside the ledger");
    s = implicit_status(t);
    check(s.registered && s.on && s.listed && s.others.size() == 2, "implicit: status: registered, on, added by this launcher");
    const std::vector<std::wstring> lines = implicit_status_lines(t, s);
    check(lines.size() == 6 && lines[2].find(L"yes, on") != std::wstring::npos &&
              lines[2].find(L"added by this launcher") != std::wstring::npos,
          "implicit: the status lines say so");

    // Twice is once: nothing changes, the ledger stays as it was.
    notes.clear();
    std::string ledgerAgain;
    check(register_implicit(t, notes, error) && snapshot() == now && read_file(t.ledger, ledgerAgain) &&
              ledgerAgain == ledgerText && has(notes, L"already registered by this launcher"),
          "implicit: registering again changes nothing");

    // A ledger names other values (it is a user-writable file): only this install's own manifest ever comes out.
    {
        const std::wstring forged = (dir / L"forged.txt").wstring();
        write_file(forged, ledger_text(Ledger{{}, {}, {theirs, otherInstall}}));
        ImplicitTarget f = t;
        f.ledger = forged;
        notes.clear();
        check(unregister_implicit(f, notes) && snapshot() == now && has(notes, L"ignored"),
              "implicit: values the ledger lists that aren't this install's are left, and said");
    }

    notes.clear();
    check(unregister_implicit(t, notes) && !value(t.manifest, v) && snapshot() == before && !fs::exists(t.ledger),
          "implicit: unregistered: the value out, the key exactly as it was, the ledger gone");
    notes.clear();
    check(unregister_implicit(t, notes) && snapshot() == before && has(notes, L"nothing registered"),
          "implicit: unregistering again does nothing");

    // Switched off by the user (DWORD 1): theirs now, left as it is.
    notes.clear();
    check(register_implicit(t, notes, error), "implicit: registered again");
    put(key, t.manifest, 1);
    notes.clear();
    check(unregister_implicit(t, notes) && value(t.manifest, v) && v == 1 && has(notes, L"changed since") && !fs::exists(t.ledger),
          "implicit: a value switched off is left as it is");
    s = implicit_status(t);
    check(s.registered && !s.on && !s.listed, "implicit: status: registered, switched off, not this launcher's any more");
    notes.clear();
    check(register_implicit(t, notes, error) && value(t.manifest, v) && v == 1 && has(notes, L"not by this launcher") &&
              !fs::exists(t.ledger),
          "implicit: registering over a value that isn't ours leaves it, and lists nothing");
    RegDeleteValueW(key, t.manifest.c_str());
    check(snapshot() == before, "implicit: the key back to exactly what it held");

    // No manifest: nothing.
    {
        ImplicitTarget missing = t;
        missing.manifest = (pkg / L"nowhere" / L"XR_APILAYER_SIM_qvfr.json").wstring();
        notes.clear();
        check(!register_implicit(missing, notes, error) && error.find(L"missing") != std::wstring::npos && snapshot() == before,
              "implicit: a missing manifest registers nothing");
    }

    // No key yet: created (never replaced), and it stays after, empty.
    RegCloseKey(key);
    RegDeleteTreeW(base, L"Implicit");
    notes.clear();
    check(register_implicit(t, notes, error) && has(notes, L"created"), "implicit: a missing key is created, and said");
    notes.clear();
    check(unregister_implicit(t, notes), "implicit: and unregistered");
    const bool keyStays = RegOpenKeyExW(base, L"Implicit", 0, KEY_ALL_ACCESS, &key) == ERROR_SUCCESS;
    check(keyStays && snapshot().empty(), "implicit: the key it created stays, empty");
    if (keyStays)
        RegCloseKey(key);

    // A launch from the launcher with the implicit registration there too: one copy only, its own explicit one. The
    // shipped manifest names the variable the launch sets (DISABLE_<layer>=1), which silences the registered copy, and
    // the launch's own copy drops it.
    {
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path shipped = fs::path(self).parent_path() / L"XR_APILAYER_SIM_qvfr.json";
        std::string manifest;
        json::Value parsed;
        const bool read = read_file(shipped.wstring(), manifest) && json::parse(manifest, parsed) && parsed.find("api_layer");
        const std::string disable = read ? parsed.find("api_layer")->string_at("disable_environment") : "";
        const LayerPlan none{};
        const auto vars = launch_variables(none, (dir / L"run-1").wstring(), L"i", L"l", L"r");
        std::string copied;
        json::Value copy;
        const bool written = write_run_folder((dir / L"run-1").wstring(), shipped.wstring(), L"C:\\layer\\sim-qvfr.dll", none, error) &&
                             read_file((dir / L"run-1" / L"XR_APILAYER_SIM_qvfr.json").wstring(), copied) &&
                             json::parse(copied, copy) && copy.find("api_layer");
        check(read && disable == std::string("DISABLE_") + kLayerName && value_of(vars, widen(disable)) == L"1" && written &&
                  !copy.find("api_layer")->find("disable_environment"),
              "implicit: a launch silences the registered copy (its disable variable) and loads its own, which has none");
    }

    // The launcher never starts a game another program starts.
    const std::wstring refusal = external_start_refusal(ac::kGame);
    check(refusal.find(L"started from Content Manager; Sim-QVFR loads by itself once registered") != std::wstring::npos &&
              external_start_refusal(ace::kGame).empty() && external_start_refusal(lmu::kGame).empty() &&
              external_start_refusal(acc::kGame).empty(),
          "implicit: the launcher refuses Assetto Corsa only, saying why");
    {
        // The launcher itself, on the command line: a dry run of AC refuses and starts nothing.
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path launcher = fs::path(self).parent_path() / L"sim-qvfr-launcher.exe";
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE read = nullptr, write = nullptr;
        CreatePipe(&read, &write, &sa, 0);
        SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW si{sizeof(si)};
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = write;
        PROCESS_INFORMATION pi{};
        std::wstring command = L"\"" + launcher.wstring() + L"\" --dry-run -ac";
        const bool started = CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                            nullptr, nullptr, &si, &pi) != FALSE;
        CloseHandle(write);
        std::string out;
        char buffer[4096];
        DWORD got = 0;
        while (started && ReadFile(read, buffer, sizeof(buffer), &got, nullptr) && got)
            out.append(buffer, got);
        DWORD code = 0;
        if (started) {
            WaitForSingleObject(pi.hProcess, 30000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        CloseHandle(read);
        check(started && code == 1 && out.find("ERROR: Assetto Corsa is started from Content Manager") != std::string::npos,
              "implicit: sim-qvfr-launcher --dry-run -ac refuses, saying why");
    }

    RegCloseKey(machineKey);
    RegCloseKey(machine);
    RegCloseKey(base);
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    fs::remove_all(dir, ec);
}

// Release preparation for Assetto Corsa (implicit_layer.h): the machine-wide registration's target and its whole
// register/unregister on a scratch key standing in for HKLM (nothing is ever written to HKLM: its target is only
// inspected, and the command line refuses it unelevated), moving the registration from another Sim-QVFR folder by that
// folder's own ledger (refused for one no ledger lists), the card's states, and the "run as administrator" hints from
// scratch compatibility keys.
void implicit_release_checks() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / L"simqvfr-implicit-release-test";
    fs::remove_all(dir, ec);
    const fs::path pkg = dir / L"Sim-QVFR", other = dir / L"Old Sim-QVFR", foreign = dir / L"Copied";
    for (const fs::path& p : {pkg, other, foreign}) {
        fs::create_directories(p / L"layer");
        write_file((p / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring(), "{}");
    }
    const std::wstring scratch = L"Software\\simqvfr-launcher-test-implicit2-" + std::to_wstring(GetCurrentProcessId());
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    HKEY base = nullptr, user = nullptr, machine = nullptr, compat = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, scratch.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &base, nullptr);
    RegCreateKeyExW(base, L"User\\Implicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &user, nullptr);
    RegCreateKeyExW(base, L"Machine\\Implicit", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machine, nullptr);
    RegCreateKeyExW(base, L"Compat", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &compat, nullptr);
    HKEY userRoot = nullptr, machineRoot = nullptr;
    RegOpenKeyExW(base, L"User", 0, KEY_ALL_ACCESS, &userRoot);
    RegOpenKeyExW(base, L"Machine", 0, KEY_ALL_ACCESS, &machineRoot);
    const auto put = [](HKEY k, const std::wstring& name, DWORD v) {
        RegSetValueExW(k, name.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    };
    const auto value = [](HKEY k, const std::wstring& name, DWORD& v) {
        DWORD type = 0, size = sizeof(v);
        return RegQueryValueExW(k, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&v), &size) == ERROR_SUCCESS &&
               type == REG_DWORD;
    };
    const auto count = [](HKEY k) {
        DWORD n = 0;
        RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &n, nullptr, nullptr, nullptr, nullptr);
        return n;
    };
    const auto has = [](const std::vector<std::wstring>& lines, const wchar_t* text) {
        return std::any_of(lines.begin(), lines.end(), [&](const std::wstring& n) { return n.find(text) != std::wstring::npos; });
    };
    const auto retarget = [&](ImplicitTarget t, HKEY root) {
        t.root = root;
        t.subkey = L"Implicit";
        t.machineRoot = nullptr;
        return t;
    };

    // The machine-wide target: HKLM, the same manifest, its own ledger. Only inspected.
    const ImplicitTarget machineTarget = implicit_machine_target(pkg.wstring(), (pkg / L"layer").wstring());
    check(machineTarget.root == HKEY_LOCAL_MACHINE && machineTarget.machine && machineTarget.subkey == kImplicitLayersKey &&
              machineTarget.manifest == (pkg / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring() &&
              machineTarget.ledger == (pkg / L"logs" / L"openxr-implicit" / L"HKLM.txt").wstring() &&
              !implicit_target(pkg.wstring(), (pkg / L"layer").wstring()).machine,
          "implicit HKLM: its target is HKLM's implicit key, this install's manifest, its ledger HKLM.txt");
    check(install_of_manifest(L"D:\\Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json") == L"D:\\Sim-QVFR" &&
              install_of_manifest(L"E:\\repo\\build\\Release\\XR_APILAYER_SIM_qvfr.json") == L"E:\\repo\\build\\Release" &&
              ledger_of_manifest(L"D:\\Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json", true) ==
                  L"D:\\Sim-QVFR\\logs\\openxr-implicit\\HKLM.txt" &&
              ledger_of_manifest(L"D:\\Sim-QVFR\\layer\\XR_APILAYER_SIM_qvfr.json", false) ==
                  L"D:\\Sim-QVFR\\logs\\openxr-implicit\\HKCU.txt",
          "implicit: a manifest's install and ledgers (a package's layer\\ folder's parent, a build folder itself)");

    // Its register and unregister, on the scratch key standing in for HKLM.
    {
        const ImplicitTarget m = retarget(machineTarget, machineRoot);
        put(machine, L"C:\\Program Files\\Vendor\\vendor.json", 0);
        std::vector<std::wstring> notes;
        std::wstring error;
        DWORD v = 1;
        check(register_implicit(m, notes, error) && value(machine, m.manifest, v) && v == 0 && fs::exists(m.ledger),
              "implicit HKLM: registered on its key, its ledger HKLM.txt written");
        bool backup = false;
        for (const auto& e : fs::directory_iterator(fs::path(m.ledger).parent_path(), ec))
            backup |= e.path().filename().wstring().rfind(L"HKLM-", 0) == 0 && e.path().extension() == L".reg";
        check(backup && !fs::exists(fs::path(m.ledger).parent_path() / L"HKCU.txt"), "implicit HKLM: its backup is HKLM-<stamp>.reg");
        const ImplicitStatus s = implicit_status(m);
        check(s.registered && s.on && s.listed && implicit_status_lines(m, s).front().find(L"(HKLM\\") != std::wstring::npos,
              "implicit HKLM: its status says HKLM");
        notes.clear();
        check(unregister_implicit(m, notes) && !value(machine, m.manifest, v) && value(machine, L"C:\\Program Files\\Vendor\\vendor.json", v) &&
                  v == 0 && count(machine) == 1 && !fs::exists(m.ledger),
              "implicit HKLM: unregistered: only its value out, the vendor's stays");
    }

    // The card's states, and moving the registration from another folder.
    const ImplicitTarget t = retarget(implicit_target(pkg.wstring(), (pkg / L"layer").wstring()), userRoot);
    const ImplicitTarget old = retarget(implicit_target(other.wstring(), (other / L"layer").wstring()), userRoot);
    check(implicit_state(implicit_status(t)) == ImplicitState::NotEnabled, "implicit card: nothing registered: Not enabled");
    {
        std::vector<std::wstring> notes;
        std::wstring error;
        check(register_implicit(old, notes, error), "implicit card: another folder registered by its own launcher");
    }
    ImplicitStatus s = implicit_status(t);
    check(implicit_state(s) == ImplicitState::OtherFolder && implicit_other_folder(s) &&
              install_of_manifest(implicit_other_folder(s)->manifest) == other.wstring(),
          "implicit card: another folder's, its ledger listing it: Other folder (it may move here), named");
    {
        std::vector<std::wstring> notes;
        std::wstring error;
        DWORD v = 1;
        check(move_implicit(t, old.manifest, notes, error) && !value(user, old.manifest, v) && value(user, t.manifest, v) &&
                  v == 0 && !fs::exists(old.ledger) && fs::exists(t.ledger) && count(user) == 1,
              "implicit move: the other folder's value out by its own ledger, this one's in (one Sim-QVFR registered)");
    }
    check(implicit_state(implicit_status(t)) == ImplicitState::Enabled, "implicit card: Enabled");
    put(user, t.manifest, 1);
    check(implicit_state(implicit_status(t)) == ImplicitState::SwitchedOff, "implicit card: switched off in Windows' list");
    put(user, t.manifest, 0);
    {
        std::vector<std::wstring> notes;
        check(unregister_implicit(t, notes) && count(user) == 0, "implicit card: disabled again");
    }
    // A Sim-QVFR folder's value no ledger lists (copied by hand): named, never touched.
    const std::wstring copied = (foreign / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring();
    put(user, copied, 0);
    s = implicit_status(t);
    {
        std::vector<std::wstring> notes;
        std::wstring error;
        DWORD v = 1;
        check(implicit_state(s) == ImplicitState::OtherFolderForeign && !move_implicit(t, copied, notes, error) &&
                  !error.empty() && value(user, copied, v) && v == 0 && count(user) == 1 && !fs::exists(t.ledger),
              "implicit move: refused for a value no ledger lists: nothing changed");
    }
    RegDeleteValueW(user, copied.c_str());
    // A folder gone (its manifest missing): its value is ignored, this one may be enabled.
    put(user, (dir / L"Gone" / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring(), 0);
    check(implicit_state(implicit_status(t)) == ImplicitState::NotEnabled, "implicit card: a gone folder's value doesn't block");
    {
        ImplicitTarget missing = t;
        missing.manifest = (dir / L"nowhere" / L"layer" / L"XR_APILAYER_SIM_qvfr.json").wstring();
        check(implicit_state(implicit_status(missing)) == ImplicitState::ManifestMissing, "implicit card: this folder's manifest missing");
    }

    // Run as administrator: Windows' compatibility flag on Content Manager or acs.exe.
    check(compat_runs_as_admin(L"~ RUNASADMIN") && compat_runs_as_admin(L"~ HIGHDPIAWARE RUNASADMIN WIN8RTM") &&
              !compat_runs_as_admin(L"~ HIGHDPIAWARE") && !compat_runs_as_admin(L"~ RUNASADMINX") && !compat_runs_as_admin(L""),
          "implicit admin: RUNASADMIN as a word of the compatibility value");
    check(ac_starter_exe(L"C:\\CM\\Content Manager.exe") && ac_starter_exe(L"C:\\CM\\Content Manager Safe.exe") &&
              ac_starter_exe(L"K:\\steam\\assettocorsa\\ACS.EXE") && !ac_starter_exe(L"C:\\Games\\other.exe") &&
              !ac_starter_exe(L"C:\\Content Manager\\readme.txt"),
          "implicit admin: Content Manager (any name with it) and acs.exe start Assetto Corsa");
    const auto put_text = [](HKEY k, const std::wstring& name, const std::wstring& text) {
        RegSetValueExW(k, name.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                       static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    };
    ElevationHints h = elevation_hints(base, nullptr, L"Compat", false);
    check(!h.any() && h.lines.empty(), "implicit admin: no compatibility values: nothing found");
    put_text(compat, L"C:\\Tools\\other.exe", L"~ RUNASADMIN");
    put_text(compat, L"K:\\assettocorsa\\acs.exe", L"~ HIGHDPIAWARE");
    h = elevation_hints(base, nullptr, L"Compat", false);
    check(!h.any(), "implicit admin: another program's flag, or acs.exe without RUNASADMIN: nothing found");
    put_text(compat, L"C:\\CM\\Content Manager.exe", L"~ RUNASADMIN");
    h = elevation_hints(base, nullptr, L"Compat", false);
    check(h.runAsAdminFlag && !h.runningElevated && h.lines.size() == 1 && has(h.lines, L"Content Manager.exe"),
          "implicit admin: Content Manager set to run as administrator: found, and named");

    // UAC off (EnableLUA=0 under the machine root's policy key): an administrator's programs all run elevated.
    {
        HKEY policy = nullptr;
        RegCreateKeyExW(base, L"Policy", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &policy, nullptr);
        put(policy, L"EnableLUA", 1);
        ElevationHints u = elevation_hints(nullptr, base, L"Compat", false, L"Policy");
        check(!u.uacOff, "implicit admin: EnableLUA=1: UAC on, nothing found for it");
        put(policy, L"EnableLUA", 0);
        u = elevation_hints(nullptr, base, L"Compat", false, L"Policy");
        check(u.uacOff && u.any() && has(u.lines, L"EnableLUA=0"), "implicit admin: EnableLUA=0: UAC off found, named");
        RegCloseKey(policy);
    }

    // The machine-wide part of the card and Enable / Disable across both hives (scratch keys standing in for both).
    {
        const ImplicitTarget um = retarget(implicit_target(pkg.wstring(), (pkg / L"layer").wstring()), userRoot);
        const ImplicitTarget mm = retarget(machineTarget, machineRoot);
        RegDeleteValueW(user, (dir / L"Gone" / L"layer" / L"XR_APILAYER_SIM_qvfr.json").c_str());
        const ElevationHints none, flagged = h;  // h: Content Manager flagged "Run as administrator" (above)
        check(machine_section(false, none, implicit_status(mm)) == MachineSection::Hidden,
              "implicit machine card: normal launcher, nothing flagged, nothing machine-wide: hidden");
        check(machine_section(false, flagged, implicit_status(mm)) == MachineSection::OptIn,
              "implicit machine card: normal launcher, Content Manager flagged: the opt-in row shows");
        ElevationHints uac;
        uac.uacOff = true;
        check(machine_section(false, uac, implicit_status(mm)) == MachineSection::OptIn,
              "implicit machine card: normal launcher on a PC with UAC off: the opt-in row shows");
        check(machine_section(true, none, implicit_status(mm)) == MachineSection::Elevated,
              "implicit machine card: launcher running as administrator: both hives in one click");

        // A normal launcher's Enable: this user's only.
        std::vector<std::wstring> notes;
        std::wstring error;
        bool skipped = true, needsAdmin = false;
        DWORD v = 1;
        check(enable_implicit(um, mm, false, notes, error, &skipped) && value(user, um.manifest, v) && v == 0 &&
                  !value(machine, mm.manifest, v) && !skipped,
              "implicit enable, normal launcher: this user's registration only");
        check(disable_implicit(um, mm, false, notes, needsAdmin) && !value(user, um.manifest, v) && !needsAdmin,
              "implicit disable, normal launcher, nothing machine-wide: this user's out, no UAC hop");

        // An elevated launcher's Enable: both written, each with its own ledger; the card shows both.
        notes.clear();
        check(enable_implicit(um, mm, true, notes, error, &skipped) && value(user, um.manifest, v) && v == 0 &&
                  value(machine, mm.manifest, v) && v == 0 && fs::exists(um.ledger) && fs::exists(mm.ledger) && !skipped,
              "implicit enable, elevated launcher: this user's and the machine-wide registration, both ledgers");
        const ImplicitStatus ms = implicit_status(mm);
        check(implicit_state(implicit_status(um)) == ImplicitState::Enabled && ms.registered && ms.on && ms.listed &&
                  machine_section(false, none, ms) == MachineSection::OptIn,
              "implicit enable, elevated: both enabled; a later normal launcher still shows the machine-wide row");
        // A normal launcher's Disable: this user's here, the machine-wide one left for the elevated copy.
        notes.clear();
        check(disable_implicit(um, mm, false, notes, needsAdmin) && !value(user, um.manifest, v) &&
                  value(machine, mm.manifest, v) && needsAdmin,
              "implicit disable, normal launcher: this user's out, the machine-wide one through the elevated copy");
        // An elevated launcher's Disable: both out, the vendor's value stays.
        notes.clear();
        check(enable_implicit(um, mm, true, notes, error) && disable_implicit(um, mm, true, notes, needsAdmin) &&
                  !value(user, um.manifest, v) && !value(machine, mm.manifest, v) && !needsAdmin &&
                  !fs::exists(um.ledger) && !fs::exists(mm.ledger) &&
                  value(machine, L"C:\\Program Files\\Vendor\\vendor.json", v),
              "implicit disable, elevated launcher: both out by their ledgers, someone else's value stays");

        // Another Sim-QVFR folder's machine-wide registration (its own ledger lists it): as this user's other-folder
        // case, Enable leaves it (two would both load) and the card's Use This Folder Instead moves it.
        const ImplicitTarget oldMachine = retarget(implicit_machine_target(other.wstring(), (other / L"layer").wstring()), machineRoot);
        notes.clear();
        check(register_implicit(oldMachine, notes, error), "implicit machine: another folder registered machine-wide");
        notes.clear();
        check(enable_implicit(um, mm, true, notes, error, &skipped) && skipped && !value(machine, mm.manifest, v) &&
                  value(machine, oldMachine.manifest, v) && implicit_other_machine_folder(implicit_status(mm)) &&
                  machine_section(false, none, implicit_status(mm)) == MachineSection::OptIn,
              "implicit enable, elevated, another folder machine-wide: this user's in, the machine-wide one left (shown)");
        notes.clear();
        check(move_implicit(mm, oldMachine.manifest, notes, error) && !value(machine, oldMachine.manifest, v) &&
                  value(machine, mm.manifest, v) && !fs::exists(oldMachine.ledger),
              "implicit machine: Use This Folder Instead moves the machine-wide one by the other folder's ledger");
        notes.clear();
        check(disable_implicit(um, mm, true, notes, needsAdmin) && !value(user, um.manifest, v) &&
                  !value(machine, mm.manifest, v),
              "implicit machine: both out again");
    }

    // The command line's machine-wide verbs refuse without administrator rights, writing nothing (only checked when
    // this test isn't elevated itself: elevated it would really write HKLM).
    if (!launcher_elevated()) {
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path launcher = fs::path(self).parent_path() / L"sim-qvfr-launcher.exe";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        std::wstring command = L"\"" + launcher.wstring() + L"\" --register-implicit-machine";
        DWORD code = 0;
        const bool started = CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                            nullptr, nullptr, &si, &pi) != FALSE;
        if (started) {
            WaitForSingleObject(pi.hProcess, 30000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        check(started && code == 3, "implicit HKLM: --register-implicit-machine refuses without administrator rights (exit 3)");
    }

    for (HKEY k : {user, machine, compat, userRoot, machineRoot, base})
        RegCloseKey(k);
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    fs::remove_all(dir, ec);
}

// The layer DLL's signature before an anti-cheat launch (signature_check.h): the words for each outcome, then the
// live check on this unsigned test program, a missing file, and a signed program where this PC has one.
void signature_checks() {
    SignatureCheck c;
    c.state = SignatureState::Trusted;
    c.signer = L"Publisher";
    c.root = L"Certum Trusted Network CA 2";
    check(signature_problem(c).empty() && anticheat_signature_error(c, L"x.dll").empty() &&
              signature_line(c) == L"trusted, signed by Publisher, root Certum Trusted Network CA 2",
          "signature: trusted: no problem, no refusal, signer and root in the report");
    c.state = SignatureState::Untrusted;
    c.status = static_cast<long>(CERT_E_UNTRUSTEDROOT);
    check(signature_problem(c) == L"Windows doesn't trust the root certificate (Certum Trusted Network CA 2)" &&
              anticheat_signature_error(c, L"x.dll").find(L"Connect to the internet") != std::wstring::npos &&
              signature_line(c).rfind(L"NOT trusted: ", 0) == 0,
          "signature: an untrusted root: named, and the refusal says to launch again online");
    c.status = static_cast<long>(TRUST_E_BAD_DIGEST);
    check(anticheat_signature_error(c, L"x.dll").find(L"Unpack the release ZIP again") != std::wstring::npos,
          "signature: a changed file: unpack the release again");
    c.status = 0x12345678;
    check(signature_problem(c) == L"Windows doesn't trust the signature (0x12345678)", "signature: any other code in hex");
    c.state = SignatureState::Unsigned;
    const std::wstring unsignedError = anticheat_signature_error(c, L"x.dll");
    check(unsignedError.find(L"isn't signed") != std::wstring::npos && unsignedError.find(L"signed files from the release") != std::wstring::npos &&
              unsignedError.find(L'\n') == std::wstring::npos,
          "signature: unsigned: the release's signed files, on one line (the action bar shows the first)");

    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    check(check_signature(self).state == SignatureState::Unsigned, "signature: this test program is unsigned");
    check(check_signature(L"C:\\no\\such\\sim-qvfr.dll").state == SignatureState::Missing, "signature: a missing file");
    for (const wchar_t* signedFile : {L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                      L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe"}) {
        std::error_code ec;
        if (!fs::exists(signedFile, ec))
            continue;
        const SignatureCheck edge = check_signature(signedFile);
        check(edge.state == SignatureState::Trusted && !edge.signer.empty() && !edge.root.empty(),
              "signature: a signed program is trusted, with its signer and root");
        break;
    }
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int layer_registration_failures() {
    return failures;
}

}  // namespace launcher_state_test_impl
