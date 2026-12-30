#pragma once
// VZ5b (VISZONES_DESIGN §8.1): what the Visibility panel and the Inspector's visibility section show, and the
// one-undo-step edits they and the visibility preflight fixes make. No ImGui.
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/assembler/vis_relations.hpp>
#include <echo/persistence/vis_zones.hpp>
#include <ui/controller.hpp>
#include <ui/vis_zone_gizmos.hpp>

namespace echo::ui {

// The planner's relations for a panel that asks every frame. Never null and never waits: a worker plans once the edits
// pause, and until then this is the last result (`pending` before the first one of a map). Main thread.
std::shared_ptr<const VisRelations> vis_relations_of(const EditorController&);
// True while vis_relations_of is behind the document: say so beside what it shows.
bool vis_relations_updating(const EditorController&);
// The relations of the document as it is now, planned here if need be: up to half a second. For one-off questions.
std::shared_ptr<const VisRelations> vis_relations_now(const EditorController&);

struct VisZoneRow {
    model::VisZoneId   id{};
    std::string        name;
    bool               stock{};
    model::VisZoneMode mode{};
    Obb                box{};
};
// The panel's zone list, in vis_zone_shapes order, with each zone's mode.
std::vector<VisZoneRow> vis_zone_rows(const model::Document&, std::span<const VisZoneShape>);

// The one wording table for the panel and the Inspector.
std::string_view vis_mode_label(model::VisZoneMode) noexcept;
std::string_view vis_mode_tooltip(model::VisZoneMode) noexcept;
std::string_view vis_sees_source_label(VisSeesSource) noexcept;     // "stock", "user", "adjacent", "default"
std::string_view vis_sees_source_tooltip(VisSeesSource) noexcept;
// The reason beside a tick, in plain words: "touching", "from the original level", "set by you", ...
std::string_view vis_sees_reason(VisSeesSource) noexcept;

struct VisSeesRow {
    model::VisZoneId to{};
    bool             sees{};
    VisSeesSource    source{};
};
// What zone `from` sees, one row per other zone in `zones`. A user override is read from the document itself, so a
// toggle shows before the relations are rebuilt; a pair the relations lack (no plan) sees by default.
std::vector<VisSeesRow> vis_sees_rows(const model::Document&, const VisRelations&, model::VisZoneId from, std::span<const VisZoneRow> zones);

enum class VisRuleChoice : u8 { Auto, Always, Zones, Mixed };
struct VisRuleView {
    VisRuleChoice                 choice{};
    std::vector<model::VisZoneId> zones;          // the tie, when every actor shares it
    std::string                   visible_from;   // plain language
};
VisRuleView vis_rule_view(const model::Document&, const VisRelations&, std::span<const ActorNameHash> actors, std::span<const VisZoneRow> zones);

// One step setting every actor's rule. Mixed is refused; Zones needs at least one zone.
Result<persist::AuthoredCommand> author_vis_rule(const model::Document&, std::span<const ActorNameHash> actors, VisRuleChoice,
                                                 std::span<const model::VisZoneId> zones);
// One step: zone `from` sees or hides zone `to`, or (nullopt) goes back to the derived value.
Result<persist::AuthoredCommand> author_vis_sees(const model::Document&, model::VisZoneId from, model::VisZoneId to, std::optional<model::VisSees>);
// One step dropping every choice about what this zone sees.
Result<persist::AuthoredCommand> author_vis_zone_reset(const model::Document&, model::VisZoneId);
// One step renaming a zone; an empty name gives a stock zone back its default name.
Result<persist::AuthoredCommand> author_vis_zone_name(const model::Document&, model::VisZoneId, std::string name);
// One step setting the mode of every zone in `ids`. Baked is refused for a user zone.
Result<persist::AuthoredCommand> author_vis_zone_mode(const model::Document&, std::span<const model::VisZoneId> ids, model::VisZoneMode,
                                                      std::string label);
// One compound step: a new zone over `area`, and every actor tied to it as well as to the zones it was tied to.
Result<persist::AuthoredCommand> author_tie_to_new_zone(const model::Document&, std::span<const ActorNameHash> actors, const Obb& area,
                                                        const persist::VisIdSource& ids = {});

}  // namespace echo::ui
