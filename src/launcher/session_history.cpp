#include "session_history.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <iterator>

#include <windows.h>

#include "../ini.h"
#include "../lang.h"
#include "../quad/gaze_deadzone.h"

namespace simqvfr::launcher {
namespace {

namespace fs = std::filesystem;

constexpr wchar_t kSection[] = L"session";

std::wstring read(const std::wstring& file, const wchar_t* key) { return ini_get(file.c_str(), kSection, key); }

double read_number(const std::wstring& file, const wchar_t* key) {
    const std::wstring v = read(file, key);
    return v.empty() ? -1.0 : _wtof(v.c_str());
}

std::wstring number_text(double v) {
    if (v < 0)
        return L"";
    wchar_t text[32];
    swprintf_s(text, L"%.3f", v);
    return text;
}

bool same(double a, double b) { return std::fabs(a - b) < 0.0005; }

// The session records in `folder`, newest first (their names hold the session's start: session-<yyyymmdd>-<hhmmss>).
std::vector<fs::path> record_files(const std::wstring& folder) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring name = it->path().filename().wstring();
        if (it->is_regular_file(ec) && name.rfind(L"session-", 0) == 0 && it->path().extension() == L".ini")
            files.push_back(it->path());
    }
    // By the session's start, then its stint ("-s02" after the run's first stint, whose name has none): a plain name
    // order put a run's first stint before its second ("…213558.ini" > "…213558-s02.ini"), so the list read 22:01, 21:38,
    // 21:40.
    const auto key = [](const fs::path& p) {
        std::wstring stem = p.stem().wstring();
        int stint = 1;
        if (const size_t s = stem.rfind(L"-s"); s != std::wstring::npos && s + 2 < stem.size() &&
                                                  stem.find_first_not_of(L"0123456789", s + 2) == std::wstring::npos) {
            stint = std::stoi(stem.substr(s + 2));
            stem.erase(s);
        }
        return std::make_pair(stem, stint);
    };
    std::sort(files.begin(), files.end(), [&key](const fs::path& a, const fs::path& b) { return key(a) > key(b); });
    return files;
}

// "+6.0 fps", "−1.20 ms", "±0.0 fps".
std::wstring signed_number(double v, int digits, const wchar_t* unit) {
    wchar_t text[48];
    swprintf_s(text, L"%.*f", digits, std::fabs(v));
    const bool zero = std::wcstod(text, nullptr) == 0;
    return std::wstring(zero ? L"±" : v > 0 ? L"+" : L"−") + text + unit;
}

std::wstring percent(int v) { return std::to_wstring(v) + L"%"; }
std::wstring degrees(int v) { return std::to_wstring(v) + L"°"; }

}  // namespace

bool SessionRecord::same_numbers(const SessionInfo& s) const {
    return time == s.time && same(fps, s.fps) && same(frameP50, s.frameP50) && same(frameP90, s.frameP90) &&
           same(latePercent, s.latePercent) && same(cpuMs, s.cpuMs) && same(gpuMs, s.gpuMs);
}

std::wstring sessions_folder(const std::wstring& settingsIni) {
    return (fs::path(settingsIni).parent_path() / L"sessions").wstring();
}

std::wstring session_id(const std::wstring& log) {
    if (log.empty())
        return L"";
    const std::wstring stem = fs::path(log).stem().wstring();
    return stem.rfind(L"session-", 0) == 0 && stem.size() > 8 ? stem : L"";
}

std::wstring session_run_ini(const std::wstring& log) {
    const std::wstring id = session_id(log);
    if (id.empty())
        return L"";
    return (fs::path(log).parent_path() / (L"run-" + id.substr(8)) / L"sim-qvfr.ini").wstring();
}

bool baseline_mode(const std::wstring& mode) { return mode.rfind(L"Off", 0) == 0; }

std::wstring session_record_id(const SessionInfo& s) {
    const std::wstring id = session_id(s.log);
    if (id.empty() || s.stint <= 1)
        return id;
    wchar_t suffix[8];
    swprintf_s(suffix, L"-s%02d", std::min(s.stint, 99));
    return id + suffix;
}

