#include "selftest_registry.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {
namespace {

struct Registered {
    std::string flag;
    SelftestRun run{};
};

struct SelftestRegistry {
    std::vector<Registered>  selftests;
    std::vector<std::string> duplicates;
};

// Function-local so registrations from other translation units never run before it exists.
SelftestRegistry& registry() {
    static SelftestRegistry instance;
    return instance;
}

}  // namespace

std::string_view SelftestArgs::mutant(std::string_view name) const {
    for (const auto& [flag, value] : mutants) {
        if (flag == name) return value;
    }
    return {};
}

SelftestRegistration::SelftestRegistration(std::string_view flag, SelftestRun run) {
    SelftestRegistry& r = registry();
    if (find_selftest(flag) != nullptr) {
        r.duplicates.emplace_back(flag);
        return;
    }
    r.selftests.push_back({std::string(flag), run});
}

SelftestRun find_selftest(std::string_view flag) {
    const std::vector<Registered>& all = registry().selftests;
    const auto it = std::ranges::find_if(all, [&](const Registered& r) { return r.flag == flag; });
    return it == all.end() ? nullptr : it->run;
}

std::vector<std::string> duplicate_selftest_flags() { return registry().duplicates; }

void tell_in_box(void* owner_window, const std::wstring& text, unsigned icon) {
    const bool selftest = std::any_of(__wargv, __wargv + __argc, [](std::wstring_view arg) {
        return arg.starts_with(L"--selftest-") || arg == L"--first-run-selftest";
    });
    if (selftest) std::cout << "message box: " << echo::path_utf8(text) << std::endl;
    else MessageBoxW(static_cast<HWND>(owner_window), text.c_str(), L"EchoConstruct", MB_OK | icon);
}

}  // namespace echo::shell
