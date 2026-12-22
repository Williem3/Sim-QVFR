// launcher_state_test: the logs folder's retention, the session history, and what older versions left in log folders.
#include "common.h"

namespace launcher_state_test_impl {

// prune_logs never touches what it can't be sure is Sim-QVFR's own: other names, other content, links, a run folder's
// unknown contents, a linked logs folder. 40 of each kind, so every kind is over its limit.
void log_retention_strict_checks() {
    const fs::path root = temp_path(L"simqvfr-log-retention-strict"), logs = root / L"logs";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(logs);
    const auto put = [](const fs::path& p, const std::string& data) { write_file(p.wstring(), data); return p; };
    wchar_t stamp[32];
    for (int i = 0; i < 40; ++i) {  // ours, 40 of each: the oldest go
        swprintf_s(stamp, L"20261101-%06d", i + 100);
        put(logs / (std::wstring(L"session-") + stamp + L".log"), "log");
        fs::create_directories(logs / (std::wstring(L"run-") + stamp));
        put(logs / (std::wstring(L"run-") + stamp) / L"launch.txt", "run");
        put(logs / (std::wstring(L"sim-qvfr-report-") + stamp + L".zip"), "PKzip");
    }
    // Not ours, by name: a letter in the stamp, a longer stamp, another extension, another case.
    const fs::path badStamp = put(logs / L"session-2026110a-000000.log", "x");
    const fs::path longStamp = put(logs / L"session-20261101-0000000.log", "x");
    const fs::path otherExt = put(logs / L"session-20261101-000000.log.txt", "x");
    const fs::path upper = put(logs / L"SESSION-20261101-000001.LOG", "x");
    // Not ours, by content: a .dmp that isn't a minidump, a .zip that isn't a zip.
    const fs::path notDump = put(logs / L"hang-010101.dmp", "not a minidump");
    for (int i = 0; i < 8; ++i)
        put(logs / (L"hang-02020" + std::to_wstring(i) + L".dmp"), "MDMP");
    const fs::path notZip = put(logs / L"sim-qvfr-report-20261101-000000.zip", "not a zip");
    // The oldest run folders with what a launch doesn't write: a subfolder, a file of the user's.
    const fs::path withSub = logs / L"run-20261101-000100", withFile = logs / L"run-20261101-000101";
    fs::create_directories(withSub / L"mine");
    put(withSub / L"mine" / L"keep.txt", "keep");
    const fs::path userFile = put(withFile / L"my-notes.txt", "keep");
    // A link named like a session log and a run folder, each to something elsewhere.
    const fs::path outside = root / L"outside";
    fs::create_directories(outside);
    const fs::path outsideFile = put(outside / L"precious.txt", "keep"), outsideInner = put(outside / L"launch.txt", "keep");
    std::error_code l1, l2;
    fs::create_symlink(outsideFile, logs / L"session-20261101-000000.log", l1);
    fs::create_directory_symlink(outside, logs / L"run-20261101-000000", l2);

    const PruneResult r = prune_logs(logs.wstring());
    int sessions = 0, runs = 0;
    for (const auto& e : fs::directory_iterator(logs)) {
        const std::wstring n = e.path().filename().wstring();
        sessions += n.rfind(L"session-20261101-0001", 0) == 0 ? 1 : 0;
        runs += n.rfind(L"run-20261101-0001", 0) == 0 ? 1 : 0;
    }
    check(r.removed > 0 && sessions == kKeepSessions, "log retention strict: ours pruned to the newest");
    check(fs::exists(badStamp) && fs::exists(longStamp) && fs::exists(otherExt) && fs::exists(upper),
          "log retention strict: names not exactly ours untouched");
    check(fs::exists(notDump) && fs::exists(notZip), "log retention strict: a .dmp or .zip without its signature untouched");
    check(fs::exists(withSub / L"mine" / L"keep.txt") && fs::exists(userFile) && !fs::exists(withFile / L"launch.txt") &&
              runs == kKeepSessions + 2,
          "log retention strict: a run folder with anything else keeps it, only the launch's files go");
    if (!l1 && !l2)
        check(fs::exists(outsideFile) && fs::exists(outsideInner) && fs::is_symlink(logs / L"session-20261101-000000.log") &&
                  fs::is_symlink(logs / L"run-20261101-000000"),
              "log retention strict: links named like ours, and what they point at, untouched");
    else
        std::printf("note log retention strict: links can't be made here; their checks skipped\n");
    // A captures folder that is a link: never offered to Clear captures.
    std::error_code l4;
    fs::create_directory_symlink(outside, logs / L"captures", l4);
    if (!l4)
        check(diagnostics_paths(logs.wstring()).empty(), "log retention strict: a linked captures folder isn't offered to clear");
    // A logs folder that is itself a link: not looked into.
    std::error_code l3;
    const fs::path linkedLogs = root / L"linked-logs";
    fs::create_directory_symlink(logs, linkedLogs, l3);
    if (!l3) {
        for (int i = 0; i < 40; ++i)
            put(logs / (L"cpu-profile-20261102-0000" + std::to_wstring(10 + i) + L".txt"), "p");
        check(prune_logs(linkedLogs.wstring()).removed == 0 && diagnostics_paths(linkedLogs.wstring()).empty(),
              "log retention strict: a linked logs folder isn't looked into");
    }
    fs::remove_all(root, ec);
}

// The logs folder's retention (launcher/log_retention.h): the newest of each kind kept, the rest removed, the
// registration ledgers and the diagnostics' output never touched.
void log_retention_checks() {
    const fs::path logs = temp_path(L"simqvfr-log-retention-test");
    std::error_code ec;
    fs::remove_all(logs, ec);
    fs::create_directories(logs);
    const auto file = [&](const std::wstring& name, size_t bytes = 10) {
        std::string data(bytes, 'x');  // a minidump's and a zip's own signatures, as prune_logs checks them
        if (name.size() > 4 && name.compare(name.size() - 4, 4, L".dmp") == 0)
            data.replace(0, 4, "MDMP");
        if (name.size() > 4 && name.compare(name.size() - 4, 4, L".zip") == 0)
            data.replace(0, 2, "PK");
        write_file((logs / name).wstring(), data);
        return logs / name;
    };
    wchar_t stamp[32];
    for (int i = 0; i < kKeepSessions + 5; ++i) {  // 20261101-000000 .. : sortable stamps, the oldest first
        swprintf_s(stamp, L"20261101-%06d", i);
        file(std::wstring(L"session-") + stamp + L".log", 100);
        fs::create_directories(logs / (std::wstring(L"run-") + stamp));
        write_file((logs / (std::wstring(L"run-") + stamp) / L"launch.txt").wstring(), "run");
    }
    const auto now = fs::file_time_type::clock::now();
    for (int i = 0; i < kKeepHangDumps + 2; ++i)  // names without a date: their file times decide, hang-5 the newest
        fs::last_write_time(file(L"hang-1" + std::to_wstring(9 - i) + L"0000.dmp"), now - std::chrono::hours(10 - i));
    for (int i = 0; i < kKeepRegistryBackups + 4; ++i) {
        swprintf_s(stamp, L"20261101-%06d", i);
        file(std::wstring(L"openxr-layers-machine-") + stamp + L".reg");
    }
    file(L"openxr-layers-user-20261101-000000.reg");
    for (int i = 0; i < kKeepReports + 2; ++i) {
        swprintf_s(stamp, L"20261101-%06d", i);
        file(std::wstring(L"sim-qvfr-report-") + stamp + L".zip");
    }
    fs::create_directories(logs / L"openxr-registrations");
    write_file((logs / L"openxr-registrations" / L"run-20261101-000000.txt").wstring(), "ledger");
    fs::create_directories(logs / L"captures");
    write_file((logs / L"captures" / L"cap01.png").wstring(), std::string(5000, 'c'));
    {  // an older version's copy of a game's program (leftovers.h): a Windows program by content
        std::string program(3000, '\0');
        program[0] = 'M';
        program[1] = 'Z';
        program[0x3c] = static_cast<char>(0x80);
        program.replace(0x80, 4, std::string("PE\0\0", 4));
        write_file((logs / L"Le Mans Ultimate-0123456789ab-image.dump").wstring(), program);
    }
    file(L"something-else.txt");

    const PruneResult r = prune_logs(logs.wstring());
    const auto count = [&](const wchar_t* prefix) {
        int n = 0;
        for (const auto& e : fs::directory_iterator(logs))
            n += e.path().filename().wstring().rfind(prefix, 0) == 0 ? 1 : 0;
        return n;
    };
    check(count(L"session-") == kKeepSessions && count(L"run-") == kKeepSessions &&
              !fs::exists(logs / L"session-20261101-000004.log") && fs::exists(logs / L"session-20261101-000005.log") &&
              !fs::exists(logs / L"run-20261101-000000") && fs::exists(logs / L"run-20261101-000034"),
          "log retention: the newest session logs and run folders kept, by their stamps");
    check(count(L"hang-") == kKeepHangDumps && fs::exists(logs / L"hang-130000.dmp") && !fs::exists(logs / L"hang-190000.dmp"),
          "log retention: the newest hang dumps kept, by their file times");
    check(count(L"openxr-layers-machine-") == kKeepRegistryBackups + 1 &&
              fs::exists(logs / L"openxr-layers-machine-20261101-000000.reg") &&
              !fs::exists(logs / L"openxr-layers-machine-20261101-000001.reg") &&
              fs::exists(logs / L"openxr-layers-machine-20261101-000013.reg") && count(L"openxr-layers-user-") == 1,
          "log retention: a hive's oldest registry backup and its newest kept");
    check(count(L"sim-qvfr-report-") == kKeepReports, "log retention: the newest report zips kept");
    check(fs::exists(logs / L"openxr-registrations" / L"run-20261101-000000.txt") && fs::exists(logs / L"captures" / L"cap01.png") &&
              fs::exists(logs / L"Le Mans Ultimate-0123456789ab-image.dump") && fs::exists(logs / L"something-else.txt"),
          "log retention: ledgers, captures, image dumps and other files untouched");
    check(r.removed == 5 + 5 + 2 + 3 + 2 && r.bytes >= 5 * 100, "log retention: what was removed, counted");
    check(prune_logs(logs.wstring()).removed == 0, "log retention: a second pass removes nothing");

    const std::vector<std::wstring> paths = diagnostics_paths(logs.wstring());
    check(paths.size() == 2 && paths[0].find(L"Le Mans Ultimate") != std::wstring::npos &&
              paths[1].find(L"captures") != std::wstring::npos,
          "log retention: the captures folder and the image dump as the diagnostics' output");
    const LogsUse use = logs_use(logs.wstring());
    check(use.diagnosticsBytes == 8000 && use.bytes > use.diagnosticsBytes, "log retention: the logs folder's size, the diagnostics' part");
    check(size_text(512) == L"1 KB" && size_text(5ull << 20) == L"5.0 MB" && size_text(3ull << 29) == L"1.5 GB",
          "log retention: sizes as text");
    fs::remove_all(logs, ec);
}

// The session history (launcher/session_history.h): records kept per session, pruned, compared.
void session_history_checks() {
    const fs::path dir = temp_path(L"simqvfr-session-history-test");
    std::error_code ec;
    fs::remove_all(dir, ec);
    check(session_id(L"C:\\q\\logs\\session-20261107-101500.log") == L"session-20261107-101500" && session_id(L"C:\\q\\ace.log").empty() &&
              session_id(L"").empty(),
          "sessions: a session's id is its log's name");
    check(session_run_ini(L"C:\\q\\logs\\session-20261107-101500.log") == L"C:\\q\\logs\\run-20261107-101500\\sim-qvfr.ini",
          "sessions: the run folder's ini next to the log");
    check(baseline_mode(L"Off (the game's own two views)") && !baseline_mode(L"QVFR"), "sessions: a baseline by its mode");

    Settings a;  // the defaults: outer 50, inner 100
    Settings b = a;
    b.outer = 40;
    const std::vector<std::wstring> one = setting_changes(a, b);
    check(one.size() == 1 && one[0] == L"Periphery 50% \u2192 40%", "sessions: one change, as Periphery 50% → 40%");
    check(setting_changes(a, a).empty(), "sessions: no change between the same settings");
    Settings c = b;
    c.crop = true;
    c.inner = 120;
    c.outline = true;
    const std::vector<std::wstring> three = setting_changes(a, c);
    check(three.size() == 4 && three[1] == L"Focus density 100% \u2192 120%" && three[2] == L"Crop on" && three[3] == L"Focus outline on",
          "sessions: changes in the panes' order, a switch as on or off");
    check(changes_text(three, 2) == L"Periphery 50% \u2192 40%, Focus density 100% \u2192 120% and 2 more" &&
              changes_text({L"A", L"B"}) == L"A and B" && changes_text({L"A"}) == L"A",
          "sessions: changes as one phrase, the rest counted");
    Settings hidden = a;
    hidden.cropTop = 10;  // the crop is off: its sides don't count
    check(setting_changes(a, hidden).empty(), "sessions: a crop side with the crop off is not a change");
    {  // Sim-QVFR's own DLSS, DLSS-NR and the CPU core: a comparison and Undo see them (the tuner review's F3)
        Settings d = a, e = a;
        d.dlss.on = e.dlss.on = true;
        e.dlss.focusScale = 67;
        e.dlss.textureSharpening = 1;
        const std::vector<std::wstring> dlss = setting_changes(d, e);
        check(dlss.size() == 2 && dlss[0] == L"Focus views DLAA → Quality" &&
                  dlss[1] == L"Texture sharpening Off → Focus only",
              "sessions: DLSS's options by the DLSS card's names");
        check(setting_changes(a, d) == std::vector<std::wstring>{L"DLSS on"}, "sessions: DLSS on");
        Settings f = d;
        f.dlss.upscaler = 1;
        check(setting_changes(d, f) == std::vector<std::wstring>{L"Upscaler DLSS → FSR"}, "sessions: DLSS to FSR");
        Settings g = a, h = a;
        g.nr.on = h.nr.on = true;
        h.nr.intensity = 50;
        h.cpuIsolateMain = !a.cpuIsolateMain;
        const std::vector<std::wstring> rest = setting_changes(g, h);
        check(rest.size() == 2 && rest[0] == L"DLSS-NR options" && rest[1].rfind(L"Main thread", 0) == 0,
              "sessions: DLSS-NR's options as one line, the main thread's core");
    }

    const auto session = [](const wchar_t* stamp, double fps, double p90, const wchar_t* mode = L"QVFR") {
        SessionInfo s;
        s.log = std::wstring(L"C:\\q\\logs\\session-") + stamp + L".log";
        s.time = L"2026-11-07 10:00";
        s.mode = mode;
        s.fps = fps;
        s.frameP50 = p90 - 2;
        s.frameP90 = p90;
        return s;
    };
    const std::wstring history = dir.wstring();
    check(store_session(history, session_record(session(L"20261107-100000", 80, 14), L"ace", a), L"") &&
              store_session(history, session_record(session(L"20261107-101000", 70, 15, L"Off (the game's own two views)"), L"ace", a), L"") &&
              store_session(history, session_record(session(L"20261107-102000", 60, 16), L"acc", a), L"") &&
              store_session(history, session_record(session(L"20261107-103000", 86, 12.8), L"ace", b), L""),
          "sessions: records written");
    // The same session's newer numbers replace its record.
    check(store_session(history, session_record(session(L"20261107-103000", 86.5, 12.8), L"ace", b), L""), "sessions: a record updated");
    std::vector<SessionRecord> records = load_sessions(history);
    check(records.size() == 4 && records[0].id == L"session-20261107-103000" && std::fabs(records[0].fps - 86.5) < 1e-6 &&
              records[0].settings.outer == 40 && records[1].game == L"acc" && records[2].baseline,
          "sessions: newest first, with their settings and numbers");
    check(records[0].same_numbers(session(L"20261107-103000", 86.5, 12.8)) && !records[0].same_numbers(session(L"20261107-103000", 87, 12.8)),
          "sessions: the same numbers aren't stored again");
    check(previous_session(records, 0) == 3 && other_kind_session(records, 0) == 2 && previous_session(records, 1) == -1 &&
              other_kind_session(records, 2) == 3,
          "sessions: the previous of the same game and kind, and of the other kind");
    check(comparison_text(L"vs previous", records[0], records[3]) ==
              L"vs previous: +6.5 fps, 90th percentile \u22121.20 ms, after Periphery 50% \u2192 40%",
          "sessions: the comparison line");
    check(comparison_text(L"vs without QVFR", records[0], records[2]) == L"vs without QVFR: +16.5 fps, 90th percentile \u22122.20 ms",
          "sessions: against a run without QVFR, without settings");
    // Settings copied from a file: the game's own as the launcher holds them.
    const std::wstring source = (dir / L"source.ini").wstring();
    Settings fromFile;
    fromFile.inner = 150;
    save_settings(source, fromFile);
    check(store_session(history, session_record(session(L"20261107-104000", 90, 12), L"ace", Settings{}), source) &&
              load_sessions(history)[0].settings.inner == 150,
          "sessions: a record's settings copied from the game's file");
    {  // a run's second stint (its record "…-s02") lists before its first: newest first by start, then by stint
        SessionInfo second = session(L"20261107-104000", 91, 12);
        second.stint = 2;
        check(store_session(history, session_record(second, L"ace", a), L""), "sessions: a second stint written");
        records = load_sessions(history);
        check(records.size() >= 2 && records[0].id == L"session-20261107-104000-s02" && records[1].id == L"session-20261107-104000",
              "sessions: a run's later stint before its first");
    }
    for (int i = 0; i < kSessionHistory + 3; ++i)
        store_session(history, session_record(session((L"20261108-1" + std::to_wstring(10000 + i)).c_str(), 90, 12), L"ace", a), L"");
    records = load_sessions(history);
    check(static_cast<int>(records.size()) == kSessionHistory && records[0].id == L"session-20261108-1" + std::to_wstring(10000 + kSessionHistory + 2),
          "sessions: only the newest are kept");
    fs::remove_all(dir, ec);
}

// What older versions left in their log folders (launcher/leftovers.h): only the copies of a game's program, by name,
// content, place and kind; nothing else, whatever it is called.
void leftovers_checks() {
    const fs::path root = temp_path(L"simqvfr-leftovers-test"), logs = root / L"logs", layerLogs = root / L"layer" / L"logs";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(logs / L"captures");
    fs::create_directories(layerLogs);
    // A Windows program as the old copy was: "MZ", the PE header's offset at 0x3c, "PE\0\0" there.
    std::string program(0x200, '\0');
    program[0] = 'M';
    program[1] = 'Z';
    program[0x3c] = static_cast<char>(0x80);
    program.replace(0x80, 4, std::string("PE\0\0", 4));
    const auto put = [](const fs::path& p, const std::string& data) { write_file(p.wstring(), data); return p; };
    const fs::path lmu = put(logs / L"Le Mans Ultimate-66942337813b-image.dump", program);
    const fs::path ace = put(layerLogs / L"AssettoCorsaEVO-0123456789ab-image.dump", program);
    const fs::path lowerName = put(logs / L"le mans ultimate-aaaaaaaaaaaa-image.dump", program);  // the file's own case
    const fs::path otherGame = put(logs / L"Some Other Game-66942337813b-image.dump", program);
    // Windows names ignore case: the case variants get hashes of their own, or they would be the copy itself.
    const fs::path upperHash = put(logs / L"Le Mans Ultimate-ABCDEF123456-image.dump", program);
    const fs::path shortHash = put(logs / L"Le Mans Ultimate-66942337813-image.dump", program);
    const fs::path noHash = put(logs / L"Le Mans Ultimate-image.dump", program);
    const fs::path upperSuffix = put(logs / L"Le Mans Ultimate-888888888888-IMAGE.DUMP", program);
    const fs::path extra = put(logs / L"Le Mans Ultimate-66942337813b-image.dump.bak", program);
    const fs::path notProgram = put(logs / L"Le Mans Ultimate-111111111111-image.dump", std::string(4096, 'x'));
    std::string mzOnly = program;
    mzOnly.replace(0x80, 4, "XXXX");
    const fs::path noPe = put(logs / L"Le Mans Ultimate-222222222222-image.dump", mzOnly);
    const fs::path tiny = put(logs / L"Le Mans Ultimate-333333333333-image.dump", "MZ");
    const fs::path nested = put(logs / L"captures" / L"Le Mans Ultimate-444444444444-image.dump", program);
    const fs::path session = put(logs / L"session-20261113-090000.log", "log");
    const fs::path hang = put(logs / L"hang-120000.dmp", program);
    fs::create_directories(logs / L"X-Plane-555555555555-image.dump");  // a folder by that name
    // A link by that name to a program elsewhere: the link isn't removed, nor what it points at (if links can be made).
    const fs::path target = put(root / L"target.exe", program);
    std::error_code linkError;
    fs::create_symlink(target, logs / L"Le Mans Ultimate-666666666666-image.dump", linkError);

    check(is_leftover(lmu) && is_leftover(ace) && is_leftover(lowerName), "leftovers: the old copies' names and content match");
    check(!is_leftover(otherGame) && !is_leftover(upperHash) && !is_leftover(shortHash) && !is_leftover(noHash) &&
              !is_leftover(upperSuffix) && !is_leftover(extra),
          "leftovers: any other name doesn't (another game, the hash's case or length, the suffix)");
    check(!is_leftover(notProgram) && !is_leftover(noPe) && !is_leftover(tiny),
          "leftovers: the right name with other content doesn't");

    const Leftovers r = remove_leftovers({logs.wstring(), layerLogs.wstring(), (root / L"missing").wstring()});
    check(r.removed == 3 && r.bytes == 3 * program.size() && r.files.size() == 3 && !fs::exists(lmu) && !fs::exists(ace) &&
              !fs::exists(lowerName),
          "leftovers: the copies in both log folders removed, each named, sizes counted");
    bool kept = true;
    for (const fs::path& p : {otherGame, upperHash, shortHash, noHash, upperSuffix, extra, notProgram, noPe, tiny, nested,
                              session, hang, target})
        kept = kept && fs::exists(p);
    check(kept && fs::is_directory(logs / L"X-Plane-555555555555-image.dump"),
          "leftovers: every other file, subfolders and folders by that name untouched");
    if (!linkError) {
        check(fs::is_symlink(fs::symlink_status(logs / L"Le Mans Ultimate-666666666666-image.dump")) && fs::exists(target),
              "leftovers: a link by that name and its target untouched");
        // A log folder that is itself a link: not looked into.
        const fs::path linked = root / L"linked-logs";
        std::error_code dirLinkError;
        fs::create_directory_symlink(layerLogs, linked, dirLinkError);
        const fs::path behind = put(layerLogs / L"Le Mans Ultimate-777777777777-image.dump", program);
        if (!dirLinkError)
            check(remove_leftovers({linked.wstring()}).removed == 0 && fs::exists(behind),
                  "leftovers: a log folder that is a link isn't looked into");
    } else {
        std::printf("note leftovers: links can't be made here (no symlink right); their checks skipped\n");
    }
    check(remove_leftovers({logs.wstring(), layerLogs.wstring()}).removed == (linkError ? 0 : 1),
          "leftovers: a second pass finds only what was added since");
    fs::remove_all(root, ec);
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int logs_sessions_failures() {
    return failures;
}

}  // namespace launcher_state_test_impl
