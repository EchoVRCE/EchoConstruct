# echo_script_check: loader/script-check, the Rust library that checks a map's script programs, for the loader's targets
# (static CRT, as theirs). Without Rust everything else builds; these targets then stop and say what is missing.
set(script_check_dir "${CMAKE_CURRENT_SOURCE_DIR}/loader/script-check")
set(script_check_build "${CMAKE_CURRENT_BINARY_DIR}/script_check")
set(script_check_lib "${script_check_build}/release/script_check.lib")

file(GLOB script_check_toolchains "$ENV{USERPROFILE}/.rustup/toolchains/*-windows-msvc/bin")
find_program(ECHO_CARGO cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{USERPROFILE}/.cargo/bin" ${script_check_toolchains}
    DOC "Rust's cargo, which builds the map loader's script checker")

file(GLOB script_check_inputs CONFIGURE_DEPENDS "${script_check_dir}/src/*.rs" "${CMAKE_CURRENT_SOURCE_DIR}/data/client_steps.d/*.tsv")
list(APPEND script_check_inputs "${script_check_dir}/Cargo.toml" "${script_check_dir}/Cargo.lock" "${script_check_dir}/build.rs"
    "${script_check_dir}/client_script.h" "${CMAKE_CURRENT_SOURCE_DIR}/data/client_steps.tsv" "${CMAKE_CURRENT_SOURCE_DIR}/data/client_calls.tsv")

if(ECHO_CARGO)
    get_filename_component(script_check_rust "${ECHO_CARGO}" DIRECTORY)
    add_custom_command(OUTPUT "${script_check_lib}"
        COMMAND "${CMAKE_COMMAND}" -E env CARGO_INCREMENTAL=0 "RUSTFLAGS=-Ctarget-feature=+crt-static"
            "RUSTC=${script_check_rust}/rustc${CMAKE_EXECUTABLE_SUFFIX}"
            "${ECHO_CARGO}" build --release --locked --offline --quiet -j 6 --manifest-path "${script_check_dir}/Cargo.toml"
            --target-dir "${script_check_build}"
        COMMAND "${CMAKE_COMMAND}" -E touch "${script_check_lib}"
        DEPENDS ${script_check_inputs} COMMENT "Building the map loader's script checker (Rust)" VERBATIM)
else()
    add_custom_command(OUTPUT "${script_check_lib}"
        COMMAND "${CMAKE_COMMAND}" -E echo "The map loader needs Rust 1.85 or newer (https://rustup.rs) to build its script checker. Install it and configure again."
        COMMAND "${CMAKE_COMMAND}" -E false
        COMMENT "Looking for Rust" VERBATIM)
endif()
add_custom_target(echo_script_check_build DEPENDS "${script_check_lib}")
add_library(echo_script_check STATIC IMPORTED GLOBAL)
set_target_properties(echo_script_check PROPERTIES IMPORTED_LOCATION "${script_check_lib}"
    INTERFACE_LINK_LIBRARIES "ntdll;synchronization;userenv;ws2_32")
add_dependencies(echo_script_check echo_script_check_build)
