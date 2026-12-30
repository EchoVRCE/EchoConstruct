# xatlas (MIT, https://github.com/jpcy/xatlas, commit f700c7790aaa030e794b52ba7791a05c085faf0c),
# source/xatlas/xatlas.{h,cpp} unmodified. BK4b: the importer's lightmap UV unwrap.
# Built without echo_flags (/W4 /WX is our bar, not upstream's); the header is a SYSTEM include.
add_library(echo_xatlas STATIC xatlas.cpp)
target_include_directories(echo_xatlas SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
# Single-threaded, so an unwrap is byte-identical run to run by construction rather than by the
# scheduler happening to finish its chart groups in the same order.
target_compile_definitions(echo_xatlas PRIVATE XA_MULTITHREADED=0)
if(MSVC)
    target_compile_options(echo_xatlas PRIVATE /W0)
endif()

# The module targets exist before this directory is added (CMakeLists.txt).
target_link_libraries(importers PRIVATE echo_xatlas)
