// The shader compiler's files missing (dxc_notice.h): the four views' focus views need dxcompiler.dll and dxil.dll
// beside Sim-QVFR to make their twins; without them the game runs with its eyes only. Said once a session in the log and
// on the headset's notice card (the overlay translates each line by its English).
#include "engine/multiview/dxc_notice.h"

#include <windows.h>

#include <atomic>

#include "engine/dxil_rewrite.h"
#include "games/game_notice.h"
#include "i18n.h"
#include "log.h"

namespace simqvfr::mv12 {
namespace impl {

namespace {

constexpr const wchar_t* kTitle = I18N(L"Focus view off: shader compiler missing");
constexpr const wchar_t* kLine1 = I18N(L"Sim-QVFR's dxcompiler.dll is missing or doesn't load.");
constexpr const wchar_t* kLine2 = I18N(L"Install Sim-QVFR again. Until then the game shows no focus view.");

std::atomic<int> said{0};

std::string utf8(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

}  // namespace

void dxc_missing(const std::string& why) {
    int none = 0;
    if (!said.compare_exchange_strong(none, 1)) return;
    logf(
        "d3d12 multiview: shader compiler missing: %s: no twins can be made, so the focus views aren't drawn (the eyes "
        "only); the headset notice asks to install Sim-QVFR again (said once a session)",
        why.c_str());
    games::game_notice(utf8(kTitle).c_str(), (utf8(kLine1) + "\n" + utf8(kLine2)).c_str(), 15000);
}
void dxc_twin_refused() {
    const dxil::DxcStatus& d = dxil::dxc_load();  // (loaded once a process: here only its answer)
    if (!d.compiler) dxc_missing(d.error);
}
int dxc_missing_count() {
    return said.load();
}

}  // namespace impl
}  // namespace simqvfr::mv12
