// ACC's settings resilience trace (settings_trace.h).
#include "settings_trace.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>

#include "../../log.h"

#pragma comment(lib, "shell32.lib")  // SHGetKnownFolderPath (ACC's Documents folder)
#pragma comment(lib, "ole32.lib")    // CoTaskMemFree

namespace acc::settings_trace {
namespace {

// ---- Text -----------------------------------------------------------------------------------------------------------
// UTF-16 (a BOM, or every other byte zero) to UTF-8 by its ASCII (the keys and values looked for are ASCII); a UTF-8
// BOM dropped.
std::string plain_text(const std::string& bytes) {
    const bool bom16 = bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE;
    const bool zeros = bytes.size() >= 4 && bytes[1] == 0 && bytes[3] == 0 && bytes[0] != 0;
    if (bom16 || zeros) {
        std::string out;
        for (size_t i = bom16 ? 2 : 0; i + 1 < bytes.size(); i += 2) {
            const unsigned c = static_cast<unsigned char>(bytes[i]) | (static_cast<unsigned char>(bytes[i + 1]) << 8);
            out += c < 128 ? static_cast<char>(c) : '?';
        }
        return out;
    }
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF && static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF)
        return bytes.substr(3);
    return bytes;
}

// A small JSON reader: every scalar with its dotted path, handed to `take` (which keeps only what it wants).
class Json {
public:
    template <class Take>
    Json(const std::string& text, Take take) : s_(text) {
        skip();
        value("", take, 0);
    }

private:
    const std::string& s_;
    size_t i_ = 0;
    void skip() {
        while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_])))
            ++i_;
    }
    std::string string() {  // at the opening quote
        std::string out;
        ++i_;
        while (i_ < s_.size() && s_[i_] != '"') {
            if (s_[i_] == '\\' && i_ + 1 < s_.size()) {
                ++i_;
                const char c = s_[i_];
                if (c == 'u') {
                    out += '?';
                    i_ += 4;
                } else {
                    out += c == 'n' ? '\n' : c == 't' ? '\t' : c;
                }
                ++i_;
                continue;
            }
            out += s_[i_++];
        }
        ++i_;
        return out;
    }
    template <class Take>
    void value(const std::string& path, Take& take, int depth) {
        skip();
        if (i_ >= s_.size() || depth > 64)
            return;
        const char c = s_[i_];
        if (c == '{') {
            ++i_;
            skip();
            while (i_ < s_.size() && s_[i_] != '}') {
                if (s_[i_] != '"') {
                    i_ = s_.size();
                    return;
                }
                const std::string key = string();
                skip();
                if (i_ < s_.size() && s_[i_] == ':')
                    ++i_;
                value(path.empty() ? key : path + "." + key, take, depth + 1);
                skip();
                if (i_ < s_.size() && s_[i_] == ',')
                    ++i_;
                skip();
            }
            ++i_;
        } else if (c == '[') {
            ++i_;
            skip();
            int n = 0;
            while (i_ < s_.size() && s_[i_] != ']') {
                value(path + "[" + std::to_string(n++) + "]", take, depth + 1);
                skip();
                if (i_ < s_.size() && s_[i_] == ',')
                    ++i_;
                skip();
            }
            ++i_;
        } else if (c == '"') {
            take(path, "\"" + string() + "\"");
        } else {
            const size_t start = i_;
            while (i_ < s_.size() && s_[i_] != ',' && s_[i_] != '}' && s_[i_] != ']' &&
                   !std::isspace(static_cast<unsigned char>(s_[i_])))
                ++i_;
            take(path, s_.substr(start, i_ - start));
        }
    }
};

bool starts_with(const std::string& s, const char* p) { return s.compare(0, std::strlen(p), p) == 0; }
std::string lower(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}
// A value as logged: one token (spaces would split the line's key=value pairs).
std::string token(std::string v) {
    for (char& c : v)
        if (std::isspace(static_cast<unsigned char>(c)))
            c = '_';
    return v.empty() ? "\"\"" : v;
}

// An ini file's keys in the sections `keep` says (section, key) -> prefix or empty (not kept).
template <class Keep>
Settings parse_ini(const std::string& bytes, Keep keep) {
    Settings out;
    const std::string text = plain_text(bytes);
    std::string section;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        const std::string line = trim(text.substr(at, end - at));
        at = end + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        if (line[0] == '[') {
            const size_t close = line.find(']');
            section = close == std::string::npos ? line.substr(1) : line.substr(1, close - 1);
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = trim(line.substr(0, eq));
        while (!key.empty() && (key[0] == '+' || key[0] == '-' || key[0] == '.' || key[0] == '!'))
            key.erase(0, 1);
        const std::string prefix = keep(section, key);
        if (!prefix.empty())
            out[prefix + key] = token(trim(line.substr(eq + 1)));
    }
    return out;
}

