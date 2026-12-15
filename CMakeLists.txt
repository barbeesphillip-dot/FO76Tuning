cmake_minimum_required(VERSION 3.20)
project(FO76Tuning LANGUAGES CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Build with Visual Studio 2022, x64 (cmake -A x64).")
endif()
set(RESHADE_DIR "" CACHE PATH "Root of a ReShade source checkout (with deps/imgui)")
if(NOT EXISTS "${RESHADE_DIR}/include/reshade.hpp")
  message(FATAL_ERROR "RESHADE_DIR must point to a ReShade source checkout")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

add_library(fo76tuning SHARED src/fo76_tuning.cpp)
set_target_properties(fo76tuning PROPERTIES OUTPUT_NAME "FO76Tuning" SUFFIX ".addon64")
target_include_directories(fo76tuning PRIVATE "${RESHADE_DIR}/include" "${RESHADE_DIR}/deps/imgui")
target_compile_definitions(fo76tuning PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(fo76tuning PRIVATE user32 advapi32 shell32 ole32 version)
