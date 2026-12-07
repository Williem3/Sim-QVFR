// The game's graphics settings at a launch (game_settings_snapshot.h).
#include "game_settings_snapshot.h"

#include <cstring>
#include <filesystem>
#include <utility>
#include <vector>

#include <windows.h>
#include <shlobj.h>

#include "../text.h"
#include "lmu_game_settings.h"
#include "scs_game_config.h"

namespace simqvfr::launcher {

namespace {

namespace lmu = lmu_settings;

// LMU settings the In-game settings page doesn't edit but that change what a frame costs or looks like: the render
// scale and upscaler, the VR FOV scale (QVFR refuses frames at anything but 100%), rain and particle flow, mirror size
// and placement, frame pacing, VR projection and IPD.
constexpr const char* kLmuConfigExtras[] = {"RenderScale", "UpscaleMethod", "UpscaleSharpness", "ShaderLevel",
                                            "VSyncMode",   "VRFOVScaling",  "VRUIScale"};
constexpr const char* kLmuPlayerExtras[] = {
    "Max Framerate",        "Render Once Per VSync",  "Delay Video Swap",     "Synchronize Frame",
    "MIP Mapping",          "Texture Streaming",      "Rain FX Quality",      "Raindrop Flow",
    "Rainspray Flow",       "Smoke Flow",             "Spark Flow",           "Tire Emitter Flow",
    "Engine Emitter Flow",  "Heat FX Fade Speed",     "Moving Rearview",      "Rearview Width",
    "Rearview Height",      "Rearview_Front_Clip",    "Rearview Onboard",     "Rearview Independent",
    "Rearview Swingman",    "Replay Extra Visible Vehicles", "VR Projection Mode", "VR IPD Scale",
    "Dynamic Vertex Buffers", "Full Tire Shader",     "UI autonomous render thread", "Low Detail UI",
    "Showroom Background Rendering", "Real Road System", "Partial Cockpit View", "Steering Wheel",
    "Head Physics"};

// The summary's settings (Def keys or extras), in its order.
constexpr const char* kLmuSummary[] = {"EPostProcessingSettings", "MSAA",           "UseFXAA",
                                       "RenderScale",             "UpscaleMethod",  "VRFOVScaling",
                                       "Track Detail",            "Player Detail",  "Opponent Detail",
                                       "Texture Detail",          "Shadows",        "Environment Reflections",
                                       "Road Reflections",        "Screen Space Ambient Occlusion",
                                       "Max Visible Vehicles",    "Rearview Driving", "Auto Detail Framerate"};

const lmu::Def* lmu_def(const char* key) {
    for (const lmu::Def& d : lmu::defs())
        if (std::strcmp(d.key, key) == 0)
            return &d;
    return nullptr;
}

// A value's name on the page ("High", "On"), English; empty when the page doesn't know it.
std::wstring value_name(const lmu::Def& d, const std::string& value) {
    if (d.kind == lmu::Kind::Toggle) {
        bool known = false;
        const bool on = lmu::toggle_on(value, known);
        return known ? (on ? L"On" : L"Off") : L"";
    }
    if (d.kind == lmu::Kind::Stepper)
        return std::wstring(value.begin(), value.end());  // a number: shown as it is
    const int i = lmu::option_index(d, value);
    return i < 0 ? L"" : d.options[i].name;
}

struct Line {
    const char* key;
    bool present;
    std::string value;
};

std::string section(const char* title, bool ok, lmu::File file, const std::string& text, const std::vector<const char*>& keys,
                    std::vector<Line>& lines) {
    std::string out = std::string("[") + title + "]\n";
    if (!ok)
        return out + "; could not read the file\n";
    for (const char* key : keys) {
        std::string v;
        const bool there = lmu::read_value(file, text, key, v);
        lines.push_back({key, there, v});
        out += std::string(key) + "=" + v;
        if (!there) {
            out += " ; not in the file";
        } else if (const lmu::Def* d = lmu_def(key)) {
            const std::wstring name = value_name(*d, v);
            out += " ; " + narrow(d->label) + ": " + (name.empty() ? "other" : narrow(name));
        }
        out += "\n";
    }
    return out;
}

// A summary setting's short text: "Post Effects High", "Render scale 1.000".
std::string summary_item(const Line& l) {
    if (const lmu::Def* d = lmu_def(l.key)) {
        const std::wstring name = value_name(*d, l.value);
        return narrow(d->label) + " " + (name.empty() ? l.value : narrow(name));
    }
    if (std::strcmp(l.key, "RenderScale") == 0)
        return "Render scale " + l.value;
    if (std::strcmp(l.key, "UpscaleMethod") == 0)
        return "Upscaler " + l.value;
    if (std::strcmp(l.key, "VRFOVScaling") == 0)
        return "VR FOV scale " + l.value;
    return std::string(l.key) + " " + l.value;
}


// ---- Assetto Corsa Competizione: menuSettings.json ----

std::size_t json_ws(const std::string& t, std::size_t i) {
    while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n'))
        ++i;
    return i;
}

// The end of the JSON value at `i` (one past it); npos when it doesn't end.
std::size_t json_skip(const std::string& t, std::size_t i) {
    if (i >= t.size())
        return std::string::npos;
    if (t[i] == '"') {
        for (++i; i < t.size(); ++i) {
            if (t[i] == '\\')
                ++i;
            else if (t[i] == '"')
                return i + 1;
        }
        return std::string::npos;
    }
    if (t[i] == '{' || t[i] == '[') {
        int depth = 0;
        for (; i < t.size(); ++i) {
            const char c = t[i];
            if (c == '"') {
                const std::size_t e = json_skip(t, i);
                if (e == std::string::npos)
                    return e;
                i = e - 1;
            } else if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                if (--depth == 0)
                    return i + 1;
            }
        }
        return std::string::npos;
    }
    while (i < t.size() && t[i] != ',' && t[i] != '}' && t[i] != ']' && t[i] != ' ' && t[i] != '\r' && t[i] != '\n' &&
           t[i] != '\t')
        ++i;
    return i;
}

// Each member of the object at `open` ('{'): f(name, valueBegin, valueEnd). False: not a whole object.
template <class F>
bool json_members(const std::string& t, std::size_t open, F&& f) {
    if (open >= t.size() || t[open] != '{')
        return false;
    std::size_t i = json_ws(t, open + 1);
    while (i < t.size() && t[i] != '}') {
        if (t[i] != '"')
            return false;
        const std::size_t ke = json_skip(t, i);
        if (ke == std::string::npos)
            return false;
        const std::string name = t.substr(i + 1, ke - i - 2);
        std::size_t v = json_ws(t, ke);
        if (v >= t.size() || t[v] != ':')
            return false;
        v = json_ws(t, v + 1);
        const std::size_t ve = json_skip(t, v);
        if (ve == std::string::npos)
            return false;
        f(name, v, ve);
        i = json_ws(t, ve);
        if (i < t.size() && t[i] == ',')
            i = json_ws(t, i + 1);
    }
    return i < t.size();
}

// `prefix`<key>=<value> lines of the object at `open`, nested objects' keys joined by '.' (arrays left out).
void json_flatten(const std::string& t, std::size_t open, const std::string& prefix, std::string& out,
                  std::vector<std::pair<std::string, std::string>>& values) {
    json_members(t, open, [&](const std::string& name, std::size_t b, std::size_t e) {
        if (t[b] == '{') {
            json_flatten(t, b, prefix + name + ".", out, values);
        } else if (t[b] != '[' && name != "lastLoadedPresetName") {  // a preset's name is the player's own text
            std::string v = t.substr(b, e - b);
            if (v.size() >= 2 && v.front() == '"')
                v = v.substr(1, v.size() - 2);
            out += prefix + name + "=" + v + "\n";
            values.emplace_back(prefix + name, v);
        }
    });
}

// UTF-16LE (its BOM) to UTF-8 for the ASCII the settings hold; a UTF-8 BOM dropped.
std::string json_utf8(const std::string& bytes) {
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE) {
        std::string out;
        for (std::size_t i = 2; i + 1 < bytes.size(); i += 2)
            out += bytes[i + 1] == 0 ? bytes[i] : '?';
        return out;
    }
    return bytes.compare(0, 3, "\xEF\xBB\xBF") == 0 ? bytes.substr(3) : bytes;
}

