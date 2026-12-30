#pragma once

#include <windows.h>

#include <string>
#include <string_view>

namespace echo::maploader {

// The longest path Windows opens without the \\?\ form. The game opens the files we hand it, without that form.
inline constexpr std::size_t kLongestGamePath = MAX_PATH - 1;

// The same file in the form that has no length limit. For our own calls only.
inline std::wstring long_path(const std::wstring& path) {
    const std::wstring_view given = path;
    if (given.empty() || given.starts_with(L"\\\\?\\") || given.starts_with(L"\\\\.\\")) return path;
    std::wstring full(GetFullPathNameW(path.c_str(), 0, nullptr, nullptr), L'\0');
    const DWORD  length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (length == 0 || length >= full.size()) return path;
    full.resize(length);
    if (full.starts_with(L"\\\\.\\")) return full;
    return full.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + full.substr(2) : L"\\\\?\\" + full;
}

}  // namespace echo::maploader
