// What other files use from dlss_root_logic.cpp.
#pragma once

#include "multiview/common.h"

namespace mv12test {

void dlss_logic_checks();
std::vector<uint8_t> serialize(const D3D12_ROOT_SIGNATURE_DESC& d);
void focus_quality_logic_checks();
void root_checks();

}  // namespace mv12test