std::wstring stint_text(const SessionRecord& r, bool shown) {
    std::wstring length;
    if (r.seconds >= 0) {
        const bool minutes = r.seconds >= 60;
        const std::wstring count = std::to_wstring(static_cast<int>(std::lround(minutes ? r.seconds / 60 : r.seconds)));
        length = shown ? lang::trf(minutes ? I18N(L"{count} min") : I18N(L"{count} s"), {{L"count", count}})
                       : count + (minutes ? L" min" : L" s");
    }
    if (r.stint <= 1)
        return length;
    const std::wstring stint = lang::trf(L"Stint {number}", {{L"number", std::to_wstring(r.stint)}});
    return length.empty() ? stint : stint + L" · " + length;
}

SessionRecord session_record(const SessionInfo& s, const std::wstring& game, const Settings& settings) {
    SessionRecord r;
    r.id = session_record_id(s);
    r.game = game;
    r.stint = s.stint;
    r.seconds = s.seconds;
    r.time = s.time;
    r.mode = s.mode;
    r.baseline = baseline_mode(s.mode);
    r.fps = s.fps;
    r.frameP50 = s.frameP50;
    r.frameP90 = s.frameP90;
    r.latePercent = s.latePercent;
    r.cpuMs = s.cpuMs;
    r.gpuMs = s.gpuMs;
    r.limited = s.limited;
    r.settings = settings;
    return r;
}

bool store_session(const std::wstring& folder, const SessionRecord& r, const std::wstring& settingsFile) {
    if (r.id.empty() || r.id.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos)
        return false;
    std::error_code ec;
    fs::create_directories(folder, ec);
    const fs::path file = fs::path(folder) / (r.id + L".ini");
    const std::wstring temp = file.wstring() + L".tmp";
    // The settings: a copy of the game's file (fast), else written from the record.
    DeleteFileW(temp.c_str());
    if (settingsFile.empty() || !CopyFileW(settingsFile.c_str(), temp.c_str(), FALSE))
        if (!save_settings(temp, r.settings)) {
            DeleteFileW(temp.c_str());
            return false;
        }
    SetFileAttributesW(temp.c_str(), FILE_ATTRIBUTE_NORMAL);  // a read-only ini copies as read-only
    const auto put = [&](const wchar_t* key, const std::wstring& value) {
        return WritePrivateProfileStringW(kSection, key, value.c_str(), temp.c_str()) != 0;
    };
    bool ok = put(L"game", r.game) && put(L"time", r.time) && put(L"mode", r.mode) && put(L"baseline", r.baseline ? L"1" : L"0") &&
              put(L"fps", number_text(r.fps)) && put(L"frame_p50_ms", number_text(r.frameP50)) &&
              put(L"frame_p90_ms", number_text(r.frameP90)) && put(L"late_percent", number_text(r.latePercent)) &&
              put(L"cpu_ms", number_text(r.cpuMs)) && put(L"gpu_ms", number_text(r.gpuMs)) && put(L"limited", r.limited) &&
              put(L"stint", std::to_wstring(r.stint)) && put(L"seconds", number_text(r.seconds));
    ok = ok && MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) {
        DeleteFileW(temp.c_str());
        return false;
    }
    const std::vector<fs::path> files = record_files(folder);
    for (size_t i = kSessionHistory; i < files.size(); ++i)
        fs::remove(files[i], ec);
    return true;
}

std::vector<SessionRecord> load_sessions(const std::wstring& folder) {
    std::vector<SessionRecord> out;
    for (const fs::path& path : record_files(folder)) {
        const std::wstring file = path.wstring();
        SessionRecord r;
        r.id = path.stem().wstring();
        r.game = read(file, L"game");
        r.time = read(file, L"time");
        r.mode = read(file, L"mode");
        r.baseline = read(file, L"baseline") == L"1";
        r.fps = read_number(file, L"fps");
        r.frameP50 = read_number(file, L"frame_p50_ms");
        r.frameP90 = read_number(file, L"frame_p90_ms");
        r.latePercent = read_number(file, L"late_percent");
        r.cpuMs = read_number(file, L"cpu_ms");
        r.gpuMs = read_number(file, L"gpu_ms");
        r.limited = read(file, L"limited");
        r.stint = static_cast<int>(std::max(0.0, read_number(file, L"stint")));
        r.seconds = read_number(file, L"seconds");
        r.settings = load_settings(file);
        if (r.fps > 0)
            out.push_back(std::move(r));
    }
    return out;
}

