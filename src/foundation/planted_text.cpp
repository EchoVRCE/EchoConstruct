#include <echo/foundation/planted_text.hpp>

#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace echo::foundation {

namespace {

struct Planters {
    std::mutex                                   mutex;
    std::unordered_map<std::string, Planter>     by_mutant;
};

Planters& planters() {
    static Planters table;
    return table;
}

}  // namespace

void set_planter(std::string_view mutant, Planter planter) noexcept {
    Planters&             table = planters();
    const std::scoped_lock lock(table.mutex);
    table.by_mutant.insert_or_assign(std::string(mutant), planter);
}

std::string planted_text(std::string_view mutant, const PlantInput& input) {
    Planter planter = nullptr;
    {
        Planters&             table = planters();
        const std::scoped_lock lock(table.mutex);
        if (const auto it = table.by_mutant.find(std::string(mutant)); it != table.by_mutant.end()) planter = it->second;
    }
    if (planter != nullptr) return planter(input);
    std::string missing = "planter missing for " + std::string(mutant);
    std::fprintf(stderr, "%s\n", missing.c_str());
    return missing;
}

}  // namespace echo::foundation
