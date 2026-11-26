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
#include "core_cards.h"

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
    // Where its issues go (a bad block: left out, the source's repository and a plain issue then).
    mod.issuesRepo = github_repo_of(mod.source);
    mod.issuesTemplate.clear();
    mod.issuesFields.clear();
    mod.issuesBlock = false;
    if (const json::Value* issues = root.find("issues"); issues && issues->type == json::Value::Type::Object) {
        mod.issuesBlock = true;
        if (const std::wstring repo = updates_repo(issues->string_at("repo")); !repo.empty())
            mod.issuesRepo = repo;
        const std::string form = issues->string_at("template");
        const bool plain = form.size() > 4 && form.size() <= 64 && form.find_first_of("/\\:?&#%") == std::string::npos &&
                           form.find("..") == std::string::npos &&
                           (form.ends_with(".yml") || form.ends_with(".yaml") || form.ends_with(".md"));
        if (plain)
            mod.issuesTemplate = form;
        if (const json::Value* fields = issues->find("fields"); fields && fields->type == json::Value::Type::Object)
            for (const auto& [ours, theirs] : fields->members)
                if (theirs.type == json::Value::Type::String && valid_mod_name(ours, false) && !theirs.text.empty() &&
                    theirs.text.size() <= 64 &&
                    theirs.text.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
                        std::string::npos && mod.issuesFields.size() < 16)
                    mod.issuesFields[ours] = theirs.text;
    }
    mod.minSimQvfr = shown(root.string_at("minSimQvfr"), 32);
    if (!mod.minSimQvfr.empty() && !known_version(mod.minSimQvfr)) {
        error = L"mod.json's minSimQvfr isn't a version (\"1.2.4\", \"1.2.4-nightly.20261126\")";
        return false;
    }
    const json::Value* patches = root.find("patchesGameCode");
    mod.patchesGameCode = patches && patches->type == json::Value::Type::Bool && patches->boolean;
    if (patches && patches->type != json::Value::Type::Bool) {
        error = L"mod.json's patchesGameCode isn't true or false";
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

namespace {

// A value of `v` for setting `s` as the ini holds it ("1"/"0", an option's value, a number on its step and in its
// range). False when it isn't one of its values.
bool canonical_value(const ModSetting& s, const json::Value& v, std::string& out) {
    switch (s.kind) {
    case ModSetting::Kind::Toggle:
        if (v.type != json::Value::Type::Bool)
            return false;
        out = v.boolean ? "1" : "0";
        return true;
    case ModSetting::Kind::Choice:
        if (v.type != json::Value::Type::String)
            return false;
        for (const ModOption& o : s.options)
            if (o.value == v.text) {
                out = o.value;
                return true;
            }
        return false;
    case ModSetting::Kind::Slider:
    case ModSetting::Kind::Number: {
        if (v.type != json::Value::Type::Number)
            return false;
        const double d = std::strtod(v.text.c_str(), nullptr);
        if (!std::isfinite(d) || d < s.min - 1e-9 || d > s.max + 1e-9)
            return false;
        out = mod_number_text(d, s);
        return true;
    }
    default: return false;
    }
}

// The toggle, choice, slider or number with key `key`, or null.
const ModSetting* value_setting(const std::vector<ModSetting>& settings, const std::string& key) {
    for (const ModSetting& t : settings)
        if (!t.key.empty() && t.key == key && t.has_value())
            return &t;
    return nullptr;
}

// A show_if / enable_if as written, resolved once every setting is read (resolve_condition).
struct RawCondition {
    const json::Value* v = nullptr;
    size_t owner = 0;
    bool show = true;
};

bool resolve_condition(const RawCondition& raw, std::vector<ModSetting>& settings, std::wstring& error) {
    ModSetting& owner = settings[raw.owner];
    ModCondition c;
    const std::wstring name = raw.show ? L"show_if" : L"enable_if";
    const std::wstring who = owner.key.empty() ? owner.label : ascii_wide(owner.key);
    const json::Value& v = *raw.v;
    const auto bad = [&](const std::wstring& why) {
        error = L"the " + name + L" of " + who + L" " + why;
        return false;
    };
    if (v.type != json::Value::Type::Object)
        return bad(L"isn't an object");
    c.key = v.string_at("key");
    const ModSetting* target = value_setting(settings, c.key);
    if (!target)
        return bad(L"names no toggle, choice, slider or number");
    if (target == &owner)
        return bad(L"names its own setting");
    int ops = 0;
    for (const char* op : {"equals", "not_equals", "in", "above", "below"}) {
        const json::Value* o = v.find(op);
        if (!o)
            continue;
        ++ops;
        const std::string n = op;
        c.op = n == "equals" || n == "in" ? ModCondition::Op::In
               : n == "not_equals"        ? ModCondition::Op::NotIn
               : n == "above"             ? ModCondition::Op::Above
                                          : ModCondition::Op::Below;
        if (n == "in") {
            if (o->type != json::Value::Type::Array || o->items.empty() || o->items.size() > 8)
                return bad(L"needs 1 to 8 values in \"in\"");
            for (const json::Value& item : o->items) {
                std::string text;
                if (!canonical_value(*target, item, text))
                    return bad(L"has a value " + ascii_wide(c.key) + L" can't have");
                c.values.push_back(text);
            }
        } else if (c.op == ModCondition::Op::Above || c.op == ModCondition::Op::Below) {
            if (!target->numeric() || o->type != json::Value::Type::Number)
                return bad(L"compares a number with a setting that isn't a slider or number");
            c.bound = std::strtod(o->text.c_str(), nullptr);
            if (!std::isfinite(c.bound))
                return bad(L"compares with something that isn't a number");
        } else {
            std::string text;
            if (!canonical_value(*target, *o, text))
                return bad(L"has a value " + ascii_wide(c.key) + L" can't have");
            c.values.push_back(text);
        }
    }
    if (ops != 1)
        return bad(L"needs one of equals, not_equals, in, above or below");
    (raw.show ? owner.showIf : owner.enableIf) = std::move(c);
    return true;
}

}  // namespace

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
        error = L"settings.json has more than " + std::to_wstring(kModSettingsMax) + L" entries";
        return false;
    }
    const auto fail = [&](const std::wstring& why) {
        error = why;
        settings.clear();
        return false;
    };
    std::vector<RawCondition> conditions;
    std::vector<std::pair<size_t, const json::Value*>> presets;  // their options' "set", read once every setting is
    int section = -1;
    for (const json::Value& v : list->items) {
        if (v.type != json::Value::Type::Object)
            return fail(L"an entry of settings.json isn't an object");
        ModSetting s;
        const std::string type = v.string_at("type");
        const json::Value* statusFlag = v.find("status");
        const bool status = type == "text" && statusFlag && statusFlag->type == json::Value::Type::Bool && statusFlag->boolean;
        const bool keyless = type == "section" || type == "image" || (type == "text" && !status);
        s.key = v.string_at("key");
        if (!(keyless && s.key.empty()) && !valid_mod_name(s.key, false))
            return fail(L"a setting's key isn't a name (a-z, 0-9 and _, up to 32)");
        if (!s.key.empty())
            for (const ModSetting& other : settings)
                if (other.key == s.key)
                    return fail(L"two settings have the key " + ascii_wide(s.key));
        s.label = shown(v.string_at("label"), 60);
        if (s.label.empty())
            s.label = ascii_wide(s.key);
        s.help = shown(v.string_at("help"), 300);
        if (type == "image" && !v.string_at("caption").empty())
            s.help = shown(v.string_at("caption"), 300);
        s.tooltip = shown(v.string_at("tooltip"), 200);
        const json::Value* def = v.find("default");
        const auto number = [&](const char* name, double& out) {
            const json::Value* n = v.find(name);
            if (!n || n->type != json::Value::Type::Number)
                return false;
            out = std::strtod(n->text.c_str(), nullptr);
            return std::isfinite(out);
        };
        if (type == "toggle") {
            s.kind = ModSetting::Kind::Toggle;
            s.def = def && def->type == json::Value::Type::Bool && def->boolean ? "1" : "0";
        } else if (type == "choice" || type == "preset") {
            s.kind = type == "choice" ? ModSetting::Kind::Choice : ModSetting::Kind::Preset;
            const json::Value* options = v.find("options");
            if (options && options->type == json::Value::Type::Array)
                for (const json::Value& o : options->items) {
                    const std::string value = o.type == json::Value::Type::Object ? o.string_at("value") : std::string();
                    if (!valid_mod_name(value, true))
                        continue;
                    std::wstring label = shown(o.string_at("label"), 24);
                    s.options.push_back({value, label.empty() ? ascii_wide(value) : label, {}});
                }
            if (s.options.size() < 2 || s.options.size() > 4)
                return fail(L"the " + ascii_wide(type) + L" " + ascii_wide(s.key) + L" needs 2 to 4 options");
            if (s.kind == ModSetting::Kind::Choice) {
                s.def = s.options.front().value;
                if (def && def->type == json::Value::Type::String)
                    for (const ModOption& o : s.options)
                        if (o.value == def->text)
                            s.def = o.value;
            } else {
                presets.emplace_back(settings.size(), options);
            }
        } else if (type == "slider" || type == "number") {
            s.kind = type == "slider" ? ModSetting::Kind::Slider : ModSetting::Kind::Number;
            const json::Value* integer = v.find("integer");
            s.integer = s.kind == ModSetting::Kind::Number && integer && integer->type == json::Value::Type::Bool &&
                        integer->boolean;
            bool ranged = number("min", s.min) && number("max", s.max);
            if (s.kind == ModSetting::Kind::Slider) {
                ranged = ranged && number("step", s.step);
                if (!ranged || !(s.min < s.max) || !(s.step > 0) || (s.max - s.min) / s.step > kModSliderSteps + 0.5)
                    return fail(L"the slider " + ascii_wide(s.key) + L" needs a min below its max and a step (at most " +
                                std::to_wstring(kModSliderSteps) + L" steps)");
            } else {
                s.step = s.integer ? 1 : 0.01;
                if (v.find("step") && !number("step", s.step))
                    ranged = false;
                const bool whole = !s.integer || (std::fabs(s.step - std::round(s.step)) < 1e-9 &&
                                                  std::fabs(s.min - std::round(s.min)) < 1e-9);
                if (!ranged || !(s.min < s.max) || !(s.step > 0) || !whole ||
                    (s.max - s.min) / s.step > static_cast<double>(kModNumberSteps) + 0.5)
                    return fail(L"the number " + ascii_wide(s.key) + L" needs a min below its max and a step above 0 " +
                                L"(a whole one, from a whole min, for an integer)");
            }
            s.unit = shown(v.string_at("unit"), 8);
            double d = s.min;
            if (def && def->type == json::Value::Type::Number)
                d = std::strtod(def->text.c_str(), nullptr);
            s.def = mod_number_text(d, s);
        } else if (type == "section") {
            s.kind = ModSetting::Kind::Section;
            s.sectionId = v.string_at("id");
            if (!s.sectionId.empty() && !valid_mod_name(s.sectionId, false))
                return fail(L"a section's id isn't a name (a-z, 0-9 and _, up to 32)");
            for (const ModSetting& other : settings)
                if (!s.sectionId.empty() && other.sectionId == s.sectionId)
                    return fail(L"two sections have the id " + ascii_wide(s.sectionId));
            const std::string tab = v.string_at("tab");
            if (tab == "picture")
                s.tab = 0;
            else if (tab == "headset")
                s.tab = 1;
            else if (tab.empty() || tab == "game")
                s.tab = 2;
            else
                return fail(L"the section " + s.label + L"'s tab isn't picture, headset or game");
            const json::Value* collapsed = v.find("collapsed");
            s.collapsed = collapsed && collapsed->type == json::Value::Type::Bool && collapsed->boolean;
            if (s.label.empty())
                return fail(L"a section has no label");
        } else if (type == "text") {
            s.kind = ModSetting::Kind::Text;
            s.status = status;
            s.text = shown(v.string_at("text"), 600);
            if (!s.status && s.text.empty())
                return fail(L"a text entry has no \"text\" (or \"status\": true and a key)");
        } else if (type == "image") {
            s.kind = ModSetting::Kind::Image;
            const std::string file = v.string_at("file");
            const bool plain = file.size() > 4 && file.size() <= 64 && file.find_first_of("\\/:") == std::string::npos &&
                               file.find("..") == std::string::npos && _stricmp(file.c_str() + file.size() - 4, ".png") == 0;
            if (!plain)
                return fail(L"an image's file isn't a file name ending .png");
            s.image = widen(file);
        } else {
            return fail(L"the setting " + ascii_wide(s.key) +
                        L" has a type other than toggle, choice, slider, number, preset, section, text or image");
        }
        if (s.kind == ModSetting::Kind::Section)
            section = static_cast<int>(settings.size());
        else
            s.section = section;
        if (const json::Value* c = v.find("show_if"))
            conditions.push_back({c, settings.size(), true});
        if (const json::Value* c = v.find("enable_if"))
            conditions.push_back({c, settings.size(), false});
        settings.push_back(std::move(s));
    }
    for (const RawCondition& c : conditions)
        if (!resolve_condition(c, settings, error)) {
            settings.clear();
            return false;
        }
    // Presets: each option's "set", every key a toggle, choice, slider or number, every value one it can have.
    for (const auto& [index, options] : presets) {
        ModSetting& p = settings[index];
        size_t o = 0;
        for (const json::Value& ov : options->items) {
            if (ov.type != json::Value::Type::Object || !valid_mod_name(ov.string_at("value"), true))
                continue;
            ModOption& option = p.options[o++];
            const json::Value* set = ov.find("set");
            if (!set || set->type != json::Value::Type::Object || set->members.empty() ||
                set->members.size() > static_cast<size_t>(kModPresetSets))
                return fail(L"the preset " + ascii_wide(p.key) + L"'s option " + ascii_wide(option.value) +
                            L" needs a \"set\" of 1 to " + std::to_wstring(kModPresetSets) + L" settings");
            for (const auto& [key, value] : set->members) {
                const ModSetting* target = value_setting(settings, key);
                std::string canonical;
                if (!target)
                    return fail(L"the preset " + ascii_wide(p.key) + L" sets " + widen(key) +
                                L", which isn't a toggle, choice, slider or number");
                if (!canonical_value(*target, value, canonical))
                    return fail(L"the preset " + ascii_wide(p.key) + L" sets " + widen(key) + L" to a value it can't have");
                option.set.emplace_back(key, canonical);
            }
        }
    }
    return true;
}

