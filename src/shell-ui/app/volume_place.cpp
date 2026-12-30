// FW-VOLUMES (FEATURES_MASTER_DESIGN 2.2): place_volume_kind, move_path_point and the Add > Gameplay > Volume... row.
#include <ui/volume_kinds.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>

#include <imgui.h>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/document-model/physics_tunables.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_parts.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/gated_insert.hpp>
#include <ui/place_tools.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>
#include <ui/vis_zone_gizmos.hpp>

#include "add_catalog.hpp"
#include "commands.hpp"
#include "gizmo_overlay.hpp"
#include "object_templates.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "sound_zones_card.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

namespace vk = ui::volumes;
using vk::detail::VolumeMutant;

Status refuse(std::string code, std::string message) {
    return Status(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}
template <class T> Status status_of(const Result<T>& r) { return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end())); }

std::optional<double> param_number(std::span<const model::mode::PartArg> params, std::string_view name) {
    for (const model::mode::PartArg& p : params) {
        if (p.name != name) continue;
        std::string number;
        if (const auto text = p.literal.text_form()) number = *text;
        char* end = nullptr;
        const double v = std::strtod(number.c_str(), &end);
        if (end == number.c_str() || *end != '\0' || !std::isfinite(v)) return std::nullopt;
        return v;
    }
    return std::nullopt;
}

script::Literal literal(script::PinType type, u64 bits) {
    script::Literal l;
    l.type = type;
    l.bits = bits;
    return l;
}
script::Literal real_literal(f32 v) {
    u32 bits{};
    std::memcpy(&bits, &v, sizeof bits);
    return literal(script::PinType::Real, bits);
}

Status write_records(Shell& s, std::span<const model::FeatureOrigin> added, const std::string& label) {
    if (added.empty() || vk::detail::volume_mutant() == VolumeMutant::RecordMissing) return {};
    std::optional<persist::AuthoredCommand> step = persist::author_set_feature_origins(s.controller.document(), added, {}, label);
    if (!step) return {};
    return s.controller.submit_command(std::move(*step), label);
}

// "<nodeid 16 hex>" of a PartArg "actor:..." literal.
std::optional<ActorId> actor_by_key(const model::Document& doc, u64 nodeid) {
    for (const model::Actor& a : doc.actors)
        if (static_cast<u64>(a.nodeid) == nodeid) return a.id;
    return std::nullopt;
}

std::optional<ActorId> actor_by_nodeid(const model::Document& doc, std::string_view hex) {
    if (hex.starts_with("0x")) hex.remove_prefix(2);
    u64 nodeid{};
    const auto [end, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), nodeid, 16);
    if (ec != std::errc{} || end != hex.data() + hex.size()) return std::nullopt;
    for (const model::Actor& a : doc.actors)
        if (static_cast<u64>(a.nodeid) == nodeid) return a.id;
    return std::nullopt;
}

std::optional<ActorId> selected_one(const Shell& s) {
    const std::span<const ActorId> picked = s.controller.selection().actors();
    if (picked.size() != 1) return std::nullopt;
    return picked.front();
}

std::string free_graph_name(const script::GraphStore& store, std::string_view kind, std::span<const std::string> taken) {
    for (int n = 1;; ++n) {
        std::string name = std::string(kind) + "_" + std::to_string(n);
        if (store.get(name) == nullptr && std::ranges::find(taken, name) == taken.end()) return name;
    }
}

bool starter_has(const script::Starter& starter, std::string_view param) {
    return std::ranges::any_of(starter.params, [&](const script::StarterParam& p) { return p.name == param; });
}

