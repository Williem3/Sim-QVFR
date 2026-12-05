// ACC's headset notices, translatable: their English (I18N, so tools/lang_extract.py puts them in lang\*.ini) is the
// key the layer's overlay looks up when it shows a game's notice (overlay.cpp notice_game_poll: lang::tr on the title
// and each line). The mod hands them over as UTF-8 (games/game_notice.h).
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

#include "../../i18n.h"
#include "../game_notice.h"

namespace acc {

// Sim-QVFR's DLSS in four views couldn't start (periphery_dlaa.cpp four_views_failed)
inline constexpr const wchar_t* kNoticeDlssNotStarted = I18N(L"Sim-QVFR DLSS didn't start");
inline constexpr const wchar_t* kNoticeDlssNotStartedLine = I18N(L"ACC's own DLSS runs this launch; see the log");
// The self-check found the eyes below their output size (adapter.cpp check_eyes_dlaa)
inline constexpr const wchar_t* kNoticeDlaaNotRunning = I18N(L"Sim-QVFR DLAA isn't running");
inline constexpr const wchar_t* kNoticeDlaaNotRunningLine = I18N(L"ACC's own DLSS upscales the eyes; see the log");
// ACC's DLSS off in its menu with four views (adapter.cpp d3d11_session)
inline constexpr const wchar_t* kNoticeAccDlssOff = I18N(L"ACC DLSS is off");
inline constexpr const wchar_t* kNoticeAccDlssOffLine =
    I18N(L"Turn on DLSS in ACC's video settings for Sim-QVFR's DLAA and focus DLSS");

inline std::string notice_utf8(const wchar_t* text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1)
        WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}
// One of the notices above in the headset (the overlay translates it)
inline void notice(const wchar_t* title, const wchar_t* line, uint32_t ms) {
    simqvfr::games::game_notice(notice_utf8(title).c_str(), notice_utf8(line).c_str(), ms);
}

}  // namespace acc
