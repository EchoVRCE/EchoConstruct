// The launch_tube kind (FW design 3.2, L5): each tube of the level as the Launch tube section shows it. set_fields
// writes through tubes::move_whole_tube and tubes::set_flight_point, the section's own write paths, so the agent is
// refused with the same codes and reasons as the GUI.
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/document-model/document.hpp>
#include <ui/controller.hpp>
#include <ui/tube_assembly.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"
#include "agent/scene_index.hpp"

namespace echo::agent {
namespace {

FieldDescriptor field(std::string label, FieldType type, std::string units, bool editable, std::string why = {}) {
    FieldDescriptor d;
    d.label = std::move(label);
    d.type = type;
    d.units = std::move(units);
    d.editable = editable;
    d.why_readonly = std::move(why);
    return d;
}

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

Json names_of(const model::Document& doc, const std::vector<ActorId>& ids) {
    Json list = Json::array();
    for (const ActorId id : ids) list.push(Json(ui::tubes::member_name(doc, id)));
    return list;
}

class LaunchTubeAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "launch_tube"; }
    std::string_view summary() const override {
        return "The level's launch tubes as Details' Launch tube section shows them: team, tube number, members and the "
               "members shared with other tubes, and the tubes-kit objects in no tube (unassigned). set_fields position or yaw moves or turns the whole tube in one undo step "
               "(gated tubes.move_whole; refused TUBES.NOT_READY while the tube scripts are being read, and TUBES.NOT_KIT_LAUNCHER "
               "on a tube whose launcher is not part of a tubes kit); flight_begin and "
               "flight_end set the launcher platform's flight path (gated tubes.flight_path). push_path is the path \"Add a push path "
               "from this exit\" lays: create {volume:\"push_path\", points} with it does the same.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor team = field("team", FieldType::Enum, {}, false, "follows the tube's name, else its side of the level");
        team.items = {"Blue", "Orange"};
        FieldDescriptor position = field("position", FieldType::Vec3, "m", true);
        position.aliases = {"pos"};
        FieldDescriptor members = field("members", FieldType::Text, {}, false, "membership is read from the tubes kits");
        FieldDescriptor shared = field("shared", FieldType::Text, {}, false, "another tube's scripts name these, so no tube move takes them");
        FieldDescriptor unassigned = field("unassigned", FieldType::Text, {}, false, "no grouping rule puts these tubes-kit objects in one tube");
        FieldDescriptor push_path = field("push_path", FieldType::Text, "m", false, "follows the exit waypoint: from it, 4 m along its facing");
        return {team,
                field("index", FieldType::Number, {}, false, "follows the tube's name, else its place on its side"),
                position,
                field("yaw", FieldType::Number, "deg", true),
                field("exit", FieldType::Text, {}, false, "the exit waypoint is an object: move it as one"),
                field("flight_begin", FieldType::Vec3, "m", true),
                field("flight_end", FieldType::Vec3, "m", true),
                members,
                shared,
                unassigned,
                push_path};
    }
    std::vector<std::string_view> written_labels() const override { return {"position", "yaw", "flight_begin", "flight_end"}; }

    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.shell->session().is_open()) return;
        const ui::tubes::Assembly& a = ui::tubes::tube_assembly(*scope.shell);
        const model::Document& doc = scope.shell->document();
        std::unordered_map<u32, const ActorRow*> seed_rows;
        for (const ui::tubes::Tube& tube : a.tubes) seed_rows.emplace(static_cast<u32>(tube.seed), nullptr);
        if (scope.snap != nullptr)
            for (const ActorRow& r : scope.snap->rows())
                if (const auto at = seed_rows.find(static_cast<u32>(r.id)); at != seed_rows.end()) at->second = &r;
        for (std::size_t i = 0; i < a.tubes.size(); ++i) {
            const ui::tubes::Tube& tube = a.tubes[i];
            if (!scope.unscoped && std::ranges::none_of(tube.members, [&](ActorId m) { return scope.has_actor(m); })) continue;
            Entity e;
            const ActorRow* row = seed_rows[static_cast<u32>(tube.seed)];
            e.id = "launch_tube:" + (row ? row->handle : ui::tubes::member_name(doc, tube.seed));
            if (const model::Actor* seed = model::find_actor(doc, tube.seed)) e.pos = seed->transform.pos;
            if (row) e.region = row->region;
            e.key = {i, static_cast<u64>(tube.seed), 0};
            if (!emit(std::move(e))) return;
        }
    }

    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        FieldRead r;
        if (scope.shell == nullptr) return r;
        const ui::tubes::Assembly& a = ui::tubes::tube_assembly(*scope.shell);
        const ui::tubes::Tube* tube = tube_of(a, e);
        if (tube == nullptr) return r;
        const model::Document& doc = scope.shell->document();
        if (d.label == "team") r.value = Json(std::string(ui::tubes::team_name(tube->team)));
        else if (d.label == "index") r.value = Json(static_cast<double>(tube->index));
        else if (d.label == "position") {
            if (const model::Actor* seed = model::find_actor(doc, tube->seed)) r.value = vec_json(seed->transform.pos);
        } else if (d.label == "yaw") r.value = num(ui::tubes::seed_yaw_deg(doc, *tube), 1);
        else if (d.label == "exit") {
            if (tube->exit) r.value = Json(ui::tubes::member_name(doc, *tube->exit));
        } else if (d.label == "flight_begin" || d.label == "flight_end") {
            if (const auto points = ui::tubes::flight_points(doc, *tube))
                r.value = vec_json(d.label == "flight_begin" ? points->first : points->second);
        } else if (d.label == "members") r.value = names_of(doc, tube->members);
        else if (d.label == "shared") r.value = names_of(doc, a.shared);
        else if (d.label == "unassigned") r.value = names_of(doc, a.unassigned);
        else if (d.label == "push_path") {
            Json points = Json::array();
            for (const Vec3 p : ui::tubes::exit_push_path_points(doc, *tube)) points.push(vec_json(p));
            if (points.size() > 0) r.value = std::move(points);
        }
        return r;
    }

    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status status;
        const auto refuse = [&status](std::string code, const std::string& message) {
            status.add(agent_error(std::move(code), "launch_tube: " + message));
            return status;
        };
        if (!fields.is_object() || fields.size() == 0) return refuse("E_ARGS", "fields holds position, yaw, flight_begin or flight_end");
        const ui::tubes::Assembly& a = ui::tubes::tube_assembly(ctx.shell);
        const ui::tubes::Tube* found = tube_of(a, e);
        if (found == nullptr) return refuse("E_TARGET_GONE", ui::shown_key_text(e.id, ctx.shell.session().names(), &ctx.shell.document()) + " is no longer a launch tube in the level");
        const ui::tubes::Tube tube = *found;   // the writes below replace the cached assembly
        const model::Document& doc = ctx.shell.document();
        const model::Actor* seed = model::find_actor(doc, tube.seed);
        if (seed == nullptr) return refuse("E_TARGET_GONE", ui::shown_key_text(e.id, ctx.shell.session().names(), &ctx.shell.document()) + " is no longer in the level");

        Vec3 offset{};
        f32  turn = 0.f;
        bool move = false;
        std::optional<Vec3> begin, end;
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        v = fields.items()[i];
            Vec3 p;
            if (label == "position" || label == "pos") {
                if (!read_vec3(v, p) || !finite(p)) return refuse("E_FIELD_TYPE", "position is [x,y,z] in metres");
                offset = {p.x - seed->transform.pos.x, p.y - seed->transform.pos.y, p.z - seed->transform.pos.z};
                move = true;
            } else if (label == "yaw") {
                if (!v.is_number() || !std::isfinite(v.as_number())) return refuse("E_FIELD_TYPE", "yaw is a number in degrees");
                turn = static_cast<f32>(v.as_number()) - ui::tubes::seed_yaw_deg(doc, tube);
                move = true;
            } else if (label == "flight_begin" || label == "flight_end") {
                if (!read_vec3(v, p) || !finite(p)) return refuse("E_FIELD_TYPE", label + " is [x,y,z] in metres");
                (label == "flight_begin" ? begin : end) = p;
            } else if (label == "team" || label == "index" || label == "exit" || label == "members" || label == "shared" ||
                       label == "unassigned" || label == "push_path") {
                return refuse("E_FIELD_READONLY", label + " is read only; position, yaw, flight_begin and flight_end are written");
            } else {
                return refuse("E_FIELD_UNKNOWN", "no field " + label + " (position, yaw, flight_begin, flight_end)");
            }
        }
        if (move) {
            Status moved = ui::tubes::move_whole_tube(ctx.shell, tube, offset, turn);
            if (!moved.ok()) return moved;
        }
        if (begin) {
            Status set = ui::tubes::set_flight_point(ctx.shell, tube, false, *begin);
            if (!set.ok()) return set;
        }
        if (end) return ui::tubes::set_flight_point(ctx.shell, tube, true, *end);
        return status;
    }

private:
    static const ui::tubes::Tube* tube_of(const ui::tubes::Assembly& a, const Entity& e) {
        for (const ui::tubes::Tube& t : a.tubes)
            if (static_cast<u64>(t.seed) == e.key[1]) return &t;
        return nullptr;
    }
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<LaunchTubeAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
