cmake_minimum_required(VERSION 3.25)
project(EditorMk2 CXX)

# A release build (OFF) compiles no path of this machine into the editor: no checkout, no data folder.
option(ECHO_DEV_PATHS "Compile the checkout and ECHO_DATA_ROOT into echo_editor (OFF for a release build)" ON)
if(MSVC AND NOT ECHO_DEV_PATHS)
    # __FILE__ (xatlas's asserts and allocation tags) would otherwise carry the build machine's source and build
    # folders into the shipped binaries; tools/check_package.ps1 scans them for such paths.
    file(TO_NATIVE_PATH "${CMAKE_SOURCE_DIR}" echo_native_source_dir)
    file(TO_NATIVE_PATH "${CMAKE_BINARY_DIR}" echo_native_binary_dir)
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/d1trimfile:${echo_native_source_dir}>"
        "$<$<COMPILE_LANGUAGE:C,CXX>:/d1trimfile:${echo_native_binary_dir}>")
    # The linker writes the .pdb's full path into every program and DLL; its name is enough.
    add_link_options("/PDBALTPATH:%_PDB%")
endif()

# The ImGui item hooks the UI inventory selftests record through (UI_DESIGN §7.1). A release build has none.
option(ECHO_UI_TEST_HOOKS "Build the ImGui test-engine hooks for --selftest-ui-recorder and --selftest-ui-homes" ON)
if(NOT ECHO_DEV_PATHS)
    set(ECHO_UI_TEST_HOOKS OFF)
endif()

