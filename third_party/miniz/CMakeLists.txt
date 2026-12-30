# miniz 3.0.2 (MIT, https://github.com/richgel999/miniz, tag 3.0.2), the split sources unmodified.
# Used by the .kfclvl writer (src/distribution) and by the loader (EchoMapLoader).
enable_language(C)
set(echo_miniz_sources miniz.c miniz_tdef.c miniz_tinfl.c miniz_zip.c)

add_library(echo_miniz STATIC ${echo_miniz_sources})
target_include_directories(echo_miniz PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
# No file time and no stdio: the writer leaves DOS time zero and only writes to memory.
target_compile_definitions(echo_miniz PUBLIC MINIZ_NO_TIME MINIZ_NO_STDIO _CRT_SECURE_NO_WARNINGS)

# The same sources on the static CRT, for EchoMapLoader.dll (MSVC_RUNTIME_LIBRARY MultiThreaded):
# an object built for the DLL CRT fails to link there with a RuntimeLibrary mismatch.
add_library(echo_miniz_mt STATIC ${echo_miniz_sources})
target_include_directories(echo_miniz_mt PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(echo_miniz_mt PUBLIC MINIZ_NO_TIME MINIZ_NO_STDIO _CRT_SECURE_NO_WARNINGS)
set_target_properties(echo_miniz_mt PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")

# The module targets exist before this directory is added (CMakeLists.txt), so the writer's link
# lives here with the target it links.
target_link_libraries(distribution PRIVATE echo_miniz)
# PF1: echo_editor --capture writes its frames as PNG.
target_link_libraries(shell-ui PRIVATE echo_miniz)
# FID: echo_fid writes its sheets and canonical frames as PNG.
if(TARGET echo_fid)
    target_link_libraries(echo_fid PRIVATE echo_miniz)
endif()
