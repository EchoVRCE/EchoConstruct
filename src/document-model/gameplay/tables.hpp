#pragma once

// The gameplay facade's access to X3's tables: the system key and field ids by name, resolved once.

#include <optional>
#include <string_view>

#include <echo/document-model/gameplay.hpp>
#include <echo/spec-registry/registry.hpp>

namespace echo::model::gameplay::detail {

struct Table {
    CsNameHash system{};
    FieldId    field(std::string_view name) const noexcept;

    const registry::CrLayout* layout{};
};

const Table& spawn_table();
const Table& flag_base_table();
const Table& flag_table();
const Table& frisbee_table();
const Table& trigger_table();

const ComponentInstance* component(const Actor&, CsNameHash system) noexcept;
const FieldValue*        field(const ComponentInstance&, FieldId) noexcept;
std::optional<u32>       u32_of(const ComponentInstance&, FieldId) noexcept;
void                     set_u32(ComponentInstance&, FieldId, u32 value);

Spawn               read_spawn(const Actor&, const ComponentInstance& spawn);   // spawn.cpp
std::optional<Goal> read_goal(const Actor&);                                  // goal.cpp
bool                is_disc(const Actor&) noexcept;                           // disc.cpp


}  // namespace echo::model::gameplay::detail
