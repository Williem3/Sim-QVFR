#include "mod_catalog.h"

#include "update_check.h"

#include <cstdio>
#include <cmath>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#include <windows.h>

#include "../json.h"

namespace simqvfr::launcher {

namespace fs = std::filesystem;

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring ascii_wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// A shown text: at most `max` characters, no control characters.
std::wstring shown(const std::string& s, size_t max) {
    std::wstring w = widen(s);
    w.erase(std::remove_if(w.begin(), w.end(), [](wchar_t c) { return c < 0x20; }), w.end());
    if (w.size() > max)
        w.resize(max);
    return w;
}

bool read_file(const fs::path& path, std::string& text) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || fs::file_size(path, ec) > 256 * 1024)
        return false;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream s;
    s << in.rdbuf();
    text = s.str();
    return true;
}

std::wstring section_of(const std::wstring& id) { return L"mod_" + id; }

}  // namespace

bool valid_mod_name(const std::string& name, bool dash) {
    if (name.empty() || name.size() > 32)
        return false;
    for (char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || (dash && c == '-')))
            return false;
    return true;
}

bool valid_source_link(const std::string& url) { return mod_api::valid_source_link(url); }

bool parse_mod_manifest(const std::string& text, ModEntry& mod, std::wstring& error) {
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Type::Object) {
        error = L"mod.json isn't valid JSON";
        return false;
    }
    const std::string id = root.string_at("id");
    if (!valid_mod_name(id, true)) {
        error = L"mod.json's id isn't a name a mod can have (a-z, 0-9, _ and -, up to 32)";
        return false;
    }
    if (!mod.id.empty() && _wcsicmp(mod.id.c_str(), ascii_wide(id).c_str()) != 0) {
        error = L"mod.json's id isn't its folder's name";
        return false;
    }
    mod.id = ascii_wide(id);
    const std::string dll = root.string_at("dll");
    const bool plainName = !dll.empty() && dll.size() <= 64 && dll.find_first_of("\\/:") == std::string::npos &&
                           dll.find("..") == std::string::npos && dll.size() > 4 &&
                           _stricmp(dll.c_str() + dll.size() - 4, ".dll") == 0;
    if (!plainName) {
        error = L"mod.json's dll isn't a file name ending .dll";
        return false;
    }
    mod.dll = widen(dll);
    mod.name = shown(root.string_at("name"), 60);
    if (mod.name.empty())
        mod.name = mod.id;
    mod.author = shown(root.string_at("author"), 60);
    mod.version = shown(root.string_at("version"), 24);
    // Every community mod is open source: its code public, linked here (and, later, its updates checked there).
    const std::string source = root.string_at("source");
    mod.source = valid_source_link(source) ? ascii_wide(source) : std::wstring();
    mod.license = shown(root.string_at("license"), 40);
    mod.sdk = shown(root.string_at("sdk"), 32);
    mod.minSimQvfr = shown(root.string_at("minSimQvfr"), 32);
    if (!mod.minSimQvfr.empty() && !known_version(mod.minSimQvfr)) {
        error = L"mod.json's minSimQvfr isn't a version (\"1.2.4\", \"1.2.4-nightly.20261126\")";
        return false;
    }
    mod.abi = 0;
    if (const json::Value* abi = root.find("abi"); abi && abi->type == json::Value::Type::Number &&
                                                   abi->text.size() <= 4 && abi->text.find_first_not_of("0123456789") == std::string::npos)
        mod.abi = std::atoi(abi->text.c_str());
    if (!mod_api::first_party_mod(mod.id) && (mod.source.empty() || mod.license.empty())) {
        error = mod.source.empty() ? L"mod.json has no \"source\" link (https) to the mod's source code: Sim-QVFR mods must be open source"
                                   : L"mod.json has no \"license\" for its source code";
        return false;
    }
    // Its own releases (a community mod): a bad block is left out, said in the Updates row, and the mod still loads.
    mod.updatesRepo.clear();
    mod.updatesAsset.clear();
    mod.updatesProblem.clear();
    mod.updatesPrerelease = false;
    if (const json::Value* updates = root.find("updates"); updates && !mod_api::first_party_mod(mod.id)) {
        if (updates->type != json::Value::Type::Object) {
            mod.updatesProblem = L"its mod.json's \"updates\" isn't an object";
        } else {
            const std::wstring repo = updates_repo(updates->string_at("repo"));
            const std::string asset = updates->string_at("asset");
            if (repo.empty())
                mod.updatesProblem = L"its mod.json's updates.repo isn't a GitHub repository (\"owner/name\")";
            else if (!valid_updates_asset(asset))
                mod.updatesProblem = L"its mod.json's updates.asset isn't a zip's name with one * for the version";
            else {
                mod.updatesRepo = repo;
                mod.updatesAsset = ascii_wide(asset);
                const json::Value* pre = updates->find("prerelease");
                mod.updatesPrerelease = pre && pre->boolean;
            }
        }
    }
    mod.games.clear();
    if (const json::Value* games = root.find("games"); games && games->type == json::Value::Type::Array)
        for (const json::Value& g : games->items)
            if (g.type == json::Value::Type::Object && valid_mod_name(g.string_at("id"), true))
                mod.games.push_back(ascii_wide(g.string_at("id")));
    return true;
}

