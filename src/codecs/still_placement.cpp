#include <echo/codecs/still_placement.hpp>

#include <algorithm>
#include <array>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>

namespace echo::codecs {
namespace {

constexpr u64 kUnset = ~u64{0};

template <class T>
const T* field(PlacementFields fields, const std::optional<FieldId>& id) {
    const auto at = id ? std::ranges::find(fields, *id, [](const auto& f) { return f.first; }) : fields.end();
    return at == fields.end() ? nullptr : std::get_if<T>(&at->second.v);
}

}  // namespace

bool transform_stands_still(PlacementFields transform) {
    static const CsNameHash system = system_of_type("CTransformCRWin10");
    static const std::array ids{record_field_id(system, "staticactor"), record_field_id(system, "parentxf_nodeid"),
                                record_field_id(system, "model_nodeid"), record_field_id(system, "offset")};
    const u32*      is_static = field<u32>(transform, ids[0]);
    const Symbol64 *parent = field<Symbol64>(transform, ids[1]), *joint = field<Symbol64>(transform, ids[2]);
    const Vec3*     offset = field<Vec3>(transform, ids[3]);
    return is_static != nullptr && *is_static != 0 && parent != nullptr && static_cast<u64>(*parent) == kUnset && joint != nullptr
           && static_cast<u64>(*joint) == kUnset && offset != nullptr && offset->x == 0 && offset->y == 0 && offset->z == 0;
}

bool model_follows_object(u64 transformname, u64 actor, u64 own_transform) noexcept {
    return transformname == kUnset || transformname == actor || transformname == own_transform;
}

}  // namespace echo::codecs
