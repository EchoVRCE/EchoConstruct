#pragma once

#include <cstddef>
#include <filesystem>
#include <string_view>

namespace echo::crash {

inline constexpr std::size_t kKeptDumps = 5;
inline constexpr wchar_t     kDumpPrefix[] = L"EchoConstruct-crash-";

// <app data>\crashes (app_data.hpp), or empty when LOCALAPPDATA is unset. Nothing creates it until a report is written.
std::filesystem::path default_folder();

// Installs the process's last-chance handlers (unhandled exception, abort, pure call, failed new).
// Each writes `<prefix><time>-<pid>.dmp` and a one-line `.log` beside it into `folder`, then keeps the
// newest kKeptDumps dumps, deleting only older files that carry the prefix. Call once, early.
void install(const std::filesystem::path& folder, std::string_view version);

}  // namespace echo::crash
