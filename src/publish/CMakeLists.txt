# The CDN publisher (CDN_DESIGN E2): echo_publish is the library the editor's Publish page (E3) also links;
# ec_publish is the one-command CLI over it.
add_library(echo_publish STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/split.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/recipe_check.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/bucket_dir.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/sign.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/manifest_merge.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/stock_list.cpp"
    # The hosted-bucket upload (CDN_UPLOAD_DESIGN): the seam, the S3 client, credentials, the engine, F2's git test.
    "${CMAKE_CURRENT_SOURCE_DIR}/remote.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/sigv4.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/remote_s3.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/credentials.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/closure.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/upload.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/overlay_store.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/git_tree.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/signing.cpp")
target_include_directories(echo_publish PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src/distribution/include"
    PRIVATE "${CMAKE_SOURCE_DIR}/third_party/monocypher/src")
# Monocypher's objects come from echo_nevr, which compiles them; linking them twice would duplicate the symbols.
# distribution is E0's stock lists (read_stock_hashes, IndexStockFacts); its public headers need foundation's.
target_link_libraries(echo_publish PUBLIC echo_flags echo_contracts foundation distribution PRIVATE echo_nevr echo_miniz echo_yyjson echo_zstd_decompress bcrypt
    winhttp ws2_32 advapi32)
target_compile_definitions(echo_publish PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

add_executable(ec_publish "${CMAKE_CURRENT_SOURCE_DIR}/ec_publish_main.cpp")
target_link_libraries(ec_publish PRIVATE echo_flags echo_publish)
# FWR-123: ec_publish_main shows refusal subjects through document-model's shown_actor_name.
target_link_libraries(ec_publish PRIVATE document-model)
target_compile_definitions(ec_publish PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
