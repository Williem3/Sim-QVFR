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
            path == "texDDS" || path == "texMips")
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

std::string bucket(uint64_t n) { return n == 0 ? "0" : n <= 3 ? "1-3" : "4+"; }
Field count_field(const char* name, uint64_t n) { return {name, std::to_string(n), true}; }
Field exact_field(const char* name, const std::string& value) { return {name, value, false}; }

std::string Ledger::signature(const std::vector<Field>& f) {
    std::string s;
    for (const Field& x : f) {
        uint64_t n = 0;
        if (x.count)
            n = std::strtoull(x.value.c_str(), nullptr, 10);
        s += x.name + "=" + (x.count ? bucket(n) : x.value) + ";";
    }
    return s;
}

bool Ledger::frame(uint64_t frameNo, const std::vector<Field>& fields) {
    latest_ = fields;
    const std::string sig = signature(fields);
    if (sig == loggedSig_) {
        held_ = 0;
        candidateSig_.clear();
        return false;
    }
    if (sig != candidateSig_) {
        candidateSig_ = sig;
        candidateSince_ = frameNo;
        held_ = 0;
    }
    candidate_ = fields;
    if (++held_ < kHold)
        return false;
    log(ledger_line(frameNo, candidateSince_, fields));
    if (!logged_.empty())
        log(ledger_diff_line(logged_, fields));
    logged_ = fields;
    loggedSig_ = sig;
    loggedFrame_ = frameNo;
    candidateSig_.clear();
    held_ = 0;
    ++epoch_;
    return true;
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
        const bool differs = a.count && b != before.end()
                                 ? bucket(std::strtoull(old.c_str(), nullptr, 10)) != bucket(std::strtoull(a.value.c_str(), nullptr, 10))
                                 : old != a.value;
        if (differs) {
            line += " " + a.name + " " + old + " -> " + a.value + ";";
            any = true;
        }
    }
    if (!any)
        line += " (nothing)";
    return line;
}

bool Skips::frame(uint64_t frameNo, uint64_t noView, uint64_t noTwin, uint64_t otherDepth, uint64_t eyeSkipped) {
    const std::string sig = bucket(noView) + " " + bucket(noTwin) + " " + bucket(otherDepth) + " " + bucket(eyeSkipped);
    if (sig == logged_) {
        held_ = 0;
        candidate_.clear();
        return false;
    }
    if (sig != candidate_) {
        candidate_ = sig;
        held_ = 0;
    }
    if (++held_ < Ledger::kHold)
        return false;
    logged_ = sig;
    candidate_.clear();
    held_ = 0;
    char t[200];
    std::snprintf(t, sizeof(t), "acc pipeline: skipped (frame %llu) no view %llu, no twin %llu, other depth %llu, eye "
                  "passes skipped %llu", static_cast<unsigned long long>(frameNo), static_cast<unsigned long long>(noView),
                  static_cast<unsigned long long>(noTwin), static_cast<unsigned long long>(otherDepth),
                  static_cast<unsigned long long>(eyeSkipped));
    log(t);
    return true;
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
