// FROMSCRATCH K6 owns this file.
#include <echo/importers/load_list_seeds.hpp>

namespace echo::importers {

// No seeds beyond actor fields until K6: the load list is exactly what it was.
std::vector<u64> load_list_seed_values(const model::Document&) { return {}; }

}  // namespace echo::importers
