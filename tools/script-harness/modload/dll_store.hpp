#pragma once
// mod_load --dll-store: a census reuses a script DLL only when everything cl and link read is unchanged: the
// generated C++ and every header it includes (by content), the tool binaries, the toolset path and version, the
// arguments and the runtime TU (script_build_recipe), the environment block, the code page, the build directory and
// build_script_dll's revision. Only the build is reused: every differential still runs, so no verdict is ever
// taken from the store. Any input the store cannot pin means a fresh build outside it.

#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>

namespace dll_store {

// Test-only defects, each one a must-fail of `mod_load --dll-store-check`.
enum class Mutant { None, IgnoreHeaders, NoVerify };

struct Options {
    std::filesystem::path root;        // empty: no store, every module is built as before
    unsigned recheck_percent = 0;      // of the hits, rebuilt and byte-compared with the stored DLL
    Mutant   mutant = Mutant::None;
};

struct Counts {
    std::size_t hits = 0, built = 0, bypassed = 0, rechecked = 0, mismatched = 0;
};

// Also resets the counts.
void configure(Options);
bool enabled();
const Counts& counts();
// Drops the least recently used entries until the store holds at most `max_bytes`, and any half-written file.
void trim(std::uintmax_t max_bytes);

// es::build_script_dll's contract, with the DLL and PDB taken from the store when the key matches.
echo::Result<echo::script::BuiltScriptModule> build_script_dll(const echo::script::MsvcToolset&, std::string_view cpp,
                                                               const echo::keys::MapScopedKey& asset,
                                                               const std::filesystem::path& work_dir);

// mod_load --dll-store-check <work-dir> [--mutant ignore-headers|no-verify]
int run_check(int argc, char** argv);

}  // namespace dll_store