// The zone's trigger row: a scratch CEventCR of `half` whose enter and exit events are the graph's own.
Result<model::ComponentInstance> zone_row(const vk::VolumeKind& kind, Vec3 half, u64 enter, u64 exit) {
    vk::VolumeKind sized = kind;
    sized.half_size = half;
    Result<model::ComponentInstance> row = vk::scratch_component(sized);
    if (!row.has_value()) return row;
    for (const auto& [leaf, event] : {std::pair{"enterevent", enter}, std::pair{"exitevent", exit}}) {
        const std::optional<FieldId> id = codecs::record_field_id(row.value().system, leaf);
        const auto held = id ? std::ranges::find_if(row.value().fields, [&](const auto& f) { return f.first == *id; }) : row.value().fields.end();
        if (held == row.value().fields.end()) return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.NO_EMITTER", "This build's trigger row has no " + std::string(leaf) + ".", {}, {}}};
        held->second.v = Symbol64{event};
    }
    return row;
}

struct ZoneMade { ActorId actor{}; std::string graph; };

// One Scripted zone: its trigger at `at`, the starter graph built through the Recorded route, stored and attached
// to the level host. Inside the caller's BatchScope.
Result<ZoneMade> place_zone(Shell& s, const vk::VolumeKind& kind, const Trs& at, Vec3 half, std::vector<script::StarterArg> args,
                            std::span<const std::string> taken, const std::string& label) {
    ui::EditorController& c = s.controller;
    std::string why;
    const script::StarterLibrary* library = ui::gamemode::mode_starter_library(&why);
    const script::NodeCatalog*    catalog = ui::script_catalog(&why);
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (library == nullptr || catalog == nullptr || store == nullptr)
        return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.SCRIPT", kind.label + " needs its script, which cannot be built here: " + why, {}, {}}};
    const script::Starter* starter = library->find(kind.starter);
    if (starter == nullptr)
        return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.STARTER.MISSING", kind.label + " needs the " + kind.starter + " starter, which data/templates/graphs/starters.tsv does not list.", {}, {}}};
    const std::optional<ActorId> host = script::level_script_owner(c.document());
    if (!host) return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.SCRIPT", script::attach_unavailable(c.document()), {}, {}}};
    const std::string map  = c.session().export_map_name();
    const std::string name = free_graph_name(*store, kind.key, taken);
    std::vector<std::pair<std::string, u64>> named;
    const auto event = [&](std::string_view suffix) -> std::optional<u64> {
        const auto key = keys::map_scoped(map, name + std::string(suffix));
        if (!key.has_value()) return std::nullopt;
        named.emplace_back(key.value().name, static_cast<u64>(key.value().hash));
        return named.back().second;
    };
    for (const script::StarterParam& p : starter->params)
        if (p.type == script::PinType::Actor && std::ranges::none_of(args, [&](const script::StarterArg& a) { return a.name == p.name; }))
            return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.PARAM.MISSING", kind.label + " needs a disc or a loose object to act on. Add a disc to the map, or select a loose object, then place the zone again.", {}, {}}};
    const std::optional<u64> enter = event("_enter"), exit = event("_exit");
    if (!enter || !exit) return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.SCRIPT", "\"" + name + "\" cannot name a script on this map.", {}, {}}};
    args.push_back({"enter", literal(script::PinType::Symbol, *enter)});
    if (starter_has(*starter, "exit")) args.push_back({"exit", literal(script::PinType::Symbol, *exit)});
    script::Edit made = ui::gamemode::gated_starter(*library, *catalog, kind.starter, ui::gamemode::request_family(c), args);
    if (!made.graph) return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.SCRIPT", kind.label + ": " + made.refusal, {}, {}}};

    if (Status added = c.add_event_volume(at, zone_row(kind, half, *enter, *exit), kind.key, label); !added.ok()) return std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end());
    const std::optional<ActorId> zone = selected_one(s);
    if (!zone) return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.PLACE", "The new " + kind.label + " was not added.", {}, {}}};
    persist::AuthoredCommand graph{
        std::make_unique<script::GraphEditCommand>(store, name, nullptr, std::make_shared<const script::AuthoredGraph>(std::move(*made.graph)), label),
        persist::JournaledCommand{std::string(ui::kGraphEditKind), {}}};
    if (Status st = c.submit_command(std::move(graph), label); !st.ok()) return std::vector<Diagnostic>(st.diagnostics().begin(), st.diagnostics().end());
    auto attach = script::ScriptAttachCommand::make(c.document(), *host, script::ScriptAttachCommand::Direction::Attach, map, name, store->get(name)->instance);
    if (!attach.has_value()) return std::vector<Diagnostic>(attach.diagnostics().begin(), attach.diagnostics().end());
    if (Status st = c.submit_command(persist::AuthoredCommand{std::move(attach.value()), persist::JournaledCommand{"script.attach", {}}}, label); !st.ok())
        return std::vector<Diagnostic>(st.diagnostics().begin(), st.diagnostics().end());
    // Export subscribes a script to its events by name, so the project keeps the names of the zone's own two.
    for (const auto& [full_name, hash] : named) {
        if (!c.session().add_project_event(full_name, hash))
            return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "VOLKIND.SCRIPT", kind.label + ": the project cannot keep the event \"" + full_name + "\": " + c.session().project_events().last_refusal(), {}, {}}};
    }
    return ZoneMade{*zone, name};
}