bool read_file(const std::wstring& path, std::string& out) {
    out.clear();
    if (path.empty())
        return false;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
        return false;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0 && out.size() < (8u << 20))
        out.append(buf, n);
    std::fclose(f);
    return true;
}

uint64_t stamp_of(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a))
        return 0;
    const uint64_t t = (static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
    return t * 31 + a.nFileSizeLow + 1;
}

std::mutex recentMutex;
std::deque<std::string> recent;

}  // namespace

Settings parse_menu_settings(const std::string& bytes) {
    Settings out;
    const std::string text = plain_text(bytes);
    Json(text, [&](const std::string& path, const std::string& v) {
        if (starts_with(path, "graphicOptions.") || starts_with(path, "customGraphicOptions.") || path == "texCap" ||
            path == "texDDS" || path == "texMips" || path == "skipIntroSequence")
            out["menu." + path] = token(v);
    });
    return out;
}

Settings parse_vr_settings(const std::string& bytes) {
    Settings out;
    const std::string text = plain_text(bytes);
    Json(text, [&](const std::string& path, const std::string& v) {
        if (!path.empty() && path.find('.') == std::string::npos && path.find('[') == std::string::npos)
            out["vr." + path] = token(v);
    });
    return out;
}

Settings parse_game_user_settings(const std::string& bytes) {
    return parse_ini(bytes, [](const std::string& section, const std::string& key) -> std::string {
        if (section == "ScalabilityGroups")
            return "gus.ScalabilityGroups.";
        if (section == "/Script/Engine.GameUserSettings") {
            const std::string k = lower(key);
            if (k.find("resolution") != std::string::npos || k.find("screen") != std::string::npos ||
                k.find("fullscreen") != std::string::npos || k.find("hdr") != std::string::npos)
                return "gus.GameUserSettings.";
        }
        return "";
    });
}

Settings parse_engine_ini(const std::string& bytes) {
    return parse_ini(bytes, [](const std::string& section, const std::string&) -> std::string {
        if (section == "SystemSettings" || section == "ConsoleVariables" || section == "ScalabilityGroups")
            return "engine." + section + ".";
        return "";
    });
}

std::vector<Change> diff(const Settings& before, const Settings& after) {
    std::vector<Change> out;
    auto a = before.begin();
    auto b = after.begin();
    while (a != before.end() || b != after.end()) {
        if (b == after.end() || (a != before.end() && a->first < b->first)) {
            out.push_back({a->first, a->second, "(none)"});
            ++a;
        } else if (a == before.end() || b->first < a->first) {
            out.push_back({b->first, "(none)", b->second});
            ++b;
        } else {
            if (a->second != b->second)
                out.push_back({a->first, a->second, b->second});
            ++a;
            ++b;
        }
    }
    return out;
}

std::string snapshot_line(const Settings& s) {
    std::string line = "acc settings: snapshot";
    for (const auto& [k, v] : s)
        line += " " + k + "=" + v;
    if (s.empty())
        line += " (no settings read)";
    return line;
}

std::string change_line(const Change& c, uint64_t frame) {
    return "acc settings: changed " + c.key + " " + c.before + " to " + c.after + " (frame " + std::to_string(frame) + ")";
}

Files default_files() {
    Files f;
    PWSTR docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) {
        const std::wstring config = std::wstring(docs) + L"\\Assetto Corsa Competizione\\Config\\";
        f.menu = config + L"menuSettings.json";
        f.vr = config + L"vrSettings.json";
    }
    CoTaskMemFree(docs);
    wchar_t local[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) > 0) {
        const std::wstring ue = std::wstring(local) + L"\\AC2\\Saved\\Config\\WindowsNoEditor\\";
        f.gameUser = ue + L"GameUserSettings.ini";
        f.engine = ue + L"Engine.ini";
    }
    return f;
}

