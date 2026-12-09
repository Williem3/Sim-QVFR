#include "launch_plan.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#include <windows.h>

#include "../games/game.h"

namespace simqvfr::launcher {
namespace {

namespace fs = std::filesystem;

// The quoted tokens of one VDF line, with Steam's backslash escapes removed.
std::vector<std::string> quoted_tokens(const std::string& line) {
    std::vector<std::string> out;
    for (size_t i = 0; i < line.size();) {
        const size_t open = line.find('"', i);
        if (open == std::string::npos)
            break;
        std::string token;
        size_t j = open + 1;
        for (; j < line.size() && line[j] != '"'; ++j) {
            if (line[j] == '\\' && j + 1 < line.size())
                ++j;
            token += line[j];
        }
        out.push_back(token);
        i = j + 1;
    }
    return out;
}

// reads_own_disable's list. Only layers seen to go quiet: the rest keep the loader's own chain.
constexpr const char* kReadsOwnDisable[] = {
    "XR_APILAYER_GOFAST_overlay",  // GoFast overlays: loaded with DISABLE_GOFAST_XR_OVERLAY=1 set, it showed nothing
};

bool is_variable_name(const std::string& s) {
    if (s.empty() || !(isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_'))
        return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

// A layer name that can become a file name in the run folder and an XR_ENABLE_API_LAYERS entry: the name comes
// from another vendor's manifest (an HKCU registration is user-writable) and the launch may run elevated, so no
// separators, drive colons, "..", or the list's ',' and ';'.
bool is_safe_layer_name(const std::string& s) {
    return !s.empty() && s.find("..") == std::string::npos &&
           std::all_of(s.begin(), s.end(), [](char c) { return isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-'; });
}

// The layer object of a single-layer manifest, or null.
const json::Value* layer_of(const json::Value& manifest) {
    const json::Value* layer = manifest.find("api_layer");
    return layer && layer->type == json::Value::Type::Object ? layer : nullptr;
}

}  // namespace

std::string loader_rejects(const json::Value& manifest) {
    // The OpenXR loader's ApiLayerManifestFile::CreateIfValid, for an explicit layer. As an implicit layer a
    // rejected manifest is only skipped; named in XR_ENABLE_API_LAYERS it fails xrCreateInstance
    // (XR_ERROR_API_LAYER_NOT_PRESENT), and a game behind OpenComposite then starts flat.
    const json::Value* format = manifest.find("file_format_version");
    unsigned major = 0, minor = 0, patch = 0;
    if (!format || format->type != json::Value::Type::String ||
        sscanf_s(format->text.c_str(), "%u.%u.%u", &major, &minor, &patch) != 3 || major != 1 || minor != 0 || patch != 0)
        return "file_format_version is not \"1.0.0\"";
    const json::Value* layer = layer_of(manifest);
    if (!layer)
        return "no api_layer object";
    for (const char* field : {"name", "api_version", "library_path", "implementation_version"}) {
        const json::Value* v = layer->find(field);
        if (!v || v->type != json::Value::Type::String)
            return std::string(field) + " is missing or not a string";
    }
    const std::string api = layer->string_at("api_version");
    if (sscanf_s(api.c_str(), "%u.%u", &major, &minor) != 2 || (major == 0 && minor == 0) || major > 1)
        return "api_version \"" + api + "\" is not 1.x";
    const std::string implementation = layer->string_at("implementation_version");
    if (!std::all_of(implementation.begin(), implementation.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return "implementation_version \"" + implementation + "\" is not a whole number";
    return {};
}

bool read_file(const std::wstring& path, std::string& out, unsigned long long maxBytes) {
    std::ifstream in(fs::path(path), std::ios::binary);
    if (!in)
        return false;
    if (!maxBytes) {
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0 || static_cast<unsigned long long>(size) > maxBytes)
        return false;
    in.seekg(0, std::ios::beg);
    // One byte past its size: a file still growing (maybe past the cap) is refused rather than read cut.
    out.assign(static_cast<size_t>(size) + 1, '\0');
    in.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<size_t>(in.gcount()));
    if (out.size() > static_cast<size_t>(size)) {
        out.clear();
        return false;
    }
    return true;
}

std::wstring module_path(void* module) {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(static_cast<HMODULE>(module), path.data(), static_cast<DWORD>(path.size()));
        if (n == 0)
            return {};
        if (n < path.size()) {  // cut paths return the buffer's size
            path.resize(n);
            return path;
        }
        if (path.size() >= 32768)  // the longest path Windows has
            return {};
        path.resize(path.size() * 2);
    }
}

bool write_file(const std::wstring& path, const std::string& data) {
    std::ofstream out(fs::path(path), std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

bool explicit_copy(const json::Value& manifest, const std::wstring& manifestPath, json::Value& copy,
                   std::wstring& library) {
    const json::Value* layer = layer_of(manifest);
    if (!layer)
        return false;
    const std::string path = layer->string_at("library_path");
    if (path.empty())
        return false;
    fs::path lib(widen(path));
    if (lib.is_relative())
        lib = fs::path(manifestPath).parent_path() / lib;
    std::error_code ec;
    const fs::path absolute = fs::weakly_canonical(lib, ec);
    library = (ec ? lib.lexically_normal() : absolute).wstring();
    copy = manifest;
    json::Value* copied = copy.find("api_layer");
    copied->set_string("library_path", narrow(library));
    copied->erase("disable_environment");
    copied->erase("enable_environment");
    return true;
}

bool reads_own_disable(const std::string& name) {
    return std::any_of(std::begin(kReadsOwnDisable), std::end(kReadsOwnDisable),
                       [&](const char* n) { return _stricmp(n, name.c_str()) == 0; });
}

bool chains_below(const LayerPlan& plan, bool layerChains) {
    return !plan.below.empty() && (layerChains || std::any_of(plan.below.begin(), plan.below.end(), [](const MovedLayer& m) {
                                       return m.readsOwnDisable;
                                   }));
}

LayerPlan plan_layers(const std::vector<Registration>& registrations, const Options& options) {
    LayerPlan plan;
    const auto is_set = [&](const std::string& variable) {
        const std::wstring w = widen(variable);
        return std::any_of(options.setVariables.begin(), options.setVariables.end(),
                           [&](const std::wstring& v) { return iequals(v, w); });
    };
    const auto listed = [](const std::vector<std::string>& names, const std::string& name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };
    // A layer registered more than once: the first registration switched on in Windows, or else the first.
    struct Candidate {
        std::string name;
        std::wstring manifestPath, library, disable;
        json::Value copy;
        bool systemOn = true;
    };
    std::vector<Candidate> candidates;
    for (const Registration& r : registrations) {
        const std::string where = narrow(r.manifest);
        std::string text;
        json::Value manifest;
        if (!read_file(r.manifest, text) || !json::parse(text, manifest) || !layer_of(manifest)) {
            std::error_code ec;
            const bool tooBig = fs::file_size(fs::path(r.manifest), ec) > kMaxReadBytes && !ec;
            if (r.enabled)
                plan.notes.push_back(where + (tooBig ? ": manifest larger than 1 MB, not read, left alone"
                                                     : ": unreadable manifest, left alone"));
            continue;
        }
        const json::Value& layer = *layer_of(manifest);
        const std::string name = layer.string_at("name");
        if (name.empty()) {
            if (r.enabled)
                plan.notes.push_back(where + ": manifest without a layer name, left alone");
            continue;
        }
        if (name == kLayerName)
            continue;  // this layer's installed copy: silenced below, loaded explicitly instead
        if (!is_safe_layer_name(name)) {
            plan.notes.push_back(where + ": layer name \"" + name + "\" is not a plain name (A-Z, 0-9, _ . -), left alone");
            continue;
        }
        const auto same = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate& c) { return c.name == name; });
        if (same != candidates.end() && (same->systemOn || !r.enabled))
            continue;  // a second registration of a layer already handled (same disable variable)
        const std::string enable = layer.string_at("enable_environment");
        if (r.enabled && !enable.empty() && !is_set(enable))
            continue;  // inactive unless its enable variable is set
        Candidate c{name, r.manifest, {}, {}, {}, r.enabled};
        if (!explicit_copy(manifest, r.manifest, c.copy, c.library)) {
            if (r.enabled)
                plan.notes.push_back(name + ": no library_path, left alone");
            continue;
        }
        std::error_code ec;
        if (!fs::exists(c.library, ec)) {
            if (r.enabled)
                plan.notes.push_back(name + ": library " + narrow(c.library) + " missing (the loader skips it too)");
            continue;
        }
        if (const std::string why = loader_rejects(c.copy); !why.empty()) {
            if (r.enabled)
                plan.notes.push_back(name + ": the OpenXR loader rejects its manifest (" + why +
                                     "), left out: listed by name it would stop the game's VR (" + where + ")");
            continue;
        }
        const std::string disable = layer.string_at("disable_environment");
        // Switched off in Windows it needs no silencing, so even a layer without a disable variable can be
        // loaded below this one. Switched on without one, the loader keeps it above.
        if (r.enabled && !is_variable_name(disable)) {
            plan.notes.push_back(name + ": has no disable_environment, so it stays ABOVE the Sim-QVFR layer (" + where + ")");
            plan.above.push_back(name);
            if (same != candidates.end())
                candidates.erase(same);
            continue;
        }
        if (r.enabled)
            c.disable = widen(disable);
        if (same != candidates.end())
            *same = std::move(c);  // the switched-on registration replaces a switched-off one, in its place
        else
            candidates.push_back(std::move(c));
    }
    // The profile's order: listed layers first, in its order; the rest after them in registry order.
    const auto rank = [&](const Candidate& c) {
        const auto it = std::find(options.order.begin(), options.order.end(), c.name);
        return it == options.order.end() ? options.order.size() : static_cast<size_t>(it - options.order.begin());
    };
    std::stable_sort(candidates.begin(), candidates.end(), [&](const Candidate& a, const Candidate& b) { return rank(a) < rank(b); });
    for (Candidate& c : candidates) {
        PlannedLayer p{c.name, c.manifestPath, c.systemOn, c.systemOn, {}};
        if (listed(options.offLayers, c.name))
            p.on = false;
        else if (listed(options.onLayers, c.name))
            p.on = true;
        for (const ForcedLayer& f : options.forced)
            if (f.name == c.name) {
                p.on = f.on;
                p.lock = f.why;
            }
        if (p.on)
            plan.below.push_back(
                MovedLayer{c.name, c.library, c.disable, !c.disable.empty() && reads_own_disable(c.name), std::move(c.copy)});
        else if (c.systemOn)
            plan.off.emplace_back(c.name, c.disable);
        plan.layers.push_back(std::move(p));
    }
    return plan;
}

bool write_run_folder(const std::wstring& folder, const std::wstring& layerManifest, const std::wstring& layerLibrary,
                      const LayerPlan& plan, std::wstring& error) {
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (ec) {
        error = L"cannot create " + folder;
        return false;
    }
    std::string text;
    json::Value ours;
    if (!read_file(layerManifest, text) || !json::parse(text, ours) || !layer_of(ours) ||
        layer_of(ours)->string_at("name") != kLayerName) {
        error = L"the layer manifest " + layerManifest + L" is missing or not the Sim-QVFR layer's";
        return false;
    }
    json::Value* layer = ours.find("api_layer");
    layer->set_string("library_path", narrow(layerLibrary));
    layer->erase("disable_environment");  // that variable silences an installed copy for this launch
    layer->erase("enable_environment");
    if (!write_file((fs::path(folder) / (std::string(kLayerName) + ".json")).wstring(), json::dump(ours))) {
        error = L"cannot write the layer manifest in " + folder;
        return false;
    }
    // Each copy lands in the run folder itself, whatever the plan holds (plan_layers already refuses odd names).
    const fs::path run = (fs::path(folder) / L"x").lexically_normal().parent_path();  // no trailing separator
    for (const MovedLayer& m : plan.below) {
        const fs::path file = (run / widen(m.name + ".json")).lexically_normal();
        if (!is_safe_layer_name(m.name) || _wcsicmp(file.parent_path().c_str(), run.c_str()) != 0) {
            error = L"the layer name " + widen(m.name) + L" is not a plain file name; nothing of it was written";
            return false;
        }
        if (!write_file(file.wstring(), json::dump(m.manifest))) {
            error = L"cannot write " + widen(m.name) + L".json in " + folder;
            return false;
        }
    }
    return true;
}

std::vector<std::pair<std::wstring, std::wstring>> launch_variables(const LayerPlan& plan, const std::wstring& runFolder,
                                                                    const std::wstring& ini, const std::wstring& log,
                                                                    const std::wstring& runtimeInfo,
                                                                    const std::wstring& settings, bool layerChains) {
    std::wstring below;  // listed nearest the game first
    for (const MovedLayer& m : plan.below)
        below += (below.empty() ? L"" : L";") + widen(m.name);
    // Chained by the Sim-QVFR layer (layer_chain.h) when the game's loader can't take a list, or a layer below reads
    // its own disable variable: the layer clears that variable while it loads them, once the loader has passed over
    // the installed copies it silences.
    const bool chained = chains_below(plan, layerChains);
    const std::wstring enabled = widen(kLayerName) + (chained || below.empty() ? L"" : L";" + below);
    std::vector<std::pair<std::wstring, std::wstring>> v = {
        {L"XR_API_LAYER_PATH", runFolder},
        {L"XR_ENABLE_API_LAYERS", enabled},
        {L"DISABLE_" + widen(kLayerName), L"1"},  // an installed copy of this layer
        {L"SIM_QVFR_INI", ini},
        {L"SIM_QVFR_LOG", log},
        {L"SIM_QVFR_RUNTIME_INFO", runtimeInfo},
        {L"SteamAppId", games::launcher_game().steamAppId},
        {L"SteamGameId", games::launcher_game().steamAppId},
    };
    if (!settings.empty())
        v.emplace_back(L"SIM_QVFR_SETTINGS", settings);
    if (chained)
        v.emplace_back(L"SIM_QVFR_CHAIN", below);
    std::wstring unsilence;
    for (const MovedLayer& m : plan.below)
        if (m.readsOwnDisable && !m.disableVar.empty())
            unsilence += (unsilence.empty() ? L"" : L";") + m.disableVar;
    if (chained && !unsilence.empty())
        v.emplace_back(L"SIM_QVFR_UNSILENCE", unsilence);
    for (const MovedLayer& m : plan.below)
        if (!m.disableVar.empty())
            v.emplace_back(m.disableVar, L"1");
    for (const auto& [name, variable] : plan.off)
        v.emplace_back(variable, L"1");
    return v;
}

std::wstring environment_block(const std::vector<std::wstring>& current,
                               const std::vector<std::pair<std::wstring, std::wstring>>& set) {
    std::vector<std::pair<std::wstring, std::wstring>> vars;
    for (const std::wstring& entry : current) {
        const size_t eq = entry.find(L'=', 1);  // entries like "=C:=C:\x" start with '='
        if (eq == std::wstring::npos)
            continue;
        std::wstring name = entry.substr(0, eq);
        if (_wcsnicmp(name.c_str(), L"SIM_QVFR_", 9) == 0)
            continue;
        vars.emplace_back(std::move(name), entry.substr(eq + 1));
    }
    for (const auto& [name, value] : set) {
        const auto it = std::find_if(vars.begin(), vars.end(), [&](const auto& p) { return iequals(p.first, name); });
        if (it != vars.end())
            it->second = value;
        else
            vars.emplace_back(name, value);
    }
    std::sort(vars.begin(), vars.end(), [](const auto& a, const auto& b) { return _wcsicmp(a.first.c_str(), b.first.c_str()) < 0; });
    std::wstring block;
    for (const auto& [name, value] : vars) {
        block += name + L"=" + value;
        block += L'\0';
    }
    block += L'\0';
    return block;
}

std::vector<std::wstring> steam_libraries(const std::string& vdf) {
    std::vector<std::wstring> out;
    std::istringstream lines(vdf);
    std::string line;
    while (std::getline(lines, line)) {
        // "path"		"D:\\SteamLibrary"
        const std::vector<std::string> quoted = quoted_tokens(line);
        if (quoted.size() == 2 && _stricmp(quoted[0].c_str(), "path") == 0 && !quoted[1].empty())
            out.push_back(widen(quoted[1]));
    }
    return out;
}

std::vector<std::wstring> steam_libraries_for_app(const std::string& vdf, const std::wstring& appId) {
    const std::string id = narrow(appId);
    if (id.empty())
        return {};
    std::vector<std::wstring> out;
    std::istringstream lines(vdf);
    std::string line;
    std::wstring library;
    int depth = 0;
    int appsDepth = 0;
    bool pendingApps = false;
    bool matched = false;
    while (std::getline(lines, line)) {
        const std::vector<std::string> quoted = quoted_tokens(line);
        // Collect a whole library object before deciding: VDF objects are unordered, so "apps" can precede
        // "path", and nothing after a library's closing brace belongs to it.
        if (depth == 2 && quoted.size() == 2 && _stricmp(quoted[0].c_str(), "path") == 0 && !quoted[1].empty())
            library = widen(quoted[1]);
        if (depth == 2 && quoted.size() == 1 && _stricmp(quoted[0].c_str(), "apps") == 0)
            pendingApps = true;
        // An installed game is listed by its app id in its library's "apps" object. Reading that list costs no
        // filesystem access, so a library on an empty card reader is never touched for a game Steam says isn't there.
        if (appsDepth > 0 && depth == appsDepth && quoted.size() >= 2 && _stricmp(quoted[0].c_str(), id.c_str()) == 0)
            matched = true;
        bool inQuote = false, escaped = false;
        for (const char c : line) {
            if (escaped) {
                escaped = false;
            } else if (inQuote && c == '\\') {
                escaped = true;
            } else if (c == '"') {
                inQuote = !inQuote;
            } else if (!inQuote) {
                if (c == '{') {
                    ++depth;
                    if (pendingApps) {
                        appsDepth = depth;
                        pendingApps = false;
                    }
                } else if (c == '}' && depth > 0) {
                    --depth;
                    if (appsDepth > 0 && depth < appsDepth)
                        appsDepth = 0;  // the apps object closed
                    if (depth <= 1) {  // the library object closed
                        if (matched && !library.empty() && std::find(out.begin(), out.end(), library) == out.end())
                            out.push_back(library);
                        library.clear();
                        matched = appsDepth = 0;
                        pendingApps = false;
                    }
                }
            }
        }
    }
    return out;
}

std::vector<std::wstring> game_search_libraries(const std::wstring& steamPath, const std::string* vdf,
                                                const std::wstring& appId) {
    const std::wstring own = fs::path(steamPath).make_preferred().wstring();
    if (!vdf)
        return {own};
    if (appId.empty()) {
        std::vector<std::wstring> all = {own};
        for (const std::wstring& library : steam_libraries(*vdf))
            all.push_back(library);
        return all;
    }
    std::vector<std::wstring> listed = steam_libraries_for_app(*vdf, appId);
    if (listed.empty())
        listed.push_back(own);
    return listed;
}

}  // namespace simqvfr::launcher