std::vector<script::StarterArg> push_vector(Vec3 v) {
    return {{"x", real_literal(v.x)}, {"y", real_literal(v.y)}, {"z", real_literal(v.z)}};
}

Vec3 place_at(const Shell& s, const AddPlace& place) { return place.at ? *place.at : viewport_centre_surface(s); }

bool template_ready(Shell& s, CsNameHash system) {
    refresh_stock_census(s);
    if (stock_census_state() != CensusState::Ready) return false;
    const ObjectKind* kind = requirements_for(system);
    return kind != nullptr && !kind->needs_mesh;
}

Status place_route(Shell& s, const vk::VolumeKind& kind, Vec3 point) {
    if (kind.route == "reverb_zone") return place_reverb_zone(s, point);
    if (kind.route == "culling_zone") {
        Obb box = new_vis_zone_box(s);
        box.pos = point;
        return ui::add_vis_zone(s.controller, box);
    }
    if (kind.route == "land_zone_arena" || kind.route == "land_zone_combat") {
        Trs at;
        at.pos = point;
        at.pos.y += kind.half_size.y;
        return s.controller.add_land_zone(kind.route == "land_zone_arena" ? ui::LandZone::Arena : ui::LandZone::Combat, at);
    }
    if (kind.route == "capture_point") {
        if (place_kit_by_key(s, "combat_capture_point", point)) return {};
        return refuse("VOLKIND.PLACE", "The capture point was not placed. Try another place, or add \"Capture point\" from the Library.");
    }
    return refuse("VOLKIND.DATA.ROUTE", kind.label + ": the route " + kind.route + " is not one the editor places.");
}

Status place_component(Shell& s, const vk::VolumeKind& kind, Vec3 point) {
    Trs at;
    at.pos = point;
    at.pos.y += kind.half_size.y;   // resting on the surface
    if (kind.key == "trigger") return s.controller.add_trigger_volume(at);
    // Template first: a V row copies a stock object of its kind when the stock levels have one.
    const CsNameHash system = codecs::system_of_type(kind.component);
    if (kind.evidence == ui::evidence::Evidence::Verified && template_ready(s, system)) {
        if (request_from_template(s, system, point)) return {};
        return refuse("VOLKIND.PLACE", kind.label + " could not be copied from the game's level. Try another place; if that doesn't help, save the map and open it again.");
    }
    if (kind.key == "checkpoint") return refuse("VOLKIND.NO_TEMPLATE", "No stock level this install has carries a checkpoint to copy. Use Checkpoint (new, not copied).");
    return s.controller.add_event_volume(at, vk::scratch_component(kind), kind.key, "Add " + kind.label);
}