bool parse_mod_layout(const std::string& text, const std::vector<ModSetting>& settings, std::vector<ModPage>& pages,
                      std::vector<std::wstring>& notes, std::wstring& error) {
    pages.clear();
    notes.clear();
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Type::Object) {
        error = L"layout.json isn't valid JSON";
        return false;
    }
    const json::Value* list = root.find("pages");
    if (!list || list->type != json::Value::Type::Array || list->items.empty() ||
        list->items.size() > static_cast<size_t>(kModPagesMax)) {
        error = L"layout.json needs \"pages\": 1 to " + std::to_wstring(kModPagesMax) + L" tabs";
        return false;
    }
    for (const json::Value& p : list->items) {
        ModPage page;
        page.id = p.type == json::Value::Type::Object ? p.string_at("id") : std::string();
        if (!valid_mod_name(page.id, false)) {
            error = L"a tab of layout.json has no id (a-z, 0-9 and _, up to 32)";
            pages.clear();
            return false;
        }
        for (const ModPage& other : pages)
            if (other.id == page.id) {
                error = L"two tabs of layout.json have the id " + ascii_wide(page.id);
                pages.clear();
                return false;
            }
        page.label = shown(p.string_at("label"), kModPageLabel);
        if (page.label.empty()) {
            error = L"the tab " + ascii_wide(page.id) + L" has no label";
            pages.clear();
            return false;
        }
        // Its mark: a shape and a colour of the launcher's (default: one of each, by its place).
        static const char* const kIcons[] = {"square", "circle", "diamond", "ring"};
        static const char* const kColors[] = {"blue", "red", "green", "orange", "yellow"};
        static const int kDefaultIcon[] = {0, 1, 2, 3, 2}, kDefaultColor[] = {0, 1, 2, 3, 4};
        const size_t place = std::min(pages.size(), std::size(kDefaultIcon) - 1);
        page.icon = kDefaultIcon[place];
        page.color = kDefaultColor[place];
        const std::string icon = p.string_at("icon"), color = p.string_at("color");
        for (int k = 0; k < static_cast<int>(std::size(kIcons)); ++k)
            if (icon == kIcons[k])
                page.icon = k;
        for (int k = 0; k < static_cast<int>(std::size(kColors)); ++k)
            if (color == kColors[k])
                page.color = k;
        if (!icon.empty() && std::none_of(std::begin(kIcons), std::end(kIcons), [&](const char* k) { return icon == k; }))
            notes.push_back(L"the tab " + ascii_wide(page.id) + L"'s icon isn't square, circle, diamond or ring: its default");
        if (!color.empty() && std::none_of(std::begin(kColors), std::end(kColors), [&](const char* k) { return color == k; }))
            notes.push_back(L"the tab " + ascii_wide(page.id) + L"'s color isn't blue, red, green, orange or yellow: its default");
        const json::Value* cards = p.find("cards");
        if (!cards || cards->type != json::Value::Type::Array) {
            error = L"the tab " + ascii_wide(page.id) + L" has no \"cards\" list";
            pages.clear();
            return false;
        }
        for (const json::Value& c : cards->items) {
            if (page.cards.size() >= static_cast<size_t>(kModPageCards)) {
                notes.push_back(L"the tab " + ascii_wide(page.id) + L" has more than " + std::to_wstring(kModPageCards) +
                                L" cards: the rest are left out");
                break;
            }
            ModCardRef ref;
            const std::string core = c.type == json::Value::Type::Object ? c.string_at("core") : std::string();
            const std::string mod = c.type == json::Value::Type::Object ? c.string_at("mod") : std::string();
            if (core.empty() == mod.empty()) {
                notes.push_back(L"a card of the tab " + ascii_wide(page.id) + L" names neither one \"core\" nor one \"mod\" card: left out");
                continue;
            }
            ref.core = !core.empty();
            ref.id = ref.core ? core : mod;
            const std::wstring name = (ref.core ? L"core:" : L"mod:") + widen(ref.id);
            if (ref.core && !known_core_card(ref.id.c_str())) {
                notes.push_back(L"no card " + name + L" (unknown id): left out");
                continue;
            }
            bool gameTab = false;
            for (const CoreCardId& k : kCoreCards)
                gameTab |= ref.core && k.page == 2 && ref.id == k.id;
            if (gameTab) {
                notes.push_back(name + L" is on the Game tab, which stays Sim-QVFR's own: left out");
                continue;
            }
            if (!ref.core && std::none_of(settings.begin(), settings.end(), [&](const ModSetting& s) {
                    return s.kind == ModSetting::Kind::Section && s.sectionId == ref.id;
                })) {
                notes.push_back(L"no section with the id " + widen(ref.id) + L" in settings.json: " + name + L" left out");
                continue;
            }
            bool twice = false;
            for (const ModPage& other : pages)
                twice |= std::find(other.cards.begin(), other.cards.end(), ref) != other.cards.end();
            twice |= std::find(page.cards.begin(), page.cards.end(), ref) != page.cards.end();
            if (twice) {
                notes.push_back(name + L" is placed twice: the second left out");
                continue;
            }
            page.cards.push_back(ref);
        }
        pages.push_back(std::move(page));
    }
    return true;
}