std::vector<std::wstring> setting_changes(const Settings& a, const Settings& b, bool shown) {
    std::vector<std::wstring> out;
    // A name or a value word as shown: in the launcher's language (each marked I18N where it is written), else English.
    const auto L = [shown](const std::wstring& english) { return shown ? lang::tr(english) : english; };
    const auto values = [&](const std::wstring& label, const std::wstring& x, const std::wstring& y) {
        if (x != y)
            out.push_back(L(label) + L" " + L(x) + L" → " + L(y));
    };
    const auto on_off = [&](const std::wstring& label, bool x, bool y) {
        if (x != y)
            out.push_back(shown ? lang::trf(y ? I18N(L"{setting} on") : I18N(L"{setting} off"), {{L"setting", L(label)}})
                                : label + (y ? L" on" : L" off"));
    };
    if (a.eyeTracking != b.eyeTracking)
        values(I18N(L"Foveated mode"), a.eyeTracking ? I18N(L"Eye tracked") : I18N(L"Fixed"),
               b.eyeTracking ? I18N(L"Eye tracked") : I18N(L"Fixed"));
    values(I18N(L"Periphery"), percent(a.outer), percent(b.outer));
    values(I18N(L"Focus density"), percent(a.inner), percent(b.inner));
    values(I18N(L"Object detail"), percent(a.objectDetail), percent(b.objectDetail));
    values(I18N(L"Sharpening"), percent(a.sharpen), percent(b.sharpen));
    values(I18N(L"Periphery texture match"), percent(a.textureMatch), percent(b.textureMatch));
    {
        const auto grade = [](const ColorGrade& g) {
            if (!g.on)
                return std::wstring(I18N(L"Off"));
            return color_exposure_text(g.exposure) + L", " + color_percent_text(g.brightness) + L" / " +
                   color_percent_text(g.contrast) + L" / " + color_percent_text(g.saturation);
        };
        values(I18N(L"Colour correction"), grade(a.grade), grade(b.grade));
    }
    {
        const auto eye = [](int v) {
            return std::wstring(v == 1 ? I18N(L"Left") : v == 2 ? I18N(L"Right") : I18N(L"None"));
        };
        values(I18N(L"Eye off"), eye(a.eyeOff), eye(b.eyeOff));  // a session with one eye off renders far less
    }
    on_off(I18N(L"Runtime composition"), a.nativeQuad != 0, b.nativeQuad != 0);
    on_off(I18N(L"Crop"), a.crop, b.crop);
    if (a.crop && b.crop) {
        values(I18N(L"Crop top"), percent(a.cropTop), percent(b.cropTop));
        values(I18N(L"Crop bottom"), percent(a.cropBottom), percent(b.cropBottom));
        values(I18N(L"Crop outer side"), percent(a.cropOuter), percent(b.cropOuter));
        values(I18N(L"Crop inner side"), percent(a.cropInner), percent(b.cropInner));
    }
    on_off(I18N(L"Helmet"), a.helmet.on, b.helmet.on);
    if (a.helmet.on && b.helmet.on) {
        if (a.helmet.detail != b.helmet.detail)
            values(I18N(L"Helmet detail"), a.helmet.detail ? I18N(L"Detail") : I18N(L"Performance"),
                   b.helmet.detail ? I18N(L"Detail") : I18N(L"Performance"));
        HelmetSettings x = a.helmet, y = b.helmet;
        x.detail = y.detail;
        if (!(x == y))
            out.push_back(L(I18N(L"Helmet look")));
    }
    values(I18N(L"Focus width"), percent(a.width), percent(b.width));
    values(I18N(L"Focus height"), percent(a.height), percent(b.height));
    if (!a.shape.custom && !b.shape.custom)
        values(I18N(L"Corner radius"), percent(a.corner), percent(b.corner));
    values(I18N(L"Feather"), percent(a.feather), percent(b.feather));
    if (a.eyeTracking && b.eyeTracking) {
        values(I18N(L"Gaze offset"), degrees(a.offset.gaze), degrees(b.offset.gaze));
        values(I18N(L"Horizontal gaze offset"), degrees(a.offset.gazeX), degrees(b.offset.gazeX));
        values(I18N(L"Gaze dead-zone"), gaze_deadzone_text(a.gazeDeadzone) + L"°", gaze_deadzone_text(b.gazeDeadzone) + L"°");
    } else if (!a.eyeTracking && !b.eyeTracking) {
        values(I18N(L"Vertical position"), degrees(a.offset.fixed), degrees(b.offset.fixed));
        values(I18N(L"Horizontal position"), degrees(a.offset.fixedX), degrees(b.offset.fixedX));
    }
    if (a.shape.custom != b.shape.custom)
        values(I18N(L"Focus shape"), a.shape.custom ? I18N(L"Custom shape") : I18N(L"Rectangle"),
               b.shape.custom ? I18N(L"Custom shape") : I18N(L"Rectangle"));
    else if (a.shape.custom && !(a.shape == b.shape))
        out.push_back(L(I18N(L"Focus shape points")));
    on_off(I18N(L"Focus outline"), a.outline, b.outline);
    // Sim-QVFR's own DLSS (LMU), or AMD FSR in its place: the switch, then each option, by the DLSS card's names. The
    // DLL's folder isn't compared (which DLL, not a setting of the picture).
    const DlssSettings &e = a.dlss, &f = b.dlss;
    const auto upscaler = [](const DlssSettings& d) { return std::wstring(d.upscaler == 1 ? L"FSR" : L"DLSS"); };
    if (e.on && f.on && e.upscaler != f.upscaler)
        values(I18N(L"Upscaler"), upscaler(e), upscaler(f));
    on_off(upscaler(f), e.on, f.on);
    if (e.on && f.on) {
        const auto mode = [](const DlssSettings& d) {
            return std::wstring(d.upscaler == 1 ? kFsrFocusModes[dlss_choice_index(kFsrFocusModes, d.focusScale, true)].name
                                                : kDlssFocusModes[dlss_choice_index(kDlssFocusModes, d.focusScale, true)].name);
        };
        if (e.focusScale != f.focusScale)  // by value: DLSS and FSR name the same mode differently (DLAA, Native AA)
            values(I18N(L"Focus views"), mode(e), mode(f));
        values(I18N(L"Focus preset"), kDlssFocusPresets[dlss_choice_index(kDlssFocusPresets, e.focusPreset)].name,
               kDlssFocusPresets[dlss_choice_index(kDlssFocusPresets, f.focusPreset)].name);
        values(I18N(L"Periphery preset"), kDlssEyePresets[dlss_choice_index(kDlssEyePresets, e.eyePreset)].name,
               kDlssEyePresets[dlss_choice_index(kDlssEyePresets, f.eyePreset)].name);
        values(I18N(L"Texture sharpening"),
               kDlssTextureSharpening[dlss_choice_index(kDlssTextureSharpening, e.textureSharpening, true)].name,
               kDlssTextureSharpening[dlss_choice_index(kDlssTextureSharpening, f.textureSharpening, true)].name);
        on_off(I18N(L"Other cars’ motion"), e.carVectors, f.carVectors);
        if (e.carVectors && f.carVectors)
            values(I18N(L"Cars’ motion from"),
                   kDlssCarMotionSources[dlss_choice_index(kDlssCarMotionSources, e.carMotion)].name,
                   kDlssCarMotionSources[dlss_choice_index(kDlssCarMotionSources, f.carMotion)].name);
        values(I18N(L"Light glow"), kDlssLightGlow[dlss_choice_index(kDlssLightGlow, e.lightGlow, true)].name,
               kDlssLightGlow[dlss_choice_index(kDlssLightGlow, f.lightGlow, true)].name);
    }
    // DLSS-NR on those views: the switch, and one line for its options (preset, style, the sliders, the periphery).
    on_off(I18N(L"Use DLSS-NR"), a.nr.on, b.nr.on);
    if (a.nr.on && b.nr.on) {
        NrSettings x = a.nr;
        x.folder = b.nr.folder;
        if (!(x == b.nr))
            out.push_back(L(I18N(L"DLSS-NR options")));
    }
    on_off(I18N(L"Main thread’s own core"), a.cpuIsolateMain, b.cpuIsolateMain);  // CPU boost: the main thread's frame time
    on_off(I18N(L"Turbo mode"), a.turbo, b.turbo);
    on_off(I18N(L"Streaming mirror"), a.mirror.on, b.mirror.on);
    return out;
}