std::wstring updates_repo(const std::string& textIn) {
    std::string text = textIn;
    const std::string prefix = "https://github.com/";
    if (text.size() > prefix.size() && _strnicmp(text.c_str(), prefix.c_str(), prefix.size()) == 0)
        text = text.substr(prefix.size());
    while (!text.empty() && text.back() == '/')
        text.pop_back();
    const size_t slash = text.find('/');
    if (slash == std::string::npos || slash == 0 || slash > 39 || text.size() - slash - 1 == 0 ||
        text.size() - slash - 1 > 100 || text.find('/', slash + 1) != std::string::npos || text.find("..") != std::string::npos)
        return {};
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                        (i > slash && (c == '.' || c == '_')) || i == slash;
        if (!ok)
            return {};
    }
    return ascii_wide(text);
}

bool valid_updates_asset(const std::string& p) {
    if (p.size() < 6 || p.size() > 100 || std::count(p.begin(), p.end(), '*') != 1 ||
        _stricmp(p.c_str() + p.size() - 4, ".zip") != 0 || p.find("..") != std::string::npos)
        return false;
    for (char c : p)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '.' || c == '*'))
            return false;
    return true;
}

bool parse_mod_settings(const std::string& text, std::vector<ModSetting>& settings, std::wstring& error) {
    settings.clear();
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Type::Object) {
        error = L"settings.json isn't valid JSON";
        return false;
    }
    const json::Value* list = root.find("settings");
    if (!list || list->type != json::Value::Type::Array) {
        error = L"settings.json has no \"settings\" list";
        return false;
    }
    if (list->items.size() > static_cast<size_t>(kModSettingsMax)) {
        error = L"settings.json has more than 16 settings";
        return false;
    }
    for (const json::Value& v : list->items) {
        ModSetting s;
        s.key = v.type == json::Value::Type::Object ? v.string_at("key") : std::string();
        if (!valid_mod_name(s.key, false)) {
            error = L"a setting's key isn't a name (a-z, 0-9 and _, up to 32)";
            settings.clear();
            return false;
        }
        for (const ModSetting& other : settings)
            if (other.key == s.key) {
                error = L"two settings have the key " + ascii_wide(s.key);
                settings.clear();
                return false;
            }
        s.label = shown(v.string_at("label"), 60);
        if (s.label.empty())
            s.label = ascii_wide(s.key);
        s.help = shown(v.string_at("help"), 300);
        const std::string type = v.string_at("type");
        const json::Value* def = v.find("default");
        if (type == "toggle") {
            s.kind = ModSetting::Kind::Toggle;
            s.def = def && def->type == json::Value::Type::Bool && def->boolean ? "1" : "0";
        } else if (type == "choice") {
            s.kind = ModSetting::Kind::Choice;
            const json::Value* options = v.find("options");
            if (options && options->type == json::Value::Type::Array)
                for (const json::Value& o : options->items) {
                    const std::string value = o.type == json::Value::Type::Object ? o.string_at("value") : std::string();
                    if (!valid_mod_name(value, true))
                        continue;
                    std::wstring label = shown(o.string_at("label"), 24);
                    s.options.push_back({value, label.empty() ? ascii_wide(value) : label});
                }
            if (s.options.size() < 2 || s.options.size() > 4) {
                error = L"the setting " + ascii_wide(s.key) + L" needs 2 to 4 options";
                settings.clear();
                return false;
            }
            s.def = s.options.front().value;
            if (def && def->type == json::Value::Type::String)
                for (const ModOption& o : s.options)
                    if (o.value == def->text)
                        s.def = o.value;
        } else if (type == "slider") {
            s.kind = ModSetting::Kind::Slider;
            const auto number = [&](const char* name, double& out) {
                const json::Value* n = v.find(name);
                if (!n || n->type != json::Value::Type::Number)
                    return false;
                out = std::strtod(n->text.c_str(), nullptr);
                return true;
            };
            const bool ranged = number("min", s.min) && number("max", s.max) && number("step", s.step);
            if (!ranged || !(s.min < s.max) || !(s.step > 0) || (s.max - s.min) / s.step > kModSliderSteps + 0.5) {
                error = L"the slider " + ascii_wide(s.key) + L" needs a min below its max and a step (at most " +
                        std::to_wstring(kModSliderSteps) + L" steps)";
                settings.clear();
                return false;
            }
            s.unit = shown(v.string_at("unit"), 8);
            double d = s.min;
            if (def && def->type == json::Value::Type::Number)
                d = std::strtod(def->text.c_str(), nullptr);
            s.def = mod_number_text(d, s);
        } else {
            error = L"the setting " + ascii_wide(s.key) + L" has a type other than toggle, choice or slider";
            settings.clear();
            return false;
        }
        settings.push_back(std::move(s));
    }
    return true;
}

