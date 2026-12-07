// The live reload's key-by-key comparison (live_ini.cpp): the ini's keys as the worker last read them, against the file
// now, so a change to frame generation's keys alone re-applies frame generation alone (a headset menu step on a frame
// gen slider re-applied the focus box and the API path's sizes each time: the ace-framegen-trim1 run's hitches).
#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace simqvfr::layer {

// "section/key" (lower case) -> its value as written (trimmed), from an ini's text (ANSI or UTF-8; a UTF-16 file is
// read by its caller into this form first). Comments (; or #) and blank lines skipped; a key before any section under "".
using IniKeys = std::map<std::string, std::string>;

inline std::string ini_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return out;
}

inline std::string_view ini_trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\xEF' ||
                          s.front() == '\xBB' || s.front() == '\xBF'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

inline IniKeys ini_keys_of(std::string_view text) {
    IniKeys keys;
    std::string section;
    while (!text.empty()) {
        const size_t end = text.find('\n');
        std::string_view line = ini_trim(text.substr(0, end));
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (line.empty() || line.front() == ';' || line.front() == '#')
            continue;
        if (line.front() == '[') {
            const size_t close = line.find(']');
            section = ini_lower(ini_trim(line.substr(1, close == std::string_view::npos ? line.size() - 1 : close - 1)));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos)
            continue;
        const std::string key = section + "/" + ini_lower(ini_trim(line.substr(0, eq)));
        if (!keys.count(key))  // the first one counts, as GetPrivateProfileString reads it
            keys.emplace(key, std::string(ini_trim(line.substr(eq + 1))));
    }
    return keys;
}

// The keys whose values differ (added, removed or changed), in order.
inline std::vector<std::string> ini_changed_keys(const IniKeys& before, const IniKeys& now) {
    std::vector<std::string> changed;
    auto a = before.begin(), b = now.begin();
    while (a != before.end() || b != now.end()) {
        if (b == now.end() || (a != before.end() && a->first < b->first)) {
            changed.push_back(a->first);
            ++a;
        } else if (a == before.end() || b->first < a->first) {
            changed.push_back(b->first);
            ++b;
        } else {
            if (a->second != b->second)
                changed.push_back(a->first);
            ++a, ++b;
        }
    }
    return changed;
}

// Frame generation's own live keys: [experiment] framegen and framegen_* (framegen_live_*: nothing else reads them live).
inline bool ini_framegen_key(const std::string& key) { return key == "experiment/framegen" || key.rfind("experiment/framegen_", 0) == 0; }

inline bool ini_framegen_only(const std::vector<std::string>& changed) {
    for (const std::string& k : changed)
        if (!ini_framegen_key(k))
            return false;
    return true;
}

}  // namespace simqvfr::layer
