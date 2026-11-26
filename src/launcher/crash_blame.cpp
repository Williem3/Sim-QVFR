#include "crash_blame.h"

#include <dbghelp.h>
#include <winevt.h>

#include <cstdio>
#include <cwchar>
#include <filesystem>

#include "../lang.h"

namespace fs = std::filesystem;

namespace simqvfr::launcher {

namespace {

std::wstring wide(const std::string& s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(const std::wstring& w) {
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? static_cast<size_t>(n) : 0, '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// The lines of `text` holding `needle`, in order.
template <class Fn> void each_line_with(const std::string& text, const char* needle, Fn fn) {
    size_t at = 0;
    while ((at = text.find(needle, at)) != std::string::npos) {
        const size_t start = text.rfind('\n', at);
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(start == std::string::npos ? 0 : start + 1,
                                       end - (start == std::string::npos ? 0 : start + 1));
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!fn(line))
            return;
        at = end;
    }
}

// "<file>+0x<hex>" into a module and an offset.
void parse_place(const std::string& place, CrashFault& f) {
    const size_t plus = place.rfind("+0x");
    if (plus == std::string::npos) {
        f.module.clear();
        f.offset = strtoull(place.c_str(), nullptr, 16);
        return;
    }
    f.module = wide(place.substr(0, plus));
    f.offset = strtoull(place.c_str() + plus + 3, nullptr, 16);
}

bool read_at(HANDLE file, uint64_t at, void* out, DWORD size) {
    LARGE_INTEGER to{};
    to.QuadPart = static_cast<LONGLONG>(at);
    DWORD read = 0;
    return SetFilePointerEx(file, to, nullptr, FILE_BEGIN) && ReadFile(file, out, size, &read, nullptr) && read == size;
}

uint64_t number(const EVT_VARIANT& v) {
    switch (v.Type) {
    case EvtVarTypeString: return v.StringVal ? wcstoull(v.StringVal, nullptr, 16) : 0;
    case EvtVarTypeUInt32:
    case EvtVarTypeHexInt32: return v.UInt32Val;
    case EvtVarTypeUInt64:
    case EvtVarTypeHexInt64: return v.UInt64Val;
    case EvtVarTypeInt32: return static_cast<uint32_t>(v.Int32Val);
    default: return 0;
    }
}

std::wstring text_of(const EVT_VARIANT& v) { return v.Type == EvtVarTypeString && v.StringVal ? v.StringVal : L""; }

bool same_or_inside(const fs::path& file, const std::wstring& folder) {
    if (folder.empty())
        return false;
    const std::wstring f = fs::path(folder).lexically_normal().wstring();
    const std::wstring p = file.lexically_normal().wstring();
    return p.size() > f.size() && _wcsnicmp(p.c_str(), f.c_str(), f.size()) == 0 &&
           (p[f.size()] == L'\\' || p[f.size()] == L'/' || f.back() == L'\\');
}

const wchar_t* code_name(uint32_t code) {
    switch (code) {
    case 0xC0000005: return L"access violation";
    case 0xC0000006: return L"in-page error";
    case 0xC000001D: return L"illegal instruction";
    case 0xC0000094: return L"integer divide by zero";
    case 0xC00000FD: return L"stack overflow";
    case 0xC0000409: return L"fast fail";
    case 0xC0000374: return L"heap corruption";
    case 0xE06D7363: return L"C++ exception";
    case 0x80000003: return L"breakpoint";
    default: return nullptr;
    }
}

}  // namespace

LayerModLog read_layer_mod_log(const std::string& log) {
    LayerModLog out;
    each_line_with(log, "'s mod loaded from ", [&](const std::string& line) {
        const size_t from = line.find("'s mod loaded from ") + 19;
        const size_t colon = line.find(": ", from);
        if (colon == std::string::npos)
            return true;
        out.modPath = wide(line.substr(from, colon - from));
        const size_t paren = line.find(" (", colon + 2);
        out.trust = line.substr(colon + 2, paren == std::string::npos ? std::string::npos : paren - colon - 2);
        return true;  // the last one (one game a launch: there is one)
    });
    each_line_with(log, " left out of this launch (safe mode", [&](const std::string& line) {
        const size_t mod = line.find("'s mod ");
        const size_t end = line.find(" left out of this launch");
        if (mod != std::string::npos && end > mod + 7)
            out.safeModeMod = wide(line.substr(mod + 7, end - mod - 7));
        return false;
    });
    each_line_with(log, " faulted in ", [&](const std::string& line) {
        const size_t mod = line.find("mod: ");
        const size_t in = line.find(" faulted in ");
        const size_t ex = line.find(" (exception 0x", in);
        if (mod == std::string::npos || mod > in || ex == std::string::npos)
            return true;
        CrashFault& f = out.guard;
        f.from = CrashFault::From::Guard;
        f.modId = line.substr(mod + 5, in - mod - 5);
        f.entry = line.substr(in + 12, ex - in - 12);
        f.code = static_cast<uint32_t>(strtoul(line.c_str() + ex + 14, nullptr, 16));
        const size_t at = line.find(" at ", ex);
        if (at != std::string::npos) {
            size_t end = line.find_first_of(",)", at + 4);
            parse_place(line.substr(at + 4, end == std::string::npos ? std::string::npos : end - at - 4), f);
        }
        f.ours = line.find("Sim-QVFR's own code", ex) != std::string::npos;
        return false;  // the first: it turned the mod off
    });
    return out;
}

bool dump_fault(const std::wstring& path, CrashFault& fault) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    bool found = false;
    MINIDUMP_HEADER header{};
    if (read_at(file, 0, &header, sizeof header) && header.Signature == MINIDUMP_SIGNATURE &&
        header.NumberOfStreams > 0 && header.NumberOfStreams < 4096) {
        MINIDUMP_LOCATION_DESCRIPTOR exception{}, modules{};
        for (ULONG32 i = 0; i < header.NumberOfStreams; ++i) {
            MINIDUMP_DIRECTORY d{};
            if (!read_at(file, header.StreamDirectoryRva + static_cast<uint64_t>(i) * sizeof d, &d, sizeof d))
                break;
            if (d.StreamType == ExceptionStream)
                exception = d.Location;
            else if (d.StreamType == ModuleListStream)
                modules = d.Location;
        }
        MINIDUMP_EXCEPTION_STREAM ex{};
        if (exception.DataSize >= sizeof ex && read_at(file, exception.Rva, &ex, sizeof ex)) {
            const uint64_t address = ex.ExceptionRecord.ExceptionAddress;
            fault = {};
            fault.from = CrashFault::From::Dump;
            fault.code = ex.ExceptionRecord.ExceptionCode;
            fault.offset = address;
            found = true;
            ULONG32 count = 0;
            if (modules.DataSize >= sizeof count && read_at(file, modules.Rva, &count, sizeof count) && count < 4096) {
                for (ULONG32 i = 0; i < count; ++i) {
                    MINIDUMP_MODULE m{};
                    if (!read_at(file, modules.Rva + sizeof count + static_cast<uint64_t>(i) * sizeof m, &m, sizeof m))
                        break;
                    if (address < m.BaseOfImage || address >= m.BaseOfImage + m.SizeOfImage)
                        continue;
                    ULONG32 bytes = 0;
                    if (read_at(file, m.ModuleNameRva, &bytes, sizeof bytes) && bytes > 0 && bytes < 4096) {
                        std::wstring name(bytes / sizeof(wchar_t), L'\0');
                        if (read_at(file, m.ModuleNameRva + sizeof bytes, name.data(), bytes))
                            fault.module = name;
                    }
                    fault.offset = address - m.BaseOfImage;
                    break;
                }
            }
        }
    }
    CloseHandle(file);
    return found;
}

bool windows_fault(DWORD pid, uint64_t since, CrashFault& fault) {
    EVT_HANDLE query = EvtQuery(nullptr, L"Application",
                                L"*[System[Provider[@Name='Application Error'] and (EventID=1000)]]",
                                EvtQueryChannelPath | EvtQueryReverseDirection);
    if (!query)
        return false;
    static const wchar_t* const paths[] = {
        L"Event/System/TimeCreated/@SystemTime",       L"Event/EventData/Data[@Name='ProcessId']",
        L"Event/EventData/Data[@Name='ModulePath']",   L"Event/EventData/Data[@Name='ModuleName']",
        L"Event/EventData/Data[@Name='ExceptionCode']", L"Event/EventData/Data[@Name='FaultingOffset']"};
    EVT_HANDLE context = EvtCreateRenderContext(6, const_cast<LPCWSTR*>(paths), EvtRenderContextValues);
    bool found = false, older = false;
    std::vector<unsigned char> buffer(4096);
    for (int batch = 0; context && !found && !older && batch < 4; ++batch) {
        EVT_HANDLE events[16];
        DWORD got = 0;
        if (!EvtNext(query, 16, events, 2000, 0, &got))
            break;
        for (DWORD i = 0; i < got; ++i) {
            DWORD used = 0, count = 0;
            if (!found && !older) {
                if (!EvtRender(context, events[i], EvtRenderEventValues, static_cast<DWORD>(buffer.size()), buffer.data(),
                               &used, &count) &&
                    GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
                    buffer.resize(used);
                    EvtRender(context, events[i], EvtRenderEventValues, static_cast<DWORD>(buffer.size()), buffer.data(),
                              &used, &count);
                }
                if (count >= 6) {
                    const auto* v = reinterpret_cast<const EVT_VARIANT*>(buffer.data());
                    const uint64_t time = v[0].Type == EvtVarTypeFileTime ? v[0].FileTimeVal : 0;
                    if (time && time < since) {
                        older = true;  // newest first: the rest are older still
                    } else if (number(v[1]) == pid) {
                        fault = {};
                        fault.from = CrashFault::From::Windows;
                        fault.module = text_of(v[2]).empty() ? text_of(v[3]) : text_of(v[2]);
                        fault.code = static_cast<uint32_t>(number(v[4]));
                        fault.offset = number(v[5]);
                        found = true;
                    }
                }
            }
            EvtClose(events[i]);
        }
    }
    if (context)
        EvtClose(context);
    EvtClose(query);
    return found;
}

const BlameMod* mod_at(const std::wstring& path, const std::vector<BlameMod>& mods) {
    if (path.empty())
        return nullptr;
    const fs::path file(path);
    const BlameMod* best = nullptr;
    for (const BlameMod& m : mods)  // the deepest folder holding it (a developer folder inside another never wins wrongly)
        if (same_or_inside(file, m.folder) && (!best || m.folder.size() > best->folder.size()))
            best = &m;
    return best;
}

CrashBlame blame_fault(const CrashFault& fault, const std::vector<BlameMod>& mods) {
    CrashBlame b;
    b.fault = fault;
    if (!fault.known())
        return b;
    b.moduleName = fs::path(fault.module).filename().wstring();
    if (fault.from == CrashFault::From::Guard) {
        // The guard names the mod it turned off; the fault itself was in its DLL unless it says ours.
        for (const BlameMod& m : mods)
            if (_wcsicmp(m.id.c_str(), wide(fault.modId).c_str()) == 0)
                b.mod = m;
        if (fault.ours)
            b.owner = CrashOwner::Core;
        else if (!b.mod.id.empty())
            b.owner = b.mod.thirdParty ? CrashOwner::TheirMod : CrashOwner::OurMod;
        else
            b.owner = CrashOwner::Other;
        return b;
    }
    if (const BlameMod* m = mod_at(fault.module, mods)) {
        b.mod = *m;
        b.owner = m->thirdParty ? CrashOwner::TheirMod : CrashOwner::OurMod;
    } else if (_wcsicmp(b.moduleName.c_str(), L"sim-qvfr.dll") == 0) {
        b.owner = CrashOwner::Core;
    } else if (!b.moduleName.empty()) {
        // A record with the file name alone: a mod's DLL when one mod's folder holds that file.
        if (!fs::path(fault.module).has_parent_path())
            for (const BlameMod& candidate : mods)
                if (!candidate.folder.empty() &&
                    GetFileAttributesW((fs::path(candidate.folder) / b.moduleName).c_str()) != INVALID_FILE_ATTRIBUTES) {
                    b.mod = candidate;
                    b.owner = candidate.thirdParty ? CrashOwner::TheirMod : CrashOwner::OurMod;
                    return b;
                }
        b.owner = CrashOwner::Other;
    }
    return b;
}

std::wstring fault_text(const CrashFault& f) {
    wchar_t code[48];
    const wchar_t* name = code_name(f.code);
    swprintf_s(code, L"0x%08X%s%s%s", f.code, name ? L" (" : L"", name ? name : L"", name ? L")" : L"");
    wchar_t offset[32];
    swprintf_s(offset, L"+0x%llx", static_cast<unsigned long long>(f.offset));
    const std::wstring module = f.module.empty() ? L"an unknown module" : fs::path(f.module).filename().wstring() + offset;
    std::wstring out = std::wstring(code) + L" in " + module;
    if (f.from == CrashFault::From::Guard)
        out += L", in the mod's " + wide(f.entry) + L" (stopped: the game ran on)";
    return out;
}

std::wstring blame_text(const CrashBlame& b) {
    if (!b.fault.known())
        return L"not known (no crash dump or Windows record)";
    const std::wstring where = fault_text(b.fault);
    const auto mod = [&] {
        std::wstring m = b.mod.name.empty() ? b.mod.id : b.mod.name;
        if (!b.mod.version.empty())
            m += L" v" + b.mod.version;
        if (!b.mod.author.empty())
            m += L" by " + b.mod.author;
        m += L" (id " + b.mod.id + L")";
        return m;
    };
    switch (b.owner) {
    case CrashOwner::TheirMod:
        return where + L": the community mod " + mod() + (b.mod.developer ? L", from the developer folder" : L"") +
               (b.mod.patchesGameCode ? L", which patches game code" : L"") +
               (b.mod.source.empty() ? L"" : L"; report it at " + b.mod.source);
    case CrashOwner::OurMod:
        return where + L": Sim-QVFR's own mod " + mod() + (b.mod.patchesGameCode ? L", which patches game code" : L"");
    case CrashOwner::Core:
        return where + L": Sim-QVFR's core" +
               (b.fault.from == CrashFault::From::Guard && !b.fault.modId.empty()
                    ? L" (called by the mod " + wide(b.fault.modId) + L")"
                    : L"");
    case CrashOwner::Other: return where + L": not Sim-QVFR's or a mod's (the game, a driver or Windows)";
    default: return where;
    }
}

void save_last_crash(const std::wstring& runtimeIni, const std::wstring& game, const CrashBlame& blame, bool guarded) {
    const wchar_t* section = L"last_crash";
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t at[32];
    swprintf_s(at, L"%04u-%02u-%02u %02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);
    WritePrivateProfileStringW(section, L"game", game.c_str(), runtimeIni.c_str());
    WritePrivateProfileStringW(section, L"at", at, runtimeIni.c_str());
    WritePrivateProfileStringW(section, L"guarded", guarded ? L"1" : L"0", runtimeIni.c_str());
    WritePrivateProfileStringW(section, L"blame", blame_text(blame).c_str(), runtimeIni.c_str());
    WritePrivateProfileStringW(section, L"owner", std::to_wstring(static_cast<int>(blame.owner)).c_str(), runtimeIni.c_str());
}

bool last_crash_in_core(const std::wstring& runtimeIni, const std::wstring& game) {
    wchar_t kept[128] = {};
    GetPrivateProfileStringW(L"last_crash", L"game", L"", kept, 128, runtimeIni.c_str());
    return !game.empty() && game == kept &&
           GetPrivateProfileIntW(L"last_crash", L"owner", -1, runtimeIni.c_str()) == static_cast<int>(CrashOwner::Core);
}

std::wstring last_crash_text(const std::wstring& runtimeIni) {
    wchar_t game[128] = {}, at[32] = {}, text[1024] = {};
    GetPrivateProfileStringW(L"last_crash", L"game", L"", game, 128, runtimeIni.c_str());
    GetPrivateProfileStringW(L"last_crash", L"at", L"", at, 32, runtimeIni.c_str());
    GetPrivateProfileStringW(L"last_crash", L"blame", L"", text, 1024, runtimeIni.c_str());
    const bool guarded = GetPrivateProfileIntW(L"last_crash", L"guarded", 0, runtimeIni.c_str()) != 0;
    if (!*text)
        return L"";
    return std::wstring(game) + L", " + at + (guarded ? L" (a mod fault, stopped)" : L"") + L": " + text;
}

}  // namespace simqvfr::launcher