std::wstring changes_text(const std::vector<std::wstring>& changes, size_t max, bool inLanguage) {
    std::wstring text;
    const size_t shown = std::min(changes.size(), std::max<size_t>(max, 1));
    if (inLanguage) {  // the language's "and": "{list} and {last}", "{list} and {count} more"
        for (size_t i = 0; i + 1 < shown; ++i)
            text += (i == 0 ? L"" : L", ") + changes[i];
        if (shown == changes.size())
            return shown == 1 ? changes[0] : lang::trf(I18N(L"{list} and {last}"), {{L"list", text}, {L"last", changes[shown - 1]}});
        text += (shown > 1 ? L", " : L"") + changes[shown - 1];
        const long long more = static_cast<long long>(changes.size() - shown);
        return lang::trn(more, L"{list} and {count} more", L"{list} and {count} more",
                         {{L"list", text}, {L"count", std::to_wstring(more)}});
    }
    for (size_t i = 0; i < shown; ++i) {
        const bool last = i + 1 == shown && shown == changes.size();
        text += (i == 0 ? L"" : last ? L" and " : L", ") + changes[i];
    }
    if (shown < changes.size())
        text += L" and " + std::to_wstring(changes.size() - shown) + L" more";
    return text;
}

int previous_session(const std::vector<SessionRecord>& records, size_t index) {
    for (size_t i = index + 1; i < records.size(); ++i)
        if (records[i].game == records[index].game && records[i].baseline == records[index].baseline)
            return static_cast<int>(i);
    return -1;
}

