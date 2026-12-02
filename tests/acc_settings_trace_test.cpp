// Offline check of ACC's settings resilience trace (games/acc/settings_trace.h, pass_classify.h), no device:
//   - ACC's graphics settings only from its files (menuSettings.json's two graphics blocks and texCap/texDDS/texMips,
//     vrSettings.json, GameUserSettings.ini's ScalabilityGroups and resolution/HDR keys, Engine.ini's three sections):
//     nothing else of them (driver names, server passwords, paths) in the snapshot line;
//   - a change to a graphics key found by the file watch and logged as one line; a change elsewhere in the file not;
//   - the ledger logs a new signature once it held 30 frames (count jitter inside a bucket is no change), with only the
//     changed fields in its "was, now" line; near misses at most 3 per key and epoch; the pass record line round trip;
//   - the fixes' hands-free A/B (acc_settings_ab_seconds): ON at the start, a flip every N seconds by the clock at the
//     frames' ends, one flip for a stall; captures at most one per 5 seconds, the dropped ones counted; the recognisers
//     with the settings resilience fixes on and off (R11G11B10 scene colour by identity, a 10-bit final target).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <windows.h>

#include "games/acc/pass_classify.h"
#include "games/acc/settings_trace.h"

namespace st = acc::settings_trace;
namespace pc = acc::pass_classify;
namespace fs = std::filesystem;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}
bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

std::string menu_json(const char* dlss, const char* shadows, const char* password) {
    return std::string("{\r\n"
                       "\t\"singlePlayerSeason\": {\"driverName\": \"Jane Racer\", \"carModel\": 31},\r\n"
                       "\t\"currentLanguage\": \"en\",\r\n"
                       "\t\"serverPasswords\": [ {\"server\": \"private league\", \"password\": \"") +
           password +
           "\"} ],\r\n"
           "\t\"graphicOptions\": {\r\n"
           "\t\t\"lastLoadedPresetName\": \"Epic\",\r\n"
           "\t\t\"resolution\": {\"x\": 2560, \"y\": 1440},\r\n"
           "\t\t\"dLSSEnable\": " + dlss + ",\r\n"
           "\t\t\"dLSSQuality\": 2,\r\n"
           "\t\t\"sharpen\": 0.5\r\n"
           "\t},\r\n"
           "\t\"texCap\": 0,\r\n"
           "\t\"texDDS\": 1,\r\n"
           "\t\"texMips\": 1,\r\n"
           "\t\"customGraphicOptions\": {\r\n"
           "\t\t\"shadowQuality\": " + shadows + ",\r\n"
           "\t\t\"volumetricFog\": 1,\r\n"
           "\t\t\"temporalUpsampling\": false\r\n"
           "\t},\r\n"
           "\t\"customDriverInfoNames\": [\"Jane\", \"Racer\"],\r\n"
           "\t\"lastFilter\": \"C:\\\\Users\\\\jane\\\\Documents\"\r\n"
           "}\r\n";
}

