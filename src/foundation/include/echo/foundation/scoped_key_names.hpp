#pragma once
// The names behind map-scoped keys (PT-P7B): keys::map_scoped notes each local name it hashes, so a script, graph or
// other per-map resource reads as the name the level gave it in every host, after the graph that minted it is gone.
// The id is rad_hash("<map>/<local>"), so a noted row can never name the wrong id. Display only (FWR-172).

#include <optional>
#include <string>
#include <string_view>

#include <echo/foundation/primitives.hpp>

namespace echo::foundation {

// Keeps the first local name noted for `id`; a name a person may not read (an id token, an "unnamed " handle) is
// not kept. Any thread.
void note_map_scoped_name(u64 id, std::string_view local_name);

// The local name keys::map_scoped hashed into `id`, or nullopt. Any thread.
std::optional<std::string> map_scoped_name(u64 id);

// The local name exactly as hashed, id tokens included, for code that parses it (a stock copy's "stock_<id>"). Never
// shown as is. Any thread.
std::optional<std::string> map_scoped_local_name(u64 id);

}  // namespace echo::foundation
