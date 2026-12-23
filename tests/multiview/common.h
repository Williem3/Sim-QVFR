// Offline check of the D3D12 multi-view service (engine/d3d12_multiview.h), gate F1a of the four-view stereo route:
//  - its pure parts: which textures get the room slice, the focus size within the room, the remap constants against
//    an independent projection, the four viewports, a pipeline stream's deep copy;
//  - the root signature append (budget and space refusals) and the twin shaders' disk cache;
//  - the service end to end on WARP: its hooks on, a stereo pipeline's twin made by its worker, an eye-atlas render
//    target and depth made with a second slice (GetDesc still one), one stereo draw recorded as a game would: slice 0
//    holds the eyes as drawn, slice 1 the two focus views where the remap puts them, their pixel shader seeing its
//    eye's pixels. Control: the same draw in a one-viewport pass leaves slice 1 empty, and the check fails as it must.
//
//   sim_qvfr_tests d3d12_multiview_test [--pairs <a shader_dump run's logs\shaders folder> <its session log>]
//
// What every file of the test reads first (tests/multiview/): the headers the one file included, and the namespace
// its file-local code now lives in (mv12test). The checks are in the files beside this one; main.cpp runs them.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "engine/d3d12_focus_cull_logic.h"
#include "engine/d3d12_gpu_profile.h"
#include "engine/d3d12_multiview.h"
#include "engine/d3d12_multiview_framegen_logic.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "engine/dlss_math.h"
#include "games/ace/live_constants.h"
#include "probe/live_dlss.h"
#include "engine/dxil_rewrite.h"
#include "engine/shader_dump.h"
#include "engine/fsr_upscale.h"
#include "engine/ghost_probe_logic.h"
#include "log.h"
#include "quad/focus_images.h"
#include "quad/focus_turn.h"
#include "test_util.h"

extern "C" size_t simqvfr_slot_OMSetBlendFactor(void);  // (src/probe/d3d12_vtable_index.c)

using Microsoft::WRL::ComPtr;
#pragma comment(lib, "d3dcompiler.lib")
namespace mv = simqvfr::mv12;
namespace dxil = simqvfr::dxil;
namespace prof = simqvfr::mv12::prof;

// What was one anonymous namespace in one file: found from the file scope as before.
namespace mv12test {}
using namespace mv12test;
