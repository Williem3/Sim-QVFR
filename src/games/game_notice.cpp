#include "game_notice.h"

#include <windows.h>

#include <cstring>
#include <mutex>

namespace simqvfr::games {

namespace {

std::mutex mutex;
GameNotice latest;

std::wstring wide(const char* s, size_t n) {
    if (!s || !n)
        return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0);
    std::wstring w(static_cast<size_t>(len > 0 ? len : 0), L'\0');
    if (len > 0)
        MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), w.data(), len);
    return w;
}

}  // namespace

void game_notice(const char* titleUtf8, const char* linesUtf8, uint32_t ms) {
    GameNotice n;
    n.title = wide(titleUtf8, titleUtf8 ? std::strlen(titleUtf8) : 0);
    if (n.title.empty())
        return;
    if (linesUtf8) {
        const char* at = linesUtf8;
        while (*at) {
            const char* end = std::strchr(at, '\n');
            const size_t len = end ? static_cast<size_t>(end - at) : std::strlen(at);
            n.lines.push_back(wide(at, len));
            at += len + (end ? 1 : 0);
        }
    }
    n.ms = ms;
    std::lock_guard guard(mutex);
    n.sequence = latest.sequence + 1;
    latest = std::move(n);
}

bool game_notice_take(unsigned& seen, GameNotice& out) {
    std::lock_guard guard(mutex);
    if (latest.sequence == 0 || latest.sequence == seen)
        return false;
    seen = latest.sequence;
    out = latest;
    return true;
}

}  // namespace simqvfr::games