Settings read_all(const Files& f, std::string* missing) {
    Settings out;
    std::string bytes;
    const struct {
        const std::wstring* path;
        const char* name;
        Settings (*parse)(const std::string&);
    } files[] = {{&f.menu, "menuSettings.json", parse_menu_settings},
                 {&f.vr, "vrSettings.json", parse_vr_settings},
                 {&f.gameUser, "GameUserSettings.ini", parse_game_user_settings},
                 {&f.engine, "Engine.ini", parse_engine_ini}};
    for (const auto& x : files) {
        if (read_file(*x.path, bytes)) {
            const Settings s = x.parse(bytes);
            out.insert(s.begin(), s.end());
        } else if (missing) {
            *missing += (missing->empty() ? "" : ", ") + std::string(x.name);
        }
    }
    return out;
}

void Watch::start(const Files& files) {
    files_ = files;
    const std::wstring* paths[4] = {&files_.menu, &files_.vr, &files_.gameUser, &files_.engine};
    for (int i = 0; i < 4; ++i)
        stamps_[i] = stamp_of(*paths[i]);
    std::string missing;
    settings_ = read_all(files_, &missing);
    started_ = true;
    log(snapshot_line(settings_));
    if (!missing.empty())
        log("acc settings: not read: " + missing);
}

bool Watch::poll(uint64_t frame, double nowMs, std::vector<Change>* changesOut) {
    if (!started_ || nowMs - lastPollMs_ < 1000)
        return false;
    lastPollMs_ = nowMs;
    const std::wstring* paths[4] = {&files_.menu, &files_.vr, &files_.gameUser, &files_.engine};
    bool any = false;
    for (int i = 0; i < 4; ++i) {
        const uint64_t s = stamp_of(*paths[i]);
        if (s != stamps_[i]) {
            stamps_[i] = s;
            any = true;
        }
    }
    if (!any)
        return false;
    const Settings now = read_all(files_);
    const std::vector<Change> changes = diff(settings_, now);
    for (const Change& c : changes)
        log(change_line(c, frame));
    if (changesOut)
        changesOut->insert(changesOut->end(), changes.begin(), changes.end());
    settings_ = now;
    return !changes.empty();
}

namespace {
std::string stepTag;  // (set_step_tag: the game's thread, under api_focus.cpp's mutex)

uint64_t to_u64(const std::string& s) { return std::strtoull(s.c_str(), nullptr, 10); }
}  // namespace

void set_step_tag(const std::string& tag) { stepTag = tag; }
std::string tagged(const std::string& line) { return stepTag.empty() ? line : line + " " + stepTag; }

std::string bucket(uint64_t n) { return n == 0 ? "0" : n <= 3 ? "1-3" : "4+"; }
Field count_field(const char* name, uint64_t n) { return {name, std::to_string(n), true}; }
Field exact_field(const char* name, const std::string& value) { return {name, value, false}; }

std::string window_value(const std::string& name, bool count, const std::vector<std::string>& values, std::string* flap) {
    if (flap)
        flap->clear();
    if (values.empty())
        return "-";
    if (count) {
        std::vector<uint64_t> n;
        n.reserve(values.size());
        for (const std::string& v : values)
            n.push_back(to_u64(v));
        std::sort(n.begin(), n.end());
        const uint64_t med = n[(n.size() - 1) / 2], lo = n.front(), hi = n.back();
        return lo == hi ? std::to_string(med) : std::to_string(med) + "(" + std::to_string(lo) + "-" + std::to_string(hi) + ")";
    }
    std::map<std::string, size_t> seen;
    size_t transitions = 0;
    for (size_t i = 0; i < values.size(); ++i) {
        ++seen[values[i]];
        if (i && values[i] != values[i - 1])
            ++transitions;
    }
    std::string a, b;
    size_t na = 0, nb = 0;
    for (const auto& [v, c] : seen)
        if (c > na) {
            b = a;
            nb = na;
            a = v;
            na = c;
        } else if (c > nb) {
            b = v;
            nb = c;
        }
    // Flapping: back and forth, not one lasting change: 4 changes or more, at least one in 20 frames, and the second
    // value in a twentieth of the frames or more.
    const size_t n = values.size();
    if (nb && transitions >= 4 && transitions * 20 >= n && nb * 20 >= n) {
        if (flap) {
            char t[160];
            std::snprintf(t, sizeof(t), " x%zu (%s %zu frames, %s %zu frames of %zu)", transitions, a.c_str(), na, b.c_str(),
                          nb, n);
            *flap = name + " " + a + "/" + b + t;
        }
        return a + "/" + b;
    }
    return a;
}