// ---- rFactor 2: LMU's layouts, its own keys ----

constexpr const char* kRf2Config[] = {"VideoResW", "VideoResH", "VideoRefreshRate", "VrMirror", "EPostProcessingSettings",
                                      "MSAA",      "VSyncMode", "UseFXAA",          "ShaderLevel"};
constexpr const char* kRf2Player[] = {
    "Track Detail",         "Player Detail",          "Opponent Detail",       "Texture Detail",
    "Texture Filter",       "Texture Sharpening",     "Compressed Textures",   "MIP Mapping",
    "Shadows",              "Shadow Blur",            "Soft Particles",        "Special FX",
    "Road Reflections",     "Environment Reflections", "Motion blur",          "Rain FX Quality",
    "Transparency AA",      "Max Visible Vehicles",   "Extra Visible Vehicles", "Max Headlights",
    "Max Framerate",        "Auto Detail Framerate",  "Synchronize Frame",     "Render Once Per VSync",
    "Delay Video Swap",     "VR Enable Hidden Area Mask", "VR IPD Scale",      "VR Projection Mode"};
constexpr const char* kRf2Summary[] = {"EPostProcessingSettings", "MSAA", "UseFXAA", "Track Detail", "Shadows",
                                       "Max Visible Vehicles"};

std::string plain_section(const char* title, bool ok, lmu::File file, const std::string& text,
                          const std::vector<const char*>& keys, std::vector<Line>& lines) {
    std::string out = std::string("[") + title + "]\n";
    if (!ok)
        return out + "; could not read the file\n";
    for (const char* key : keys) {
        std::string v;
        const bool there = lmu::read_value(file, text, key, v);
        lines.push_back({key, there, v});
        out += std::string(key) + "=" + v + (there ? "" : " ; not in the file") + "\n";
    }
    return out;
}
}  // namespace