void spill(const fs::path& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << bytes;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // ---- the files' graphics keys only ----
    const st::Settings menu = st::parse_menu_settings(menu_json("true", "3", "hunter2"));
    std::string line = st::snapshot_line(menu);
    check(menu.size() == 12 && menu.count("menu.graphicOptions.dLSSEnable") && menu.count("menu.customGraphicOptions.shadowQuality") &&
              menu.count("menu.graphicOptions.resolution.x") && menu.count("menu.texDDS"),
          "menuSettings.json: the two graphics blocks (and resolution's x, y) and texCap/texDDS/texMips: " +
              std::to_string(menu.size()) + " keys");
    check(!has(line, "Jane") && !has(line, "hunter2") && !has(line, "private league") && !has(line, "Users") &&
              !has(line, "currentLanguage") && !has(line, "singlePlayerSeason"),
          "nothing else of menuSettings.json in the snapshot (no driver name, server password, path, language)");
    std::printf("     sample: %s\n", line.c_str());
    {
        std::string bom = "\xEF\xBB\xBF" + menu_json("true", "3", "x");
        std::string utf16 = "\xFF\xFE";
        for (const char c : menu_json("true", "3", "x")) {
            utf16 += c;
            utf16 += '\0';
        }
        check(st::parse_menu_settings(bom) == menu && st::parse_menu_settings(utf16) == menu,
              "menuSettings.json read alike with a UTF-8 BOM and as UTF-16");
    }
    const st::Settings vr = st::parse_vr_settings("{\r\n\t\"mainMenuLayerDistance\": 150,\r\n\t\"hUDLayerSize\": 100,\r\n"
                                                  "\t\"spectatorScreenMode\": 1\r\n}");
    check(vr.size() == 3 && vr.at("vr.spectatorScreenMode") == "1", "vrSettings.json: every key (3)");
    const std::string gusText = "[ScalabilityGroups]\r\nsg.ShadingQuality=3\r\nsg.ShadowQuality=2\r\n"
                                "[/Script/Engine.GameUserSettings]\r\nbUseDynamicResolution=False\r\nResolutionSizeX=2560\r\n"
                                "ResolutionSizeY=1440\r\nbUseHDRDisplayOutput=False\r\nHDRDisplayOutputNits=1000\r\n"
                                "AudioQualityLevel=0\r\nLastCPUBenchmarkResult=-1.000000\r\nFullscreenMode=1\r\n"
                                "[Internationalization]\r\nCulture=en\r\n";
    const st::Settings gus = st::parse_game_user_settings(gusText);
    check(gus.size() == 8 && gus.count("gus.ScalabilityGroups.sg.ShadowQuality") && gus.count("gus.GameUserSettings.HDRDisplayOutputNits") &&
              !gus.count("gus.GameUserSettings.AudioQualityLevel") && !gus.count("gus.GameUserSettings.LastCPUBenchmarkResult"),
          "GameUserSettings.ini: ScalabilityGroups, the resolution/screen/HDR keys, nothing else (" + std::to_string(gus.size()) + ")");
    const st::Settings engine = st::parse_engine_ini("[Core.System]\r\nPaths=../../../Engine/Content\r\nPaths=C:/Users/jane\r\n"
                                                     "[SystemSettings]\r\nr.ScreenPercentage=100\r\n+r.Tonemapper.Sharpen=0.5\r\n"
                                                     "[ConsoleVariables]\r\nr.DefaultFeature.AntiAliasing=2\r\n");
    check(engine.size() == 3 && engine.count("engine.SystemSettings.r.Tonemapper.Sharpen") && !has(st::snapshot_line(engine), "Users"),
          "Engine.ini: SystemSettings and ConsoleVariables only (no Core.System paths)");

    // ---- changes ----
    {
        const st::Settings after = st::parse_menu_settings(menu_json("false", "1", "hunter3"));
        const std::vector<st::Change> d = st::diff(menu, after);
        std::string lines;
        for (const st::Change& c : d)
            lines += st::change_line(c, 1234) + "\n";
        check(d.size() == 2 && d[0].key == "menu.customGraphicOptions.shadowQuality" && d[0].before == "3" && d[0].after == "1" &&
                  d[1].key == "menu.graphicOptions.dLSSEnable" && !has(lines, "hunter"),
              "a diff: the two graphics keys changed (shadows 3 -> 1, DLSS true -> false), the password's change not seen");
        std::printf("     sample: %s", lines.c_str());
    }
    {  // the watch over real files: a change to a graphics key logged once, a change elsewhere not
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"simqvfr-acc-settings-trace-test";
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
        st::Files files;
        files.menu = (dir / L"menuSettings.json").wstring();
        files.vr = (dir / L"vrSettings.json").wstring();
        files.gameUser = (dir / L"GameUserSettings.ini").wstring();
        files.engine = (dir / L"missing-Engine.ini").wstring();
        spill(files.menu, menu_json("true", "3", "hunter2"));
        spill(files.vr, "{\"spectatorScreenMode\": 1}");
        spill(files.gameUser, gusText);
        st::clear_recent_lines();
        st::Watch w;
        w.start(files);
        const bool changedSame = w.poll(10, 5000);
        spill(files.menu, menu_json("true", "3", "a much longer password now"));  // not a graphics key
        const bool changedPassword = w.poll(11, 6100);
        spill(files.menu, menu_json("true", "10", "a much longer password now"));
        const bool tooSoon = w.poll(12, 6500);  // (once a second)
        const bool changedShadows = w.poll(13, 7200);
        const std::vector<std::string> log = st::recent_lines();
        int snapshots = 0, changes = 0, missing = 0;
        std::string changeLine;
        for (const std::string& l : log) {
            snapshots += has(l, "acc settings: snapshot") ? 1 : 0;
            missing += has(l, "acc settings: not read: Engine.ini") ? 1 : 0;
            if (has(l, "acc settings: changed")) {
                ++changes;
                changeLine = l;
            }
        }
        check(snapshots == 1 && missing == 1 && !changedSame && !changedPassword && !tooSoon && changedShadows && changes == 1 &&
                  changeLine == "acc settings: changed menu.customGraphicOptions.shadowQuality 3 to 10 (frame 13)",
              "the watch: one snapshot (Engine.ini said missing), the password's change ignored, the shadows' logged once: " + changeLine);
        fs::remove_all(dir, ec);
    }

    // ---- the ledger ----
    {
        st::clear_recent_lines();
        st::Ledger ledger;
        const auto fields = [](uint64_t base, const char* fmt) {
            return std::vector<st::Field>{st::count_field("base", base), st::exact_field("sceneColour", fmt),
                                          st::count_field("mask", 2)};
        };
        bool logged[200] = {};
        uint64_t f = 0;
        for (int i = 0; i < 40; ++i, ++f)  // Epic: 12-20 base draws (jitter inside 4+)
            logged[f] = ledger.frame(f, fields(12 + (f % 9), "R16G16B16A16_FLOAT(10)"));
        for (int i = 0; i < 20; ++i, ++f)  // a 20-frame blip of another format: not held long enough
            logged[f] = ledger.frame(f, fields(14, "R11G11B10_FLOAT(26)"));
        for (int i = 0; i < 40; ++i, ++f)
            logged[f] = ledger.frame(f, fields(14, "R16G16B16A16_FLOAT(10)"));
        for (int i = 0; i < 40; ++i, ++f)  // the setting lowered: the format changes for good, base draws 2
            logged[f] = ledger.frame(f, fields(2, "R11G11B10_FLOAT(26)"));
        int count = 0;
        uint64_t at[4] = {};
        for (uint64_t k = 0; k < f; ++k)
            if (logged[k] && count < 4)
                at[count++] = k;
        std::string was;
        for (const std::string& l : st::recent_lines())
            if (has(l, "was, now"))
                was = l;
        check(count == 2 && at[0] == 29 && at[1] == 129 && ledger.epoch() == 2 &&
                  was == "acc pipeline: was, now: base 14 -> 2; sceneColour R16G16B16A16_FLOAT(10) -> R11G11B10_FLOAT(26);",
              "the ledger: logged at frame 29 (held 30) and 129 (the lasting change), not for count jitter or a 20-frame blip; " + was);
        for (const std::string& l : st::recent_lines())
            if (has(l, "acc pipeline: frame"))
                std::printf("     sample: %s\n", l.c_str());
    }
    {  // near misses: 3 per key and epoch
        st::NearMisses n;
        int yes = 0;
        for (int i = 0; i < 10; ++i)
            yes += n.wanted(0, "mask", "8-bit format", "R10G10B10A2_UNORM(24)") ? 1 : 0;
        for (int i = 0; i < 10; ++i)
            yes += n.wanted(0, "mask", "8-bit format", "R16G16B16A16_FLOAT(10)") ? 1 : 0;
        for (int i = 0; i < 10; ++i)
            yes += n.wanted(1, "mask", "8-bit format", "R10G10B10A2_UNORM(24)") ? 1 : 0;
        check(yes == 9, "near misses: 3 lines per (recogniser, test, value) and epoch (" + std::to_string(yes) + " of 30)");
    }
    {  // captures: armed, due, done
        st::Captures c;
        c.arm(160);
        c.arm(160);
        c.arm(203);
        const bool ok = !c.due(159) && c.due(160) && c.any_from(161);
        c.done(160);
        check(ok && !c.due(160) && c.due(203) && !c.any_from(204), "captures: armed once, due at their frame, gone when done");
    }

    {  // the fixes' A/B: 20 s at 90 frames a second for 70 s
        st::AutoAb ab;
        int changes = 0;
        check(!ab.active() && ab.tick(1e9) == 0, "A/B: off until started (no flip)");
        ab.start(20, 1000);
        std::vector<std::pair<int, int>> flips;  // (frame, +1 on / -1 off)
        for (int f = 0; f < 70 * 90; ++f)
            if (const int t = ab.tick(1000 + f * 1000.0 / 90)) {
                flips.emplace_back(f, t);
                ++changes;
            }
        check(ab.active() && changes == 3 && flips[0] == std::make_pair(1800, -1) && flips[1] == std::make_pair(3600, 1) &&
                  flips[2] == std::make_pair(5400, -1) && !ab.fixes_on() && ab.flips() == 3,
              "A/B: ON at the start, OFF at 20 s (frame 1800), ON at 40 s, OFF at 60 s (" + std::to_string(changes) + " flips)");
        st::AutoAb late;
        late.start(20, 0);
        const int a = late.tick(95000), b = late.tick(95100), c = late.tick(114999), d = late.tick(115000);
        check(a == -1 && b == 0 && c == 0 && d == 1, "A/B: a 95 s stall flips once, the next flip a whole period after it");
        check(st::ab_line(true, 1800, 20, 2) == "acc pipeline: fixes ON (frame 1800); A/B every 20 s, flip 2" &&
                  st::ab_line(false, 3600, 20, 3).rfind("acc pipeline: fixes OFF (frame 3600)", 0) == 0,
              "A/B: its log lines (" + st::ab_line(true, 1800, 20, 2) + ")");
    }
    {  // captures at most one per 5 s, whatever armed them
        st::CaptureLimit limit;
        // at 90 fps: a flip's capture (frame 1860), the ledger change after it (1950, 1 s later), the marker (2000),
        // then one 6 s after the first (2400) and one right after that (2401)
        const bool first = limit.allow(1860, 1860 * 1000.0 / 90);
        const bool second = limit.allow(1950, 1950 * 1000.0 / 90);
        const bool third = limit.allow(2000, 2000 * 1000.0 / 90);
        const bool fourth = limit.allow(2400, 2400 * 1000.0 / 90);
        const bool fifth = limit.allow(2401, 2401 * 1000.0 / 90);
        check(first && !second && !third && fourth && !fifth && limit.dropped() == 3 && limit.last_frame() == 2400,
              "captures: one per 5 s (frames 1860 and 2400 taken; 1950, 2000, 2401 dropped)");
        const std::string l = st::capture_dropped_line(1950, 1860, 1000);
        check(l == "acc pipeline: capture frame 1950 dropped: at most one per 5 s, the last at frame 1860 1.0 s ago",
              "captures: the dropped one's log line (" + l + ")");
    }
    {  // a setting change's headset notice
        std::vector<st::Change> c = {{"menu.customGraphicOptions.shadowQuality", "3", "2"},
                                     {"menu.graphicOptions.dLSSEnable", "true", "false"}};
        check(st::settings_notice_lines(c) == "menu.customGraphicOptions.shadowQuality = 2\nmenu.graphicOptions.dLSSEnable = false",
              "a setting change's notice: key = new value, one line each");
        for (int i = 0; i < 5; ++i)
            c.push_back({"k" + std::to_string(i), "0", "1"});
        const std::string n = st::settings_notice_lines(c);
        check(std::count(n.begin(), n.end(), '\n') == 4 && has(n, "+3 more"), "a setting change's notice: four lines, then +N more");
    }

    // ---- the pass record line ----
    {
        pc::PassDesc p;
        p.index = 7;
        p.kind = pc::Kind::kDIinst;
        p.count = 9;
        p.instances = 2;
        p.vp[2] = 258;
        p.vp[3] = 96;
        p.rt[0] = {true, 2, 260, 99, 1, 10, 10, 1, pc::kSceneColour};
        p.rt[1] = {true, 2, 260, 99, 1, 28, 28, 1, 0};
        p.dsv = {true, 2, 260, 99, 1, 39, 40, 1, pc::kEyeDepth};
        p.srv[3] = {true, 3, 16, 12, 4, 10, 10, 1, 0};
        p.srv[5] = {true, 2, 100, 100, 1, 41, 41, 2, pc::kHzb};
        p.vsCb[1] = {8192, pc::kCbView};
        p.psCb[0] = {256, pc::kCbEyeW | pc::kCbEyeX1};
        p.depthEnable = p.depthWrite = true;
        p.depthFunc = 5;
        p.role = "base";
        const std::string l = pc::pass_line(p);
        pc::PassDesc q;
        const bool parsed = pc::parse_pass_line(l, q);
        check(parsed && pc::pass_line(q) == l && q.rt_count() == 2 && q.any_srv(pc::kHzb) && q.dsv.flags == pc::kEyeDepth &&
                  q.srv[3].d == 4 && q.psCb[0].flags == (pc::kCbEyeW | pc::kCbEyeX1),
              "a pass record line written and read back the same");
        std::printf("     sample: %s\n", l.c_str());
    }
    // ---- recognisers: their answers and refusals ----
    {
        pc::MaskFacts m{true, true, 1, true, false, DXGI_FORMAT_R10G10B10A2_UNORM};
        const pc::Verdict v = pc::mask(m, true);
        const pc::Verdict quiet = pc::mask(m);  // (no words made unless asked: the hot path)
        check(!v.yes && v.near_miss() && std::string(v.refusal.test) == "8-bit format" && v.refusal.got == "R10G10B10A2_UNORM(24)" &&
                  quiet.near_miss() && quiet.refusal.got.empty(),
              "the mask recogniser's near miss on a 10-bit target, with its words only when asked");
        pc::ScreenLightFacts l;
        l.level = 0;
        l.dsv = true;
        l.rtTop = 1;
        l.rt0 = true;
        l.count = 3;
        l.instances = 1;
        l.maskThisFrame = false;
        l.rt0Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        l.depthInput = true;
        const pc::Verdict s = pc::screen_light(l, true);
        check(!s.yes && s.failed == 2, "the sun light without this frame's mask: two tests failed (the mask drawn, the mask read): not a near miss");
        // the settings resilience fixes: scene colour R11G11B10_FLOAT by identity (acc_scene_colour_any_format)
        l.maskThisFrame = l.maskInput = true;
        l.rt0Format = DXGI_FORMAT_R11G11B10_FLOAT;
        l.targetIsScene = true;
        const pc::Verdict off = pc::screen_light(l, true);
        l.anyFormat = true;
        const pc::Verdict on = pc::screen_light(l, true);
        l.targetIsScene = false;
        const pc::Verdict notScene = pc::screen_light(l, true);
        check(off.near_miss() && std::string(off.refusal.test) == "scene colour format" && on.yes && notScene.near_miss(),
              "the sun light into R11G11B10 scene colour: refused without the fix, taken with it, refused when the target "
              "isn't the base pass's target 0");
        pc::TraceFacts t;
        t.rtTop = 1;
        t.rt0 = true;
        t.rt0Format = DXGI_FORMAT_R11G11B10_FLOAT;
        t.hzbInput = t.tallInput = true;
        const bool traceOff = pc::own_float_target(t) || pc::traces(t).yes;
        t.anyFormat = true;
        const bool traceOn = pc::own_float_target(t) && pc::traces(t).yes;
        t.targetIsSceneColour = true;
        check(!traceOff && traceOn && !pc::own_float_target(t), "a tracing pass into R11G11B10 of its own: taken with the fix only, never scene colour");
        pc::ToneFacts tone{true, 0, false, 1, true, true, DXGI_FORMAT_R10G10B10A2_UNORM, true, false, false, false};
        const pc::Verdict toneOff = pc::tone_like(tone, true);
        tone.anyFinal = true;
        const bool toneOn = pc::tone_like(tone).yes;
        tone.rt0Format = DXGI_FORMAT_R10G10B10A2_TYPELESS;
        const bool toneTypeless = pc::tone_like(tone).yes;
        tone.rt0Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        check(toneOff.near_miss() && toneOn && toneTypeless && !pc::tone_like(tone).yes,
              "the tone pass into a 10-bit final target: taken with acc_tone_any_final_format only (UNORM and typeless; 16-bit float never)");
    }
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
