// W6-EXPORT's one-click fixes (fix_registry.hpp), on the S0b ids EvenScale and RestoreScale.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>
#include <ui/fix_registry.hpp>
#include <ui/map_programs.hpp>
#include <ui/object_names.hpp>

namespace echo::ui {
namespace {

std::string scale_text(float v) {
    char text[32];
    std::snprintf(text, sizeof text, "%g", static_cast<double>(v));
    return text;
}

std::string actor_label(const model::Actor& actor) {
    return "'" + ui::shown_object_name(actor) + "'";
}

// A goal's score spheres and scoring box grow by its largest axis (PlacementPoses), so that is the size it plays at.
std::optional<Trs> evened(const model::Actor& actor) {
    const Vec3& s = actor.transform.scale;
    if (perf::mutant("scale-fix-noop") || (s.x == s.y && s.x == s.z)) return std::nullopt;
    const float largest = std::max({std::fabs(s.x), std::fabs(s.y), std::fabs(s.z)});
    Trs to = actor.transform;
    to.scale = {largest, largest, largest};
    return to;
}

// Shapes follow an owner exactly when its scale is the one they were captured at (place_owned_shapes).
std::optional<Trs> restored(const model::Actor& actor) {
    if (perf::mutant("scale-fix-noop") || !actor.scene_node) return std::nullopt;
    const Vec3& captured = actor.scene_node->ref_pose.scale;
    if (std::memcmp(&actor.transform.scale, &captured, sizeof(Vec3)) == 0) return std::nullopt;
    Trs to = actor.transform;
    to.scale = captured;
    return to;
}

Status rescale(EditorController& c, const PreflightFinding& f, std::optional<Trs> (*target)(const model::Actor&),
               const char* done, const char* already) {
    if (f.actors.empty()) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "UI.FIX.NO_OBJECT",
                                             "This problem names no object to fix. Select the object and try again.", f.code, {}}});
    }
    std::vector<ActorId> ids;
    std::vector<Trs>     to;
    std::string          named;
    for (const ActorId id : f.actors) {
        const model::Actor* actor = model::find_actor(c.document(), id);
        if (actor == nullptr) continue;
        const std::optional<Trs> moved = target(*actor);
        if (!moved) continue;
        ids.push_back(id);
        to.push_back(*moved);
        named += (named.empty() ? "" : ", ") + actor_label(*actor) + " to " + scale_text(moved->scale.x) + ", "
                 + scale_text(moved->scale.y) + ", " + scale_text(moved->scale.z);
    }
    if (ids.empty()) return Status(std::vector{Diagnostic{Severity::Info, f.code, already, {}, {}}});
    Status out = c.move_actors(ids, to);
    if (out.ok()) out.add(Diagnostic{Severity::Info, f.code, std::string(done) + named + ".", {}, {}});
    return out;
}

Status even_scale_fix(EditorController& c, const PreflightFinding& f) {
    return rescale(c, f, evened, "Scaled evenly at the largest axis, the size its volumes already played at: ",
                   "The object's scale is already even, so nothing changed.");
}

Status restore_scale_fix(EditorController& c, const PreflightFinding& f) {
    return rescale(c, f, restored, "Restored the imported scale, so its volume shapes follow it again: ",
                   "The object is already at its imported scale, so nothing changed.");
}

bool runs_one_of(const model::ComponentInstance& component, std::span<const u64> assets) {
    static const std::optional<FieldId> field = codecs::record_field_id(script::script_component_system().value(), "scriptasset");
    if (!field || component.system != script::script_component_system().value()) return false;
    return std::ranges::any_of(component.fields, [&](const auto& entry) {
        const auto& [id, value] = entry;
        if (id != *field) return false;
        const Symbol64* symbol = std::get_if<Symbol64>(&value.v);
        const u64*      number = std::get_if<u64>(&value.v);
        if (symbol == nullptr && number == nullptr) return false;
        return std::ranges::find(assets, symbol != nullptr ? static_cast<u64>(*symbol) : *number) != assets.end();
    });
}

Status remove_old_scripts_fix(EditorController& c, const PreflightFinding& f) {
    const std::vector<u64> old = old_script_dlls(c.document(), c.session().corpus(), c.session().quest_stage());
    std::vector<std::pair<ActorId, int>> rows;   // each object's last row first: removing one moves those behind it
    for (const model::Actor& actor : c.document().actors)
        for (std::size_t i = actor.components.size(); i-- > 0;)
            if (runs_one_of(actor.components[i], old)) rows.emplace_back(actor.id, static_cast<int>(i));
    if (rows.empty()) return Status(std::vector{Diagnostic{Severity::Info, f.code, "These scripts are no longer in the map, so nothing changed.", {}, {}}});
    BatchScope batch(c, "Remove old scripts", false);
    for (const auto& [actor, row] : rows)
        if (Status removed = c.remove_component(actor, row, "Remove old script"); !removed.ok()) return removed;
    batch.commit();
    Status out;
    out.add(Diagnostic{Severity::Info, f.code, "Removed " + std::to_string(old.size()) + (old.size() == 1 ? " script" : " scripts") + " from the map. Undo brings them back.", {}, {}});
    return out;
}

const FixHandlerRegistration kRemoveOldScripts{PreflightFix::RemoveOldScripts, remove_old_scripts_fix};
const KnownFixRegistration   kOldScripts{"SCR.OLD.DLL", PreflightFix::RemoveOldScripts, "Remove these scripts"};

// Both change what the user sees, so neither runs under "Fix all safe".
const FixHandlerRegistration kEvenScale{PreflightFix::EvenScale, even_scale_fix};
const FixHandlerRegistration kRestoreScale{PreflightFix::RestoreScale, restore_scale_fix};

const KnownFixRegistration kGoalUneven{"PRE.GOAL.UNEVEN_SCALE", PreflightFix::EvenScale, "Scale evenly"};
const KnownFixRegistration kShapesScale{"SCN.SHAPES.SCALE", PreflightFix::RestoreScale, "Restore its imported scale"};

}  // namespace
}  // namespace echo::ui
