cmake_minimum_required(VERSION 3.24)
project(sim_qvfr LANGUAGES C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "sim_qvfr is x64-only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# A CPU profiler's test build (accprof1, never a release): full debug information (/Zi, the same optimised code) and
# a PDB beside every DLL, so a sampling capture (WPR/xperf) names our functions, the anonymous-namespace ones too.
option(SIM_QVFR_PROFILE_SYMBOLS "Full debug information and a PDB for every DLL (a profiler's test build)" OFF)
if(SIM_QVFR_PROFILE_SYMBOLS)
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/Zi>)
endif()
# The build uses Ninja (build.ps1, CONTRIBUTING.md), which runs about one job per logical processor across the
# whole build. A Visual Studio generator still works, and gets the same cap here (MSBuild's multi-tool task, enforced
# across projects); /MP per project, which this replaced, started up to one compiler per file per project at once and
# ran the machine out of memory.
set(CMAKE_VS_GLOBALS "UseMultiToolTask=true" "EnforceProcessCountAcrossBuilds=true")
# The standard and Windows headers most sources include, precompiled once per big target (sim_qvfr_core, sim_qvfr_layer,
# the launcher's two, the game mods): a clean build takes about a fifth less. A source that sets macros before its own
# includes skips it.
set(SIM_QVFR_PCH <algorithm> <atomic> <cmath> <cstdint> <cstdio> <cstring> <filesystem> <map> <mutex> <string> <vector>
  <windows.h>)

# The release this code is headed for: the About pane names it, and package.ps1 uses it when -Version is left out.
set(SIM_QVFR_RELEASE "2.0.6")
set(SIM_QVFR_VERSION "dev" CACHE STRING "Version shown by the launcher (package.ps1 sets it)")
# The release channel: stable, or nightly (package.ps1 -Nightly). Since 2.0.0 it names the package only: a stable
# launcher's update check looks only at sim-qvfr-*.zip packages, a nightly one only at sqvfr-nightly-*.zip. Every build
# has the same features (the games as mods, the game picker and More games, going back to the previous release,
# developer mode): the mod line became the release with 2.0.0, and the nightly is no longer kept up beside it.
set(SIM_QVFR_CHANNEL "stable" CACHE STRING "Release channel: stable or nightly (package.ps1 -Nightly sets nightly)")
set_property(CACHE SIM_QVFR_CHANNEL PROPERTY STRINGS stable nightly)
if(NOT SIM_QVFR_CHANNEL MATCHES "^(stable|nightly)$")
  message(FATAL_ERROR "SIM_QVFR_CHANNEL must be stable or nightly, not '${SIM_QVFR_CHANNEL}'")
endif()
# The games (docs/architecture/mod-manager-plan.md): each is only its own mod DLL, mods/<id>/, never in the core, in
# every build since 2.0.0 (Sim-QVFR's own games too). SIM_QVFR_<GAME>_AS_MOD below follow this one switch (a -D of one
# of them is ignored, so no build mixes the two).
set(SIM_QVFR_GAMES_AS_MODS ON)
foreach(_game SCS XPLANE ACE LMU RF2 ACC)
  unset(SIM_QVFR_${_game}_AS_MOD CACHE)
  set(SIM_QVFR_${_game}_AS_MOD ${SIM_QVFR_GAMES_AS_MODS})
endforeach()
# A test package (package.ps1 -TestBuild, never published): the launcher may take the game picker's mods from a local
# stand-in ([mods] test_releases, mod_update.h) and says TEST BUILD.
option(SIM_QVFR_TEST_BUILD "A test package: the mods index and mod releases from a local stand-in" OFF)
if(SIM_QVFR_TEST_BUILD)
  add_compile_definitions(SIM_QVFR_TEST_BUILD=1)
endif()
# A development build (version "dev") or a release: diagnostic hotkeys and switches exist in development builds only
# (src/dev_build.h).
if(SIM_QVFR_VERSION STREQUAL "dev")
  add_compile_definitions(SIM_QVFR_DEV_BUILD=1)
else()
  add_compile_definitions(SIM_QVFR_DEV_BUILD=0)
endif()

# Windows version info for a binary (src/version_info.rc.in): numbers from the version's leading digits
# ("1.0.0-beta (abc1234)" -> 1,0,0,0), or from SIM_QVFR_RELEASE in a "dev" build.
set(SIM_QVFR_VERSION_TEXT "${SIM_QVFR_VERSION}")
string(REGEX MATCH "^[0-9]+(\\.[0-9]+)*" _numbers "${SIM_QVFR_VERSION}")
if(NOT _numbers)
  string(REGEX MATCH "^[0-9]+(\\.[0-9]+)*" _numbers "${SIM_QVFR_RELEASE}")
  set(SIM_QVFR_VERSION_TEXT "${SIM_QVFR_VERSION} (${SIM_QVFR_RELEASE})")
endif()
string(REPLACE "." ";" _numbers "${_numbers}")
list(LENGTH _numbers _count)
while(_count LESS 4)
  list(APPEND _numbers 0)
  math(EXPR _count "${_count} + 1")
endwhile()
list(SUBLIST _numbers 0 4 _numbers)
list(JOIN _numbers "," SIM_QVFR_VERSION_COMMAS)
if(SIM_QVFR_VERSION_TEXT MATCHES "alpha|beta|rc|dev|nightly")
  set(SIM_QVFR_VERSION_FLAGS "VS_FF_PRERELEASE")
else()
  set(SIM_QVFR_VERSION_FLAGS "0")
endif()
function(sim_qvfr_version_info target file_name file_type description)
  set(SIM_QVFR_FILE_NAME "${file_name}")
  set(SIM_QVFR_FILE_TYPE "${file_type}")
  set(SIM_QVFR_FILE_DESCRIPTION "${description}")
  set(rc ${CMAKE_CURRENT_BINARY_DIR}/generated/${target}_version.rc)
  configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/version_info.rc.in ${rc} @ONLY)
  target_sources(${target} PRIVATE ${rc})
  set_property(TARGET ${target} PROPERTY SIM_QVFR_VERSION_INFO TRUE)
endfunction()

