// What other files use from api_focus.cpp.
#pragma once

#include "engine/multiview/common.h"

namespace simqvfr::mv12 {

int focus_copy(ID3D12GraphicsCommandList* l, const FocusSource& src, int eye, ID3D12Resource* ours,
               D3D12_RESOURCE_STATES oursState);
int hand_back_as(ID3D12GraphicsCommandList* list, ID3D12Resource* gameOutput, int eye, ID3D12Resource* ours,
                 D3D12_RESOURCE_STATES oursState, int32_t known);

}  // namespace simqvfr::mv12
