// Scratch logs survive between processes, including when a later process gets an earlier one's PID.
#include <windows.h>

#include "test_util.h"

namespace test_scratch {
bool use_short_timer(const char* name, bool child, bool disabled);
std::wstring reserve(const std::wstring& dir, DWORD pid);
bool prepare();
}  // namespace test_scratch

int SIM_QVFR_TEST_MAIN() {
    using test_scratch::use_short_timer;
    check(use_short_timer("ac_w0_warp_test", false, false), "timer: W0 WARP only");
    check(!use_short_timer("ac_w0_warp_test", true, false) && !use_short_timer("ac_w0_warp_test", false, true),
          "timer: child and opt-out retain default");
    check(!use_short_timer("ac_w0_warp_test_more", false, false) &&
              !use_short_timer("ac_w0_sample_scale_warp_test", false, false) &&
              !use_short_timer("framegen_paced_presenter_test", false, false),
          "timer: no prefix, variant or timing test matches");
    const auto dir = temp_path(L"");
    const auto old = test_scratch::reserve(dir, GetCurrentProcessId());
    if (old.empty()) {
        check(false, "scratch: reserve first file");
        return test_result();
    }
    {
        std::ofstream out(old, std::ios::binary);
        out << "set 11";
    }
    const auto fresh = test_scratch::reserve(dir, GetCurrentProcessId());
    std::string bytes;
    const bool isolated = !fresh.empty() && fresh != old && log_snapshot(fresh, 0, bytes, 0) && bytes.empty();
    check(isolated, "scratch: recycled PID starts empty");
    check(read_text(old) == "set 11", "scratch: original evidence stays intact");
    if (isolated) {
        check(SetEnvironmentVariableW(L"SIM_QVFR_LOG", fresh.c_str()) != 0, "scratch: pass the fresh log to a child");
        wchar_t child[32768] = {};
        check(test_scratch::prepare() && GetEnvironmentVariableW(L"SIM_QVFR_LOG", child, 32768) && child == fresh,
              "scratch: inherited log retained");
        {
            std::ofstream out(fresh, std::ios::binary);
            out << "set 1";
        }
        const size_t at = read_text(fresh).size();
        {
            std::ofstream out(fresh, std::ios::binary | std::ios::app);
            out << "\nset 2";
        }
        const auto appended = read_text(fresh);
        check(at == 5 && appended.size() >= at && appended.substr(at) == "\nset 2",
              "scratch: append from saved offset");
        {
            std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
            out << "x";
        }
        check(!log_snapshot(fresh, at, bytes, 1), "scratch: short log refused");
        check(DeleteFileW(fresh.c_str()) && !log_snapshot(fresh, 0, bytes, 1), "scratch: missing log refused");
    }
    check(DeleteFileW(old.c_str()) != 0, "scratch: remove synthetic stale evidence");
    return test_result();
}
