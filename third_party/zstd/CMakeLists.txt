# zstd v1.5.6 (BSD, https://github.com/facebook/zstd, tag v1.5.6 = 794ea1b0afca0f020f4e57b6732332231fb23c70),
# the decompressor sources (the first-run corpus extraction) and the compressor sources (the .nevrmap writer), unmodified.
enable_language(C)
add_library(echo_zstd_decompress STATIC
    lib/common/debug.c
    lib/common/entropy_common.c
    lib/common/error_private.c
    lib/common/fse_decompress.c
    lib/common/xxhash.c
    lib/common/zstd_common.c
    lib/decompress/huf_decompress.c
    lib/decompress/zstd_ddict.c
    lib/decompress/zstd_decompress.c
    lib/decompress/zstd_decompress_block.c)
target_include_directories(echo_zstd_decompress SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/lib")
# MSVC cannot assemble huf_decompress_amd64.S, so the C Huffman decoder is used.
target_compile_definitions(echo_zstd_decompress PRIVATE ZSTD_DISABLE_ASM)

# The compressor sources of the same tag, unmodified: the .nevrmap writer's level-19 frames (CDN_DESIGN 4.4).
add_library(echo_zstd_compress STATIC
    lib/common/pool.c
    lib/common/threading.c
    lib/compress/fse_compress.c
    lib/compress/hist.c
    lib/compress/huf_compress.c
    lib/compress/zstd_compress.c
    lib/compress/zstd_compress_literals.c
    lib/compress/zstd_compress_sequences.c
    lib/compress/zstd_compress_superblock.c
    lib/compress/zstd_double_fast.c
    lib/compress/zstd_fast.c
    lib/compress/zstd_lazy.c
    lib/compress/zstd_ldm.c
    lib/compress/zstd_opt.c
    lib/compress/zstdmt_compress.c)
target_include_directories(echo_zstd_compress SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/lib")
target_compile_definitions(echo_zstd_compress PRIVATE ZSTD_DISABLE_ASM)
target_link_libraries(echo_zstd_compress PUBLIC echo_zstd_decompress)

# The module targets exist before this directory is added (CMakeLists.txt).
target_link_libraries(distribution PRIVATE echo_zstd_decompress)
target_link_libraries(distribution PRIVATE echo_zstd_compress)
target_link_libraries(quest PRIVATE echo_zstd_decompress)