std::vector<ModEntry> scan_mods(const std::wstring& modsFolder) {
    std::vector<ModEntry> mods;
    std::error_code ec;
    if (modsFolder.empty() || !fs::is_directory(fs::symlink_status(modsFolder, ec)))
        return mods;
    for (fs::directory_iterator it(modsFolder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        if (!it->is_directory(e) || it->is_symlink(e) ||
            (GetFileAttributesW(it->path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
            continue;
        const fs::path manifest = it->path() / L"mod.json";
        std::string text;
        if (!read_file(manifest, text))
            continue;
        ModEntry mod;
        mod.folder = it->path().wstring();
        mod.id = it->path().filename().wstring();
        if (!parse_mod_manifest(text, mod, mod.error)) {
            if (mod.name.empty())
                mod.name = mod.id;
        } else {
            mod.dllPath = (it->path() / mod.dll).wstring();
            if (read_file(it->path() / L"settings.json", text))
                parse_mod_settings(text, mod.settings, mod.settingsError);
        }
        mods.push_back(std::move(mod));
    }
    std::sort(mods.begin(), mods.end(), [](const ModEntry& a, const ModEntry& b) { return a.id < b.id; });
    if (mods.size() > static_cast<size_t>(kModsMax))
        mods.resize(static_cast<size_t>(kModsMax));
    return mods;
}

ModStatus mod_status(const ModEntry& mod, const std::wstring& ini, bool coreOfficial) {
    ModStatus st;
    if (!mod.error.empty() || mod.dllPath.empty())
        return st;
    st.facts = mod_api::read_mod_facts(mod.dllPath);
    st.approval = mod_api::read_mod_approval(ini, mod.id);
    mod_api::TrustInput in;
    in.mod = st.facts;
    in.approval = st.approval;
    in.coreOfficial = coreOfficial;
    in.firstPartyPath = !mod.developer && mod_api::first_party_mod(mod.id) &&
                        (mod_api::shipped_by_package(mod.dllPath, st.facts.sha256) ||
                         mod_api::recorded_first_party_update(ini, mod.id, st.facts.sha256));
    in.developerFolder = mod.developer;
    st.offline = mod_api::decide_mod_trust(in);
    in.onlineLaunch = true;
    st.online = mod_api::decide_mod_trust(in);
    // Third-party: neither official nor this build's own (the approval is what decides).
    mod_api::TrustInput bare = in;
    bare.approval = {};
    bare.onlineLaunch = false;
    const mod_api::ModTrust without = mod_api::decide_mod_trust(bare).trust;
    st.approvable = !st.facts.sha256.empty() && without == mod_api::ModTrust::Refused;
    return st;
}

int ModSetting::steps() const {
    return kind != Kind::Slider || !(step > 0) ? 0 : static_cast<int>(std::llround((max - min) / step));
}

namespace {

// The slider's value on its step and within its range.
double snapped(double value, const ModSetting& s) {
    const int n = std::clamp(static_cast<int>(std::llround((value - s.min) / s.step)), 0, s.steps());
    return std::min(s.max, s.min + n * s.step);
}

}  // namespace

std::string mod_number_text(double value, const ModSetting& s) {
    const double v = snapped(value, s) + 0.0;  // never "-0"
    int decimals = 0;  // the step's own decimals (0.05: 2), at most 4
    for (double st = s.step; decimals < 4 && std::fabs(st - std::round(st)) > 1e-9; st *= 10)
        ++decimals;
    char text[48];
    std::snprintf(text, sizeof text, "%.*f", decimals, v);
    std::string out = text;
    if (out[0] == '-' && out.find_first_not_of("-0.") == std::string::npos)
        out.erase(0, 1);  // a tiny negative rounded to zero
    return out;
}

bool mod_slider_value(const std::string& text, const ModSetting& s, double& value) {
    if (text.empty() || text.size() > 32)
        return false;
    char* end = nullptr;
    const double v = std::strtod(text.c_str(), &end);
    if (!end || *end != '\0' || !std::isfinite(v))
        return false;
    value = snapped(v, s);
    return true;
}

std::string mod_setting_value(const std::wstring& ini, const std::wstring& id, const ModSetting& setting) {
    wchar_t buffer[64] = {};
    GetPrivateProfileStringW(section_of(id).c_str(), ascii_wide(setting.key).c_str(), L"", buffer,
                             static_cast<DWORD>(std::size(buffer)), ini.c_str());
    const std::wstring w = buffer;
    std::string v;
    for (wchar_t c : w)
        v += c < 0x80 ? static_cast<char>(c) : '?';
    if (setting.kind == ModSetting::Kind::Toggle)
        return v == "1" || v == "0" ? v : setting.def;
    if (setting.kind == ModSetting::Kind::Slider) {
        double n = 0;
        return mod_slider_value(v, setting, n) ? mod_number_text(n, setting) : setting.def;
    }
    for (const ModOption& o : setting.options)
        if (o.value == v)
            return v;
    return setting.def;
}

bool write_mod_setting(const std::wstring& ini, const std::wstring& id, const ModSetting& setting, const std::string& value) {
    bool known = setting.kind == ModSetting::Kind::Toggle ? (value == "1" || value == "0") : false;
    for (const ModOption& o : setting.options)
        known |= o.value == value;
    std::string text = value;
    if (setting.kind == ModSetting::Kind::Slider) {
        double n = 0;
        known = mod_slider_value(value, setting, n);
        if (known)
            text = mod_number_text(n, setting);
    }
    if (!known || ini.empty())
        return false;
    return WritePrivateProfileStringW(section_of(id).c_str(), ascii_wide(setting.key).c_str(), ascii_wide(text).c_str(),
                                      ini.c_str()) != 0;
}

}  // namespace simqvfr::launcher
