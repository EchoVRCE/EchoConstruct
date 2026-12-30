#pragma once
// echo_data_check (FW design 2.0 item 13): each packet registers its table checks from checks.d/fw_<pkt>.cpp, and the
// build fails when any check reports an error. The checks live in the echo_data_checks object library, so a test can
// run them over a fixture folder.
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace echo::data_check {

struct TsvRow {
    int                      line{};
    std::vector<std::string> cells;
};

struct Context {
    std::filesystem::path    data_dir;
    std::vector<std::string> errors;

    // "<file>[:<line>]: <what>", file relative to data_dir; line 0 names the whole file.
    void fail(const std::filesystem::path& file, int line, std::string_view what);
    // data_dir/relative split at tabs; blank lines and '#' lines skipped. A file that cannot be read is an error.
    std::vector<TsvRow> read(const std::filesystem::path& relative);
};

using Check = void (*)(Context&);
struct CheckRegistration {
    CheckRegistration(std::string_view name, Check);
};

// Every registered check, in name order, over data_dir. Empty: the data is consistent.
std::vector<std::string> run_checks(const std::filesystem::path& data_dir);

namespace detail {
// Must-fail mutant seam-prefab-gated-accepted (6.3): the prefab starter check is skipped.
void set_prefab_gate_skipped(bool) noexcept;
// Must-fail mutant seam-prefw-gated-accepted: a pre-FW template the gate rule gates is not reported.
void set_prefw_gate_skipped(bool) noexcept;
}  // namespace detail

}  // namespace echo::data_check