Status place_path(Shell& s, const vk::VolumeKind& kind, std::span<const model::mode::PartArg> params, std::span<const Vec3> points,
                  const std::string& label) {
    Result<std::vector<Obb>> boxes = vk::path_zone_boxes(points, kind.half_size.y, kind.half_size.z);
    if (!boxes.has_value()) return status_of(boxes);
    const f32 speed = static_cast<f32>(param_number(params, "speed").value_or(4.0));
    ui::BatchScope batch(s.controller, label, false);
    std::vector<model::FeatureOrigin> records;
    std::vector<std::string>          taken;
    std::vector<ActorId>              zones;
    u64                               group{};
    for (u32 n = 0; n < boxes.value().size(); ++n) {
        const Obb& box = boxes.value()[n];
        const Vec3 along{points[n + 1].x - points[n].x, points[n + 1].y - points[n].y, points[n + 1].z - points[n].z};
        const f32  len = std::sqrt(along.x * along.x + along.y * along.y + along.z * along.z);
        Trs at;
        at.pos = box.pos;
        at.rot = box.rot;
        Result<ZoneMade> zone = place_zone(s, kind, at, box.half, push_vector({along.x / len * speed, along.y / len * speed, along.z / len * speed}), taken, label);
        if (!zone.has_value()) return status_of(zone);
        const model::Actor* actor = model::find_actor(s.controller.document(), zone.value().actor);
        if (actor == nullptr) return refuse("VOLKIND.PLACE", "A zone of the push path is gone.");
        if (n == 0) group = static_cast<u64>(actor->nodeid);
        records.push_back(ui::origin_volumes::volume_record(*actor, kind, zone.value().graph, group, n));
        taken.push_back(std::move(zone.value().graph));
        zones.push_back(zone.value().actor);
    }
    if (Status st = write_records(s, records, label); !st.ok()) return st;
    batch.keep_selection();
    batch.commit();
    s.controller.select(zones, ui::SelectMode::Replace);
    return {};
}

}  // namespace

Status place_volume_kind(Shell& s, std::string_view key, const AddPlace& place, std::span<const model::mode::PartArg> params,
                         std::span<const Vec3> points) {
    return place_volume_kind(s, key, place, params, points, std::nullopt);
}

