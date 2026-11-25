#include "safe_mode.h"

#include <windows.h>

namespace simqvfr::launcher {

namespace {

constexpr wchar_t kSection[] = L"safe_mode";

}  // namespace

SafeMode read_safe_mode(const std::wstring& ini, const std::wstring& game) {
    SafeMode s;
    if (game.empty())
        return s;
    s.streak = static_cast<int>(GetPrivateProfileIntW(kSection, (game + L"_streak").c_str(), 0, ini.c_str()));
    wchar_t mod[64] = {};
    GetPrivateProfileStringW(kSection, (game + L"_mod").c_str(), L"", mod, 64, ini.c_str());
    s.modId = mod;
    s.next = GetPrivateProfileIntW(kSection, (game + L"_next").c_str(), 0, ini.c_str()) != 0;
    if (s.streak < 0)
        s.streak = 0;
    return s;
}

bool write_safe_mode(const std::wstring& ini, const std::wstring& game, const SafeMode& s) {
    if (game.empty())
        return false;
    bool ok = WritePrivateProfileStringW(kSection, (game + L"_streak").c_str(), std::to_wstring(s.streak).c_str(),
                                         ini.c_str()) != 0;
    ok &= WritePrivateProfileStringW(kSection, (game + L"_mod").c_str(), s.modId.c_str(), ini.c_str()) != 0;
    ok &= WritePrivateProfileStringW(kSection, (game + L"_next").c_str(), s.next ? L"1" : L"0", ini.c_str()) != 0;
    return ok;
}

SafeMode after_launch(SafeMode s, bool crashed, bool clean, const std::wstring& communityMod) {
    if (crashed) {
        if (!communityMod.empty()) {
            if (_wcsicmp(s.modId.c_str(), communityMod.c_str()) != 0)
                s.streak = 0;  // another mod: its own count
            s.modId = communityMod;
            ++s.streak;
        }
        // a crash without a community mod loaded (a safe launch's, too) counts for nothing
    } else if (clean) {
        s = {};
    }
    return s;
}

}  // namespace simqvfr::launcher
