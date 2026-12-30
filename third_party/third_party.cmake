# Vendored UI libraries (owned by U1), pinned in third_party/pins.tsv. Sets ECHO_THIRD_PARTY_UI to the
# targets echo_editor links. Built without echo_flags: /W4 /WX is our
# bar for our code, not for upstream sources we do not edit. Their headers are SYSTEM includes so our
# own /W4 translation units stay warning-clean while including them.

set(ECHO_THIRD_PARTY "${CMAKE_CURRENT_LIST_DIR}")

add_library(imgui STATIC
    "${ECHO_THIRD_PARTY}/imgui/imgui.cpp"
    "${ECHO_THIRD_PARTY}/imgui/imgui_demo.cpp"
    "${ECHO_THIRD_PARTY}/imgui/imgui_draw.cpp"
    "${ECHO_THIRD_PARTY}/imgui/imgui_tables.cpp"
    "${ECHO_THIRD_PARTY}/imgui/imgui_widgets.cpp"
    "${ECHO_THIRD_PARTY}/imgui/backends/imgui_impl_win32.cpp"
    "${ECHO_THIRD_PARTY}/imgui/backends/imgui_impl_dx12.cpp")
target_include_directories(imgui SYSTEM PUBLIC
    "${ECHO_THIRD_PARTY}/imgui"
    "${ECHO_THIRD_PARTY}/imgui/backends")
target_compile_definitions(imgui PUBLIC IMGUI_DEFINE_MATH_OPERATORS UNICODE _UNICODE)
target_link_libraries(imgui PUBLIC d3d12 dxgi d3dcompiler dwmapi)
if(ECHO_UI_TEST_HOOKS)
    target_sources(imgui PRIVATE "${ECHO_THIRD_PARTY}/imgui_hooks/imgui_test_hooks.cpp")
    target_include_directories(imgui SYSTEM PUBLIC "${ECHO_THIRD_PARTY}/imgui_hooks")
    target_compile_definitions(imgui PUBLIC IMGUI_ENABLE_TEST_ENGINE)
endif()


add_library(imguizmo STATIC "${ECHO_THIRD_PARTY}/imguizmo/ImGuizmo.cpp")
target_include_directories(imguizmo SYSTEM PUBLIC "${ECHO_THIRD_PARTY}/imguizmo")
target_link_libraries(imguizmo PUBLIC imgui)

add_library(imgui_node_editor STATIC
    "${ECHO_THIRD_PARTY}/imgui-node-editor/crude_json.cpp"
    "${ECHO_THIRD_PARTY}/imgui-node-editor/imgui_canvas.cpp"
    "${ECHO_THIRD_PARTY}/imgui-node-editor/imgui_node_editor.cpp"
    "${ECHO_THIRD_PARTY}/imgui-node-editor/imgui_node_editor_api.cpp")
target_include_directories(imgui_node_editor SYSTEM PUBLIC "${ECHO_THIRD_PARTY}/imgui-node-editor")
target_link_libraries(imgui_node_editor PUBLIC imgui)

# Lucide's icon macros; header-only.
add_library(lucide_icons INTERFACE)
target_include_directories(lucide_icons SYSTEM INTERFACE "${ECHO_THIRD_PARTY}/lucide")

set(ECHO_THIRD_PARTY_UI imgui imguizmo imgui_node_editor lucide_icons)

# The editor reads its fonts and UI text from `ui/` and the script node catalogue from `script/` (echo_script_catalog),
# beside the executable, so a build directory and an installed copy resolve them the same way.
# ECHO_UI_FILES is also what the release package installs to ui/ (CMakeLists.txt), so the two cannot drift.
set(ECHO_UI_FILES
    "${ECHO_THIRD_PARTY}/fonts/Inter-Regular.ttf"
    "${ECHO_THIRD_PARTY}/fonts/Inter-SemiBold.ttf"
    "${ECHO_THIRD_PARTY}/fonts/JetBrainsMono-Regular.ttf"
    "${ECHO_THIRD_PARTY}/lucide/lucide.ttf"
    "${CMAKE_SOURCE_DIR}/data/ui/ui_text.tsv"
    "${CMAKE_SOURCE_DIR}/data/ui/search_words.tsv"
    "${CMAKE_SOURCE_DIR}/data/ui/finding_text.tsv")
