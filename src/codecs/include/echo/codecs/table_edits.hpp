#pragma once

// What a native table-edit producer hands the persistence layer (PERF_TABLES s3.9).

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <echo/document-model/commands.hpp>

namespace echo::codecs {

// Applying `patches` to the producer's input bodies yields exactly what the legacy producer writes.
// With `fallback` set, the caller runs the legacy producer instead and `patches` is empty.
struct ProducerResult {
    std::vector<model::BodyPatch> patches;
    std::optional<std::string>    fallback;
};

// The placement facts the withdraw producer reads (s3.9.2), answered from model::DocIndex in the editor and
// by brute force in tests. "Placements" count actors, leaving ones included; rowless means no SI instance row.
struct PlacementQueries {
    std::function<std::optional<u64>(u64 nodeid)> si_model, copied_from;
    std::function<u32(u64 model)>                 si_placements, movable_placements;
    std::function<std::vector<u64>(u64 model)>    rowless_si_placements;   // nodeids
    std::function<std::size_t(u64 nodeid)>        position;
    std::function<bool(u64 model)>                is_mesh_body;
};

}  // namespace echo::codecs