Status place_volume_kind(Shell& s, std::string_view key, const AddPlace& place, std::span<const model::mode::PartArg> params,
                         std::span<const Vec3> points, std::optional<Vec3> half_size) {
    if (!s.session().is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open or make a map first.");
    const vk::VolumeKind* row = vk::volume_kind(key);
    if (row == nullptr) return refuse("VOLKIND.UNKNOWN", "\"" + std::string(key) + "\" is no volume kind; ec_read volume_kinds lists them.");
    if (!row->offered()) return refuse("VOLKIND.NOT_OFFERED", row->label + ": " + vk::not_offered_why(*row));
    vk::VolumeKind sized = *row;
    if (half_size) {
        const Vec3 h = *half_size;
        if (!(std::isfinite(h.x) && std::isfinite(h.y) && std::isfinite(h.z) && h.x > 0.f && h.y > 0.f && h.z > 0.f))
            return refuse("VOLKIND.SIZE.BAD", row->label + ": half_size takes three lengths above 0 m.");
        if (row->base == vk::Base::Route)
            return refuse("VOLKIND.SIZE.ROUTE", row->label + " is placed by its own tool at its own size; resize it after it is placed.");
        if (row->base == vk::Base::Component && row->evidence == ui::evidence::Evidence::Verified)
            return refuse("VOLKIND.SIZE.COPIED", row->label + " copies a stock object at its stock size; resize it after it is placed.");
        sized.half_size = h;
    }
    const vk::VolumeKind* kind = &sized;
    const std::string label = "Add " + kind->label;
    if (kind->base == vk::Base::Path) return place_path(s, *kind, params, points, label);

    const Vec3 point = place_at(s, place);
    std::vector<script::StarterArg> args;
    if (kind->starter == "fw_return_zone") {
        for (const char* axis : {"x", "y", "z"}) {
            const std::optional<double> v = param_number(params, axis);
            if (!v) return refuse("VOLKIND.PARAM.MISSING", kind->label + " needs the point players come back to: x, y and z.");
            args.push_back({axis, real_literal(static_cast<f32>(*v))});
        }
        const Vec3 back{static_cast<f32>(*param_number(params, "x")), static_cast<f32>(*param_number(params, "y")), static_cast<f32>(*param_number(params, "z"))};
        const Vec3 centre{point.x, point.y + kind->half_size.y, point.z};
        if (std::fabs(back.x - centre.x) <= kind->half_size.x && std::fabs(back.y - centre.y) <= kind->half_size.y && std::fabs(back.z - centre.z) <= kind->half_size.z)
            return refuse("VOLKIND.RETURN.INSIDE", "The point players come back to is inside the zone, so they would be sent back at once. Pick a point outside it.");
    } else {
        for (const model::mode::PartArg& p : params) {
            if (p.literal.starts_with("actor:")) {
                std::optional<ActorId> target;
                if (const auto text = p.literal.text_form()) target = actor_by_nodeid(s.controller.document(), text->substr(6));
                else target = actor_by_key(s.controller.document(), p.literal.key_value(0));
                if (!target) return refuse("VOLKIND.PARAM.ACTOR", kind->label + ": its '" + p.name + "' names no object on this map.");
                args.push_back({p.name, literal(script::PinType::Actor, static_cast<u32>(*target))});
            } else if (const std::optional<double> v = param_number(params, p.name)) {
                args.push_back({p.name, real_literal(static_cast<f32>(*v))});
            } else {
                return refuse("VOLKIND.PARAM.BAD", kind->label + ": its '" + p.name + "' takes a number or an object (actor:<node id>), not \"" +
                                                   ui::shown_key_text(p.literal, s.session().names(), &s.controller.document()) + "\".");
            }
        }
    }

    const bool scripted = kind->base == vk::Base::Scripted;
    const bool recorded = scripted || ui::evidence::use_record_needed(vk::gate_of(kind->key)) || vk::detail::volume_mutant() == VolumeMutant::VRowRecorded;
    ui::BatchScope batch(s.controller, label, false);
    std::string graph;
    if (scripted) {
        Trs at;
        at.pos = {point.x, point.y + kind->half_size.y, point.z};
        Result<ZoneMade> zone = place_zone(s, *kind, at, kind->half_size, std::move(args), {}, label);
        if (!zone.has_value()) return status_of(zone);
        graph = zone.value().graph;
    } else {
        Status placed = kind->base == vk::Base::Route ? place_route(s, *kind, point) : place_component(s, *kind, point);
        if (!placed.ok()) return placed;
    }
    std::vector<model::FeatureOrigin> records;
    if (recorded)
        for (const ActorId id : s.controller.selection().actors())
            if (const model::Actor* a = model::find_actor(s.controller.document(), id)) records.push_back(ui::origin_volumes::volume_record(*a, *kind, graph, 0, 0));
    if (vk::detail::volume_mutant() == VolumeMutant::TwoUndos) {
        batch.keep_selection();
        batch.commit();
        return write_records(s, records, label);
    }
    if (Status st = write_records(s, records, label); !st.ok()) return st;
    batch.keep_selection();
    batch.commit();
    return {};
}

namespace {

Shell* g_volume_shell = nullptr;
std::string g_volume_tooltip;

// What a Disc reset or an object gravity acts on: the selected object if it can move, else the map's disc.
const model::Actor* zone_target(const Shell& s) {
    const model::Document&       doc = s.controller.document();
    const std::optional<ActorId> one = selected_one(s);
    const model::Actor*          picked = one ? model::find_actor(doc, *one) : nullptr;
    if (picked != nullptr && (model::physics::has_body(*picked) || model::physics::is_disc(*picked))) return picked;
    // Not physics::is_disc: a combat map's arc grenade flies like a disc too.
    const std::vector<model::gameplay::Disc> discs = model::gameplay::read_gameplay(doc).discs;
    return discs.empty() ? nullptr : model::find_actor(doc, discs.front().actor);
}

std::vector<model::mode::PartArg> zone_targets(const Shell& s, const vk::VolumeKind& kind) {
    std::vector<model::mode::PartArg> out;
    if (kind.starter.empty()) return out;
    std::string why;
    const script::StarterLibrary* library = ui::gamemode::mode_starter_library(&why);
    const script::Starter*        starter = library != nullptr ? library->find(kind.starter) : nullptr;
    const model::Actor*           actor = zone_target(s);
    if (starter == nullptr || actor == nullptr) return out;
    const foundation::KeyText target = ui::gamemode::actor_literal(*actor);
    for (const script::StarterParam& p : starter->params)
        if (p.type == script::PinType::Actor) out.push_back({p.name, target});
    return out;
}

// The Volume... submenu: one item per row; a row not offered is greyed with its why.
void draw_volume_choices(Shell& s, const AddPlace& place) {
    for (const vk::VolumeKind& kind : vk::volume_kinds()) {
        const std::string why = vk::not_offered_why(kind);
        const std::string_view note = ui::evidence::note(kind.evidence);
        const bool picked = kit::MenuItem(ui::shown_text(kind.label.c_str()), note.empty() ? ui::UserText(nullptr) : ui::shown_text(note), false,
                                          kit::EnabledIf{why.empty(), "why.menu.volume_not_offered"});
        note_add_menu_item(vk::gate_of(kind.key));
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
            g_volume_tooltip = why.empty() ? kind.description : why;
            kit::SetTooltip(kit::format("%s", g_volume_tooltip.c_str()));
        }
        if (!picked) continue;
        if (kind.base == vk::Base::Path || kind.starter == "fw_return_zone") {
            start_volume_points(s, kind.key, place);
            continue;
        }
        const Status placed = place_volume_here(s, kind, place);
        for (const Diagnostic& d : placed.diagnostics()) log(s, log_level(d), d.message);
    }
}

const char* volume_row_unavailable(Shell&) {
    return vk::volume_kinds().empty() ? "The editor's list of zones (volume_kinds.tsv) is missing or damaged. Install the editor again." : nullptr;
}

const AddRowRegistration kVolumeRow{AddRow{"volume", "Volume...", ICON_LC_BOX, "Gameplay", "op:create", AddKind::Submenu, nullptr,
                                           &draw_volume_choices, &volume_row_unavailable, 50}};

// The offer test's map: the noted Shell's export name, only while `doc` is that Shell's document.
std::optional<std::string> noted_offer_map(const model::Document& doc) {
    if (g_volume_shell == nullptr || &g_volume_shell->controller.document() != &doc) return std::nullopt;
    return g_volume_shell->controller.session().export_map_name();
}

}  // namespace