# Both tables also read every .tsv of their .d folder (ui::text_fragments); the folders are rebuilt whole so a
# removed fragment does not linger beside the exe.
file(GLOB ECHO_UI_TEXT_FRAGMENTS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/data/ui/ui_text.d/*.tsv")
file(GLOB ECHO_FINDING_TEXT_FRAGMENTS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/data/ui/finding_text.d/*.tsv")
function(echo_copy_ui_assets target)
    set(ui_dir "$<TARGET_FILE_DIR:${target}>/ui")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${ui_dir}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${ECHO_UI_FILES} "${ui_dir}"
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${ui_dir}/ui_text.d" "${ui_dir}/finding_text.d"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${ui_dir}/ui_text.d" "${ui_dir}/finding_text.d"
        COMMAND "${CMAKE_COMMAND}" -E copy ${ECHO_UI_TEXT_FRAGMENTS} "${ui_dir}/ui_text.d"
        COMMAND "${CMAKE_COMMAND}" -E copy ${ECHO_FINDING_TEXT_FRAGMENTS} "${ui_dir}/finding_text.d"
        VERBATIM)
endfunction()

# The script node catalogue beside every executable that judges or exports graphs, as the editor reads it
# (find_script_catalog_files). `script/` mirrors data/'s script files: NodeCatalog::load finds the events and
# scripts/expression_sweep.tsv beside script_exit_pins.tsv. Its own target, so a test-only build exports
# through the same files the shipped editor does.
file(GLOB ECHO_SCRIPT_CATALOG CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tools/script-harness/catalog/*")
file(GLOB_RECURSE ECHO_SCRIPT_DATA CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/data/scripts/*")
set(ECHO_SCRIPT_CATALOG_STAMP "${CMAKE_BINARY_DIR}/script/script_catalog.stamp")
add_custom_command(OUTPUT "${ECHO_SCRIPT_CATALOG_STAMP}"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
        "${CMAKE_SOURCE_DIR}/tools/script-harness/catalog" "${CMAKE_BINARY_DIR}/script/catalog"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_SOURCE_DIR}/data/script_exit_pins.tsv" "${CMAKE_SOURCE_DIR}/data/script_events.tsv"
        "${CMAKE_BINARY_DIR}/script"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_SOURCE_DIR}/data/scripts" "${CMAKE_BINARY_DIR}/script/scripts"
    COMMAND "${CMAKE_COMMAND}" -E touch "${ECHO_SCRIPT_CATALOG_STAMP}"
    DEPENDS "${CMAKE_SOURCE_DIR}/data/script_exit_pins.tsv" "${CMAKE_SOURCE_DIR}/data/script_events.tsv"
            ${ECHO_SCRIPT_CATALOG} ${ECHO_SCRIPT_DATA}
    VERBATIM)
add_custom_target(echo_script_catalog DEPENDS "${ECHO_SCRIPT_CATALOG_STAMP}")

# The map, prefab and starter-graph templates in `templates/` beside every executable that reads them there, as the
# editor does. Its own target, so a test-only build reads the same files the shipped editor does.
file(GLOB_RECURSE ECHO_TEMPLATE_DATA CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/data/templates/*")
set(ECHO_TEMPLATES_STAMP "${CMAKE_BINARY_DIR}/templates.stamp")
add_custom_command(OUTPUT "${ECHO_TEMPLATES_STAMP}"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_SOURCE_DIR}/data/templates" "${CMAKE_BINARY_DIR}/templates"
    COMMAND "${CMAKE_COMMAND}" -E touch "${ECHO_TEMPLATES_STAMP}"
    DEPENDS ${ECHO_TEMPLATE_DATA}
    VERBATIM)
add_custom_target(echo_templates DEPENDS "${ECHO_TEMPLATES_STAMP}")

# Every executable that can bake reads its calibration and level verdicts from bake/ beside it (calibration_table,
# lighting_derivation), and without it bakes Uncalibrated with no warning. The copy is its own target
# with tracked inputs, so a test-only build gets it and an edit to data/ alone refreshes it.
# The fits are mirrored, not copied over: a fit the checkout dropped must not stay live beside the build's exe. The
# set matches the package's (CMakeLists.txt install rule).
file(GLOB ECHO_DERIVED_LIGHTING CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/data/derived_lighting/*.lighting"
    "${CMAKE_SOURCE_DIR}/data/derived_lighting/fits.tsv" "${CMAKE_SOURCE_DIR}/data/derived_lighting/unsolved_approved.tsv")
file(GLOB ECHO_SOLVED_LIGHTING CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/data/solved_lighting/*.tsv"
    "${CMAKE_SOURCE_DIR}/data/solved_lighting/older/*.tsv")
set(ECHO_BAKE_DATA_STAMP "${CMAKE_BINARY_DIR}/bake/bake_data.stamp")
# A source tree can lack either folder of its own, and
# copy_if_different with no source file is an error.
set(echo_copy_derived_lighting "")
if(ECHO_DERIVED_LIGHTING)
    set(echo_copy_derived_lighting COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${ECHO_DERIVED_LIGHTING}
        "${CMAKE_BINARY_DIR}/bake/derived_lighting")
endif()
set(echo_copy_solved_lighting "")
if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/data/solved_lighting")
    set(echo_copy_solved_lighting COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_SOURCE_DIR}/data/solved_lighting"
        "${CMAKE_BINARY_DIR}/bake/solved_lighting")
endif()
add_custom_command(OUTPUT "${ECHO_BAKE_DATA_STAMP}"
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/bake/derived_lighting"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bake/derived_lighting"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_SOURCE_DIR}/data/bake_calibration.tsv" "${CMAKE_SOURCE_DIR}/data/bake_level_verdicts.tsv" "${CMAKE_BINARY_DIR}/bake"
    ${echo_copy_derived_lighting}
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bake/solved_lighting"
    ${echo_copy_solved_lighting}
    COMMAND "${CMAKE_COMMAND}" -E touch "${ECHO_BAKE_DATA_STAMP}"
    DEPENDS "${CMAKE_SOURCE_DIR}/data/bake_calibration.tsv" "${CMAKE_SOURCE_DIR}/data/bake_level_verdicts.tsv" ${ECHO_DERIVED_LIGHTING} ${ECHO_SOLVED_LIGHTING}
    VERBATIM)
add_custom_target(echo_bake_data DEPENDS "${ECHO_BAKE_DATA_STAMP}")

# echo_editor is declared after this file is included, so the copy is attached once the directory is done.
function(echo_attach_ui_assets)
    if(TARGET echo_editor)
        echo_copy_ui_assets(echo_editor)
        add_dependencies(echo_editor echo_bake_data echo_script_catalog echo_templates)
    endif()
    if(TARGET echo_play)
        add_dependencies(echo_play echo_bake_data)
    endif()
    # Tests that export through ui::script_catalog() read the installed catalogue, as the editor does.
    foreach(test starter_graphs_tests template_scripts_tests script_graph_tests)
        if(TARGET ${test})
            add_dependencies(${test} echo_script_catalog)
        endif()
    endforeach()
    # prefab_apply builds prefabs from templates/prefabs and their starter graphs from templates/graphs.
    if(TARGET prefab_apply_tests)
        add_dependencies(prefab_apply_tests echo_templates)
    endif()
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL echo_attach_ui_assets)

# DirectXTex (BK2), pinned in pins.tsv: the reference BC6H/BC5/BC4 block codecs and the DirectCompute
# BC6H encoder. Only the library sources the codecs need are vendored. Its compute shaders are
# compiled at build time by upstream's own CompileShaders.cmd with the SDK's fxc (no network).
set(ECHO_DXTEX "${ECHO_THIRD_PARTY}/directxtex/DirectXTex")
set(ECHO_DXTEX_SHADERS "${CMAKE_BINARY_DIR}/directxtex_shaders")
find_program(ECHO_FXC fxc HINTS "$ENV{WindowsSdkVerBinPath}x64" REQUIRED)
file(MAKE_DIRECTORY "${ECHO_DXTEX_SHADERS}")
file(TO_NATIVE_PATH "${ECHO_DXTEX}/Shaders/CompileShaders.cmd" ECHO_DXTEX_COMPILE_SHADERS)
add_custom_command(
    OUTPUT "${ECHO_DXTEX_SHADERS}/BC6HEncode_EncodeBlockCS.inc"
    COMMAND "${CMAKE_COMMAND}" -E env "CompileShadersOutput=${ECHO_DXTEX_SHADERS}" "LegacyShaderCompiler=${ECHO_FXC}"
            cmd /c "${ECHO_DXTEX_COMPILE_SHADERS}" > "${ECHO_DXTEX_SHADERS}/compileshaders.log"
    WORKING_DIRECTORY "${ECHO_DXTEX}/Shaders"
    DEPENDS "${ECHO_DXTEX}/Shaders/BC6HEncode.hlsl" "${ECHO_DXTEX}/Shaders/BC7Encode.hlsl"
    COMMENT "fxc DirectXTex BC6H/BC7 compute shaders"
    VERBATIM)
add_library(echo_directxtex STATIC
    "${ECHO_DXTEX}/BC.cpp" "${ECHO_DXTEX}/BC4BC5.cpp" "${ECHO_DXTEX}/BC6HBC7.cpp"
    "${ECHO_DXTEX}/BCDirectCompute.cpp" "${ECHO_DXTEX}/DirectXTexCompress.cpp"
    "${ECHO_DXTEX}/DirectXTexCompressGPU.cpp" "${ECHO_DXTEX}/DirectXTexConvert.cpp"
    "${ECHO_DXTEX}/DirectXTexD3D11.cpp" "${ECHO_DXTEX}/DirectXTexDDS.cpp" "${ECHO_DXTEX}/DirectXTexFlipRotate.cpp"
    "${ECHO_DXTEX}/DirectXTexHDR.cpp" "${ECHO_DXTEX}/DirectXTexImage.cpp" "${ECHO_DXTEX}/DirectXTexMipmaps.cpp"
    "${ECHO_DXTEX}/DirectXTexMisc.cpp" "${ECHO_DXTEX}/DirectXTexNormalMaps.cpp" "${ECHO_DXTEX}/DirectXTexPMAlpha.cpp"
    "${ECHO_DXTEX}/DirectXTexResize.cpp" "${ECHO_DXTEX}/DirectXTexTGA.cpp" "${ECHO_DXTEX}/DirectXTexUtil.cpp"
    "${ECHO_DXTEX}/DirectXTexWIC.cpp"
    "${ECHO_DXTEX_SHADERS}/BC6HEncode_EncodeBlockCS.inc")
target_include_directories(echo_directxtex SYSTEM PUBLIC "${ECHO_DXTEX}")
target_include_directories(echo_directxtex PRIVATE "${ECHO_DXTEX_SHADERS}")
target_compile_definitions(echo_directxtex PRIVATE _UNICODE UNICODE)
target_link_libraries(echo_directxtex PUBLIC d3d11 dxgi dxguid ole32 windowscodecs)

# bc7e (TEXPERF-FIX-2), pinned in pins.tsv: the CPU BC7 encoder, compiled by ISPC for SSE2, SSE4.1, AVX2 and
# AVX-512 with runtime dispatch, and linked statically. ISPC is fetched, not vendored: its ispc.exe is 288 MB, past
# what a git host stores. The release zip is downloaded once per machine into ECHO_TOOL_CACHE and checked by
# sha256; offline, put ispc.exe (the same hash) at the path the error names.
set(ECHO_ISPC_VERSION 1.30.0)
set(ECHO_ISPC_ZIP_SHA256 e126a78fd15f12475bac6204f2536b3986e07973127e4f8e7336c3d304c4a69f)
set(ECHO_ISPC_EXE_SHA256 72ae45de0dba4e8ecd9d0bd605f684f1222183d2e9bae32f3111fa38b948ad93)
if(DEFINED ENV{LOCALAPPDATA})
    set(echo_tool_cache_default "$ENV{LOCALAPPDATA}/EchoConstruct/build-tools")
else()
    set(echo_tool_cache_default "${CMAKE_BINARY_DIR}/build-tools")
endif()
set(ECHO_TOOL_CACHE "${echo_tool_cache_default}" CACHE PATH "Machine-wide cache for build-time tools fetched at configure time")
set(ECHO_ISPC "${ECHO_TOOL_CACHE}/ispc-${ECHO_ISPC_VERSION}/ispc.exe")
set(echo_ispc_hash "")
if(EXISTS "${ECHO_ISPC}")
    file(SHA256 "${ECHO_ISPC}" echo_ispc_hash)
endif()
if(NOT echo_ispc_hash STREQUAL ECHO_ISPC_EXE_SHA256)
    # Unique names, so two configures fetching at once cannot interleave their files.
    string(RANDOM LENGTH 12 echo_fetch_id)
    set(echo_ispc_zip "${ECHO_TOOL_CACHE}/ispc-${echo_fetch_id}.zip")
    set(echo_ispc_unzip "${ECHO_TOOL_CACHE}/ispc-${echo_fetch_id}")
    set(echo_ispc_url "https://github.com/ispc/ispc/releases/download/v${ECHO_ISPC_VERSION}/ispc-v${ECHO_ISPC_VERSION}-windows.zip")
    message(STATUS "Fetching ISPC ${ECHO_ISPC_VERSION} (138 MB, once per machine) into ${ECHO_TOOL_CACHE}")
    file(DOWNLOAD "${echo_ispc_url}" "${echo_ispc_zip}" EXPECTED_HASH SHA256=${ECHO_ISPC_ZIP_SHA256} TLS_VERIFY ON STATUS echo_fetch_status)
    list(GET echo_fetch_status 0 echo_fetch_code)
    if(NOT echo_fetch_code EQUAL 0)
        file(REMOVE "${echo_ispc_zip}")
        message(FATAL_ERROR "ISPC download failed (${echo_fetch_status}) from ${echo_ispc_url}.\n"
                            "Offline: put ispc.exe from that zip (sha256 ${ECHO_ISPC_EXE_SHA256}) at ${ECHO_ISPC}")
    endif()
    file(ARCHIVE_EXTRACT INPUT "${echo_ispc_zip}" DESTINATION "${echo_ispc_unzip}" PATTERNS "*/bin/ispc.exe" "*/LICENSE.txt")
    file(REMOVE "${echo_ispc_zip}")
    set(echo_ispc_root "${echo_ispc_unzip}/ispc-v${ECHO_ISPC_VERSION}-windows")
    file(SHA256 "${echo_ispc_root}/bin/ispc.exe" echo_ispc_hash)
    if(NOT echo_ispc_hash STREQUAL ECHO_ISPC_EXE_SHA256)
        message(FATAL_ERROR "ispc.exe from ${echo_ispc_url} has sha256 ${echo_ispc_hash}, expected ${ECHO_ISPC_EXE_SHA256}")
    endif()
    file(MAKE_DIRECTORY "${ECHO_TOOL_CACHE}/ispc-${ECHO_ISPC_VERSION}")
    file(COPY_FILE "${echo_ispc_root}/LICENSE.txt" "${ECHO_TOOL_CACHE}/ispc-${ECHO_ISPC_VERSION}/LICENSE.txt")
    file(RENAME "${echo_ispc_root}/bin/ispc.exe" "${ECHO_ISPC}" RESULT echo_ispc_rename)
    file(REMOVE_RECURSE "${echo_ispc_unzip}")
    if(NOT EXISTS "${ECHO_ISPC}")
        message(FATAL_ERROR "could not place ispc.exe at ${ECHO_ISPC} (${echo_ispc_rename})")
    endif()
endif()
set(ECHO_BC7E_OUT "${CMAKE_BINARY_DIR}/bc7e")
set(echo_bc7e_objects "${ECHO_BC7E_OUT}/bc7e.obj")
foreach(isa sse2 sse4 avx2 avx512skx)
    list(APPEND echo_bc7e_objects "${ECHO_BC7E_OUT}/bc7e_${isa}.obj")
endforeach()
file(MAKE_DIRECTORY "${ECHO_BC7E_OUT}")
add_custom_command(
    OUTPUT ${echo_bc7e_objects} "${ECHO_BC7E_OUT}/bc7e_ispc.h"
    COMMAND "${ECHO_ISPC}" "${ECHO_THIRD_PARTY}/bc7e/bc7e.ispc" -O2 --opt=fast-math --opt=disable-assertions --woff
            --arch=x86-64 --target=sse2-i32x4,sse4.1-i32x4,avx2-i32x8,avx512skx-x16
            -o "${ECHO_BC7E_OUT}/bc7e.obj" -h "${ECHO_BC7E_OUT}/bc7e_ispc.h"
    DEPENDS "${ECHO_THIRD_PARTY}/bc7e/bc7e.ispc"
    COMMENT "ispc bc7e.ispc"
    VERBATIM)
set_source_files_properties(${echo_bc7e_objects} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
add_library(echo_bc7e STATIC ${echo_bc7e_objects} "${ECHO_BC7E_OUT}/bc7e_ispc.h")
set_target_properties(echo_bc7e PROPERTIES LINKER_LANGUAGE CXX)
target_include_directories(echo_bc7e SYSTEM INTERFACE "${ECHO_BC7E_OUT}")

# meshoptimizer (S1b), pinned in pins.tsv: meshopt_simplify regenerates a cut model's coarse LOD tiers.
# Only the simplifier and the allocator it uses are vendored, unmodified.
add_library(echo_meshoptimizer STATIC
    "${ECHO_THIRD_PARTY}/meshoptimizer/simplifier.cpp"
    "${ECHO_THIRD_PARTY}/meshoptimizer/allocator.cpp")
target_include_directories(echo_meshoptimizer SYSTEM PUBLIC "${ECHO_THIRD_PARTY}/meshoptimizer")
if(MSVC)
    target_compile_options(echo_meshoptimizer PRIVATE /W0)
endif()
# The module targets exist before this file is included (CMakeLists.txt).
target_link_libraries(codecs PRIVATE echo_meshoptimizer)

# SPIRV-Cross (QSH P3), pinned in pins.tsv: the Quest-only fragment modules translate to HLSL in-process.
add_library(echo_spirv_cross STATIC
    "${ECHO_THIRD_PARTY}/spirv-cross/spirv_cross.cpp"
    "${ECHO_THIRD_PARTY}/spirv-cross/spirv_parser.cpp"
    "${ECHO_THIRD_PARTY}/spirv-cross/spirv_cross_parsed_ir.cpp"
    "${ECHO_THIRD_PARTY}/spirv-cross/spirv_cfg.cpp"
    "${ECHO_THIRD_PARTY}/spirv-cross/spirv_glsl.cpp"
    "${ECHO_THIRD_PARTY}/spirv-cross/spirv_hlsl.cpp")
target_include_directories(echo_spirv_cross SYSTEM PUBLIC "${ECHO_THIRD_PARTY}/spirv-cross")
if(MSVC)
    target_compile_options(echo_spirv_cross PRIVATE /W0)
endif()
target_link_libraries(quest PRIVATE echo_spirv_cross)

# Zydis (LIFT-2), pinned in pins.tsv and third_party/zydis/VERSION: the x86-64 decoder the script lifter
# cross-checks next_node with, and decodes general bodies with from LIFT-3. Amalgamated, unmodified.
enable_language(C)
add_library(echo_zydis STATIC "${ECHO_THIRD_PARTY}/zydis/Zydis.c")
target_include_directories(echo_zydis SYSTEM PUBLIC "${ECHO_THIRD_PARTY}/zydis")
target_compile_definitions(echo_zydis PUBLIC ZYDIS_STATIC_BUILD ZYCORE_STATIC_BUILD)
if(MSVC)
    target_compile_options(echo_zydis PRIVATE /W0)
endif()

# astc-encoder (QUEST-Q4a), pinned in pins.tsv: the ASTC decoder for the Quest texture gate, and the
# encoder Q4b builds on. A fixed ISA (SSE4.1, no AVX) so the output does not depend on the build machine;
# scalar encoded ~3x slower, too slow for a whole level.
file(GLOB ECHO_ASTCENC_SOURCES CONFIGURE_DEPENDS "${ECHO_THIRD_PARTY}/astcenc/*.cpp")
add_library(echo_astcenc STATIC ${ECHO_ASTCENC_SOURCES})
target_include_directories(echo_astcenc SYSTEM PUBLIC "${ECHO_THIRD_PARTY}/astcenc")
target_compile_definitions(echo_astcenc PRIVATE ASTCENC_NEON=0 ASTCENC_SVE=0 ASTCENC_SSE=41 ASTCENC_AVX=0
    ASTCENC_POPCNT=1 ASTCENC_F16C=0)
if(MSVC)
    target_compile_options(echo_astcenc PRIVATE /W0)
endif()