# 01 s10.1: CMake >= 3.25 + Ninja with the MSVC toolchain. MSVC is the PRODUCT compiler (D3D12 + DXC
# + the scripting codegen backend); g++ is a portability arm only and never builds this tree.
if(NOT MSVC)
    message(FATAL_ERROR
        "EditorMk2 builds with MSVC only (01 s10.1). g++ is the portability arm for "
        "design/contracts/check.ps1, not a build toolchain for the product.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(LayerGraph)

set(ECHO_LAYERS_FILE "${CMAKE_CURRENT_SOURCE_DIR}/design/contracts/layers.txt")
echo_read_layer_graph("${ECHO_LAYERS_FILE}" ECHO_MODULES)

# The pinned MSVC flag set (01 s10.1). /WX is load-bearing: a warning that does not stop the build is
# advisory, which is what every rule attempt #2 wrote down turned out to be.
# Supported: Visual Studio 2022 (MSVC 19.30-19.49, toolsets 14.3x/14.4x); releases are built with 14.38.
# Newer compilers add warnings this tree has never been checked against, so /WX defaults off for them.
if(MSVC_VERSION LESS 1930)
    message(FATAL_ERROR
        "MSVC ${CMAKE_CXX_COMPILER_VERSION} is too old. EchoConstruct needs Visual Studio 2022 (MSVC 19.30-19.49; "
        "releases use toolset 14.38). Load the VS 2022 environment (vcvars64.bat) and configure a fresh build "
        "directory. See docs/BUILDING.md.")
endif()
set(echo_msvc_supported ON)
if(MSVC_VERSION GREATER_EQUAL 1950)
    set(echo_msvc_supported OFF)
endif()
option(ECHO_WARNINGS_AS_ERRORS "Build with /WX (default ON for the supported MSVC, OFF for newer ones)"
    ${echo_msvc_supported})
if(NOT echo_msvc_supported)
    message(WARNING
        "MSVC ${CMAKE_CXX_COMPILER_VERSION} is newer than the supported Visual Studio 2022 (MSVC 19.30-19.49; "
        "releases use toolset 14.38). The build continues with warnings not treated as errors "
        "(ECHO_WARNINGS_AS_ERRORS=${ECHO_WARNINGS_AS_ERRORS}). For a release or a change you will submit, build with "
        "VS 2022: run its vcvars64.bat (optionally -vcvars_ver=14.38) and configure a fresh build directory. "
        "See docs/BUILDING.md.")
endif()

add_library(echo_flags INTERFACE)
target_compile_options(echo_flags INTERFACE /W4 /permissive- /EHsc)
if(ECHO_WARNINGS_AS_ERRORS)
    target_compile_options(echo_flags INTERFACE /WX)
endif()

# The frozen contract (14). Compiled by the product build, not only by design/contracts/check.ps1.
add_library(echo_contracts INTERFACE)
target_include_directories(echo_contracts INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/design/contracts")

# Every .cpp a module directory holds is part of that module. The set is discovered rather than
# listed, because `include-graph` FAILS if a tracked TU under src/ is one the build never compiled --
# so a hand-maintained list turns "the engineer forgot a line in CMakeLists" into a red merge gate
# instead of a compiled file. CONFIGURE_DEPENDS re-globs when the directory changes.
foreach(module IN LISTS ECHO_MODULES)
    set(dir "${CMAKE_CURRENT_SOURCE_DIR}/src/${module}")
    if(NOT EXISTS "${dir}/${module}.cpp")
        message(FATAL_ERROR
            "layers.txt declares module '${module}' but src/${module}/${module}.cpp does not exist. "
            "SR-MODULE-FILE-MAP maps every module to src/<module>/ by identity.")
    endif()
    file(GLOB_RECURSE module_sources CONFIGURE_DEPENDS "${dir}/*.cpp")
    # skeleton_main.cpp carries main(); it belongs to the executable below, not to the library, or
    # every link probe would see a second entry point.
    list(REMOVE_ITEM module_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/skeleton_main.cpp")
    # src/shell-ui/app/ is the echo_editor executable (ImGui shell), not the framework-free library.
    list(FILTER module_sources EXCLUDE REGEX "/src/shell-ui/app/")
    add_library(${module} STATIC ${module_sources})
    target_include_directories(${module} PUBLIC "${dir}/include")
    target_link_libraries(${module} PRIVATE echo_flags echo_contracts)
endforeach()

# The one place a module edge is created, and it is read from layers.txt rather than written here.
# PRIVATE is deliberate: a module compiles against its DIRECT dependencies' headers only, so an
# include from outside the allowed set fails to compile as well as to link.
foreach(module IN LISTS ECHO_MODULES)
    foreach(dep IN LISTS ECHO_DEPS_${module})
        if(NOT TARGET ${dep})
            message(FATAL_ERROR "layers.txt: module '${module}' depends on unknown module '${dep}'")
        endif()
        target_link_libraries(${module} PRIVATE ${dep})
    endforeach()
endforeach()

# The .blend import's Blender script is compiled into the importer, so an install needs no tools folder.
set(ECHO_EXPORT_GLB_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/tools/blender/export_glb.py")
file(READ "${ECHO_EXPORT_GLB_SCRIPT}" ECHO_EXPORT_GLB_PY)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/export_glb_script.hpp.in"
               "${CMAKE_CURRENT_BINARY_DIR}/generated/export_glb_script.hpp" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ECHO_EXPORT_GLB_SCRIPT}")
target_include_directories(importers PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")

# Per-module link probes. A static library's undefined symbols are only diagnosed when something
# links it, and the whole-program executable links every module -- so an out-of-set call would
# resolve there and the layer graph would be unenforced. Each probe links exactly ONE module plus
# the allowed set that module's row grants it, which is what turns an out-of-set dependency into a
# link error (09 s2).
set(probe_dir "${CMAKE_CURRENT_BINARY_DIR}/linkprobe")
foreach(module IN LISTS ECHO_MODULES)
    string(REPLACE "-" "_" ident "${module}")
    set(probe "${probe_dir}/${module}.cpp")
    file(WRITE "${probe}"
        "namespace echo::modules { const char* ${ident}(); }\n"
        "int main() { return echo::modules::${ident}() == nullptr ? 1 : 0; }\n")
    add_executable(linkprobe-${module} "${probe}")
    target_link_libraries(linkprobe-${module} PRIVATE echo_flags ${module})
endforeach()

# ── Fast-track executables (FASTTRACK_PLAN §5.1). Each target exists once its owner adds sources.
set(echo_all_modules foundation spec-registry document-model codecs bakes scripting capture
    persistence importers assembler renderer distribution platform quest shell-ui mcp)
include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party.cmake")
# The bake block codecs (BK2): codecs encodes and decodes on the CPU, renderer runs the GPU BC6H encoder.
target_link_libraries(codecs PRIVATE echo_directxtex)
# BcEncoder::bc7 encodes through bc7e (TEXPERF-FIX-2).
target_link_libraries(codecs PRIVATE echo_bc7e)
# Texture import (MATERIALS_SPLITTER 6.8) decodes image files through DirectXTex's WIC, TGA, HDR and DDS readers.
target_link_libraries(importers PRIVATE echo_directxtex)
target_link_libraries(renderer PRIVATE echo_directxtex)
# The Quest texture encoder (QUEST-Q4b).
target_link_libraries(quest PRIVATE echo_astcenc)
# The budget ladder's mesh LOD (QUEST-QS2).
target_link_libraries(quest PRIVATE echo_meshoptimizer)
# Quest import sources (QUEST_IMPORT_DESIGN 5): OBB, APK and zip archives are read through miniz.
target_link_libraries(quest PRIVATE echo_miniz)
# The headset pack's index (quest_content_pack.cpp).
target_link_libraries(quest PRIVATE echo_yyjson)
# QSH P3: the Quest PS wrapper embeds QVSOut's text and the shader cache key hashes it. FXC loads at run time.
set(echo_quest_vs_out "${CMAKE_CURRENT_SOURCE_DIR}/src/quest/shaders/quest_vs_out.hlsli")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${echo_quest_vs_out}")
file(READ "${echo_quest_vs_out}" echo_quest_vs_out_text)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/generated/quest/quest_vs_out_text.inc"
     CONTENT "R\"qvsout(${echo_quest_vs_out_text})qvsout\"\n" @ONLY)
target_include_directories(quest PRIVATE "${CMAKE_BINARY_DIR}/generated/quest")
target_link_libraries(quest PRIVATE bcrypt version)
# The data-edge lift decodes script function bodies with Zydis.
target_link_libraries(scripting PRIVATE echo_zydis)
# S3 4.5: the proof ledger names the codegen it was proven against. Inputs: codegen, lower()/generate() and the
# catalogue loader (graph_commands.cpp), the runtime, and the recorder and normalizer (proof_ledger.cpp).
file(GLOB codegen_fingerprint_inputs CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/src/scripting/codegen*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/scripting/codegen_internal.hpp")
list(APPEND codegen_fingerprint_inputs "${CMAKE_CURRENT_SOURCE_DIR}/src/scripting/graph_commands.cpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/src/scripting/runtime.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/scripting/proof_ledger.cpp")
list(JOIN codegen_fingerprint_inputs "\n" codegen_fingerprint_list)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/codegen_fingerprint_inputs.txt" CONTENT "${codegen_fingerprint_list}\n")
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/codegen_fingerprint.hpp"
    COMMAND "${CMAKE_COMMAND}" "-DINPUTS=${CMAKE_CURRENT_BINARY_DIR}/generated/codegen_fingerprint_inputs.txt"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}" "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/codegen_fingerprint.hpp"
            "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/cmake/codegen_fingerprint.cmake" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/run_script.cmake"
    DEPENDS ${codegen_fingerprint_inputs} "${CMAKE_CURRENT_BINARY_DIR}/generated/codegen_fingerprint_inputs.txt"
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/codegen_fingerprint.cmake"
    COMMENT "Fingerprinting the script codegen"
    VERBATIM)
target_sources(scripting PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/codegen_fingerprint.hpp")
target_include_directories(scripting PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
# The agent server (MCP_DESIGN 15.1) listens on loopback through Winsock.
target_link_libraries(mcp PUBLIC ws2_32 advapi32)
# The one place the version is written: About, the logs, exported maps, the programs' file properties and tools/package.ps1
# take it from here. Not a cache entry, or an old build folder would keep the old number.
set(ECHO_RELEASE_VERSION "1.0.0")
set(ECHO_RELEASE_NOTES "docs/RELEASE_NOTES_${ECHO_RELEASE_VERSION}.md")
# tools/package.ps1 always passes this one: GitHub's build counts the last number up by itself (tools/next_version.ps1).
if(ECHO_BUILD_VERSION)
    set(ECHO_RELEASE_VERSION "${ECHO_BUILD_VERSION}")
endif()
# Windows shows this under a program's Properties > Details.
function(echo_file_properties target description)
    string(REPLACE "." "," ECHO_RC_VERSION "${ECHO_RELEASE_VERSION}.0")
    get_target_property(output_name ${target} OUTPUT_NAME)
    if(NOT output_name)
        set(output_name ${target})
    endif()
    set(ECHO_RC_FILE "${output_name}.exe")
    set(ECHO_RC_DESCRIPTION "${description}")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/file_properties.rc.in" "${CMAKE_BINARY_DIR}/generated/${target}.rc" @ONLY)
    # A library of its own: the target's compiler options (/W4) would reach rc.exe, which refuses them.
    add_library(${target}_properties OBJECT "${CMAKE_BINARY_DIR}/generated/${target}.rc")
    set_target_properties(${target}_properties PROPERTIES LINKER_LANGUAGE CXX)
    target_sources(${target} PRIVATE $<TARGET_OBJECTS:${target}_properties>)
endfunction()

# The stdio shim (MCP_DESIGN 15.1): what an MCP client launches. It finds the editor through its runtime file.
add_executable(echoconstruct-mcp "${CMAKE_CURRENT_SOURCE_DIR}/tools/mcp_shim/main.cpp")
target_link_libraries(echoconstruct-mcp PRIVATE echo_flags echo_contracts foundation mcp)
echo_file_properties(echoconstruct-mcp "EchoConstruct: connects an AI assistant to the editor")
# The canvas failure plate draws the editor's own font through stb_truetype, which ships with ImGui.
target_include_directories(renderer SYSTEM PRIVATE "${ECHO_THIRD_PARTY}/imgui")

# The data an installed editor reads beside its executable (stock_index's registry_dir, app_main's
# name tables), so a build run from anywhere finds them as a packaged one would. One list feeds the build copy,
# editor_package.txt and install(), so a table the build copies cannot be left out of the package.
set(echo_beside_exe_data registry/level_roster.tsv registry/level_session_roles.tsv registry/level_script_streams.tsv
    registry/component_census.tsv registry/component_editability.tsv
    recon/name_recovery/symbol_pool.txt recon/name_recovery/level_names.json data/echo_symbols.tsv)
set(echo_beside_exe_names "")
foreach(data_file ${echo_beside_exe_data})
    get_filename_component(data_name "${data_file}" NAME)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/${data_file}" "${CMAKE_BINARY_DIR}/${data_name}" COPYONLY)
    string(APPEND echo_beside_exe_names "${data_name}\n")
endforeach()
# The Guide panel reads docs/USER_GUIDE.md beside the executable, where install() puts it.
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/docs/USER_GUIDE.md" "${CMAKE_BINARY_DIR}/docs/USER_GUIDE.md" COPYONLY)

# The game data the tests and the editor read (types/, NameRecovery/) sits beside the main checkout, so
# the default is the folder holding it, found through the git dir every worktree shares. Override with
# -DECHO_DATA_ROOT=<dir> here or the ECHO_DATA_ROOT variable at run time.
execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse --path-format=absolute --git-common-dir
    OUTPUT_VARIABLE echo_git_common_dir OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(echo_git_common_dir)
    get_filename_component(echo_main_checkout "${echo_git_common_dir}" DIRECTORY)
else()
    set(echo_main_checkout "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
get_filename_component(echo_default_data_root "${echo_main_checkout}" DIRECTORY)
set(ECHO_DATA_ROOT "${echo_default_data_root}" CACHE PATH "Folder holding types/ and NameRecovery/")

# The kit files the editor places ship beside the executable as data/kits and data/modes, so a copied build
# reads the kits it was built with and never a worktree that has since moved (PINDATA_1012). The
# ECHO_KITS_DIR variable points a run at another folder. Recopied whole when a kit file changes, so a
# deleted kit does not linger.
file(GLOB_RECURSE echo_kit_files CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/data/kits/*" "${CMAKE_CURRENT_SOURCE_DIR}/data/modes/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/catalog/*" "${CMAKE_CURRENT_SOURCE_DIR}/data/scripts/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/data/script_exit_pins.tsv" "${CMAKE_CURRENT_SOURCE_DIR}/data/ui/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/data/materials/*" "${CMAKE_CURRENT_SOURCE_DIR}/data/objects/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/data/files/*" "${CMAKE_CURRENT_SOURCE_DIR}/data/evidence/*" "${CMAKE_CURRENT_SOURCE_DIR}/data/servers/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/data/templates/*")
# The FW tables (FEATURES_MASTER_DESIGN 2.0 item 13) ship beside the exe too, with data/templates for echo_data_check. A folder no packet has made yet is
# skipped; its first file changes the glob above, which reconfigures and adds its copy.
set(echo_fw_data_copies)
foreach(fw_data_dir objects files evidence templates servers)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/data/${fw_data_dir}")
        list(APPEND echo_fw_data_copies COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/data/${fw_data_dir}" "${CMAKE_BINARY_DIR}/data/${fw_data_dir}")
    endif()
endforeach()
set(echo_kits_stamp "${CMAKE_BINARY_DIR}/data/kits.stamp")
add_custom_command(OUTPUT "${echo_kits_stamp}"
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/data/kits" "${CMAKE_BINARY_DIR}/data/modes" "${CMAKE_BINARY_DIR}/data/ui" "${CMAKE_BINARY_DIR}/data/materials"
        "${CMAKE_BINARY_DIR}/data/objects" "${CMAKE_BINARY_DIR}/data/files" "${CMAKE_BINARY_DIR}/data/evidence" "${CMAKE_BINARY_DIR}/data/templates" "${CMAKE_BINARY_DIR}/data/servers"
    ${echo_fw_data_copies}
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/data/ui" "${CMAKE_BINARY_DIR}/data/ui"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/data/materials" "${CMAKE_BINARY_DIR}/data/materials"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/data/kits" "${CMAKE_BINARY_DIR}/data/kits"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/data/modes" "${CMAKE_BINARY_DIR}/data/modes"
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/script/catalog" "${CMAKE_BINARY_DIR}/script/scripts"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/catalog" "${CMAKE_BINARY_DIR}/script/catalog"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/data/scripts" "${CMAKE_BINARY_DIR}/script/scripts"
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/data/script_exit_pins.tsv" "${CMAKE_BINARY_DIR}/script/script_exit_pins.tsv"
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/data/script_events.tsv" "${CMAKE_BINARY_DIR}/script/script_events.tsv"
    COMMAND "${CMAKE_COMMAND}" -E touch "${echo_kits_stamp}"
    DEPENDS ${echo_kit_files} VERBATIM)
add_custom_target(echo_runtime_kits DEPENDS "${echo_kits_stamp}")
# echo_script_catalog fills the same script/ folder; it runs after this step, never beside it. This step used
# to delete all of script/, so script_events.tsv and the catalog stamp vanished after any kit or catalog change.
add_dependencies(echo_script_catalog echo_runtime_kits)
add_dependencies(shell-ui echo_runtime_kits)
# controller.cpp sits at MSVC's default section limit; FW additions push it over (C1128). FWR-6: this one shared line.
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/controller.cpp" PROPERTIES COMPILE_OPTIONS /bigobj)

# FW 2.0 item 13: the build-time data check over the copied tables. Each packet registers its own checks from
# checks.d/fw_<pkt>.cpp; the object library lets a test run them over a fixture folder.
file(GLOB echo_data_check_fragments CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/echo_data_check/checks.d/*.cpp")
add_library(echo_data_checks OBJECT "${CMAKE_CURRENT_SOURCE_DIR}/tools/echo_data_check/data_check.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/echo_data_check/seam_checks.cpp" ${echo_data_check_fragments})
target_include_directories(echo_data_checks PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/tools/echo_data_check")
# evidence_gate.hpp includes document-model and scripting headers, and checks.d/fw_needs.cpp's ui/object_needs.hpp
# reaches assembler headers through ui/preflight.hpp, and its visibility_policy.hpp reaches codecs; ui/gamemode_parts.hpp
# reaches persistence, ui/project_assets.hpp importers and ui/map_builder.hpp bakes. shell-ui links them PRIVATE.
target_link_libraries(echo_data_checks PUBLIC echo_flags shell-ui document-model scripting assembler codecs
    persistence importers bakes)
add_executable(echo_data_check "${CMAKE_CURRENT_SOURCE_DIR}/tools/echo_data_check/main.cpp")
target_link_libraries(echo_data_check PRIVATE echo_data_checks)
set(echo_data_check_stamp "${CMAKE_BINARY_DIR}/data/data_check.stamp")
add_custom_command(OUTPUT "${echo_data_check_stamp}"
    COMMAND echo_data_check "${CMAKE_BINARY_DIR}/data"
    COMMAND "${CMAKE_COMMAND}" -E touch "${echo_data_check_stamp}"
    DEPENDS echo_data_check "${echo_kits_stamp}" VERBATIM)
add_custom_target(echo_data_checked ALL DEPENDS "${echo_data_check_stamp}")
# What package_layout_tests copies to prove a relocated editor finds its data beside itself: the
# executables and DLLs, plus these items from beside EchoConstruct.exe.
file(WRITE "${CMAKE_BINARY_DIR}/editor_package.txt" "data\nscript\n${echo_beside_exe_names}")

file(GLOB echo_editor_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/*.cpp")
# The inspector's drawing and every component editor (WEEK_PLAN_1016 s2.2): OBJECT, so static registrations are
# never dropped by the linker, and shared by echo_editor and inspect_tests.
# The kit and theme ride along: the inspector's widgets and the editors draw through them (UI_DESIGN P2a).
list(REMOVE_ITEM echo_editor_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/inspect_draw.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/inspect_handles.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/ui_kit.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/theme.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/fields.cpp")
# UserIntent's frame counter is echo_intent: the kit's action widgets and the agent mint read it, and tests link
# echo_editors or echo_agent without app/*.cpp.
list(REMOVE_ITEM echo_editor_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/user_intent.cpp")
file(GLOB echo_component_editor_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/editors/*.cpp")
add_library(echo_imgui ALIAS imgui)
add_library(echo_intent STATIC "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/user_intent.cpp")
target_link_libraries(echo_intent PRIVATE echo_flags PUBLIC echo_contracts ${echo_all_modules})
add_library(echo_editors OBJECT "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/inspect_draw.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/inspect_handles.cpp" ${echo_component_editor_sources}
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/ui_kit.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/theme.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/fields.cpp")
target_link_libraries(echo_editors PRIVATE echo_flags PUBLIC echo_contracts ${echo_all_modules} echo_imgui echo_intent)
target_include_directories(echo_editors PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lucide")
target_compile_definitions(echo_editors PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
# The agent bridge and batch engine (MCP A3): shared by echo_editor and agent_batch_tests, so no ImGui here.
file(GLOB echo_agent_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/agent/*.cpp")
list(REMOVE_ITEM echo_agent_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/agent/agent_panel.cpp")
add_library(echo_agent OBJECT ${echo_agent_sources})
# The agent docs (docs/agent/*.md) ship inside the binary as byte arrays: ec_docs, the MCP resources and the skill
# export serve them. The user guide (docs/creator/*.md) ships the same way, served as MCP resources only. Editing a
# page re-runs configure, which rewrites the include only when its bytes changed.
file(GLOB echo_agent_doc_pages CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/docs/agent/*.md")
file(GLOB echo_guide_doc_pages CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/docs/creator/*.md")
list(APPEND echo_guide_doc_pages "${CMAKE_CURRENT_SOURCE_DIR}/docs/HOSTING_CUSTOM_MAPS.md")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${echo_agent_doc_pages} ${echo_guide_doc_pages})
set(echo_agent_doc_arrays "")
set(echo_agent_doc_index 0)
foreach(doc_set agent guide)
    set(echo_${doc_set}_doc_table "")
    foreach(page ${echo_${doc_set}_doc_pages})
        get_filename_component(page_name "${page}" NAME_WE)
        file(READ "${page}" page_hex HEX)
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," page_hex "${page_hex}")
        string(APPEND echo_agent_doc_arrays "static const unsigned char kDocPage${echo_agent_doc_index}[] = {${page_hex}};\n")
        string(APPEND echo_${doc_set}_doc_table "    {\"${page_name}\", kDocPage${echo_agent_doc_index}, sizeof(kDocPage${echo_agent_doc_index})},\n")
        math(EXPR echo_agent_doc_index "${echo_agent_doc_index} + 1")
    endforeach()
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/generated/agent_doc_pages.inc"
    CONTENT "@echo_agent_doc_arrays@static const EmbeddedPage kEmbeddedPages[] = {\n@echo_agent_doc_table@};\nstatic const EmbeddedPage kGuidePages[] = {\n@echo_guide_doc_table@};\n" @ONLY)
target_include_directories(echo_agent PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(echo_agent PRIVATE echo_flags echo_miniz PUBLIC echo_contracts ${echo_all_modules} echo_intent)
target_include_directories(echo_agent PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app")
# gui_actions.cpp walks the registered Add rows (add_catalog.hpp names its icons).
target_include_directories(echo_agent PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lucide")
target_compile_definitions(echo_agent PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
list(APPEND echo_editor_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/agent/agent_panel.cpp")
if(echo_editor_sources)
    add_executable(echo_editor WIN32 ${echo_editor_sources})
    set_target_properties(echo_editor PROPERTIES OUTPUT_NAME EchoConstruct)   # tools/run_tests.ps1 maps it back
    echo_file_properties(echo_editor "EchoConstruct, a map editor for Echo VR")
    add_dependencies(echo_editor echoconstruct-mcp)   # Copy client config points at the shim beside the editor
    target_include_directories(echo_editor PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app")
    target_link_libraries(echo_editor PRIVATE echo_flags echo_contracts ${echo_all_modules} echo_editors echo_agent
        ${ECHO_THIRD_PARTY_UI} d3d12 dxgi user32 gdi32 shell32 ole32 comdlg32)
    target_compile_definitions(echo_editor PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
        "ECHO_VERSION=\"${ECHO_RELEASE_VERSION}\"")
    # The lighting-fit key marker (app/fit_key_marker.cpp) must survive /OPT:REF: tools/check_package.ps1 ties the
    # shipped fits to it. Stated here as well as by the source's #pragma, so the link fails if the symbol ever goes.
    target_link_options(echo_editor PRIVATE "/INCLUDE:echo_fit_key_marker")
    if(ECHO_DEV_PATHS)
        target_compile_definitions(echo_editor PRIVATE ECHO_DEV_PATHS
            "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" "ECHO_DATA_ROOT=\"${ECHO_DATA_ROOT}\"")
    else()
        # The selftests that read tests/ resolve it against the working folder.
        target_compile_definitions(echo_editor PRIVATE "ECHO_SOURCE_DIR=\".\"")
    endif()
endif()

file(GLOB echo_play_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/echo_play/*.cpp")
if(echo_play_sources)
    # The stand-in game does what our plugin does in a normal start.
    add_executable(echo_play ${echo_play_sources} "${CMAKE_CURRENT_SOURCE_DIR}/loader/test_start/left_over.cpp")
    target_link_libraries(echo_play PRIVATE echo_flags echo_contracts ${echo_all_modules})
    target_compile_definitions(echo_play PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"")
endif()

# G4: derives data/templates/*.tsv from the stock levels; --check compares instead of writing.
add_executable(make_templates "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_templates/main.cpp")
target_link_libraries(make_templates PRIVATE echo_flags echo_contracts ${echo_all_modules})
target_compile_definitions(make_templates PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

# QUEST-Q2: lists a platform's stock packages read-only (tools/quest_pkg_dump/main.cpp).
add_executable(quest_pkg_dump "${CMAKE_CURRENT_SOURCE_DIR}/tools/quest_pkg_dump/main.cpp")
target_link_libraries(quest_pkg_dump PRIVATE echo_flags echo_contracts foundation spec-registry document-model codecs bakes
    scripting assembler distribution platform quest)
target_compile_definitions(quest_pkg_dump PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
# The verify tool (tools/quest_export_verify/main.cpp): read-only on the pack, the Quest data and the PC extract.
add_executable(quest_export_verify "${CMAKE_CURRENT_SOURCE_DIR}/tools/quest_export_verify/main.cpp")
target_link_libraries(quest_export_verify PRIVATE echo_flags echo_contracts foundation spec-registry document-model codecs bakes
    scripting assembler distribution platform quest)
target_compile_definitions(quest_export_verify PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

# Extracts data/kits/<key>.tsv and data/modes/requirements.tsv from the recipes in
# data/kits/recipes; --check regenerates and compares bytes with the committed outputs.
add_executable(make_kits "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_kits/main.cpp")
target_link_libraries(make_kits PRIVATE echo_flags echo_contracts foundation spec-registry document-model codecs scripting
    persistence importers assembler distribution bakes)
target_include_directories(make_kits PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/bakes")
target_compile_definitions(make_kits PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
# Both ship: the editor runs them on the user's PC (ui/generated_content). Only a dev build defaults their paths
# to this checkout; a release binary must name no folder of this machine.
if(ECHO_DEV_PATHS)
    target_compile_definitions(make_templates PRIVATE "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"")
    target_compile_definitions(make_kits PRIVATE "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"")
endif()
file(GLOB echo_fid_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/echo_fid/*.cpp")
if(echo_fid_sources)
    add_executable(echo_fid ${echo_fid_sources})
    target_link_libraries(echo_fid PRIVATE echo_flags echo_contracts ${echo_all_modules})
    target_compile_definitions(echo_fid PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"")
endif()

# The in-game map loader and its offline host test. One loader, two DLLs that differ in their entry file: EvrMapLoader.dll
# (evr_entry.cpp, for EVR-Runtime) and EchoMapLoader.dll (nevr_entry.cpp, a nevr-runtime plugin). Static CRT: they load
# into the game process and must not depend on a redistributable.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson/CMakeLists.txt")
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson" "${CMAKE_CURRENT_BINARY_DIR}/yyjson")
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz/CMakeLists.txt")
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz" "${CMAKE_CURRENT_BINARY_DIR}/miniz")
endif()
# F1: first-run builds the corpus cache from the game's zstd packages.
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd" "${CMAKE_CURRENT_BINARY_DIR}/zstd")
# BK4b: the lightmap UV unwrap of imported meshes.
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/xatlas" "${CMAKE_CURRENT_BINARY_DIR}/xatlas")
file(GLOB echo_loader_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/loader/plugin/*.cpp")
list(FILTER echo_loader_sources EXCLUDE REGEX "/(nevr|evr)_entry\.cpp$")
file(GLOB echo_loader_common CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/loader/common/*.cpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/loader/script-host/*.cpp")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/script_check_library.cmake")
target_link_libraries(quest PRIVATE echo_script_check)
# Mutation testing of the loader: -DEMK2_LOADER_MUTANT=<NAME> compiles EMK2_MUTANT_<NAME> into both
# loader targets (the names are the #ifdefs in loader/plugin). Empty for every real build.
set(EMK2_LOADER_MUTANT "" CACHE STRING "Loader mutant to compile in (empty: none)")
option(ECHO_LOADER_TEST_SWITCHES "Loader DLLs obey ECHO_TESTMAP_PRESS, ECHO_TESTMAP_TEXTS and ECHOMAPS_LIMITS (never in a release)" OFF)
function(echo_loader_target name)
    target_sources(${name} PRIVATE ${echo_loader_common})
    if(EMK2_LOADER_MUTANT)
        target_compile_definitions(${name} PRIVATE "EMK2_MUTANT_${EMK2_LOADER_MUTANT}")
    endif()
    if(ECHO_LOADER_TEST_SWITCHES)
        target_compile_definitions(${name} PRIVATE ECHO_LOADER_TEST_SWITCHES)
    endif()
    target_include_directories(${name} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/loader/common" "${CMAKE_CURRENT_SOURCE_DIR}/loader/plugin"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/distribution/include" "${CMAKE_CURRENT_SOURCE_DIR}/src/foundation/include")
    target_link_libraries(${name} PRIVATE echo_flags kernel32 echo_script_check)
    # Static CRT on both loader targets: the /MD echo_miniz fails to link here (LNK2038).
    if(TARGET echo_miniz_mt)
        target_link_libraries(${name} PRIVATE echo_miniz_mt)
    endif()
    target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    set_target_properties(${name} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endfunction()
if(echo_loader_sources)
    # MODULE, not SHARED: nothing links these export-less DLLs, and a SHARED target lists an import
    # library the linker never writes, so ninja relinked both on every build.
    add_library(EvrMapLoader MODULE ${echo_loader_sources}
        "${CMAKE_CURRENT_SOURCE_DIR}/loader/plugin/evr_entry.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/loader/plugin/EvrMapLoader.rc")
    echo_loader_target(EvrMapLoader)
    # Only for test_copy_marker.hpp, which the editor's side of EVR-Runtime writes.
    target_include_directories(EvrMapLoader PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/evr/include")
    string(REPLACE "." "," echo_loader_rc_version "${ECHO_RELEASE_VERSION}.0")
    target_compile_definitions(EvrMapLoader PRIVATE "ECHO_VERSION=\"${ECHO_RELEASE_VERSION}\""
        "ECHO_RC_VERSION=${echo_loader_rc_version}")

    add_library(EchoMapLoader MODULE ${echo_loader_sources} "${CMAKE_CURRENT_SOURCE_DIR}/loader/plugin/nevr_entry.cpp")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/loader/plugin/EchoMapLoader.rc")
        target_sources(EchoMapLoader PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/loader/plugin/EchoMapLoader.rc")
    endif()
    echo_loader_target(EchoMapLoader)
    # nevr_entry.cpp is the only source that includes the vendored nevr plugin header.
    target_include_directories(EchoMapLoader PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nevr-sdk/include")
    target_compile_definitions(EchoMapLoader PRIVATE "ECHO_VERSION=\"${ECHO_RELEASE_VERSION}\"")

    # The offline start alone, which Play puts into EVR-Runtime's plugins\local for one test.
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/loader/test_start" "${CMAKE_CURRENT_BINARY_DIR}/test_start")

    set(echo_loader_host_sources ${echo_loader_sources})
    list(FILTER echo_loader_host_sources EXCLUDE REGEX "/dll_main\.cpp$")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/loader/test/maploader_host_test.cpp")
        file(GLOB echo_loader_host_tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/loader/test/host_*_test.cpp")
        add_executable(maploader_host_test
            "${CMAKE_CURRENT_SOURCE_DIR}/loader/test/maploader_host_test.cpp" ${echo_loader_host_tests}
            ${echo_loader_host_sources})
        echo_loader_target(maploader_host_test)
        # It starts the real DLLs: EchoMapLoader.dll with --load, the other two in host_evr_test.cpp.
        add_library(loader_test_script MODULE "${CMAKE_CURRENT_SOURCE_DIR}/loader/test/test_script.cpp")
        target_link_libraries(loader_test_script PRIVATE echo_flags kernel32)
        add_dependencies(maploader_host_test EchoMapLoader EvrMapLoader EchoConstructTestStart loader_test_script)
        target_include_directories(maploader_host_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nevr-sdk/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/evr/include")
    endif()
endif()

# nevr-runtime manager (0.1.13): trust (manifest, minisign, package) and local ops (detect, config, install).
file(GLOB echo_nevr_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/nevr/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher/src/*.c")
add_library(echo_nevr STATIC ${echo_nevr_sources})
target_include_directories(echo_nevr PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/nevr/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher/src" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nevr-sdk/include")
target_link_libraries(echo_nevr PUBLIC echo_flags echo_contracts foundation distribution
    PRIVATE echo_yyjson echo_miniz wininet wintrust version bcrypt)
# Vendored Monocypher compiles unmodified, outside /W4 /WX (as echo_xatlas does).
file(GLOB echo_monocypher_sources "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher/src/*.c")
set_source_files_properties(${echo_monocypher_sources} PROPERTIES COMPILE_OPTIONS "/W0")

# EVR-Runtime (docs in evr_runtime.hpp): the signed release, install and undo, and the test copy Play starts. Monocypher's
# objects come from echo_nevr, as for echo_publish; when echo_nevr goes, they move here.
set(echo_evr_licence_text "")
foreach(licence LICENSE NOTICE)
    set(licence_file "${CMAKE_CURRENT_SOURCE_DIR}/third_party/evr-runtime/${licence}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${licence_file}")
    file(READ "${licence_file}" licence_hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," licence_hex "${licence_hex}")
    string(APPEND echo_evr_licence_text "constexpr unsigned char k${licence}[] = {${licence_hex}};\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/generated/evr/evr_licence_text.inc" CONTENT "@echo_evr_licence_text@" @ONLY)
file(GLOB echo_evr_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/evr/*.cpp")
add_library(echo_evr STATIC ${echo_evr_sources})
target_include_directories(echo_evr PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/evr/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher/src" "${CMAKE_BINARY_DIR}/generated/evr")
target_compile_definitions(echo_evr PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(echo_evr PUBLIC echo_flags echo_contracts foundation PRIVATE echo_nevr echo_yyjson wininet version bcrypt)

# The editor's side of nevr (P3): the shell links the manager; nevr_setup is the same sequence from a console.
target_link_libraries(shell-ui PUBLIC echo_nevr echo_evr)
add_executable(nevr_setup "${CMAKE_CURRENT_SOURCE_DIR}/tools/nevr_setup/main.cpp")
target_link_libraries(nevr_setup PRIVATE echo_flags echo_nevr)
echo_file_properties(nevr_setup "EchoConstruct: installs or removes nevr-runtime")
target_compile_definitions(nevr_setup PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)

# A4: EchoLoader, the game's plugin loader (installed as bin\win10\dbgcore.dll), built from the commit
# pinned in third_party/echoloader/UPSTREAM.txt. Its source is not in this repo: tools/fetch_echoloader.ps1
# puts it in the git-ignored upstream/ (src/ once its licence allows redistribution). Upstream's own
# warning level, not our /W4 /WX. Output goes to <build>\loader, never beside an exe, where Windows
# would load it in place of its own dbgcore.dll.
# 0.1.13 runs maps through nevr-runtime, so EchoLoader is no longer packaged; it builds only for rollback testing.
option(EMK2_BUILD_ECHOLOADER "Build the old EchoLoader dbgcore.dll (rollback testing; never packaged)" OFF)
set(echoloader_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/echoloader")
set(echoloader_source "")
foreach(candidate src upstream)
    if(NOT echoloader_source AND EXISTS "${echoloader_dir}/${candidate}/EchoLoader/dllmain.cpp")
        set(echoloader_source "${echoloader_dir}/${candidate}/EchoLoader/dllmain.cpp")
    endif()
endforeach()
if(EMK2_BUILD_ECHOLOADER AND echoloader_source)
    add_library(echoloader_dbgcore MODULE "${echoloader_source}")
    target_compile_definitions(echoloader_dbgcore PRIVATE NDEBUG ECHOLOADER_EXPORTS _WINDOWS _USRDLL UNICODE _UNICODE)
    # /Brepro: the same source and toolchain give the same bytes, so check_package can pin the shipped DLL's
    # sha256 (UPSTREAM.txt dbgcore_sha256).
    target_compile_options(echoloader_dbgcore PRIVATE /W3 /sdl /permissive- /EHsc /Brepro)
    target_link_options(echoloader_dbgcore PRIVATE /Brepro)
    set_target_properties(echoloader_dbgcore PROPERTIES OUTPUT_NAME dbgcore CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON
        MSVC_RUNTIME_LIBRARY "MultiThreaded" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/loader")
elseif(EMK2_BUILD_ECHOLOADER)
    message(STATUS "EchoLoader source not fetched (tools/fetch_echoloader.ps1): echoloader_dbgcore is not built")
endif()

# EchoPoseRig.dll: the L1 pose + capture probe for the STAGING install's plugins folder only, never
# the player loader. No hooks; static CRT like the loader, and only the header-only prologue guard.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/pose_rig/rig_main.cpp")
    add_library(EchoPoseRig MODULE "${CMAKE_CURRENT_SOURCE_DIR}/tools/pose_rig/rig_main.cpp")
    target_include_directories(EchoPoseRig PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/loader/common")
    target_link_libraries(EchoPoseRig PRIVATE echo_flags kernel32 user32 gdi32)
    target_compile_definitions(EchoPoseRig PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    set_target_properties(EchoPoseRig PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# The CDN publisher (CDN_DESIGN E2): absent until that packet lands.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/publish/CMakeLists.txt")
    add_subdirectory(src/publish)
endif()
# The editor's Publish to CDN page (E3) runs E2's publisher inside the export job.
target_link_libraries(shell-ui PUBLIC echo_publish)
# The custom-sound controller methods put controller.cpp past the default COFF section limit.
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/controller.cpp" PROPERTIES COMPILE_OPTIONS /bigobj)

# The build graph as CMake itself sees it, for layer-check's `widened-set` control class. This is the
# SECOND source the gate needs (13 s5.0): layers.txt is hand-declared, this file is emitted by CMake
# from the target properties that actually took effect, so a target_link_libraries added by hand
# anywhere in this tree shows up here and disagrees with layers.txt.
foreach(module IN LISTS ECHO_MODULES)
    file(GENERATE
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/link_graph/${module}.txt"
        CONTENT "$<JOIN:$<TARGET_PROPERTY:${module},LINK_LIBRARIES>,\n>\n")
endforeach()

# The engine harness. Same rule as the two harnesses above and for the same reason: it lives OUTSIDE src/,
# it is not a module, and it links NO product module. Instrumentation may never be in the success path, so the
# harness must not be reachable from anything the product links, and it must stay buildable while the
# product tree is mid-refactor. A source copy without the harness builds too.
#
# ★ THIS TARGET CANNOT LAUNCH THE GAME. No CreateProcess, no ShellExecute, no system().
file(GLOB eng_harness_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/engine-harness/src/*.cpp")
if(eng_harness_sources)
    add_executable(eng_harness ${eng_harness_sources})
    target_include_directories(eng_harness PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools/engine-harness/include")
    target_link_libraries(eng_harness PRIVATE echo_flags echo_contracts)
endif()

# ★ RP-Viewport — the preview renderer's shaders, compiled AHEAD OF TIME to DXIL.
#
# This is the packet's load-bearing seam and it is worth stating why it is a build step rather than
# three lines of D3DCompile at startup. `05` §1 puts THE GAME'S OWN COMPILED SHADER BYTECODE in
# these pipelines. A renderer that compiles HLSL text at runtime has a "compile a string" shaped
# pipeline path, and swapping in the game's bytecode later is a restructure. A renderer that
# consumes opaque validated DXIL blobs has a "load a blob" shaped path, and the game's shaders fill
# the same slot. The Windows SDK ships dxc.exe AND dxil.dll, so the output is validator-signed and
# needs no developer mode; nothing is vendored and `third_party/pins.tsv` stays empty.
#
# -Zpr packs float4x4 row-major so the bytes match echo::render::Mat4 exactly. There is no transpose
# anywhere between the camera code and the GPU, and no place for one to be forgotten.
find_program(ECHO_DXC dxc
    HINTS "$ENV{WindowsSdkVerBinPath}x64" "$ENV{WindowsSdkVerBinPath}x86"
    DOC "The Windows SDK's DXIL compiler. tools/build.ps1 puts it on PATH via vcvars64.bat.")
if(NOT ECHO_DXC)
    message(FATAL_ERROR
        "dxc.exe was not found. It ships with the Windows 10/11 SDK "
        "(<SDK>/bin/<version>/x64/dxc.exe) and tools/build.ps1 reaches it through vcvars64.bat. "
        "The preview renderer's shaders are compiled to DXIL at build time on purpose (05 s1).")
endif()

set(echo_shader_dir "${CMAKE_CURRENT_BINARY_DIR}/shaders")
# A nonzero salt gives the scene shaders new bytecode with the same output, so a run times a cold driver
# shader cache (the driver keys its cache by bytecode, not by executable).
set(ECHO_SHADER_SALT "" CACHE STRING "Nonzero: salt the scene shaders' bytecode to time a cold driver shader cache")
set(echo_shader_salt_args "")
if(ECHO_SHADER_SALT)
    set(echo_shader_salt_args -D "ECHO_SHADER_SALT=${ECHO_SHADER_SALT}")
endif()
file(MAKE_DIRECTORY "${echo_shader_dir}")
set(echo_shader_headers "")

# One shader entry point -> one DXIL blob in a C header. A function rather than a table, because a
# CMake list flattens nested semicolons and a "table" of them is four silent off-by-one reads.
# Extra arguments are the .hlsli files the source includes, so an edit to one recompiles it.
function(echo_add_shader stem entry profile header symbol)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/${stem}.hlsl")
    add_custom_command(
        OUTPUT "${echo_shader_dir}/${header}"
        COMMAND "${ECHO_DXC}" -T ${profile} -E ${entry} -Zpr ${echo_shader_salt_args}
                -Fh "${echo_shader_dir}/${header}" -Vn ${symbol} "${source}"
        DEPENDS "${source}" ${ARGN}
        COMMENT "dxc ${stem}.hlsl:${entry} -> ${header}"
        VERBATIM)
    set(echo_shader_headers ${echo_shader_headers} "${echo_shader_dir}/${header}" PARENT_SCOPE)
endfunction()

set(echo_scene_includes "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/gi_term.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/runtime_direct_term.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/translucent_lighting.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/backdrop_programs.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/backdrop_programs_unlit.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/backdrop_programs_emissive.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/backdrop_programs_lit.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/backdrop_programs_dispatch.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/cascade_term.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/material_law.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/ambient_spec_term.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/volume_term.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/volume_law.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/stale_hatch.hlsli"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/shader_programs_dispatch.hlsli")
# The per-shader program modules (recon/shader_programs/gen_shader_programs.py writes the dispatch above).
file(GLOB echo_shader_program_modules CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/programs/*.hlsli")
list(APPEND echo_scene_includes ${echo_shader_program_modules})
echo_add_shader(scene   vs_instanced   vs_6_0 scene_vs.h         kSceneVs ${echo_scene_includes})
echo_add_shader(scene   ps_draw_id     ps_6_0 scene_draw_id_ps.h kSceneDrawIdPs ${echo_scene_includes})
echo_add_shader(scene   ps_draw_id_translucent ps_6_0 scene_draw_id_translucent_ps.h kSceneDrawIdTranslucentPs ${echo_scene_includes})
set(echo_generic_includes ${echo_scene_includes} "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/scene.hlsl")
echo_add_shader(scene_generic ps_forward ps_6_0 scene_generic_ps.h kSceneGenericPs ${echo_generic_includes})
echo_add_shader(scene_generic ps_depth_clip ps_6_0 scene_depth_clip_ps.h kSceneDepthClipPs ${echo_generic_includes})
echo_add_shader(scene_generic ps_validation_colour ps_6_0 scene_validation_colour_ps.h kSceneValidationColourPs ${echo_generic_includes})
echo_add_shader(scene_generic ps_validation_colour_dual ps_6_0 scene_validation_colour_dual_ps.h kSceneValidationColourDualPs
    ${echo_generic_includes})
echo_add_shader(scene_generic ps_forward_dual_source ps_6_0 scene_generic_dual_source_ps.h kSceneGenericDualSourcePs
    ${echo_generic_includes})
# The forward shaders' program chunks (gen_shader_programs.py CHUNKS): chunk k is scene.hlsl with only the
# programs whose id % chunks is k, so a cold driver compiles them in parallel rather than as one module.
set(echo_program_chunks 8)
function(echo_add_scene_chunk entry chunk header symbol)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/scene.hlsl")
    add_custom_command(
        OUTPUT "${echo_shader_dir}/${header}"
        COMMAND "${ECHO_DXC}" -T ps_6_0 -E ${entry} -Zpr ${echo_shader_salt_args} -D "ECHO_PROGRAM_CHUNK=${chunk}"
                -Fh "${echo_shader_dir}/${header}" -Vn ${symbol} "${source}"
        DEPENDS "${source}" ${echo_scene_includes}
        COMMENT "dxc scene.hlsl:${entry} chunk ${chunk} -> ${header}"
        VERBATIM)
    set(echo_shader_headers ${echo_shader_headers} "${echo_shader_dir}/${header}" PARENT_SCOPE)
endfunction()
set(echo_chunk_includes "")
set(echo_chunk_forward "")
set(echo_chunk_dual "")
math(EXPR echo_last_chunk "${echo_program_chunks} - 1")
foreach(chunk RANGE ${echo_last_chunk})
    echo_add_scene_chunk(ps_forward ${chunk} scene_program_${chunk}_ps.h kSceneProgramPs${chunk})
    echo_add_scene_chunk(ps_forward_dual_source ${chunk} scene_program_${chunk}_dual_ps.h kSceneProgramDualPs${chunk})
    string(APPEND echo_chunk_includes "#include \"scene_program_${chunk}_ps.h\"\n#include \"scene_program_${chunk}_dual_ps.h\"\n")
    string(APPEND echo_chunk_forward "    {kSceneProgramPs${chunk}, sizeof kSceneProgramPs${chunk}},\n")
    string(APPEND echo_chunk_dual "    {kSceneProgramDualPs${chunk}, sizeof kSceneProgramDualPs${chunk}},\n")
endforeach()
file(CONFIGURE OUTPUT "${echo_shader_dir}/scene_program_chunks.h" CONTENT
    "#pragma once\n${echo_chunk_includes}static const D3D12_SHADER_BYTECODE kSceneProgramChunkPs[] = {\n${echo_chunk_forward}};\nstatic const D3D12_SHADER_BYTECODE kSceneProgramChunkDualPs[] = {\n${echo_chunk_dual}};\n"
    @ONLY)
echo_add_shader(scene   vs_overlay     vs_6_0 overlay_vs.h       kOverlayVs ${echo_scene_includes})
echo_add_shader(scene   ps_overlay     ps_6_0 overlay_ps.h       kOverlayPs ${echo_scene_includes})
echo_add_shader(resolve vs_fullscreen  vs_6_0 resolve_vs.h       kResolveVs)
echo_add_shader(gizmo_wire vs_wire     vs_6_0 gizmo_wire_vs.h    kGizmoWireVs)
echo_add_shader(gizmo_wire ps_wire     ps_6_0 gizmo_wire_ps.h    kGizmoWirePs)
set(echo_volumelight_includes "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/volumelight.hlsli")
echo_add_shader(volumelight vs_inside  vs_6_0 volumelight_inside_vs.h  kVolumeLightInsideVs  ${echo_volumelight_includes})
echo_add_shader(volumelight ps_inside  ps_6_0 volumelight_inside_ps.h  kVolumeLightInsidePs  ${echo_volumelight_includes})
echo_add_shader(volumelight vs_near    vs_6_0 volumelight_near_vs.h    kVolumeLightNearVs    ${echo_volumelight_includes})
echo_add_shader(volumelight ps_near    ps_6_0 volumelight_near_ps.h    kVolumeLightNearPs    ${echo_volumelight_includes})
echo_add_shader(volumelight vs_outside vs_6_0 volumelight_outside_vs.h kVolumeLightOutsideVs ${echo_volumelight_includes})
echo_add_shader(volumelight ps_outside ps_6_0 volumelight_outside_ps.h kVolumeLightOutsidePs ${echo_volumelight_includes})
echo_add_shader(canvas_mip vs_mip      vs_6_0 canvas_mip_vs.h    kCanvasMipVs)
echo_add_shader(canvas_mip ps_mip      ps_6_0 canvas_mip_ps.h    kCanvasMipPs)
echo_add_shader(canvas_world vs_world  vs_6_0 canvas_world_vs.h  kCanvasWorldVs)
echo_add_shader(canvas_world ps_world  ps_6_0 canvas_world_ps.h  kCanvasWorldPs)
echo_add_shader(canvas_world ps_world_depth ps_6_0 canvas_world_depth_ps.h kCanvasWorldDepthPs)
echo_add_shader(occlusion_probe vs_probe vs_6_0 occlusion_probe_vs.h kOcclusionProbeVs)
echo_add_shader(occlusion_probe ps_probe ps_6_0 occlusion_probe_ps.h kOcclusionProbePs)
echo_add_shader(resolve ps_resolve     ps_6_0 resolve_ps.h       kResolvePs)
echo_add_shader(bloom ps_bloom_threshold ps_6_0 bloom_threshold_ps.h kBloomThresholdPs)
echo_add_shader(bloom ps_bloom_resample  ps_6_0 bloom_resample_ps.h  kBloomResamplePs)
echo_add_shader(bloom ps_bloom_blur      ps_6_0 bloom_blur_ps.h      kBloomBlurPs)
echo_add_shader(bloom ps_bloom_kawase    ps_6_0 bloom_kawase_ps.h    kBloomKawasePs)
echo_add_shader(bake_prefilter cs_prefilter cs_6_0 bake_prefilter_cs.h kBakePrefilterCs)
echo_add_shader(cascade_shadows cs_moments cs_6_0 cascade_moments_cs.h kCascadeMomentsCs)
echo_add_shader(cascade_shadows cs_blur    cs_6_0 cascade_blur_cs.h    kCascadeBlurCs)

# bake_layout.hlsli carries dxc static_asserts on every GPU-buffer stride (BAKE design 4.6); this
# compile is what evaluates them. The blob is not loaded by anything.
set(echo_bake_layout_check "${echo_shader_dir}/bake_layout_check.cso")
set(echo_bake_layout_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders")
add_custom_command(
    OUTPUT "${echo_bake_layout_check}"
    COMMAND "${ECHO_DXC}" -T cs_6_0 -E cs_layout_check -HV 2021 -Fo "${echo_bake_layout_check}"
            "${echo_bake_layout_sources}/bake_layout_check.hlsl"
    DEPENDS "${echo_bake_layout_sources}/bake_layout_check.hlsl" "${echo_bake_layout_sources}/bake_layout.hlsli"
    COMMENT "dxc bake_layout_check.hlsl (GPU buffer stride asserts)"
    VERBATIM)
list(APPEND echo_shader_headers "${echo_bake_layout_check}")

# ambient_spec_term.hlsli compiled alone (BK13c), so the build refuses a term that does not compile
# before any pass includes it.
set(echo_ambient_spec_check "${echo_shader_dir}/ambient_spec_check.cso")
add_custom_command(
    OUTPUT "${echo_ambient_spec_check}"
    COMMAND "${ECHO_DXC}" -T cs_6_0 -E cs_ambient_spec_check -Zpr -Fo "${echo_ambient_spec_check}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/ambient_spec_check.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/ambient_spec_check.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/shaders/ambient_spec_term.hlsli"
    COMMENT "dxc ambient_spec_check.hlsl (ambient specular term)"
    VERBATIM)
list(APPEND echo_shader_headers "${echo_ambient_spec_check}")
# The DXR baker's shaders (BAKE design 4.3.3: inline RayQuery needs SM 6.5). Each carries its root
# signature in the blob, and -HV 2021 is what bake_layout.hlsli's static asserts need.
function(echo_add_bake_shader stem entry profile header symbol)
    set(source "${echo_bake_layout_sources}/${stem}.hlsl")
    add_custom_command(
        OUTPUT "${echo_shader_dir}/${header}"
        COMMAND "${ECHO_DXC}" -T ${profile} -E ${entry} -HV 2021
                -Fh "${echo_shader_dir}/${header}" -Vn ${symbol} "${source}"
        DEPENDS "${source}" "${echo_bake_layout_sources}/bake_layout.hlsli" ${ARGN}
        COMMENT "dxc ${stem}.hlsl:${entry} -> ${header}"
        VERBATIM)
    set(echo_shader_headers ${echo_shader_headers} "${echo_shader_dir}/${header}" PARENT_SCOPE)
endfunction()
echo_add_bake_shader(bake_trace   cs_trace_rays        cs_6_5 bake_trace_rays_cs.h    kBakeTraceRaysCs)
echo_add_bake_shader(bake_trace   cs_measure_primary   cs_6_5 bake_measure_primary_cs.h kBakeMeasurePrimaryCs)
echo_add_bake_shader(bake_trace   cs_measure_secondary cs_6_5 bake_measure_secondary_cs.h kBakeMeasureSecondaryCs)
echo_add_bake_shader(bake_trace   cs_occlusion_tile    cs_6_5 bake_occlusion_tile_cs.h kBakeOcclusionTileCs)
echo_add_bake_shader(bake_visibility cs_visibility_tile cs_6_5 bake_visibility_tile_cs.h kBakeVisibilityTileCs
                     "${echo_bake_layout_sources}/bake_lights.hlsli" "${echo_bake_layout_sources}/bake_facing.hlsli")
echo_add_bake_shader(bake_gbuffer vs_gbuffer           vs_6_5 bake_gbuffer_vs.h       kBakeGbufferVs)
echo_add_bake_shader(bake_gbuffer ps_gbuffer           ps_6_5 bake_gbuffer_ps.h       kBakeGbufferPs)
echo_add_bake_shader(bake_gbuffer cs_pack_gbuffer      cs_6_5 bake_pack_gbuffer_cs.h  kBakePackGbufferCs)
# The GI pass (BK5b); extra arguments are the headers it includes.
echo_add_bake_shader(bake_gi      cs_gi_tile           cs_6_5 bake_gi_tile_cs.h       kBakeGiTileCs
    "${echo_bake_layout_sources}/bake_transport.hlsli" "${echo_bake_layout_sources}/bake_lights.hlsli"
    "${echo_bake_layout_sources}/bake_facing.hlsli")
# The solver's source-tagged GI pass: bake_gi.hlsl under BAKE_TAG.
echo_add_bake_shader(bake_gi_tag  cs_gi_tile           cs_6_5 bake_gi_tag_cs.h        kBakeGiTagCs
    "${echo_bake_layout_sources}/bake_gi.hlsl" "${echo_bake_layout_sources}/bake_transport.hlsli"
    "${echo_bake_layout_sources}/bake_lights.hlsli" "${echo_bake_layout_sources}/bake_facing.hlsli")
echo_add_bake_shader(bake_volume  cs_volume_tile       cs_6_5 bake_volume_tile_cs.h   kBakeVolumeTileCs
    "${echo_bake_layout_sources}/bake_transport.hlsli" "${echo_bake_layout_sources}/bake_lights.hlsli"
    "${echo_bake_layout_sources}/bake_facing.hlsli")
# The fit (BK5c): the GPU port of bakes/gi_fit.cpp, and its test entry on given irradiance samples.
echo_add_bake_shader(bake_fit     cs_fit_texels        cs_6_5 bake_fit_texels_cs.h    kBakeFitTexelsCs)
echo_add_bake_shader(bake_fit     cs_fit_samples       cs_6_5 bake_fit_samples_cs.h   kBakeFitSamplesCs)
# The HLSL port of bakes::sample_light, dispatched by bake_light_tree_tests against the CPU reference.
echo_add_shader(bake_lights_check cs_light_check cs_6_0 bake_lights_check_cs.h kBakeLightsCheckCs
    "${echo_bake_layout_sources}/bake_lights.hlsli" "${echo_bake_layout_sources}/bake_layout.hlsli")

# The runtime direct term, dispatched by runtime_direct_tests against its CPU twin (BK14).
echo_add_shader(runtime_direct_check cs_direct_check cs_6_0 runtime_direct_check_cs.h kRuntimeDirectCheckCs
    "${echo_bake_layout_sources}/runtime_direct_term.hlsli")

add_custom_target(renderer_shaders DEPENDS ${echo_shader_headers})
add_dependencies(renderer renderer_shaders)
# PRIVATE, and it must stay private: the bytecode is an implementation detail of preview_d3d12.cpp,
# and no public renderer header names a shader or a graphics type.
target_include_directories(renderer PRIVATE "${echo_shader_dir}")

# The shell's import-time lighting derivation (lighting_derivation.cpp) drives the DXR baker directly.
target_include_directories(shell-ui PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer")

# kFitCode (LIGHTING-FIT-SHIP 4.7 (i)): the SHA-256 of the fit sources cmake/fit_sources.txt lists. DEPENDS on every
# listed file, so an edit re-hashes on the next build; the list is a configure dependency, so a new line joins DEPENDS.
set(echo_fit_list "${CMAKE_CURRENT_SOURCE_DIR}/cmake/fit_sources.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${echo_fit_list}")
set(FIT_CODE_LIBRARY ON)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/hash_fit_sources.cmake")
unset(FIT_CODE_LIBRARY)
fit_list_hashed("${echo_fit_list}" "${CMAKE_CURRENT_SOURCE_DIR}" echo_fit_paths)
set(ECHO_FIT_SOURCES)
foreach(path IN LISTS echo_fit_paths)
    list(APPEND ECHO_FIT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/${path}")
endforeach()
set(echo_fit_code_header "${CMAKE_BINARY_DIR}/generated/fit_code.hpp")
# The header is rewritten only when the hash moves, so an unchanged hash recompiles nothing; the stamp is the output.
add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/generated/fit_code.stamp" BYPRODUCTS "${echo_fit_code_header}"
    COMMAND "${CMAKE_COMMAND}" "-DFIT_LIST=${echo_fit_list}" "-DFIT_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DFIT_OUT=${echo_fit_code_header}" "-DFIT_STAMP=${CMAKE_BINARY_DIR}/generated/fit_code.stamp"
        "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/cmake/hash_fit_sources.cmake" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/run_script.cmake"
    DEPENDS ${ECHO_FIT_SOURCES} "${echo_fit_list}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/hash_fit_sources.cmake"
    COMMENT "Hashing the lighting fit sources (kFitCode)" VERBATIM)
foreach(target echo_editor)
    target_sources(${target} PRIVATE "${echo_fit_code_header}" "${CMAKE_BINARY_DIR}/generated/fit_code.stamp")
    target_include_directories(${target} PRIVATE "${CMAKE_BINARY_DIR}/generated")
endforeach()

# ★ The scripting lane's measurement harness (SCR-Reconstruct stage 3 + the graph model). Same rule
# as every harness above: it is not product code and not a module, so it neither widens a module's
# allowed set nor enters the source scans' denominators. Every number the lane publishes is a line
# of its output.
#
# It sits under tools/ rather than tests/ because it carries its OWN sources (a JSON reader and the
# adapter behind the `LiftFacts` seam) rather than being a single main.cpp, and because the product
# module must not learn the spikes' transport format to be driven by it.
#
# It links `scripting` and the modules that module's layers.txt row already grants it. It reads the
# FREEZE-B spikes' per-script fact files from recon/ at RUN time and names no path at build time.
file(GLOB script_harness_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/src/*.cpp")
add_executable(script_harness ${script_harness_sources})
target_include_directories(script_harness PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/include")
target_link_libraries(script_harness PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting)

# The gate refuses a probe older than any module source it scans (tools/gates/checks_scripting.py),
# which is every source under the module_map.tsv folders, not only the five libraries linked here. So
# the probe relinks whenever one of those changes, or a merge touching another module leaves it stale.
set(_nsd_module_map "${CMAKE_CURRENT_SOURCE_DIR}/registry/module_map.tsv")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_nsd_module_map}")
file(STRINGS "${_nsd_module_map}" _nsd_module_rows REGEX "^[^#].*\t")
set(_nsd_scanned_globs)
foreach(_row IN LISTS _nsd_module_rows)
    string(REPLACE "\t" ";" _cols "${_row}")
    list(GET _cols 1 _dir)
    string(STRIP "${_dir}" _dir)
    string(REGEX REPLACE "/+$" "" _dir "${_dir}")
    foreach(_ext IN ITEMS cpp hpp h cc cxx inl)   # ctx.SOURCE_EXT
        list(APPEND _nsd_scanned_globs "${CMAKE_CURRENT_SOURCE_DIR}/${_dir}/*.${_ext}")
    endforeach()
endforeach()
file(GLOB_RECURSE _nsd_scanned CONFIGURE_DEPENDS ${_nsd_scanned_globs})

# ── IMP-Interchange (07 §3) ─────────────────────────────────────────────────────────────────────
# The module's public header lives beside its sources rather than in src/importers/include, so the
# interchange importer is one self-contained directory. Nothing else about `importers` moves.
target_include_directories(importers PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/importers/mesh/include")

# ★ SCR-Catalog stage 4: the per-type port schema read from the script DLLs' own `Bind` functions.
# A SEPARATE executable, deliberately: it is a corpus scanner with a different input and a different
# output from the lane harness, and keeping it apart means neither can quietly become a dependency of
# the other. Same rule as every harness in this file -- outside src/, not a module.
file(GLOB bindscan_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/bindscan/*.cpp")
add_executable(bind_scan ${bindscan_sources})
target_link_libraries(bind_scan PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting)

# ★ SCR-Emit milestone 1: graph -> C++ -> MSVC -> container -> lifted back. A SEPARATE executable for
# the same reason as bind_scan: it shells out to the compiler, which no other harness does and none
# should acquire by linking to this one.
file(GLOB scriptemit_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/emit/*.cpp")
add_executable(script_emit ${scriptemit_sources})
target_link_libraries(script_emit PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting)

# SCR-NDK: authored graphs -> C++ -> Android NDK clang -> lib<hash>.so for the Quest build, plus its
# controls. Separate executable for the same reason as script_emit: it shells out to a compiler.
add_executable(script_ndk "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/ndk/main.cpp")
target_link_libraries(script_ndk PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting)

# lift_dump: the stage-2 exit table of every container in a folder as plain rows, for a cross-check against an
# independent lifter (tools/lift_crosscheck.py). Reads only; separate executable, same rule as above.
file(GLOB liftdump_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/liftdump/*.cpp")
add_executable(lift_dump ${liftdump_sources})
target_link_libraries(lift_dump PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting)

# node_class_scan: each graph node's class read from the DLL's own setup_bindings / class globals / Execute calls,
# for the nodes the PDB's frame locals leave unnamed. Reads only; separate executable, same rule as above.
file(GLOB nodeclass_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/nodeclass/*.cpp")
add_executable(node_class_scan ${nodeclass_sources})
target_link_libraries(node_class_scan PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting echo_zydis)

# SCR-ABI: the EXECUTION_BINDINGS / EXECUTION_THREAD layouts, read from the shipped WINDOWS PDBs and
# cross-checked against the shipped WINDOWS machine code. Separate executable, same rule as above.
file(GLOB abiscan_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/abiscan/*.cpp")
add_executable(abi_scan ${abiscan_sources})
target_link_libraries(abi_scan PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting)

# SCR-RTDIFF: the differential oracle for the emitted module's runtime. It is the ONLY target in this
# file that loads a shipped module, so it is deliberately its own short-lived executable and nothing
# links to it -- a harness that can map game code must never become a dependency of one that cannot.
file(GLOB rtdiff_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/rtdiff/*.cpp")
add_executable(rt_diff ${rtdiff_sources})
target_link_libraries(rt_diff PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting)

# SCR-LOAD: does an EMITTED module load, bind and run a node? It loads OUR OWN compiled output, not
# shipped code, and supplies the engine side of the ABI itself -- so it needs no game.
file(GLOB modload_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/modload/*.cpp")
# `--literals` reads the lifted facts through script_harness's own adapter, so it compiles that too.
file(GLOB script_host_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/loader/script-host/*.cpp")
add_executable(mod_load ${modload_sources} ${script_host_sources}
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-check/host_load.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/src/ingest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/src/json.cpp")
target_include_directories(mod_load PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/include")
target_compile_definitions(mod_load PRIVATE SCRIPT_HOST_COUNTS_EXITS)
if(MSVC)   # 1,024 sets of 35 functions
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/loader/script-host/host.cpp" PROPERTIES COMPILE_OPTIONS /bigobj)
endif()
target_link_libraries(mod_load PRIVATE echo_flags echo_contracts
    foundation spec-registry document-model codecs scripting assembler importers persistence)

# The census cache (--census-cache) keys a verdict on the oracle's own sources instead of mod_load.exe, so
# a lift change re-judges only the scripts whose lifted graph or C++ changed. The lift, flow-fact, import
# and codegen TUs are left out: what they decide reaches the verdict through the graph text and the C++,
# which the key holds. Every other source and header mod_load builds from is in.
set(oracle_fingerprint_globs "")
foreach(dir IN ITEMS src/foundation src/spec-registry src/document-model src/codecs src/scripting src/assembler
                     src/importers src/persistence design/contracts tools/script-harness/modload
                     tools/script-harness/src tools/script-harness/include)
    foreach(ext IN ITEMS cpp hpp h inc)
        list(APPEND oracle_fingerprint_globs "${CMAKE_CURRENT_SOURCE_DIR}/${dir}/*.${ext}")
    endforeach()
endforeach()
file(GLOB_RECURSE oracle_fingerprint_inputs CONFIGURE_DEPENDS ${oracle_fingerprint_globs})
list(APPEND oracle_fingerprint_inputs "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-check/host_load.cpp")
list(FILTER oracle_fingerprint_inputs EXCLUDE REGEX
     "/src/scripting/(op_lift|stock_lift|lift|lift_switches|flow_facts|apply_flow_facts|flow_tables|graph_import|graph_commands|data_edges|codegen[a-z_]*|client_program|flow_kinds/[a-z_]+)\\.cpp$")
list(JOIN oracle_fingerprint_inputs "\n" oracle_fingerprint_list)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/oracle_fingerprint_inputs.txt" CONTENT "${oracle_fingerprint_list}\n")
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/oracle_fingerprint.hpp"
    COMMAND "${CMAKE_COMMAND}" "-DINPUTS=${CMAKE_CURRENT_BINARY_DIR}/generated/oracle_fingerprint_inputs.txt"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}" "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/oracle_fingerprint.hpp"
            "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/cmake/oracle_fingerprint.cmake" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/run_script.cmake"
    DEPENDS ${oracle_fingerprint_inputs} "${CMAKE_CURRENT_BINARY_DIR}/generated/oracle_fingerprint_inputs.txt"
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/oracle_fingerprint.cmake"
    COMMENT "Fingerprinting the lift oracle's sources"
    VERBATIM)
target_sources(mod_load PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/oracle_fingerprint.hpp")
# The editor checks a ledger's oracle stamp too (S3 4.5), through script::oracle_fingerprint().
target_sources(scripting PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/oracle_fingerprint.hpp")
target_include_directories(mod_load PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")

# I8: the export host check, shipped beside the editor. script_host_check runs it as a child process,
# so a graph DLL is only ever loaded outside the editor.
file(GLOB script_check_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-check/*.cpp")
add_executable(script_check ${script_check_sources})
target_link_libraries(script_check PRIVATE echo_flags echo_contracts foundation scripting)
echo_file_properties(script_check "EchoConstruct: checks a map's scripts")
target_compile_definitions(script_check PRIVATE "ECHO_VERSION=\"${ECHO_RELEASE_VERSION}\"")
# The checker reads the harness catalogue at or above its own folder, so the catalogue ships beside it, and
# anything that can export (it links assembler) builds the checker: export refuses without it.
file(GLOB script_check_catalog CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/catalog/*")
set(script_check_catalog_stamp "${CMAKE_CURRENT_BINARY_DIR}/script_check_catalog.stamp")
add_custom_command(OUTPUT "${script_check_catalog_stamp}"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/catalog"
            "$<TARGET_FILE_DIR:script_check>/tools/script-harness/catalog"
    COMMAND "${CMAKE_COMMAND}" -E touch "${script_check_catalog_stamp}"
    DEPENDS ${script_check_catalog})
add_custom_target(script_check_catalog DEPENDS "${script_check_catalog_stamp}")
add_dependencies(script_check script_check_catalog)
add_dependencies(assembler script_check)

# The baker's build fingerprint (cmake/baker_fingerprint.cmake) is part of every bake key, so a change
# to code that writes baked bytes reads old bakes as stale without a kBakerVersion bump. It is taken
# from the build graph: every TU of `renderer`, `bakes` and the static libraries they link, plus the
# shell's bake TUs, with every header cl opened for them (/sourceDependencies), which brings in the
# compiled shader bytecode they include. Toolchain and SDK headers are outside it.
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    message(FATAL_ERROR "the baker fingerprint reads cl's /sourceDependencies records; build with MSVC")
endif()
# Outside those libraries: the shell's bake TUs, and the TUs that build the probe capture's scene
# (instance binding, mesh and stock lighting sources, the static instance table).
set(echo_bake_shell_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/probe_bake.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/canvas_set.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/canvas_rows.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/screen_model.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/screen_catalog.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app_exit.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/canvas_layouts.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/bake_job.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/unbaked_imports.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/state_lighting.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/mesh_source.cpp")
set(echo_bake_importer_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/importers/palette_index.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/importers/resource_closure.cpp")
set(echo_bake_targets "")
set(echo_bake_pending renderer bakes)
while(echo_bake_pending)
    list(POP_FRONT echo_bake_pending target)
    if(target IN_LIST echo_bake_targets)
        continue()
    endif()
    list(APPEND echo_bake_targets ${target})
    get_target_property(links ${target} LINK_LIBRARIES)
    foreach(link IN LISTS links)
        if(NOT TARGET "${link}")
            continue()
        endif()
        get_target_property(aliased ${link} ALIASED_TARGET)
        if(aliased)
            set(link ${aliased})
        endif()
        get_target_property(type ${link} TYPE)
        if(type STREQUAL "STATIC_LIBRARY" OR type STREQUAL "OBJECT_LIBRARY")
            list(APPEND echo_bake_pending ${link})
        endif()
    endforeach()
endwhile()

set(echo_bake_records "${CMAKE_CURRENT_BINARY_DIR}/bake_deps")
set(echo_bake_manifest_rows "")
function(echo_record_bake_sources target)
    get_target_property(dir ${target} SOURCE_DIR)
    set(rows "${echo_bake_manifest_rows}")
    foreach(source IN LISTS ARGN)
        cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY "${dir}" NORMALIZE)
        if(NOT source MATCHES "[.](c|cc|cpp|cxx)$")
            continue()
        endif()
        cmake_path(RELATIVE_PATH source BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" OUTPUT_VARIABLE rel)
        if(rel MATCHES "^[.][.]/")
            cmake_path(GET source FILENAME rel)
        endif()
        set(record "${echo_bake_records}/${target}/${rel}.json")
        cmake_path(GET record PARENT_PATH record_dir)
        file(MAKE_DIRECTORY "${record_dir}")
        set_property(SOURCE "${source}" TARGET_DIRECTORY ${target} APPEND PROPERTY COMPILE_OPTIONS
            /sourceDependencies "${record}")
        string(APPEND rows "${source}\t${record}\n")
    endforeach()
    set(echo_bake_manifest_rows "${rows}" PARENT_SCOPE)
endfunction()

set(echo_bake_objects "")
foreach(target IN LISTS echo_bake_targets)
    get_target_property(sources ${target} SOURCES)
    echo_record_bake_sources(${target} ${sources})
    list(APPEND echo_bake_objects "$<TARGET_OBJECTS:${target}>")
endforeach()
echo_record_bake_sources(shell-ui ${echo_bake_shell_sources})
echo_record_bake_sources(importers ${echo_bake_importer_sources})
set(echo_bake_shell_objects "")
foreach(pair IN ITEMS "shell-ui|echo_bake_shell_sources" "importers|echo_bake_importer_sources")
    string(REPLACE "|" ";" pair "${pair}")
    list(GET pair 0 target)
    list(GET pair 1 sources)
    foreach(source IN LISTS ${sources})
        cmake_path(GET source FILENAME name)
        string(REPLACE "." "[.]" name "${name}")
        list(APPEND echo_bake_shell_objects "$<FILTER:$<TARGET_OBJECTS:${target}>,INCLUDE,/${name}[.]obj$>")
    endforeach()
endforeach()

set(echo_baker_manifest "${CMAKE_CURRENT_BINARY_DIR}/generated/baker_manifest.tsv")
set(echo_baker_inputs "${CMAKE_CURRENT_BINARY_DIR}/generated/baker_inputs.txt")
set(echo_baker_build_source "${CMAKE_CURRENT_BINARY_DIR}/generated/echo_baker_build.cpp")
set(echo_baker_stamp "${CMAKE_CURRENT_BINARY_DIR}/generated/echo_baker_build.stamp")
file(CONFIGURE OUTPUT "${echo_baker_manifest}" CONTENT "${echo_bake_manifest_rows}" @ONLY)
# The source is rewritten only when the fingerprint changes, so a rerun that finds the same bake code
# recompiles and relinks nothing.
add_custom_command(
    OUTPUT "${echo_baker_stamp}"
    BYPRODUCTS "${echo_baker_build_source}" "${echo_baker_inputs}"
    COMMAND "${CMAKE_COMMAND}" "-DMANIFEST=${echo_baker_manifest}" "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}" "-DINPUTS_OUT=${echo_baker_inputs}"
            "-DOUTPUT=${echo_baker_build_source}" "-DSTAMP=${echo_baker_stamp}"
            "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/cmake/baker_fingerprint.cmake" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/run_script.cmake"
    DEPENDS ${echo_bake_objects} ${echo_bake_shell_objects} "${echo_baker_manifest}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/baker_fingerprint.cmake"
    COMMENT "baker fingerprint over ${echo_bake_targets}, the bake and capture-scene TUs outside them, and their headers"
    VERBATIM)
# Its own library, because it waits on every bake object: a library it is folded into could not be
# among them. Only what links an image (not a static library) pulls it in, so no bake library
# depends on it.
add_library(baker_fingerprint STATIC "${echo_baker_stamp}" "${echo_baker_build_source}")
target_link_libraries(baker_fingerprint PRIVATE echo_flags echo_contracts bakes ${ECHO_DEPS_bakes})
target_link_libraries(bakes INTERFACE
    "$<$<NOT:$<OR:$<STREQUAL:$<TARGET_PROPERTY:TYPE>,STATIC_LIBRARY>,$<STREQUAL:$<TARGET_PROPERTY:TYPE>,OBJECT_LIBRARY>>>:baker_fingerprint>")

# The release package: tools/package.ps1 installs COMPONENT runtime into a staging folder and zips it
# (WEEK_PLAN_1016 s4.1). Data taken from game files stays out; tools/package/game_derived.txt lists each
# exclusion with its reason and tools/check_package.ps1 enforces that list on the staged result.
# Kits and map templates hold values read from the stock levels (positions and other content of the game), which
# must not ship. The package carries their recipes and generators instead, and the editor makes them from the user's own
# game files (ui/generated_content). The checkout keeps them for the tests.
# The light-solver values (data/solved_lighting) are an exception: approximate parameters our own solver fitted,
# not game files, shipped at bake/solved_lighting where ui/solved_lighting.hpp looks (see NOTICE).
# The lighting fits (data/derived_lighting) are the other: our fitted numbers, keyed by stock lightmap digests, shipped
# at bake/derived_lighting with their manifest, so no user has to solve them (slow, needs a ray tracing
# card). The data/ copy below still excludes the folder, so it installs once.
set(echo_game_derived_excludes PATTERN "home_pairs.tsv" EXCLUDE PATTERN "imported" EXCLUDE
    PATTERN "solved_lighting" EXCLUDE PATTERN "derived_lighting" EXCLUDE REGEX "/data/templates/(starters/)?[^/]*[.]tsv$" EXCLUDE
    REGEX "/data/templates/evidence$" EXCLUDE REGEX "/data/ui/button_census[.]tsv$" EXCLUDE
    # Lists only the tests and tools read.
    REGEX "/data/ui/(hex_allowlist|kit_exempt|label_wrappers|feature_homes|inventory_[a-z]+)[.](tsv|d)$" EXCLUDE
    REGEX "/data/evidence/prefw_templates[.]tsv$" EXCLUDE
    REGEX "/data/scripts/(flow_kind_exceptions|residue_census)[.]tsv$" EXCLUDE)
file(GLOB echo_kit_recipes RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/data/kits/recipes" CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/data/kits/recipes/*.tsv")
foreach(recipe ${echo_kit_recipes})
    string(REPLACE "." "[.]" recipe_regex "${recipe}")
    list(APPEND echo_game_derived_excludes REGEX "/data/kits/${recipe_regex}$" EXCLUDE)
endforeach()
if(TARGET echo_editor)
    install(TARGETS echo_editor RUNTIME DESTINATION . COMPONENT runtime)
    install(TARGETS echoconstruct-mcp RUNTIME DESTINATION . COMPONENT runtime)
endif()
install(TARGETS script_check RUNTIME DESTINATION . COMPONENT runtime)
# The recompile oracle: the editor runs `mod_load --lift-oracle` for a stock script before offering it for editing.
install(TARGETS mod_load RUNTIME DESTINATION . COMPONENT runtime)
install(TARGETS make_kits make_templates RUNTIME DESTINATION . COMPONENT runtime)
if(TARGET echo_editor)
    add_dependencies(echo_editor mod_load make_kits make_templates)
endif()
if(TARGET EchoMapLoader)
    install(TARGETS EchoMapLoader LIBRARY DESTINATION loader COMPONENT runtime)
endif()
# The release carries the loader file that ran in the game, not a new link of it (loader/prebuilt/README.md).
set(echo_prebuilt_loader "${CMAKE_CURRENT_SOURCE_DIR}/loader/prebuilt/EvrMapLoader.dll")
file(SHA256 "${echo_prebuilt_loader}" echo_prebuilt_loader_hash)
file(READ "${echo_prebuilt_loader}.sha256" echo_prebuilt_loader_wanted)
if(NOT echo_prebuilt_loader_wanted MATCHES "^${echo_prebuilt_loader_hash} ")
    message(FATAL_ERROR "loader/prebuilt/EvrMapLoader.dll is not the file its .sha256 names")
endif()
install(FILES "${echo_prebuilt_loader}" DESTINATION loader COMPONENT runtime)
# Play takes it from beside the editor.
if(TARGET EchoConstructTestStart AND TARGET echo_editor)
    add_dependencies(echo_editor EchoConstructTestStart)
    install(TARGETS EchoConstructTestStart LIBRARY DESTINATION . COMPONENT runtime)
    install(FILES loader/test_start/EchoConstructTestStart.txt DESTINATION licenses/EchoConstructTestStart COMPONENT runtime)
endif()
# roundtrip_status.tsv is a developer census of an older metric than the release notes' count; the editor never
# reads it, so it stays out of the package. echo_symbols.tsv ships once, beside the exe, where the editor reads it.
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/" DESTINATION data COMPONENT runtime ${echo_game_derived_excludes}
    PATTERN "roundtrip_status.tsv" EXCLUDE PATTERN "echo_symbols.tsv" EXCLUDE)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/templates/graphs/" DESTINATION templates/graphs COMPONENT runtime)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/solved_lighting/" DESTINATION bake/solved_lighting
    COMPONENT runtime FILES_MATCHING PATTERN "*.tsv")
# tools/check_package.ps1 reads the unsolved approvals beside the manifest.
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/derived_lighting/" DESTINATION bake/derived_lighting
    COMPONENT runtime FILES_MATCHING PATTERN "*.lighting" PATTERN "fits.tsv" PATTERN "unsolved_approved.tsv")
install(FILES ${ECHO_UI_FILES} DESTINATION ui COMPONENT runtime)
install(FILES ${ECHO_UI_TEXT_FRAGMENTS} DESTINATION ui/ui_text.d COMPONENT runtime)
install(FILES ${ECHO_FINDING_TEXT_FRAGMENTS} DESTINATION ui/finding_text.d COMPONENT runtime)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/scripts/" DESTINATION script/scripts COMPONENT runtime
    ${echo_game_derived_excludes} PATTERN "roundtrip_status.tsv" EXCLUDE)
# script/ as the build copies it (echo_script_catalog): NodeCatalog::load reads script_events.tsv beside the exit pins.
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/data/script_exit_pins.tsv" "${CMAKE_CURRENT_SOURCE_DIR}/data/script_events.tsv"
    DESTINATION script COMPONENT runtime)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tools/script-harness/catalog/" DESTINATION script/catalog COMPONENT runtime
    FILES_MATCHING PATTERN "*.tsv")
install(FILES ${echo_beside_exe_data} LICENSE NOTICE README.md THIRD_PARTY_NOTICES.txt DESTINATION . COMPONENT runtime)
install(FILES docs/USER_GUIDE.md docs/HOSTING_CUSTOM_MAPS.md "${ECHO_RELEASE_NOTES}" DESTINATION docs COMPONENT runtime)
install(DIRECTORY docs/creator/ DESTINATION docs/creator COMPONENT runtime FILES_MATCHING PATTERN "*.md")
# Apache-2.0 4(d): a NOTICE file ships with its licence (nevr-sdk). Monocypher spells it LICENCE.md.
file(GLOB echo_third_party_licenses "${CMAKE_CURRENT_SOURCE_DIR}/third_party/*/LICENSE*"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/*/LICENCE*" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/*/NOTICE*"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/*/COPYING*" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/*/*-OFL.txt")
foreach(license ${echo_third_party_licenses})
    get_filename_component(license_dir "${license}" DIRECTORY)
    get_filename_component(license_owner "${license_dir}" NAME)
    install(FILES "${license}" DESTINATION "licenses/${license_owner}" COMPONENT runtime)
endforeach()

# App-local VC++ runtime from the compiler's own redist folder, so no redistributable install is needed.
set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION .)
set(CMAKE_INSTALL_SYSTEM_RUNTIME_COMPONENT runtime)
include(InstallRequiredSystemLibraries)

# Tests: tests/tests.cmake lists the suites and the runs (docs/TESTING.md). Every suite links into core_tests, and
# `ninja echo_tests` builds all that tools/run_tests.ps1 runs.
add_executable(core_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/core_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/loader/plugin/map_manifest.cpp")
target_link_libraries(core_tests PRIVATE echo_flags echo_contracts 
    foundation spec-registry document-model codecs bakes scripting capture persistence importers
    assembler renderer distribution shell-ui echo_directxtex echo_nevr echo_miniz echo_yyjson platform
    echo_publish mcp visbuild echo_agent echo_editors quest)
target_include_directories(core_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests" "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(core_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
    "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" "ECHO_DATA_ROOT=\"${ECHO_DATA_ROOT}\"")
target_compile_options(core_tests PRIVATE /bigobj)
target_link_options(core_tests PRIVATE "$<$<CONFIG:RelWithDebInfo>:/INCREMENTAL:NO;/OPT:REF;/OPT:ICF>")
add_dependencies(core_tests echo_bake_data echo_script_catalog echo_templates)
# The two tools a release needs for the shipped lighting: tools/ship_lighting_fits.ps1 solves with the first, and
# tools/check_package.ps1 checks the staged fits with both.
add_executable(bake_calib_tests EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/tools/lighting_ship/solve_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/lighting_ship/explicit_solve.cpp"
    "${echo_fit_code_header}" "${CMAKE_BINARY_DIR}/generated/fit_code.stamp")
add_executable(lighting_ship_tooling_tests EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/tools/lighting_ship/check_main.cpp")
# A release test and a stopwatch: one level's Finish lighting, with the volumes' reference check on request.
add_executable(bake_time EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/tools/lighting_ship/bake_time_main.cpp")
foreach(target bake_calib_tests lighting_ship_tooling_tests bake_time)
    target_link_libraries(${target} PRIVATE echo_flags echo_contracts foundation spec-registry document-model codecs bakes
        scripting capture persistence importers assembler renderer distribution shell-ui)
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app" "${CMAKE_BINARY_DIR}/generated")
    target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" "ECHO_DATA_ROOT=\"${ECHO_DATA_ROOT}\"")
    add_dependencies(${target} echo_bake_data echo_script_catalog echo_templates)
endforeach()

function(echo_suite name source)
    set(path "${CMAKE_CURRENT_SOURCE_DIR}/tests/${source}")
    target_sources(core_tests PRIVATE "${path}")
    set_property(SOURCE "${path}" APPEND PROPERTY COMPILE_DEFINITIONS "main=${name}_main")
    set_property(GLOBAL APPEND_STRING PROPERTY ECHO_SUITES "SUITE(${name})\n")
endfunction()
function(echo_test name source)
    add_executable(${name} "${CMAKE_CURRENT_SOURCE_DIR}/tests/${source}")
    target_link_libraries(${name} PRIVATE echo_flags echo_contracts ${ARGN})
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"")
endfunction()
function(echo_run)
endfunction()
include("${CMAKE_CURRENT_SOURCE_DIR}/tests/tests.cmake")
# Stands in for nEVR's BugSplat64.dll by its own version resource.
target_sources(evr_runtime_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/evr_runtime.rc")
get_property(echo_suites GLOBAL PROPERTY ECHO_SUITES)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/core_suites.inc" CONTENT "${echo_suites}")

# Fixtures: a nEVR host stand-in (only its VERSIONINFO is read), and a script checker that crashes or hangs.
add_library(play_fake_nevr_host MODULE "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/play_fake_nevr_host/fake_host.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/play_fake_nevr_host/fake_host.rc")
add_executable(script_check_fault "${CMAKE_CURRENT_SOURCE_DIR}/tests/script_check_fault_main.cpp")
# The questions before a publish and the assistant's approvals. A program of its own: it stands in for parts of
# echo_agent, which core_tests links.
add_executable(consent_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/consent_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/window_host.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/agent/agent_panel.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app/agent/approval.cpp")
target_link_libraries(consent_tests PRIVATE echo_flags echo_contracts foundation spec-registry document-model codecs bakes
    scripting capture persistence importers visbuild assembler renderer distribution quest shell-ui echo_editors echo_imgui)
target_include_directories(consent_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests" "${CMAKE_CURRENT_SOURCE_DIR}/src/shell-ui/app"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lucide")
target_compile_definitions(consent_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
    "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" "ECHO_DATA_ROOT=\"${ECHO_DATA_ROOT}\"")
target_link_options(consent_tests PRIVATE "$<$<CONFIG:RelWithDebInfo>:/INCREMENTAL:NO;/OPT:REF;/OPT:ICF>")
add_custom_target(echo_tests DEPENDS core_tests consent_tests script_check_fault play_fake_nevr_host mod_load echo_play
    echo_editor echoconstruct-mcp EchoMapLoader EvrMapLoader maploader_host_test evr_runtime_tests game_maps_tests)

# Runs agent ops on a project without the editor's window.
add_executable(echo_ops "${CMAKE_CURRENT_SOURCE_DIR}/tools/echo_ops/main.cpp")
target_link_libraries(echo_ops PRIVATE echo_flags echo_contracts foundation spec-registry document-model codecs bakes
    scripting capture persistence importers assembler renderer distribution shell-ui mcp echo_agent echo_editors echo_miniz)
target_include_directories(echo_ops PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
target_compile_definitions(echo_ops PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
    "ECHO_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\"" "ECHO_DATA_ROOT=\"${ECHO_DATA_ROOT}\"")
target_link_options(echo_ops PRIVATE "$<$<CONFIG:RelWithDebInfo>:/INCREMENTAL:NO;/OPT:REF;/OPT:ICF>")
add_dependencies(echo_ops echo_bake_data echo_script_catalog echo_templates)

# Built by name, not by a plain `ninja`: the tests and the research harnesses.
foreach(target echo_ops eng_harness script_harness bind_scan script_emit script_ndk lift_dump node_class_scan abi_scan rt_diff mod_load quest_pkg_dump quest_export_verify echo_fid maploader_host_test core_tests consent_tests script_check_fault play_fake_nevr_host)
    if(TARGET ${target})
        set_target_properties(${target} PROPERTIES EXCLUDE_FROM_ALL ON)
    endif()
endforeach()

# The release trim at the top of this file would leave __FILE__ relative in the tests, which find their own tree
# through it. Tests never ship, so every target built from tests/ or loader/test/ keeps the full path. After the last
# test target: only targets defined above are seen.
if(MSVC AND NOT ECHO_DEV_PATHS)
    get_property(echo_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS echo_targets)
        get_target_property(target_sources ${target} SOURCES)
        get_target_property(target_options ${target} COMPILE_OPTIONS)
        if(target_sources AND target_options AND "${target_sources}" MATCHES "${CMAKE_CURRENT_SOURCE_DIR}/(tests|loader/test)/")
            list(FILTER target_options EXCLUDE REGEX "d1trimfile")
            set_target_properties(${target} PROPERTIES COMPILE_OPTIONS "${target_options}")
        endif()
    endforeach()
endif()

# Windows stops a path at 260 characters unless the process opts in: a data root or scratch dir a few levels
# deep pushes the recompile verdict store (64-hex file names) past it, and a verdict that never files reruns
# the oracle on every open. Every executable opts in; Windows honours it where long paths are enabled.
# The same manifest makes UTF-8 the narrow code page (Windows 10 1903 and later). With the PC's own code page,
# path::string() throws for a folder name outside it: a settings folder named with U+0141 ended the editor.
if(MSVC)
    function(echo_long_path_aware dir)
        get_property(dir_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(target IN LISTS dir_targets)
            get_target_property(target_type ${target} TYPE)
            # The loader's test stays like echovr.exe, which hasn't opted in: its paths end at 259 characters.
            if(target_type STREQUAL "EXECUTABLE" AND NOT target STREQUAL "maploader_host_test")
                target_sources(${target} PRIVATE "${PROJECT_SOURCE_DIR}/cmake/long_path_aware.manifest")
            endif()
        endforeach()
        get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
        foreach(subdir IN LISTS subdirs)
            echo_long_path_aware("${subdir}")
        endforeach()
    endfunction()
    echo_long_path_aware("${CMAKE_CURRENT_SOURCE_DIR}")
endif()
