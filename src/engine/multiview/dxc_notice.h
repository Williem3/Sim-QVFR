// What other files use from dxc_notice.cpp: the shader compiler's files missing, said once a session.
#pragma once

#include <string>

namespace simqvfr::mv12 {
namespace impl {

// A twin (or a live eyes' twin) couldn't be made because the shader compiler didn't load (`why`: the loader's
// report, its places and errors): the headset notice and one log line, once a session.
void dxc_missing(const std::string& why);
// A twin refused (twins.cpp, live_consts.cpp): the notice when the loader has no dxcompiler.dll, whatever the
// refusal's words (the loader's own answer, not a text compared).
void dxc_twin_refused();
// (the tests) the notices given so far this process.
int dxc_missing_count();

}  // namespace impl
}  // namespace simqvfr::mv12
