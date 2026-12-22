// What other files use from api_debug.cpp.
#pragma once

#include "engine/multiview/common.h"

namespace simqvfr::mv12 {

bool focus_source(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, FocusSource& out);
extern SRWLOCK copyStageLock;
extern std::unordered_map<ID3D12Resource*, std::pair<ComPtr<ID3D12Resource>, D3D12_RESOURCE_DESC>> copyStages;

}  // namespace simqvfr::mv12
