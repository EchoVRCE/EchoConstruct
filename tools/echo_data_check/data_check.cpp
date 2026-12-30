#include "data_check.hpp"

#include <algorithm>
#include <fstream>

namespace echo::data_check {
namespace {

struct Registered {
    std::string name;
    Check       check;
};

std::vector<Registered>& registry() {
    static std::vector<Registered> checks;
    return checks;
}

}  // namespace

CheckRegistration::CheckRegistration(std::string_view name, Check check) { registry().push_back({std::string(name), check}); }

void Context::fail(const std::filesystem::path& file, int line, std::string_view what) {
    std::string where = file.generic_string();
    if (line > 0) where += ':' + std::to_string(line);
    errors.push_back(where + ": " + std::string(what));
}

std::vector<TsvRow> Context::read(const std::filesystem::path& relative) {
    std::vector<TsvRow> rows;
    std::ifstream in(data_dir / relative, std::ios::binary);
    if (!in) {
        fail(relative, 0, "cannot be read");
        return rows;
    }
    std::string text;
    int         line = 0;
    while (std::getline(in, text)) {
        ++line;
        if (!text.empty() && text.back() == '\r') text.pop_back();
        if (text.empty() || text.front() == '#') continue;
        TsvRow row{line, {}};
        std::size_t start = 0;
        for (;;) {
            const std::size_t tab = text.find('\t', start);
            row.cells.push_back(text.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<std::string> run_checks(const std::filesystem::path& data_dir) {
    std::vector<Registered> checks = registry();
    std::sort(checks.begin(), checks.end(), [](const Registered& a, const Registered& b) { return a.name < b.name; });
    Context context{data_dir, {}};
    for (const Registered& r : checks) {
        const std::size_t before = context.errors.size();
        r.check(context);
        for (std::size_t i = before; i < context.errors.size(); ++i) context.errors[i] = r.name + ": " + context.errors[i];
    }
    return context.errors;
}

}  // namespace echo::data_check
