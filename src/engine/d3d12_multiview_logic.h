// The D3D12 multi-view service's pure parts (d3d12_multiview.h), checked offline (tests/d3d12_multiview_test.cpp):
// which textures get a room slice, the focus views' sizes and places in that slice, the remap constants the rewritten
// shaders read (dxil_rewrite.h's rows), the four viewports of a stereo pass, and the deep copy of a pipeline stream.
#pragma once

#include "multiview/logic_views.h"
#include "multiview/logic_post.h"
#include "multiview/logic_focus_aa.h"
#include "multiview/logic_check.h"
#include "multiview/logic_doubling.h"
#include "multiview/logic_validate.h"