// Every Shell is a non-const object; ViewportTool::active hands it over const, so the cast is sound.
void note_volume_shell(const Shell& s) {
    g_volume_shell = const_cast<Shell*>(&s);
    ui::origin_volumes::set_offer_map_source(&noted_offer_map);
}

Status place_volume_here(Shell& s, const vk::VolumeKind& kind, const AddPlace& place) {
    return place_volume_kind(s, kind.key, place, zone_targets(s, kind));
}

bool volume_lacks_target(const Shell& s, const vk::VolumeKind& kind) {
    if (kind.starter.empty() || zone_target(s) != nullptr) return false;
    std::string why;
    const script::StarterLibrary* library = ui::gamemode::mode_starter_library(&why);
    const script::Starter*        starter = library != nullptr ? library->find(kind.starter) : nullptr;
    return starter != nullptr && std::ranges::any_of(starter->params, [](const script::StarterParam& p) { return p.type == script::PinType::Actor; });
}

const std::string& volume_row_tooltip() { return g_volume_tooltip; }

Shell* volume_shell_for(const ui::EditorController& c) {
    return g_volume_shell != nullptr && &g_volume_shell->controller == &c ? g_volume_shell : nullptr;
}

namespace {
const bool kVolumeAgentHooks = (set_volume_agent_hooks(VolumeAgentHooks{volume_shell_for, place_volume_kind}), true);
}  // namespace

}  // namespace echo::shell
