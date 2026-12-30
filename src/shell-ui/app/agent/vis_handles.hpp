#pragma once
// The handles find, set_fields and the zone ops give visibility zones: "vz:<16 hex>" for a user zone,
// "vz:stock:<volume>" for a stock one.
#include <optional>
#include <string>
#include <string_view>

#include <echo/foundation/key_text.hpp>
#include <echo/persistence/vis_zones.hpp>

namespace echo::agent {

// The vis_zone mode field's values, in VisZoneMode order.
inline constexpr std::string_view kVisModes[] = {"baked", "rules", "all_visible"};

foundation::KeyText             vis_zone_handle(model::VisZoneId);
std::optional<model::VisZoneId> parse_zone_id(std::string_view text);

}  // namespace echo::agent