std::string lmu_settings_text(bool configOk, const std::string& config, bool playerOk, const std::string& player) {
    std::vector<const char*> configKeys, playerKeys;
    for (const lmu::Def& d : lmu::defs())
        (d.file == lmu::File::Config ? configKeys : playerKeys).push_back(d.key);
    configKeys.insert(configKeys.end(), std::begin(kLmuConfigExtras), std::end(kLmuConfigExtras));
    playerKeys.insert(playerKeys.end(), std::begin(kLmuPlayerExtras), std::end(kLmuPlayerExtras));
    std::vector<Line> lines;
    const std::string body = section("Config_DX11_VR.ini", configOk, lmu::File::Config, config, configKeys, lines) +
                             section("Settings.JSON Graphic Options", playerOk, lmu::File::Player, player, playerKeys, lines);
    std::string summary;
    for (const char* key : kLmuSummary)
        for (const Line& l : lines)
            if (l.present && std::strcmp(l.key, key) == 0)
                summary += (summary.empty() ? "" : ", ") + summary_item(l);
    if (!configOk || !playerOk)
        summary += std::string(summary.empty() ? "" : "; ") +
                   (!configOk && !playerOk ? "neither file could be read"
                    : !configOk            ? "Config_DX11_VR.ini could not be read"
                                           : "Settings.JSON could not be read");
    return "; Le Mans Ultimate's graphics settings at this launch, read from its files (Sim-QVFR changed nothing in "
           "them)\n; summary: " +
           summary + "\n" + body;
}

