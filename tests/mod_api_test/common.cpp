// mod_api_test's shared objects (tests/mod_api_test/common.h): the failure count, check and the test game.

#include "common.h"

namespace mod_api_test_impl {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

// A game for the tests: live resolution on, so the defaults that read GameInfo are visible.
const GameInfo& test_game() {
    static const GameInfo g = [] {
        GameInfo i = {"testgame", L"Test Game", L"TG", L"test.exe", L"Test", L"", L"1", L"-vr"};
        i.features.liveResolution = true;
        return i;
    }();
    return g;
}

}  // namespace mod_api_test_impl
