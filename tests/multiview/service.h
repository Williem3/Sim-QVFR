// What other files use from service.cpp.
#pragma once

#include "multiview/common.h"

namespace mv12test {

bool service_checks();

// The test's parts: ctest runs each in a process of its own, at the same time (`--part <name>`; none: every part, in
// one process). A section of gates runs in the part of its name; a name that isn't a part fails the test (in every
// part's process that reaches it), so no gate can drop out of the parts.
bool section(const char* name);

}  // namespace mv12test
