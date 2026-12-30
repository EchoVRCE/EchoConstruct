#include "command_line.hpp"

#include <windows.h>

#include <algorithm>
#include <utility>

namespace echo::maploader {

std::vector<std::wstring> split_command_line(std::wstring_view line) {
    std::vector<std::wstring> args;
    std::wstring current;
    bool in_quotes = false, have_token = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const wchar_t c = line[i];
        if (c == L'\\' && i + 1 < line.size() && line[i + 1] == L'"') {
            current += L'"';
            have_token = true;
            ++i;
        } else if (c == L'"') {
            in_quotes = !in_quotes;
            have_token = true;
        } else if ((c == L' ' || c == L'\t') && !in_quotes) {
            if (have_token) args.push_back(std::move(current));
            current.clear();
            have_token = false;
        } else {
            current += c;
            have_token = true;
        }
    }
    if (have_token) args.push_back(std::move(current));
    return args;
}

bool has_switch(std::wstring_view command_line, const wchar_t* name) {
    const std::vector<std::wstring> args = split_command_line(command_line);
    return std::any_of(args.begin() + (args.empty() ? 0 : 1), args.end(),
                       [&](const std::wstring& arg) { return CompareStringOrdinal(arg.c_str(), -1, name, -1, TRUE) == CSTR_EQUAL; });
}

}  // namespace echo::maploader