int other_kind_session(const std::vector<SessionRecord>& records, size_t index) {
    for (size_t i = index + 1; i < records.size(); ++i)
        if (records[i].game == records[index].game && records[i].baseline != records[index].baseline)
            return static_cast<int>(i);
    return -1;
}

std::wstring difference_text(const SessionRecord& now, const SessionRecord& before, bool shown) {
    std::wstring text;
    if (now.fps > 0 && before.fps > 0)
        text = signed_number(now.fps - before.fps, 1, L" fps");
    if (now.frameP90 > 0 && before.frameP90 > 0) {
        const std::wstring ms = signed_number(now.frameP90 - before.frameP90, 2, L" ms");
        text += (text.empty() ? L"" : L", ") +
                (shown ? lang::trf(I18N(L"90th percentile {ms}"), {{L"ms", ms}}) : std::wstring(L"90th percentile ") + ms);
    }
    return text;
}

std::wstring comparison_text(const std::wstring& label, const SessionRecord& now, const SessionRecord& before) {
    std::wstring text = label + L": " + difference_text(now, before);
    // Settings matter between two sessions with QVFR; without it the game ran its own two views.
    if (!now.baseline && !before.baseline && now.baseline == before.baseline) {
        const std::vector<std::wstring> changes = setting_changes(before.settings, now.settings);
        text += changes.empty() ? L", same settings" : L", after " + changes_text(changes);
    }
    return text;
}

}  // namespace simqvfr::launcher
