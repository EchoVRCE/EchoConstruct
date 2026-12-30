// echo_data_check <data folder>: the build-time data check (FW design 2.0 item 13). Exit 1 on any error.
#include <cstdio>
#include <filesystem>

#include "data_check.hpp"

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::fputs("usage: echo_data_check <data folder>\n", stderr);
        return 2;
    }
    const std::vector<std::string> errors = echo::data_check::run_checks(std::filesystem::path(argv[1]));
    for (const std::string& e : errors) std::fprintf(stderr, "echo_data_check: %s\n", e.c_str());
    if (!errors.empty()) {
        std::fprintf(stderr, "echo_data_check: %zu error(s) in the data tables; the build stops here\n", errors.size());
        return 1;
    }
    return 0;
}
