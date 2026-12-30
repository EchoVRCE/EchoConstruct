#pragma once
// When a static model stands where its object was placed. The Quest merge and the visibility build ask the same functions.
#include <span>
#include <utility>

#include <echo_contracts.hpp>

namespace echo::codecs {

using PlacementFields = std::span<const std::pair<FieldId, model::FieldValue>>;

// A CTransformCR row that ties its object to nothing: a static object without an offset, a parent transform or a joint.
bool transform_stands_still(PlacementFields transform);

// The importer names the object's own transform in a model row's `transformname`; most of the game's rows name none. Any
// other name draws the model at a transform nobody follows here. `own_transform`: the instance name of the object's row.
bool model_follows_object(u64 transformname, u64 actor, u64 own_transform) noexcept;

}  // namespace echo::codecs
