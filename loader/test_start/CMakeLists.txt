# EchoConstructTestStart.dll, as part of the editor's build or on its own:
#   cmake -S loader/test_start -B <build folder> -G Ninja -DCMAKE_BUILD_TYPE=Release
#   ninja -C <build folder>
cmake_minimum_required(VERSION 3.25)
project(EchoConstructTestStart CXX RC)

cmake_path(GET CMAKE_CURRENT_SOURCE_DIR PARENT_PATH loader)
cmake_path(GET loader PARENT_PATH root)
add_library(EchoConstructTestStart MODULE test_start_entry.cpp left_over.cpp EchoConstructTestStart.rc
    "${loader}/plugin/command_line.cpp" "${loader}/plugin/engine_limits.cpp" "${loader}/plugin/offline_launch.cpp"
    "${loader}/plugin/vtable_slot.cpp" "${loader}/common/echo_hook.cpp")
target_include_directories(EchoConstructTestStart PRIVATE "${loader}/common" "${loader}/plugin" "${root}/src/distribution/include"
    "${root}/src/foundation/include")
target_compile_features(EchoConstructTestStart PRIVATE cxx_std_20)
target_compile_definitions(EchoConstructTestStart PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
# /Brepro: the same source and toolchain give the same bytes, so anyone can check the file we ship.
target_compile_options(EchoConstructTestStart PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W4;/WX;/permissive-;/EHsc;/Brepro>")
target_link_options(EchoConstructTestStart PRIVATE /Brepro "/PDBALTPATH:%_PDB%")
# It loads into the game and must not depend on a redistributable. Play looks for it beside the editor.
set_target_properties(EchoConstructTestStart PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