std::vector<ModPage> default_layout() {
    std::vector<ModPage> pages(2);
    pages[0] = {"picture", L"Picture", 0, 0, {}};
    pages[1] = {"headset", L"Headset", 1, 1, {}};
    for (const CoreCardId& c : kCoreCards)
        if (c.page < 2)
            pages[static_cast<size_t>(c.page)].cards.push_back({true, c.id});
    return pages;
}

std::wstring github_repo_of(const std::wstring& link) {
    const std::wstring prefix = L"https://github.com/";
    if (link.size() <= prefix.size() || _wcsnicmp(link.c_str(), prefix.c_str(), prefix.size()) != 0)
        return {};
    const std::wstring rest = link.substr(prefix.size());
    const size_t a = rest.find(L'/');
    if (a == std::wstring::npos || a == 0)
        return {};
    const size_t b = rest.find(L'/', a + 1);
    std::string repo;
    for (wchar_t c : rest.substr(0, b == std::wstring::npos ? std::wstring::npos : b))
        repo += c < 0x80 ? static_cast<char>(c) : '?';
    return updates_repo(repo);  // the same rules as an "updates" repository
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
            refresh_mod_status(mod);
            if (read_file(it->path() / L"layout.json", text) &&
                !parse_mod_layout(text, mod.settings, mod.pages, mod.layoutNotes, mod.layoutError))
                mod.pages.clear();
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
    in.patchesGameCode = mod.patchesGameCode;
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

long long ModSetting::step_count() const {
    return !numeric() || !(step > 0) ? 0 : static_cast<long long>(std::floor((max - min) / step + 1e-6));
}

bool ModEntry::wants_status() const {
    return std::any_of(settings.begin(), settings.end(),
                       [](const ModSetting& s) { return s.kind == ModSetting::Kind::Text && s.status; });
}

namespace {

// The slider's (number's) value on its step and within its range.
double snapped(double value, const ModSetting& s) {
    const long long top = s.step_count();
    const double steps = std::round((value - s.min) / s.step);
    const long long n = steps <= 0 ? 0 : steps >= static_cast<double>(top) ? top : static_cast<long long>(steps);
    return std::min(s.max, s.min + static_cast<double>(n) * s.step);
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
    if (!setting.has_value())
        return {};
    wchar_t buffer[64] = {};
    GetPrivateProfileStringW(section_of(id).c_str(), ascii_wide(setting.key).c_str(), L"", buffer,
                             static_cast<DWORD>(std::size(buffer)), ini.c_str());
    const std::wstring w = buffer;
    std::string v;
    for (wchar_t c : w)
        v += c < 0x80 ? static_cast<char>(c) : '?';
    if (setting.kind == ModSetting::Kind::Toggle)
        return v == "1" || v == "0" ? v : setting.def;
    if (setting.numeric()) {
        double n = 0;
        return mod_slider_value(v, setting, n) ? mod_number_text(n, setting) : setting.def;
    }
    for (const ModOption& o : setting.options)
        if (o.value == v)
            return v;
    return setting.def;
}

bool write_mod_setting(const std::wstring& ini, const std::wstring& id, const ModSetting& setting, const std::string& value) {
    if (!setting.has_value())
        return false;
    bool known = setting.kind == ModSetting::Kind::Toggle ? (value == "1" || value == "0") : false;
    if (setting.kind == ModSetting::Kind::Choice)
        for (const ModOption& o : setting.options)
            known |= o.value == value;
    std::string text = value;
    if (setting.numeric()) {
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

ModValues mod_values(const std::wstring& ini, const std::wstring& id, const std::vector<ModSetting>& settings) {
    ModValues values;
    for (const ModSetting& s : settings)
        if (s.has_value())
            values[s.key] = mod_setting_value(ini, id, s);
    return values;
}

bool mod_condition_met(const ModCondition& c, const ModValues& values) {
    if (!c.any())
        return true;
    const auto it = values.find(c.key);
    if (it == values.end())
        return false;
    const std::string& v = it->second;
    switch (c.op) {
    case ModCondition::Op::In: return std::find(c.values.begin(), c.values.end(), v) != c.values.end();
    case ModCondition::Op::NotIn: return std::find(c.values.begin(), c.values.end(), v) == c.values.end();
    case ModCondition::Op::Above:
    case ModCondition::Op::Below: {
        char* end = nullptr;
        const double n = std::strtod(v.c_str(), &end);
        if (v.empty() || !end || *end != '\0')
            return false;
        return c.op == ModCondition::Op::Above ? n > c.bound : n < c.bound;
    }
    case ModCondition::Op::None: break;
    }
    return true;
}

bool mod_setting_shown(const std::vector<ModSetting>& settings, size_t k, const ModValues& values) {
    if (k >= settings.size())
        return false;
    const ModSetting& s = settings[k];
    if (s.section >= 0 && static_cast<size_t>(s.section) < settings.size() &&
        !mod_condition_met(settings[static_cast<size_t>(s.section)].showIf, values))
        return false;
    return mod_condition_met(s.showIf, values);
}

bool mod_setting_enabled(const std::vector<ModSetting>& settings, size_t k, const ModValues& values) {
    if (k >= settings.size())
        return false;
    const ModSetting& s = settings[k];
    if (s.section >= 0 && static_cast<size_t>(s.section) < settings.size() &&
        !mod_condition_met(settings[static_cast<size_t>(s.section)].enableIf, values))
        return false;
    return mod_condition_met(s.enableIf, values);
}

std::wstring mod_value_text(const ModSetting& s, const std::string& value) {
    switch (s.kind) {
    case ModSetting::Kind::Toggle: return value == "1" ? L"On" : L"Off";
    case ModSetting::Kind::Choice:
        for (const ModOption& o : s.options)
            if (o.value == value)
                return o.label;
        return ascii_wide(value);
    case ModSetting::Kind::Slider:
    case ModSetting::Kind::Number: return ascii_wide(value) + s.unit;
    default: return ascii_wide(value);
    }
}

std::wstring mod_condition_text(const ModCondition& c, const std::vector<ModSetting>& settings) {
    if (!c.any())
        return {};
    const ModSetting* target = value_setting(settings, c.key);
    if (!target)
        return {};
    std::wstring list;
    for (size_t i = 0; i < c.values.size(); ++i)
        list += (i == 0 ? L"" : i + 1 == c.values.size() ? L" or " : L", ") + mod_value_text(*target, c.values[i]);
    switch (c.op) {
    case ModCondition::Op::In: return target->label + L" is " + list;
    case ModCondition::Op::NotIn: return target->label + L" isn't " + list;
    case ModCondition::Op::Above:
    case ModCondition::Op::Below: {
        char text[48];
        std::snprintf(text, sizeof text, "%g", c.bound);
        return target->label + (c.op == ModCondition::Op::Above ? L" is above " : L" is below ") + ascii_wide(text) +
               target->unit;
    }
    case ModCondition::Op::None: break;
    }
    return {};
}

int mod_preset_selected(const ModSetting& preset, const ModValues& values) {
    if (preset.kind != ModSetting::Kind::Preset)
        return -1;
    for (size_t o = 0; o < preset.options.size(); ++o) {
        bool all = !preset.options[o].set.empty();
        for (const auto& [key, value] : preset.options[o].set) {
            const auto it = values.find(key);
            all &= it != values.end() && it->second == value;
        }
        if (all)
            return static_cast<int>(o);
    }
    return -1;
}

bool apply_mod_preset(const std::wstring& ini, const std::wstring& id, const std::vector<ModSetting>& settings,
                      const ModSetting& preset, size_t option) {
    if (preset.kind != ModSetting::Kind::Preset || option >= preset.options.size())
        return false;
    bool ok = true;
    for (const auto& [key, value] : preset.options[option].set) {
        const ModSetting* target = value_setting(settings, key);
        ok &= target && write_mod_setting(ini, id, *target, value);
    }
    return ok;
}

bool parse_mod_status(const std::string& text, std::map<std::string, std::wstring>& lines) {
    lines.clear();
    json::Value root;
    if (text.size() > kModStatusBytes || !json::parse(text, root) || root.type != json::Value::Type::Object)
        return false;
    const json::Value* status = root.find("status");
    if (!status || status->type != json::Value::Type::Object)
        return false;
    for (const auto& [key, value] : status->members)
        if (valid_mod_name(key, false) && value.type == json::Value::Type::String && lines.size() < 64)
            lines[key] = shown(value.text, kModStatusLine);
    return true;
}

bool refresh_mod_status(ModEntry& mod) {
    if (mod.folder.empty() || !mod.wants_status())
        return false;
    const fs::path path = fs::path(mod.folder) / L"status.json";
    WIN32_FILE_ATTRIBUTE_DATA a{};
    uint64_t stamp = 0;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) && !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        stamp = (static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
    if (stamp == mod.statusStamp)
        return false;
    mod.statusStamp = stamp;
    std::map<std::string, std::wstring> lines;
    std::string text;
    if (stamp != 0 && read_file(path, text) && text.size() <= kModStatusBytes)
        parse_mod_status(text, lines);
    if (lines == mod.status)
        return false;
    mod.status = std::move(lines);
    return true;
}

std::wstring mod_image_path(const std::wstring& folder, const std::wstring& file) {
    if (folder.empty() || file.size() <= 4 || file.size() > 64 || file.find_first_of(L"\\/:") != std::wstring::npos ||
        file.find(L"..") != std::wstring::npos || _wcsicmp(file.c_str() + file.size() - 4, L".png") != 0)
        return {};
    const fs::path path = fs::path(folder) / file;
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(path, ec)) || fs::file_size(path, ec) > kModImageBytes || ec)
        return {};
    return path.wstring();
}

}  // namespace simqvfr::launcher
