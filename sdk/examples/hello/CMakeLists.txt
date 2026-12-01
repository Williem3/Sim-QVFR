# Builds the example mod on its own, from the SDK folder:
#   cmake -S examples/hello -B build -A x64
#   cmake --build build --config Release --target sqvfr_mod_zip_hello
# The zip (build/sqvfr-mod-hello-0.1.0.zip) is what a player drops on the launcher.
cmake_minimum_required(VERSION 3.21)
project(sqvfr_hello_mod CXX)

include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/SqvfrMod.cmake)

# The mod's id and version come from mod.json (they name the DLL, the mod folder and the zip).
sqvfr_add_mod(hello
  SOURCES hello.cpp
  MANIFEST ${CMAKE_CURRENT_LIST_DIR}/mod.json
  SETTINGS ${CMAKE_CURRENT_LIST_DIR}/settings.json)
