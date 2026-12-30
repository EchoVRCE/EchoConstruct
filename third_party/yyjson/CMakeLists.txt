# yyjson 0.10.0 (MIT, https://github.com/ibireme/yyjson, tag 0.10.0): src/yyjson.c and src/yyjson.h unmodified,
# LICENSE beside them. The agent server's JSON reader (MCP_DESIGN 15.1, decision D5).
enable_language(C)
add_library(echo_yyjson STATIC yyjson.c)
target_include_directories(echo_yyjson SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(echo_yyjson PUBLIC YYJSON_DISABLE_UTILS=1)

# The module target exists before this directory is added (CMakeLists.txt), so its link lives here.
target_link_libraries(mcp PRIVATE echo_yyjson)