std::string acc_settings_text(bool ok, const std::string& menuSettings) {
    std::string body, summary;
    std::vector<std::pair<std::string, std::string>> values;
    bool whole = false;
    if (ok) {
        const std::string t = json_utf8(menuSettings);
        std::string graphic, custom, top;
        whole = json_members(t, json_ws(t, 0), [&](const std::string& name, std::size_t b, std::size_t e) {
            if (name == "graphicOptions" && t[b] == '{')
                json_flatten(t, b, "graphicOptions.", graphic, values);
            else if (name == "customGraphicOptions" && t[b] == '{')
                json_flatten(t, b, "customGraphicOptions.", custom, values);
            else if (name == "texCap" || name == "texDDS" || name == "texMips" || name == "spectatorScreenMode")
                top += name + "=" + t.substr(b, e - b) + "\n";
        });
        body = "[menuSettings.json]\n" + top + graphic + custom;
    }
    if (!ok || !whole) {
        body = std::string("[menuSettings.json]\n; ") + (ok ? "not a whole JSON object: left out" : "could not read the file") + "\n";
        summary = ok ? "menuSettings.json not readable as JSON" : "menuSettings.json could not be read";
    } else {
        const auto get = [&](const char* key) {
            for (const auto& [k, v] : values)
                if (k == key)
                    return v;
            return std::string();
        };
        const auto item = [&](const char* label, const char* key) {
            const std::string v = get(key);
            if (!v.empty())
                summary += (summary.empty() ? "" : ", ") + std::string(label) + " " + v;
        };
        item("DLSS", "graphicOptions.dLSSEnable");
        item("DLSS quality", "graphicOptions.dLSSQuality");
        item("FSR", "graphicOptions.aMDFSREnable");
        item("Temporal AA", "graphicOptions.isAATemporal");
        item("Resolution", "customGraphicOptions.resolutionQuality");
        item("Pixel density", "graphicOptions.pixelDensity");
        item("Preset", "graphicOptions.gfxPreset");
    }
    return "; Assetto Corsa Competizione's graphics settings at this launch, read from its menuSettings.json (Sim-QVFR "
           "changed nothing in it)\n; summary: " +
           summary + "\n" + body;
}

std::string rf2_settings_text(bool configOk, const std::string& config, bool playerOk, const std::string& player) {
    std::vector<Line> lines;
    const std::string body =
        plain_section("Config_DX11_VR.ini", configOk, lmu::File::Config, config,
                      std::vector<const char*>(std::begin(kRf2Config), std::end(kRf2Config)), lines) +
        plain_section("player.JSON Graphic Options", playerOk, lmu::File::Player, player,
                      std::vector<const char*>(std::begin(kRf2Player), std::end(kRf2Player)), lines);
    std::string summary;
    for (const char* key : kRf2Summary)
        for (const Line& l : lines)
            if (l.present && std::strcmp(l.key, key) == 0)
                summary += (summary.empty() ? "" : ", ") + std::string(key) + " " + l.value;
    if (!configOk || !playerOk)
        summary += std::string(summary.empty() ? "" : "; ") +
                   (!configOk && !playerOk ? "neither file could be read"
                    : !configOk            ? "Config_DX11_VR.ini could not be read"
                                           : "player.JSON could not be read");
    return "; rFactor 2's graphics settings at this launch, read from its files (Sim-QVFR changed nothing in them)\n"
           "; summary: " + summary + "\n" + body;
}