# A shipped binary's debug symbols: the full PDB beside it for us (sim-qvfr.pdb), and a stripped one for others
# (sim-qvfr.public.pdb: public symbols and frame data only, no object files, command lines or folders of the build
# machine) that a nightly's SDK zip carries as sdk\symbols\...\sim-qvfr.pdb (package.ps1). The binary names its PDB by
# file name alone, and keeps the linker's Release optimisations as without /DEBUG. An author's debugger or crash dump
# then names Sim-QVFR's own frames.
function(sim_qvfr_public_pdb target)
  target_link_options(${target} PRIVATE /DEBUG /PDBALTPATH:%_PDB%
    "/PDBSTRIPPED:$<TARGET_FILE_DIR:${target}>/$<TARGET_FILE_BASE_NAME:${target}>.public.pdb"
    $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endfunction()

# A test or hardware check (tests/<name>.cpp): compiled as objects of the one test program, sim_qvfr_tests.exe (below),
# which runs it as `sim_qvfr_tests <name> [arguments]`. One program and not one per test: Windows Defender checks every
# new exe on its first start, one at a time (about 2 s each: the first suite after a build waited over a minute on
# fifty of them), and its machine-learned verdicts kept flagging one or another small unsigned test exe.
function(sim_qvfr_test name)
  add_library(${name} OBJECT ${ARGN})
  target_compile_definitions(${name} PRIVATE SIM_QVFR_TEST_MAIN=${name}_main)
  set_property(GLOBAL APPEND PROPERTY SIM_QVFR_TESTS ${name})
endfunction()

# MinHook 1.3.4 and the OpenXR SDK headers, vendored (third_party/README.md).
set(THIRD_PARTY ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
add_library(minhook STATIC
  ${THIRD_PARTY}/minhook/src/buffer.c
  ${THIRD_PARTY}/minhook/src/hook.c
  ${THIRD_PARTY}/minhook/src/trampoline.c
  ${THIRD_PARTY}/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${THIRD_PARTY}/minhook/include)

# miniz 3.1.2, vendored (third_party/README.md): the launcher's own zip reader, used when Windows' tar.exe can't
# start (Wine and Proton have none; src/launcher/install.cpp). Upstream's file as it is: its warnings are not ours.
add_library(miniz STATIC ${THIRD_PARTY}/miniz/miniz.c)
target_include_directories(miniz PUBLIC ${THIRD_PARTY}/miniz)
# No stdio (archives are read through our callbacks) and no zlib-named macros (compress, inflate) leaking into our code.
target_compile_definitions(miniz PUBLIC MINIZ_NO_STDIO MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
target_compile_options(miniz PRIVATE /W0)

# NVIDIA's NGX SDK (its include folder and nvsdk_ngx_s.lib), for DLSS called by us (src/engine/ngx_dlss.h): not in this
# repository. Unset: the code builds without it and answers that DLSS is unavailable.
# Its place inside a checkout, gitignored (never committed or published): third_party/nvidia-dlss-sdk, taken when
# NGX_SDK_DIR isn't given.
set(SIM_QVFR_NGX_DEFAULT "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvidia-dlss-sdk/include/nvsdk_ngx.h")
  set(SIM_QVFR_NGX_DEFAULT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvidia-dlss-sdk")
endif()
set(NGX_SDK_DIR "${SIM_QVFR_NGX_DEFAULT}" CACHE PATH "A local NVIDIA NGX SDK (include + nvsdk_ngx_s.lib)")
set(SIM_QVFR_NGX OFF)
if(NGX_SDK_DIR AND EXISTS "${NGX_SDK_DIR}/include/nvsdk_ngx.h")
  set(SIM_QVFR_NGX ON)
endif()
# NVIDIA's nvngx_dlss.dll, when the SDK folder has it (package.ps1's -NgxSdk layout): copied beside the layer, where the
# layer looks for the DLL it includes (ngx_dlss.h), as a release has it.
set(SIM_QVFR_NGX_DLL "")
if(SIM_QVFR_NGX AND EXISTS "${NGX_SDK_DIR}/nvngx_dlss.dll")
  set(SIM_QVFR_NGX_DLL "${NGX_SDK_DIR}/nvngx_dlss.dll")
endif()

# AMD's FSR SDK headers (Kits/FidelityFX/api/include, Kits/FidelityFX/upscalers/include; FidelityFX SDK 2.x), for AMD FSR
# called by us (src/engine/fsr_upscale.h): not in this repository. Nothing of it is linked: AMD's signed
# amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll are loaded at run time. Unset: the code builds
# without it and answers that FSR is unavailable. Its place inside a checkout, gitignored: third_party/amd-fsr-sdk.
set(SIM_QVFR_FFX_DEFAULT "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/amd-fsr-sdk/Kits/FidelityFX/upscalers/include/ffx_upscale.h")
  set(SIM_QVFR_FFX_DEFAULT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/amd-fsr-sdk")
endif()
set(FFX_SDK_DIR "${SIM_QVFR_FFX_DEFAULT}" CACHE PATH "A local AMD FSR SDK (FidelityFX SDK 2.x headers)")
set(SIM_QVFR_FFX OFF)
if(FFX_SDK_DIR AND EXISTS "${FFX_SDK_DIR}/Kits/FidelityFX/upscalers/include/ffx_upscale.h")
  set(SIM_QVFR_FFX ON)
endif()

# NVIDIA's Optical Flow SDK headers (nvOpticalFlowCommon.h, nvOpticalFlowD3D11.h; SDK 5.x, its NvOFInterface folder), for
# the optical flow beside DLSS's reprojected vectors (src/engine/nvof_flow.h): not in this repository. Nothing of it is
# linked: the driver's nvofapi64.dll is loaded at run time. Unset: the code builds without it and the flow is off. Its
# place inside a checkout, gitignored: third_party/nvidia-optical-flow-sdk (the SDK's folder, or its NvOFInterface), or
# NVIDIA's download unzipped as it comes (third_party/Optical_Flow_SDK_<version>, its folder once or twice).
set(SIM_QVFR_NVOF_DEFAULT "")
file(GLOB SIM_QVFR_NVOF_UNZIPPED LIST_DIRECTORIES true
     "${CMAKE_CURRENT_SOURCE_DIR}/third_party/Optical_Flow_SDK_*/NvOFInterface"
     "${CMAKE_CURRENT_SOURCE_DIR}/third_party/Optical_Flow_SDK_*/Optical_Flow_SDK_*/NvOFInterface")
foreach(candidate "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvidia-optical-flow-sdk/NvOFInterface"
                  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvidia-optical-flow-sdk" ${SIM_QVFR_NVOF_UNZIPPED})
  if(NOT SIM_QVFR_NVOF_DEFAULT AND EXISTS "${candidate}/nvOpticalFlowD3D11.h")
    set(SIM_QVFR_NVOF_DEFAULT "${candidate}")
  endif()
endforeach()
set(NVOF_SDK_DIR "${SIM_QVFR_NVOF_DEFAULT}" CACHE PATH "NVIDIA Optical Flow SDK headers (the folder of nvOpticalFlowD3D11.h)")
set(SIM_QVFR_NVOF_INCLUDE "")
foreach(candidate "${NVOF_SDK_DIR}" "${NVOF_SDK_DIR}/NvOFInterface")
  if(NOT SIM_QVFR_NVOF_INCLUDE AND NVOF_SDK_DIR AND EXISTS "${candidate}/nvOpticalFlowD3D11.h"
     AND EXISTS "${candidate}/nvOpticalFlowCommon.h")
    set(SIM_QVFR_NVOF_INCLUDE "${candidate}")
  endif()
endforeach()
if(SIM_QVFR_NVOF_INCLUDE)
  # Everywhere (header-only use): engine/dlss_settings.h kOpticalFlowBuilt, the launcher's choice and the run's decision.
  add_compile_definitions(SIM_QVFR_NVOF_BUILT)
endif()

# NVIDIA Nsight Aftermath (GPU hang dumps and markers, probe/aftermath.h): a local SDK folder, never committed, and
# development builds only (a release never has it). Its DLL is loaded at run time from the SDK's own folder.
set(AFTERMATH_SDK_DIR "" CACHE PATH "A local NVIDIA Nsight Aftermath SDK (its include/ and lib/x64/)")
set(SIM_QVFR_AFTERMATH OFF)
if(AFTERMATH_SDK_DIR AND SIM_QVFR_VERSION STREQUAL "dev" AND EXISTS "${AFTERMATH_SDK_DIR}/include/GFSDK_Aftermath.h"
   AND EXISTS "${AFTERMATH_SDK_DIR}/lib/x64/GFSDK_Aftermath_Lib.x64.dll")
  set(SIM_QVFR_AFTERMATH ON)
endif()
# SCS Software's games (ATS, ETS2): built into the core (stable), or as their own game mod (nightly), the DLL
# mods/scs/sim-qvfr-scs.dll the core loads (src/mod_api, docs/architecture/mod-manager-plan.md; the nightly line).
set(SIM_QVFR_SCS_SOURCES
  src/games/scssoftware/adapter.cpp src/games/scssoftware/mod_entry.cpp src/games/scssoftware/pass_probe.cpp
  src/games/scssoftware/corner.cpp src/games/scssoftware/corner_math.cpp src/games/scssoftware/corner_mirrors.cpp
  src/games/scssoftware/corner_eye_order.cpp src/games/scssoftware/corner_focus.cpp
  src/games/scssoftware/corner_present.cpp src/games/scssoftware/corner_burst.cpp src/games/scssoftware/corner_diag.cpp
  src/games/scssoftware/corner_mirror_diag.cpp src/games/scssoftware/corner_anomaly.cpp
  src/games/scssoftware/fixation.cpp src/games/scssoftware/dlss_probe.cpp src/games/scssoftware/dlss_probe_math.cpp
  src/games/scssoftware/corner_dlss.cpp src/games/scssoftware/dlss_chain.cpp src/games/scssoftware/fingerprint.cpp)

# X-Plane 12: built into the core (stable), or as its own game mod (nightly, SIM_QVFR_XPLANE_AS_MOD), mods/xplane/sim-qvfr-xplane.dll.
# Its early start then runs from the Vulkan layer's vkCreateInstance (vk_early_layer.cpp), outside the loader lock.
set(SIM_QVFR_XPLANE_SOURCES
  src/games/xplane/adapter.cpp src/games/xplane/mod_entry.cpp src/games/xplane/four_views.cpp
  src/games/xplane/four_views_shaders.cpp src/games/xplane/four_views_frame.cpp src/games/xplane/focus_projection.cpp
  src/games/xplane/spirv_patch.cpp src/games/xplane/spirv_module.cpp src/games/xplane/spirv_patch_eyes.cpp
  src/games/xplane/spirv_patch_focus.cpp src/games/xplane/spirv_patch_rays.cpp src/games/xplane/spirv_patch_view_rects.cpp
  src/games/xplane/spirv_patch_diag.cpp)

# Assetto Corsa EVO: built into the core (stable), or as its own game mod (nightly, SIM_QVFR_ACE_AS_MOD), mods/ace/sim-qvfr-ace.dll.
# Its focus views reach the core through the mod ABI's focus images (quad/focus_images.h, mod_api.h SqvfrFocusImages).
set(SIM_QVFR_ACE_SOURCES
  src/games/ace/replay_probe.cpp
  src/games/ace/replay_focus.cpp src/games/ace/replay_lighting.cpp src/games/ace/replay_transparents.cpp src/games/ace/replay_post.cpp
  src/games/ace/replay_eye_live.cpp src/games/ace/replay_const_dump.cpp src/games/ace/replay_fixation.cpp src/games/ace/replay_samples.cpp src/games/ace/replay_cull.cpp src/games/ace/replay_amd_diag.cpp
  src/games/ace/replay_mirror.cpp
  src/games/ace/stereo_flag.cpp src/games/ace/fingerprint.cpp src/games/ace/adapter.cpp
  src/games/ace/focus_images.cpp
  src/games/ace/mod_entry.cpp src/probe/focus_ngx/eye_features.cpp
  src/probe/focus_ngx/framegen_inputs.cpp src/probe/focus_ngx/hooks.cpp src/probe/focus_ngx/own_feature.cpp
  src/probe/focus_ngx/state.cpp)
# [experiment] ace_fsr_watch: the watch of ACE's own ffx-api calls (probe/game_fsr.h), a diagnostic off by default.
list(APPEND SIM_QVFR_ACE_SOURCES src/probe/game_fsr.cpp)

# Le Mans Ultimate: built into the core (stable), or as its own game mod (nightly, SIM_QVFR_LMU_AS_MOD), mods/lmu/sim-qvfr-lmu.dll.
# The multi-view shader service (engine/multi_view_shaders.h) stays the core's; NVIDIA's and AMD's DLLs stay in layer\ (core_dir).
set(SIM_QVFR_LMU_SOURCES
  src/games/lmu/adapter.cpp src/games/lmu/mod_entry.cpp src/games/lmu/qvfr_frame.cpp src/games/lmu/pass_costs.cpp
  src/games/lmu/native_menus.cpp src/games/lmu/mvr_pass.cpp src/games/lmu/mvr_pass_trace.cpp src/games/lmu/mvr_pass_census.cpp
  src/games/lmu/mvr_pass_samples.cpp src/games/lmu/focus_post.cpp src/games/lmu/dlss_inputs.cpp src/games/lmu/fixation.cpp
  src/games/lmu/car_motion.cpp src/games/lmu/car_light.cpp)

# rFactor 2 (experimental): built into the core (stable), or as its own game mod (nightly, SIM_QVFR_RF2_AS_MOD), mods/rf2/sim-qvfr-rf2.dll.
# Its renderer is header-only (games/rf2/*.h); the context hooks, shader twins, NVIDIA's multi-view and the GPU load it
# uses stay the core's (through the host table in the mod).
set(SIM_QVFR_RF2_SOURCES src/games/rf2/adapter.cpp src/games/rf2/mod_entry.cpp)

# ACC's API route ([experiment] acc_rendering_method=api), one file per job (src/games/acc/api_focus/).
set(SIM_QVFR_ACC_API_FOCUS_SOURCES
  src/games/acc/api_focus/api_focus.cpp src/games/acc/api_focus/atlas.cpp src/games/acc/api_focus/baseline.cpp
  src/games/acc/api_focus/batch.cpp src/games/acc/api_focus/cut.cpp src/games/acc/api_focus/cut_bindings.cpp
  src/games/acc/api_focus/cut_draw.cpp src/games/acc/api_focus/dlaa_dump.cpp src/games/acc/api_focus/eye_census.cpp
  src/games/acc/api_focus/eye_params.cpp src/games/acc/api_focus/eye_reissue.cpp
  src/games/acc/api_focus/eye_resample.cpp src/games/acc/api_focus/focus_box.cpp
  src/games/acc/api_focus/focus_gates.cpp src/games/acc/api_focus/gpu_cost.cpp src/games/acc/api_focus/mvr.cpp
  src/games/acc/api_focus/mvr_draw.cpp src/games/acc/api_focus/mvr_probes.cpp src/games/acc/api_focus/observers.cpp
  src/games/acc/api_focus/pass_compare.cpp src/games/acc/api_focus/picture_probe.cpp src/games/acc/api_focus/room.cpp
  src/games/acc/api_focus/rt_cpu.cpp src/games/acc/api_focus/rt_cpu_logs.cpp src/games/acc/api_focus/rt_exact.cpp
  src/games/acc/api_focus/shader_diag.cpp src/games/acc/api_focus/shader_variants.cpp
  src/games/acc/api_focus/state.cpp src/games/acc/api_focus/test_hooks.cpp src/games/acc/api_focus/tone.cpp
  src/games/acc/api_focus/trace.cpp src/games/acc/api_focus/twins.cpp src/games/acc/api_focus/view_buffers.cpp)

# Assetto Corsa Competizione: built into the core (stable), or as its own game mod (nightly, SIM_QVFR_ACC_AS_MOD),
# mods/acc/sim-qvfr-acc.dll. Its focus views at the D3D11 and OpenXR level (acc/api_focus.h), with its DLSS views; the
# context hooks and NVIDIA's multi-view shaders stay the core's (through the host table in the mod).
set(SIM_QVFR_ACC_SOURCES
  src/games/acc/adapter.cpp ${SIM_QVFR_ACC_API_FOCUS_SOURCES} src/games/acc/focus_dlaa.cpp src/games/acc/periphery_dlaa.cpp
  src/games/acc/mod_entry.cpp src/games/acc/settings_trace.cpp
  src/games/acc/views.cpp src/games/acc/view_share.cpp src/games/acc/fixation.cpp
  src/games/acc/mesh_passes.cpp src/games/acc/gates.cpp)  # (the four views: the player's choice)

# Every source the layer shares with its tests except the layer itself (sim_qvfr_layer below), compiled once.
# A test links this and takes only the objects it references.
add_library(sim_qvfr_core STATIC
  src/games/games.cpp src/games/multi_view.cpp src/games/qvfr_off.cpp src/games/game_notice.cpp src/log.cpp src/layer_chain.cpp
  src/probe/probe.cpp src/probe/hang_watch.cpp src/probe/aftermath.cpp
  src/probe/d3d11_capture.cpp src/probe/d3d12_trace.cpp src/probe/dred.cpp src/probe/pass_census.cpp src/probe/pix_capture.cpp src/probe/cpp_exceptions.cpp src/probe/gpu_frame_timer.cpp src/probe/d3d11_compose_timer.cpp src/probe/gpu_load.cpp src/probe/cpu_load.cpp src/probe/cpu_placement.cpp src/probe/cpu_isolation.cpp src/probe/wine.cpp src/probe/cpu_profile.cpp src/probe/vram_census.cpp src/probe/run_exit.cpp
  src/probe/d3d12_vtable_index.c
  src/engine/d3d11_section_timer.cpp src/engine/multi_view_shaders.cpp src/engine/texture_widen.cpp src/engine/context_hooks.cpp src/engine/dlss_views/depth_measure.cpp src/engine/dlss_views/dlss_views.cpp src/engine/dlss_views/glow.cpp src/engine/dlss_views/run_view.cpp src/engine/screen_changes.cpp src/engine/dlss_views/slots.cpp src/engine/dlss_views/state.cpp src/engine/nvof_flow.cpp src/engine/ngx_dlss.cpp src/engine/nr_views.cpp src/engine/ngx_nr.cpp src/engine/d3d12_bridge.cpp src/engine/fsr_upscale.cpp src/games/adapters.cpp src/mod_api/plugin_adapter.cpp src/mod_api/mod_guard.cpp src/mod_api/host_services.cpp src/engine/vectors_service/state.cpp src/engine/vectors_service/device.cpp src/engine/vectors_service/volumes.cpp src/engine/vectors_service/vectors_service.cpp src/engine/d3d12_vectors.cpp src/engine/d3d12_volumes.cpp src/engine/upscale_service.cpp src/mod_api/compare_regions.cpp src/mod_api/mod_loader.cpp src/mod_api/mod_trust.cpp src/mod_api/mod_settings.cpp src/engine/code_patch.cpp src/engine/code_shapes.cpp src/engine/object_vtable.cpp src/engine/d3d11_vtables.cpp src/engine/dxbc_patch.cpp src/engine/dxil_rewrite.cpp src/engine/dxil_tiles.cpp src/engine/dxil_sky.cpp src/engine/shader_dump.cpp src/engine/multiview/core.cpp src/engine/multiview/hook_entries.cpp src/engine/multiview/resource_guard.cpp src/engine/multiview/rooms.cpp src/engine/multiview/view_records.cpp src/engine/multiview/twins.cpp src/engine/multiview/pipelines.cpp src/engine/multiview/focus_textures.cpp src/engine/multiview/live_eyes.cpp src/engine/multiview/live_consts.cpp src/engine/multiview/live_passes.cpp src/engine/multiview/live_mirror.cpp src/engine/multiview/live_gpu_time.cpp src/engine/multiview/live_ahead.cpp src/engine/multiview/focus_corners.cpp src/engine/multiview/shadow_dump.cpp src/engine/multiview/cbv_readback.cpp src/engine/multiview/dxc_notice.cpp src/engine/multiview/live_specks.cpp src/engine/multiview/dispatch_probe.cpp src/engine/multiview/leave_out.cpp src/engine/multiview/list_hooks.cpp src/engine/multiview/census.cpp src/engine/multiview/tile_wipe.cpp src/engine/multiview/state_hooks.cpp src/engine/multiview/draw_binds.cpp src/engine/multiview/draws.cpp src/engine/multiview/barriers_debug.cpp src/engine/multiview/focus_cull.cpp src/engine/multiview/focus_cull_passes.cpp src/engine/multiview/post_chain.cpp src/engine/multiview/display_tail.cpp src/engine/multiview/focus_aa_jitter.cpp src/engine/multiview/sky_eye.cpp src/engine/multiview/focus_aa_jobs.cpp src/engine/multiview/ghost_probe.cpp src/engine/multiview/ghost_audit.cpp src/engine/multiview/instance_doubling.cpp src/engine/multiview/screen_masks.cpp src/engine/multiview/mask_producers.cpp src/engine/multiview/mask_scaled.cpp src/engine/multiview/slice1_fresh.cpp src/engine/multiview/slice_probe.cpp src/engine/multiview/msaa_resolve.cpp src/engine/multiview/msaa_diag.cpp src/engine/multiview/msaa_vectors_log.cpp src/engine/multiview/msaa_vectors.cpp src/engine/multiview/object_motion.cpp src/engine/multiview/object_volumes.cpp src/engine/multiview/post_prepare.cpp src/engine/multiview/final_pass.cpp src/engine/multiview/deferred_capture.cpp src/engine/multiview/deferred_camera.cpp src/engine/multiview/deferred_submit.cpp src/engine/multiview/start.cpp src/engine/multiview/frame_checks.cpp src/engine/multiview/focus_frame.cpp src/engine/multiview/frame.cpp src/engine/multiview/api_debug.cpp src/engine/multiview/api_focus.cpp src/engine/multiview/focus_aa.cpp src/engine/multiview/framegen.cpp src/engine/multiview/framegen_maker.cpp src/engine/multiview/state.cpp src/engine/d3d12_gpu_profile.cpp src/engine/nvapi_stereo.cpp src/engine/nvapi_gpus.cpp src/engine/gpu_marks.cpp src/engine/d3d11_debug.cpp src/engine/d3d11_copy_guard.cpp src/engine/image_compare.cpp
  src/quad/compositor.cpp src/quad/helmet_pieces.cpp src/quad/d3d11_compositor.cpp src/quad/d3d11_view_resample.cpp src/quad/d3d11_depth_probe.cpp src/quad/d3d11_fixation.cpp src/quad/focus_outline.cpp src/quad/settings_menu.cpp src/quad/menu_panel.cpp
  src/quad/osd.cpp src/quad/osd_panel.cpp src/quad/showcase.cpp src/quad/shared_state.cpp src/quad/qvfr_optimizer.cpp
  src/input/hotkeys.cpp src/profile/profiles.cpp src/input/pad_input.cpp src/ini_known_keys.cpp)
target_include_directories(sim_qvfr_core PRIVATE src ${THIRD_PARTY}/openxr/include ${CMAKE_CURRENT_BINARY_DIR}/generated)  # launcher_version.h: the core's version (mod_api/mod_loader.cpp)
target_compile_definitions(sim_qvfr_core PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(sim_qvfr_core PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sim_qvfr_core PUBLIC minhook bcrypt wintrust crypt32 d3d12 dxgi d3dcompiler windowscodecs ole32 shell32 pdh dinput8 dxguid)
target_precompile_headers(sim_qvfr_core PRIVATE ${SIM_QVFR_PCH})
# ini_known_keys.cpp: the words a key can be (every lower-case string literal in src), for the layer's
# "experiment: unknown key X ignored" line: a launch file that writes a key no code reads (acccpu3's gate_first) shows.
file(GLOB_RECURSE SIM_QVFR_ALL_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp ${CMAKE_CURRENT_SOURCE_DIR}/src/*.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src/*.inl ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated/ini_known_words.inc
  COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/src -DOUT=${CMAKE_CURRENT_BINARY_DIR}/generated/ini_known_words.inc
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ini_known_words.cmake
  DEPENDS ${SIM_QVFR_ALL_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ini_known_words.cmake
  COMMENT "Collecting the ini key words (ini_known_words.inc)")
set_source_files_properties(src/ini_known_keys.cpp PROPERTIES OBJECT_DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/generated/ini_known_words.inc)
target_sources(sim_qvfr_core PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated/ini_known_words.inc)
if(SIM_QVFR_SCS_AS_MOD)
  target_compile_definitions(sim_qvfr_core PRIVATE SIM_QVFR_SCS_AS_MOD)
else()
  target_sources(sim_qvfr_core PRIVATE ${SIM_QVFR_SCS_SOURCES})
endif()
if(SIM_QVFR_XPLANE_AS_MOD)
  target_compile_definitions(sim_qvfr_core PRIVATE SIM_QVFR_XPLANE_AS_MOD)
else()
  target_sources(sim_qvfr_core PRIVATE ${SIM_QVFR_XPLANE_SOURCES})
endif()
if(SIM_QVFR_ACE_AS_MOD)
  target_compile_definitions(sim_qvfr_core PRIVATE SIM_QVFR_ACE_AS_MOD)
else()
  target_sources(sim_qvfr_core PRIVATE ${SIM_QVFR_ACE_SOURCES})
endif()
if(SIM_QVFR_LMU_AS_MOD)
  target_compile_definitions(sim_qvfr_core PRIVATE SIM_QVFR_LMU_AS_MOD)
else()
  target_sources(sim_qvfr_core PRIVATE ${SIM_QVFR_LMU_SOURCES})
endif()
if(SIM_QVFR_RF2_AS_MOD)
  target_compile_definitions(sim_qvfr_core PRIVATE SIM_QVFR_RF2_AS_MOD)
else()
  target_sources(sim_qvfr_core PRIVATE ${SIM_QVFR_RF2_SOURCES})
endif()
if(SIM_QVFR_ACC_AS_MOD)
  target_compile_definitions(sim_qvfr_core PRIVATE SIM_QVFR_ACC_AS_MOD)
else()
  target_sources(sim_qvfr_core PRIVATE ${SIM_QVFR_ACC_SOURCES})
endif()
if(SIM_QVFR_AFTERMATH)
  set_property(SOURCE src/probe/aftermath.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${AFTERMATH_SDK_DIR}/include")
  set_property(SOURCE src/probe/aftermath.cpp APPEND PROPERTY COMPILE_DEFINITIONS SIM_QVFR_AFTERMATH
               "SIM_QVFR_AFTERMATH_DLL=L\"${AFTERMATH_SDK_DIR}/lib/x64/GFSDK_Aftermath_Lib.x64.dll\"")
endif()
if(SIM_QVFR_NGX)
  target_include_directories(sim_qvfr_core PRIVATE "${NGX_SDK_DIR}/include")
  target_compile_definitions(sim_qvfr_core PRIVATE SIM_QVFR_NGX)
  target_link_libraries(sim_qvfr_core PUBLIC debug "${NGX_SDK_DIR}/nvsdk_ngx_s_dbg.lib" optimized "${NGX_SDK_DIR}/nvsdk_ngx_s.lib")
endif()
if(SIM_QVFR_FFX)
  # Only fsr_upscale.cpp includes AMD's headers.
  set_property(SOURCE src/engine/fsr_upscale.cpp APPEND PROPERTY INCLUDE_DIRECTORIES
    "${FFX_SDK_DIR}/Kits/FidelityFX/api/include" "${FFX_SDK_DIR}/Kits/FidelityFX/upscalers/include")
  set_property(SOURCE src/engine/fsr_upscale.cpp APPEND PROPERTY COMPILE_DEFINITIONS SIM_QVFR_FFX)
endif()
if(SIM_QVFR_NVOF_INCLUDE)
  # Only nvof_flow.cpp, framegen_paced/flow.cpp (D3D11) and d3d12_vectors.cpp (D3D12) include NVIDIA's optical flow headers.
  set_property(SOURCE src/engine/nvof_flow.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${SIM_QVFR_NVOF_INCLUDE}")
  set_property(SOURCE src/engine/nvof_flow.cpp APPEND PROPERTY COMPILE_DEFINITIONS SIM_QVFR_NVOF)
  set_property(SOURCE src/layer/framegen_paced/flow.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${SIM_QVFR_NVOF_INCLUDE}")
  set_property(SOURCE src/layer/framegen_paced/flow.cpp APPEND PROPERTY COMPILE_DEFINITIONS SIM_QVFR_NVOF)
  if(EXISTS "${SIM_QVFR_NVOF_INCLUDE}/nvOpticalFlowD3D12.h")
    set_property(SOURCE src/engine/d3d12_vectors.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${SIM_QVFR_NVOF_INCLUDE}")
    set_property(SOURCE src/engine/d3d12_vectors.cpp APPEND PROPERTY COMPILE_DEFINITIONS SIM_QVFR_NVOF_D3D12)
  endif()
  message(STATUS "NVIDIA Optical Flow SDK headers: ${SIM_QVFR_NVOF_INCLUDE}")
endif()
# The D3D12 paced engine's optical flow (layer/framegen_paced_d3d12/flow_library.cpp, the only file that includes them)
# needs nvOpticalFlowCommon.h and nvOpticalFlowD3D12.h alone: found in NVOF_SDK_DIR (or its NvOFInterface) whether or not
# the D3D11 header is there, else the two vendored in third_party/nvidia-optical-flow (NVIDIA's, unchanged). None: it
# builds without, and its log says so.
set(SIM_QVFR_NVOF12_INCLUDE "")
foreach(candidate "${NVOF_SDK_DIR}" "${NVOF_SDK_DIR}/NvOFInterface" "${THIRD_PARTY}/nvidia-optical-flow")
  if(NOT SIM_QVFR_NVOF12_INCLUDE AND EXISTS "${candidate}/nvOpticalFlowD3D12.h"
     AND EXISTS "${candidate}/nvOpticalFlowCommon.h")
    set(SIM_QVFR_NVOF12_INCLUDE "${candidate}")
  endif()
endforeach()
if(SIM_QVFR_NVOF12_INCLUDE)
  set_property(SOURCE src/layer/framegen_paced_d3d12/flow_library.cpp APPEND PROPERTY INCLUDE_DIRECTORIES
    "${SIM_QVFR_NVOF12_INCLUDE}")
  set_property(SOURCE src/layer/framegen_paced_d3d12/flow_library.cpp APPEND PROPERTY COMPILE_DEFINITIONS SIM_QVFR_NVOF12)
  message(STATUS "NVIDIA Optical Flow D3D12 headers (the D3D12 paced engine): ${SIM_QVFR_NVOF12_INCLUDE}")
else()
  message(STATUS "NVIDIA Optical Flow D3D12 headers: not found; the D3D12 paced engine builds without optical flow")
endif()
# C, and C-style COM declarations (CINTERFACE before its includes).
set_source_files_properties(src/probe/d3d12_vtable_index.c src/engine/d3d11_vtables.cpp
  PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

# The layer (src/xr_layer.cpp and src/layer/), for the DLL and for the tests that link it (layer_hooks_test,
# quad_flow_test and others). An OBJECT library, not a static one: every object is linked in, including xr_layer.cpp's
# exported xrNegotiateLoaderApiLayerInterface, which nothing in the DLL references.
add_library(sim_qvfr_layer OBJECT src/xr_layer.cpp src/layer/globals.cpp src/layer/config.cpp
  src/layer/gaze_actions.cpp src/layer/gaze.cpp src/layer/gaze_trace.cpp src/layer/quad_state.cpp src/layer/reports.cpp src/layer/session.cpp
  src/layer/helmet_layer.cpp src/layer/views4.cpp src/layer/views4_d3d11.cpp src/layer/captures.cpp src/layer/visibility_mask.cpp
  src/layer/views.cpp src/layer/live_ini.cpp
  src/layer/hotkey_watch.cpp src/layer/menu.cpp src/layer/overlay.cpp src/layer/optimizer.cpp src/layer/frame.cpp src/layer/native_quad.cpp src/layer/offered_quad.cpp
  src/layer/eye_off.cpp src/layer/submit_trace.cpp src/layer/framegen/state.cpp
  src/layer/framegen/gpu_cost.cpp src/layer/framegen/keep.cpp src/layer/framegen/warp_d3d11.cpp
  src/layer/framegen/captures.cpp src/layer/framegen/probes.cpp src/layer/framegen/native_d3d12.cpp
  src/layer/framegen/interp_d3d11.cpp src/layer/framegen/slot.cpp src/layer/framegen/stats.cpp
  src/layer/framegen/framegen.cpp src/layer/framegen/live.cpp src/layer/framegen/sweep.cpp
  src/layer/framegen/selftest.cpp src/layer/framegen_d3d12/state.cpp
  src/layer/framegen_d3d12/native_device.cpp src/layer/framegen_d3d12/native_interp.cpp
  src/layer/framegen_d3d12/native_warp.cpp src/layer/framegen_d3d12/selftests.cpp src/layer/framegen_d3d12/bridge.cpp
  src/layer/framegen_paced/hooks.cpp src/layer/framegen_paced/engine.cpp src/layer/framegen_paced/chains.cpp
  src/layer/framegen_paced/picture.cpp src/layer/framegen_paced/presenter.cpp src/layer/framegen_paced/warp.cpp
  src/layer/framegen_paced/flow.cpp src/layer/framegen_paced/shared_devices.cpp
  src/layer/framegen_paced_d3d12/hooks.cpp src/layer/framegen_paced_d3d12/engine.cpp
  src/layer/framegen_paced_d3d12/chains.cpp src/layer/framegen_paced_d3d12/presenter.cpp
  src/layer/framegen_paced_d3d12/queue.cpp src/layer/framegen_paced_d3d12/warp.cpp
  src/layer/framegen_paced_d3d12/picture.cpp src/layer/framegen_paced_d3d12/moves.cpp
  src/layer/framegen_paced_d3d12/dump.cpp src/layer/framegen_paced_d3d12/flow.cpp
  src/layer/framegen_paced_d3d12/frame_trace.cpp src/layer/framegen_paced_d3d12/trace_wrap.cpp
  src/layer/framegen_paced_d3d12/flow_library.cpp
  src/layer/xr_clock.cpp src/layer/frame_latency.cpp src/layer/mirror/shared.cpp
  src/layer/mirror/game_side.cpp src/layer/mirror/wrappers.cpp src/layer/runtime_mark.cpp src/layer/frame_threads.cpp src/layer/mirror/mirror_thread.cpp
  src/layer/fixed_output.cpp
  src/layer/implicit_start.cpp)
target_include_directories(sim_qvfr_layer PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(sim_qvfr_layer PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(sim_qvfr_layer PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sim_qvfr_layer PUBLIC sim_qvfr_core d3d11)  # d3d11: the mirror's own device (layer/mirror/mirror_thread.cpp)
target_precompile_headers(sim_qvfr_layer PRIVATE ${SIM_QVFR_PCH})

add_library(sim_qvfr SHARED src/early_load.cpp src/vk_early_layer.cpp)
target_include_directories(sim_qvfr PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(sim_qvfr PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(sim_qvfr PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sim_qvfr PRIVATE sim_qvfr_layer)
set_target_properties(sim_qvfr PROPERTIES OUTPUT_NAME sim-qvfr)
sim_qvfr_version_info(sim_qvfr sim-qvfr.dll VFT_DLL "Sim-QVFR OpenXR layer")
sim_qvfr_public_pdb(sim_qvfr)
# A linker map next to the DLL, to name the layer's frames in a game's crash call stack (no effect on the code).
target_link_options(sim_qvfr PRIVATE /MAP)
# dinput8.dll delay-loaded: loaded, it starts two threads of its own at once (inputhost.dll's and a thread pool worker),
# and the layer, registered implicitly, loads into every OpenXR program. Only the pad watch of a game calls it
# (input/pad_input.cpp), so every other program keeps no thread of ours (implicit_start_test).
target_link_options(sim_qvfr PRIVATE /DELAYLOAD:DINPUT8.dll)
target_link_libraries(sim_qvfr PRIVATE delayimp)
if(SIM_QVFR_NGX_DLL)
  add_custom_command(TARGET sim_qvfr POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SIM_QVFR_NGX_DLL}" $<TARGET_FILE_DIR:sim_qvfr>/nvngx_dlss.dll)
endif()

add_custom_command(TARGET sim_qvfr POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/manifest/XR_APILAYER_SIM_qvfr.json
          $<TARGET_FILE_DIR:sim_qvfr>/XR_APILAYER_SIM_qvfr.json
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/manifest/VkLayer_SIM_qvfr_early.json
          $<TARGET_FILE_DIR:sim_qvfr>/vulkan/VkLayer_SIM_qvfr_early.json)

if(SIM_QVFR_SCS_AS_MOD)
  # The SCS games as a game mod: their sources, the core's services through the host table (mod_api/core_shim.cpp)
  # and the stateless helpers they draw with. No core library: everything with process-wide state stays the core's.
  # With their own DLSS in the game's anti-aliasing chain (corner_dlss.cpp): the engine's DLSS / FSR views, the D3D12
  # bridge FSR runs on, as LMU's mod has them; NVIDIA's and AMD's DLLs stay beside the layer (found from the core's folder).
  add_library(sim_qvfr_scs SHARED ${SIM_QVFR_SCS_SOURCES} src/games/scssoftware/mod_export.cpp
    src/mod_api/core_shim.cpp src/quad/d3d11_fixation.cpp src/quad/d3d11_depth_probe.cpp src/probe/d3d11_capture.cpp
    src/engine/dlss_views/depth_measure.cpp src/engine/dlss_views/dlss_views.cpp src/engine/dlss_views/glow.cpp src/engine/dlss_views/run_view.cpp src/engine/screen_changes.cpp src/engine/dlss_views/slots.cpp src/engine/dlss_views/state.cpp src/engine/nvof_flow.cpp src/engine/ngx_dlss.cpp src/engine/nr_views.cpp src/engine/ngx_nr.cpp
    src/engine/d3d12_bridge.cpp src/engine/fsr_upscale.cpp src/engine/nvapi_gpus.cpp src/engine/code_shapes.cpp)
  target_include_directories(sim_qvfr_scs PRIVATE src ${THIRD_PARTY}/openxr/include ${THIRD_PARTY}/minhook/include)
  target_compile_definitions(sim_qvfr_scs PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX SIM_QVFR_MOD_BUILD)
  target_compile_options(sim_qvfr_scs PRIVATE /W4 /permissive- /utf-8)
  if(SIM_QVFR_NGX)
    target_include_directories(sim_qvfr_scs PRIVATE "${NGX_SDK_DIR}/include")
    target_compile_definitions(sim_qvfr_scs PRIVATE SIM_QVFR_NGX)
    target_link_libraries(sim_qvfr_scs PRIVATE debug "${NGX_SDK_DIR}/nvsdk_ngx_s_dbg.lib" optimized "${NGX_SDK_DIR}/nvsdk_ngx_s.lib")
  endif()
  target_link_libraries(sim_qvfr_scs PRIVATE d3d12 d3d11 dxgi d3dcompiler windowscodecs ole32 dxguid bcrypt)
  set_target_properties(sim_qvfr_scs PROPERTIES OUTPUT_NAME sim-qvfr-scs
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/mods/scs)
  sim_qvfr_version_info(sim_qvfr_scs sim-qvfr-scs.dll VFT_DLL "Sim-QVFR game mod: ATS and ETS2")
  sim_qvfr_public_pdb(sim_qvfr_scs)
  add_custom_command(TARGET sim_qvfr_scs POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/scssoftware/mod.json
            $<TARGET_FILE_DIR:sim_qvfr_scs>/mod.json
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/scssoftware/layout.json
            $<TARGET_FILE_DIR:sim_qvfr_scs>/layout.json)
  add_dependencies(sim_qvfr sim_qvfr_scs)
  # The same sources linked straight into the test program, for the tests of the SCS code itself.
  add_library(sim_qvfr_scs_inproc STATIC ${SIM_QVFR_SCS_SOURCES})
  target_include_directories(sim_qvfr_scs_inproc PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(sim_qvfr_scs_inproc PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(sim_qvfr_scs_inproc PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(sim_qvfr_scs_inproc PUBLIC sim_qvfr_core d3d11)
endif()

if(SIM_QVFR_XPLANE_AS_MOD)
  # X-Plane as a game mod: its sources, the core's services through the host table (mod_api/core_shim.cpp: logs, code
  # patches, the one MinHook).
  add_library(sim_qvfr_xplane SHARED ${SIM_QVFR_XPLANE_SOURCES} src/games/xplane/mod_export.cpp src/mod_api/core_shim.cpp)
  target_include_directories(sim_qvfr_xplane PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(sim_qvfr_xplane PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX SIM_QVFR_MOD_BUILD)
  target_compile_options(sim_qvfr_xplane PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(sim_qvfr_xplane PRIVATE d3d11 dxgi ole32 dxguid bcrypt)
  set_target_properties(sim_qvfr_xplane PROPERTIES OUTPUT_NAME sim-qvfr-xplane
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/mods/xplane)
  sim_qvfr_version_info(sim_qvfr_xplane sim-qvfr-xplane.dll VFT_DLL "Sim-QVFR game mod: X-Plane 12")
  sim_qvfr_public_pdb(sim_qvfr_xplane)
  add_custom_command(TARGET sim_qvfr_xplane POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/xplane/mod.json
            $<TARGET_FILE_DIR:sim_qvfr_xplane>/mod.json
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/xplane/layout.json
            $<TARGET_FILE_DIR:sim_qvfr_xplane>/layout.json)
  add_dependencies(sim_qvfr sim_qvfr_xplane)
endif()

if(SIM_QVFR_ACE_AS_MOD)
  # ACE as a game mod: its sources, the core's services through the host table (mod_api/core_shim.cpp: logs, code
  # patches, the one MinHook, the pass census) and the stateless helpers it patches and captures with.
  add_library(sim_qvfr_ace SHARED ${SIM_QVFR_ACE_SOURCES} src/games/ace/mod_export.cpp src/mod_api/core_shim.cpp
    src/engine/code_shapes.cpp src/engine/shader_dump.cpp src/probe/d3d11_capture.cpp src/probe/d3d12_vtable_index.c)
  target_include_directories(sim_qvfr_ace PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(sim_qvfr_ace PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX SIM_QVFR_MOD_BUILD)
  target_compile_options(sim_qvfr_ace PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8>)
  if(SIM_QVFR_NGX)
    target_include_directories(sim_qvfr_ace PRIVATE "${NGX_SDK_DIR}/include")
    target_compile_definitions(sim_qvfr_ace PRIVATE SIM_QVFR_NGX)
  endif()
  target_link_libraries(sim_qvfr_ace PRIVATE d3d12 d3d11 dxgi d3dcompiler windowscodecs ole32 shell32 dxguid bcrypt)
  set_target_properties(sim_qvfr_ace PROPERTIES OUTPUT_NAME sim-qvfr-ace
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/mods/ace)
  sim_qvfr_version_info(sim_qvfr_ace sim-qvfr-ace.dll VFT_DLL "Sim-QVFR game mod: Assetto Corsa EVO")
  sim_qvfr_public_pdb(sim_qvfr_ace)
  add_custom_command(TARGET sim_qvfr_ace POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/ace/mod.json
            $<TARGET_FILE_DIR:sim_qvfr_ace>/mod.json
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/ace/layout.json
            $<TARGET_FILE_DIR:sim_qvfr_ace>/layout.json)
  add_dependencies(sim_qvfr sim_qvfr_ace)
  # The same sources linked straight into the test program, for the tests of ACE's code itself.
  add_library(sim_qvfr_ace_inproc STATIC ${SIM_QVFR_ACE_SOURCES})
  target_include_directories(sim_qvfr_ace_inproc PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(sim_qvfr_ace_inproc PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(sim_qvfr_ace_inproc PRIVATE /W4 /permissive- /utf-8)
  if(SIM_QVFR_NGX)
    target_include_directories(sim_qvfr_ace_inproc PRIVATE "${NGX_SDK_DIR}/include")
    target_compile_definitions(sim_qvfr_ace_inproc PRIVATE SIM_QVFR_NGX)
  endif()
  target_link_libraries(sim_qvfr_ace_inproc PUBLIC sim_qvfr_core d3d12)
endif()

if(SIM_QVFR_LMU_AS_MOD)
  # LMU as a game mod: its sources and the engine pieces only it uses (its DLSS / DLSS-NR / FSR views, the D3D12 bridge
  # FSR runs on, the DXBC twins it makes), the core's services through the host table (mod_api/core_shim.cpp: logs, code
  # patches, the one MinHook, the D3D11 context hooks, the multi-view shader service, frame parts, the capture hotkey).
  add_library(sim_qvfr_lmu SHARED ${SIM_QVFR_LMU_SOURCES} src/games/lmu/mod_export.cpp src/mod_api/core_shim.cpp
    src/engine/dlss_views/depth_measure.cpp src/engine/dlss_views/dlss_views.cpp src/engine/dlss_views/glow.cpp src/engine/dlss_views/run_view.cpp src/engine/screen_changes.cpp src/engine/dlss_views/slots.cpp src/engine/dlss_views/state.cpp src/engine/nvof_flow.cpp src/engine/ngx_dlss.cpp src/engine/nr_views.cpp src/engine/ngx_nr.cpp
    src/engine/d3d12_bridge.cpp src/engine/fsr_upscale.cpp src/engine/dxbc_patch.cpp src/engine/object_vtable.cpp
    src/engine/d3d11_vtables.cpp src/engine/nvapi_gpus.cpp src/engine/code_shapes.cpp src/probe/d3d11_capture.cpp
    src/quad/d3d11_view_resample.cpp src/quad/d3d11_fixation.cpp src/quad/d3d11_depth_probe.cpp src/games/multi_view.cpp
    src/engine/d3d11_copy_guard.cpp src/engine/image_compare.cpp)
  target_include_directories(sim_qvfr_lmu PRIVATE src ${THIRD_PARTY}/openxr/include ${THIRD_PARTY}/minhook/include)
  target_compile_definitions(sim_qvfr_lmu PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX SIM_QVFR_MOD_BUILD)
  target_compile_options(sim_qvfr_lmu PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8>)
  if(SIM_QVFR_NGX)
    target_include_directories(sim_qvfr_lmu PRIVATE "${NGX_SDK_DIR}/include")
    target_compile_definitions(sim_qvfr_lmu PRIVATE SIM_QVFR_NGX)
    target_link_libraries(sim_qvfr_lmu PRIVATE debug "${NGX_SDK_DIR}/nvsdk_ngx_s_dbg.lib" optimized "${NGX_SDK_DIR}/nvsdk_ngx_s.lib")
  endif()
  target_link_libraries(sim_qvfr_lmu PRIVATE d3d12 d3d11 dxgi d3dcompiler windowscodecs ole32 dxguid bcrypt)
  set_target_properties(sim_qvfr_lmu PROPERTIES OUTPUT_NAME sim-qvfr-lmu
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/mods/lmu)
  sim_qvfr_version_info(sim_qvfr_lmu sim-qvfr-lmu.dll VFT_DLL "Sim-QVFR game mod: Le Mans Ultimate")
  sim_qvfr_public_pdb(sim_qvfr_lmu)
  add_custom_command(TARGET sim_qvfr_lmu POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/lmu/mod.json
            $<TARGET_FILE_DIR:sim_qvfr_lmu>/mod.json
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/lmu/layout.json
            $<TARGET_FILE_DIR:sim_qvfr_lmu>/layout.json)
  add_dependencies(sim_qvfr sim_qvfr_lmu)
  # The same sources linked straight into the test program, for the tests of LMU's code itself.
  add_library(sim_qvfr_lmu_inproc STATIC ${SIM_QVFR_LMU_SOURCES})
  target_include_directories(sim_qvfr_lmu_inproc PRIVATE src ${THIRD_PARTY}/openxr/include ${THIRD_PARTY}/minhook/include)
  target_compile_definitions(sim_qvfr_lmu_inproc PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(sim_qvfr_lmu_inproc PRIVATE /W4 /permissive- /utf-8)
  if(SIM_QVFR_NGX)
    target_include_directories(sim_qvfr_lmu_inproc PRIVATE "${NGX_SDK_DIR}/include")
    target_compile_definitions(sim_qvfr_lmu_inproc PRIVATE SIM_QVFR_NGX)
  endif()
  target_link_libraries(sim_qvfr_lmu_inproc PUBLIC sim_qvfr_core d3d11)
endif()

if(SIM_QVFR_ACC_AS_MOD)
  # ACC as a game mod: its sources and the engine pieces it uses (its DLSS views, the DXBC twins it makes, the view
  # resamples), the core's services through the host table (mod_api/core_shim.cpp: logs, the D3D11 context hooks with
  # their appended observers, NVIDIA's multi-view and its shaders, the capture hotkey).
  add_library(sim_qvfr_acc SHARED ${SIM_QVFR_ACC_SOURCES} src/games/acc/mod_export.cpp src/mod_api/core_shim.cpp
    src/engine/ngx_dlss.cpp src/engine/dxbc_patch.cpp src/engine/object_vtable.cpp src/engine/d3d11_vtables.cpp
    src/engine/d3d11_section_timer.cpp src/engine/nvapi_gpus.cpp src/probe/d3d11_capture.cpp
    src/quad/d3d11_view_resample.cpp src/quad/d3d11_fixation.cpp src/quad/d3d11_depth_probe.cpp src/games/multi_view.cpp
    src/engine/gpu_marks.cpp src/engine/d3d11_copy_guard.cpp)
  target_include_directories(sim_qvfr_acc PRIVATE src ${THIRD_PARTY}/openxr/include ${THIRD_PARTY}/minhook/include)
  target_compile_definitions(sim_qvfr_acc PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX SIM_QVFR_MOD_BUILD)
  target_compile_options(sim_qvfr_acc PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8>)
  if(SIM_QVFR_PROFILE_SYMBOLS)
    sim_qvfr_public_pdb(sim_qvfr_acc)
  endif()
  if(SIM_QVFR_NGX)
    target_include_directories(sim_qvfr_acc PRIVATE "${NGX_SDK_DIR}/include")
    target_compile_definitions(sim_qvfr_acc PRIVATE SIM_QVFR_NGX)
    target_link_libraries(sim_qvfr_acc PRIVATE debug "${NGX_SDK_DIR}/nvsdk_ngx_s_dbg.lib" optimized "${NGX_SDK_DIR}/nvsdk_ngx_s.lib")
  endif()
  target_link_libraries(sim_qvfr_acc PRIVATE d3d12 d3d11 dxgi d3dcompiler windowscodecs ole32 dxguid bcrypt)
  set_target_properties(sim_qvfr_acc PROPERTIES OUTPUT_NAME sim-qvfr-acc
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/mods/acc)
  sim_qvfr_version_info(sim_qvfr_acc sim-qvfr-acc.dll VFT_DLL "Sim-QVFR game mod: Assetto Corsa Competizione")
  sim_qvfr_public_pdb(sim_qvfr_acc)
  add_custom_command(TARGET sim_qvfr_acc POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/acc/mod.json
            $<TARGET_FILE_DIR:sim_qvfr_acc>/mod.json
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/acc/layout.json
            $<TARGET_FILE_DIR:sim_qvfr_acc>/layout.json)
  add_custom_command(TARGET sim_qvfr_acc POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/acc/settings.json
            $<TARGET_FILE_DIR:sim_qvfr_acc>/settings.json)
  add_dependencies(sim_qvfr sim_qvfr_acc)
  # The same sources linked straight into the test program, for the tests of ACC's code itself.
  add_library(sim_qvfr_acc_inproc STATIC ${SIM_QVFR_ACC_SOURCES})
  target_include_directories(sim_qvfr_acc_inproc PRIVATE src ${THIRD_PARTY}/openxr/include ${THIRD_PARTY}/minhook/include)
  target_compile_definitions(sim_qvfr_acc_inproc PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(sim_qvfr_acc_inproc PRIVATE /W4 /permissive- /utf-8)
  if(SIM_QVFR_NGX)
    target_include_directories(sim_qvfr_acc_inproc PRIVATE "${NGX_SDK_DIR}/include")
    target_compile_definitions(sim_qvfr_acc_inproc PRIVATE SIM_QVFR_NGX)
  endif()
  target_link_libraries(sim_qvfr_acc_inproc PUBLIC sim_qvfr_core d3d11)
endif()

if(SIM_QVFR_RF2_AS_MOD)
  # rFactor 2 as a game mod: its sources, the core's services through the host table (mod_api/core_shim.cpp: logs, the
  # D3D11 context hooks with their later observers, the multi-view shader service, NVIDIA's multi-view, the GPU load).
  add_library(sim_qvfr_rf2 SHARED ${SIM_QVFR_RF2_SOURCES} src/games/rf2/mod_export.cpp src/mod_api/core_shim.cpp)
  target_include_directories(sim_qvfr_rf2 PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(sim_qvfr_rf2 PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX SIM_QVFR_MOD_BUILD)
  target_compile_options(sim_qvfr_rf2 PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(sim_qvfr_rf2 PRIVATE d3d11 dxgi d3dcompiler ole32 dxguid bcrypt)
  set_target_properties(sim_qvfr_rf2 PROPERTIES OUTPUT_NAME sim-qvfr-rf2
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/mods/rf2)
  sim_qvfr_version_info(sim_qvfr_rf2 sim-qvfr-rf2.dll VFT_DLL "Sim-QVFR game mod: rFactor 2 (experimental)")
  sim_qvfr_public_pdb(sim_qvfr_rf2)
  add_custom_command(TARGET sim_qvfr_rf2 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/rf2/mod.json
            $<TARGET_FILE_DIR:sim_qvfr_rf2>/mod.json
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/rf2/layout.json
            $<TARGET_FILE_DIR:sim_qvfr_rf2>/layout.json)
  add_dependencies(sim_qvfr sim_qvfr_rf2)
endif()

# Assetto Corsa (experimental): Sim-QVFR's own mod built with the mod SDK alone, as a community mod is (sdk/, the
# headers of src/mod_api only: no core_shim.cpp, nothing of src/games, layer, quad or engine), mods/ac/sim-qvfr-ac.dll.
# What sqvfr_add_mod (sdk/cmake/SqvfrMod.cmake) does, mirrored: its own folder is <build>/mods/<config>/<id> where the
# core and package.ps1 look in <build>/<config>/mods/<id>, and its "sdk"/"abi" stamp in mod.json is package.ps1's job
# for a first-party mod (the package stamps "sdk" itself).
set(SIM_QVFR_AC_SOURCES src/games/ac/mod_main.cpp src/games/ac/mod_probe.cpp src/games/ac/mod_w0.cpp
  src/games/ac/mod_w0_draws.cpp src/games/ac/mod_w0_copies.cpp src/games/ac/mod_w0_checks.cpp
  src/games/ac/mod_w0_stretch.cpp src/games/ac/mod_w1.cpp src/games/ac/mod_w2.cpp src/games/ac/mod_w2_atlas.cpp
  src/games/ac/mod_w2_results.cpp src/games/ac/mod_w4.cpp
  src/games/ac/mod_w5.cpp src/games/ac/mod_hooks.cpp src/games/ac/mod_asked_copy.cpp
  src/games/ac/mod_layout_probe.cpp src/games/ac/mod_mask.cpp src/games/ac/mod_gate.cpp src/games/ac/mod_fence.cpp
  src/games/ac/mod_resolve_watch.cpp
  src/games/ac/mod_fg_probe.cpp src/games/ac/mod_jitter.cpp src/games/ac/mod_fgen.cpp src/games/ac/mod_upscale.cpp
  src/games/ac/mod_cars.cpp src/games/ac/mod_cars_live.cpp src/games/ac/mod_look.cpp
  src/games/ac/mod_resolve_fix.cpp src/games/ac/mod_upscale_watch.cpp src/games/ac/mod_player.cpp)
add_library(sim_qvfr_ac SHARED ${SIM_QVFR_AC_SOURCES})
target_include_directories(sim_qvfr_ac PRIVATE src/mod_api)
target_compile_features(sim_qvfr_ac PRIVATE cxx_std_17)
target_compile_definitions(sim_qvfr_ac PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(sim_qvfr_ac PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sim_qvfr_ac PRIVATE d3dcompiler dxgi shell32 ole32 uuid)  # W0's self-check shaders (Windows' own DLL); W3's VRAM cap; 0.9.0's setup check (Documents)
set_target_properties(sim_qvfr_ac PROPERTIES OUTPUT_NAME sim-qvfr-ac
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/mods/ac)
sim_qvfr_version_info(sim_qvfr_ac sim-qvfr-ac.dll VFT_DLL "Sim-QVFR game mod: Assetto Corsa (experimental)")
sim_qvfr_public_pdb(sim_qvfr_ac)
# Its mod.json and settings.json beside it at every build (a change to either alone, with no DLL to relink, still
# reaches the build folder: a POST_BUILD step would miss it).
add_custom_target(sim_qvfr_ac_files ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:sim_qvfr_ac>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/ac/mod.json
          $<TARGET_FILE_DIR:sim_qvfr_ac>/mod.json
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/src/games/ac/settings.json
          $<TARGET_FILE_DIR:sim_qvfr_ac>/settings.json
  VERBATIM)
add_dependencies(sim_qvfr sim_qvfr_ac sim_qvfr_ac_files)

# Offline check of the layer chain (tests/layer_chain_test.cpp): it negotiates the built sim-qvfr.dll.
sim_qvfr_test(layer_chain_test tests/layer_chain_test.cpp)
target_include_directories(layer_chain_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(layer_chain_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(layer_chain_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(layer_chain_test PRIVATE sim_qvfr_core)
add_dependencies(layer_chain_test sim_qvfr)
# Offline check of the layer's implicit start and the gate that keeps it inert elsewhere (tests/implicit_start_test.cpp):
# it negotiates the built sim-qvfr.dll in copies of the test program named after games.
sim_qvfr_test(implicit_start_test tests/implicit_start_test.cpp)
target_include_directories(implicit_start_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(implicit_start_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(implicit_start_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(implicit_start_test PRIVATE sim_qvfr_core)
add_dependencies(implicit_start_test sim_qvfr)

# Offline check of the D3D12 swapchain-write trace on a WARP device (tests/d3d12_trace_test.cpp).
sim_qvfr_test(d3d12_trace_test tests/d3d12_trace_test.cpp)
target_include_directories(d3d12_trace_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(d3d12_trace_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(d3d12_trace_test PRIVATE sim_qvfr_core)

# Offline check of the re-emission probe (API-level QVFR gate G5) on a WARP device (tests/replay_probe_test.cpp).
sim_qvfr_test(replay_probe_test tests/replay_probe_test.cpp)
target_include_directories(replay_probe_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(replay_probe_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(replay_probe_test PRIVATE sim_qvfr_core)

# Offline check of ACE's fingerprints: the root signature matcher and the gate (tests/ace_fingerprint_test.cpp).
sim_qvfr_test(ace_fingerprint_test tests/ace_fingerprint_test.cpp)
target_include_directories(ace_fingerprint_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(ace_fingerprint_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_fingerprint_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ace_fingerprint_test PRIVATE sim_qvfr_core)

# Offline check of the focus depth replay (API-level QVFR step R1) on a WARP device (tests/replay_focus_test.cpp).
sim_qvfr_test(replay_focus_test tests/replay_focus_test.cpp)
target_include_directories(replay_focus_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(replay_focus_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(replay_focus_test PRIVATE sim_qvfr_core)

# Offline check of the quad compositor on a WARP device (tests/compositor_test.cpp).
sim_qvfr_test(compositor_test tests/compositor_test.cpp)
target_include_directories(compositor_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(compositor_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(compositor_test PRIVATE sim_qvfr_core)

# Offline check of the SSR resample on a WARP device (tests/view_resample_test.cpp).
sim_qvfr_test(view_resample_test tests/view_resample_test.cpp)
target_include_directories(view_resample_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(view_resample_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(view_resample_test PRIVATE sim_qvfr_core d3d11)

# Offline check of the depth probe on a WARP device (tests/depth_probe_test.cpp).
sim_qvfr_test(depth_probe_test tests/depth_probe_test.cpp)
target_include_directories(depth_probe_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(depth_probe_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(depth_probe_test PRIVATE sim_qvfr_core d3d11)

# Offline check of the second-view vertex shader edit on a WARP device (tests/dxbc_patch_test.cpp).
# Offline check of the copy guard (tests/d3d11_copy_guard_test.cpp).
sim_qvfr_test(d3d11_copy_guard_test tests/d3d11_copy_guard_test.cpp)
target_include_directories(d3d11_copy_guard_test PRIVATE src)
target_compile_definitions(d3d11_copy_guard_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(d3d11_copy_guard_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(d3d11_copy_guard_test PRIVATE sim_qvfr_core d3d11)

# Offline check of Direct3D's debug layer on a game's device (tests/d3d11_debug_test.cpp).
sim_qvfr_test(d3d11_debug_test tests/d3d11_debug_test.cpp)
target_include_directories(d3d11_debug_test PRIVATE src)
target_compile_definitions(d3d11_debug_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(d3d11_debug_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(d3d11_debug_test PRIVATE sim_qvfr_core d3d11)

# Offline check of the GPU progress marks on WARP (tests/gpu_marks_test.cpp).
sim_qvfr_test(gpu_marks_test tests/gpu_marks_test.cpp)
target_include_directories(gpu_marks_test PRIVATE src)
target_compile_definitions(gpu_marks_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(gpu_marks_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(gpu_marks_test PRIVATE sim_qvfr_core d3d11)

# Offline check of the DXIL edits by semantics (gate F0 of the four-view stereo route): fixtures compiled with dxcompiler,
# validated with dxil.dll, drawn on WARP (tests/dxil_rewrite_test.cpp).
# The D3D12 multi-view service (gate F1a): its pure parts, the root signature append, the twin cache, and the service
# end to end on WARP (a room texture's second slice, a stereo draw made twice into it) (tests/multiview/).
# Frame generation's inputs from the D3D12 multi-view service: its pure rules, and [experiment] framegen_msaa_vectors's
# pre-flight through the service's own hooks on WARP (tests/d3d12_multiview_framegen_test.cpp).
sim_qvfr_test(d3d12_multiview_framegen_test tests/d3d12_multiview_framegen_test.cpp)
target_include_directories(d3d12_multiview_framegen_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_link_libraries(d3d12_multiview_framegen_test PRIVATE sim_qvfr_core d3d12 dxgi)
# [experiment] ace_msaa_vectors_log's rules: the read-back slots' stamps, the viewport's eye, the reasons table
# (tests/msaa_vectors_log_test.cpp; recon: framegen/ace-msaa-vectors).
sim_qvfr_test(msaa_vectors_log_test tests/msaa_vectors_log_test.cpp)
target_include_directories(msaa_vectors_log_test PRIVATE src)
# [experiment] framegen_msaa_vectors: the proof, the camera's vectors against the paced warp's head motion, both GPU
# passes on WARP (tests/msaa_vectors_test.cpp; recon: framegen/ace-msaa-vectors).
sim_qvfr_test(msaa_vectors_test tests/msaa_vectors_test.cpp)
target_include_directories(msaa_vectors_test PRIVATE src)
target_compile_definitions(msaa_vectors_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(msaa_vectors_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(msaa_vectors_test PRIVATE d3d12 dxgi d3dcompiler)
# [experiment] ace_object_motion_log: the block rules and the recorder through the hooks on WARP
# (tests/object_motion_test.cpp; recon: ace/object-motion).
sim_qvfr_test(object_motion_test tests/object_motion_test.cpp)
target_include_directories(object_motion_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(object_motion_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(object_motion_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(object_motion_test PRIVATE sim_qvfr_core d3d12 dxgi d3dcompiler)
# [experiment] ace_object_motion through the real d3d12_volumes::apply(), as pixels: scene 1 (motion).
sim_qvfr_test(object_volumes_motion_test tests/object_volumes_pixels.cpp)
target_include_directories(object_volumes_motion_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(object_volumes_motion_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX OVP_SCENE=1)
target_compile_options(object_volumes_motion_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(object_volumes_motion_test PRIVATE sim_qvfr_core d3d12 dxgi d3dcompiler)
# [experiment] ace_object_motion through the real d3d12_volumes::apply(), as pixels: scene 2 (head).
sim_qvfr_test(object_volumes_head_test tests/object_volumes_pixels.cpp)
target_include_directories(object_volumes_head_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(object_volumes_head_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX OVP_SCENE=2)
target_compile_options(object_volumes_head_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(object_volumes_head_test PRIVATE sim_qvfr_core d3d12 dxgi d3dcompiler)
# [experiment] ace_object_motion through the real d3d12_volumes::apply(), as pixels: scene 3 (wheel).
sim_qvfr_test(object_volumes_wheel_test tests/object_volumes_pixels.cpp)
target_include_directories(object_volumes_wheel_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(object_volumes_wheel_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX OVP_SCENE=3)
target_compile_options(object_volumes_wheel_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(object_volumes_wheel_test PRIVATE sim_qvfr_core d3d12 dxgi d3dcompiler)
# [experiment] ace_object_motion through the real d3d12_volumes::apply(), as pixels: scene 4 (cars).
sim_qvfr_test(object_volumes_cars_test tests/object_volumes_pixels.cpp)
target_include_directories(object_volumes_cars_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(object_volumes_cars_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX OVP_SCENE=4)
target_compile_options(object_volumes_cars_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(object_volumes_cars_test PRIVATE sim_qvfr_core d3d12 dxgi d3dcompiler)
# [experiment] ace_object_motion through the real d3d12_volumes::apply(), as pixels: scene 5 (worlds about the camera now).
sim_qvfr_test(object_volumes_relative_test tests/object_volumes_pixels.cpp)
target_include_directories(object_volumes_relative_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(object_volumes_relative_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX OVP_SCENE=5)
target_compile_options(object_volumes_relative_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(object_volumes_relative_test PRIVATE sim_qvfr_core d3d12 dxgi d3dcompiler)
target_compile_definitions(d3d12_multiview_framegen_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(d3d12_multiview_framegen_test PRIVATE /W4 /permissive- /utf-8)
# The focus views' home beyond slice 1 (report only): its pure rules (tests/focus_home_test.cpp).
sim_qvfr_test(focus_home_test tests/focus_home_test.cpp)
target_include_directories(focus_home_test PRIVATE src)
target_compile_definitions(focus_home_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(focus_home_test PRIVATE /W4 /permissive- /utf-8)
# Where a room texture's focus views are stored (the focus store): subresources and views (tests/focus_store_test.cpp).
sim_qvfr_test(focus_store_test tests/focus_store_test.cpp)
target_include_directories(focus_store_test PRIVATE src)
target_compile_definitions(focus_store_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(focus_store_test PRIVATE /W4 /permissive- /utf-8)
# Its files are tests/multiview/ (main.cpp first: the one test program reads its entry from the first source); they
# share one failure count (SIM_QVFR_TEST_SHARED_COUNT, tests/test_util.h).
sim_qvfr_test(d3d12_multiview_test tests/multiview/main.cpp tests/multiview/logic_pure.cpp tests/multiview/post_logic.cpp tests/multiview/dlss_root_logic.cpp tests/multiview/focus_aa_logic.cpp tests/multiview/focus_aa_jitter_fsr.cpp tests/multiview/warp_shared_logic.cpp tests/multiview/ghost_mask_cache.cpp tests/multiview/screen_mask_run.cpp tests/multiview/screen_mask_ao.cpp tests/multiview/screen_tiles_run.cpp tests/multiview/screen_reads_run.cpp tests/multiview/live_eyes_dlaa_quality.cpp tests/multiview/live_consts_dispatch.cpp tests/multiview/live_copy_holds.cpp tests/multiview/live_mirror.cpp tests/multiview/live_ahead.cpp tests/multiview/focus_hold.cpp tests/multiview/focus_corners.cpp tests/multiview/live_rows_queue.cpp tests/multiview/live_exposure.cpp tests/multiview/live_specks.cpp tests/multiview/msaa_census.cpp tests/multiview/leave_out_logic.cpp tests/multiview/sky_eye_logic.cpp tests/multiview/sky_eye_run.cpp tests/multiview/framegen_maker_run.cpp tests/multiview/service.cpp)
target_include_directories(d3d12_multiview_test PRIVATE src tests ${THIRD_PARTY}/openxr/include)
target_compile_definitions(d3d12_multiview_test PRIVATE SIM_QVFR_TEST_SHARED_COUNT UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(d3d12_multiview_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(d3d12_multiview_test PRIVATE sim_qvfr_core d3d12 dxgi)
# The multi-view at a process's end: children that exit holding a game texture in its globals (recon:
# ace/multiview-exit-crash; tests/d3d12_multiview_exit_test.cpp).
sim_qvfr_test(d3d12_multiview_exit_test tests/d3d12_multiview_exit_test.cpp)
target_include_directories(d3d12_multiview_exit_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(d3d12_multiview_exit_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(d3d12_multiview_exit_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(d3d12_multiview_exit_test PRIVATE sim_qvfr_core d3d12 dxgi)
# The multi-view service's GPU profile (mv12_gpu_profile): its phase cycle and filters, its timestamps read on WARP
# (tests/d3d12_multiview_gpu_profile_test.cpp).
sim_qvfr_test(d3d12_multiview_gpu_profile_test tests/d3d12_multiview_gpu_profile_test.cpp)
target_include_directories(d3d12_multiview_gpu_profile_test PRIVATE src)
target_compile_definitions(d3d12_multiview_gpu_profile_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(d3d12_multiview_gpu_profile_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(d3d12_multiview_gpu_profile_test PRIVATE sim_qvfr_core d3d12 dxgi)
sim_qvfr_test(dxil_rewrite_test tests/dxil_rewrite_test.cpp)
target_include_directories(dxil_rewrite_test PRIVATE src)
target_compile_definitions(dxil_rewrite_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(dxil_rewrite_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(dxil_rewrite_test PRIVATE sim_qvfr_core d3d12 dxgi)
# The screen-tile rules and the focus twin's live tile fix (tests/dxil_rewrite_tiles_test.cpp).
sim_qvfr_test(dxil_rewrite_tiles_test tests/dxil_rewrite_tiles_test.cpp)
target_include_directories(dxil_rewrite_tiles_test PRIVATE src)
target_compile_definitions(dxil_rewrite_tiles_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(dxil_rewrite_tiles_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(dxil_rewrite_tiles_test PRIVATE sim_qvfr_core)
# The sky eye fix's shapes: a ray grid's writer, the eye's screen UV and the samples at it (tests/dxil_rewrite_sky_test.cpp).
sim_qvfr_test(dxil_rewrite_sky_test tests/dxil_rewrite_sky_test.cpp)
target_include_directories(dxil_rewrite_sky_test PRIVATE src)
target_compile_definitions(dxil_rewrite_sky_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(dxil_rewrite_sky_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(dxil_rewrite_sky_test PRIVATE sim_qvfr_core)
sim_qvfr_test(dxbc_patch_test tests/dxbc_patch_test.cpp)
target_include_directories(dxbc_patch_test PRIVATE src)
target_compile_definitions(dxbc_patch_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(dxbc_patch_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(dxbc_patch_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Check of what a detour like LMU's car hooks costs per call (tests/car_hook_cost_check.cpp): not in the suite (no _test
# suffix; a measurement on a WARP device).
sim_qvfr_test(car_hook_cost_check tests/car_hook_cost_check.cpp)
target_include_directories(car_hook_cost_check PRIVATE src ${THIRD_PARTY}/minhook/include)
target_compile_definitions(car_hook_cost_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(car_hook_cost_check PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(car_hook_cost_check PRIVATE minhook d3d11)

# Hardware check of NVIDIA single-pass stereo with converted shaders (tests/nvapi_stereo_check.cpp): not in the suite
# (no _test suffix; needs an NVIDIA GPU). Optional argument: a folder of a game's vertex shaders, kept local.
sim_qvfr_test(nvapi_stereo_check tests/nvapi_stereo_check.cpp)
target_include_directories(nvapi_stereo_check PRIVATE src)
target_compile_definitions(nvapi_stereo_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(nvapi_stereo_check PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(nvapi_stereo_check PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Hardware check of LMU's DLAA module outside the game (tests/lmu_dlss_check.cpp): not in the suite, NGX SDK builds only.
if(SIM_QVFR_NGX)
  sim_qvfr_test(lmu_dlss_check tests/lmu_dlss_check.cpp)
  target_include_directories(lmu_dlss_check PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(lmu_dlss_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(lmu_dlss_check PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(lmu_dlss_check PRIVATE sim_qvfr_core d3d11)
  # The lights' glow under DLSS: bloom kept, strobe, spread (tests/lmu_glow_check.cpp), and what its lower exposure
  # costs the rest of the picture (tests/dlss_exposure_check.cpp); its trail behind other cars (tests/lmu_glow_trail_check.cpp).
  foreach(glow_check lmu_glow_check dlss_exposure_check lmu_glow_trail_check)
    sim_qvfr_test(${glow_check} tests/${glow_check}.cpp)
    target_include_directories(${glow_check} PRIVATE src ${THIRD_PARTY}/openxr/include)
    target_compile_definitions(${glow_check} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(${glow_check} PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(${glow_check} PRIVATE sim_qvfr_core d3d11 d3dcompiler)
  endforeach()
endif()

# Hardware check of the upscaler service with the real NGX and FSR (tests/upscale_service_check.cpp): not in the suite,
# NGX SDK builds only; needs an NVIDIA RTX GPU (and AMD's FSR DLLs beside the layer for its FSR half).
#   build\Release\sim_qvfr_tests.exe upscale_service_check [folder with nvngx_dlss.dll] [frames]
if(SIM_QVFR_NGX)
  sim_qvfr_test(upscale_service_check tests/upscale_service_check.cpp)
  target_include_directories(upscale_service_check PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(upscale_service_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(upscale_service_check PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(upscale_service_check PRIVATE sim_qvfr_core d3d11)
endif()

# Hardware check of DLSS-NR on the views (tests/nr_views_check.cpp): not in the suite, NGX SDK builds only; needs the
# player's own nvngx_dlssnr.dll.
if(SIM_QVFR_NGX)
  sim_qvfr_test(nr_views_check tests/nr_views_check.cpp)
  target_include_directories(nr_views_check PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(nr_views_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(nr_views_check PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(nr_views_check PRIVATE sim_qvfr_core d3d11)
endif()

# Hardware check of DLSS called by us through NGX on D3D11 (tests/ngx_dlss_check.cpp): not in the suite, and built only
# with the NGX SDK (NGX_SDK_DIR above).
if(SIM_QVFR_NGX)
  sim_qvfr_test(ngx_dlss_check tests/ngx_dlss_check.cpp)
  target_include_directories(ngx_dlss_check PRIVATE "${NGX_SDK_DIR}/include")
  target_compile_definitions(ngx_dlss_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(ngx_dlss_check PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(ngx_dlss_check PRIVATE d3d11
    debug "${NGX_SDK_DIR}/nvsdk_ngx_s_dbg.lib" optimized "${NGX_SDK_DIR}/nvsdk_ngx_s.lib")
endif()

# Hardware regression check of LMU's dash screen under DLSS, the product's dash digits against nothing and the first
# design (tests/ngx_dash_check.cpp): not in the suite (an RTX GPU and nvngx_dlss.dll), NGX SDK builds only.
if(SIM_QVFR_NGX)
  sim_qvfr_test(ngx_dash_check tests/ngx_dash_check.cpp)
  target_include_directories(ngx_dash_check PRIVATE src "${NGX_SDK_DIR}/include")
  target_compile_definitions(ngx_dash_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(ngx_dash_check PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(ngx_dash_check PRIVATE sim_qvfr_core d3d11 d3dcompiler
    debug "${NGX_SDK_DIR}/nvsdk_ngx_s_dbg.lib" optimized "${NGX_SDK_DIR}/nvsdk_ngx_s.lib")
endif()

# Hardware check of NVIDIA's DLSS neural rendering runtime (nvngx_dlssnr.dll) called by us on D3D12
# (tests/ngx_dlssnr_check.cpp): not in the suite, NGX SDK builds only; the DLL is the player's, never in this repository.
if(SIM_QVFR_NGX)
  sim_qvfr_test(ngx_dlssnr_check tests/ngx_dlssnr_check.cpp)
  target_include_directories(ngx_dlssnr_check PRIVATE "${NGX_SDK_DIR}/include")
  target_compile_definitions(ngx_dlssnr_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(ngx_dlssnr_check PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(ngx_dlssnr_check PRIVATE d3d12 dxgi
    debug "${NGX_SDK_DIR}/nvsdk_ngx_s_dbg.lib" optimized "${NGX_SDK_DIR}/nvsdk_ngx_s.lib")
endif()

# Hardware check of the D3D12 multi-view route's focus DLSS outside any game, debug layer and GPU-based validation on
# (tests/ngx_focus_check.cpp): not in the suite, NGX SDK builds only; its NGX steps need an NVIDIA RTX.
if(SIM_QVFR_NGX)
  sim_qvfr_test(ngx_focus_check tests/ngx_focus_check.cpp)
  target_include_directories(ngx_focus_check PRIVATE "${NGX_SDK_DIR}/include" src)
  target_compile_definitions(ngx_focus_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(ngx_focus_check PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(ngx_focus_check PRIVATE d3d12 dxgi minhook
    debug "${NGX_SDK_DIR}/nvsdk_ngx_s_dbg.lib" optimized "${NGX_SDK_DIR}/nvsdk_ngx_s.lib")
endif()

# Offline check of LMU's MVR probe on a WARP device (tests/lmu_mvr_probe_test.cpp).
sim_qvfr_test(lmu_mvr_probe_test tests/lmu_mvr_probe_test.cpp)
target_include_directories(lmu_mvr_probe_test PRIVATE src)
target_compile_definitions(lmu_mvr_probe_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_mvr_probe_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_mvr_probe_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The multi-view service's backend rule (tests/mvr_backend_rule_test.cpp, src/engine/mvr_backend_rule.h): NVIDIA's
# multi-view rendering on RTX 20 or newer only, instancing otherwise; the keys multi_view_software and
# multi_view_force_nvidia; an RTX's choice as before.
sim_qvfr_test(mvr_backend_rule_test tests/mvr_backend_rule_test.cpp)
target_include_directories(mvr_backend_rule_test PRIVATE src)
target_compile_options(mvr_backend_rule_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of an object pointed at a vtable copy, on a WARP device (tests/object_vtable_test.cpp).
sim_qvfr_test(object_vtable_test tests/object_vtable_test.cpp)
target_include_directories(object_vtable_test PRIVATE src)
target_compile_definitions(object_vtable_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(object_vtable_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(object_vtable_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of the SCS games' eye-pass probe and the D3D11 context hooks on a WARP device (tests/scs_pass_probe_test.cpp).
sim_qvfr_test(scs_pass_probe_test tests/scs_pass_probe_test.cpp)
target_include_directories(scs_pass_probe_test PRIVATE src)
target_compile_definitions(scs_pass_probe_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(scs_pass_probe_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(scs_pass_probe_test PRIVATE sim_qvfr_core d3d11)

# Offline check of the SCS games' corner (their API-level QVFR) on a WARP device (tests/scs_corner_test.cpp).
sim_qvfr_test(scs_corner_test tests/scs_corner_test.cpp)
target_include_directories(scs_corner_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(scs_corner_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(scs_corner_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(scs_corner_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of the SCS games' depth terms from a scene matrix (tests/scs_fixation_test.cpp).
sim_qvfr_test(scs_fixation_test tests/scs_fixation_test.cpp)
target_include_directories(scs_fixation_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(scs_fixation_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(scs_fixation_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(scs_fixation_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of the SCS games' DLSS probe's matrix reading (tests/scs_dlss_probe_test.cpp).
sim_qvfr_test(scs_dlss_probe_test tests/scs_dlss_probe_test.cpp)
target_include_directories(scs_dlss_probe_test PRIVATE src)
target_compile_definitions(scs_dlss_probe_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(scs_dlss_probe_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(scs_dlss_probe_test PRIVATE sim_qvfr_core)

# Offline check of the SCS games' own DLSS: the chain's fingerprints, the game's jitter tracked, the vectors' maths (tests/scs_dlss_test.cpp).
sim_qvfr_test(scs_dlss_test tests/scs_dlss_test.cpp)
target_include_directories(scs_dlss_test PRIVATE src)
target_compile_definitions(scs_dlss_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(scs_dlss_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(scs_dlss_test PRIVATE sim_qvfr_core)

# Offline check of the game FSR watch: desc chains, what is logged, ours told apart, detours passing calls through
# untouched on this program's own stub exports (tests/game_fsr_watch_test.cpp).
set(_game_fsr_watch_sources tests/game_fsr_watch_test.cpp)
if(SIM_QVFR_ACE_AS_MOD)  # (else the core holds the watch already)
  list(APPEND _game_fsr_watch_sources src/probe/game_fsr.cpp)
endif()
sim_qvfr_test(game_fsr_watch_test ${_game_fsr_watch_sources})
target_include_directories(game_fsr_watch_test PRIVATE src)
target_compile_definitions(game_fsr_watch_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(game_fsr_watch_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(game_fsr_watch_test PRIVATE sim_qvfr_core d3d12)
if(SIM_QVFR_FFX)  # the mirrored layouts checked against AMD's headers
  target_include_directories(game_fsr_watch_test PRIVATE
    "${FFX_SDK_DIR}/Kits/FidelityFX/api/include" "${FFX_SDK_DIR}/Kits/FidelityFX/upscalers/include")
  target_compile_definitions(game_fsr_watch_test PRIVATE SIM_QVFR_FFX)
endif()
# Offline check of the mirror heap's bookkeeping: our reserved blocks and CopyDescriptors' runs (tests/ace_mirror_test.cpp).
sim_qvfr_test(ace_mirror_test tests/ace_mirror_test.cpp)
target_include_directories(ace_mirror_test PRIVATE src)
target_compile_options(ace_mirror_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of ACE's focus screen-space shadow: replay_screen_shadow, the resample's mapping, its shaders compiled
# with both pass-constant layouts (tests/ace_screen_shadow_test.cpp).
sim_qvfr_test(ace_screen_shadow_test tests/ace_screen_shadow_test.cpp)
target_include_directories(ace_screen_shadow_test PRIVATE src)
target_compile_definitions(ace_screen_shadow_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_screen_shadow_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ace_screen_shadow_test PRIVATE d3dcompiler dxguid)
# Offline check of the focus shadow's jitter: kShadowShader's mode 1 gives the matrix the focus views' jitter, mode 2
# keeps ACE's, on a WARP device with both normals layouts (tests/ace_shadow_jitter_test.cpp).
sim_qvfr_test(ace_shadow_jitter_test tests/ace_shadow_jitter_test.cpp)
target_include_directories(ace_shadow_jitter_test PRIVATE src)
target_compile_definitions(ace_shadow_jitter_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_shadow_jitter_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ace_shadow_jitter_test PRIVATE d3d12 dxgi d3dcompiler dxguid)
# Offline check of which command signatures the focus replays leave out: compute, not draws (tests/ace_indirect_kind_test.cpp).
sim_qvfr_test(ace_indirect_kind_test tests/ace_indirect_kind_test.cpp)
target_include_directories(ace_indirect_kind_test PRIVATE src)
target_compile_definitions(ace_indirect_kind_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_indirect_kind_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of the shader container name rules: a DXIL metadata string at any bit, whole names, only in the parts
# that hold names, bad part tables; 0.9's sky digest (tests/ace_shader_names_test.cpp).
sim_qvfr_test(ace_shader_names_test tests/ace_shader_names_test.cpp)
target_include_directories(ace_shader_names_test PRIVATE src)
target_compile_options(ace_shader_names_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of the DRED op naming: the running op after a list's SetMarkers, a focus replay's op table
# (tests/dred_ops_test.cpp).
sim_qvfr_test(dred_ops_test tests/dred_ops_test.cpp)
target_include_directories(dred_ops_test PRIVATE src)
target_compile_definitions(dred_ops_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(dred_ops_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of the report pictures' frames, shrink and byte budget (tests/report_images_test.cpp).
sim_qvfr_test(report_images_test tests/report_images_test.cpp)
target_include_directories(report_images_test PRIVATE src)
target_compile_definitions(report_images_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(report_images_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of the API path's depth terms from a focus view's inverse projection (tests/ace_fixation_test.cpp).
sim_qvfr_test(ace_fixation_test tests/ace_fixation_test.cpp)
target_include_directories(ace_fixation_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(ace_fixation_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_fixation_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ace_fixation_test PRIVATE sim_qvfr_core)

# Offline check of frame generation's copy rules for ACE: formats, staged depth, the jitter (tests/ace_framegen_copy_test.cpp).
# ACE's multi-view DLAA notice: its rule (tests/ace_dlaa_notice_test.cpp).
sim_qvfr_test(ace_dlaa_notice_test tests/ace_dlaa_notice_test.cpp)
target_include_directories(ace_dlaa_notice_test PRIVATE src)
target_compile_definitions(ace_dlaa_notice_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_dlaa_notice_test PRIVATE /W4 /permissive- /utf-8)
# ACE's own FSR handed to the core's focus AA (ace_focus_fsr): its eye, conversion, gate, switches (tests/ace_fsr_focus_test.cpp).
sim_qvfr_test(ace_fsr_focus_test tests/ace_fsr_focus_test.cpp)
target_include_directories(ace_fsr_focus_test PRIVATE src)
target_compile_definitions(ace_fsr_focus_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_fsr_focus_test PRIVATE /W4 /permissive- /utf-8)
# Live eyes' pure rules: the region, its viewports, the settle, the holds (tests/ace_live_eyes_test.cpp).
sim_qvfr_test(ace_live_eyes_test tests/ace_live_eyes_test.cpp)
target_include_directories(ace_live_eyes_test PRIVATE src)
target_compile_definitions(ace_live_eyes_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_live_eyes_test PRIVATE /W4 /permissive- /utf-8)
# The four views under MSAA: the resolve census table, the trial switches (tests/ace_msaa_diag_test.cpp).
sim_qvfr_test(ace_msaa_diag_test tests/ace_msaa_diag_test.cpp)
target_include_directories(ace_msaa_diag_test PRIVATE src)
target_compile_definitions(ace_msaa_diag_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_msaa_diag_test PRIVATE /W4 /permissive- /utf-8)
# ACE's exposure under live eyes: the finer mip's constants and groups, the GPU patch on WARP (tests/ace_live_exposure_test.cpp).
sim_qvfr_test(ace_live_exposure_test tests/ace_live_exposure_test.cpp)
target_include_directories(ace_live_exposure_test PRIVATE src)
target_compile_definitions(ace_live_exposure_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_live_exposure_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ace_live_exposure_test PRIVATE d3d12 dxgi d3dcompiler)
# Live eyes under MSAA: the veil fix's map and the core's veil resample on WARP (tests/ace_msaa_specks_test.cpp).
sim_qvfr_test(ace_msaa_specks_test tests/ace_msaa_specks_test.cpp)
target_include_directories(ace_msaa_specks_test PRIVATE src)
target_compile_definitions(ace_msaa_specks_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_msaa_specks_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ace_msaa_specks_test PRIVATE d3d12 dxgi d3dcompiler)
# The shader compiler's files missing: the loader's line and the once-a-session notice, in child processes
# (tests/dxc_notice_test.cpp).
sim_qvfr_test(dxc_notice_test tests/dxc_notice_test.cpp)
target_include_directories(dxc_notice_test PRIVATE src)
target_compile_definitions(dxc_notice_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(dxc_notice_test PRIVATE /W4 /permissive- /utf-8)
# ACE's live eyes rules for passes outside the eyes, the held-still decision, the captured shaders (tests/ace_live_rules_test.cpp).
sim_qvfr_test(ace_live_rules_test tests/ace_live_rules_test.cpp)
target_include_directories(ace_live_rules_test PRIVATE src)
target_compile_definitions(ace_live_rules_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_live_rules_test PRIVATE /W4 /permissive- /utf-8)
# The twin workers' priority rule and the headset notice while stereo draws wait (tests/twin_boost_test.cpp).
sim_qvfr_test(twin_boost_test tests/twin_boost_test.cpp)
target_include_directories(twin_boost_test PRIVATE src)
target_compile_options(twin_boost_test PRIVATE /W4 /permissive- /utf-8)
# ACE's multi-view live focus size: the density from the asked share and the new box (tests/ace_live_focus_size_test.cpp).
sim_qvfr_test(ace_live_focus_size_test tests/ace_live_focus_size_test.cpp)
target_include_directories(ace_live_focus_size_test PRIVATE src)
target_compile_definitions(ace_live_focus_size_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_live_focus_size_test PRIVATE /W4 /permissive- /utf-8)
# ACE's focus quality: the focus views' DLSS mode debounced, our feature made again per settled change
# (tests/ace_focus_quality_test.cpp).
sim_qvfr_test(ace_focus_quality_test tests/ace_focus_quality_test.cpp)
target_include_directories(ace_focus_quality_test PRIVATE src)
target_compile_definitions(ace_focus_quality_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_focus_quality_test PRIVATE /W4 /permissive- /utf-8)
# ACE's focus mode budget: the run of 2026-12-22 replayed, reservations, caps, spares and the memory peak
# (tests/ace_focus_budget_test.cpp).
sim_qvfr_test(ace_focus_budget_test tests/ace_focus_budget_test.cpp)
target_include_directories(ace_focus_budget_test PRIVATE src)
target_compile_definitions(ace_focus_budget_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_focus_budget_test PRIVATE /W4 /permissive- /utf-8)
sim_qvfr_test(ace_framegen_copy_test tests/ace_framegen_copy_test.cpp)
target_include_directories(ace_framegen_copy_test PRIVATE src)
target_compile_definitions(ace_framegen_copy_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ace_framegen_copy_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of LMU's multi-view rendering in the eye passes on a WARP device (tests/lmu_mvr_pass_test.cpp).
sim_qvfr_test(lmu_mvr_pass_test tests/lmu_mvr_pass_test.cpp)
target_include_directories(lmu_mvr_pass_test PRIVATE src)
target_compile_definitions(lmu_mvr_pass_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_mvr_pass_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_mvr_pass_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of LMU MVR's focus post (YEBIS's copy and composite replayed for the focus view) on a WARP device
# (tests/lmu_focus_post_test.cpp).
sim_qvfr_test(lmu_focus_post_test tests/lmu_focus_post_test.cpp)
target_include_directories(lmu_focus_post_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(lmu_focus_post_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_focus_post_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_focus_post_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
sim_qvfr_test(lmu_mvr_tracker_test tests/lmu_mvr_tracker_test.cpp)
target_include_directories(lmu_mvr_tracker_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(lmu_mvr_tracker_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_mvr_tracker_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_mvr_tracker_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
sim_qvfr_test(lmu_focus_post_msaa_test tests/lmu_focus_post_msaa_test.cpp)
target_include_directories(lmu_focus_post_msaa_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(lmu_focus_post_msaa_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_focus_post_msaa_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_focus_post_msaa_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
sim_qvfr_test(lmu_focus_post_roles_test tests/lmu_focus_post_roles_test.cpp)
target_include_directories(lmu_focus_post_roles_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(lmu_focus_post_roles_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_focus_post_roles_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_focus_post_roles_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# Offline check of LMU MVR's view clip (overlays moved by the DLSS jitter kept in each view's rectangle) on a WARP device
# (tests/lmu_view_clip_test.cpp).
sim_qvfr_test(lmu_view_clip_test tests/lmu_view_clip_test.cpp)
target_include_directories(lmu_view_clip_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(lmu_view_clip_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_view_clip_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_view_clip_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of the shared D3D11 state guard on a WARP device (tests/d3d11_state_test.cpp).
sim_qvfr_test(d3d11_state_test tests/d3d11_state_test.cpp)
target_include_directories(d3d11_state_test PRIVATE src)
target_compile_definitions(d3d11_state_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(d3d11_state_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(d3d11_state_test PRIVATE d3d11 d3dcompiler)

# Offline check of the D3D11 compositor on a WARP device (tests/d3d11_compositor_test.cpp).
sim_qvfr_test(d3d11_compositor_test tests/d3d11_compositor_test.cpp)
target_include_directories(d3d11_compositor_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(d3d11_compositor_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(d3d11_compositor_test PRIVATE sim_qvfr_core d3d11)

# Night car lighting (LMU, games/lmu/car_light.h): the light table, the shading's math and the pass on a WARP
# device (tests/lmu_car_light_test.cpp).
sim_qvfr_test(lmu_car_light_test tests/lmu_car_light_test.cpp)
target_include_directories(lmu_car_light_test PRIVATE src)
target_compile_definitions(lmu_car_light_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_car_light_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_car_light_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of the compositor's sharpening (CAS) on a WARP device (tests/cas_sharpen_test.cpp).
sim_qvfr_test(cas_sharpen_test tests/cas_sharpen_test.cpp)
target_include_directories(cas_sharpen_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(cas_sharpen_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(cas_sharpen_test PRIVATE sim_qvfr_core d3d11)
# Offline check of colour correction: its settings, the headset menu's Color page and the compositor's grading on a
# WARP device (tests/color_grade_test.cpp).
sim_qvfr_test(color_grade_test tests/color_grade_test.cpp)
target_include_directories(color_grade_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(color_grade_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(color_grade_test PRIVATE /utf-8)
target_link_libraries(color_grade_test PRIVATE sim_qvfr_core d3d11)

# Offline check of the panels' D3D11 upload on a WARP device (tests/panel_upload_test.cpp).
sim_qvfr_test(panel_upload_test tests/panel_upload_test.cpp)
target_include_directories(panel_upload_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(panel_upload_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(panel_upload_test PRIVATE sim_qvfr_core d3d11)

# Offline check of the game-mod ABI (src/mod_api): a fake mod driven through its C table by PluginAdapter.
# The SDK's example mod (sdk/examples/hello), built with the SDK's own CMake helper against this repository's headers,
# so the SDK stays buildable; mod_api_test loads it. Its output is beside the build, never in the package.
set(SQVFR_SDK_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/src/mod_api)
include(${CMAKE_CURRENT_SOURCE_DIR}/sdk/cmake/SqvfrMod.cmake)
sqvfr_add_mod(hello ID hello VERSION 0.1.0 SOURCES sdk/examples/hello/hello.cpp
  MANIFEST ${CMAKE_CURRENT_SOURCE_DIR}/sdk/examples/hello/mod.json
  SETTINGS ${CMAKE_CURRENT_SOURCE_DIR}/sdk/examples/hello/settings.json)
sim_qvfr_test(mod_api_test
  tests/mod_api_test/main.cpp tests/mod_api_test/common.cpp tests/mod_api_test/structs.cpp
  tests/mod_api_test/trust.cpp tests/mod_api_test/loader.cpp tests/mod_api_test/host_table.cpp
  tests/mod_api_test/adapter.cpp tests/mod_api_test/framegen.cpp tests/mod_api_test/d3d12_multiview_append.cpp
  tests/mod_api_test/older_mods.cpp tests/mod_api_test/vectors_d3d12_older.cpp)
target_compile_definitions(mod_api_test PRIVATE "SQVFR_HELLO_DLL=L\"$<TARGET_FILE:sqvfr_mod_hello>\"")
add_dependencies(mod_api_test sqvfr_mod_hello)
# Assetto Corsa's mod (built with the SDK alone, above): mod_api_test loads it as the loader does.
target_compile_definitions(mod_api_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"")
add_dependencies(mod_api_test sim_qvfr_ac)
target_include_directories(mod_api_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(mod_api_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(mod_api_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(mod_api_test PRIVATE sim_qvfr_core d3d11 d3d12 dxgi)
if(SIM_QVFR_SCS_AS_MOD)
  target_compile_definitions(mod_api_test PRIVATE SIM_QVFR_SCS_AS_MOD)
endif()

# ABI 1's promise to mods already built (tests/sdk_abi1_compat_test.cpp): a mod compiled against the SDK's headers as they
# were frozen on 2026-12-06 (tests/sdk_abi1_snapshot_2026-12-06, a copy never edited again; never src/mod_api), loaded by
# the current core. Built like any mod (sqvfr_add_mod) with only the snapshot on its include path.
set(_sqvfr_sdk_include ${SQVFR_SDK_INCLUDE})
set(SQVFR_SDK_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/tests/sdk_abi1_snapshot_2026-12-06)
sqvfr_add_mod(abi1compat ID abi1compat VERSION 0.1.0 SOURCES tests/sdk_abi1_compat_mod.cpp
  MANIFEST ${CMAKE_CURRENT_SOURCE_DIR}/tests/sdk_abi1_compat_mod.json)
set(SQVFR_SDK_INCLUDE ${_sqvfr_sdk_include})
sim_qvfr_test(sdk_abi1_compat_test tests/sdk_abi1_compat_test.cpp)
target_compile_definitions(sdk_abi1_compat_test PRIVATE "SQVFR_ABI1_COMPAT_DLL=L\"$<TARGET_FILE:sqvfr_mod_abi1compat>\""
  "SQVFR_ABI1_COMPAT_ID=\"abi1compat\"" "SQVFR_ABI1_COMPAT_SDK=\"2026-12-06 (2.0.0's ABI)\""
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(sdk_abi1_compat_test sqvfr_mod_abi1compat)
target_include_directories(sdk_abi1_compat_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_options(sdk_abi1_compat_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sdk_abi1_compat_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# The same mod and checks against the SDK headers exactly as the v2.0.1 release shipped them
# (tests/sdk_abi1_snapshot_v2.0.1, the tag's src/mod_api files byte for byte, never edited): 2.0.1 appended to ABI 1
# (SqvfrLiveView's sharpness and grade), so the 2026-12-06 copy, identical in its ABI to 2.0.0's, no longer stands for
# every release. One more copy per release whose public headers change.
set(_sqvfr_sdk_include ${SQVFR_SDK_INCLUDE})
set(SQVFR_SDK_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/tests/sdk_abi1_snapshot_v2.0.1)
sqvfr_add_mod(abi1compat201 ID abi1compat201 VERSION 0.1.0 SOURCES tests/sdk_abi1_compat_mod.cpp
  MANIFEST ${CMAKE_CURRENT_SOURCE_DIR}/tests/sdk_abi1_compat_mod_v2.0.1.json)
target_compile_definitions(sqvfr_mod_abi1compat201 PRIVATE "SQVFR_ABI1_COMPAT_MOD_ID=\"abi1compat201\"")
set(SQVFR_SDK_INCLUDE ${_sqvfr_sdk_include})
sim_qvfr_test(sdk_abi1_compat_v2_0_1_test tests/sdk_abi1_compat_test.cpp)
target_compile_definitions(sdk_abi1_compat_v2_0_1_test PRIVATE
  "SQVFR_ABI1_COMPAT_DLL=L\"$<TARGET_FILE:sqvfr_mod_abi1compat201>\"" "SQVFR_ABI1_COMPAT_ID=\"abi1compat201\""
  "SQVFR_ABI1_COMPAT_SDK=\"v2.0.1\"" UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(sdk_abi1_compat_v2_0_1_test sqvfr_mod_abi1compat201)
target_include_directories(sdk_abi1_compat_v2_0_1_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_options(sdk_abi1_compat_v2_0_1_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sdk_abi1_compat_v2_0_1_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The multi-view twins' remap slots (tests/multi_view_slots_test.cpp): the defaults byte for byte as before, a chosen slot
# drawn on WARP.
sim_qvfr_test(multi_view_slots_test tests/multi_view_slots_test.cpp)
target_include_directories(multi_view_slots_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(multi_view_slots_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(multi_view_slots_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(multi_view_slots_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# SQVFR_MVS_KEEP_DEVICE_HOOKS (tests/multi_view_keep_hooks_test.cpp): device creation kept hooked past the first session,
# the game's later device hooked from its creation, the runtime's left alone (WARP).
sim_qvfr_test(multi_view_keep_hooks_test tests/multi_view_keep_hooks_test.cpp)
target_include_directories(multi_view_keep_hooks_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(multi_view_keep_hooks_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(multi_view_keep_hooks_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(multi_view_keep_hooks_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# SQVFR_MVS_ADOPT_EXISTING_DEVICE (tests/multi_view_adopt_test.cpp): devices made before the service installs adopted at
# the game's first call on them (D3D11's device functions hooked), the runtime's left alone, one service per call (WARP).
sim_qvfr_test(multi_view_adopt_test tests/multi_view_adopt_test.cpp)
target_include_directories(multi_view_adopt_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(multi_view_adopt_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(multi_view_adopt_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(multi_view_adopt_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The same where something got to D3D11 first (tests/multi_view_adopt_cases_test.cpp): d3d11's vtable entry overwritten
# in place by another hooker (d3d11's own function hooked from its file), a wrapper device over a real one (WARP).
sim_qvfr_test(multi_view_adopt_cases_test tests/multi_view_adopt_cases_test.cpp)
target_include_directories(multi_view_adopt_cases_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(multi_view_adopt_cases_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(multi_view_adopt_cases_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(multi_view_adopt_cases_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Texture widening (tests/texture_widen_test.cpp): SqvfrHost::texture_widen on WARP devices the multi-view service
# hooked: what matches, the widened textures drawn and read back as asked, GetDesc answering the asked size.
sim_qvfr_test(texture_widen_test tests/texture_widen_test.cpp)
target_include_directories(texture_widen_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(texture_widen_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(texture_widen_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(texture_widen_test PRIVATE sim_qvfr_core d3d11 d3dcompiler dxgi)
# reportAskedDesc at the function level (tests/texture_widen_getdesc_test.cpp): d3d11's GetDesc / GetDesc1 hooked at the
# rule's first widened creation (nothing hooked without the option), a cached pointer to the function answering the
# asked size (refused: the leak reproduced, a CSP-style pass squeezed), the other interfaces, D3D11's own use unaffected.
sim_qvfr_test(texture_widen_getdesc_test tests/texture_widen_getdesc_test.cpp)
target_include_directories(texture_widen_getdesc_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(texture_widen_getdesc_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(texture_widen_getdesc_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(texture_widen_getdesc_test PRIVATE sim_qvfr_core d3d11 d3dcompiler dxgi)

# The MS-dims twin (tests/ms_dims_twin_test.cpp): dxbc::add_ms_dims on synthetic shaders and on WARP (Assetto Corsa's
# depth copy on a widened depth reproduced exactly), the service's SQVFR_MVS_MS_DIMS_TWINS.
sim_qvfr_test(ms_dims_twin_test tests/ms_dims_twin_test.cpp)
target_include_directories(ms_dims_twin_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(ms_dims_twin_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ms_dims_twin_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ms_dims_twin_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The sample-scale twin and the resource record (tests/sample_scale_twin_test.cpp): dxbc::add_sample_scale and
# dxbc::shader_resources on synthetic shaders and on WARP (a multisampled view sampled through a Texture2D declaration,
# widened: the twin reproduces the unwidened result exactly), the service's SQVFR_MVS_SAMPLE_SCALE_TWINS and
# SQVFR_MVS_SHADER_RESOURCES (off by default: nothing). With SIM_QVFR_AC_SHADER_DUMPS (a local folder of Assetto Corsa's
# dumped shaders, never in the repository) the game's own side passes too.
sim_qvfr_test(sample_scale_twin_test tests/sample_scale_twin_test.cpp)
target_include_directories(sample_scale_twin_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(sample_scale_twin_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(sample_scale_twin_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sample_scale_twin_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# A game's shaders against the twins at a chosen remap slot (tests/multi_view_census_check.cpp): not in the suite (no _test
# suffix); its arguments are folders of a game's shader bytecode, kept local.
sim_qvfr_test(multi_view_census_check tests/multi_view_census_check.cpp)
target_include_directories(multi_view_census_check PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(multi_view_census_check PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(multi_view_census_check PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(multi_view_census_check PRIVATE sim_qvfr_core d3d11)

# Offline check of the frame records carried to the composition (tests/frame_records_test.cpp).
sim_qvfr_test(frame_records_test tests/frame_records_test.cpp)
target_include_directories(frame_records_test PRIVATE src)
target_compile_options(frame_records_test PRIVATE /W4 /permissive- /utf-8)

# Offline checks of the layer's hooks against fake runtime calls: its own swapchain images' waits, the game's swapchains
# and spaces going, live settings and the settings menu's ini writes (tests/layer_hooks_test.cpp).
sim_qvfr_test(layer_hooks_test tests/layer_hooks_test.cpp)
target_include_directories(layer_hooks_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(layer_hooks_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(layer_hooks_test PRIVATE sim_qvfr_layer)
# The layer's xrPollEvent: interaction profile changes the game could not act on held back (tests/profile_event_test.cpp).
sim_qvfr_test(profile_event_test tests/profile_event_test.cpp)
target_include_directories(profile_event_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(profile_event_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(profile_event_test PRIVATE sim_qvfr_layer)

# Offline check of turbo mode's frame loop (layer/turbo.h) against fake runtimes, alone and through the layer's
# xrWaitFrame and xrBeginFrame (tests/turbo_test.cpp).
sim_qvfr_test(turbo_test tests/turbo_test.cpp)
target_include_directories(turbo_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(turbo_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(turbo_test PRIVATE sim_qvfr_layer)
# Offline check of frame generation's pacing (layer/framegen.h) against a fake runtime on a virtual clock, and the
# layer's xrWaitFrame with [experiment] framegen=1 outside LMU (tests/framegen_test.cpp).
sim_qvfr_test(framegen_test tests/framegen_test.cpp)
target_include_directories(framegen_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(framegen_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(framegen_test PRIVATE sim_qvfr_layer)
# The paced frame generator ([experiment] framegen_engine, layer/framegen_paced/): its rules without a device
# (tests/framegen_paced_test.cpp), its warp on a WARP device against the same math on the CPU
# (tests/framegen_paced_warp_test.cpp), and the whole with its presenter and two devices against a fake runtime in real
# time (tests/framegen_paced_presenter_test.cpp).
# What the live eyes' constant patches cost a real graphics card, spread through a list of draws or together
# (tests/live_gpu_cost_test.cpp): local only, SIM_QVFR_LIVE_GPU_COST=1; skipped otherwise.
sim_qvfr_test(live_gpu_cost_test tests/live_gpu_cost_test.cpp)
target_compile_definitions(live_gpu_cost_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(live_gpu_cost_test PRIVATE d3d12 dxgi d3dcompiler)
# The layer's marks around its calls into the OpenXR runtime against a fake runtime (tests/runtime_mark_test.cpp).
sim_qvfr_test(runtime_mark_test tests/runtime_mark_test.cpp)
target_include_directories(runtime_mark_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(runtime_mark_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(runtime_mark_test PRIVATE sim_qvfr_layer)
# The game's frame and swapchain calls' threads ([experiment] frame_threads_log, tests/frame_threads_test.cpp).
sim_qvfr_test(frame_threads_test tests/frame_threads_test.cpp)
target_include_directories(frame_threads_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(frame_threads_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(frame_threads_test PRIVATE sim_qvfr_layer)
foreach(_paced framegen_paced_test framegen_paced_warp_test framegen_paced_presenter_test)
  sim_qvfr_test(${_paced} tests/${_paced}.cpp)
  target_include_directories(${_paced} PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(${_paced} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_link_libraries(${_paced} PRIVATE sim_qvfr_layer)
endforeach()
target_compile_definitions(framegen_paced_test PRIVATE SIM_QVFR_SHIPPED_INI="${CMAKE_CURRENT_SOURCE_DIR}/manifest/sim-qvfr.ini")
# Its D3D12 twin ([experiment] framegen_engine_d3d12, layer/framegen_paced_d3d12/): its rules without a device
# (tests/framegen_paced_d3d12_test.cpp), and the whole on a WARP device with the debug layer against a fake D3D12 runtime
# in real time, each check with its planted defect (tests/framegen_paced_d3d12_presenter_test.cpp). Its warp against the
# D3D11 one, scene for scene with the same inputs on WARP devices, the D3D12 debug layer on, each comparison with its
# planted defect (tests/framegen_paced_d3d12_warp_test.cpp). Its picture's choices per frame and the lease on the core's
# input rings, on a WARP device (tests/framegen_paced_d3d12_picture_test.cpp). The generated pictures through the whole
# hook-up, from a made-up mod's vectors to the pictures read back, each check with its planted defect
# (tests/framegen_paced_d3d12_hookup_test.cpp). Its optical flow on WARP against D3D11's flow_cs, with a fake unit that
# refuses at each step or never signals, each check with its planted defect; NVIDIA's unit on the card only with
# SIM_QVFR_NVOF_CARD=1 (tests/framegen_paced_d3d12_flow_test.cpp). Its stand-ins never taken for the game's targets by
# the multi-view service with its real hooks on (tests/framegen_paced_d3d12_rooms_test.cpp). A game's dumps
# (framegen_paced_dump) replayed with SQVFR_PACED_DUMP_DIR, skipped without (tests/framegen_paced_d3d12_dump_replay_test.cpp).
foreach(_paced12 framegen_paced_d3d12_test framegen_paced_d3d12_presenter_test framegen_paced_d3d12_warp_test
        framegen_paced_d3d12_picture_test framegen_paced_d3d12_hookup_test framegen_paced_d3d12_sizes_test
        framegen_paced_d3d12_flow_test framegen_paced_d3d12_rooms_test framegen_paced_d3d12_thin_test
        framegen_paced_d3d12_dump_replay_test framegen_paced_d3d12_present_test)
  sim_qvfr_test(${_paced12} tests/${_paced12}.cpp)
  target_include_directories(${_paced12} PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(${_paced12} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_link_libraries(${_paced12} PRIVATE sim_qvfr_layer)
endforeach()
# Frame generation with live eyes (engine/multiview/framegen_live.h): who holds the launch size, an eye's copy from its
# list's region, sizes made on a thread of their own (never more than two alive), pure (tests/framegen_live_test.cpp).
sim_qvfr_test(framegen_live_test tests/framegen_live_test.cpp)
target_include_directories(framegen_live_test PRIVATE src)
foreach(_check verification_clock_test verification_harness_test verification_batch_test)
  sim_qvfr_test(${_check} tests/${_check}.cpp)
  target_include_directories(${_check} PRIVATE src ${THIRD_PARTY}/openxr/include)
  target_compile_definitions(${_check} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_compile_options(${_check} PRIVATE /W4 /permissive- /utf-8)
endforeach()
# Offline check of frame generation's vectors with DLSS off (engine/dlss_views.h, "vectors only") on a WARP device: the
# eyes' slots made once, the vectors not zero and the right way round (tests/framegen_vectors_test.cpp).
sim_qvfr_test(framegen_vectors_test tests/framegen_vectors_test.cpp)
target_include_directories(framegen_vectors_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(framegen_vectors_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(framegen_vectors_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The vector helper (engine/vectors_service.h, SqvfrHost::vectors_make) on a WARP device: vectors against the analytic
# answer for a camera that moves, turns and both, the head's box and removal, refusals, two purposes, the state put back
# (tests/vectors_service_test/).
sim_qvfr_test(vectors_service_test tests/vectors_service_test/main.cpp)
target_include_directories(vectors_service_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(vectors_service_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(vectors_service_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(vectors_service_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The moving volumes on D3D12 against D3D11's, the same scenes through both on WARP devices, each against the analytic
# answer and against each other (tests/vectors_volumes_d3d12_test.cpp).
sim_qvfr_test(vectors_volumes_d3d12_test tests/vectors_volumes_d3d12_test.cpp)
target_include_directories(vectors_volumes_d3d12_test PRIVATE src tests ${THIRD_PARTY}/openxr/include)
target_compile_definitions(vectors_volumes_d3d12_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(vectors_volumes_d3d12_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(vectors_volumes_d3d12_test PRIVATE sim_qvfr_core d3d11 d3d12 dxgi d3dcompiler)

# sdk/schemas/mod.schema.json against every shipped mod.json and the SDK's examples, and its optional keys
# (tools/check_mod_schema.py): only where Python with jsonschema is found at configure time.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  execute_process(COMMAND ${Python3_EXECUTABLE} -c "import jsonschema" RESULT_VARIABLE _sqvfr_jsonschema
                  OUTPUT_QUIET ERROR_QUIET)
  if(_sqvfr_jsonschema EQUAL 0)
    add_test(NAME mod_schema_test COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_mod_schema.py)
  endif()
  # tools/triage_exe.py's own string rules (which strings count as an OpenXR extension, an engine's name, a game's own
  # integrity or anti-cheat code), with their controls: only where Python has pefile, which the tool imports.
  execute_process(COMMAND ${Python3_EXECUTABLE} -c "import pefile" RESULT_VARIABLE _sqvfr_pefile
                  OUTPUT_QUIET ERROR_QUIET)
  if(_sqvfr_pefile EQUAL 0)
    add_test(NAME triage_exe_test
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/triage_exe.py --self-test)
  endif()
endif()

# The upscaler service (engine/upscale_service.h, SqvfrHost::upscale_*) on a WARP device with NGX and FSR faked: the
# state machine, the jitter's convention, the format contract's refusals, live settings, sizes settling, the state put
# back and nothing held after stop (tests/upscale_service_test.cpp).
sim_qvfr_test(upscale_service_test tests/upscale_service_test.cpp)
target_include_directories(upscale_service_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(upscale_service_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(upscale_service_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(upscale_service_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of the quad pipeline's frame flow on a WARP device against a fake runtime (tests/quad_flow_test.cpp).
sim_qvfr_test(quad_flow_test tests/quad_flow_test.cpp)
target_include_directories(quad_flow_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(quad_flow_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(quad_flow_test PRIVATE sim_qvfr_layer)
if(SIM_QVFR_ACE_AS_MOD)
  target_link_libraries(quad_flow_test PRIVATE sim_qvfr_ace_inproc)
endif()

# The output density (quad/output_density.h): the composed output at the focus views' density (tests/output_density_test.cpp).
sim_qvfr_test(output_density_test tests/output_density_test.cpp)
target_include_directories(output_density_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(output_density_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(output_density_test PRIVATE /utf-8)
target_link_libraries(output_density_test PRIVATE sim_qvfr_core)

# One eye off: the frame's layers as the runtime gets them, and the headset menu's line (tests/eye_off_test.cpp).
sim_qvfr_test(eye_off_test tests/eye_off_test.cpp)
target_include_directories(eye_off_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(eye_off_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(eye_off_test PRIVATE /utf-8)
target_link_libraries(eye_off_test PRIVATE sim_qvfr_core)

# The submission's trace: layer lines, frame shapes, motion compensator names (tests/submit_trace_test.cpp).
sim_qvfr_test(submit_trace_test tests/submit_trace_test.cpp)
target_include_directories(submit_trace_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(submit_trace_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(submit_trace_test PRIVATE /utf-8)
target_link_libraries(submit_trace_test PRIVATE sim_qvfr_core)

# Offline check of native quad views (quad/native_quad.h, layer/native_quad.cpp) against a fake runtime offering
# PRIMARY_QUAD_VARJO (tests/native_quad_test.cpp).
sim_qvfr_test(native_quad_test tests/native_quad_test.cpp)
target_include_directories(native_quad_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(native_quad_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(native_quad_test PRIVATE sim_qvfr_layer)

# Gate runs that end themselves (probe/run_exit.h): WM_CLOSE to this process's visible top-level windows only.
sim_qvfr_test(run_exit_test tests/run_exit_test.cpp)
target_include_directories(run_exit_test PRIVATE src)
target_compile_definitions(run_exit_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(run_exit_test PRIVATE sim_qvfr_core)

# LMU's focus projection (games/lmu/focus_math.h) against the projection the game builds.
sim_qvfr_test(lmu_focus_test tests/lmu_focus_test.cpp)
target_include_directories(lmu_focus_test PRIVATE src)

# LMU's car part tracking for other cars' motion vectors (games/lmu/car_motion.h): keys, slots, the frame before.
sim_qvfr_test(lmu_car_motion_test tests/lmu_car_motion_test.cpp)
target_include_directories(lmu_car_motion_test PRIVATE src)
target_link_libraries(lmu_car_motion_test PRIVATE sim_qvfr_core)

# LMU's car tracking in the eye passes on a WARP device (games/lmu/mvr_pass.h mvr_car_track): reflection, hooks, counts.
sim_qvfr_test(lmu_car_track_test tests/lmu_car_track_test.cpp)
target_include_directories(lmu_car_track_test PRIVATE src)
target_compile_definitions(lmu_car_track_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_car_track_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_car_track_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The car slot target and its pixel shader twin (other cars' motion vectors) on a WARP device (tests/lmu_car_slot_test.cpp).
sim_qvfr_test(lmu_car_slot_test tests/lmu_car_slot_test.cpp)
target_include_directories(lmu_car_slot_test PRIVATE src)
target_compile_definitions(lmu_car_slot_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_car_slot_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_car_slot_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The focus corridor's shaders (lmu_corridor_ab) on a WARP device (tests/lmu_corridor_test.cpp).
sim_qvfr_test(lmu_corridor_test tests/lmu_corridor_test.cpp)
target_include_directories(lmu_corridor_test PRIVATE src)
target_compile_definitions(lmu_corridor_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_corridor_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_corridor_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of the screens drawn as the game runs (engine/screen_changes.h: the change mask, the screen mark twin,
# the far vectors) on a WARP device (tests/screen_changes_test.cpp).
sim_qvfr_test(screen_changes_test tests/screen_changes_test.cpp)
target_include_directories(screen_changes_test PRIVATE src)
target_compile_definitions(screen_changes_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(screen_changes_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(screen_changes_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# The same inside the DLSS views module, NGX replaced by its fake (tests/screen_marks_module_test.cpp).
sim_qvfr_test(screen_marks_module_test tests/screen_marks_module_test.cpp)
target_include_directories(screen_marks_module_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(screen_marks_module_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(screen_marks_module_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(screen_marks_module_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# Offline check of LMU's dash digits (which car parts show a screen, their marks) on a WARP device
# (tests/lmu_dash_digits_test.cpp).
sim_qvfr_test(lmu_dash_digits_test tests/lmu_dash_digits_test.cpp)
target_include_directories(lmu_dash_digits_test PRIVATE src)
target_compile_definitions(lmu_dash_digits_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_dash_digits_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_dash_digits_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# The multi-view shader service's screen mark twins on a WARP device (tests/lmu_dash_probe_test.cpp).
sim_qvfr_test(lmu_dash_probe_test tests/lmu_dash_probe_test.cpp)
target_include_directories(lmu_dash_probe_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(lmu_dash_probe_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_dash_probe_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_dash_probe_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# The car slots in the eye passes on a WARP device (tests/lmu_car_slots_pass_test.cpp): target, twins, blend states.
sim_qvfr_test(lmu_car_slots_pass_test tests/lmu_car_slots_pass_test.cpp)
target_include_directories(lmu_car_slots_pass_test PRIVATE src)
target_compile_definitions(lmu_car_slots_pass_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_car_slots_pass_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_car_slots_pass_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# The maths of the DLAA inputs (engine/dlss_math.h): the FOV jitter and the depth reprojection's vectors.
sim_qvfr_test(lmu_dlss_test tests/lmu_dlss_test.cpp)
target_include_directories(lmu_dlss_test PRIVATE src)
target_compile_options(lmu_dlss_test PRIVATE /W4 /permissive- /utf-8)

# LMU's glare share (games/lmu/glare_math.h) on a WARP device: YEBIS's region, the eye's halo in the focus view at the
# same angles, the pointer walk to the texture (tests/lmu_glare_test.cpp).
sim_qvfr_test(lmu_glare_test tests/lmu_glare_test.cpp)
target_include_directories(lmu_glare_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(lmu_glare_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_glare_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_glare_test PRIVATE sim_qvfr_core d3d11)

# Offline check of the DRED device-removal report on WARP (tests/dred_test.cpp).
sim_qvfr_test(dred_test tests/dred_test.cpp)
target_include_directories(dred_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(dred_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(dred_test PRIVATE sim_qvfr_core)

# Offline check of the views4 focus outline on WARP (tests/focus_outline_test.cpp).
sim_qvfr_test(focus_outline_test tests/focus_outline_test.cpp)
target_include_directories(focus_outline_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(focus_outline_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(focus_outline_test PRIVATE sim_qvfr_core)

# Offline check of the per-pipeline pass census on WARP (tests/pass_census_test.cpp).
sim_qvfr_test(pass_census_test tests/pass_census_test.cpp)
target_include_directories(pass_census_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(pass_census_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(pass_census_test PRIVATE sim_qvfr_core)

# The clean mirror's crop: centred on the head's forward, fitted inside the eye's FOV (tests/mirror_crop_test.cpp).
sim_qvfr_test(mirror_crop_test tests/mirror_crop_test.cpp)
target_include_directories(mirror_crop_test PRIVATE src)
target_compile_options(mirror_crop_test PRIVATE /utf-8)
# The clean mirror's D3D12 slots opened on its D3D11 device, per adapter and format (tests/mirror_share_test.cpp).
sim_qvfr_test(mirror_share_test tests/mirror_share_test.cpp)
target_compile_definitions(mirror_share_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(mirror_share_test PRIVATE d3d12 d3d11 dxgi)

# Offline check of the gaze turn on ACE's row-vector view matrices (tests/focus_turn_test.cpp).
sim_qvfr_test(focus_turn_test tests/focus_turn_test.cpp)
target_include_directories(focus_turn_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(focus_turn_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# The image comparison's maths (engine/image_compare.h): LMU's measures unchanged by the move, and the cell measure the
# compare_regions service logs (tests/image_compare_test.cpp).
sim_qvfr_test(image_compare_test tests/image_compare_test.cpp)
target_include_directories(image_compare_test PRIVATE src)
target_compile_definitions(image_compare_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(image_compare_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(image_compare_test PRIVATE sim_qvfr_core d3d11)

# SqvfrHost::compare_regions on a WARP device (tests/compare_regions_test.cpp): identical regions, a brightness scale, a
# 2-pixel shift, different sizes, MSAA, the queue's bound and the release at the hooks' uninstall.
sim_qvfr_test(compare_regions_test tests/compare_regions_test.cpp)
target_include_directories(compare_regions_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(compare_regions_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(compare_regions_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(compare_regions_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of Assetto Corsa's mod probe, its pure parts: passes, the eye pass rule on a frame shaped as the stock
# game's, cbCamera's fields and the eyes' off-axis comparison (tests/ac_probe_test.cpp).
sim_qvfr_test(ac_probe_test tests/ac_probe_test.cpp)
target_include_directories(ac_probe_test PRIVATE src src/mod_api)
target_compile_options(ac_probe_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of Assetto Corsa's live eye tracker (tests/ac_tracker_test.cpp): the tracker on the game's frame shape
# (learning the side passes, the post's start, the frames that don't match), which span is which eye.
sim_qvfr_test(ac_tracker_test tests/ac_tracker_test.cpp)
target_include_directories(ac_tracker_test PRIVATE src src/mod_api)
target_compile_definitions(ac_tracker_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
  SIM_QVFR_AC_FRAMES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/ac-frames/session-20261206-184135-frames-600-1500.txt")
target_compile_options(ac_tracker_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_tracker_test PRIVATE sim_qvfr_core)

# Offline check of Assetto Corsa's W0, its pure parts (tests/ac_w0_test.cpp): settings, the room from the layout, the
# verdict line; AC's identity on this path (no features.multiView).
sim_qvfr_test(ac_w0_test tests/ac_w0_test.cpp)
target_include_directories(ac_w0_test PRIVATE src src/mod_api)
target_compile_options(ac_w0_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of Assetto Corsa's W2, its pure parts (tests/ac_w2_test.cpp): settings, the focus view's geometry and the
# twins' remap, the atlas, the colour transfer's reference fit, the compare rule and the verdict.
sim_qvfr_test(ac_w2_test tests/ac_w2_test.cpp)
target_include_directories(ac_w2_test PRIVATE src src/mod_api)
target_compile_options(ac_w2_test PRIVATE /W4 /permissive- /utf-8)

# Assetto Corsa's asked-size copies of widened multisampled textures (tests/ac_asked_copy_test.cpp, the mod's own
# src/games/ac/mod_asked_copy.cpp) on WARP: per-sample exact (RGBA16F, R8, D32), the game's PS_361 reader from a widened
# depth byte-identical to the asked-size run with the copy, the state restored, freshness, release.
sim_qvfr_test(ac_asked_copy_test tests/ac_asked_copy_test.cpp src/games/ac/mod_asked_copy.cpp)
target_include_directories(ac_asked_copy_test PRIVATE src src/mod_api)
target_compile_definitions(ac_asked_copy_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ac_asked_copy_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_asked_copy_test PRIVATE d3d11 d3dcompiler)

# Assetto Corsa's mod 0.8.1 (tests/ac_layout_probe_warp_test.cpp, the mod's own src/games/ac/mod_layout_probe.cpp): input
# layouts made before the service adopted the device, measured with the core's input echoes (SQVFR_MVS_INPUT_ECHO) on
# WARP: per-vertex, per-instance (step rate 1 and 2), an unread per-instance element, a shader reading nothing, a shader
# made before the adoption; the game's state put back; a doubled draw through each kind.
sim_qvfr_test(ac_layout_probe_warp_test tests/ac_layout_probe_warp_test.cpp src/games/ac/mod_layout_probe.cpp)
target_include_directories(ac_layout_probe_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_definitions(ac_layout_probe_warp_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ac_layout_probe_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_layout_probe_warp_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Assetto Corsa's mod on a WARP device through the core's hooks (tests/ac_w0_warp_test.cpp): W0 on a frame of the game's
# shape: the eye-size multisampled textures widened, the depth copy by its MS-dims twin, the final identical to a plain
# lower-resolution run, the self-check and the verdict.
sim_qvfr_test(ac_w0_warp_test tests/ac_w0_warp_test.cpp)
target_compile_definitions(ac_w0_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\""
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_w0_warp_test sim_qvfr_ac)
target_include_directories(ac_w0_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_w0_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_w0_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# Stage W1 (mod 0.4.0): the default variant with ac_w1=1 (the second view into the room by instancing on WARP, the eye's
# own camera): the W0 checks unchanged, the room the eye's part byte for byte, the W1 compares and verdict PASS; with
# ac_w1_pixel_twins=0 the colour compare FAILS.
sim_qvfr_test(ac_w1_warp_test tests/ac_w0_warp_test.cpp)
target_compile_definitions(ac_w1_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"" SQVFR_AC_W1=1
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_w1_warp_test sim_qvfr_ac)
target_include_directories(ac_w1_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_w1_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_w1_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# Stage W2 (mod 0.5.0): Assetto Corsa's mod with ac_w2=1 on WARP (tests/ac_w2_warp_test.cpp): an off-axis camera,
# the eyes drawn right eye first, OpenComposite's copies into swapchain images, the core's compose played (the record and
# the atlas): the eye order learned, the focus view's geometry against a render with its own projection, the colour
# transfer against the scene through the game's post, the compares and the verdict PASS.
sim_qvfr_test(ac_w2_warp_test tests/ac_w2_warp_test.cpp)
target_compile_definitions(ac_w2_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\""
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_w2_warp_test sim_qvfr_ac)
target_include_directories(ac_w2_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_w2_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_w2_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# Stage W3 (mod 0.6.0): W3's pure parts (tests/ac_w3_test.cpp): the room rule, the live size and its clamp, W3's compare
# rule on synthetic pictures (a real seam FAILS), the verdict.
sim_qvfr_test(ac_w3_test tests/ac_w3_test.cpp)
target_include_directories(ac_w3_test PRIVATE src src/mod_api)
target_compile_options(ac_w3_test PRIVATE /W4 /permissive- /utf-8)
# Stage W3 on WARP (tests/ac_w3_warp_test.cpp): a box moving every frame (records = the box drawn, the room against a
# reference per box), a live size change, a live box change, the clamp, W3's compares and verdict PASS.
sim_qvfr_test(ac_w3_warp_test tests/ac_w3_warp_test.cpp)
target_compile_definitions(ac_w3_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\""
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_w3_warp_test sim_qvfr_ac)
target_include_directories(ac_w3_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_w3_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_w3_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# 0.8.1: the same with ac_w3_box_at_eye=1: a locate after the frame's take and before eye 0's scene takes the box again
# there (the record that box, both eyes drawn with it; a locate between the eyes still kept for the next frame).
sim_qvfr_test(ac_w3b_warp_test tests/ac_w3_warp_test.cpp)
target_compile_definitions(ac_w3b_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"" SQVFR_AC_W3_BOX_AT_EYE=1
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_w3b_warp_test sim_qvfr_ac)
target_include_directories(ac_w3b_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_w3b_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_w3b_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# 0.9.4: the same with the focus mask on (a box rounded 50%): the mask drawn into each eye's depth through the mod's own
# hooks, its checks, W3's compares over the shape, and the gate's lines (mask and its control, sweep, restart, cost).
sim_qvfr_test(ac_w3m_warp_test tests/ac_w3_warp_test.cpp)
target_compile_definitions(ac_w3m_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"" SQVFR_AC_W3_MASK=1
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_w3m_warp_test sim_qvfr_ac)
target_include_directories(ac_w3m_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_w3m_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_w3m_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# 0.9.4: the off test ([experiment] qvfr_off_test=1): QVFR refused with the notice, the game drawn as stock, its stock
# numbers timed and written for the cost line.
sim_qvfr_test(ac_off_warp_test tests/ac_w3_warp_test.cpp)
target_compile_definitions(ac_off_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"" SQVFR_AC_OFF_TEST=1
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_off_warp_test sim_qvfr_ac)
target_include_directories(ac_off_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_off_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_off_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# 0.9.13, the look probe (ac_look_probe=1) in a stock launch: its numbers, a flicker window, its saves, its gate.
sim_qvfr_test(ac_look_off_warp_test tests/ac_w3_warp_test.cpp)
target_compile_definitions(ac_look_off_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"" SQVFR_AC_OFF_TEST=1
  SQVFR_AC_OFF_TEST_CORE_SKIP=1 SQVFR_AC_LOOK=1 UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_look_off_warp_test sim_qvfr_ac)
target_include_directories(ac_look_off_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_look_off_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_look_off_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# ... and as a real off-test launch goes: the core skips the mod's qvfr_start (xr_layer.cpp), the mod hears only
# instance_created, views_offered and the sessions; the stock numbers must still be timed and written.
sim_qvfr_test(ac_off_skip_warp_test tests/ac_w3_warp_test.cpp)
target_compile_definitions(ac_off_skip_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"" SQVFR_AC_OFF_TEST=1
  SQVFR_AC_OFF_TEST_CORE_SKIP=1 UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_off_skip_warp_test sim_qvfr_ac)
target_include_directories(ac_off_skip_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_off_skip_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_off_skip_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# Stage W4 (mod 0.7.0): W4's pure parts (tests/ac_w4_test.cpp): the shaders' names and roles (ac_w4_shaders), the
# chain's rule, the probe's maps, the replay check's rule, the split and the verdict.
sim_qvfr_test(ac_w4_test tests/ac_w4_test.cpp)
target_include_directories(ac_w4_test PRIVATE src src/mod_api)
target_compile_options(ac_w4_test PRIVATE /W4 /permissive- /utf-8)
# Stage W5 (mod 0.8.0): W5's pure parts (tests/ac_w5_test.cpp): its settings, the A/B's blocks, the census and the
# left-out draws, the second view's viewport for a redraw, the verdict (PASS, and CHECK on any draw left to the eye alone,
# a failed compare per backend, an A/B or refusal test that didn't happen); W4's structural rule on synthetic chain
# variants (another build of each pass, the hardware resolve, the DOF/extra-effect pass, post-processing off), and its
# fall-back reasons counted.
sim_qvfr_test(ac_w5_test tests/ac_w5_test.cpp)
target_include_directories(ac_w5_test PRIVATE src src/mod_api)
target_compile_options(ac_w5_test PRIVATE /W4 /permissive- /utf-8)
# Mod 0.9.4, the focus mask and phase 7's gate lines (tests/ac_mask_test.cpp): the mask placed into the room, its scissor,
# the compare it needs, the check's maths and its control; on WARP the core's mesh drawn with the game's state put back and
# the eye's part untouched, read back as the run reads it; the gate's lines (backends, refusal, sweep, restart, cost).
sim_qvfr_test(ac_mask_test tests/ac_mask_test.cpp)
target_include_directories(ac_mask_test PRIVATE src src/mod_api)
target_compile_definitions(ac_mask_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ac_mask_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_mask_test PRIVATE d3d11 d3dcompiler)
# Mod 0.9.7, frame generation's inputs (tests/ac_framegen_test.cpp): cbCamera's convention and its controls, the depth
# terms, the focus view's remap as the helper's postProjection against the twins', the head box's key; on WARP the
# sample-0 depth copy against the multisampled depth with the caller's state put back, the luminance copy, the check's
# grid on a known shift; the gate's maths (fg-vectors and its control, no motion, fg-on, fg-masks).
sim_qvfr_test(ac_framegen_test tests/ac_framegen_test.cpp)
target_include_directories(ac_framegen_test PRIVATE src src/mod_api)
target_compile_definitions(ac_framegen_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ac_framegen_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_framegen_test PRIVATE d3d11 d3dcompiler)
# Mod 0.9.7 on WARP through the core's hooks and its real vector helper (tests/ac_framegen_warp_test.cpp), the pre-flight
# test of the live path: cbCamera written by Map as the game writes it, a known camera move, every texel of an eye and its
# focus view against the analytic vector, the camera still giving zero, the helper's first refusals answered 0, the gate's
# lines (fg-vectors PASS, its control FAIL as it must, fg-on), ac_framegen=0 and a restarted session. The _off variant:
# [experiment] framegen=0: nothing offered, answered or asked of the helper.
foreach(_fg ac_framegen_warp_test ac_framegen_off_warp_test)
  sim_qvfr_test(${_fg} tests/ac_framegen_warp_test.cpp)
  target_compile_definitions(${_fg} PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\""
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  add_dependencies(${_fg} sim_qvfr_ac)
  target_include_directories(${_fg} PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
  target_compile_options(${_fg} PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(${_fg} PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
endforeach()
target_compile_definitions(ac_framegen_off_warp_test PRIVATE SQVFR_FG_NOT_WANTED=1)
# Mod 0.9.11, the upscaler's live path on WARP (tests/ac_dlss_warp_test.cpp) through the core's hooks, its real vector
# helper and its real upscaler service with NGX replaced by the service's fake: the four evaluations a frame in order,
# their rectangles and jitter, the result where the post reads it, the game's state, the focus views drawn smaller, the
# gates, the refusing and off sessions, frame generation on beside it.
sim_qvfr_test(ac_dlss_warp_test tests/ac_dlss_warp_test.cpp)
target_compile_definitions(ac_dlss_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\""
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_dlss_warp_test sim_qvfr_ac)
target_include_directories(ac_dlss_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_dlss_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_dlss_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# Mod 0.9.22, DLSS / FSR and frame generation as the player's features (tests/ac_player_warp.inl, on that file's game):
# an empty [mod_ac] with the player's switches on, both together in ordinary and ResolveSubresource frames, each switched
# off live, the surface gate and its CHECK, the player's DLSS off, MSAA 2x and 8x, every refusal with its line and
# notice and its control. ac_old_core_warp_test: the mod on Sim-QVFR 2.0.4's host table (plain QVFR, neither feature).
foreach(_pl ac_player_warp_test ac_old_core_warp_test)
  sim_qvfr_test(${_pl} tests/ac_dlss_warp_test.cpp)
  target_compile_definitions(${_pl} PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\""
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  add_dependencies(${_pl} sim_qvfr_ac)
  target_include_directories(${_pl} PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
  target_compile_options(${_pl} PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(${_pl} PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
endforeach()
target_compile_definitions(ac_player_warp_test PRIVATE SQVFR_AC_PLAYER=1)
target_compile_definitions(ac_old_core_warp_test PRIVATE SQVFR_AC_OLD_CORE=1)
# Mod 0.9.14, other cars' volumes, the pure parts (tests/ac_cars_test.cpp): learning from fake read-backs (cars of one
# model in a line, a second model, far one-matrix cars, the player's car; wheels, radius from speed over spin, the box from
# the hubs), contiguity and its verdict, the frame's volumes, when to learn, the fg-objects gate; 0.9.15: models of their
# own axis conventions and scale (y up, z up, 0.959) boxed from their own meshes' bounds, the floor, wheels merged over
# learnings and found by shape, a brake disc and a steering wheel left out, the bounds reader's budget.
sim_qvfr_test(ac_cars_test tests/ac_cars_test.cpp)
target_include_directories(ac_cars_test PRIVATE src src/mod_api)
target_compile_options(ac_cars_test PRIVATE /W4 /permissive- /utf-8)
# Mod 0.9.16, the stall watch (tests/ac_stall_test.cpp): a section made to sleep 300 ms named in the stall line with its
# time; nested sections counted once in the sum; with the key off nothing is timed.
sim_qvfr_test(ac_stall_test tests/ac_stall_test.cpp)
target_include_directories(ac_stall_test PRIVATE src src/mod_api)
target_compile_options(ac_stall_test PRIVATE /W4 /permissive- /utf-8)
# Mod 0.9.21, the upscaler watch and the tone-map trial's numbers (tests/ac_upscale_watch_test.cpp): a synthetic drive at
# 200 km/h judged right, against the camera two frames old judged wrong, a 500 m jump named, a standstill's changes
# counted, the FP16 round trip within its bound; on WARP (tests/ac_upscale_tonemap_warp_test.cpp) the map's passes: the
# round trip from 0.001 to 60, one L for the eye and its focus view, the control with a second level.
sim_qvfr_test(ac_upscale_watch_test tests/ac_upscale_watch_test.cpp)
target_include_directories(ac_upscale_watch_test PRIVATE src src/mod_api)
target_compile_options(ac_upscale_watch_test PRIVATE /W4 /permissive- /utf-8)
sim_qvfr_test(ac_upscale_tonemap_warp_test tests/ac_upscale_tonemap_warp_test.cpp)
target_compile_definitions(ac_upscale_tonemap_warp_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(ac_upscale_tonemap_warp_test PRIVATE src src/mod_api)
target_compile_options(ac_upscale_tonemap_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_upscale_tonemap_warp_test PRIVATE d3d11 d3dcompiler)
# Mod 0.9.17, the fence measure and plain QVFR's cycle (tests/ac_fence_test.cpp): the keys and phases, flips and solid
# events on synthetic tiles with their control, the census's disassembly scan, the capture's crop; on WARP the tile pass
# against the CPU reference with the game's state put back.
sim_qvfr_test(ac_fence_test tests/ac_fence_test.cpp)
target_include_directories(ac_fence_test PRIVATE src src/mod_api)
target_compile_definitions(ac_fence_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ac_fence_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_fence_test PRIVATE d3d11 d3dcompiler)
# Mod 0.9.18, the resolve watch (tests/ac_resolve_test.cpp): the keys, the eye-frame's classification, the calls'
# differences, gaps, periods and work shares, the diff measure's statistics and gate with its control; on WARP a 4x fence
# against a sky of 40 resolved by a tone-weighted draw and by ResolveSubresource every 10th frame: the watch names those,
# the diff measure (against the CPU reference) sets them apart, phase j and phase k (W0's own box: mod_asked_copy.cpp,
# linked once into the runner by ac_asked_copy_test).
sim_qvfr_test(ac_resolve_test tests/ac_resolve_test.cpp)
target_include_directories(ac_resolve_test PRIVATE src src/mod_api)
target_compile_definitions(ac_resolve_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(ac_resolve_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_resolve_test PRIVATE d3d11 d3dcompiler)
# Mod 0.9.14 on WARP (tests/ac_cars_warp_test.cpp): two moving cars (0.9.15: one model y up, one z up, their meshes' bounds
# read back by the mod) with four spinning wheels each and a static
# world through the real mod DLL, the core's real hooks, vector helper and upscaler service (NGX faked): learned, handed as
# volumes to frame generation's and the upscaler's calls, the vectors on the cars against the analytic answer; ac_cars=0
# the control (the world's vectors there).
sim_qvfr_test(ac_cars_warp_test tests/ac_cars_warp_test.cpp)
target_compile_definitions(ac_cars_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\""
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_cars_warp_test sim_qvfr_ac)
target_include_directories(ac_cars_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_cars_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_cars_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# Mod 0.9.4, the frame generation probe's pure parts (tests/ac_fg_probe_test.cpp): the previous camera against the frame
# before's in both orders of the product, the other eye's and the current; the draw keys' stability and motion; the UI
# target's test.
# Mod 0.9.5, the jitter-follow probe's maths (tests/ac_jitter_test.cpp): its phases, the FOV moved by a sub-pixel offset,
# the judge of a game that follows (with its lag) or read its projection once.
# Mod 0.9.6, the draw path's last-lookup memo (tests/ac_draw_path_test.cpp).
sim_qvfr_test(ac_draw_path_test tests/ac_draw_path_test.cpp)
target_include_directories(ac_draw_path_test PRIVATE src src/mod_api)
target_compile_options(ac_draw_path_test PRIVATE /W4 /permissive- /utf-8)
# Mod 0.9.13, the look probe's pure parts (tests/ac_look_test.cpp): a final's and a scene's numbers on known pictures,
# the flicker measure, the stillness rule, the gate's lines and their control.
sim_qvfr_test(ac_look_test tests/ac_look_test.cpp)
target_include_directories(ac_look_test PRIVATE src src/mod_api)
target_compile_options(ac_look_test PRIVATE /W4 /permissive- /utf-8)
# Mod 0.9.11, the upscaler's pure parts (tests/ac_dlss_test.cpp): the focus view's jitter through the shifted remap
# against the jitter handed to the service, the vectors' postProjection, sizes, reset and switch rules, the gates with
# their controls; the UI mask's HUD shaders; the cars census.
sim_qvfr_test(ac_dlss_test tests/ac_dlss_test.cpp)
# Mod 0.9.22, the player's features' pure parts (tests/ac_player_test.cpp, src/games/ac/mod_player_logic.h): the
# developer keys over the player's switches, the sample counts taken, the upscaler's verdicts, each refusal's notice, the
# surface gate with its control.
sim_qvfr_test(ac_player_test tests/ac_player_test.cpp)
target_include_directories(ac_player_test PRIVATE src src/mod_api)
target_compile_options(ac_player_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(ac_dlss_test PRIVATE src src/mod_api)
target_compile_options(ac_dlss_test PRIVATE /W4 /permissive- /utf-8)
sim_qvfr_test(ac_jitter_test tests/ac_jitter_test.cpp)
target_include_directories(ac_jitter_test PRIVATE src src/mod_api)
target_compile_options(ac_jitter_test PRIVATE /W4 /permissive- /utf-8)
sim_qvfr_test(ac_fg_probe_test tests/ac_fg_probe_test.cpp)
target_include_directories(ac_fg_probe_test PRIVATE src src/mod_api)
target_compile_options(ac_fg_probe_test PRIVATE /W4 /permissive- /utf-8)
# Mod 0.9.0, a player's launch (tests/ac_release_test.cpp, src/games/ac/mod_release_logic.h): CSP's vr_tweaks.ini read
# as CSP writes it, the setups QVFR refuses before it starts (no multi-view service, no CSP, CSP's single-pass stereo),
# the session's give-up (targets not widened, partly widened, nothing composed), the health line.
# 2.0.3: the focus layer off for Assetto Corsa from a clean ini (quad/focus_layer_pick.h), the composed path.
sim_qvfr_test(ac_release_test tests/ac_release_test.cpp)
# Mod 0.9.2, the FOV crop (tests/ac_crop_test.cpp): the cropped eye at several crops and headset shapes, the offered size
# and the mod's sizes from it, the box's angular size and its keeping inside the cropped view (the convergence kept), the
# atlas, the self-check's crop line, the crop held at the launch's.
sim_qvfr_test(ac_crop_test tests/ac_crop_test.cpp)
target_include_directories(ac_crop_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_crop_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(ac_release_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_release_test PRIVATE /W4 /permissive- /utf-8)
# Stage W4 (mod 0.7.0) on WARP (tests/ac_w4_warp_test.cpp): Assetto Corsa's post chain (a weighted resolve, a
# brightness pass, YEBIS's input, a half-size glare, the tone pass from a vertex buffer, the final's fade) with the HUD
# drawn in the scene: the focus picture by the replayed post against the chain run on a true focus-density render, W3's
# seam measure, the replay checks and the verdict PASS; an unknown chain falls back to W3's transfer; ac_w4=0 unchanged.
sim_qvfr_test(ac_w4_warp_test tests/ac_w4_warp_test.cpp)
target_compile_definitions(ac_w4_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\""
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_w4_warp_test sim_qvfr_ac)
target_include_directories(ac_w4_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_w4_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_w4_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# The same with the game's device made before the layer loads (as Assetto Corsa's is): adopted at its first call
# (SQVFR_MVS_ADOPT_EXISTING_DEVICE), the eye targets widened, the verdict PASS.
sim_qvfr_test(ac_w0_adopt_warp_test tests/ac_w0_warp_test.cpp)
target_compile_definitions(ac_w0_adopt_warp_test PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"" SQVFR_AC_W0_ADOPT=1
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_dependencies(ac_w0_adopt_warp_test sim_qvfr_ac)
target_include_directories(ac_w0_adopt_warp_test PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
target_compile_options(ac_w0_adopt_warp_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(ac_w0_adopt_warp_test PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
# The same with Custom Shaders Patch's region reader as the mid-scene copy (its size from its constants): fed through a
# pointer to d3d11's GetDesc called directly (the core's function-level GetDesc: the asked size), and fed the real width
# (measured squeezed: the stretched copy; and 0.3.5's constant trigger with ac_stretch_measure=0); and (variant 3) a
# reader whose vertex shader asks the widened depth its size and hands texel coordinates down (no constant shows it:
# measured squeezed, stretched, verified; a clamping one reverted). All PASS but the clamping session, the final
# byte-identical to the plain run's. Variant 4 (0.3.7): Assetto Corsa's side pass as its dumps showed it (a multisampled
# view sampled through a Texture2D declaration): measured squeezed, drawn by its sample-scale twin, verified, the final
# byte-identical; a post pass that doesn't declare the widened source NOT READ; the fallback and ac_sample_scale=0.
foreach(_variant IN ITEMS 1 2 3 4)
  if(_variant EQUAL 1)
    set(_name ac_w0_csp_warp_test)
  elseif(_variant EQUAL 2)
    set(_name ac_w0_csp_real_warp_test)
  elseif(_variant EQUAL 4)
    set(_name ac_w0_sample_scale_warp_test)
  else()
    set(_name ac_w0_vs_texel_warp_test)
  endif()
  sim_qvfr_test(${_name} tests/ac_w0_warp_test.cpp)
  target_compile_definitions(${_name} PRIVATE "SQVFR_AC_DLL=L\"$<TARGET_FILE:sim_qvfr_ac>\"" SQVFR_AC_W0_CSP=${_variant}
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  add_dependencies(${_name} sim_qvfr_ac)
  target_include_directories(${_name} PRIVATE src src/mod_api ${THIRD_PARTY}/openxr/include)
  target_compile_options(${_name} PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(${_name} PRIVATE sim_qvfr_layer d3d11 d3dcompiler)
endforeach()

# Offline check of rFactor 2's QVFR pieces: atlas rule, layout, focus mapping, GPU regulator, eye passes (tests/rf2_test.cpp).
sim_qvfr_test(rf2_test tests/rf2_test.cpp)
target_include_directories(rf2_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(rf2_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# Offline check of "Sim-QVFR is off": one notice for the first report, from any thread; the test switch (tests/qvfr_off_test.cpp).
sim_qvfr_test(qvfr_off_test tests/qvfr_off_test.cpp)
target_include_directories(qvfr_off_test PRIVATE src)
target_compile_definitions(qvfr_off_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(qvfr_off_test PRIVATE sim_qvfr_core)

# Offline check of the eye size offered when Sim-QVFR is off for a launch: the native eye, not eye_scale's
# (tests/qvfr_off_offer_test.cpp).
sim_qvfr_test(qvfr_off_offer_test tests/qvfr_off_offer_test.cpp)
target_include_directories(qvfr_off_offer_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(qvfr_off_offer_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(qvfr_off_offer_test PRIVATE sim_qvfr_layer)

# Offline check of rFactor 2's compositor and HDR CAS shader on a WARP device.
sim_qvfr_test(rf2_compositor_test tests/rf2_compositor_test.cpp)
target_include_directories(rf2_compositor_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(rf2_compositor_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(rf2_compositor_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# Offline check of the focus mask's mesh against the compositor's focus shape (tests/focus_mask_test.cpp).
sim_qvfr_test(focus_mask_test tests/focus_mask_test.cpp)
target_include_directories(focus_mask_test PRIVATE src)
target_compile_definitions(focus_mask_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# The scripted size sweep's table and stepping ([experiment] size_sweep; tests/size_sweep_test.cpp).
sim_qvfr_test(size_sweep_test tests/size_sweep_test.cpp)
target_include_directories(size_sweep_test PRIVATE src)
target_compile_definitions(size_sweep_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
# ... and its layer entry points: off does nothing, views4_sizes as the ini says with the override at 0
# (tests/size_sweep_layer_test.cpp).
sim_qvfr_test(size_sweep_layer_test tests/size_sweep_layer_test.cpp)
target_include_directories(size_sweep_layer_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(size_sweep_layer_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(size_sweep_layer_test PRIVATE sim_qvfr_layer)

# Offline check of LMU's multi-view recovery rule (tests/lmu_mvr_recovery_test.cpp).
sim_qvfr_test(lmu_mvr_recovery_test tests/lmu_mvr_recovery_test.cpp)
target_include_directories(lmu_mvr_recovery_test PRIVATE src)
target_compile_options(lmu_mvr_recovery_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of DLSS-NR's arithmetic and settings (tests/nr_math_test.cpp).
sim_qvfr_test(nr_math_test tests/nr_math_test.cpp)
target_include_directories(nr_math_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(nr_math_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(nr_math_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of the converging focus boxes (tests/focus_converge_test.cpp).
sim_qvfr_test(focus_converge_test tests/focus_converge_test.cpp)
target_include_directories(focus_converge_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(focus_converge_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
# Offline check of the gaze filter: a frozen tracker and a one-sample glitch (tests/gaze_filter_test.cpp).
sim_qvfr_test(gaze_filter_test tests/gaze_filter_test.cpp)
target_include_directories(gaze_filter_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(gaze_filter_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
# Offline check of the noise-adaptive gaze dead-zone (tests/gaze_steady_test.cpp).
sim_qvfr_test(gaze_steady_test tests/gaze_steady_test.cpp)
target_include_directories(gaze_steady_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(gaze_steady_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# Offline check of look to show: the gaze against a card, the reveal's hysteresis, hold and fades (tests/look_to_show_test.cpp).
sim_qvfr_test(look_to_show_test tests/look_to_show_test.cpp)
target_include_directories(look_to_show_test PRIVATE src)
target_compile_definitions(look_to_show_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# Offline check of the in-headset settings menu and its panel image (tests/settings_menu_test/).
sim_qvfr_test(settings_menu_test
  tests/settings_menu_test/main.cpp tests/settings_menu_test/common.cpp tests/settings_menu_test/menu_basics.cpp
  tests/settings_menu_test/pages.cpp tests/settings_menu_test/focus_shape.cpp tests/settings_menu_test/ini_and_dlss.cpp)
target_include_directories(settings_menu_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(settings_menu_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
# The documented ini, for timing a menu step on a file of its size (each ini write rewrites it).
target_compile_definitions(settings_menu_test PRIVATE SIM_QVFR_DOCUMENTED_INI="${CMAKE_CURRENT_SOURCE_DIR}/manifest/sim-qvfr.ini")

# Offline check of a mod's own settings in the headset menu: settings.json read by the core, its page, its ini round
# trip with the launcher's card (tests/mod_settings_menu_test.cpp).
sim_qvfr_test(mod_settings_menu_test tests/mod_settings_menu_test.cpp)
target_include_directories(mod_settings_menu_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(mod_settings_menu_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
  SIM_QVFR_ACC_SETTINGS="${CMAKE_CURRENT_SOURCE_DIR}/src/games/acc/settings.json")
target_compile_options(mod_settings_menu_test PRIVATE /utf-8)
target_compile_options(settings_menu_test PRIVATE /utf-8)
target_link_libraries(settings_menu_test PRIVATE sim_qvfr_core)

# Offline check that the launcher, the headset menu and the layer read the shared settings table alike
# (tests/qvfr_settings_test.cpp; quad/qvfr_settings.h).
sim_qvfr_test(qvfr_settings_test tests/qvfr_settings_test.cpp)
target_include_directories(qvfr_settings_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(qvfr_settings_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(qvfr_settings_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of the performance overlay: its numbers, rows and card (tests/osd_test.cpp).
sim_qvfr_test(osd_test tests/osd_test.cpp)
target_include_directories(osd_test PRIVATE src)
target_compile_definitions(osd_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(osd_test PRIVATE /utf-8)
target_link_libraries(osd_test PRIVATE sim_qvfr_core)

# Offline check of the showcase: the A/B table's sums and rows, its card, the menu's Showcase section (tests/showcase_test.cpp).
sim_qvfr_test(showcase_test tests/showcase_test.cpp)
target_include_directories(showcase_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(showcase_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(showcase_test PRIVATE /utf-8)
target_link_libraries(showcase_test PRIVATE sim_qvfr_core)

# Offline check of the settings menu's QVFR optimizer against a simulated GPU (tests/qvfr_optimizer_test.cpp).
sim_qvfr_test(qvfr_optimizer_test tests/qvfr_optimizer_test.cpp)
target_include_directories(qvfr_optimizer_test PRIVATE src)
target_compile_definitions(qvfr_optimizer_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(qvfr_optimizer_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(qvfr_optimizer_test PRIVATE sim_qvfr_core)

# Offline check of the focus-view cull planes and tests (tests/focus_cull_test.cpp).
sim_qvfr_test(focus_cull_test tests/focus_cull_test.cpp)
target_include_directories(focus_cull_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(focus_cull_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# Offline check of the GPU frame timer on a WARP device (tests/gpu_frame_timer_test.cpp).
sim_qvfr_test(gpu_frame_timer_test tests/gpu_frame_timer_test.cpp)

# Offline check of the GPU and CPU load samplers (tests/load_test.cpp).
sim_qvfr_test(load_test tests/load_test.cpp)
target_include_directories(load_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(load_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(load_test PRIVATE sim_qvfr_core)
target_include_directories(gpu_frame_timer_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(gpu_frame_timer_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(gpu_frame_timer_test PRIVATE sim_qvfr_core)

# Offline check of the layer's log levels, size limit and rotation (tests/log_level_test.cpp).
sim_qvfr_test(log_level_test tests/log_level_test.cpp)
target_include_directories(log_level_test PRIVATE src)
target_compile_definitions(log_level_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(log_level_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(log_level_test PRIVATE sim_qvfr_core)
# The log's cap per kind of message (src/log.cpp): a flood stopped past its kind's limit, the others going on, the cost
# of a kind's lookup, with its control (tests/log_cap_test.cpp).
sim_qvfr_test(log_cap_test tests/log_cap_test.cpp)
target_include_directories(log_cap_test PRIVATE src)
target_compile_definitions(log_cap_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(log_cap_test PRIVATE sim_qvfr_core)

# Offline check of the hang watch's module log and its minidump, written by the launcher as the dump helper
# (tests/hang_watch_test.cpp).
sim_qvfr_test(hang_watch_test tests/hang_watch_test.cpp)
target_include_directories(hang_watch_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(hang_watch_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(hang_watch_test PRIVATE sim_qvfr_core)
add_dependencies(hang_watch_test sim_qvfr_launcher)  # the dump helper, next to the test

# Launcher: starts the chosen game in VR with this layer for one launch, above every implicit layer it can move
# (src/launcher/launch_plan.h). No OpenXR, MinHook or D3D dependency.
configure_file(src/launcher/version.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/launcher_version.h @ONLY)
# The launcher's code that launcher_test checks, compiled once for both. An OBJECT library, so the launcher links every
# object as it did when they were its own sources (none has a static initializer, so their order doesn't matter).
add_library(sim_qvfr_launcher_shared OBJECT src/games/games.cpp src/launcher/settings.cpp
  src/launcher/settings_per_game.cpp src/launcher/settings_upgrade.cpp src/launcher/settings_runtime.cpp src/launcher/settings_readouts.cpp src/launcher/launch_watch.cpp
  src/launcher/game_tabs.cpp src/launcher/lmu_game_settings.cpp src/launcher/game_settings_snapshot.cpp src/launcher/scs_game_config.cpp src/launcher/report.cpp src/launcher/launch_plan.cpp src/launcher/layer_order.cpp
  src/launcher/explicit_layers.cpp src/launcher/implicit_layer.cpp src/launcher/session_history.cpp src/launcher/preflight.cpp src/launcher/openvr_dll.cpp src/input/hotkeys.cpp
  src/launcher/leftovers.cpp
  src/launcher/log_retention.cpp src/launcher/signature_check.cpp src/launcher/mod_catalog.cpp src/launcher/mod_update.cpp src/launcher/game_picker.cpp src/launcher/crash_blame.cpp src/launcher/safe_mode.cpp src/mod_api/mod_trust.cpp src/mod_api/mod_settings.cpp
  src/profile/profiles.cpp src/launcher/update_check.cpp src/launcher/install.cpp src/launcher/zip_reader.cpp src/quad/osd.cpp)
target_include_directories(sim_qvfr_launcher_shared PRIVATE src)
target_compile_definitions(sim_qvfr_launcher_shared PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(sim_qvfr_launcher_shared PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sim_qvfr_launcher_shared PUBLIC bcrypt winhttp version wintrust crypt32 wevtapi shell32 ole32 miniz)
target_precompile_headers(sim_qvfr_launcher_shared PRIVATE ${SIM_QVFR_PCH})

# Local analysis tools (src/probe/local_analysis.h): the developer's own, in a folder outside the repository, never
# committed or released (package.ps1 configures with SIM_QVFR_LOCAL_DIR empty and refuses them). Set the environment
# variable SIM_QVFR_LOCAL_DIR once and every checkout's dev build has them; a build without the folder has none of it.
set(SIM_QVFR_LOCAL_DIR "$ENV{SIM_QVFR_LOCAL_DIR}" CACHE PATH "A local folder of analysis tools (never published)")
if(SIM_QVFR_LOCAL_DIR AND EXISTS "${SIM_QVFR_LOCAL_DIR}/local_analysis.cpp")
  message(STATUS "Local analysis tools: ${SIM_QVFR_LOCAL_DIR} (never in a release)")
  file(GLOB _local_sources "${SIM_QVFR_LOCAL_DIR}/*.cpp")
  list(FILTER _local_sources EXCLUDE REGEX "_test\.cpp$")
  target_sources(sim_qvfr_core PRIVATE ${_local_sources})
  set_source_files_properties(${_local_sources} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
  target_include_directories(sim_qvfr_core PRIVATE "${SIM_QVFR_LOCAL_DIR}")
  target_compile_definitions(sim_qvfr_core PUBLIC SIM_QVFR_LOCAL_ANALYSIS)
  target_compile_definitions(sim_qvfr_launcher_shared PUBLIC SIM_QVFR_LOCAL_ANALYSIS)
  file(GLOB _local_tests "${SIM_QVFR_LOCAL_DIR}/*_test.cpp")
  foreach(_local_test IN LISTS _local_tests)
    get_filename_component(_name ${_local_test} NAME_WE)
    sim_qvfr_test(${_name} ${_local_test})
    target_include_directories(${_name} PRIVATE src "${SIM_QVFR_LOCAL_DIR}")
    target_compile_definitions(${_name} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(${_name} PRIVATE sim_qvfr_core)
    target_link_options(${_name} PRIVATE /IGNORE:4078)  # image_dump_test places a pointer in .text on purpose
  endforeach()
endif()

add_executable(sim_qvfr_launcher WIN32 src/launcher/main.cpp src/input/pad_input.cpp src/engine/nvapi_gpus.cpp src/engine/fsr_probe.cpp
  src/launcher/ui/launcher_window.cpp src/launcher/ui/canvas.cpp src/probe/hang_dump.cpp src/launcher/launcher.rc
  src/launcher/ui/window_state.cpp src/launcher/ui/app_actions.cpp src/launcher/ui/update_install.cpp src/launcher/ui/settings_upgrade_ui.cpp
  src/launcher/ui/controls.cpp src/launcher/ui/help.cpp src/launcher/ui/sheet.cpp src/launcher/ui/form.cpp
  src/launcher/ui/pane_checks.cpp src/launcher/ui/pane_profiles.cpp src/launcher/ui/picture.cpp src/launcher/ui/headset.cpp src/launcher/ui/developer.cpp src/launcher/ui/card.cpp
  src/launcher/ui/pane_foveation.cpp src/launcher/ui/pane_menu.cpp
  src/launcher/ui/pane_hotkeys.cpp src/launcher/ui/pane_games.cpp src/launcher/ui/pane_mods/actions.cpp
  src/launcher/ui/pane_mods/list.cpp src/launcher/ui/pane_mods/details.cpp src/launcher/ui/pane_mods/mod_settings.cpp
  src/launcher/ui/pane_mods/game_cards.cpp src/launcher/ui/pane_settings.cpp src/launcher/ui/pane_streaming.cpp
  src/launcher/ui/game_picker_ui.cpp src/launcher/ui/pane_lmu_game.cpp src/launcher/ui/pane_layers.cpp
  src/launcher/ui/pane_diagnostics.cpp src/launcher/ui/pane_report.cpp src/launcher/ui/pane_about.cpp
  src/launcher/ui/panels.cpp src/launcher/ui/overview.cpp src/launcher/ui/accessibility.cpp src/launcher/ui/chrome.cpp src/launcher/ui/shell.cpp src/launcher/ui/search.cpp src/launcher/ui/pointer.cpp
  src/launcher/ui/input.cpp src/launcher/ui/tray.cpp)
target_include_directories(sim_qvfr_launcher PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(sim_qvfr_launcher PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(SIM_QVFR_NGX)  # the layer has NGX in it: the About pane credits NVIDIA DLSS (the RTX SDKs licence's attribution)
  target_compile_definitions(sim_qvfr_launcher PRIVATE SIM_QVFR_NGX)
endif()
if(SIM_QVFR_FFX)  # the layer has AMD FSR in it: the FSR card asks AMD's runtime which FSR, the About pane credits AMD
  target_compile_definitions(sim_qvfr_launcher PRIVATE SIM_QVFR_FFX)
  set_property(SOURCE src/engine/fsr_probe.cpp TARGET_DIRECTORY sim_qvfr_launcher APPEND PROPERTY INCLUDE_DIRECTORIES
    "${FFX_SDK_DIR}/Kits/FidelityFX/api/include" "${FFX_SDK_DIR}/Kits/FidelityFX/upscalers/include")
endif()
target_compile_options(sim_qvfr_launcher PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sim_qvfr_launcher PRIVATE sim_qvfr_launcher_shared shell32 d2d1 dwrite dwmapi comdlg32 bcrypt dinput8 dxguid winhttp version ole32 d3d12 dxgi windowscodecs
                      oleaut32 uiautomationcore)
target_precompile_headers(sim_qvfr_launcher PRIVATE ${SIM_QVFR_PCH})
set_target_properties(sim_qvfr_launcher PROPERTIES OUTPUT_NAME sim-qvfr-launcher)
sim_qvfr_version_info(sim_qvfr_launcher sim-qvfr-launcher.exe VFT_APP "Sim-QVFR launcher")
sim_qvfr_public_pdb(sim_qvfr_launcher)
# A development build gets the default settings next to the launcher, once: an edited copy is kept.
add_custom_command(TARGET sim_qvfr_launcher POST_BUILD
  COMMAND ${CMAKE_COMMAND} -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/manifest/sim-qvfr.ini
          -DDESTINATION=$<TARGET_FILE_DIR:sim_qvfr_launcher>/sim-qvfr.ini
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/copy_if_missing.cmake)
# The helmet's pieces beside the layer, as package.ps1 ships them (a build never overwrites a user's own pieces), so a
# development build (a fresh worktree's too) draws the helmet.
add_custom_command(TARGET sim_qvfr_launcher POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:sim_qvfr_launcher>/helmet)
foreach(piece top bottom visor)
  add_custom_command(TARGET sim_qvfr_launcher POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/assets/helmet/${piece}.png
            -DDESTINATION=$<TARGET_FILE_DIR:sim_qvfr_launcher>/helmet/${piece}.png
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/copy_if_missing.cmake)
endforeach()

# The launcher's languages (lang/*.ini, src/lang.h) beside it, as package.ps1 ships them: ours, so always the repository's.
file(GLOB SIM_QVFR_LANG_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/lang/*.ini)
add_custom_command(TARGET sim_qvfr_launcher POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:sim_qvfr_launcher>/lang
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SIM_QVFR_LANG_FILES} $<TARGET_FILE_DIR:sim_qvfr_launcher>/lang)

# Offline check of the language files and their lookup (tests/lang_test.cpp): every shipped lang/*.ini reads clean.
sim_qvfr_test(lang_test tests/lang_test.cpp)
target_include_directories(lang_test PRIVATE src)
target_compile_definitions(lang_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
                          SIM_QVFR_LANG_DIR="${CMAKE_CURRENT_SOURCE_DIR}/lang")
target_compile_options(lang_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of the launcher's launch plan (tests/launcher_test.cpp).
sim_qvfr_test(launcher_test tests/launcher_test.cpp)
target_include_directories(launcher_test PRIVATE src)
target_compile_definitions(launcher_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(launcher_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(launcher_test PRIVATE sim_qvfr_launcher_shared)
sim_qvfr_test(launcher_state_test
  tests/launcher_state_test/main.cpp tests/launcher_state_test/crash_launch.cpp tests/launcher_state_test/logs_sessions.cpp
  tests/launcher_state_test/game_settings.cpp tests/launcher_state_test/mods.cpp tests/launcher_state_test/layer_registration.cpp
  tests/launcher_state_test/upscaler.cpp)
target_include_directories(launcher_state_test PRIVATE src)
target_compile_definitions(launcher_state_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(launcher_state_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(launcher_state_test PRIVATE sim_qvfr_launcher_shared)
sim_qvfr_test(launcher_settings_test tests/launcher_settings_test.cpp)
target_include_directories(launcher_settings_test PRIVATE src)
target_compile_definitions(launcher_settings_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(launcher_settings_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(launcher_settings_test PRIVATE sim_qvfr_launcher_shared)
sim_qvfr_test(launcher_report_test tests/launcher_report_test.cpp)
target_include_directories(launcher_report_test PRIVATE src)
target_compile_definitions(launcher_report_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(launcher_report_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(launcher_report_test PRIVATE sim_qvfr_launcher_shared)
# Maintainer tool, not packaged: an old issue zip through today's redaction (tools/redact_zip/redact_zip.cpp).
add_executable(sqvfr_redact_zip tools/redact_zip/redact_zip.cpp)
target_include_directories(sqvfr_redact_zip PRIVATE src)
target_compile_definitions(sqvfr_redact_zip PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(sqvfr_redact_zip PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(sqvfr_redact_zip PRIVATE sim_qvfr_launcher_shared)
# Maintainer tool, not packaged and not in the default build: does a runtime take our own D3D12 queue in the session
# binding (tools/framegen_queue_probe/main.cpp; recon: framegen/paced-d3d12-design). It loads openxr_loader.dll from
# beside itself; SQVFR_OPENXR_LOADER_DLL names one to copy there.
set(SQVFR_OPENXR_LOADER_DLL "" CACHE FILEPATH "openxr_loader.dll copied beside framegen_queue_probe.exe")
add_executable(framegen_queue_probe EXCLUDE_FROM_ALL
  tools/framegen_queue_probe/main.cpp tools/framegen_queue_probe/probe_gpu.cpp tools/framegen_queue_probe/probe_log.cpp
  tools/framegen_queue_probe/probe_phases.cpp tools/framegen_queue_probe/probe_self_test.cpp
  tools/framegen_queue_probe/probe_session.cpp tools/framegen_queue_probe/probe_summary.cpp
  tools/framegen_queue_probe/probe_xr.cpp)
target_include_directories(framegen_queue_probe PRIVATE ${THIRD_PARTY}/openxr/include)
target_compile_definitions(framegen_queue_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(framegen_queue_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(framegen_queue_probe PRIVATE d3d12 dxgi d3dcompiler winmm)
set_target_properties(framegen_queue_probe PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/tools/framegen_queue_probe)
sim_qvfr_version_info(framegen_queue_probe framegen_queue_probe.exe VFT_APP "Sim-QVFR queue probe (maintainer tool)")
add_custom_command(TARGET framegen_queue_probe POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/tools/framegen_queue_probe/run-pimax.cmd
          ${CMAKE_CURRENT_SOURCE_DIR}/tools/framegen_queue_probe/run-steamvr.cmd $<TARGET_FILE_DIR:framegen_queue_probe>)
if(SQVFR_OPENXR_LOADER_DLL)
  add_custom_command(TARGET framegen_queue_probe POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SQVFR_OPENXR_LOADER_DLL} $<TARGET_FILE_DIR:framegen_queue_probe>)
endif()
sim_qvfr_test(launcher_preflight_test tests/launcher_preflight_test.cpp)
target_include_directories(launcher_preflight_test PRIVATE src)
target_compile_definitions(launcher_preflight_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(launcher_preflight_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(launcher_preflight_test PRIVATE sim_qvfr_launcher_shared)
sim_qvfr_test(launcher_profiles_test tests/launcher_profiles_test.cpp)
target_include_directories(launcher_profiles_test PRIVATE src)
target_compile_definitions(launcher_profiles_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(launcher_profiles_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(launcher_profiles_test PRIVATE sim_qvfr_launcher_shared)
sim_qvfr_test(lmu_game_settings_test tests/lmu_game_settings_test.cpp)
target_include_directories(lmu_game_settings_test PRIVATE src)
target_compile_definitions(lmu_game_settings_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(lmu_game_settings_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lmu_game_settings_test PRIVATE sim_qvfr_launcher_shared)
# The SCS games' sizes at launch from the launcher's keys, fitted as the headset menu fits them; scs_corner /
# scs_focus still override (tests/scs_launch_sizes_test.cpp; games/scssoftware/launch_sizes.h).
sim_qvfr_test(scs_launch_sizes_test tests/scs_launch_sizes_test.cpp)
target_include_directories(scs_launch_sizes_test PRIVATE src)
target_compile_definitions(scs_launch_sizes_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(scs_launch_sizes_test PRIVATE /W4 /permissive- /utf-8)
# The SCS games' fingerprints on an untested build: the corner's first window judged (tests/scs_fingerprint_test.cpp).
sim_qvfr_test(scs_fingerprint_test tests/scs_fingerprint_test.cpp)
target_include_directories(scs_fingerprint_test PRIVATE src)
target_compile_definitions(scs_fingerprint_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(scs_fingerprint_test PRIVATE /W4 /permissive- /utf-8)
# The SCS games' anti-aliasing set to TAA for their DLSS: config.cfg's r_aa line alone (tests/scs_game_config_test.cpp).
sim_qvfr_test(scs_game_config_test tests/scs_game_config_test.cpp)
target_include_directories(scs_game_config_test PRIVATE src)
target_compile_definitions(scs_game_config_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(scs_game_config_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(scs_game_config_test PRIVATE sim_qvfr_launcher_shared)
sim_qvfr_test(game_settings_snapshot_test tests/game_settings_snapshot_test.cpp)
target_include_directories(game_settings_snapshot_test PRIVATE src)
target_compile_definitions(game_settings_snapshot_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(game_settings_snapshot_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(game_settings_snapshot_test PRIVATE sim_qvfr_launcher_shared)
sim_qvfr_test(launcher_install_test tests/launcher_install_test.cpp)
target_include_directories(launcher_install_test PRIVATE src)
target_compile_definitions(launcher_install_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(launcher_install_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(launcher_install_test PRIVATE sim_qvfr_launcher_shared)

# Offline check of the VRAM census on a WARP device: textures recorded, sorted and taken off when freed
# (tests/vram_census_test.cpp).
sim_qvfr_test(vram_census_test tests/vram_census_test.cpp)
target_include_directories(vram_census_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(vram_census_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(vram_census_test PRIVATE sim_qvfr_core)

# Offline check of the CPU placement probe: kinds of cores per layout, busy shares, this machine's readings
# (tests/cpu_placement_test.cpp).
sim_qvfr_test(cpu_placement_test tests/cpu_placement_test.cpp)
target_include_directories(cpu_placement_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(cpu_placement_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(cpu_placement_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(cpu_placement_test PRIVATE sim_qvfr_core)

# Offline check of the CPU sampling profiler: a spinning thread's function on top (tests/cpu_profile_test.cpp).
sim_qvfr_test(cpu_profile_test tests/cpu_profile_test.cpp)
target_include_directories(cpu_profile_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(cpu_profile_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(cpu_profile_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(cpu_profile_test PRIVATE sim_qvfr_core)

# Offline check of X-Plane's focus projections (tests/xplane_focus_test.cpp).
sim_qvfr_test(xplane_focus_test tests/xplane_focus_test.cpp src/games/xplane/focus_projection.cpp)
target_include_directories(xplane_focus_test PRIVATE src)
target_compile_options(xplane_focus_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of the SPIR-V edit for X-Plane's final resolve shader (tests/xplane_spirv_test.cpp).
sim_qvfr_test(xplane_spirv_test tests/xplane_spirv_test.cpp src/games/xplane/spirv_patch.cpp
  src/games/xplane/spirv_module.cpp src/games/xplane/spirv_patch_eyes.cpp src/games/xplane/spirv_patch_focus.cpp src/games/xplane/spirv_patch_rays.cpp src/games/xplane/spirv_patch_view_rects.cpp src/games/xplane/spirv_patch_diag.cpp)
target_include_directories(xplane_spirv_test PRIVATE src)
target_compile_definitions(xplane_spirv_test PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(xplane_spirv_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of ACC's four-view mapping onto UE 4.26's stereo passes (tests/acc_views_test.cpp): the four views
# method, the player's choice in ACC's tab.
sim_qvfr_test(acc_views_test tests/acc_views_test.cpp)
target_include_directories(acc_views_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_views_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_views_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of Sim-QVFR's DLSS on ACC's focus views in four views (tests/acc_focus_render_test.cpp,
# games/acc/views_map.h focus_render_rects): every periphery x box x density up to 400% x focus mode gives valid rects.
sim_qvfr_test(acc_focus_render_test tests/acc_focus_render_test.cpp)
target_include_directories(acc_focus_render_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_focus_render_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_focus_render_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of ACC's focus View synthesis (tests/acc_focus_view_test.cpp); with a folder, the API probe's saved View
# buffers through the identity remap (the game's data: local).
# Offline check of ACC's room over the settings a player can pick (tests/acc_room_plan_test.cpp).
sim_qvfr_test(acc_room_plan_test tests/acc_room_plan_test.cpp)
target_include_directories(acc_room_plan_test PRIVATE src)
target_compile_options(acc_room_plan_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of ACC's render-thread CPU pieces (tests/acc_rt_cpu_test.cpp): the A/B's phases, the counted skip,
# the caches' age bound.
sim_qvfr_test(acc_rt_cpu_test tests/acc_rt_cpu_test.cpp)
target_include_directories(acc_rt_cpu_test PRIVATE src)
target_compile_options(acc_rt_cpu_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of round 4's pure parts (tests/acc_rt_round4_test.cpp): the A/B's three phases, the two-eye slot's
# "nothing to do", the MVR plan cache's invalidation, the pool's reuse rule, the flat set; and the upload timing
# (CreateBuffer against UpdateSubresource, printed) on a D3D11 device.
sim_qvfr_test(acc_rt_round4_test tests/acc_rt_round4_test.cpp)
target_include_directories(acc_rt_round4_test PRIVATE src)
target_compile_options(acc_rt_round4_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_rt_round4_test PRIVATE d3d11)
# Offline check of round 5's pure parts (tests/acc_rt_round5_test.cpp): the A/B's three phases, the held cache, the
# four-words compare against the word-by-word loop (timed), the load buckets and the round 5 self-check.
sim_qvfr_test(acc_rt_round5_test tests/acc_rt_round5_test.cpp)
target_include_directories(acc_rt_round5_test PRIVATE src)
target_compile_options(acc_rt_round5_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of acccpu3's diagnostics' pure parts (tests/acc_rt_diag_test.cpp): the draw classes, the depth bands,
# the light gate's band sums and verdict, the band tally, the bound-state repeats and the changed floats.
sim_qvfr_test(acc_rt_diag_test tests/acc_rt_diag_test.cpp)
target_include_directories(acc_rt_diag_test PRIVATE src)
target_compile_options(acc_rt_diag_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of acccpu3 change A's pure part (tests/acc_rt_state_once_test.cpp, [experiment] acc_rt_state_once): the
# cut's state left in a model context through rt::StateMirror, against the old way's bindings after every draw.
sim_qvfr_test(acc_rt_state_once_test tests/acc_rt_state_once_test.cpp)
target_include_directories(acc_rt_state_once_test PRIVATE src)
target_compile_options(acc_rt_state_once_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of acccpu3's own room measurements (tests/acc_room_census_test.cpp, games/acc/room_census.h): the
# census of "acc rt own room census:" and the native room probe of "acc native room probe:".
sim_qvfr_test(acc_room_census_test tests/acc_room_census_test.cpp)
target_include_directories(acc_room_census_test PRIVATE src)
target_compile_options(acc_room_census_test PRIVATE /W4 /permissive- /utf-8)
# Offline check of accprof2's acc_rt_room_inputs_once (tests/acc_edge_rect_test.cpp, games/acc/edge_rect.h): the
# quick refusal before cut_edge_rect's eight tries never changes an answer.
sim_qvfr_test(acc_edge_rect_test tests/acc_edge_rect_test.cpp)
target_include_directories(acc_edge_rect_test PRIVATE src)
target_compile_options(acc_edge_rect_test PRIVATE /W4 /permissive- /utf-8)
# The unknown-key check (src/ini_known_keys.cpp): the words the sources hold are known, misspelt keys not.
sim_qvfr_test(ini_known_keys_test tests/ini_known_keys_test.cpp)
target_include_directories(ini_known_keys_test PRIVATE src)
target_compile_options(ini_known_keys_test PRIVATE /W4 /permissive- /utf-8)
# Offline dry run of round 4's logging (tests/acc_rt_round4_log_test.cpp): the A/B's three phases, every 900-frame
# line, "acc mvr no twin:" and the self-check "acc rt test:", read back from the log.
sim_qvfr_test(acc_rt_round4_log_test tests/acc_rt_round4_log_test.cpp)
target_include_directories(acc_rt_round4_log_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_rt_round4_log_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_rt_round4_log_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_rt_round4_log_test PRIVATE sim_qvfr_core)
# Offline dry run of round 5's logging (tests/acc_rt_round5_log_test.cpp): acc_rt_ab=3's three phases, every round 5
# line (dispatch cut, per-eye redraw, load buckets, per 1000 draws, light gates, exact) and the self-check.
sim_qvfr_test(acc_rt_round5_log_test tests/acc_rt_round5_log_test.cpp)
target_include_directories(acc_rt_round5_log_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_rt_round5_log_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_rt_round5_log_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_rt_round5_log_test PRIVATE sim_qvfr_core)
# Offline check of ACC's prefiltered full scan (tests/acc_scan_prefilter_test.cpp): the scan with and without
# [experiment] acc_rt_scan_prefilter on random buffers from real value maps, bit for bit.
sim_qvfr_test(acc_scan_prefilter_test tests/acc_scan_prefilter_test.cpp)
target_include_directories(acc_scan_prefilter_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_scan_prefilter_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_scan_prefilter_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_scan_prefilter_test PRIVATE sim_qvfr_core)
# Offline check of ACC's layout-keyed scan (tests/acc_layout_ops_test.cpp): a buffer scanned again from its last scan,
# only near the floats that changed ([experiment] acc_rt_layout_ops), bit for bit the full scan's
sim_qvfr_test(acc_layout_ops_test tests/acc_layout_ops_test.cpp)
target_include_directories(acc_layout_ops_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_layout_ops_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_layout_ops_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_layout_ops_test PRIVATE sim_qvfr_core)
sim_qvfr_test(acc_focus_view_test tests/acc_focus_view_test.cpp)
target_include_directories(acc_focus_view_test PRIVATE src)
target_compile_definitions(acc_focus_view_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_focus_view_test PRIVATE /W4 /permissive- /utf-8)

# Offline check of ACC's API-level QVFR, R1 step 1 (the depth prepass drawn again for the focus views) on a WARP device
# (tests/acc_api_focus_test.cpp).
sim_qvfr_test(acc_api_focus_test tests/acc_api_focus_test.cpp)
target_include_directories(acc_api_focus_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_api_focus_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_api_focus_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_api_focus_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)

# ACC's settings resilience trace ([experiment] acc_settings_trace; games/acc/settings_trace.h, pass_classify.h): the
# settings files' graphics keys and their diffs, the ledger, near misses (tests/acc_settings_trace_test.cpp); recorded
# frames replayed through the recognisers (tests/acc_settings_replay_test.cpp, tests/fixtures/acc-passes); the WARP
# frame's variants for lowered settings, each in a process of its own (tests/acc_settings_variants_test.cpp).
sim_qvfr_test(acc_settings_trace_test tests/acc_settings_trace_test.cpp)
target_include_directories(acc_settings_trace_test PRIVATE src)
target_compile_definitions(acc_settings_trace_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
  SIM_QVFR_ACC_STEPS_FILE="${CMAKE_CURRENT_SOURCE_DIR}/src/games/acc/acc-settings-steps.txt")
target_compile_options(acc_settings_trace_test PRIVATE /W4 /permissive- /utf-8)
sim_qvfr_test(acc_settings_replay_test tests/acc_settings_replay_test.cpp)
target_include_directories(acc_settings_replay_test PRIVATE src)
target_compile_definitions(acc_settings_replay_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
  SIM_QVFR_ACC_PASS_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/acc-passes")
target_compile_options(acc_settings_replay_test PRIVATE /W4 /permissive- /utf-8)
sim_qvfr_test(acc_settings_variants_test tests/acc_settings_variants_test.cpp)
target_include_directories(acc_settings_variants_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_settings_variants_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_settings_variants_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_settings_variants_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# Phase 6 (accset5): acc_cut_uv_rewrite's values at accset4's sizes (fix off and on), the brightness probe on WARP, the
# picture and mirror windows (tests/acc_cut_picture_test.cpp).
sim_qvfr_test(acc_cut_picture_test tests/acc_cut_picture_test.cpp)
target_include_directories(acc_cut_picture_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_cut_picture_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_cut_picture_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_cut_picture_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# Phase 7 (accset6): the cut's rewrite audited on accset5's real constant dumps (tests/fixtures/acc-dumps).
sim_qvfr_test(acc_cut_audit_test tests/acc_cut_audit_test.cpp)
target_include_directories(acc_cut_audit_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(acc_cut_audit_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
  SIM_QVFR_ACC_DUMP_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/acc-dumps")
target_compile_options(acc_cut_audit_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_cut_audit_test PRIVATE sim_qvfr_core d3d11 d3dcompiler)
# Phase 7 (accset6): a package's ACC keys as its launch hands them to the game (the launcher's launch settings and run copy).
sim_qvfr_test(acc_package_keys_test tests/acc_package_keys_test.cpp)
target_include_directories(acc_package_keys_test PRIVATE src)
target_compile_definitions(acc_package_keys_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(acc_package_keys_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(acc_package_keys_test PRIVATE sim_qvfr_launcher_shared)

# A first-party mod's shim (src/mod_api/core_shim.cpp) against older cores' host tables (tests/mod_api_shim_test.cpp):
# a program of its own, since the shim defines the core's functions as the one test program links them.
add_executable(mod_api_shim_test tests/mod_api_shim_test.cpp src/mod_api/core_shim.cpp)
target_include_directories(mod_api_shim_test PRIVATE src ${THIRD_PARTY}/openxr/include)
target_compile_definitions(mod_api_shim_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX SIM_QVFR_MOD_BUILD)
target_compile_options(mod_api_shim_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(mod_api_shim_test PRIVATE d3d11)
target_link_options(mod_api_shim_test PRIVATE /Brepro)

# The one test program: every test and check above (sim_qvfr_test), run by name (tests/tests_main.cpp.in).
get_property(_tests GLOBAL PROPERTY SIM_QVFR_TESTS)
set(SIM_QVFR_TEST_DECLARATIONS "")
set(SIM_QVFR_TEST_ROWS "")
set(_test_sources "")
foreach(_test IN LISTS _tests)
  get_target_property(_sources ${_test} SOURCES)
  foreach(_file IN LISTS _sources)
    if(_file MATCHES "^tests/")
      string(APPEND _test_sources "${_test}\t${_file}\n")
    endif()
  endforeach()
  list(GET _sources 0 _source)
  file(STRINGS ${_source} _entry REGEX "^int SIM_QVFR_TEST_MAIN\\(" LIMIT_COUNT 1)
  if(_entry MATCHES "wchar_t")
    string(APPEND SIM_QVFR_TEST_DECLARATIONS "int ${_test}_main(int, wchar_t**);\n")
    string(APPEND SIM_QVFR_TEST_ROWS "    {\"${_test}\", nullptr, nullptr, ${_test}_main},\n")
  elseif(_entry MATCHES "\\(\\)")
    string(APPEND SIM_QVFR_TEST_DECLARATIONS "int ${_test}_main();\n")
    string(APPEND SIM_QVFR_TEST_ROWS "    {\"${_test}\", ${_test}_main, nullptr, nullptr},\n")
  elseif(_entry)
    string(APPEND SIM_QVFR_TEST_DECLARATIONS "int ${_test}_main(int, char**);\n")
    string(APPEND SIM_QVFR_TEST_ROWS "    {\"${_test}\", nullptr, ${_test}_main, nullptr},\n")
  else()
    message(FATAL_ERROR "${_source}: no `int SIM_QVFR_TEST_MAIN(` at the start of a line")
  endif()
endforeach()
configure_file(tests/tests_main.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/tests_main.cpp @ONLY)
# A build folder from before the one test program still holds an exe per test: removed, so that none is run by
# mistake or keeps turning up in Windows Defender's scan of the folder.
foreach(_test IN LISTS _tests)
  foreach(_config Release Debug RelWithDebInfo MinSizeRel)
    file(REMOVE ${CMAKE_CURRENT_BINARY_DIR}/${_config}/${_test}.exe ${CMAKE_CURRENT_BINARY_DIR}/${_config}/${_test}.pdb)
  endforeach()
endforeach()
add_executable(sim_qvfr_tests ${CMAKE_CURRENT_BINARY_DIR}/generated/tests_main.cpp)
# The offline WARP probe can batch context setup. Only the test executable gets this object.
# The layer and mods still use the normal implementation from sim_qvfr_core.
target_sources(sim_qvfr_tests PRIVATE src/engine/context_hooks.cpp)
target_include_directories(sim_qvfr_tests PRIVATE src ${THIRD_PARTY}/minhook/include)
target_compile_definitions(sim_qvfr_tests PRIVATE SIM_QVFR_VERIFY_BATCH=1 UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(sim_qvfr_tests PRIVATE /W4 /permissive- /utf-8)
# The layer and launcher objects by name: an object library reaches only the target that links it directly.
target_link_libraries(sim_qvfr_tests PRIVATE ${_tests} sim_qvfr_layer sim_qvfr_launcher_shared shell32 winmm)
if(SIM_QVFR_SCS_AS_MOD)
  target_link_libraries(sim_qvfr_tests PRIVATE sim_qvfr_scs_inproc)
endif()
if(SIM_QVFR_ACE_AS_MOD)
  target_link_libraries(sim_qvfr_tests PRIVATE sim_qvfr_ace_inproc)
endif()
if(SIM_QVFR_LMU_AS_MOD)
  target_link_libraries(sim_qvfr_tests PRIVATE sim_qvfr_lmu_inproc)
endif()
if(SIM_QVFR_ACC_AS_MOD)
  target_link_libraries(sim_qvfr_tests PRIVATE sim_qvfr_acc_inproc)
endif()
# What the tests load or start from beside the program: the layer, the launcher (the dump helper).
add_dependencies(sim_qvfr_tests sim_qvfr sim_qvfr_launcher)
# One source can supply several CTest entries, e.g. the AC WARP variants.
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/verification-sources.tsv" CONTENT "${_test_sources}")
# A deterministic link (no time stamp in the exe): a build that changed nothing the tests use relinks to the same
# bytes, which Windows Defender has already checked.
target_link_options(sim_qvfr_tests PRIVATE /Brepro)
# dinput8.dll delay-loaded as in the layer (above): implicit_start_test's copies of this program are the "other
# OpenXR program" the layer must leave alone, so they start without it, as such a program does.
target_link_options(sim_qvfr_tests PRIVATE /DELAYLOAD:DINPUT8.dll)
target_link_libraries(sim_qvfr_tests PRIVATE delayimp)

# The test program and the test helper: version info like the shipped binaries, and no manifest. Windows Defender
# quarantined small unsigned test exes (Program:Win32/Wacapew.A!ml, Trojan:Win32/Cloxer). Scans of variants of the
# same exe: the linker's default manifest is what got them flagged (with or without version info); with no manifest
# they are clean. Their manifest only asked to run as the invoker, which an x64 console exe does without one.
# The game mods and their in-process copies take the same precompiled headers: their sources are about half of a clean
# build, and the standard headers were most of a small source's compile time (clean build ~190 s -> ~145 s).
foreach(_pch_target sim_qvfr_scs sim_qvfr_scs_inproc sim_qvfr_xplane sim_qvfr_ace sim_qvfr_ace_inproc sim_qvfr_lmu
        sim_qvfr_lmu_inproc sim_qvfr_acc sim_qvfr_acc_inproc sim_qvfr_rf2)
  if(TARGET ${_pch_target})
    target_precompile_headers(${_pch_target} PRIVATE ${SIM_QVFR_PCH})
  endif()
endforeach()
get_property(_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_target IN LISTS _targets)
  get_target_property(_type ${_target} TYPE)
  get_target_property(_has_version_info ${_target} SIM_QVFR_VERSION_INFO)
  if(NOT _has_version_info AND _type STREQUAL "EXECUTABLE")
    sim_qvfr_version_info(${_target} ${_target}.exe VFT_APP "Sim-QVFR tests")
    target_link_options(${_target} PRIVATE /MANIFEST:NO)
  elseif(NOT _has_version_info AND _type STREQUAL "SHARED_LIBRARY")
    sim_qvfr_version_info(${_target} ${_target}.dll VFT_DLL "Sim-QVFR test helper (${_target})")
    target_link_options(${_target} PRIVATE /MANIFEST:NO)
  endif()
endforeach()

# The offline suite for ctest: every *_test above, side by side
# (`ctest --test-dir build -C Release -j 16 --output-on-failure`, `-R lmu` for some). Each test gets its own TEMP folder
# and log, so tests that use the same file names never meet, in one run or in two worktrees' runs at once. The folders
# are under the user's TEMP, not the build folder: some tests compare file times, which an exFAT drive keeps coarser.
enable_testing()
string(MD5 _build_hash ${CMAKE_CURRENT_BINARY_DIR})
string(SUBSTRING ${_build_hash} 0 8 _build_hash)
file(TO_CMAKE_PATH "$ENV{TEMP}" _temp)
set(_scratch_root ${_temp}/sim-qvfr-tests/${_build_hash})
set(_scratch_folders)
foreach(_test IN LISTS _tests)
  if(_test MATCHES "_test$" AND NOT _test STREQUAL "d3d12_multiview_test")
    file(TO_NATIVE_PATH ${_scratch_root}/${_test} _scratch)
    list(APPEND _scratch_folders ${_scratch})
    add_test(NAME ${_test} COMMAND sim_qvfr_tests ${_test})
    set_tests_properties(${_test} PROPERTIES
      ENVIRONMENT "TEMP=${_scratch};TMP=${_scratch};SIM_QVFR_LOG=${_scratch}\\test.log"
      FIXTURES_REQUIRED test_scratch
      TIMEOUT 120)
  endif()
endforeach()
# The D3D12 four views' WARP service in parts, each its own process at the same time (tests/multiview/main.cpp's
# kParts, the same names: d3d12_multiview_parts_test compares the lists). Each part takes 3 of ctest's -j slots, so a
# -j 16 run has at most five of them on WARP at once (one process took 354 s; the longest part now about 80 s).
set(SIM_QVFR_MULTIVIEW_PARTS logic service screen-masks screen-ao screen-tiles screen-reads sky-a sky-b sky-c sky-d)
foreach(_part IN LISTS SIM_QVFR_MULTIVIEW_PARTS)
  set(_name d3d12_multiview_test_${_part})
  file(TO_NATIVE_PATH ${_scratch_root}/${_name} _scratch)
  list(APPEND _scratch_folders ${_scratch})
  add_test(NAME ${_name} COMMAND sim_qvfr_tests d3d12_multiview_test --part ${_part})
  set_tests_properties(${_name} PROPERTIES
    ENVIRONMENT "TEMP=${_scratch};TMP=${_scratch};SIM_QVFR_LOG=${_scratch}\\test.log"
    FIXTURES_REQUIRED test_scratch
    LABELS gpu
    PROCESSORS 3
    TIMEOUT 300)
endforeach()
# The D3D12 paced presenter's scenes in two entries of the same program, each under the 300 s of the gpu tests: its
# refresh scenes (about 130 s) alone, and the rest (tests/framegen_paced_d3d12_presenter_test.cpp SQVFR_PRESENTER_PART).
set_property(TEST framegen_paced_d3d12_presenter_test APPEND PROPERTY ENVIRONMENT "SQVFR_PRESENTER_PART=rest")
file(TO_NATIVE_PATH ${_scratch_root}/framegen_paced_d3d12_presenter_refresh_test _scratch)
list(APPEND _scratch_folders ${_scratch})
add_test(NAME framegen_paced_d3d12_presenter_refresh_test COMMAND sim_qvfr_tests framegen_paced_d3d12_presenter_test)
set_tests_properties(framegen_paced_d3d12_presenter_refresh_test PROPERTIES
  ENVIRONMENT "TEMP=${_scratch};TMP=${_scratch};SIM_QVFR_LOG=${_scratch}\\test.log;SQVFR_PRESENTER_PART=refresh"
  FIXTURES_REQUIRED test_scratch)
# The same for the hook-up test, one entry a part (tests/framegen_paced_d3d12_hookup_test.cpp's kScenes, the same
# names), each under 200 s of the 300 (measured 56-164 s): a scene takes 2-80 s, an automatic one 50-150 s, each session's
# first warp about 7 s on WARP.
# framegen_paced_d3d12_hookup_test itself makes no device: it checks these entries cover every scene once.
# The premature allocator reuse check has its own disposable WARP device and exit status.
set(SIM_QVFR_HOOKUP_PARTS rest_a rest_b rest_c rest_d automatic_a automatic_b automatic_c trace held_control)
string(REPLACE ";" "," _hookup_parts "${SIM_QVFR_HOOKUP_PARTS}")
set_property(TEST framegen_paced_d3d12_hookup_test APPEND PROPERTY ENVIRONMENT "SQVFR_HOOKUP_CHECK_PARTS=${_hookup_parts}")
set(_hookup_tests)
foreach(_hookup_part IN LISTS SIM_QVFR_HOOKUP_PARTS)
  set(_name framegen_paced_d3d12_hookup_${_hookup_part}_test)
  list(APPEND _hookup_tests ${_name})
  file(TO_NATIVE_PATH ${_scratch_root}/${_name} _scratch)
  list(APPEND _scratch_folders ${_scratch})
  add_test(NAME ${_name} COMMAND sim_qvfr_tests framegen_paced_d3d12_hookup_test)
  set_tests_properties(${_name} PROPERTIES
    ENVIRONMENT "TEMP=${_scratch};TMP=${_scratch};SIM_QVFR_LOG=${_scratch}\\test.log;SQVFR_HOOKUP_PART=${_hookup_part}"
    FIXTURES_REQUIRED test_scratch)
endforeach()
add_test(NAME d3d12_multiview_parts_test COMMAND sim_qvfr_tests d3d12_multiview_test --check-parts
  ${SIM_QVFR_MULTIVIEW_PARTS})
set_tests_properties(d3d12_multiview_parts_test PROPERTIES TIMEOUT 60)
# Tests that measure the machine's own timing run alone (ctest waits for the others, then starts nothing beside them).
# Side by side with the suite, which keeps every logical processor busy, they measure the contention instead:
# - load_test's live check compares the CPU sampler's share for a spinning thread with what the thread counted itself;
#   on a saturated machine the two drift apart by 6-9 points (78 vs 85%, 70 vs 79%), past its 5-point tolerance.
# - turbo_test's frame loop checks the game's xrWaitFrame returns within 3 ms instead of blocking for an 8 ms display
#   slot; the call takes only a mutex, but a descheduled game thread misses that budget.
# - framegen_paced_presenter_test plays a 50 Hz game and headset in real time and counts the refreshes that repeat a frame.
# - framegen_paced_d3d12_flow_test's late_off needs its first look at a hung run within 100 ms of the run.
# All passed every time alone. Run serially, they keep their tolerances and still prove the same things.
set_tests_properties(load_test turbo_test framegen_paced_presenter_test framegen_paced_d3d12_presenter_test
  framegen_paced_d3d12_presenter_refresh_test ${_hookup_tests} framegen_paced_d3d12_flow_test
  PROPERTIES RUN_SERIAL TRUE)
# Under concurrent WARP load the volumes test intermittently reports extra GPU validation errors
# on dispatch. Keep validation and its deliberate depth-state error enabled, and run it alone.
set_tests_properties(vectors_volumes_d3d12_test PROPERTIES RUN_SERIAL TRUE)
# The tests that make a D3D11/D3D12 device (hardware or WARP): label gpu, so package.ps1 runs them under its PC-wide
# lock (tools\gpu_test_lock.ps1, one package's GPU tests at a time) and the rest beside any other run; 300 s each, as a
# net under another run's load (accfg14: 20-30 s tests hit 120 s with two packages' replays on the GPU at once).
set(SIM_QVFR_GPU_TESTS
  acc_api_focus_test acc_cut_picture_test acc_rt_round4_test acc_framegen_vectors_test acc_settings_variants_test cas_sharpen_test
  color_grade_test compositor_test d3d11_compositor_test d3d11_copy_guard_test d3d11_debug_test d3d11_state_test
  d3d12_trace_test depth_probe_test dred_test dxbc_patch_test dxil_rewrite_test d3d12_multiview_test d3d12_multiview_exit_test d3d12_multiview_gpu_profile_test d3d12_multiview_framegen_test object_motion_test object_volumes_motion_test object_volumes_head_test object_volumes_wheel_test object_volumes_cars_test object_volumes_relative_test focus_outline_test framegen_interp_test framegen_test
  framegen_paced_warp_test framegen_paced_presenter_test framegen_paced_d3d12_presenter_test framegen_paced_d3d12_thin_test
  framegen_paced_d3d12_presenter_refresh_test ${_hookup_tests}
  framegen_paced_d3d12_dump_replay_test
  framegen_paced_d3d12_warp_test framegen_paced_d3d12_picture_test
  framegen_paced_d3d12_sizes_test framegen_paced_d3d12_flow_test framegen_paced_d3d12_rooms_test framegen_vectors_test vectors_volumes_d3d12_test gpu_frame_timer_test gpu_marks_test lmu_car_light_test lmu_car_slot_test lmu_car_slots_pass_test screen_changes_test screen_marks_module_test lmu_dash_digits_test lmu_dash_probe_test
  lmu_car_track_test lmu_corridor_test lmu_glare_test lmu_mvr_pass_test lmu_mvr_probe_test load_test mod_api_test
  object_vtable_test panel_upload_test pass_census_test quad_flow_test replay_focus_test replay_probe_test
  mirror_share_test scs_corner_test scs_framegen_test scs_pass_probe_test view_resample_test vram_census_test warp_replay_test
  sdk_abi1_compat_test sdk_abi1_compat_v2_0_1_test multi_view_slots_test compare_regions_test ac_w0_warp_test multi_view_keep_hooks_test
  texture_widen_test ms_dims_twin_test multi_view_adopt_test ac_w0_adopt_warp_test
  multi_view_adopt_cases_test ac_asked_copy_test texture_widen_getdesc_test ac_w0_csp_warp_test
  ac_w0_csp_real_warp_test sample_scale_twin_test ac_w0_sample_scale_warp_test ac_w3_warp_test
  ac_layout_probe_warp_test ac_w3b_warp_test
  # Assetto Corsa's other WARP tests (mod 0.9.0: ac_w4_warp_test's clean-ini session took it near 120 s under the suite)
  ac_w1_warp_test ac_w2_warp_test ac_w4_warp_test ac_w0_vs_texel_warp_test ac_mask_test ac_w3m_warp_test ac_off_warp_test ac_off_skip_warp_test ac_look_off_warp_test
  ac_framegen_test ac_framegen_warp_test ac_framegen_off_warp_test ac_dlss_warp_test ac_cars_warp_test
  ac_resolve_test upscale_service_test ac_upscale_tonemap_warp_test ac_player_warp_test ac_old_core_warp_test
  ace_shadow_jitter_test)
foreach(_test IN LISTS SIM_QVFR_GPU_TESTS)
  if(TEST ${_test})
    set_tests_properties(${_test} PROPERTIES LABELS gpu TIMEOUT 300)
  endif()
endforeach()
# ACC's settings variants run ten WARP frames' worth of processes one after another (about a minute alone).
set_tests_properties(acc_settings_variants_test PROPERTIES TIMEOUT 900)
# Assetto Corsa's player features: 15 sessions, eight of them past the verdict's 600 scene frames (about two minutes
# alone).
set_tests_properties(ac_player_warp_test PROPERTIES TIMEOUT 900)
# A game's dumps replayed at the eye's full size on WARP (with SQVFR_PACED_DUMP_DIR; skipped at once without).
set_tests_properties(framegen_paced_d3d12_dump_replay_test PROPERTIES TIMEOUT 1800 SKIP_RETURN_CODE 77)
add_test(NAME mod_api_shim_test COMMAND mod_api_shim_test)
add_test(NAME test_scratch COMMAND ${CMAKE_COMMAND} -E make_directory ${_scratch_folders})
set_tests_properties(test_scratch PROPERTIES FIXTURES_SETUP test_scratch)
