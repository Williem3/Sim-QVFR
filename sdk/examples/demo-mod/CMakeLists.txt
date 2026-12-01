# The SDK's demo mod (demo_mod.cpp): QVFR at a fixed size for the demo game (examples/demo-game).
#   cmake -S examples/demo-mod -B build-mod -A x64
#   cmake --build build-mod --config Release --target sqvfr_mod_zip_demo
# The zip (build-mod/sqvfr-mod-sqvfr-demo-0.1.0.zip) is what you drop on the launcher; or point developer mode at
# build-mod/mods/Release (README.md).
cmake_minimum_required(VERSION 3.21)
project(sqvfr_demo_mod CXX)

include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/SqvfrMod.cmake)

# The mod's id and version come from mod.json (they name the DLL, the mod folder and the zip).
sqvfr_add_mod(demo
  SOURCES demo_mod.cpp
  MANIFEST ${CMAKE_CURRENT_LIST_DIR}/mod.json
  SETTINGS ${CMAKE_CURRENT_LIST_DIR}/settings.json
  FILES ${CMAKE_CURRENT_LIST_DIR}/icon.png ${CMAKE_CURRENT_LIST_DIR}/views.png ${CMAKE_CURRENT_LIST_DIR}/layout.json)
target_link_libraries(sqvfr_mod_demo PRIVATE d3d11 bcrypt)