std::string scs_settings_text(const char* game, bool ok, const std::string& config) {
    std::string body = "[config.cfg]\n", summary;
    if (!ok) {
        body += "; could not read the file\n";
        summary = "config.cfg could not be read";
    } else {
        std::string aa, scale;
        for (std::size_t at = 0; at < config.size();) {
            const std::size_t nl = config.find('\n', at), end = nl == std::string::npos ? config.size() : nl;
            std::string line = config.substr(at, end - at);
            at = nl == std::string::npos ? config.size() : nl + 1;
            const std::size_t first = line.find_first_not_of(" \t");
            if (first == std::string::npos || (line.compare(first, 5, "uset ") != 0 && line.compare(first, 5, "uset\t") != 0))
                continue;
            const std::size_t name = line.find_first_not_of(" \t", first + 4);
            if (name == std::string::npos || line.compare(name, 2, "r_") != 0)
                continue;
            const std::size_t nameEnd = line.find_first_of(" \t", name);
            if (nameEnd == std::string::npos)
                continue;
            const std::string key = line.substr(name, nameEnd - name);
            const std::size_t open = line.find('"', nameEnd), close = open == std::string::npos ? open : line.find('"', open + 1);
            if (close == std::string::npos)
                continue;
            const std::string value = line.substr(open + 1, close - open - 1);
            body += key + "=" + value;
            if (key == "r_aa") {
                aa = value;
                body += std::string(" ; anti-aliasing: ") + scs_aa_name(value);
            } else if (key == "r_scale_x" || key == "r_scale") {
                scale = value;
            }
            body += "\n";
        }
        summary = aa.empty() ? "anti-aliasing not in the file" : std::string("Anti-aliasing ") + scs_aa_name(aa);
        if (!scale.empty())
            summary += ", scaling " + scale;
    }
    return std::string("; ") + game + "'s graphics settings at this launch, read from its config.cfg as the launch "
           "starts (before the launcher sets r_aa to TAA for Sim-QVFR's DLSS)\n; summary: " + summary + "\n" + body;
}

std::string game_settings_text(const char* gameId, const std::wstring& exe) {
    if (gameId && (std::strcmp(gameId, "ats") == 0 || std::strcmp(gameId, "ets2") == 0)) {
        const std::wstring folder = scs_documents_folder(gameId);
        if (folder.empty())
            return "";
        std::string config;
        const bool ok = lmu::read_file(folder + L"\\config.cfg", config);
        return scs_settings_text(std::strcmp(gameId, "ats") == 0 ? "American Truck Simulator" : "Euro Truck Simulator 2",
                                 ok, config);
    }
    if (gameId && std::strcmp(gameId, "acc") == 0) {
        PWSTR docs = nullptr;
        std::wstring file;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs)
            file = std::wstring(docs) + L"\\Assetto Corsa Competizione\\Config\\menuSettings.json";
        CoTaskMemFree(docs);
        if (file.empty())
            return "";
        std::string text;
        const bool ok = lmu::read_file(file, text);
        return acc_settings_text(ok, text);
    }
    if (gameId && std::strcmp(gameId, "rf2") == 0) {
        if (exe.empty())
            return "";
        // rFactor2.exe is in Bin64: UserData is beside that folder.
        const std::filesystem::path user = std::filesystem::path(exe).parent_path().parent_path() / L"UserData";
        std::string config, player;
        const bool configOk = lmu::read_file((user / L"Config_DX11_VR.ini").wstring(), config) ||
                              lmu::read_file((user / L"Config_DX11.ini").wstring(), config);
        const bool playerOk = lmu::read_file((user / L"player" / L"player.JSON").wstring(), player);
        return rf2_settings_text(configOk, config, playerOk, player);
    }
    if (!gameId || std::strcmp(gameId, "lmu") != 0)
        return "";
    const std::wstring folder = lmu::user_folder(exe);
    if (folder.empty())
        return "";
    std::string config, player;
    const bool configOk = lmu::read_file(lmu::file_path(folder, lmu::File::Config), config);
    const bool playerOk = lmu::read_file(lmu::file_path(folder, lmu::File::Player), player);
    return lmu_settings_text(configOk, config, playerOk, player);
}

std::wstring game_settings_summary(const std::string& text) {
    constexpr char kPrefix[] = "; summary: ";
    std::size_t at = text.rfind(std::string("\n") + kPrefix);
    at = text.compare(0, sizeof(kPrefix) - 1, kPrefix) == 0 ? 0 : at == std::string::npos ? at : at + 1;
    if (at == std::string::npos)
        return L"";
    const std::size_t from = at + sizeof(kPrefix) - 1, eol = text.find_first_of("\r\n", from);
    return widen(text.substr(from, eol == std::string::npos ? std::string::npos : eol - from));
}

}  // namespace simqvfr::launcher
