#pragma once

#include <string>

// EvrMapLoader.dll, beside this exe, started through evr_host.h. Returns the failures.
int test_evr_host(int& checks, const std::wstring& base);

// --evr-child <dll> <root> <case> <output file>: one start in a process of its own.
int run_evr_child(wchar_t** argv);