bool window_differs(bool count, const std::string& before, const std::string& after) {
    if (!count)
        return before != after;
    const uint64_t a = to_u64(before), b = to_u64(after);  // (the medians: "87(70-104)" reads 87)
    if (bucket(a) != bucket(b))
        return true;
    const uint64_t d = a > b ? a - b : b - a, m = std::max(a, b);
    return d > 2 && d * 5 > m;  // more than 2 and more than 20%
}

WindowLedger::Result WindowLedger::frame(uint64_t frameNo, double nowMs, bool hasBase, const std::vector<Field>& fields) {
    Result r;
    latest_ = fields;
    if (!started_) {
        started_ = true;
        windowStartMs_ = nowMs;
        windowFirst_ = frameNo;
    }
    if (hasBase && !firstLogged_) {
        firstLogged_ = true;
        log(tagged(ledger_line(frameNo, frameNo, fields)));
        ++lines_;
        r.first = true;
    }
    baseInWindow_ = baseInWindow_ || hasBase;
    // The columns by name (a field missing from a frame is left out of its window; a new one joins).
    for (const Field& f : fields) {
        auto c = std::find_if(columns_.begin(), columns_.end(), [&](const Column& x) { return x.name == f.name; });
        if (c == columns_.end()) {
            columns_.push_back({f.name, f.count, {}});
            c = columns_.end() - 1;
        }
        c->values.push_back(f.value);
    }
    if (nowMs - windowStartMs_ < kWindowMs)
        return r;
    // The window closes at this frame and the next opens at its time: every kWindowMs of frames holds a tick.
    const double seconds = (nowMs - windowStartMs_) / 1000;
    size_t n = 0;
    for (const Column& c : columns_)
        n = std::max(n, c.values.size());
    std::vector<Field> now;
    std::vector<std::string> flaps;
    for (const Column& c : columns_) {
        std::string flap;
        now.push_back({c.name, window_value(c.name, c.count, c.values, &flap), c.count});
        if (!flap.empty())
            flaps.push_back(flap);
    }
    char head[160];
    std::snprintf(head, sizeof(head), "acc pipeline: tick frames %llu-%llu (%zu frames, %.1f s)%s",
                  static_cast<unsigned long long>(windowFirst_), static_cast<unsigned long long>(frameNo), n, seconds,
                  baseInWindow_ ? "" : " (no base pass)");
    std::string line = head;
    for (const Field& x : now)
        line += " " + x.name + "=" + x.value;
    log(tagged(line));
    ++lines_;
    ++ticks_;
    r.tick = true;
    r.baseInWindow = baseInWindow_;
    for (const std::string& f : flaps) {
        log(tagged("acc pipeline: flapping " + f));
        ++lines_;
    }
    if (!windowed_.empty()) {
        const std::string was = ledger_diff_line(windowed_, now);
        if (was.find("(nothing)") == std::string::npos) {
            for (const Field& a : now) {
                const auto b = std::find_if(windowed_.begin(), windowed_.end(), [&](const Field& x) { return x.name == a.name; });
                if (b == windowed_.end() || window_differs(a.count, b->value, a.value))
                    r.changedFields.push_back(a.name);
            }
            log(tagged(was));
            ++lines_;
            ++changes_;
            r.changed = true;
        }
    }
    windowed_ = std::move(now);
    for (Column& c : columns_)
        c.values.clear();
    windowStartMs_ = nowMs;
    windowFirst_ = frameNo + 1;
    baseInWindow_ = false;
    return r;
}

std::string ledger_line(uint64_t frameNo, uint64_t since, const std::vector<Field>& f) {
    std::string line = "acc pipeline: frame " + std::to_string(frameNo) + " (since frame " + std::to_string(since) + ")";
    for (const Field& x : f)
        line += " " + x.name + "=" + x.value;
    return line;
}

std::string ledger_diff_line(const std::vector<Field>& before, const std::vector<Field>& after) {
    std::string line = "acc pipeline: was, now:";
    bool any = false;
    for (const Field& a : after) {
        const auto b = std::find_if(before.begin(), before.end(), [&](const Field& x) { return x.name == a.name; });
        const std::string old = b == before.end() ? "(none)" : b->value;
        if (b == before.end() || window_differs(a.count, old, a.value)) {
            line += " " + a.name + " " + old + " -> " + a.value + ";";
            any = true;
        }
    }
    if (!any)
        line += " (nothing)";
    return line;
}

void Refusals::add(const std::string& recogniser, bool claimed, const char* firstFailedTest) {
    Tally& t = by_[recogniser];
    if (claimed)
        ++t.claimed;
    else
        ++t.refused[firstFailedTest && *firstFailedTest ? firstFailedTest : "(no test named)"];
}

