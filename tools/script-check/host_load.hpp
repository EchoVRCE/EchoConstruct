#pragma once
// The host-load check shared by `mod_load --host-load` and script_check.exe (I8).
#include <echo_contracts.hpp>

#include <filesystem>
#include <string>
#include <vector>

// argv[1] the catalogue dir, argv[2] the DLL, then [--carried] and every node and expression class the
// graph uses. Prints one line per check and `HOST-LOAD <dll>: PASS|FAIL`; 0 when every check passed.
int run_host_load(int argc, char** argv);

struct BoundPort { echo::u64 typehash; std::string port; int code; bool expression; bool resolved; };
// Loads `dll` and runs its setup_bindings against recording registries: every port its classes' Bind
// functions declared, in call order. `error` is set when the module does not load or has no setup_bindings.
std::vector<BoundPort> capture_bound_ports(const std::filesystem::path& dll, std::string& error);
