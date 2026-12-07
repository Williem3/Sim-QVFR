# The SDK's demo game (main.cpp): a small OpenXR + D3D11 VR app to try a mod on (examples/demo-mod).
#   cmake -S examples/demo-game -B build-game -A x64
#   cmake --build build-game --config Release
# The exe: build-game/Release/SqvfrDemoGame.exe. The demo mod's mod.json names it, so put it in a folder of its own and
# choose that folder in the launcher's Launch checks (Steam doesn't have it).
cmake_minimum_required(VERSION 3.21)
project(sqvfr_demo_game CXX)

# OpenXR's headers: the SDK's include\ (a packaged SDK), else the Sim-QVFR repository's third_party.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../../include/openxr/openxr.h")
  set(OPENXR_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../../include")
else()
  set(OPENXR_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../../../third_party/openxr/include")
endif()

add_executable(SqvfrDemoGame main.cpp mini_loader.cpp)
target_include_directories(SqvfrDemoGame PRIVATE "${OPENXR_INCLUDE}")
target_compile_features(SqvfrDemoGame PRIVATE cxx_std_17)
target_compile_definitions(SqvfrDemoGame PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
if(MSVC)
  target_compile_options(SqvfrDemoGame PRIVATE /W4 /permissive- /utf-8)
endif()
target_link_libraries(SqvfrDemoGame PRIVATE d3d11 dxgi d3dcompiler)
set_target_properties(SqvfrDemoGame PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