namespace {
template <class Map>
std::vector<std::pair<uint64_t, std::string>> by_count(const Map& m) {
    std::vector<std::pair<uint64_t, std::string>> r;
    for (const auto& [k, n] : m)
        r.emplace_back(n, k);
    std::sort(r.begin(), r.end(), [](const auto& a, const auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
    return r;
}
}  // namespace

std::vector<std::string> Refusals::lines() const {
    std::vector<std::string> out;
    for (const auto& [name, t] : by_) {
        const auto r = by_count(t.refused);
        std::string l = "acc pipeline: refusals " + name + ": claimed x" + std::to_string(t.claimed);
        for (size_t i = 0; i < r.size(); ++i)
            l += (i ? ", " : "; ") + r[i].second + " x" + std::to_string(r[i].first);
        out.push_back(l);
    }
    return out;
}

void ToneClaims::claim(const std::string& site, int eye, const std::string& desc, int rectMatched) {
    if (eye < 0 || eye > 1)
        return;
    Site& s = sites_[site];
    ++s.claims[eye];
    ++s.thisFrame[eye];
    ++s.descs["eye" + std::to_string(eye) + " " + desc + (rectMatched < 0 ? "" : rectMatched ? " rect yes" : " rect no")];
}

void ToneClaims::frame_end() {
    for (auto& [name, s] : sites_)
        for (int e = 0; e < 2; ++e) {
            if (s.thisFrame[e])
                ++s.frames[e];
            if (s.thisFrame[e] > 1)
                ++s.doubles;
            s.thisFrame[e] = 0;
        }
}

std::vector<std::string> ToneClaims::lines() const {
    std::vector<std::string> out;
    for (const auto& [name, s] : sites_) {
        char t[220];
        std::snprintf(t, sizeof(t),
                      "acc pipeline: tone claims %s: eye0 %llu in %llu frames, eye1 %llu in %llu frames, double claims %llu",
                      name.c_str(), static_cast<unsigned long long>(s.claims[0]), static_cast<unsigned long long>(s.frames[0]),
                      static_cast<unsigned long long>(s.claims[1]), static_cast<unsigned long long>(s.frames[1]),
                      static_cast<unsigned long long>(s.doubles));
        std::string l = t;
        const auto d = by_count(s.descs);
        for (size_t i = 0; i < d.size() && i < 6; ++i)
            l += (i ? ", " : "; ") + d[i].second + " x" + std::to_string(d[i].first);
        if (d.size() > 6)
            l += ", +" + std::to_string(d.size() - 6) + " more";
        out.push_back(l);
    }
    return out;
}

void ToneClaims::clear() { sites_.clear(); }

uint64_t ToneClaims::double_claims() const {
    uint64_t n = 0;
    for (const auto& [name, s] : sites_)
        n += s.doubles;
    return n;
}

std::string self_check_line(unsigned ledgerLines, unsigned captures, uint64_t checks, std::string* notice) {
    std::string why;
    if (!ledgerLines)
        why += "no ledger line";
    if (!captures)
        why += std::string(why.empty() ? "" : ", ") + "no capture written";
    if (!checks)
        why += std::string(why.empty() ? "" : ", ") + "no recogniser asked";
    char t[200];
    std::snprintf(t, sizeof(t), "%u ledger lines, %u captures, %llu near-miss checks evaluated", ledgerLines, captures,
                  static_cast<unsigned long long>(checks));
    if (notice)
        *notice = why.empty() ? std::string(t) : why;
    return why.empty() ? std::string("acc pipeline: self-check OK: ") + t
                       : "acc pipeline: self-check FAILED: " + why + " (" + t + ")";
}

// ---- The test run's launches ----------------------------------------------------------------------------------------
LaunchPlan launch_of(const Settings& s) {
    const auto get = [&](const char* k) {
        const auto it = s.find(k);
        return it == s.end() ? std::string() : lower(it->second);
    };
    const std::string dlss = get("menu.graphicOptions.dLSSEnable"), fsr = get("menu.graphicOptions.aMDFSREnable"),
                      taa = get("menu.graphicOptions.isAATemporal"), skip = get("menu.skipIntroSequence");
    LaunchPlan p;
    if (dlss.empty()) {
        p.mismatch = "ACC's settings not read";
        p.number = 1;
    } else if (dlss == "true") {
        p.number = 1;
        if (fsr == "true")
            p.mismatch = "DLSS and FSR both on";
    } else {
        p.number = fsr == "true" ? 3 : 2;
        if (p.number == 2 && taa == "true")
            p.mismatch = "AA is TAA, not FXAA";
    }
    if (p.mismatch.empty() && skip != "true")
        p.mismatch = "not started from a numbered launch file (the intro not skipped)";
    p.condition = p.number == 1 ? "DLSS on" : p.number == 2 ? "DLSS off, FXAA" : "DLSS off, FSR";
    p.stepsFile = p.number == 1 ? "acc-settings-steps.txt" : p.number == 2 ? "acc-settings-steps-launch2.txt" : "acc-settings-steps-launch3.txt";
    p.doneText = p.number < 3 ? "Quit ACC and run file " + std::to_string(p.number + 1) : "Run 9 - Restore my ACC settings";
    return p;
}

// ---- The guided step script ----------------------------------------------------------------------------------------
std::vector<Step> parse_steps(const std::string& bytes, std::string* errors) {
    std::vector<Step> out;
    const std::string text = plain_text(bytes);
    size_t at = 0;
    int lineNo = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        const std::string line = trim(text.substr(at, end - at));
        at = end + 1;
        ++lineNo;
        if (line.empty() || line[0] == '#')
            continue;
        std::vector<std::string> parts;
        size_t from = 0;
        while (true) {
            const size_t bar = line.find('|', from);
            parts.push_back(trim(line.substr(from, bar == std::string::npos ? std::string::npos : bar - from)));
            if (bar == std::string::npos)
                break;
            from = bar + 1;
        }
        Step s;
        // a leading number: the wait for the change, seconds
        if (!parts.empty() && !parts[0].empty() && std::isdigit(static_cast<unsigned char>(parts[0][0]))) {
            char* stop = nullptr;
            const unsigned long w = std::strtoul(parts[0].c_str(), &stop, 10);
            if (!stop || *stop || w < 4 || w > 600) {
                if (errors)
                    *errors += (errors->empty() ? "" : "; ") + std::string("line ") + std::to_string(lineNo) + " (a wait of 4-600 s)";
                continue;
            }
            s.waitSeconds = static_cast<unsigned>(w);
            parts.erase(parts.begin());
        }
        if (parts.size() < 2 || parts[0].empty() || parts[1].empty()) {
            if (errors)
                *errors += (errors->empty() ? "" : "; ") + std::string("line ") + std::to_string(lineNo) +
                           " (want: title | instruction [| norestore] [| nochange])";
            continue;
        }
        s.title = parts[0];
        s.instruction = parts[1];
        bool bad = false;
        for (size_t i = 2; i < parts.size(); ++i) {
            const std::string f = lower(parts[i]);
            if (f == "norestore")
                s.restore = false;
            else if (f == "nochange")
                s.change = false;
            else
                bad = true;
        }
        if (bad) {
            if (errors)
                *errors += (errors->empty() ? "" : "; ") + std::string("line ") + std::to_string(lineNo) + " (flags: norestore, nochange)";
            continue;
        }
        out.push_back(std::move(s));
    }
    return out;
}

void StepScript::load(std::vector<Step> steps) {
    *this = StepScript{};
    steps_ = std::move(steps);
}

void StepScript::on_track(double nowMs) {
    if (armed_ || steps_.empty())
        return;
    armed_ = true;
    phase_ = Phase::kIdle;
    since_ = nowMs;
}

void StepScript::begin(int k, double nowMs, std::vector<Event>& out) {
    step_ = k;
    since_ = nowMs;
    out.push_back({Kind::kBegin, k});
    if (at(k).change) {
        phase_ = Phase::kWaitChange;
    } else {
        halves(nowMs, out);
    }
}

void StepScript::halves(double nowMs, std::vector<Event>& out) {
    (void)out;
    phase_ = Phase::kOn;
    since_ = nowMs;
    captured_ = false;
}

std::vector<StepScript::Event> StepScript::tick(double nowMs, bool changeSeen, bool key) {
    std::vector<Event> out;
    if (!armed_ || done_)
        return out;
    // (a stall can pass several phases: each moves on from where the last ended, by the clock)
    for (int guard = 0; guard < 64; ++guard) {
        const double in = nowMs - since_;
        const Phase before = phase_;
        switch (phase_) {
            case Phase::kIdle:  // (since_: on_track's time)
                out.push_back({Kind::kIntro, 0});
                phase_ = Phase::kIntro;
                break;
            case Phase::kIntro:
                if (in >= kIntroMs)
                    begin(1, since_ + kIntroMs, out);
                break;
            case Phase::kWaitChange: {
                const How how = changeSeen ? How::kSeen : key ? How::kKey : in >= at(step_).waitSeconds * 1000.0 ? How::kTimeout : How::kNone;
                if (how != How::kNone) {
                    out.push_back({Kind::kChanged, step_, how});
                    halves(how == How::kTimeout ? since_ + at(step_).waitSeconds * 1000.0 : nowMs, out);
                    changeSeen = key = false;
                }
                break;
            }
            case Phase::kOn:
                if (!captured_ && in >= kCaptureAtMs) {
                    out.push_back({Kind::kCaptureOn, step_});
                    captured_ = true;
                }
                if (in >= kHalfMs) {
                    out.push_back({Kind::kHalf, step_});
                    phase_ = Phase::kOff;
                    since_ += kHalfMs;
                    captured_ = false;
                }
                break;
            case Phase::kOff:
                if (!captured_ && in >= kCaptureAtMs) {
                    out.push_back({Kind::kCaptureOff, step_});
                    captured_ = true;
                }
                if (in >= kHalfMs) {
                    const double end = since_ + kHalfMs;
                    if (at(step_).restore) {
                        out.push_back({Kind::kRestore, step_});
                        phase_ = Phase::kWaitPutBack;
                        since_ = end;
                        changeSeen = key = false;  // (a change seen before the card isn't the put-back)
                    } else if (step_ < count()) {
                        begin(step_ + 1, end, out);
                    } else {
                        out.push_back({Kind::kDone, count()});
                        phase_ = Phase::kDone;
                        done_ = true;
                    }
                }
                break;
            case Phase::kWaitPutBack: {
                const How how = changeSeen ? How::kSeen : key ? How::kKey : in >= kPutBackWaitMs ? How::kTimeout : How::kNone;
                if (how != How::kNone) {
                    out.push_back({Kind::kPutBack, step_, how});
                    const double end = how == How::kTimeout ? since_ + kPutBackWaitMs : nowMs;
                    changeSeen = key = false;
                    if (step_ < count()) {
                        begin(step_ + 1, end, out);
                    } else {
                        out.push_back({Kind::kDone, count()});
                        phase_ = Phase::kDone;
                        done_ = true;
                    }
                }
                break;
            }
            case Phase::kDone:
                break;
        }
        if (phase_ == before)
            break;
    }
    return out;
}

std::string StepScript::tag() const { return done_ ? "step=done" : "step=" + std::to_string(step_); }

const char* step_how(StepScript::How h) {
    return h == StepScript::How::kSeen ? "the trace saw it" : h == StepScript::How::kKey ? "Ctrl+Alt+N" : h == StepScript::How::kTimeout ? "its wait passed" : "";
}
std::string step_begin_line(int k, int n, const std::string& title, uint64_t frame) {
    return "acc step: " + std::to_string(k) + "/" + std::to_string(n) + " begin " + title + " (frame " + std::to_string(frame) + ")";
}
std::string step_changed_line(int k, int n, StepScript::How how, uint64_t frame) {
    return "acc step: " + std::to_string(k) + "/" + std::to_string(n) + " changed (" + step_how(how) + ") (frame " +
           std::to_string(frame) + ")";
}
std::string step_restore_line(int k, int n, uint64_t frame) {
    return "acc step: " + std::to_string(k) + "/" + std::to_string(n) + " restore (frame " + std::to_string(frame) + ")";
}
std::string step_put_back_line(int k, int n, StepScript::How how, uint64_t frame) {
    return "acc step: " + std::to_string(k) + "/" + std::to_string(n) + " put back (" + step_how(how) + ") (frame " +
           std::to_string(frame) + ")";
}
std::string step_done_line(int n, uint64_t frame) {
    return "acc step: done, " + std::to_string(n) + " steps (frame " + std::to_string(frame) + ")";
}

bool NearMisses::wanted(int epoch, const std::string& recogniser, const std::string& test, const std::string& got) {
    if (epoch != epoch_) {
        epoch_ = epoch;
        seen_.clear();
    }
    int& n = seen_[recogniser + "|" + test + "|" + got];
    if (n >= kPerKey)
        return false;
    ++n;
    ++total_;
    return true;
}

bool NearMisses::allowed(int epoch, const std::string& recogniser, const std::string& test, const std::string& got) const {
    if (epoch != epoch_)
        return true;
    const auto it = seen_.find(recogniser + "|" + test + "|" + got);
    return it == seen_.end() || it->second < kPerKey;
}

std::string near_miss_line(const std::string& recogniser, const std::string& test, const std::string& wanted,
                           const std::string& got, const std::string& pass) {
    return "acc pipeline: unclaimed pass " + recogniser + ": " + test + " failed, wanted " + wanted + " got " + got + "; " +
           pass;
}

void Captures::arm(uint64_t frameNo) {
    if (std::find(at_.begin(), at_.end(), frameNo) == at_.end())
        at_.push_back(frameNo);
}
bool Captures::due(uint64_t frameNo) const { return std::find(at_.begin(), at_.end(), frameNo) != at_.end(); }
void Captures::done(uint64_t frameNo) {
    at_.erase(std::remove_if(at_.begin(), at_.end(), [&](uint64_t f) { return f <= frameNo; }), at_.end());
}
bool Captures::any_from(uint64_t frameNo) const {
    return std::any_of(at_.begin(), at_.end(), [&](uint64_t f) { return f >= frameNo; });
}

bool CaptureLimit::allow(uint64_t frameNo, double nowMs) {
    if (any_ && nowMs - lastMs_ < kMinGapMs) {
        ++dropped_;
        return false;
    }
    any_ = true;
    lastMs_ = nowMs;
    lastFrame_ = frameNo;
    return true;
}

std::string capture_dropped_line(uint64_t frameNo, uint64_t lastFrame, double sinceMs) {
    char t[200];
    std::snprintf(t, sizeof(t), "acc pipeline: capture frame %llu dropped: at most one per %.0f s, the last at frame %llu "
                  "%.1f s ago", static_cast<unsigned long long>(frameNo), CaptureLimit::kMinGapMs / 1000,
                  static_cast<unsigned long long>(lastFrame), sinceMs / 1000);
    return t;
}

void AutoAb::start(unsigned seconds, double nowMs) {
    seconds_ = seconds;
    flips_ = 0;
    on_ = true;
    nextMs_ = nowMs + seconds * 1000.0;
}

int AutoAb::tick(double nowMs) {
    if (!seconds_ || nowMs < nextMs_)
        return 0;
    on_ = !on_;
    ++flips_;
    nextMs_ += seconds_ * 1000.0;
    if (nextMs_ <= nowMs)
        nextMs_ = nowMs + seconds_ * 1000.0;
    return on_ ? 1 : -1;
}

std::string ab_line(bool on, uint64_t frameNo, unsigned seconds, unsigned flip) {
    return std::string("acc pipeline: fixes ") + (on ? "ON" : "OFF") + " (frame " + std::to_string(frameNo) + "); A/B every " +
           std::to_string(seconds) + " s, flip " + std::to_string(flip);
}

std::string settings_notice_lines(const std::vector<Change>& changes) {
    std::string s;
    const size_t shown = std::min<size_t>(changes.size(), 4);
    for (size_t i = 0; i < shown; ++i)
        s += (i ? "\n" : "") + changes[i].key + " = " + changes[i].after;
    if (changes.size() > shown)
        s += "\n+" + std::to_string(changes.size() - shown) + " more";
    return s;
}

std::string record_header(uint64_t frameNo, const Settings& s, const std::vector<Field>& ledger,
                          const std::vector<std::pair<std::string, std::string>>& context) {
    std::string h = "# acc pass record (acc_settings_trace): every draw and dispatch of the frame from its first two-eye "
                    "draw; pass lines as games/acc/pass_classify.h writes them\n";
    h += "frame=" + std::to_string(frameNo) + "\n";
    for (const auto& [k, v] : s)
        h += "setting " + k + "=" + v + "\n";
    std::string l = "ledger";
    for (const Field& f : ledger)
        l += " " + f.name + "=" + f.value;
    h += l + "\n";
    std::string c = "context";
    for (const auto& [k, v] : context)
        c += " " + k + "=" + v;
    h += c + "\n";
    return h;
}

void log(const std::string& line) {
    simqvfr::log_line(line.c_str());
    std::lock_guard guard(recentMutex);
    recent.push_back(line);
    while (recent.size() > 2000)
        recent.pop_front();
}

std::vector<std::string> recent_lines() {
    std::lock_guard guard(recentMutex);
    return {recent.begin(), recent.end()};
}

void clear_recent_lines() {
    std::lock_guard guard(recentMutex);
    recent.clear();
}

}  // namespace acc::settings_trace
