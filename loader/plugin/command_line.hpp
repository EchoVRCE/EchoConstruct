#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace echo::maploader {

// Splits a Windows command line the way the CRT does for plain arguments and quoted ones.
std::vector<std::wstring> split_command_line(std::wstring_view line);

// Whether `name` is one of the arguments after the program, in any case.
bool has_switch(std::wstring_view command_line, const wchar_t* name);

}  // namespace echo::maploader
