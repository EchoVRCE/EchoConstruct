# EchoNetFence.dll: a TEST-ONLY plugin for staging launches (see EchoNetFence.cpp). Deliberately not
# part of the root build, so nothing that ships can pick it up. MinHook is not vendored in this repo;
# point MINHOOK_DIR at a MinHook source tree (the EchoReplay copy is v1.3.4-11-g1e9ad1e).
cmake_minimum_required(VERSION 3.20)
project(EchoNetFence LANGUAGES C CXX)

set(MINHOOK_DIR "" CACHE PATH "MinHook source tree (include/, src/) -- pass -DMINHOOK_DIR=<path>")
if(NOT EXISTS "${MINHOOK_DIR}/include/MinHook.h")
    message(FATAL_ERROR "MINHOOK_DIR is not set to a MinHook source tree (looked for "
                        "${MINHOOK_DIR}/include/MinHook.h). Configure with "
                        "-DMINHOOK_DIR=<path to a MinHook v1.3.4 checkout>")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

add_library(minhook_fence STATIC
    "${MINHOOK_DIR}/src/buffer.c" "${MINHOOK_DIR}/src/hook.c" "${MINHOOK_DIR}/src/trampoline.c"
    "${MINHOOK_DIR}/src/hde/hde32.c" "${MINHOOK_DIR}/src/hde/hde64.c")
target_include_directories(minhook_fence PUBLIC "${MINHOOK_DIR}/include")

add_library(EchoNetFence SHARED EchoNetFence.cpp)
target_link_libraries(EchoNetFence PRIVATE minhook_fence ws2_32)
target_compile_options(EchoNetFence PRIVATE /W4 /WX)
target_compile_definitions(EchoNetFence PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

add_executable(fence_check fence_check.cpp)
target_link_libraries(fence_check PRIVATE ws2_32)
target_compile_options(fence_check PRIVATE /W4 /WX)
target_compile_definitions(fence_check PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WINSOCK_DEPRECATED_NO_WARNINGS)
