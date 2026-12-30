#pragma once
// I8: the export host check. script_check.exe (beside the editor) loads one graph DLL and binds it as
// the engine does, calling every slot and resolving every expression output; the editor never calls
// into the DLL itself, so a fault in the DLL's code ends the child, not the editor.
#include <echo_contracts.hpp>

#include <chrono>
#include <filesystem>
#include <span>
#include <string>

namespace echo::script {

inline constexpr std::string_view kScriptCheckExe = "script_check.exe";

// Refuses with SCR.EXPORT.HOST_CHECK and the checker's first failing line, or "killed at the
// timeout" when the child runs past `timeout`. `node_types` names every node and expression class
// the graph uses (GeneratedModule::types). Passes only on exit 0 AND the checker's own
// "HOST-LOAD <dll>: PASS" line: a missing, unstartable, crashed, hung or silent checker refuses.
Status script_host_check(const std::filesystem::path& dll, std::span<const std::string> node_types,
                         std::chrono::milliseconds timeout = std::chrono::seconds(10));

// script_host_check with the checker named: kScriptCheckExe beside the running executable is the one
// script_host_check runs. The checker finds the harness catalogue at or above its own folder.
Status run_script_check(const std::filesystem::path& checker, const std::filesystem::path& dll,
                        std::span<const std::string> node_types, std::chrono::milliseconds timeout);

}  // namespace echo::script
