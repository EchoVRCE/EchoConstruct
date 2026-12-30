// The entity registry's adapters: one per kind of thing a level holds, each exposing what its editor shows (the
// Inspector cards, the Material panel, the light and volumetric panels, screens, colour sources, sound and
// visibility zones) as typed fields. Main thread: they read the controller.
#include <map>
#include <set>
#include <memory>
#include <ui/screen_edits.hpp>
#include <ui/object_ref.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/codecs/surface_grab.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/document-model/particle_params.hpp>
#include <echo/importers/effect_catalog.hpp>
#include <ui/particle_fork.hpp>
#include <ui/particle_parts.hpp>
#include <charconv>
#include <variant>
#include <ui/layout_preference.hpp>
#include <ui/view_fov.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/quest_overrides.hpp>
#include <echo/persistence/vis_zones.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/gamemode_parts.hpp>
#include <ui/names.hpp>
#include <ui/views.hpp>
#include <ui/material_uv.hpp>
#include <echo/codecs/tables.hpp>

#include <cstdio>
#include <ui/cosmetic_display.hpp>
#include <ui/session.hpp>
#include <ui/vis_zone_panel.hpp>
#include <echo/codecs/flat_cr_rows.hpp>
#include <echo/persistence/inherited.hpp>
#include <fstream>
#include <iterator>
#include <echo/document-model/carried.hpp>
#include <echo/foundation/planted_text.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include "agent/json_util.hpp"
#include "debug_view.hpp"
#include "agent/op_registry.hpp"
#include "agent/material_editor_jobs.hpp"
#include <ui/screen_kinds.hpp>

#include <algorithm>
#include <chrono>
#include <unordered_set>
#include <cmath>
#include <cstring>
#include <unordered_map>

#include "agent/colour_query.hpp"
#include "agent/content.hpp"
#include "agent/colour_rows.hpp"
#include "agent/entity_registry.hpp"
#include "agent/faces.hpp"
#include "agent/op_registry.hpp"
#include "agent/row_source.hpp"
#include "agent/script_graphs.hpp"
#include <ui/gated_insert.hpp>
#include "agent/vis_handles.hpp"
#include <ui/material_api.hpp>
#include <ui/material_capability.hpp>
#include <ui/material_layers.hpp>
#include <ui/stale_lighting_view.hpp>
#include <ui/map_cost_window.hpp>

#include <tuple>

namespace echo::agent {
bool g_mutant_grab_cache_ignores_edits = false;   // describe's grab cache keyed without edit_revision

namespace {

// `grab` is read per object, and building the index decodes the level's stock physics: build it once per document
// state and share it. The key is current_collision_index's. edit_revision bumps on every edit, undo and redo, so an
// actor added, removed, moved or given a new mesh rebuilds it, not only a collision edit.
std::shared_ptr<const Result<codecs::CollisionIndex>> level_collision_index(const ui::EditorController& controller) {
    using Key = std::tuple<const model::Document*, u64, u64, const void*, u64>;
    static Key                                                   built_for{};
    static std::shared_ptr<const Result<codecs::CollisionIndex>> index;
    const Key now{&controller.document(), controller.document_generation(), controller.collision_revision(),
                  controller.collision_source(), g_mutant_grab_cache_ignores_edits ? u64{0} : controller.edit_revision()};
    if (index == nullptr || now != built_for) {
        built_for = now;
        index     = std::make_shared<const Result<codecs::CollisionIndex>>(codecs::CollisionIndex::build(controller.document()));
    }
    return index;
}

std::string grab_text(const Result<codecs::CollisionIndex>& index, const model::Actor& actor) {
    if (!index.has_value()) return "unknown: the level's collision data could not be read";
    const std::optional<codecs::GrabClass> grab = codecs::actor_grab_class(index.value().of(actor));
    return grab ? std::string(codecs::grab_class_name(*grab)) : std::string("no_collision");
}

std::string stops_text(const Result<codecs::CollisionIndex>& index, const model::Actor& actor) {
    if (!index.has_value()) return "unknown: the level's collision data could not be read";
    const codecs::ActorCollision collision = index.value().of(actor);
    if (collision.source == codecs::CollisionSource::None || collision.component == nullptr) return "no_collision";
    const std::vector<codecs::BodyFilter> filters = codecs::exported_filters(collision);
    if (filters.empty()) return "nothing";
    const codecs::CollisionMatrix stops = codecs::collision_matrix(codecs::custom_collision_spec(filters.front()));
    for (const codecs::BodyFilter& f : filters)
        if (codecs::collision_matrix(codecs::custom_collision_spec(f)) != stops) return "mixed";
    std::string out;
    for (const auto& [on, name] : {std::pair{stops.blue_team, "blue_team"}, {stops.orange_team, "orange_team"}, {stops.no_team, "no_team"}, {stops.disc, "disc"}, {stops.hands_and_shots, "hands_and_shots"}})
        if (on) (out += out.empty() ? "" : ", ") += name;
    return out.empty() ? "nothing" : out;
}

}  // namespace

namespace {

namespace inspect = ui::inspect;

constexpr u32 kHistogramMipSide = 256;
// A read outside find (describe) decodes one map at a time and stops past this; find decodes in parallel under its own
// budget.
constexpr std::chrono::milliseconds kDecodeBudget{8000};

f32 srgb_to_linear(f32 c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

FieldDescriptor field(KeyText label, FieldType type, std::string units = {}, bool editable = false, std::string why = {}) {
    FieldDescriptor d;
    d.label = std::move(label), d.type = type, d.units = std::move(units), d.editable = editable, d.why_readonly = std::move(why);
    return d;
}
FieldDescriptor ranged(FieldDescriptor d, double lo, double hi) {
    d.range = std::pair<double, double>{lo, hi};
    return d;
}
FieldDescriptor enumerated(FieldDescriptor d, std::vector<std::string> items) {
    d.items = std::move(items);
    return d;
}

FieldRead value_of(Json v) {
    FieldRead r;
    r.value = std::move(v);
    return r;
}
FieldRead colour_of(const std::array<f32, 3>& linear) {
    FieldRead r;
    r.linear = linear;
    return r;
}

std::optional<u16> region_at(const EntityScope& scope, Vec3 p) {
    if (scope.snap == nullptr) return std::nullopt;
    return scope.snap->regions().primary(p);
}

// The actors in scope with their snapshot rows, in snapshot order.
template <class Fn>
void for_scoped_actors(const EntityScope& scope, Fn&& fn) {
    if (scope.snap == nullptr) return;
    for (const ActorRow& row : scope.snap->rows()) {
        if (!scope.unscoped && !scope.has_actor(row.id)) continue;
        if (!fn(row)) return;
    }
}

std::vector<ActorId> scoped_actor_ids(const EntityScope& scope) {
    std::vector<ActorId> ids;
    for_scoped_actors(scope, [&ids](const ActorRow& row) {
        ids.push_back(row.id);
        return true;
    });
    std::ranges::sort(ids);
    return ids;
}

Status refused(std::string code, const std::string& message) {
    Status s;
    s.add(agent_error(std::move(code), "set_fields: " + message, {}));
    return s;
}

// A message that holds a key: the key reaches the person by its name.
Status refused(std::string code, const OpContext& ctx, const KeyText& message) {
    return refused(std::move(code), ui::shown_key_text(message, ctx.shell.session().names(), &ctx.shell.document()));
}

template <class T>
Status refused_from(const Result<T>& r) {
    Status s;
    for (const Diagnostic& d : r.diagnostics()) s.add(d);
    return s;
}

Vec3 vec3_from(const Json& v) { return {static_cast<f32>(v[std::size_t{0}].as_number()), static_cast<f32>(v[1].as_number()), static_cast<f32>(v[2].as_number())}; }

f32 linear_to_srgb(f32 c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f; }

// The scope narrowed to the one actor `handle` names, so an actor-owned kind resolves without walking the level.
EntityScope one_actor(const EntityScope& scope, std::string_view handle) {
    EntityScope one = scope;
    one.unscoped = false;
    one.actors.clear();
    if (scope.shell != nullptr) {
        if (const std::optional<ActorId> id = actor_of_handle(scope.shell->document(), handle)) one.actors.emplace(static_cast<u32>(*id), kNoRegion);
    }
    return one;
}

Vec3 centre_of(const Aabb& b) { return {(b.lo.x + b.hi.x) * 0.5f, (b.lo.y + b.hi.y) * 0.5f, (b.lo.z + b.hi.z) * 0.5f}; }

// ---------------------------------------------------------------------------------------------------------------

}  // namespace

KeyText vis_zone_handle(model::VisZoneId id) {
    if ((id & model::kVisStockZoneBit) != 0) return KeyText("vz:stock:" + std::to_string(id & ~model::kVisStockZoneBit));
    return KeyText("vz:", HexKey(id), IdKind::Object);
}

std::optional<model::VisZoneId> parse_zone_id(std::string_view text) {
    const bool stock = text.starts_with("vz:stock:");
    if (!stock && !text.starts_with("vz:")) return std::nullopt;
    const std::string digits(text.substr(stock ? 9 : 3));
    if (digits.empty() || digits.size() > 16) return std::nullopt;
    char* end = nullptr;
    const u64 v = std::strtoull(digits.c_str(), &end, stock ? 10 : 16);
    if (end != digits.c_str() + digits.size()) return std::nullopt;
    if (stock) return v <= 0xFFFFFFFFull ? std::optional<model::VisZoneId>(model::kVisStockZoneBit | v) : std::nullopt;
    return v != 0 && (v & model::kVisStockZoneBit) == 0 ? std::optional<model::VisZoneId>(v) : std::nullopt;
}

namespace {

// "auto", "always", or the tied zone ids, comma separated.
KeyText vis_rule_text(const model::Document& doc, ActorNameHash actor) {
    for (const model::VisObjectRule& r : doc.vis_rules) {
        if (r.actor != actor) continue;
        if (r.kind == model::VisRuleKind::Always) return "always";
        KeyText out;
        for (model::VisZoneId z : r.zones) {
            if (!out.empty()) out.text(",");
            out.append(vis_zone_handle(z));
        }
        return out;
    }
    return "auto";
}

std::optional<std::pair<ui::VisRuleChoice, std::vector<model::VisZoneId>>> parse_vis_rule(std::string text) {
    std::erase(text, ' ');
    if (text == "auto") return std::pair{ui::VisRuleChoice::Auto, std::vector<model::VisZoneId>{}};
    if (text == "always") return std::pair{ui::VisRuleChoice::Always, std::vector<model::VisZoneId>{}};
    std::vector<model::VisZoneId> zones;
    std::size_t at = 0;
    while (at <= text.size()) {
        std::size_t end = text.find(',', at);
        if (end == std::string::npos) end = text.size();
        const std::optional<model::VisZoneId> id = parse_zone_id(std::string_view(text).substr(at, end - at));
        if (!id) return std::nullopt;
        zones.push_back(*id);
        at = end + 1;
    }
    return std::pair{ui::VisRuleChoice::Zones, std::move(zones)};
}

// The user's overrides from this zone; derived pairs show in the Visibility panel.
KeyText sees_text(const model::VisZoneModel& zones, model::VisZoneId from) {
    KeyText out;
    for (const model::VisSeesOverride& o : zones.sees) {
        if (o.from != from) continue;
        if (!out.empty()) out.text(",");
        out.append(vis_zone_handle(o.to)).text(o.state == model::VisSees::See ? "=see" : "=hide");
    }
    return out;
}

std::optional<Obb> zone_box(const model::Document& doc, model::VisZoneId id) {
    if ((id & model::kVisStockZoneBit) == 0) {
        for (const model::VisUserZone& z : doc.vis_zones.user)
            if (z.id == id) return z.box;
        return std::nullopt;
    }
    const u32 volume = static_cast<u32>(id & ~model::kVisStockZoneBit);
    for (const model::VisStockZoneEdit& z : doc.vis_zones.stock)
        if (z.volume == volume && z.box) return z.box;
    const std::optional<std::vector<Obb>> carried = persist::vis_carried_volumes(doc);
    if (!carried || volume >= carried->size()) return std::nullopt;
    return (*carried)[volume];
}

std::optional<Vec3> vec3_of(const Json& v) {
    if (!v.is_array() || v.size() != 3) return std::nullopt;
    return Vec3{static_cast<f32>(v[std::size_t{0}].as_number()), static_cast<f32>(v[std::size_t{1}].as_number()),
                static_cast<f32>(v[std::size_t{2}].as_number())};
}

// What an object is called and drawn from. Stock objects carry only a hash of their name, so `name` is the recovered
// one (or empty); `label` never is: the name, else its kind plus the model (or prefab) it draws, as the Hierarchy does.
struct Identity {
    std::string name, name_from;
    KeyText     model, prefab;
};

KeyText symbol_text(const ui::NameTable& names, u64 symbol, std::string_view prefix, IdKind kind) {
    if (symbol == 0) return {};
    const std::string_view known = names.lookup(symbol);
    return known.empty() ? KeyText(prefix, HexKey(symbol), kind) : KeyText(known);
}


Identity identity_of(const model::Actor& actor, const ui::NameTable& names) {
    Identity id;
    const ui::ActorLabel recovered = ui::actor_label_of(actor, names);
    switch (recovered.source) {
    case ui::LabelSource::Authored: id.name = recovered.text, id.name_from = "authored"; break;
    case ui::LabelSource::Nodeid: id.name = recovered.text, id.name_from = "stock"; break;
    case ui::LabelSource::NameSymbol: id.name = recovered.text, id.name_from = "name_symbol"; break;
    case ui::LabelSource::Minted: id.name = recovered.text, id.name_from = "kit_copy"; break;
    default: id.name_from = "generated"; break;
    }
    id.model = symbol_text(names, ui::actor_model_asset(actor), "mdl:", IdKind::Model);
    if (const model::ComponentInstance* extras = model::find_component(actor, codecs::actor_extras_system(), codecs::actor_extras_instance_name())) {
        const FieldId prefab_field = codecs::actor_extra_field(codecs::ActorExtra::PrefabId);
        for (const auto& [field_id, value] : extras->fields)
            if (const Symbol64* symbol = std::get_if<Symbol64>(&value.v); symbol != nullptr && field_id == prefab_field)
                id.prefab = symbol_text(names, static_cast<u64>(*symbol), "prefab:", IdKind::Asset);
    }
    return id;
}

const model::Actor* actor_at(const model::Document& doc, u64 row_index, ActorId id) {
    // Snapshot rows are published in document order, so the row index finds the actor without a scan.
    if (row_index < doc.actors.size() && doc.actors[row_index].id == id) return &doc.actors[row_index];
    return model::find_actor(doc, id);
}

std::string card_title(CsNameHash system);
const model::FieldValue* stored(const model::ComponentInstance& comp, std::string_view field_name);

// "mdl:<hex>", as the model field reads an unnamed model, in the "0x<hex>" form the model ops and pickers take.
Json model_choice(const Json& value) {
    if (value.is_string() && value.as_string().starts_with("mdl:")) return Json("0x" + value.as_string().substr(4));
    return value;
}

// The actor field `model` through the Inspector's own model rows: a static prop's Change model (model.swap), else the
// Model row of the card that draws the model naming the object (set_fields on that card, so its picker's choices
// and its refusals apply, whichever kind of card draws it).
Status write_actor_model(OpContext& ctx, const model::Actor& actor, const Json& value) {
    const std::string handle = handle_of(actor);
    std::vector<importers::DrawnModel> drawn = importers::drawn_models(actor);
    if (g_mutant_actor_model_skips_instance_rows)
        std::erase_if(drawn, [](const importers::DrawnModel& d) { return d.path == importers::DrawPath::InstanceModel; });
    if (drawn.empty()) return Status(std::vector<Diagnostic>{agent_error("E_FIELD_READONLY", "actor: " + handle + " draws no model, so it has none to change", {})});
    Json args = Json::object();
    args.set("id", Json(handle));
    const OpDef* op = nullptr;
    if (drawn.front().path == importers::DrawPath::StaticInstance) {
        op = find_op("model.swap");
        args.set("model", model_choice(value));
    } else {
        const u64 named = ui::actor_model_asset(actor);
        auto target = std::ranges::find_if(drawn, [&](const importers::DrawnModel& d) { return d.asset == named; });
        if (target == drawn.end()) target = drawn.begin();
        const auto same = std::count_if(actor.components.data(), target->row, [&](const model::ComponentInstance& c) { return c.system == target->row->system; });
        Json fields = Json::object();
        fields.set("Model", model_choice(value));
        args.set("component", Json(card_title(target->row->system) + (same > 0 ? " #" + std::to_string(same + 1) : std::string())));
        args.set("fields", std::move(fields));
        op = find_op("set_fields");
    }
    if (g_mutant_actor_model_not_written) return {};
    const Result<OpResult> ran = op->run(ctx, args);
    return ran.has_value() ? Status{} : Status(std::vector<Diagnostic>(ran.diagnostics().begin(), ran.diagnostics().end()));
}

class ActorAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "actor"; }
    std::string_view summary() const override { return "Every object (prop, spawn, goal, trigger...): name, kind, region, team, centre, size. Ids are what transform, duplicate, delete and set_fields take; set_fields {id, fields:{model}} changes what it draws."; }
    std::vector<FieldDescriptor> kind_fields() const override {
        const std::string moved = "move it with transform ops";
        return {field("name", FieldType::Text, {}, false, "rename ops"), field("kind", FieldType::Text, {}, false, "fixed by its template"),
                field("region", FieldType::Text, {}, false, "derived from its position"), field("team", FieldType::Text, {}, false, "derived from its tags"),
                field("pos", FieldType::Vec3, "m", false, moved), field("size", FieldType::Vec3, "m", false, moved), field("tilted", FieldType::Bool, {}, false, moved),
                field("material_slots", FieldType::Number, {}, false, "swap materials with material ops"),
                field("visibility", FieldType::Text, {}, true, {}), field("quest", FieldType::Text, {}, true, {}),
                field("label", FieldType::Text, {}, false, "what the Scene list and every object picker call it, with its kind; set_fields takes it"),
                field("name_from", FieldType::Text, {}, false, "authored, stock, name_symbol or generated"),
                field("model", FieldType::Text, {}, true, {}),
                field("prefab", FieldType::Text, {}, false, "fixed by the level"),
                field("source", FieldType::Text, {}, false, "its prefab, else its model"), shape_field(), requirements_field(), grab_field(), stops_field()};
    }
    static FieldDescriptor grab_field() {
        FieldDescriptor d = field("grab", FieldType::Text, {}, false,
                                  "grabbable, push_only, pass_through, mixed or no_collision, from the words its collision ships with; "
                                  "surface.grab sets it");
        d.computed = true;
        return d;
    }
    static FieldDescriptor stops_field() {
        FieldDescriptor d = field("stops", FieldType::Text, {}, false,
                                  "who its collision stops: any of blue_team, orange_team, no_team, disc and hands_and_shots, or nothing, mixed or no_collision; "
                                  "collision.set {stops} sets it");
        d.computed = true;
        return d;
    }
    static FieldDescriptor requirements_field() {
        FieldDescriptor d = field("requirements", FieldType::Text, {}, false, "add the lacking ones with add_component");
        d.computed = true;
        return d;
    }
    static FieldDescriptor shape_field() {
        FieldDescriptor d = field("shape", FieldType::Text, {}, false, "derived from its triangles");
        d.computed = true;
        return d;
    }
    std::vector<std::string_view> written_labels() const override { return {"visibility", "quest", "model"}; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.snap == nullptr) return;
        for (u32 i = 0; i < scope.snap->size(); ++i) {
            const ActorRow& row = scope.snap->row(i);
            if (!scope.unscoped && !scope.has_actor(row.id)) continue;
            Entity e;
            e.id = row.handle, e.pos = centre_of(row.bounds), e.region = row.region, e.key[0] = i, e.key[1] = static_cast<u32>(row.id);
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        if (scope.snap == nullptr || e.key[0] >= scope.snap->size()) return {};
        const ActorRow* row = &scope.snap->row(static_cast<u32>(e.key[0]));
        if (d.label == "name" || d.label == "label" || d.label == "name_from" || d.label == "model" || d.label == "prefab" || d.label == "source") {
            if (scope.shell == nullptr) return d.label == "name" ? value_of(row->name) : FieldRead{};
            const model::Actor* actor = actor_at(scope.shell->document(), e.key[0], row->id);
            if (actor == nullptr) return {};
            const Identity id = identity_of(*actor, scope.shell->session().names());
            if (d.label == "name") return value_of(id.name);
            if (d.label == "label") {
                return value_of(ui::object_ref_label(scope.shell->document(), *actor, scope.shell->session().names(), &scope.shell->editor_labels()));
            }
            if (d.label == "name_from") return value_of(id.name_from);
            if (d.label == "model") return value_of(id_json(id.model));
            if (d.label == "prefab") return value_of(id_json(id.prefab));
            return value_of(id_json(id.prefab.empty() ? id.model : id.prefab));
        }
        if (d.label == "shape") {
            if (scope.live == nullptr) return {};
            std::string why;
            const std::optional<PropFaces> faces = prop_faces(*scope.live, row->id, why);
            if (!faces) return value_of("no faces: it " + why);
            return value_of(shape_json(*faces));
        }
        if (d.label == "requirements") {
            if (scope.shell == nullptr || !template_services().requirements) return {};
            const model::Actor* actor = actor_at(scope.shell->document(), e.key[0], row->id);
            return actor == nullptr ? FieldRead{} : value_of(template_services().requirements(*actor));
        }
        if (d.label == "stops") {
            if (scope.shell == nullptr) return {};
            const model::Actor* actor = actor_at(scope.shell->document(), e.key[0], row->id);
            if (actor == nullptr) return {};
            return value_of(stops_text(*level_collision_index(*scope.shell), *actor));
        }
        if (d.label == "grab") {
            if (scope.shell == nullptr) return {};
            const model::Actor* actor = actor_at(scope.shell->document(), e.key[0], row->id);
            if (actor == nullptr) return {};
            return value_of(grab_text(*level_collision_index(*scope.shell), *actor));
        }
        if (d.label == "kind") return value_of(std::string(row_kind_name(*row)));
        if (d.label == "region") return value_of(scope.region_name(row->region));
        if (d.label == "team") return value_of(std::string(team_name(row->team)));
        if (d.label == "pos") return value_of(vec_json(centre_of(row->bounds)));
        if (d.label == "size") return value_of(vec_json(Vec3{row->bounds.hi.x - row->bounds.lo.x, row->bounds.hi.y - row->bounds.lo.y, row->bounds.hi.z - row->bounds.lo.z}));
        if (d.label == "tilted") return value_of(Json(row->tilted));
        if (d.label == "material_slots") return value_of(static_cast<u64>(row->mat_count));
        if (d.label == "visibility" && scope.shell != nullptr) {
            const model::Document& doc = scope.shell->document();
            const model::Actor*    actor = model::find_actor(doc, row->id);
            if (actor == nullptr) return {};
            return value_of(id_json(vis_rule_text(doc, actor->nodeid)));
        }
        if (d.label == "quest" && scope.shell != nullptr) {
            const model::Actor* actor = model::find_actor(scope.shell->document(), row->id);
            if (actor == nullptr) return {};
            return value_of(persist::quest_actor_text(scope.shell->document().quest_overrides, actor->nodeid));
        }
        return {};
    }
    // visibility: "auto", "always", or the zone ids to tie to, comma separated ("vz:<hex>", "vz:stock:<volume>").
    // quest: "auto", or comma separated "hide" (alone), "lod-1" / "lod-2", "asset:<hex>": Quest export only.
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status status;
        const model::Actor* actor = model::find_actor(ctx.shell.document(), ActorId{static_cast<u32>(e.key[1])});
        if (actor == nullptr || !fields.is_object()) {
            status.add(agent_error("E_ARGS", "actor: {id, fields:{visibility: ...}} on a live object", {}));
            return status;
        }
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            if (fields.keys()[i] == "quest") {
                const model::Document& doc = ctx.shell.document();
                const std::optional<std::vector<model::QuestActorOverride>> wanted =
                    persist::parse_quest_actor_text(fields.items()[i].as_string(), actor->nodeid);
                if (!wanted) {
                    status.add(agent_error("E_FIELD_ENUM", "actor: quest is auto, or hide alone, or lod-1 / lod-2 and asset:<hex>, comma separated", {}));
                    return status;
                }
                model::QuestOverrides next = persist::with_actor_overrides(doc.quest_overrides, actor->nodeid, *wanted);
                if (next == doc.quest_overrides) continue;
                const Status done = ctx.shell.submit_command(persist::author_set_quest_overrides(doc, std::move(next), "Set Quest override"),
                                                             "Set Quest override");
                if (!done.ok()) return done;
                continue;
            }
            if (fields.keys()[i] == "model") {
                const Status done = write_actor_model(ctx, *actor, fields.items()[i]);
                if (!done.ok()) return done;
                actor = model::find_actor(ctx.shell.document(), ActorId{static_cast<u32>(e.key[1])});
                if (actor == nullptr) return status;
                continue;
            }
            if (fields.keys()[i] != "visibility") {
                status.add(agent_error("E_FIELD_READONLY", "actor: only visibility, quest and model are written here; " + fields.keys()[i] + " has its own ops", {}));
                return status;
            }
            const std::optional<std::pair<ui::VisRuleChoice, std::vector<model::VisZoneId>>> rule = parse_vis_rule(fields.items()[i].as_string());
            if (!rule) {
                status.add(agent_error("E_FIELD_ENUM", "actor: visibility is auto, always, or zone ids such as vz:00000000000000ab,vz:stock:3", {}));
                return status;
            }
            const ActorNameHash one[] = {actor->nodeid};
            Result<persist::AuthoredCommand> cmd = ui::author_vis_rule(ctx.shell.document(), one, rule->first, rule->second);
            if (!cmd.has_value()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
            const Status done = ctx.shell.submit_command(std::move(cmd.value()), "Set visibility rule");
            if (!done.ok()) return done;
        }
        return status;
    }
};

// QO1: the project's optional Quest overrides. Per-object ones are the actor field "quest"; the rest is one entity.
class QuestAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "quest"; }
    std::string_view summary() const override {
        return "The project's Quest export settings, one entity with id \"quest\": which levels Export writes (pc_level, "
               "quest_level; one stays on), headset_level (the stock level the headset pack replaces; empty = the map's own "
               "name), texture cap (0 = none), world (project or RAD's lowspec world), keep_full_size (true: never "
               "reduce a texture to fit the headset), per-texture rows. Empty is automatic; per-object hide, separate, asset and LOD "
               "overrides are the actor field quest.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor cap = field("texture_cap", FieldType::Number, "px", true);
        cap.range = std::pair{0.0, 16384.0};
        return {field("pc_level", FieldType::Bool, {}, true), field("quest_level", FieldType::Bool, {}, true),
                field("headset_level", FieldType::Text, {}, true), cap,
                enumerated(field("world", FieldType::Enum, {}, true), {"project", "lowspec"}),
                field("keep_full_size", FieldType::Bool, {}, true), field("textures", FieldType::Text, {}, true)};
    }
    std::vector<std::string_view> written_labels() const override {
        return {"pc_level", "quest_level", "headset_level", "texture_cap", "world", "keep_full_size", "textures"};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.unscoped) return;
        Entity e;
        e.id = "quest";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope& scope, const Entity&, const FieldDescriptor& d) const override {
        if (scope.shell == nullptr) return {};
        const ui::EditorSession& session = scope.shell->session();
        if (d.label == "pc_level") return value_of(Json(session.export_targets().pc));
        if (d.label == "quest_level") return value_of(Json(session.export_targets().quest));
        if (d.label == "headset_level") return value_of(session.quest_export().headset_level.value_or(std::string()));
        const model::QuestOverrides& layer = scope.shell->document().quest_overrides;
        if (d.label == "texture_cap") return value_of(static_cast<u64>(layer.texture_max_dim.value_or(0)));
        if (d.label == "world") return value_of(std::string(layer.world == model::QuestWorld::Lowspec ? "lowspec" : "project"));
        if (d.label == "keep_full_size") return value_of(Json(layer.keep_full_size));
        if (d.label == "textures") return value_of(persist::quest_textures_text(layer));
        return {};
    }
    // textures: ';' separated "<texture>=<footprint>[@<max px>]", footprint "raw" or an ASTC block such as 6x6.
    Status write(OpContext& ctx, const Entity&, const Json& fields) const override {
        Status                       status;
        ui::EditorSession&           session = ctx.shell.session();
        persist::ExportTargets       targets = session.export_targets();
        persist::QuestExportSettings quest = session.quest_export();
        const model::Document&       doc = ctx.shell.document();
        model::QuestOverrides        next = doc.quest_overrides;
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            const std::string& key = fields.keys()[i];
            const Json&        v = fields.items()[i];
            if (key == "pc_level") {
                targets.pc = v.as_bool();
            } else if (key == "quest_level") {
                targets.quest = v.as_bool();
            } else if (key == "headset_level") {
                quest.headset_level = v.as_string();
            } else if (key == "texture_cap") {
                const u32 cap = static_cast<u32>(v.as_number());
                next.texture_max_dim = cap == 0 ? std::nullopt : std::optional<u32>(cap);
            } else if (key == "world") {
                next.world = v.as_string() == "lowspec" ? model::QuestWorld::Lowspec : model::QuestWorld::Project;
            } else if (key == "keep_full_size") {
                next.keep_full_size = v.as_bool();
            } else if (key == "textures") {
                const std::optional<std::vector<model::QuestTextureSetting>> rows = persist::parse_quest_textures_text(v.as_string());
                if (!rows) {
                    status.add(agent_error("E_ARGS", "quest: textures is \"<texture>=<footprint>[@<max px>]\" rows separated by ';', footprint raw or an ASTC block such as 6x6", {}));
                    return status;
                }
                next.textures = *rows;
            } else {
                status.add(agent_error("E_FIELD_UNKNOWN", "quest: no field " + key, {}));
                return status;
            }
        }
        if (!targets.pc && !targets.quest && !g_mutant_quest_targets_unchecked) {
            status.add(agent_error("E_ARGS", "quest: pc_level and quest_level cannot both be off; Export writes at least one level", {}));
            return status;
        }
        // Session settings, saved with the project and outside undo, as the Quest report's checkboxes write them.
        session.set_export_targets(targets);
        session.set_quest_export(std::move(quest));
        persist::normalize_quest_overrides(next);
        if (next == doc.quest_overrides) return status;
        return ctx.shell.submit_command(persist::author_set_quest_overrides(doc, std::move(next), "Set Quest overrides"), "Set Quest overrides");
    }
};

// ---------------------------------------------------------------------------------------------------------------
// Component cards, through the Inspector's own field specs (the ones set_fields checks against).

std::string card_title(CsNameHash system) {
    if (const inspect::ComponentEditor* editor = inspect::editor_for(system)) return std::string(editor->title);
    model::ComponentInstance probe;
    probe.system = system;
    return ui::component_display_name(probe);
}

std::span<const inspect::FieldSpec> card_specs(CsNameHash system) {
    if (const inspect::ComponentEditor* editor = inspect::editor_for(system)) return editor->fields;
    return inspect::auto_fields(system);
}

std::string spec_label(const inspect::FieldSpec& spec) { return std::string(spec.label.empty() ? spec.field : spec.label); }

const model::FieldValue* stored(const model::ComponentInstance& comp, std::string_view field_name) {
    const std::optional<FieldId> id = inspect::field_id(comp.system, field_name);
    if (!id) return nullptr;
    const auto it = std::ranges::find(comp.fields, *id, &std::pair<FieldId, model::FieldValue>::first);
    return it == comp.fields.end() ? nullptr : &it->second;
}

bool is_colour_widget(inspect::Widget w) {
    return w == inspect::Widget::ColourRgb || w == inspect::Widget::ColourRgba || w == inspect::Widget::ColourHdr;
}

FieldType card_field_type(const inspect::FieldSpec& spec, const model::FieldValue& v) {
    using W = inspect::Widget;
    if (spec.flag_bit != 0 || spec.widget == W::Bool) return FieldType::Bool;
    if (is_colour_widget(spec.widget)) return FieldType::Colour;
    switch (spec.widget) {
        case W::Enum: case W::Flags: return FieldType::Enum;
        case W::Float: case W::Int: case W::Slider: case W::Int64: return FieldType::Number;
        case W::Vec3: case W::Position: case W::Scale: case W::Direction: return FieldType::Vec3;
        case W::Symbol: case W::ActorRef: case W::ResourceRef: case W::Event: case W::SoundSymbol: return FieldType::Ref;
        case W::Text: case W::Rotation: case W::Vec2: case W::Vec4: return FieldType::Text;
        default: break;
    }
    return std::visit(
        [](const auto& x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Vec3>) return FieldType::Vec3;
            else if constexpr (std::is_same_v<T, Symbol64> || std::is_same_v<T, ResourceId>) return FieldType::Ref;
            else if constexpr (std::is_same_v<T, Quat> || std::is_same_v<T, std::vector<u8>>) return FieldType::Text;
            else return FieldType::Number;
        },
        v.v);
}

// Mirrors set_fields' refusals, so `editable` is exactly what set_fields accepts.
std::string card_why_readonly(const inspect::FieldSpec& spec, const model::FieldValue& v) {
    using W = inspect::Widget;
    if (!spec.disabled_reason.empty()) return std::string(spec.disabled_reason);
    if (spec.read_only || spec.widget == W::ReadOnly) return "read-only on its card";
    if (!spec.channel_fields[0].empty()) return "edited through its card's picker only";
    if (inspect::picks_from_list(spec, v)) return {};
    if (std::holds_alternative<ResourceId>(v.v)) return "edited through its card's picker only";
    if (spec.texture_role != 0) return "a texture slot: component.import_texture puts an image file in it";
    if (spec.widget == W::Symbol || spec.widget == W::ActorRef || spec.widget == W::ResourceRef || spec.widget == W::SoundSymbol) return "edited through its card's picker only";
    if (std::holds_alternative<Quat>(v.v)) return "a rotation: use transform ops";
    if (std::holds_alternative<std::vector<u8>>(v.v) && spec.widget != W::Text) return "raw bytes";
    return {};
}

std::optional<std::array<f32, 3>> card_colour(const model::ComponentInstance& comp, const inspect::FieldSpec& spec, const model::FieldValue& v) {
    std::array<f32, 3> c{};
    if (!spec.channel_fields[0].empty()) {
        const f32* r = std::get_if<f32>(&v.v);
        if (r == nullptr) return std::nullopt;
        c[0] = *r;
        for (std::size_t i = 0; i < 2; ++i) {
            const model::FieldValue* lane = stored(comp, spec.channel_fields[i]);
            const f32* value = lane ? std::get_if<f32>(&lane->v) : nullptr;
            if (value == nullptr) return std::nullopt;
            c[i + 1] = *value;
        }
    } else if (const Vec3* vec = std::get_if<Vec3>(&v.v)) {
        c = {vec->x, vec->y, vec->z};
    } else if (const u32* word = std::get_if<u32>(&v.v); word && spec.colour_packing == inspect::ColourPacking::Rgba8) {
        c = {(*word & 0xff) / 255.0f, ((*word >> 8) & 0xff) / 255.0f, ((*word >> 16) & 0xff) / 255.0f};
    } else if (const auto* bytes = std::get_if<std::vector<u8>>(&v.v); bytes && bytes->size() >= 12) {
        std::memcpy(c.data(), bytes->data(), 12);
    } else {
        return std::nullopt;
    }
    if (spec.colour_space == inspect::ColourSpace::Srgb) {
        for (f32& lane : c) lane = srgb_to_linear(lane);
    }
    return c;
}

Json card_value(const inspect::FieldSpec& spec, const model::FieldValue& v) {
    if (spec.flag_bit != 0) {
        const u32* word = std::get_if<u32>(&v.v);
        return word ? Json((*word & spec.flag_bit) != 0) : Json();
    }
    if ((spec.widget == inspect::Widget::Enum || spec.widget == inspect::Widget::Flags) && !spec.items.empty()) {
        const u64 n = std::visit([](const auto& x) -> u64 {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, u32> || std::is_same_v<T, u64>) return x;
            else if constexpr (std::is_same_v<T, i32>) return static_cast<u64>(static_cast<u32>(x));
            else return 0;
        }, v.v);
        std::string labels;
        for (const inspect::EnumItem& item : spec.items) {
            const bool on = spec.widget == inspect::Widget::Flags ? item.value != 0 && (n & item.value) == item.value : n == item.value;
            if (on) labels += (labels.empty() ? "" : "|") + std::string(item.label);
        }
        return labels.empty() ? Json(n) : Json(labels);
    }
    return std::visit(
        [&spec](const auto& x) -> Json {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Vec3>) return vec_json(x, 4);
            else if constexpr (std::is_same_v<T, Symbol64>) return id_json(HexKey(static_cast<u64>(x)));
            else if constexpr (std::is_same_v<T, ResourceId>) return "res:" + std::to_string(static_cast<u32>(x));
            else if constexpr (std::is_same_v<T, Quat>) {
                char text[96];
                std::snprintf(text, sizeof text, "quat %.4f,%.4f,%.4f,%.4f", x.x, x.y, x.z, x.w);
                return std::string(text);
            } else if constexpr (std::is_same_v<T, std::vector<u8>>) {
                std::string s;
                for (const u8 b : x) {
                    if (b == 0) break;
                    if (b < 32 || b > 126) return std::to_string(x.size()) + " bytes";
                    s += static_cast<char>(b);
                }
                return s;
            } else if constexpr (std::is_same_v<T, f32>) return num(x, 4);
            else if constexpr (std::is_same_v<T, u64>) return spec.widget == inspect::Widget::Int64 ? Json(x) : id_json(HexKey(x));
            else return Json(static_cast<double>(x));
        },
        v.v);
}

class ComponentAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "component"; }
    std::vector<std::string_view> written_labels() const override { return {"*"}; }   // set_fields' card path
    std::string_view summary() const override {
        return "Every card in Details on every object (lights, emitters, audio, gameplay...), one entity per (object, card): id is the object, sub the card title, "
               "fields are the card's fields in its units. set_fields takes {id, component: sub, fields}.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("card", FieldType::Text, {}, false, "add_component adds a card"), field("object", FieldType::Ref, {}, false, "the owning object")};
    }
    bool fields_vary() const override { return true; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const model::Document& doc = scope.shell->document();
        for_scoped_actors(scope, [&](const ActorRow& row) {
            const model::Actor* actor = model::find_actor(doc, row.id);
            if (actor == nullptr) return true;
            for (std::size_t i = 0; i < actor->components.size(); ++i) {
                Entity e;
                // A second card of the same type is "<title> #2", so every card has its own id + sub.
                const std::size_t same = static_cast<std::size_t>(std::count_if(actor->components.begin(), actor->components.begin() + static_cast<std::ptrdiff_t>(i),
                                                                                [&](const model::ComponentInstance& c) { return c.system == actor->components[i].system; }));
                e.id = row.handle, e.sub = card_title(actor->components[i].system) + (same > 0 ? " #" + std::to_string(same + 1) : std::string());
                e.pos = centre_of(row.bounds), e.region = row.region;
                e.key[0] = static_cast<u32>(row.id), e.key[1] = i;
                if (!emit(std::move(e))) return false;
            }
            return true;
        });
    }
    std::vector<FieldDescriptor> fields(const EntityScope& scope, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        const model::ComponentInstance* comp = component_of(scope, e);
        if (comp == nullptr) return out;
        for (const inspect::FieldSpec& spec : card_specs(comp->system)) {
            if (spec.widget == inspect::Widget::Hidden) continue;
            const model::FieldValue* v = stored(*comp, spec.field);
            if (v == nullptr) continue;
            std::string label = spec_label(spec);
            if (std::ranges::any_of(out, [&label](const FieldDescriptor& d) { return d.label == label; })) continue;
            FieldDescriptor d = field(std::move(label), card_field_type(spec, *v), std::string(spec.unit));
            if (d.type == FieldType::Colour) d.units = spec.colour_space == inspect::ColourSpace::Srgb ? "srgb" : "linear";
            d.why_readonly = card_why_readonly(spec, *v);
            d.editable     = d.why_readonly.empty();
            if (spec.min < spec.max) d.range = std::pair<double, double>{spec.min, spec.max};
            for (const inspect::EnumItem& item : spec.items) d.items.emplace_back(item.label);
            out.push_back(std::move(d));
        }
        return out;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        if (d.label == "card") return value_of(id_json(e.sub));
        if (d.label == "object") return value_of(id_json(e.id));
        const model::ComponentInstance* comp = component_of(scope, e);
        if (comp == nullptr) return {};
        for (const inspect::FieldSpec& spec : card_specs(comp->system)) {
            if (spec.widget == inspect::Widget::Hidden || spec_label(spec) != d.label) continue;
            const model::FieldValue* v = stored(*comp, spec.field);
            if (v == nullptr) return {};
            if (d.type == FieldType::Colour) {
                if (const auto c = card_colour(*comp, spec, *v)) return colour_of(*c);
                return {};
            }
            return value_of(card_value(spec, *v));
        }
        return {};
    }

private:
    static const model::ComponentInstance* component_of(const EntityScope& scope, const Entity& e) {
        if (scope.shell == nullptr) return nullptr;
        const model::Actor* actor = model::find_actor(scope.shell->document(), ActorId{static_cast<u32>(e.key[0])});
        return actor && e.key[1] < actor->components.size() ? &actor->components[e.key[1]] : nullptr;
    }
};

// ---------------------------------------------------------------------------------------------------------------

std::string_view light_kind_name(LightKind k) { return k == LightKind::Spot ? "spot" : k == LightKind::Directional ? "directional" : "point"; }
std::string_view light_use_name(model::LightUse u) {
    return u == model::LightUse::RuntimeOnly ? "runtime" : u == model::LightUse::BakedOnly ? "baked" : "both";
}

class LightAdapter final : public EntityAdapter {
    bool bake_helpers_;

public:
    explicit LightAdapter(bool bake_helpers) : bake_helpers_(bake_helpers) {}
    std::string_view kind() const override { return bake_helpers_ ? "bake_light" : "light"; }
    std::string_view summary() const override {
        return bake_helpers_ ? "The extra lights that came with the level's light values and only help finish the lighting; the game never has them. Fields and handles as kind light."
                             : "Every scene light but the bake_light ones (its handle is what light.set takes): colour (linear), intensity, range, cone, shadows, fog/shaft flags, use, world position."; }
    std::vector<FieldDescriptor> kind_fields() const override {
        std::vector<FieldDescriptor> f{field("name", FieldType::Text, {}, false, "light names are fixed"),
                                       enumerated(field("kind", FieldType::Enum, {}, false, "fixed per light"), {"point", "spot", "directional"}),
                                       enumerated(field("use", FieldType::Enum, {}, false, "the Light panel's bake output"), {"runtime", "baked", "both"}),
                                       field("pos", FieldType::Vec3, "m", false, "move it with transform ops"), field("colour", FieldType::Colour, "linear", true)};
        for (const auto& [n, units] : {std::pair{"intensity", ""}, std::pair{"range", "m"}, std::pair{"fade_range", "m"}, std::pair{"spot_falloff", ""},
                                       std::pair{"offset_start", "m"}, std::pair{"atten_exponent", ""}}) {
            f.push_back(field(n, FieldType::Number, units, true));
        }
        for (const char* n : {"cone_outer_deg", "cone_inner_deg"}) f.push_back(ranged(field(n, FieldType::Number, "deg", true), 0, 180));
        f.push_back(ranged(field("light_mask", FieldType::Number, {}, true), 0, 4294967295.0));
        for (const char* n : {"baked_shadow", "live_shadow", "sun", "volumetric_fog", "light_shaft"}) f.push_back(field(n, FieldType::Bool, {}, true));
        return f;
    }
    std::vector<std::string_view> written_labels() const override {
        return {"colour", "intensity", "range", "fade_range", "spot_falloff", "offset_start", "atten_exponent", "cone_outer_deg", "cone_inner_deg",
                "light_mask", "baked_shadow", "live_shadow", "sun", "volumetric_fog", "light_shaft"};
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        const model::Document& doc = ctx.shell.document();
        if (e.key[0] >= doc.lights.size()) return refused("E_TARGET_GONE", ctx, KeyText(e.id).text(" is gone"));
        const model::SceneLight& light = doc.lights[e.key[0]];
        model::LightFields       f     = model::read_fields(light);
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& n = fields.keys()[i];
            const Json&        v = fields.items()[i];
            const auto set = [&v](auto& slot) { slot = static_cast<std::remove_reference_t<decltype(slot)>>(v.as_number()); };
            if (n == "colour") {
                const Vec3 c = vec3_from(v);
                f.colour_linear = Rgb{c.x, c.y, c.z};
            }
            else if (n == "intensity") set(f.intensity);
            else if (n == "range") set(f.range);
            else if (n == "fade_range") set(f.fade_range);
            else if (n == "spot_falloff") set(f.spot_falloff);
            else if (n == "offset_start") set(f.offset_start);
            else if (n == "atten_exponent") set(f.atten_exponent);
            else if (n == "cone_outer_deg") set(f.cone_outer_deg);
            else if (n == "cone_inner_deg") set(f.cone_inner_deg);
            else if (n == "light_mask") set(f.light_mask);
            else if (n == "baked_shadow") f.baked_shadow = v.as_bool();
            else if (n == "live_shadow") f.live_shadow = v.as_bool();
            else if (n == "sun") f.sun = v.as_bool();
            else if (n == "volumetric_fog") f.volumetric_fog = v.as_bool();
            else if (n == "light_shaft") f.light_shaft = v.as_bool();
        }
        // Never coalesces with an Inspector drag or another op's edit: one History step per op.
        ctx.shell.end_light_edit();
        const Status s = ctx.shell.set_light_fields(light.id, f);
        ctx.shell.end_light_edit();
        return s;
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const model::Document& doc = scope.shell->document();
        const ui::BakeHelpers  helpers(scope.shell->session().derived_light_tags());
        for (std::size_t i = 0; i < doc.lights.size(); ++i) {
            const model::SceneLight& light = doc.lights[i];
            if (helpers.contains(light) != bake_helpers_) continue;
            const Result<Trs>      pose = model::light_world_pose(doc, light);
            const Vec3               pos  = pose.has_value() ? pose.value().pos : light.pose.pos;
            if (!scope.unscoped && !scope.has_point(pos)) continue;
            Entity e;
            e.id = light_handle(light.id), e.pos = pos, e.region = region_at(scope, pos), e.key[0] = i;
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const model::Document& doc = scope.shell->document();
        if (e.key[0] >= doc.lights.size()) return {};
        const model::SceneLight& light = doc.lights[e.key[0]];
        const model::LightFields f     = model::read_fields(light);
        const KeyText&           n     = d.label;
        if (n == "colour") return colour_of({f.colour_linear.r, f.colour_linear.g, f.colour_linear.b});
        if (n == "name") return value_of(light.name);
        if (n == "kind") return value_of(std::string(light_kind_name(f.kind)));
        if (n == "use") return value_of(std::string(light_use_name(model::use_of(light))));
        if (n == "pos") return value_of(vec_json(*e.pos));
        if (n == "light_mask") return value_of(static_cast<u64>(f.light_mask));
        const std::pair<std::string_view, double> numbers[] = {{"intensity", f.intensity}, {"range", f.range}, {"fade_range", f.fade_range},
                                                            {"cone_outer_deg", f.cone_outer_deg}, {"cone_inner_deg", f.cone_inner_deg},
                                                            {"spot_falloff", f.spot_falloff}, {"offset_start", f.offset_start}, {"atten_exponent", f.atten_exponent}};
        for (const auto& [name, value] : numbers) {
            if (n == name) return value_of(num(value, 4));
        }
        const std::pair<std::string_view, bool> flags[] = {{"baked_shadow", f.baked_shadow}, {"live_shadow", f.live_shadow}, {"sun", f.sun},
                                                           {"volumetric_fog", f.volumetric_fog}, {"light_shaft", f.light_shaft}};
        for (const auto& [name, value] : flags) {
            if (n == name) return value_of(Json(value));
        }
        return {};
    }
};

class VolumetricAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "volumetric"; }
    std::string_view summary() const override { return "The level's volumetric light rows (air glow, vol:<row>): colour (linear), intensity, position and cone offsets."; }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("colour", FieldType::Colour, "linear", true), field("intensity", FieldType::Number, {}, true), field("pos", FieldType::Vec3, "m", true),
                field("far_offset", FieldType::Number, "m", true), field("near_offset", FieldType::Number, "m", true), field("radius_offset", FieldType::Number, "m", true)};
    }
    std::vector<std::string_view> written_labels() const override { return {"colour", "intensity", "pos", "far_offset", "near_offset", "radius_offset"}; }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        const std::span<const codecs::VolumetricLight> rows = ctx.shell.volumetric_lights();
        if (e.key[0] >= rows.size()) return refused("E_TARGET_GONE", ctx, KeyText(e.id).text(" is gone"));
        codecs::VolumetricLight v = rows[e.key[0]];
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& n = fields.keys()[i];
            const Json&        j = fields.items()[i];
            if (n == "colour") v.colour = vec3_from(j);
            else if (n == "intensity") v.intensity = static_cast<f32>(j.as_number());
            else if (n == "far_offset") v.far_offset = static_cast<f32>(j.as_number());
            else if (n == "near_offset") v.near_offset = static_cast<f32>(j.as_number());
            else if (n == "radius_offset") v.radius_offset = static_cast<f32>(j.as_number());
        }
        // Moving a row moves its cone with it, as the viewport gizmo does.
        if (fields["pos"].is_array()) {
            Trs from, to;
            from.pos = v.position, to.pos = vec3_from(fields["pos"]);
            v = codecs::volume_moved(v, from, to);
        }
        return ctx.shell.set_volumetric_light(static_cast<u32>(e.key[0]), v, "Set volumetric light");
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const std::span<const codecs::VolumetricLight> rows = scope.shell->volumetric_lights();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (!scope.unscoped && !scope.has_point(rows[i].position)) continue;
            Entity e;
            e.id = "vol:" + std::to_string(i), e.pos = rows[i].position, e.region = region_at(scope, rows[i].position), e.key[0] = i;
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const std::span<const codecs::VolumetricLight> rows = scope.shell->volumetric_lights();
        if (e.key[0] >= rows.size()) return {};
        const codecs::VolumetricLight& v = rows[e.key[0]];
        if (d.label == "colour") return colour_of({v.colour.x, v.colour.y, v.colour.z});
        if (d.label == "intensity") return value_of(num(v.intensity, 4));
        if (d.label == "pos") return value_of(vec_json(v.position));
        if (d.label == "far_offset") return value_of(num(v.far_offset, 3));
        if (d.label == "near_offset") return value_of(num(v.near_offset, 3));
        if (d.label == "radius_offset") return value_of(num(v.radius_offset, 3));
        return {};
    }
};

// ---------------------------------------------------------------------------------------------------------------
// Materials and their texture slots: the Material panel of the props in scope, read once per walk.

class PanelCache {
public:
    const std::vector<ui::EditorController::PanelMaterial>& refresh(const EntityScope& scope) const {
        materials_ = scope.shell->panel_materials(scoped_actor_ids(scope));
        return materials_;
    }
    const ui::EditorController::PanelMaterial* at(u64 i) const { return i < materials_.size() ? &materials_[i] : nullptr; }

private:
    mutable std::vector<ui::EditorController::PanelMaterial> materials_;
};

KeyText property_label(const codecs::PropertyInfo& p) { return p.label.empty() ? KeyText({}, HexKey(static_cast<u64>(p.name)), IdKind::Field) : KeyText(p.label); }

// The layer stack's one name per handle (MATERIALS_DESIGN 5.10), the same for game and library materials. Empty: an
// Advanced handle, which keeps its panel label.
std::string layer_name(const ui::EditedSocket& socket, std::string_view label) {
    static constexpr std::pair<std::string_view, std::string_view> kNames[] = {
        {"colour", "base.colour"},         {"bump", "normal.strength"},       {"metal", "surface.metal"},
        {"roughness", "surface.roughness"}, {"glow_colour", "glow.colour"},   {"glow_strength", "glow.strength"},
        {"cutoff", "alpha.cutoff"},         {"see_through", "alpha.opacity"}};
    for (const auto& [id, name] : kNames) {
        if (socket.name() == id) return std::string(name);
    }
    return label == "Colour strength" ? "base.strength" : std::string();
}

std::string map_layer_name(codecs::InputRole role) {
    switch (role) {
        case codecs::InputRole::Albedo: return "base.map";
        case codecs::InputRole::Normal: return "normal.map";
        case codecs::InputRole::Surface: return "surface.map";
        case codecs::InputRole::Emissive: return "glow.map";
        case codecs::InputRole::Opacity: return "alpha.map";
        case codecs::InputRole::Unknown: break;
    }
    return {};
}

constexpr std::pair<ui::MaterialPass, std::string_view> kPassNames[] = {
    {ui::MaterialPass::Opaque, "opaque"}, {ui::MaterialPass::Cutout, "cutout"}, {ui::MaterialPass::Translucent, "see_through"},
    {ui::MaterialPass::Glass, "glass"},   {ui::MaterialPass::Additive, "additive"}};

std::string pass_name(ui::MaterialPass pass) {
    for (const auto& [p, name] : kPassNames) {
        if (p == pass) return std::string(name);
    }
    return "other";
}

std::string_view origin_name(ui::MaterialOrigin origin) {
    switch (origin) {
        case ui::MaterialOrigin::Custom: return "custom";
        case ui::MaterialOrigin::Imported: return "imported";
        case ui::MaterialOrigin::Converted: return "converted";
    }
    return "custom";
}

struct NamedHandle {
    KeyText              label;
    std::vector<KeyText> aliases;
};

using LabelSet = std::unordered_set<KeyText, foundation::KeyTextHash, foundation::KeyTextEqual>;

// A name not yet taken, with the old " (<id>)" suffix for a repeat; `alias` joins only while it names nothing else.
NamedHandle unique_name(KeyText name, const KeyText& panel, const KeyText& id, LabelSet& used) {
    if (name.empty() || used.contains(name)) name = panel;
    if (used.contains(name)) name.text(" (").append(id).text(")");
    used.insert(name);
    NamedHandle out{name, {}};
    for (const KeyText* alias : {&panel, &id}) {
        if (alias->empty() || *alias == name || used.contains(*alias)) continue;
        used.insert(*alias);
        out.aliases.push_back(*alias);
    }
    return out;
}

LabelSet labels_of(const std::vector<FieldDescriptor>& fields) {
    LabelSet used;
    for (const FieldDescriptor& d : fields) used.insert(d.label);
    return used;
}

// Per property of a game material, its field name: the layer name, the panel label as its alias.
std::vector<NamedHandle> stock_names(const ui::EditorController::PanelMaterial& m, LabelSet used) {
    std::vector<NamedHandle> out;
    out.reserve(m.properties.size());
    for (const codecs::PropertyInfo& p : m.properties) {
        const KeyText panel = property_label(p);
        const KeyText handle({}, HexKey(static_cast<u64>(p.name)), IdKind::Field);
        NamedHandle   named = unique_name(layer_name(ui::socket_id_of(p.label, p.name), p.label), panel, handle, used);
        std::erase(named.aliases, handle);   // a handle's hex never was a field name
        out.push_back(std::move(named));
    }
    return out;
}

// A library (Document) material as one walk read it: its summary, graph and each socket's field name.
struct LibraryMaterial {
    ui::MaterialSummary              summary;
    std::optional<ui::MaterialGraph> graph;
    std::string                      why;       // the graph did not build
    std::vector<NamedHandle>         names;     // per socket of `graph`
    std::vector<model::EditedSocket> user_edited;
    std::optional<std::size_t>       panel;     // its row in the walk's panel materials: drawn by props in scope
};

std::vector<NamedHandle> library_names(const ui::MaterialGraph& g, LabelSet used) {
    std::vector<NamedHandle> out;
    out.reserve(g.sockets.size());
    for (const ui::Socket& s : g.sockets) {
        const std::string name = s.kind == ui::SocketKind::Texture ? map_layer_name(s.role) : layer_name(s.id, s.label);
        const std::string id = ui::saved_text(s.id);
        out.push_back(unique_name(name, s.label.empty() ? id : s.label, id, used));
    }
    return out;
}

template <class Label>
std::optional<std::size_t> socket_named(const std::vector<NamedHandle>& names, const Label& label) {
    const auto at = std::ranges::find(names, label, &NamedHandle::label);
    return at == names.end() ? std::nullopt : std::optional<std::size_t>(static_cast<std::size_t>(at - names.begin()));
}

// One socket write from a field value in the descriptor's units ("reset" restores the base's value or map).
Result<ui::SocketWrite> library_socket_write(const ui::Socket& s, const std::string& label, const Json& v) {
    ui::SocketWrite w{s.id, std::nullopt, std::nullopt};
    if (s.kind == ui::SocketKind::Texture || (v.is_string() && v.as_string() == "reset")) {
        if (!v.is_string()) return Result<ui::SocketWrite>(std::vector<Diagnostic>{agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes \"tex:<id>\", \"map:<hex>\", \"default\" or \"reset\"", {})});
        if (v.as_string() != "reset") w.texture = v.as_string();
        return w;
    }
    std::array<f32, 4> value = s.value;
    if (s.kind == ui::SocketKind::Colour) {
        const Vec3 c = vec3_from(v);
        value[0] = c.x, value[1] = c.y, value[2] = c.z;
    } else if (v.is_number() || v.is_bool()) {
        value[0] = v.is_bool() ? (v.as_bool() ? 1.0f : 0.0f) : static_cast<f32>(v.as_number());
    } else if (v.is_array() && v.size() >= 1 && v.size() <= 4) {
        for (std::size_t k = 0; k < v.size(); ++k) value[k] = static_cast<f32>(v[k].as_number());
    } else {
        return Result<ui::SocketWrite>(std::vector<Diagnostic>{agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes a number or 1 to 4 numbers", {})});
    }
    w.value = value;
    return w;
}

// A project material's tiling, as the Material Editor's Tiling section sets it: uv.<field> is the linked tiling,
// uv.<group prefix>.<field> one Shader group's absolute value, uv.<group prefix>.linked whether that group follows
// the linked tiling (writing true is "Follow the linked tiling again").
f32* uv_slot(ui::UvTransform& t, std::string_view name) {
    if (name == "tile_u") return &t.tile_u;
    if (name == "tile_v") return &t.tile_v;
    if (name == "offset_u") return &t.offset_u;
    if (name == "offset_v") return &t.offset_v;
    if (name == "rotation") return &t.rotation_deg;
    if (name == "scroll") return &t.scroll;
    return nullptr;
}

void add_uv_fields(const ui::EditorController& c, ResourceId material, std::vector<FieldDescriptor>& out) {
    const ui::UvPlan plan = ui::material_uv_plan(c, material);
    if (plan.channel == ui::UvChannel::None) return;
    std::vector<std::string_view> names = {"tile_u", "tile_v", "offset_u", "offset_v"};
    if (plan.rotation) names.push_back("rotation");
    if (plan.scroll) names.push_back("scroll");
    const auto number = [&out](std::string label, std::string_view name) {
        FieldDescriptor d = field(std::move(label), FieldType::Number, name == "rotation" ? "deg" : "", true);
        if (name.starts_with("tile")) d.range = std::pair<double, double>{ui::kMinTile, ui::kMaxTile};
        out.push_back(std::move(d));
    };
    for (std::string_view n : names) number("uv." + std::string(n), n);
    if (plan.channel != ui::UvChannel::Shader) return;
    for (const ui::UvGroupValue& g : ui::material_uv(c, material).groups) {
        for (std::string_view n : names) number("uv." + g.prefix + "." + std::string(n), n);
        out.push_back(field("uv." + g.prefix + ".linked", FieldType::Bool, {}, true));
    }
}

FieldRead read_uv(const ui::EditorController& c, ResourceId material, std::string_view label) {
    const std::string_view rest = label.substr(3);
    const std::size_t dot = rest.rfind('.');
    ui::MaterialUv uv = ui::material_uv(c, material);
    if (dot == std::string_view::npos) {
        const f32* v = uv_slot(uv.linked, rest);
        return v != nullptr ? value_of(num(*v, 4)) : FieldRead{};
    }
    const auto group = std::ranges::find(uv.groups, rest.substr(0, dot), &ui::UvGroupValue::prefix);
    if (group == uv.groups.end()) return {};
    if (rest.substr(dot + 1) == "linked") return value_of(Json(!group->overridden));
    const f32* v = uv_slot(group->value, rest.substr(dot + 1));
    return v != nullptr ? value_of(num(*v, 4)) : FieldRead{};
}

struct UvGroupWrite {
    std::string     prefix;
    ui::UvTransform value;
    bool            set{}, follow{};
};
struct UvWrite {
    std::optional<ui::UvTransform> linked;
    std::vector<UvGroupWrite>      groups;
    bool empty() const { return !linked && groups.empty(); }
};

// Every uv.* field of `fields`, checked before anything is written.
Status uv_write_of(const ui::EditorController& c, ResourceId material, const Json& fields, UvWrite& out) {
    std::optional<ui::MaterialUv> uv;
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& label = fields.keys()[i];
        if (!label.starts_with("uv.")) continue;
        if (!uv) uv = ui::material_uv(c, material);
        const Json&            v = fields.items()[i];
        const std::string_view rest = std::string_view(label).substr(3);
        const std::size_t      dot = rest.rfind('.');
        const std::string_view name = dot == std::string_view::npos ? rest : rest.substr(dot + 1);
        ui::UvTransform*       target = nullptr;
        if (dot == std::string_view::npos) {
            if (!out.linked) out.linked = uv->linked;
            target = &*out.linked;
        } else {
            const std::string_view prefix = rest.substr(0, dot);
            const auto group = std::ranges::find(uv->groups, prefix, &ui::UvGroupValue::prefix);
            if (group == uv->groups.end()) return refused("MAT.SOCKET.UNKNOWN", label + " is not a tiling group of this material (describe lists them)");
            auto at = std::ranges::find(out.groups, prefix, &UvGroupWrite::prefix);
            if (at == out.groups.end()) at = out.groups.insert(out.groups.end(), UvGroupWrite{group->prefix, group->value});
            if (name == "linked") {
                if (!v.is_bool() || !v.as_bool())
                    return refused("E_FIELD_TYPE", label + " takes true (follow the linked tiling again); set one of the group's values to override it");
                at->follow = true;
            } else {
                at->set = true;
                target = &at->value;
            }
            if (at->follow && at->set) return refused("E_FIELD_TYPE", label + ": one write cannot both set the group and make it follow the linked tiling");
            if (target == nullptr) continue;
        }
        f32* slot = uv_slot(*target, name);
        if (slot == nullptr) return refused("MAT.SOCKET.UNKNOWN", label + " is not a tiling handle (tile_u, tile_v, offset_u, offset_v, rotation, scroll)");
        if (!v.is_number()) return refused("E_FIELD_TYPE", label + " takes a number");
        *slot = static_cast<f32>(v.as_number());
    }
    return {};
}

Status apply_uv(ui::EditorController& c, ResourceId material, const UvWrite& w) {
    if (w.linked) {
        if (const Status s = ui::set_material_uv(c, material, *w.linked); !s.ok()) return s;
    }
    for (const UvGroupWrite& g : w.groups) {
        const Status s = g.follow ? ui::reset_material_uv_group(c, material, g.prefix) : ui::set_material_uv_group(c, material, g.prefix, g.value);
        if (!s.ok()) return s;
    }
    return {};
}

class MaterialAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "material"; }
    std::string_view summary() const override {
        return "The project's library (every custom, imported and converted material) plus the game materials the props in scope draw "
               "(mat:<hex>). One name per handle: base.colour, base.strength, base.map, normal.map, normal.strength, surface.metal, "
               "surface.roughness, surface.map, glow.colour, glow.strength, glow.map, alpha.pass, alpha.cutoff, alpha.opacity, alpha.map; "
               "the panel's labels (\"Metal\", \"Roughness\") are aliases. Colours linear.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        const std::string computed = "read from the material";
        return {field("name", FieldType::Text, {}, false, "the name Details > Look shows"),
                enumerated(field("origin", FieldType::Enum, {}, false, computed), {"game", "custom", "imported", "converted"}),
                field("drawable", FieldType::Bool, {}, false, "every layer in use draws in the game"),
                field("findings", FieldType::Text, {}, false, "the layers in use the game does not draw, and why"),
                field("users", FieldType::Number, {}, false, "props drawing it"), field("users_in_where", FieldType::Number, {}, false, "props in scope drawing it"),
                field("shared_outside", FieldType::Bool, {}, false, "an edit with scope everywhere reaches props outside the where"),
                field("dynamic", FieldType::Bool, {}, false, "drawn by moving or scripted props"), field("locked", FieldType::Text, {}, false, "why nothing here can change")};
    }
    bool fields_vary() const override { return true; }
    std::vector<std::string_view> written_labels() const override { return {"*"}; }

    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        if (e.key[1] == kLibrary) {
            const LibraryMaterial* m = library_.at(e.key[0]);
            if (m == nullptr) return refused("E_TARGET_GONE", ctx, KeyText(e.id).text(" is gone"));
            const ui::EditorController::PanelMaterial* drawn = m->panel ? panel_.at(*m->panel) : nullptr;
            // only_selected on a project material other props also draw: the panel's make-unique gesture, as before.
            if (fields["$scope"].as_string() == "only_selected" && drawn != nullptr && drawn->users > drawn->selected_users) return write_stock(ctx, *drawn, fields);
            return write_library(ctx, *m, fields);
        }
        const ui::EditorController::PanelMaterial* found = panel_.at(e.key[0]);
        if (found == nullptr) return refused("E_TARGET_GONE", ctx, KeyText(e.id).text(" is gone"));
        return write_stock(ctx, *found, fields);
    }

    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const auto& panel = panel_.refresh(scope);
        const std::vector<LibraryMaterial>& library = library_.refresh(*scope.shell, panel, scope.unscoped, library_taken());
        std::unordered_set<u64> listed;
        for (std::size_t i = 0; i < library.size(); ++i) {
            listed.insert(library[i].summary.key);
            Entity e;
            e.id = KeyText("mat:", HexKey(library[i].summary.key), IdKind::Material), e.key[0] = i, e.key[1] = kLibrary;
            if (!emit(std::move(e))) return;
        }
        for (std::size_t i = 0; i < panel.size(); ++i) {
            if (listed.contains(panel[i].ref.stock)) continue;
            Entity e;
            e.id = material_handle(panel[i].ref), e.key[0] = i, e.key[1] = kStock;
            if (!panel[i].locked.empty()) e.unreachable = "MAT.LOCKED", e.why = panel[i].locked;
            if (!emit(std::move(e))) return;
        }
    }

    std::vector<FieldDescriptor> fields(const EntityScope& scope, const Entity& e) const override {
        if (e.key[1] == kLibrary) {
            const LibraryMaterial* m = library_.at(e.key[0]);
            std::vector<FieldDescriptor> out = fields_of(m);
            if (m != nullptr && scope.shell != nullptr && !g_mutant_fields_drop_uv) add_uv_fields(*scope.shell, m->summary.id, out);
            return out;
        }
        std::vector<FieldDescriptor> out = kind_fields();
        const ui::EditorController::PanelMaterial* m = panel_.at(e.key[0]);
        if (m == nullptr) return out;
        const std::vector<NamedHandle> names = stock_names(*m, labels_of(out));
        for (std::size_t i = 0; i < m->properties.size(); ++i) {
            const codecs::PropertyInfo& p = m->properties[i];
            const bool colour = p.control == codecs::PropertyControl::Colour || p.control == codecs::PropertyControl::ColourGuess;
            FieldDescriptor d = field(names[i].label, colour ? FieldType::Colour : p.count == 1 ? FieldType::Number : FieldType::Text, colour ? "linear" : "");
            d.aliases = names[i].aliases;
            d.why_readonly = !m->locked.empty() ? "MAT.LOCKED: " + m->locked
                             : !p.read_only_reason.empty() ? "MAT.PARAM.READ_ONLY: " + p.read_only_reason
                             : p.control == codecs::PropertyControl::ReadOnly ? "MAT.PARAM.READ_ONLY" : "";
            d.editable = d.why_readonly.empty();
            if (!colour && p.min < p.max) d.range = std::pair<double, double>{p.min, p.max};
            out.push_back(std::move(d));
        }
        return out;
    }

    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        if (e.key[1] == kLibrary) {
            const LibraryMaterial* m = library_.at(e.key[0]);
            return m == nullptr ? FieldRead{} : read_library(*scope.shell, *m, d);
        }
        const ui::EditorController::PanelMaterial* m = panel_.at(e.key[0]);
        if (m == nullptr) return {};
        if (d.label == "name") return value_of(g_mutant_material_name_raw ? foundation::planted_text("material_name_raw", {.value = m->ref.stock}) : m->name);
        if (d.label == "origin") return value_of(std::string("game"));
        if (d.label == "drawable") return value_of(Json(true));
        if (d.label == "findings") return value_of(std::string());
        if (const std::optional<FieldRead> shared = read_drawn(m, d)) return *shared;
        const std::vector<NamedHandle> names = stock_names(*m, labels_of(kind_fields()));
        for (std::size_t i = 0; i < m->properties.size(); ++i) {
            if (names[i].label != d.label) continue;
            const codecs::PropertyInfo& p = m->properties[i];
            if (d.type == FieldType::Colour) return colour_of({p.value[0], p.value[1], p.value[2]});
            if (p.count == 1) return value_of(num(p.value[0], 4));
            std::string text;
            for (u8 k = 0; k < p.count && k < 4; ++k) text += (k ? "," : "") + std::to_string(p.value[k]);
            return value_of(text);
        }
        return {};
    }

private:
    static constexpr u64 kStock = 0, kLibrary = 1;

    class LibraryCache {
    public:
        const std::vector<LibraryMaterial>& refresh(const ui::EditorController& c, const std::vector<ui::EditorController::PanelMaterial>& panel,
                                                    bool unscoped, const LabelSet& taken) const {
            materials_.clear();
            for (ui::MaterialSummary& s : ui::project_materials(c)) {
                LibraryMaterial m;
                const auto drawn = std::ranges::find_if(panel, [&s](const ui::EditorController::PanelMaterial& p) { return p.ref.stock == s.key; });
                if (drawn != panel.end()) m.panel = static_cast<std::size_t>(drawn - panel.begin());
                if (!unscoped && !m.panel) continue;   // a where keeps the materials its props draw
                Result<ui::MaterialGraph> graph = ui::material_graph(c, s.id);
                if (graph.has_value()) {
                    m.names = library_names(graph.value(), taken);
                    m.graph = std::move(graph.value());
                } else {
                    m.why = graph.diagnostics().empty() ? std::string("its graph did not build") : graph.diagnostics().front().message;
                }
                const model::Resource* r = model::find_resource(c.document(), s.id);
                if (const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr) m.user_edited = body->user_edited;
                m.summary = std::move(s);
                materials_.push_back(std::move(m));
            }
            return materials_;
        }
        const LibraryMaterial* at(u64 i) const { return i < materials_.size() ? &materials_[i] : nullptr; }

    private:
        mutable std::vector<LibraryMaterial> materials_;
    };

    static std::vector<FieldDescriptor> library_fields() {
        std::vector<std::string> passes;
        for (const auto& [p, name] : kPassNames) passes.emplace_back(name);
        FieldDescriptor effective = field("surface.roughness_effective", FieldType::Number, {}, false, "Roughness x the surface map's mean; set surface.roughness");
        effective.computed = true;
        return {field("name", FieldType::Text, {}, true), field("base", FieldType::Ref, {}, true),
                enumerated(field("alpha.pass", FieldType::Enum, {}, true), std::move(passes)),
                field("user_edited", FieldType::Text, {}, false, "the sockets edited here that a re-import keeps"), std::move(effective)};
    }

    LabelSet library_taken() const { return labels_of(fields_of(nullptr)); }

    std::vector<FieldDescriptor> fields_of(const LibraryMaterial* m) const {
        std::vector<FieldDescriptor> out = kind_fields();
        std::erase_if(out, [](const FieldDescriptor& d) { return d.label == "name"; });   // the library's own name is editable
        for (FieldDescriptor& d : library_fields()) out.push_back(std::move(d));
        if (m == nullptr || !m->graph) return out;
        const ui::MaterialGraph& g = *m->graph;
        for (std::size_t i = 0; i < g.sockets.size(); ++i) {
            const ui::Socket& s = g.sockets[i];
            const FieldType type = s.kind == ui::SocketKind::Colour ? FieldType::Colour
                                   : s.kind == ui::SocketKind::Flag ? FieldType::Bool
                                   : s.kind == ui::SocketKind::Scalar && s.count <= 1 ? FieldType::Number : FieldType::Text;
            FieldDescriptor d = field(m->names[i].label, type, type == FieldType::Colour ? "linear" : "");
            d.aliases = m->names[i].aliases;
            d.editable = s.enabled;
            if (!s.enabled) d.why_readonly = "MAT.LAYER.UNDRAWN: " + s.why;
            if (type == FieldType::Number && s.min < s.max) d.range = std::pair<double, double>{s.min, s.max};
            out.push_back(std::move(d));
        }
        return out;
    }

    // users_in_where, shared_outside, dynamic, locked: from the panel row of the props in scope.
    static std::optional<FieldRead> read_drawn(const ui::EditorController::PanelMaterial* m, const FieldDescriptor& d) {
        if (d.label == "users_in_where") return value_of(static_cast<u64>(m ? m->selected_users : 0));
        if (d.label == "shared_outside") return value_of(Json(m != nullptr && m->users > m->selected_users));
        if (d.label == "dynamic") return value_of(Json(m != nullptr && m->dynamic));
        if (d.label == "locked") return value_of(m ? m->locked : std::string());
        if (d.label == "users" && m != nullptr) return value_of(static_cast<u64>(m->users));
        return std::nullopt;
    }

    FieldRead read_library(const ui::EditorController& c, const LibraryMaterial& m, const FieldDescriptor& d) const {
        const ui::MaterialSummary& s = m.summary;
        if (d.label == "origin") return value_of(std::string(origin_name(s.origin)));
        if (d.label == "name") return value_of(s.label);
        if (d.label == "base") return value_of(id_json(HexKey(s.base), "mat:"));
        if (d.label == "alpha.pass") return value_of(pass_name(s.pass));
        if (d.label == "users") return value_of(static_cast<u64>(s.users));
        if (d.label.starts_with("uv.")) {
            if (const std::optional<std::string_view> uv = d.label.text_form()) return read_uv(c, s.id, *uv);
            return {};   // a keyed label names a socket, never a uv field
        }
        if (d.label == "user_edited") {
            std::string text;
            for (const model::EditedSocket& id : m.user_edited) text += (text.empty() ? "" : ",") + ui::saved_text(id);
            return value_of(text);
        }
        if (d.label == "drawable" || d.label == "findings") {
            std::string findings = m.why;
            if (m.graph) {
                for (const ui::Layer& layer : ui::material_layers(*m.graph)) {
                    if (layer.in_use && !layer.drawable) findings += (findings.empty() ? "" : "; ") + layer.label + ": " + layer.why;
                }
            }
            return d.label == "drawable" ? value_of(Json(findings.empty())) : value_of(findings);
        }
        if (const std::optional<FieldRead> shared = read_drawn(m.panel ? panel_.at(*m.panel) : nullptr, d)) return *shared;
        if (!m.graph) return {};
        if (d.label == "surface.roughness_effective") {
            const ui::EffectiveValue v = ui::effective_roughness(c, *m.graph);
            return v.known ? value_of(num(v.effective, 4)) : FieldRead{};
        }
        const std::optional<std::size_t> at = socket_named(m.names, d.label);
        if (!at) return {};
        const ui::Socket& sock = m.graph->sockets[*at];
        if (sock.kind == ui::SocketKind::Texture) return sock.bound ? value_of(ui::map_text(sock.bound)) : FieldRead{};
        if (d.type == FieldType::Colour) return colour_of({sock.value[0], sock.value[1], sock.value[2]});
        if (d.type == FieldType::Bool) return value_of(Json(sock.value[0] != 0.0f));
        if (d.type == FieldType::Number) return value_of(num(sock.value[0], 4));
        std::string text;
        for (u8 k = 0; k < sock.count && k < 4; ++k) text += (k ? "," : "") + std::to_string(sock.value[k]);
        return value_of(text);
    }

    // base and alpha.pass rebase first, then every socket goes in one set_material: all or nothing.
    Status write_library(OpContext& ctx, const LibraryMaterial& m, const Json& fields) const {
        const ResourceId id = m.summary.id;
        if (const Json& base = fields["base"]; !base.is_null()) {
            std::string_view text = base.as_string();
            u64 key{};
            const bool parsed = text.starts_with("mat:") && std::from_chars(text.data() + 4, text.data() + text.size(), key, 16).ptr == text.data() + text.size();
            if (!parsed) return refused("E_FIELD_TYPE", "base is a game material id (mat:<hex>)");
            const ui::MaterialPass pass = fields["alpha.pass"].is_string() ? pass_of_name(fields["alpha.pass"].as_string()).value_or(m.summary.pass) : m.summary.pass;
            if (const Status s = ui::rebase_material_to(ctx.shell, id, key, pass); !s.ok() && !g_mutant_fields_partial_write) return s;
        } else if (const Json& pass = fields["alpha.pass"]; pass.is_string()) {
            const std::optional<ui::MaterialPass> to = pass_of_name(pass.as_string());
            if (!to) return refused("E_FIELD_ENUM", "alpha.pass is opaque, cutout, see_through, glass or additive");
            if (*to != m.summary.pass) {
                if (const Status s = ui::rebase_material(ctx.shell, id, *to); !s.ok() && !g_mutant_fields_partial_write) return s;
            }
        }
        if (const Json& name = fields["name"]; name.is_string()) {
            if (name.as_string().empty()) return refused("E_FIELD_TYPE", "name is a non-empty string");
            if (const Status s = ui::rename_material(ctx.shell, id, name.as_string()); !s.ok()) return s;
        }
        // A rebase changes the sockets: name them on the graph as it is now.
        const Result<ui::MaterialGraph> graph = ui::material_graph(ctx.shell, id);
        if (!graph.has_value()) return refused_from(graph);
        const std::vector<NamedHandle> names = library_names(graph.value(), library_taken());
        std::vector<ui::SocketWrite> writes;
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            if (label.starts_with('$') || label.starts_with("uv.") || label == "base" || label == "alpha.pass" || label == "name") continue;
            const std::optional<std::size_t> at = socket_named(names, label);
            if (!at) return refused("MAT.SOCKET.UNKNOWN", label + " is not a handle of this material after its rebase");
            Result<ui::SocketWrite> w = library_socket_write(graph.value().sockets[*at], label, fields.items()[i]);
            if (!w.ok()) return refused_from(w);
            writes.push_back(std::move(w.value()));
        }
        UvWrite uv;
        if (const Status s = g_mutant_fields_drop_uv ? Status{} : uv_write_of(ctx.shell, id, fields, uv); !s.ok()) return s;
        if (uv.empty()) {
            if (writes.empty()) return {};
            if (g_mutant_fields_partial_write) {
                for (const ui::SocketWrite& w : writes) (void)ui::set_material(ctx.shell, id, std::span<const ui::SocketWrite>(&w, 1));
                return {};
            }
            return ui::set_material(ctx.shell, id, writes);
        }
        // Sockets and tiling in one undo step, all or nothing. A material gesture would not do: a write of several
        // sockets opens its own scope, which ends the gesture and splits the step.
        std::optional<ui::BatchScope> batch;
        if (!ctx.shell.session().agent_group_open()) batch.emplace(ctx.shell, "Edit material", false);
        Status written = writes.empty() ? Status{} : ui::set_material(ctx.shell, id, writes);
        if (written.ok()) {
            if (Status tiled = apply_uv(ctx.shell, id, uv); !tiled.ok()) written = std::move(tiled);
        }
        if (written.ok() && batch) batch->commit();
        return written;
    }

    static std::optional<ui::MaterialPass> pass_of_name(std::string_view name) {
        for (const auto& [p, n] : kPassNames) {
            if (n == name) return p;
        }
        return std::nullopt;
    }

    // `$scope` "only_selected": the selected props drawing it get their own copy (a new material key whose edit body
    // names this one as its base) and every param goes to it; later params find the copy through that base, as the
    // Material panel's gesture does. One undo entry with the make unique.
    Status write_stock(OpContext& ctx, const ui::EditorController::PanelMaterial& found, const Json& fields) const {
        const ui::EditorController::PanelMaterial m = found;
        const std::vector<NamedHandle> names = stock_names(m, labels_of(kind_fields()));
        const codecs::EditScope scope = fields["$scope"].as_string() == "only_selected" && !g_mutant_only_selected_everywhere ? codecs::EditScope::OnlySelected
                                                                                                                         : codecs::EditScope::Everywhere;
        const codecs::MaterialRef ref = m.ref;
        ctx.shell.end_material_edit();
        ctx.shell.begin_material_edit();
        const auto write_params = [&](codecs::EditScope to) {
            Status s;
            for (std::size_t i = 0; i < fields.keys().size() && s.ok(); ++i) {
                const std::string& label = fields.keys()[i];
                const Json&        v     = fields.items()[i];
                if (label.starts_with('$')) continue;
                const auto named = std::ranges::find(names, label, &NamedHandle::label);
                if (named == names.end()) {
                    s = refused("E_FIELD_UNKNOWN", label + " is not a param of the game material these props draw; edit it everywhere, or copy it with material.create");
                    break;
                }
                const codecs::PropertyInfo& p = m.properties[static_cast<std::size_t>(named - names.begin())];
                std::array<f32, 4> value = p.value;
                const bool colour = p.control == codecs::PropertyControl::Colour || p.control == codecs::PropertyControl::ColourGuess;
                if (colour) {
                    const Vec3 c = vec3_from(v);
                    value[0] = c.x, value[1] = c.y, value[2] = c.z;
                } else if (v.is_number()) {
                    value[0] = static_cast<f32>(v.as_number());
                } else if (v.is_array()) {
                    for (std::size_t k = 0; k < v.size() && k < 4; ++k) value[k] = static_cast<f32>(v[k].as_number());
                } else {
                    std::size_t k = 0;
                    bool        numbers = true;
                    for (std::string_view rest = v.as_string(); !rest.empty() && k < 4 && numbers; ++k) {
                        const std::size_t comma = rest.find(',');
                        const std::string lane(rest.substr(0, comma));
                        char*             end = nullptr;
                        value[k] = std::strtof(lane.c_str(), &end);
                        numbers  = end != lane.c_str();
                        rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
                    }
                    if (!numbers) {
                        s = refused("E_FIELD_TYPE", label + " takes numbers separated by commas");
                        break;
                    }
                }
                s = ctx.shell.set_material_param(ref, to, p.name, value);
            }
            return s;
        };
        Status s = write_params(scope);
        // Everywhere also reaches the props an earlier only_selected edit moved onto copies of this material.
        if (s.ok() && scope == codecs::EditScope::Everywhere) {
            if (const std::vector<ActorId> copied = ctx.shell.props_drawing_copies_of(ref.stock); !copied.empty()) {
                ctx.shell.select(copied, ui::SelectMode::Replace);
                s = write_params(codecs::EditScope::OnlySelected);
            }
        }
        ctx.shell.end_material_edit();
        return s;
    }

    PanelCache   panel_;
    LibraryCache library_;
};

// Histograms by the base's sha256 (content: valid across levels and edits), else by the texture key. Null: the map
// did not decode.
// Keyed by the measured pixels' content hash (row 39/H5), so two maps never share a histogram.
// A histogram by its texture and that texture's pixels hash; the hash is empty for a map slot_pixels does not read.
// The flag: whether the map's alpha hides texels (alpha_hides_texels); one texture can be albedo in one material and
// emissive in another.
using PixelsKey = std::tuple<u64, model::Sha256, bool>;
std::map<PixelsKey, std::shared_ptr<const HueHistogram>>& histogram_cache() {
    static std::map<PixelsKey, std::shared_ptr<const HueHistogram>> cache;
    return cache;
}

// decode_mip returns linear light for sRGB formats; a linear-format map is read as display values, as authored.
std::shared_ptr<const HueHistogram> histogram_from(const Result<importers::DecodedMip>& mip, bool alpha_is_coverage) {
    return mip.has_value() ? std::make_shared<const HueHistogram>(histogram_of(mip.value(), true, alpha_is_coverage)) : nullptr;
}

constexpr std::string_view kRoleNames[] = {"unknown", "albedo", "normal", "surface", "emissive", "opacity"};

class TextureSlotAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "texture_slot"; }
    std::string_view summary() const override {
        return "Every texture input of every material in scope (id mat:<hex>, sub the input symbol): role, base texture, and the computed pixel colour "
               "(pixels: decoded only when filtered or asked for; pixels.coverage is the share of texels passing this find's colour filter).";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        const std::string why = "pixels are edited by exporting, editing and reimporting the map (texture.export/import)";
        FieldDescriptor pixels = field("pixels", FieldType::Colour, "linear", false, why);
        FieldDescriptor coverage = ranged(field("pixels.coverage", FieldType::Number, "share of texels", false, why), 0, 1);
        FieldDescriptor mean = ranged(field("pixels.mean_hue", FieldType::Number, "deg", false, why), 0, 360);
        pixels.computed = coverage.computed = mean.computed = true;
        std::vector<std::string> roles(std::begin(kRoleNames), std::end(kRoleNames));
        const std::string by_tint = "texture.tint sets the slot's colour";
        return {enumerated(field("role", FieldType::Enum, {}, false, "fixed by the shader"), roles), field("overridable", FieldType::Bool, {}, false, "fixed by the shader"),
                field("base", FieldType::Ref, {}, false, "texture.import replaces it"), field("tinted", FieldType::Bool, {}, false, "texture.tint"),
                enumerated(field("tint.mode", FieldType::Enum, {}, false, by_tint), {"none", "multiply", "recolour", "hue_shift"}),
                field("tint.colour", FieldType::Colour, "linear", false, by_tint),
                ranged(field("tint.hue_from_lo", FieldType::Number, "deg", false, by_tint), 0, 360),
                ranged(field("tint.hue_from_hi", FieldType::Number, "deg", false, by_tint), 0, 360),
                ranged(field("tint.hue_to", FieldType::Number, "deg", false, by_tint), 0, 360),
                ranged(field("tint.sat_scale", FieldType::Number, {}, false, by_tint), 0, 4),
                ranged(field("tint.feather", FieldType::Number, "deg", false, by_tint), 0, 180),
                std::move(pixels), std::move(coverage), std::move(mean)};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const auto& materials = cache_.refresh(scope);
        bases_.clear();
        queued_.clear();
        decode_deadline_ = std::chrono::steady_clock::now() + kDecodeBudget;
        for (std::size_t m = 0; m < materials.size(); ++m) {
            for (std::size_t i = 0; i < materials[m].inputs.size(); ++i) {
                const codecs::ShaderInputInfo& in = materials[m].inputs[i];
                Entity e;
                e.id = material_handle(materials[m].ref), e.sub = KeyText({}, HexKey(static_cast<u64>(in.name)), IdKind::Field), e.key[0] = m, e.key[1] = i, e.key[2] = bases_.size();
                // Pixels change by replacing the map (texture.import), which needs a slot a binding can override.
                if (!materials[m].locked.empty()) e.unreachable = "MAT.LOCKED", e.why = materials[m].locked;
                else if (!in.overridable) e.unreachable = "TEX.SLOT.FIXED", e.why = "the shader gives this input no override binding, so its map cannot be replaced";
                bases_.push_back({in.element_default, PixelsKey{in.element_default, {}, true}});
                if (!emit(std::move(e))) return;
            }
        }
    }
    // Only albedo and emissive maps hold colours; normal, surface, opacity and unclassified inputs carry no pixel fields.
    // An untinted slot has no tint colour: an unread colour field would leave every colour filter undecided.
    std::vector<FieldDescriptor> fields(const EntityScope&, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        const ui::EditorController::PanelMaterial* m = cache_.at(e.key[0]);
        const bool known_input = m && e.key[1] < m->inputs.size();
        const bool colour_map = known_input && (m->inputs[e.key[1]].role == codecs::InputRole::Albedo || m->inputs[e.key[1]].role == codecs::InputRole::Emissive);
        const bool tinted = known_input && std::ranges::any_of(m->tints, [&](const model::TextureTint& t) { return t.input == m->inputs[e.key[1]].name; });
        if (!colour_map) std::erase_if(out, [](const FieldDescriptor& d) { return d.computed; });
        if (!tinted) std::erase_if(out, [](const FieldDescriptor& d) { return d.label == "tint.colour"; });
        return out;
    }
    bool queues_pixels() const override { return true; }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const ui::EditorController::PanelMaterial* m = cache_.at(e.key[0]);
        if (m == nullptr || e.key[1] >= m->inputs.size() || e.key[2] >= bases_.size()) return {};
        const codecs::ShaderInputInfo& in = m->inputs[e.key[1]];
        const Base& base = bases_[e.key[2]];
        if (d.label == "role") return value_of(std::string(kRoleNames[std::min<std::size_t>(static_cast<std::size_t>(in.role), std::size(kRoleNames) - 1)]));
        if (d.label == "overridable") return value_of(Json(in.overridable));
        if (d.label == "base") return value_of(base.texture ? id_json(texture_handle(base.texture)) : Json());
        if (d.label == "tinted") return value_of(Json(std::ranges::any_of(m->tints, [&in](const model::TextureTint& t) { return t.input == in.name; })));
        if (d.label.starts_with("tint.")) {
            const auto tint = std::ranges::find(m->tints, in.name, &model::TextureTint::input);
            if (d.label == "tint.mode") {
                return value_of(Json(tint == m->tints.end()                          ? "none"
                                     : tint->mode == model::TintMode::Recolour       ? "recolour"
                                     : tint->mode == model::TintMode::HueShift       ? "hue_shift"
                                                                                     : "multiply"));
            }
            if (tint == m->tints.end()) return {};
            if (d.label == "tint.colour") return colour_of({tint->tint.r, tint->tint.g, tint->tint.b});
            if (tint->mode != model::TintMode::HueShift) return {};
            const model::HueShift& h = tint->hue;
            const f32 v = d.label == "tint.hue_from_lo" ? h.from_lo : d.label == "tint.hue_from_hi" ? h.from_hi : d.label == "tint.hue_to" ? h.to
                        : d.label == "tint.sat_scale"   ? h.sat_scale : h.feather;
            return value_of(num(v, 2));
        }
        if (!d.label.starts_with("pixels")) return {};
        const Base& pixel_base = resolved_base(scope, *m, in, e.key[2]);
        if (pixel_base.texture == 0) return {};
        FieldRead r;
        auto& cache = histogram_cache();
        if (const auto it = cache.find(pixel_base.cache_key); it != cache.end()) {
            r.pixels = it->second;
        } else if (scope.queue_pixels) {
            if (queued_keys_.insert(pixel_base.cache_key).second) queued_.push_back({pixel_base.texture, pixel_base.cache_key});
            return {};
        } else if (std::chrono::steady_clock::now() < decode_deadline_) {
            r.pixels = cache.emplace(pixel_base.cache_key, histogram_from(scope.shell->decode_texture_mip(pixel_base.texture, kHistogramMipSide), std::get<2>(pixel_base.cache_key))).first->second;
        }
        if (!r.pixels || r.pixels->texels == 0) return {};
        if (d.label == "pixels.coverage") r.value = num(r.pixels->coverage(scope.coverage_colour), 3);
        if (d.label == "pixels.mean_hue") {
            const ColourFilter any{0.0f, 360.0f, scope.coverage_colour.min_sat, scope.coverage_colour.min_val};
            r.value = r.pixels->coverage(any) > 0 ? num(r.pixels->mean_passing(any).hue, 1) : Json();
        }
        return r;
    }

    PixelProgress decode_queued(const EntityScope& scope, std::chrono::steady_clock::time_point deadline) const override {
        PixelProgress progress;
        progress.queued = queued_.size();
        if (scope.shell == nullptr || queued_.empty()) return progress;
        std::vector<u64> textures;
        for (const Base& b : queued_) textures.push_back(b.texture);
        std::vector<std::shared_ptr<const HueHistogram>> made(textures.size());
        std::vector<char> ran(textures.size());
        scope.shell->decode_texture_mips(textures, kHistogramMipSide, deadline, [&](std::size_t i, Result<importers::DecodedMip> mip) {
            made[i] = histogram_from(mip, std::get<2>(queued_[i].cache_key));
            ran[i] = 1;
        });
        auto& cache = histogram_cache();
        for (std::size_t i = 0; i < textures.size(); ++i) {
            if (!ran[i]) {
                ++progress.left;
                continue;
            }
            ++(made[i] ? progress.decoded : progress.failed);
            cache.emplace(queued_[i].cache_key, std::move(made[i]));
        }
        queued_.clear();
        queued_keys_.clear();
        return progress;
    }

private:
    struct Base {
        u64         texture{};
        PixelsKey   cache_key{};
        bool        resolved{};
    };
    // The texture the slot draws now (an imported or tinted one included); its content hash keys the histogram.
    // Hashing reads the texture, so it waits until a pixels field is read.
    const Base& resolved_base(const EntityScope& scope, const ui::EditorController::PanelMaterial& m, const codecs::ShaderInputInfo& in, u64 index) const {
        Base& base = bases_[index];
        if (base.resolved) return base;
        base.resolved = true;
        // Fetching and hashing every map cost a warm find as much as a cold one; the keys hold until a resource changes.
        const std::pair<u64, u64> revision{scope.shell->document_generation(), scope.shell->scene_revision()};
        if (revision != resolved_revision_) resolved_.clear(), resolved_revision_ = revision;
        const std::pair<u64, u64> slot{static_cast<u64>(m.ref.stock), static_cast<u64>(in.name)};
        if (const auto it = resolved_.find(slot); it != resolved_.end()) {
            base.texture = it->second.texture, base.cache_key = it->second.cache_key;
            return base;
        }
        const Result<ui::EditorController::SlotPixels> pixels = scope.shell->slot_pixels(m.ref, in.name, kHistogramMipSide);
        if (pixels.has_value()) {
            const bool emissive = in.role == codecs::InputRole::Emissive;
            const bool has_albedo = std::ranges::any_of(m.inputs, [](const codecs::ShaderInputInfo& i) { return i.role == codecs::InputRole::Albedo; });
            const bool blended = emissive && !has_albedo && ui::material_draws_blended(*scope.shell, m.ref);
            base.texture = pixels.value().texture;
            base.cache_key = {pixels.value().texture, pixels.value().key_hash, alpha_hides_texels(emissive, has_albedo, blended)};
        }
        resolved_.emplace(slot, base);
        return base;
    }
    PanelCache                                    cache_;
    mutable std::vector<Base>                     bases_;
    mutable std::vector<Base>                     queued_;   // cache misses read under scope.queue_pixels
    mutable std::set<PixelsKey>                   queued_keys_;
    mutable std::chrono::steady_clock::time_point decode_deadline_;
    mutable std::map<std::pair<u64, u64>, Base>   resolved_;   // (stock material, input) -> its base map and key
    mutable std::pair<u64, u64>                   resolved_revision_{~u64{0}, ~u64{0}};
};

// ---------------------------------------------------------------------------------------------------------------

class ScreenAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "screen_element"; }
    std::string_view summary() const override {
        return "Every canvas element with text, a colour or a press on the screens in scope (id the screen object, sub \"<row>/<element>\"): the "
               "Screens page's text (up to the room the stock canvas reserves) and rgba as sRGB display values, and a button's When pressed "
               "(default, disable, redirect: redirect_from -> redirect_to, each an event 0x<16 hex>; replace: like, another button). x, y, w, h "
               "place it in canvas pixels from the top left (its children follow); hidden draws it at alpha 0 and keeps it listed; order is its "
               "place among the elements that share its parent (0 draws first, so a higher order draws over it; an element that "
               "holds others keeps its place); a text also has wrap (it breaks lines at its box),  font_size (canvas pixels), align_x and align_y (where it sits in its box: 0 left or top, "
               "0.5 the middle, 1 right or bottom; the game does not cut a text to its box) and font (one of the game's fonts); an image has image "
               "(what it shows; set it to a picture file's path to show your own picture, which the map then carries); from_game says whether its data was copied from the game's screen files (a stock element, a copied "
               "button, a game image) or written by the editor (text, panels and own images on a blank screen). A text longer than the "
               "element's room is cut to fit, as the game will show it. set_fields writes them; "
               "add elements with create {from:{canvas_element:{screen, kind, rect, ...}}}.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor when = enumerated(field("when_pressed", FieldType::Enum, {}, true), {"default", "disable", "redirect", "replace"});
        when.aliases = {"When pressed"};
        return {field("element", FieldType::Text, {}, false, "canvas element names are fixed"),
                field("given_name", FieldType::Text, {}, false, "an element keeps the name it was added with"), field("text", FieldType::Text, {}, true),
                field("colour", FieldType::Colour, "srgb", true), ranged(field("alpha", FieldType::Number, {}, true), 0, 1), std::move(when),
                field("redirect_from", FieldType::Text, {}, true), field("redirect_to", FieldType::Text, {}, true), field("like", FieldType::Text, {}, true),
                field("x", FieldType::Number, "canvas px", true), field("y", FieldType::Number, "canvas px", true),
                field("w", FieldType::Number, "canvas px", true), field("h", FieldType::Number, "canvas px", true),
                field("hidden", FieldType::Bool, {}, true),
                ranged(field("font_size", FieldType::Number, "canvas px", true), ui::screen_edits::kTextSizeMin, ui::screen_edits::kTextSizeMax),
                ranged(field("align_x", FieldType::Number, {}, true), 0, 1), ranged(field("align_y", FieldType::Number, {}, true), 0, 1), font_field(),
                field("image", FieldType::Text, {}, true),
                field("order", FieldType::Number, {}, true), field("wrap", FieldType::Bool, {}, true),
                field("from_game", FieldType::Bool, {}, false, "it says where the element's data comes from; empty the screen and add the element again to have the editor write it"),
                field("in_game", FieldType::Text, {}, false, "it is set only on a screen made from Blank, which the game has not yet been seen to load")};
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const override {
        return EntityAdapter::resolve(one_actor(scope, id), id, sub);
    }
    std::vector<std::string_view> written_labels() const override {
        return {"text", "colour", "alpha", "when_pressed", "redirect_from", "redirect_to", "like", "x", "y", "w", "h", "hidden",
                "font_size", "align_x", "align_y", "font", "image", "wrap", "order"};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        rows_.clear();
        const model::Document& doc = scope.shell->document();
        for_scoped_actors(scope, [&](const ActorRow& row) {
            const model::Actor* a = model::find_actor(doc, row.id);
            if (a == nullptr || !ui::is_screen_actor(*a)) return true;
            for (const ui::gamemode::ScreenCanvas& canvas : ui::gamemode::screen_canvas_rows(doc, *a)) {
                if (!canvas.view) continue;
                const bool written = codecs::authored_marker(model::canvas_edits_of(doc, canvas.shown)) != nullptr;
                const std::vector<u8>& bytes = canvas.view->doc.bytes;
                const auto& elements = canvas.view->doc.elements;
                for (const codecs::CanvasElement& el : elements) {
                    Row r{el.name_sym, std::nullopt, std::nullopt};
                    const u32 index = static_cast<u32>(&el - elements.data());
                    r.order  = ui::screen_edits::draw_order(canvas.view->doc, index);
                    r.hidden = ui::screen_edits::is_hidden(*canvas.view, index);
                    r.style  = ui::screen_edits::text_style(canvas.view->doc, el);
                    const auto picture = std::ranges::find(el.fields, std::string_view("resource"), &codecs::CanvasField::path);
                    if (el.kind_code == static_cast<u32>(codecs::UiPrimType::Sprite) && picture != el.fields.end() && picture->width == 8) {
                        u64 texture = 0;
                        std::memcpy(&texture, bytes.data() + picture->offset, 8);
                        r.image = ui::screen_edits::image_label(doc, texture);
                    }
                    const model::CanvasFieldEdit* added = model::find_canvas_edit(doc, canvas.shown, el.name_sym, codecs::kCanvasAddPath);
                    const Result<codecs::CanvasElementAdd> add = added ? codecs::decode_element_add(added->value) : Result<codecs::CanvasElementAdd>(std::vector<Diagnostic>{});
                    r.from_game = !(added && add.has_value() && !add.value().button && add.value().donor_canvas == codecs::kAuthoredDonor);
                    r.given     = ui::screen_edits::given_name(doc, canvas.shown, el.name_sym);
                    r.written   = written;
                    if (index < canvas.view->rects_px.size()) r.rect = canvas.view->rects_px[index];
                    r.canvas_px = {static_cast<f32>(canvas.view->doc.px_w), static_cast<f32>(canvas.view->doc.px_h)};
                    r.button = !g_mutant_ops6_button_field_off &&
                               std::ranges::any_of(canvas.view->buttons, [index](const ui::ScreenButton& b) { return b.element == index; });
                    if (r.button) {
                        const model::CanvasFieldEdit* stored = model::find_canvas_edit(doc, canvas.shown, el.name_sym, codecs::kButtonActionPath);
                        if (stored != nullptr) {
                            if (Result<codecs::ButtonAction> stored_action = codecs::decode_button_action(stored->value); stored_action.has_value()) r.action = stored_action.value();
                        }
                        if (r.action && r.action->kind == codecs::ButtonActionKind::Replace) {
                            const auto like = std::ranges::find(elements, r.action->from, &codecs::CanvasElement::name_sym);
                            if (like != elements.end()) r.like = like->name;
                        }
                    }
                    const auto rgba = std::ranges::find(el.fields, std::string_view("rgba"), &codecs::CanvasField::path);
                    if (rgba != el.fields.end() && rgba->width == 16) r.rgba = model::canvas_f32x4({bytes.data() + rgba->offset, 16});
                    const auto text = std::ranges::find(el.fields, std::string_view("text"), &codecs::CanvasField::path);
                    if (text != el.fields.end() && text->width > 0) {
                        const char* at = reinterpret_cast<const char*>(bytes.data() + text->offset);
                        r.text = std::string(at, strnlen(at, text->width));
                        r.text_room = text->width - 1;
                    }
                    if (!r.rgba && !r.text && !r.button) continue;
                    Entity e;
                    e.id = row.handle, e.sub = KeyText(std::to_string(canvas.row) + "/").key(HexKey(el.name_sym, foundation::k0xHex16), IdKind::Element), e.pos = centre_of(row.bounds), e.region = row.region;
                    e.key = {rows_.size(), static_cast<u32>(row.id), canvas.row};
                    rows_.push_back(std::move(r));
                    if (!emit(std::move(e))) return false;
                }
            }
            return true;
        });
    }
    std::vector<FieldDescriptor> fields(const EntityScope&, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        if (e.key[0] >= rows_.size()) return out;
        const Row& r = rows_[e.key[0]];
        std::erase_if(out, [&r](const FieldDescriptor& d) {
            return (d.label == "text" && !r.text) || ((d.label == "colour" || d.label == "alpha" || d.label == "hidden") && !r.rgba) ||
                   (is_button_label(d.label) && !r.button) || (is_rect_label(d.label) && !r.rect) || (is_style_label(d.label) && !r.style) ||
                   (d.label == "image" && !r.image) || (d.label == "wrap" && !r.style) || (d.label == "order" && !r.order);
        });
        return out;
    }
    FieldRead read(const EntityScope&, const Entity& e, const FieldDescriptor& d) const override {
        if (e.key[0] >= rows_.size()) return {};
        const Row& r = rows_[e.key[0]];
        if (d.label == "element")
            return value_of(perf::mutant("f6a1-element-number") ? Json(r.element) : id_json(HexKey(r.element, foundation::k0xHex16)));
        if (d.label == "given_name") return r.given.empty() ? FieldRead{} : value_of(r.given);
        if (d.label == "text") return r.text ? value_of(*r.text) : FieldRead{};
        if (d.label == "order") return r.order ? value_of(Json(static_cast<u64>(r.order->place))) : FieldRead{};
        if (d.label == "wrap") return r.style ? value_of(Json(r.style->wraps)) : FieldRead{};
        if (d.label == "hidden") return r.rgba ? value_of(Json(r.hidden)) : FieldRead{};
        if (d.label == "from_game") return value_of(Json(r.from_game));
        if (d.label == "in_game") {
            const std::string_view note = ui::screen_edits::blank_screen_note();
            return r.written && !note.empty() ? value_of(std::string(note)) : FieldRead{};
        }
        if (d.label == "image") return r.image ? value_of(*r.image) : FieldRead{};
        if (is_style_label(d.label)) {
            if (!r.style) return {};
            if (d.label == "font_size") return value_of(Json(static_cast<u64>(r.style->size)));
            if (d.label == "font") return value_of(Json(ui::screen_edits::font_label(r.style->font)));
            return value_of(num(d.label == "align_x" ? r.style->align_x : r.style->align_y, 3));
        }
        if (is_rect_label(d.label)) {
            if (!r.rect) return {};
            const std::array<f32, 4>& px = *r.rect;
            return value_of(num(d.label == "x" ? px[0] : d.label == "y" ? px[1] : d.label == "w" ? px[2] - px[0] : px[3] - px[1], 2));
        }
        if (is_button_label(d.label)) {
            if (!r.button) return {};
            const bool redirect = r.action && r.action->kind == codecs::ButtonActionKind::Redirect;
            if (d.label == "when_pressed") return value_of(Json(std::string(action_name(r.action))));
            if (d.label == "redirect_from") return redirect ? value_of(id_json(event_key(r.action->from))) : FieldRead{};
            if (d.label == "redirect_to") return redirect ? value_of(id_json(event_key(r.action->to))) : FieldRead{};
            return r.like.empty() ? FieldRead{} : value_of(Json(r.like));
        }
        if (!r.rgba) return {};
        if (d.label == "alpha") return value_of(num((*r.rgba)[3], 3));
        if (d.label == "colour") return colour_of({srgb_to_linear((*r.rgba)[0]), srgb_to_linear((*r.rgba)[1]), srgb_to_linear((*r.rgba)[2])});
        return {};
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        const u64         element = e.sub.keyed() ? e.sub.key_value(0) : 0;   // sub is "<canvas row>/<element key>"
        const std::string shown   = codecs::canvas_element_shown(element);
        const Row*    r = e.key[0] < rows_.size() ? &rows_[e.key[0]] : nullptr;
        const ActorId screen{static_cast<u32>(e.key[1])};
        const u32     canvas_row = static_cast<u32>(e.key[2]);
        Json look = Json::object(), press = Json::object();
        std::optional<std::array<f32, 4>> rect;
        std::optional<bool>               hidden;
        std::optional<ui::screen_edits::TextStyle> style;
        std::optional<std::filesystem::path>       picture;
        std::optional<bool>                        wrap;
        std::optional<u32>                         order;
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        v = fields.items()[i];
            if (label == "image") {
                if (r == nullptr || !r->image) return refused("E_FIELD_UNKNOWN", "screen: \"" + shown + "\" is not an image, so it has no picture");
                if (!v.is_string() || v.as_string().empty()) return refused("E_ARGS", "screen: image is the path of a picture file on this computer");
                picture = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(v.as_string().c_str())));
                continue;
            }
            if (label == "wrap") {
                if (r == nullptr || !r->style) return refused("E_FIELD_UNKNOWN", "screen: \"" + shown + "\" is not a text, so it does not wrap");
                if (!v.is_bool()) return refused("E_ARGS", "screen: wrap is true or false");
                wrap = v.as_bool();
                continue;
            }
            if (label == "order") {
                if (r == nullptr || !r->order)
                    return refused("E_FIELD_UNKNOWN", "screen: \"" + shown + "\" holds other elements, so it keeps its place in the draw order");
                if (!v.is_number() || v.as_number() < 0) return refused("E_ARGS", "screen: order is a place in the draw order, 0 first");
                order = static_cast<u32>(std::min(v.as_number(), 65535.0));
                continue;
            }
            if (is_style_label(label)) {
                if (r == nullptr || !r->style) return refused("E_FIELD_UNKNOWN", "screen: \"" + shown + "\" is not a text, so it has no " + label);
                if (!style) style = *r->style;
                if (label == "font") {
                    const std::optional<u64> font = v.is_string() ? ui::screen_edits::font_of_label(v.as_string()) : std::nullopt;
                    if (!font) return refused("E_ARGS", "screen: font is one of the game's fonts, \"Game font 1\" to \"Game font " +
                                                            std::to_string(ui::screen_edits::stock_fonts().size()) + "\"");
                    style->font = *font;
                    continue;
                }
                if (!v.is_number()) return refused("E_ARGS", "screen: " + label + " is a number");
                // Kept in range: a size outside the game's own is brought to the nearest one it uses.
                if (label == "font_size") style->size = static_cast<u32>(std::clamp(v.as_number(), 0.0, 65535.0));
                else (label == "align_x" ? style->align_x : style->align_y) = static_cast<f32>(v.as_number());
                continue;
            }
            if (is_rect_label(label)) {
                if (r == nullptr || !r->rect) return refused("E_FIELD_UNKNOWN", "screen: \"" + shown + "\" has no place on its canvas to change");
                if (!v.is_number()) return refused("E_ARGS", "screen: " + label + " is a number of canvas pixels");
                if (!rect) rect = *r->rect;
                const f32 px = static_cast<f32>(v.as_number());
                // x and y move the element; w and h keep its top left corner.
                if (label == "x") (*rect)[2] += px - (*rect)[0], (*rect)[0] = px;
                else if (label == "y") (*rect)[3] += px - (*rect)[1], (*rect)[1] = px;
                else if (label == "w") (*rect)[2] = (*rect)[0] + px;
                else (*rect)[3] = (*rect)[1] + px;
            } else if (label == "hidden") {
                if (!v.is_bool()) return refused("E_ARGS", "screen: hidden is true or false");
                hidden = v.as_bool();
            } else if (label == "text" && v.is_string() && r != nullptr && r->text && v.as_string().size() > r->text_room) {
                // Stored as the game will show it: cut to the room the element has, never inside a UTF-8 character.
                std::string cut = v.as_string().substr(0, r->text_room);
                while (!cut.empty() && (static_cast<unsigned char>(v.as_string()[cut.size()]) & 0xC0) == 0x80) cut.pop_back();
                look.set(label, Json(std::move(cut)));
            } else {
                (is_button_label(label) ? press : look).set(label, v);
            }
        }
        // Every field of one call in one undo step, all or nothing, as each Screens page control is one.
        std::optional<ui::BatchScope> batch;
        if (!ctx.shell.session().agent_group_open()) batch.emplace(ctx.shell, "Edit screen element", false);
        const bool restyles = std::ranges::any_of(look.keys(), [](const std::string& k) { return !k.starts_with('$'); });
        if (restyles) {
            if (Status s = write_screen_element(ctx, screen, canvas_row, element, look); !s.ok()) return s;
        }
        if (rect) {
            // Kept on the canvas: a size is cut to the canvas, a place is moved inside it.
            const f32 w = std::clamp((*rect)[2] - (*rect)[0], 1.f, r->canvas_px[0]), h = std::clamp((*rect)[3] - (*rect)[1], 1.f, r->canvas_px[1]);
            const f32 x = std::clamp((*rect)[0], 0.f, r->canvas_px[0] - w), y = std::clamp((*rect)[1], 0.f, r->canvas_px[1] - h);
            rect = std::array<f32, 4>{x, y, x + w, y + h};
        }
        if (rect && ui::screen_edits::mutant_for_test() != ui::screen_edits::Mutant::RectFieldIgnored) {
            if (Status s = ui::screen_edits::layout(ctx.shell, screen, canvas_row, element, *rect); !s.ok()) return s;
        }
        if (hidden) {
            if (Status s = ui::screen_edits::set_hidden(ctx.shell, screen, canvas_row, element, *hidden); !s.ok()) return s;
        }
        if (style) {
            if (Status s = ui::screen_edits::set_text_style(ctx.shell, screen, canvas_row, element, *style); !s.ok()) return s;
        }
        if (wrap) {
            if (Status s = ui::screen_edits::set_wrap(ctx.shell, screen, canvas_row, element, *wrap); !s.ok()) return s;
        }
        if (order) {
            if (Status s = ui::screen_edits::set_order(ctx.shell, screen, canvas_row, element, *order); !s.ok()) return s;
        }
        if (picture) {
            Result<ui::screen_edits::OwnImage> encoded = ui::screen_edits::encode_own_image(*picture);
            if (!encoded.ok()) return Status(std::vector<Diagnostic>(encoded.diagnostics().begin(), encoded.diagnostics().end()));
            if (Status s = ui::screen_edits::replace_image(ctx.shell, screen, canvas_row, element, std::move(encoded.value())); !s.ok()) return s;
        }
        if (press.size() == 0) {
            if (batch) batch->commit();
            return Status{};
        }
        // The Screens page's When pressed, through screen.button's own path; a field left out keeps its current value.
        const bool redirect = r && r->action && r->action->kind == codecs::ButtonActionKind::Redirect;
        const Json& when = press["when_pressed"].is_string() ? press["when_pressed"] : press["When pressed"];
        Json args = Json::object();
        args.set("id", id_json(e.id));
        args.set("element", perf::mutant("f6a1-args-element-number") ? Json(element) : id_json(HexKey(element, foundation::k0xHex16)));
        args.set("row", Json(static_cast<u64>(e.key[2])));
        args.set("action", when.is_string() ? when : Json(std::string(action_name(r ? r->action : std::nullopt))));
        args.set("from", press["redirect_from"].is_string() ? press["redirect_from"] : redirect ? id_json(event_key(r->action->from)) : Json());
        args.set("event", press["redirect_to"].is_string() ? press["redirect_to"] : redirect ? id_json(event_key(r->action->to)) : Json());
        args.set("like", press["like"].is_string() ? press["like"] : r && !r->like.empty() ? Json(r->like) : Json());
        const OpDef* op = find_op("screen.button");
        if (op == nullptr) return Status(std::vector{agent_error("E_UNAVAILABLE", "screen: the screen.button path is not registered")});
        const Result<OpResult> done = op->run(ctx, args);
        if (!done.ok()) return Status(std::vector<Diagnostic>(done.diagnostics().begin(), done.diagnostics().end()));
        if (batch) batch->commit();
        return Status{};
    }

private:
    template <class Label>
    static bool is_button_label(const Label& label) {
        return label == "when_pressed" || label == "When pressed" || label == "redirect_from" || label == "redirect_to" || label == "like";
    }
    template <class Label>
    static bool is_rect_label(const Label& label) { return label == "x" || label == "y" || label == "w" || label == "h"; }
    template <class Label>
    static bool is_style_label(const Label& label) {
        return label == "font_size" || label == "align_x" || label == "align_y" || label == "font";
    }
    // The game's fonts by the editor's name for them; plain text before an install's canvases are read.
    static FieldDescriptor font_field() {
        std::vector<std::string> names;
        for (const ui::screen_edits::StockFont& f : ui::screen_edits::stock_fonts()) names.push_back(ui::screen_edits::font_label(f.font));
        if (names.empty()) return field("font", FieldType::Text, {}, true);
        return enumerated(field("font", FieldType::Enum, {}, true), std::move(names));
    }
    static std::string_view action_name(const std::optional<codecs::ButtonAction>& a) {
        if (!a) return "default";
        switch (a->kind) {
        case codecs::ButtonActionKind::Disable: return "disable";
        case codecs::ButtonActionKind::Redirect: return "redirect";
        case codecs::ButtonActionKind::Replace: return "replace";
        }
        return "default";
    }
    static KeyText event_key(u64 event) { return KeyText({}, HexKey(event, foundation::k0xHex16), IdKind::Event); }
    struct Row {
        u64                                 element{};   // the element's name symbol
        std::optional<std::array<f32, 4>>   rgba;
        std::optional<std::string>          text;
        bool                                button{};
        std::optional<codecs::ButtonAction> action;   // the stored When pressed; none is the default
        std::string                         like;     // Replace: the button whose action it runs
        std::optional<std::array<f32, 4>>   rect;     // canvas px x0 y0 x1 y1, where the game lays it out
        std::optional<ui::screen_edits::TextStyle> style;   // a text's size, alignment and font
        std::optional<std::string>          image;    // an image: what it shows
        std::array<f32, 2>                  canvas_px{};
        std::size_t                         text_room{};   // bytes a text can hold
        std::optional<ui::screen_edits::DrawOrder> order;   // nullopt: it holds others, so it keeps its place
        bool                                hidden{};
        bool                                from_game{true};
        bool                                written{};   // the screen's canvas is one this editor writes (made from Blank)
        std::string                         given;   // the name it was added with; "" for an element of the game's
    };
    mutable std::vector<Row> rows_;
};

class ColourSourceAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "colour_source"; }
    std::string_view summary() const override {
        return "The Inspector Colour section of every object in scope: each source that can colour it (material tint/glow, texture, team script colour, instance, "
               "vertex), whether it drives what is shown. id the object, sub \"<n>:<kind>\". colour is linear rgb, the numbers describe returns: writing them "
               "back changes nothing. A team script colour is stored as exactly these numbers (the game applies them as linear light; Details' "
               "swatch shows their sRGB), and a channel above 1 is stored as given. set_fields replies with the colour as stored, read back.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        const std::string fixed = "describes the source";
        return {field("kind", FieldType::Text, {}, false, fixed), field("term", FieldType::Text, {}, false, fixed), field("drives", FieldType::Bool, {}, false, fixed),
                field("label", FieldType::Text, {}, false, fixed), field("note", FieldType::Text, {}, false, fixed),
                field("material", FieldType::Ref, {}, false, fixed), field("script", FieldType::Text, {}, false, fixed),
                field("colour", FieldType::Colour, "linear", true),
                field("alpha", FieldType::Number, {}, false, "the colour pickers do not change alpha either; it stays as stored"),
                field("team_index", FieldType::Number, {}, false, "E_TEAM_INDEX: the team index picks which team colour row a script shows; it is never written (R2-5). Write colour instead")};
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const override {
        return EntityAdapter::resolve(one_actor(scope, id), id, sub);
    }
    std::vector<std::string_view> written_labels() const override { return {"colour"}; }
    // A team colour writes the REAL4 on the script instance's override row (appended when missing), never the asset's
    // default and never the team index.
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        if (e.key[0] >= rows_.size()) return refused("E_TARGET_GONE", ctx, KeyText(e.id).text(" is gone"));
        const Row& row = rows_[e.key[0]];
        if (!fields["colour"].is_array()) return {};
        const Vec3 linear = vec3_from(fields["colour"]);
        by_actor_.erase(static_cast<u32>(row.actor));   // a second write in the same batch re-reads this object
        if (g_mutant_colour_source_old_curves) {
            const std::array<f32, 3> decoded{std::pow(linear_to_srgb(linear.x), 2.2f), std::pow(linear_to_srgb(linear.y), 2.2f), std::pow(linear_to_srgb(linear.z), 2.2f)};
            return ctx.shell.set_colour_source(std::span<const ActorId>(&row.actor, 1), row.source, {decoded[0], decoded[1], decoded[2], -1.f});
        }
        // Linear in, as read hands it out: the controller turns it into each source's stored form, the Inspector's way.
        return ctx.shell.set_colour_source(std::span<const ActorId>(&row.actor, 1), row.source, {linear.x, linear.y, linear.z, -1.f});
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        rows_.clear();
        const model::Document&      doc    = scope.shell->document();
        const bakes::ShadersetBytes reader = shaderset_reader(*scope.shell);
        // colour_sources costs ~2 ms an actor; rows repeat until the document changes.
        // An undo or redo leaves the snapshot version alone but always moves the stack depths.
        const model::CommandStack& stack = scope.shell->session().commands();
        const std::pair<std::size_t, std::size_t> depths{stack.undo_depth(), stack.redo_depth()};
        if (scope.snap == nullptr || !(scope.snap->ver == cached_ver_) || cached_doc_ != &doc || cached_depths_ != depths) {
            by_actor_.clear(), cached_ver_ = scope.snap ? scope.snap->ver : DocVer{}, cached_doc_ = &doc, cached_depths_ = depths;
        }
        for_scoped_actors(scope, [&](const ActorRow& row) {
            auto cached = by_actor_.find(static_cast<u32>(row.id));
            if (cached == by_actor_.end() || g_mutant_colour_source_uncached) cached = by_actor_.insert_or_assign(static_cast<u32>(row.id), bakes::colour_sources(doc, row.id, reader)).first;
            const std::vector<bakes::ColourSource>& sources = cached->second;
            for (std::size_t i = 0; i < sources.size(); ++i) {
                const bakes::ColourSource& s = sources[i];
                Json json = colour_source_row(s);
                Entity e;
                e.id = row.handle, e.sub = std::to_string(i) + ":" + json["kind"].as_string(), e.pos = centre_of(row.bounds), e.region = row.region, e.key[0] = rows_.size();
                const bool own = s.kind == bakes::ColourSourceKind::ScriptTeam || s.kind == bakes::ColourSourceKind::InstanceColour || s.kind == bakes::ColourSourceKind::VertexColour;
                rows_.push_back({std::move(json), {s.value[0], s.value[1], s.value[2]}, own, s, row.id});
                if (!emit(std::move(e))) return false;
            }
            return true;
        });
    }
    std::vector<FieldDescriptor> fields(const EntityScope&, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        if (e.key[0] < rows_.size() && !rows_[e.key[0]].own) {
            for (FieldDescriptor& d : out) {
                if (d.editable) d.editable = false, d.why_readonly = "set through the material or texture it names (kinds material, texture_slot)";
            }
        }
        return out;
    }
    FieldRead read(const EntityScope&, const Entity& e, const FieldDescriptor& d) const override {
        if (e.key[0] >= rows_.size()) return {};
        const Row& r = rows_[e.key[0]];
        if (d.label == "colour") return colour_of(r.linear);
        if (const std::optional<std::string_view> label = d.label.text_form()) return value_of(r.json[*label]);
        return {};   // every colour source field is a text label
    }

private:
    struct Row {
        Json                json;
        std::array<f32, 3>  linear;
        bool                own{};
        bakes::ColourSource source;
        ActorId             actor{};
    };
    mutable std::vector<Row>                                           rows_;
    mutable std::unordered_map<u32, std::vector<bakes::ColourSource>> by_actor_;
    mutable DocVer                                                     cached_ver_;
    mutable const model::Document*                                     cached_doc_{};
    mutable std::pair<std::size_t, std::size_t>                        cached_depths_{};
};

// ---------------------------------------------------------------------------------------------------------------

class SoundZoneAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "sound_zone"; }
    std::string_view summary() const override {
        return "The level's sound zones (snd:<n>): the reverb bus they send to (catalog reverbs) and its send level, the box (center, "
               "half_extents), events. set_fields or sound_zone.set.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("name", FieldType::Ref, {}, false, "zone names are fixed"), field("bus", FieldType::Number, {}, true), ranged(field("level", FieldType::Number, {}, true), 0, 1),
                field("events", FieldType::Number, {}, false, "events are not edited here"),
                field("pos", FieldType::Vec3, "m", false, "the first hull's middle; move the box through center"),
                field("center", FieldType::Vec3, "m", true), field("half_extents", FieldType::Vec3, "m", true)};
    }
    std::vector<std::string_view> written_labels() const override {
        return {"bus", "level", "center", "half_extents"};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        zones_ = scope.shell->sound_zones();
        if (!zones_) return;
        for (std::size_t i = 0; i < zones_->volumes.size(); ++i) {
            const codecs::SoundVolume& v = zones_->volumes[i];
            Entity e;
            e.id = "snd:" + std::to_string(i), e.key[0] = i;
            if (!v.hulls.empty()) {
                const codecs::SoundVolumeBox& b = v.hulls.front().bounds;
                e.pos = Vec3{(b.min.x + b.max.x) * 0.5f, (b.min.y + b.max.y) * 0.5f, (b.min.z + b.max.z) * 0.5f};
                e.region = region_at(scope, *e.pos);
            }
            if (!scope.unscoped && !(e.pos && scope.has_point(*e.pos))) continue;
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope&, const Entity& e, const FieldDescriptor& d) const override {
        if (!zones_ || e.key[0] >= zones_->volumes.size()) return {};
        const codecs::SoundVolume& v = zones_->volumes[e.key[0]];
        if (d.label == "name") return value_of(id_json(HexKey(v.name)));
        if (d.label == "bus") return v.aux_sends.empty() ? FieldRead{} : value_of(static_cast<u64>(v.aux_sends.front().bus));
        if (d.label == "level") return v.aux_sends.empty() ? FieldRead{} : value_of(num(v.aux_sends.front().level, 3));
        if (d.label == "events") return value_of(static_cast<u64>(v.events.size()));
        if (d.label == "pos" && e.pos) return value_of(vec_json(*e.pos));
        if (d.label == "center" || d.label == "half_extents") {
            const std::optional<persist::SoundZoneBox> box = persist::sound_zone_bounds(v);
            return box ? value_of(vec_json(d.label == "center" ? box->center : box->half)) : FieldRead{};
        }
        return {};
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status status;
        const auto refuse = [&status](std::string code, const std::string& message) {
            status.add(agent_error(std::move(code), "sound_zone: " + message));
            return status;
        };
        if (!fields.is_object() || fields.size() == 0) return refuse("E_ARGS", "fields holds bus, level, center or half_extents");
        persist::SoundZoneEdit edit;
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        v = fields.items()[i];
            if (label == "bus") {
                const double n = v.as_number(-1.0);
                if (!v.is_number() || n < 0 || n > 4294967295.0 || n != std::floor(n)) return refuse("E_ARGS", R"(bus is a reverb id from {"k":"catalog","domain":"reverbs"})");
                edit.bus = static_cast<u32>(n);
            } else if (label == "level") {
                if (!v.is_number()) return refuse("E_ARGS", "level is a number from 0 to 1");
                edit.level = static_cast<f32>(v.as_number());
            } else if (label == "center" || label == "half_extents") {
                const std::optional<Vec3> p = vec3_of(v);
                if (!p) return refuse("E_ARGS", label + " is [x,y,z] in metres");
                (label == "center" ? edit.center : edit.half_extents) = p;
            } else if (label == "name" || label == "events" || label == "pos") {
                return refuse("E_FIELD_READONLY", label + " is read only; bus, level, center and half_extents are written");
            } else {
                return refuse("E_FIELD_UNKNOWN", "no field " + label + " (bus, level, center, half_extents)");
            }
        }
        return ctx.shell.set_sound_zone(static_cast<u32>(e.key[0]), edit);
    }

private:
    mutable std::optional<codecs::SoundVolumesData> zones_;
};


class VisZoneAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "vis_zone"; }
    std::string_view summary() const override { return "Visibility zones (vz:<hex> user zones, vz:stock:<volume> edited stock zones): name, mode, box centre and half size."; }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("name", FieldType::Text, {}, true), enumerated(field("mode", FieldType::Enum, {}, true), {"baked", "rules", "all_visible"}),
                field("pos", FieldType::Vec3, "m", true), field("half", FieldType::Vec3, "m", true), field("deleted", FieldType::Bool, {}, false, "stock zones only; restore with undo"),
                field("sees", FieldType::Text, {}, true, {})};
    }
    std::vector<std::string_view> written_labels() const override { return {"name", "mode", "pos", "half", "sees"}; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const model::VisZoneModel& zones = scope.shell->document().vis_zones;
        for (std::size_t i = 0; i < zones.user.size(); ++i) {
            Entity e;
            e.id = vis_zone_handle(zones.user[i].id), e.pos = zones.user[i].box.pos, e.region = region_at(scope, *e.pos), e.key[0] = 0, e.key[1] = i;
            if (!scope.unscoped && !scope.has_point(*e.pos)) continue;
            if (!emit(std::move(e))) return;
        }
        for (std::size_t i = 0; i < zones.stock.size(); ++i) {
            Entity e;
            e.id = "vz:stock:" + std::to_string(zones.stock[i].volume), e.key[0] = 1, e.key[1] = i;
            if (zones.stock[i].box) e.pos = zones.stock[i].box->pos, e.region = region_at(scope, *e.pos);
            if (!scope.unscoped && !(e.pos && scope.has_point(*e.pos))) continue;
            if (!emit(std::move(e))) return;
        }
    }
    // A stock zone nobody has edited has no row to enumerate, yet the Visibility panel edits it: key {2, volume}.
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const override {
        if (std::optional<Entity> listed = EntityAdapter::resolve(scope, id, sub)) return listed;
        const std::optional<model::VisZoneId> zone = parse_zone_id(id);
        if (!zone || (*zone & model::kVisStockZoneBit) == 0 || scope.shell == nullptr) return std::nullopt;
        const std::optional<Obb> box = zone_box(scope.shell->document(), *zone);
        if (!box) return std::nullopt;
        Entity e;
        e.id = std::string(id), e.pos = box->pos, e.region = region_at(scope, box->pos), e.key[0] = 2, e.key[1] = static_cast<u32>(*zone & ~model::kVisStockZoneBit);
        return e;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const model::VisZoneModel& zones = scope.shell->document().vis_zones;
        const auto mode_name = [](model::VisZoneMode m) { return std::string(kVisModes[std::min<std::size_t>(static_cast<std::size_t>(m), 2)]); };
        if (e.key[0] == 2) {
            const model::VisZoneId id = model::kVisStockZoneBit | e.key[1];
            const auto edit = std::ranges::find(zones.stock, static_cast<u32>(e.key[1]), &model::VisStockZoneEdit::volume);
            const model::VisStockZoneEdit as_carried{.volume = static_cast<u32>(e.key[1])};
            const model::VisStockZoneEdit& z = edit != zones.stock.end() ? *edit : as_carried;
            const std::optional<Obb> box = zone_box(scope.shell->document(), id);
            if (d.label == "name") return value_of(z.name.empty() ? "Stock zone " + std::to_string(z.volume) : z.name);
            if (d.label == "mode") return value_of(mode_name(z.mode));
            if (d.label == "pos" && box) return value_of(vec_json(box->pos));
            if (d.label == "half" && box) return value_of(vec_json(box->half));
            if (d.label == "deleted") return value_of(Json(z.deleted));
            if (d.label == "sees") return value_of(id_json(sees_text(zones, id)));
            return {};
        }
        if (e.key[0] == 0) {
            if (e.key[1] >= zones.user.size()) return {};
            const model::VisUserZone& z = zones.user[e.key[1]];
            if (d.label == "name") return value_of(z.name);
            if (d.label == "mode") return value_of(mode_name(z.mode));
            if (d.label == "pos") return value_of(vec_json(z.box.pos));
            if (d.label == "half") return value_of(vec_json(z.box.half));
            if (d.label == "deleted") return value_of(Json(false));
            if (d.label == "sees") return value_of(id_json(sees_text(zones, z.id)));
            return {};
        }
        if (e.key[1] >= zones.stock.size()) return {};
        const model::VisStockZoneEdit& z = zones.stock[e.key[1]];
        if (d.label == "name") return value_of(z.name.empty() ? "Stock zone " + std::to_string(z.volume) : z.name);
        if (d.label == "mode") return value_of(mode_name(z.mode));
        if (d.label == "pos" && z.box) return value_of(vec_json(z.box->pos));
        if (d.label == "half" && z.box) return value_of(vec_json(z.box->half));
        if (d.label == "deleted") return value_of(Json(z.deleted));
        if (d.label == "sees") return value_of(id_json(sees_text(zones, model::kVisStockZoneBit | z.volume)));
        return {};
    }
    // name, mode, pos, half, and sees: "<zone id>=see|hide|derived", comma separated.
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status status;
        const auto refuse = [&status](std::string code, std::string message) {
            status.add(agent_error(std::move(code), std::move(message), {}));
            return status;
        };
        const model::VisZoneModel& zones = ctx.shell.document().vis_zones;
        model::VisZoneId id{};
        if (e.key[0] == 0 && e.key[1] < zones.user.size()) id = zones.user[e.key[1]].id;
        else if (e.key[0] == 1 && e.key[1] < zones.stock.size()) id = model::kVisStockZoneBit | zones.stock[e.key[1]].volume;
        else if (e.key[0] == 2) id = model::kVisStockZoneBit | e.key[1];
        else return refuse("E_TARGET_GONE", "vis_zone: the zone was deleted earlier in this batch");
        if (!fields.is_object()) return refuse("E_ARGS", "vis_zone: {id, fields:{name: value}}");
        const auto submit = [&ctx](Result<persist::AuthoredCommand> cmd, const char* label) {
            if (!cmd.has_value()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
            return ctx.shell.submit_command(std::move(cmd.value()), label);
        };
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& name = fields.keys()[i];
            const Json&        value = fields.items()[i];
            Status done;
            if (name == "name") {
                done = submit(ui::author_vis_zone_name(ctx.shell.document(), id, value.as_string()), "Rename visibility zone");
            } else if (name == "mode") {
                const auto m = std::ranges::find(kVisModes, value.as_string());
                if (m == std::end(kVisModes)) return refuse("E_FIELD_ENUM", "vis_zone: mode is baked, rules or all_visible");
                const model::VisZoneId ids[] = {id};
                const auto mode = static_cast<model::VisZoneMode>(m - std::begin(kVisModes));
                done = submit(ui::author_vis_zone_mode(ctx.shell.document(), ids, mode, "Set visibility zone mode"), "Set visibility zone mode");
            } else if (name == "pos" || name == "half") {
                const std::optional<Vec3> v = vec3_of(value);
                if (!v) return refuse("E_FIELD_TYPE", "vis_zone: " + name + " takes [x, y, z]");
                const std::optional<Obb> box = zone_box(ctx.shell.document(), id);
                if (!box) return refuse("E_TARGET", "vis_zone: the zone's box is not known");
                Obb next = *box;
                (name == "pos" ? next.pos : next.half) = *v;
                done = submit(ui::author_vis_zone_box(ctx.shell.document(), id, next, "Resize visibility zone"), "Resize visibility zone");
            } else if (name == "sees") {
                const std::string text = value.as_string();
                std::size_t at = 0;
                while (at < text.size() && done.ok()) {
                    std::size_t end = text.find(',', at);
                    if (end == std::string::npos) end = text.size();
                    std::string item = text.substr(at, end - at);
                    at = end + 1;
                    std::erase(item, ' ');
                    const std::size_t eq = item.find('=');
                    const std::optional<model::VisZoneId> to = eq == std::string::npos ? std::nullopt : parse_zone_id(item.substr(0, eq));
                    const std::string state = eq == std::string::npos ? std::string() : item.substr(eq + 1);
                    if (!to || (state != "see" && state != "hide" && state != "derived"))
                        return refuse("E_FIELD_ENUM", "vis_zone: sees is <zone id>=see|hide|derived, comma separated");
                    std::optional<model::VisSees> s;
                    if (state == "see") s = model::VisSees::See;
                    if (state == "hide") s = model::VisSees::Hide;
                    done = submit(ui::author_vis_sees(ctx.shell.document(), id, *to, s), "Set what a zone sees");
                }
            } else {
                return refuse("E_FIELD_READONLY", "vis_zone: " + name + " is read only; name, mode, pos, half and sees are written");
            }
            if (!done.ok()) return done;
        }
        return status;
    }
};

// ---------------------------------------------------------------------------------------------------------------
// F16 CUST: the customization row an object owns. The table is carried, not modelled: its bytes hold the level's
// identity, so it has no registry layout and no Inspector card of its own; this kind is its find/describe/write path.

std::string customization_symbol(const ui::NameTable& names, u64 v) { return v == codecs::kNoSymbol ? std::string("none") : ui::display_symbol(names, v); }

class CustomizationAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "customization"; }
    std::string_view summary() const override {
        return "Objects that own a CR15NetCustomizationCR row (cosmetic displays, the player dresser): the chassis, bracer and booster "
               "models (one of the object's model components, or none), priority (1-10) and modelloadtime (s). "
               "set_fields or display.set_customization {id, fields}; slot defaults go through display.set_slot.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        std::vector<FieldDescriptor> out{field("object", FieldType::Ref, {}, false, "the owning object")};
        for (u32 f = 0; f <= static_cast<u32>(codecs::CustomizationField::BoosterModel); ++f)
            out.push_back(field(std::string(codecs::customization_field_name(static_cast<codecs::CustomizationField>(f))), FieldType::Enum, {}, true));
        out.push_back(ranged(field("priority", FieldType::Number, {}, true), codecs::kCustomizationPriorityMin, codecs::kCustomizationPriorityMax));
        out.push_back(ranged(field("modelloadtime", FieldType::Number, "s", true), 0.0, codecs::kCustomizationLoadTimeMax));
        out.push_back(field("defaults", FieldType::Text, {}, false, "the slot table: carried as stored; pick each default with display.set_slot"));
        out.push_back(field("component_flags", FieldType::Number, {}, false, "core: the row head"));
        return out;
    }
    bool fields_vary() const override { return true; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const ui::EditorSession&   session = scope.shell->session();
        const ui::CosmeticDisplays stock = ui::read_cosmetic_displays(session.carried(), session.corpus());
        std::unordered_map<u64, bool> owners;
        for (const codecs::CustomizationRow& row : stock.customization) owners[row.head.actornodeid] = true;
        for_scoped_actors(scope, [&](const ActorRow& row) {
            if (!owners.contains(row.nodeid)) return true;
            Entity e;
            e.id = row.handle, e.sub = "Customization", e.pos = centre_of(row.bounds), e.region = row.region;
            e.key[0] = static_cast<u32>(row.id);
            return emit(std::move(e));
        });
    }
    std::vector<FieldDescriptor> fields(const EntityScope& scope, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        const Row r = row_of(scope, e);
        if (!r.edited) return out;
        const ui::NameTable& names = scope.shell->session().names();
        for (FieldDescriptor& d : out) {
            std::optional<codecs::CustomizationField> f;
            if (const auto label = d.label.text_form()) f = ui::customization_field_named(*label);
            if (!f || !codecs::customization_field_is_model(*f)) continue;
            for (u64 choice : ui::customization_model_choices(*r.actor, codecs::customization_field_bits(*r.stock, *f)))
                d.items.push_back(customization_symbol(names, choice));
        }
        const model::Document&     doc = scope.shell->document();
        const ui::CosmeticCatalog& catalog = ui::cosmetic_catalog(scope.shell->session().corpus());
        for (const codecs::CosmeticSlot& slot : r.edited->slots) {
            FieldDescriptor d = field(std::string(kSlotPrefix) + ui::display_symbol(names, slot.slot), FieldType::Enum, {}, true);
            for (u64 item : ui::slot_item_choices(names, slot.slot, doc, catalog)) d.items.push_back(ui::display_symbol(names, &doc, item));
            out.push_back(std::move(d));
        }
        return out;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        if (d.label == "object") return value_of(id_json(e.id));
        const Row r = row_of(scope, e);
        if (!r.edited) return {};
        const codecs::CustomizationRow& row = *r.edited;
        if (d.label == "defaults") return value_of(std::to_string(row.slots.size()) + " slots");
        if (d.label == "component_flags") return value_of(static_cast<u64>(row.head.component_flags));
        if (d.label == "priority") return value_of(static_cast<double>(row.priority));
        if (d.label == "modelloadtime") return value_of(static_cast<double>(row.model_load_time));
        std::string_view label;   // customization fields are text labels
        if (const auto label_text = d.label.text_form()) label = *label_text;
        else return {};
        if (const codecs::CosmeticSlot* slot = slot_named(scope.shell->session().names(), row, label)) return value_of(ui::display_symbol(scope.shell->session().names(), &scope.shell->document(), slot->default_item));
        const std::optional<codecs::CustomizationField> f = ui::customization_field_named(label);
        if (!f) return {};
        return value_of(customization_symbol(scope.shell->session().names(), codecs::customization_field_bits(row, *f)));
    }
    // fields() only adds each model field's choices, so the per-entity fields are the kind's: write() takes every editable one.
    std::vector<std::string_view> written_labels() const override { return {"*"}; }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status status;
        const auto refuse = [&status](std::string code, std::string message) {
            status.add(agent_error(std::move(code), std::move(message), {}));
            return status;
        };
        const model::Actor* actor = model::find_actor(ctx.shell.document(), ActorId{static_cast<u32>(e.key[0])});
        if (actor == nullptr || !fields.is_object()) return refuse("E_ARGS", "customization: {id, fields:{name: value}} on an object that owns a customization row");
        const ui::EditorSession&   session = ctx.shell.session();
        const ui::CosmeticDisplays stock = ui::read_cosmetic_displays(session.carried(), session.corpus());
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& name = fields.keys()[i];
            const Json&        value = fields.items()[i];
            if (name.starts_with(kSlotPrefix)) {
                const ui::CosmeticDisplays mine = ui::displays_with_picks(stock, static_cast<u64>(actor->nodeid), ui::slot_edits_of(*actor));
                const codecs::CosmeticSlot* slot = nullptr;
                for (const codecs::CustomizationRow& row : mine.customization)
                    if (slot == nullptr) slot = slot_named(session.names(), row, name);
                if (slot == nullptr) return refuse("E_FIELD_UNKNOWN", "customization: the object's display has no " + name);
                const std::vector<u64> choices =
                    ui::slot_item_choices(session.names(), slot->slot, ctx.shell.document(), ui::cosmetic_catalog(session.corpus()));
                const auto picked = std::ranges::find_if(choices, [&](u64 c) {
                    return ui::display_symbol(session.names(), &ctx.shell.document(), c) == value.as_string();
                });
                if (!value.is_string() || picked == choices.end())
                    return refuse("E_FIELD_ENUM", "customization: " + name + " is one of the slot's " + std::to_string(choices.size()) + " items (describe lists them)");
                const Status s = ui::set_display_slot(ctx.shell, actor->id, slot->slot, *picked);
                if (!s.ok()) return s;
                continue;
            }
            const std::optional<codecs::CustomizationField> f = ui::customization_field_named(name);
            if (!f) return refuse("E_FIELD_READONLY", "customization: " + name + " is read only; the editable fields are chassismodel, lbracermodel, "
                                                      "rbracermodel, boostermodel, priority, modelloadtime and slot.<slot>");
            u64 bits = 0;
            if (codecs::customization_field_is_model(*f)) {
                const codecs::CustomizationRow* row = nullptr;
                for (const codecs::CustomizationRow& r : stock.customization)
                    if (row == nullptr && r.head.actornodeid == static_cast<u64>(actor->nodeid)) row = &r;
                if (row == nullptr) return refuse("E_TARGET", "customization: the object owns no customization row");
                const std::vector<u64> choices = ui::customization_model_choices(*actor, codecs::customization_field_bits(*row, *f));
                const auto picked = std::ranges::find_if(choices, [&](u64 c) { return customization_symbol(session.names(), c) == value.as_string(); });
                if (picked == choices.end()) return refuse("E_FIELD_ENUM", "customization: " + name + " is none or one of the object's model components");
                bits = *picked;
            } else {
                const double n = value.as_number(-1.0);
                if (!value.is_number()) return refuse("E_FIELD_TYPE", "customization: " + name + " takes a number");
                if (*f == codecs::CustomizationField::Priority) {
                    if (n != std::floor(n) || n < codecs::kCustomizationPriorityMin || n > codecs::kCustomizationPriorityMax)
                        return refuse("E_FIELD_RANGE", "customization: priority takes a whole number from 1 to 10");
                    bits = codecs::priority_bits(static_cast<i32>(n));
                } else {
                    bits = codecs::load_time_bits(static_cast<f32>(n));
                }
            }
            const Status s = ui::set_customization_field(ctx.shell, actor->id, *f, bits);
            if (!s.ok()) return s;
        }
        return status;
    }

private:
    static constexpr std::string_view kSlotPrefix = "slot.";
    static const codecs::CosmeticSlot* slot_named(const ui::NameTable& names, const codecs::CustomizationRow& row, std::string_view label) {
        if (!label.starts_with(kSlotPrefix)) return nullptr;
        label.remove_prefix(kSlotPrefix.size());
        for (const codecs::CosmeticSlot& slot : row.slots)
            if (ui::display_symbol(names, slot.slot) == label) return &slot;
        return nullptr;
    }
    struct Row {
        const model::Actor*             actor{};
        const codecs::CustomizationRow* stock{};
        const codecs::CustomizationRow* edited{};
        ui::CosmeticDisplays            stock_rows, edited_rows;
    };
    static Row row_of(const EntityScope& scope, const Entity& e) {
        Row r;
        if (scope.shell == nullptr) return r;
        r.actor = model::find_actor(scope.shell->document(), ActorId{static_cast<u32>(e.key[0])});
        if (r.actor == nullptr) return r;
        const u64 nodeid = static_cast<u64>(r.actor->nodeid);
        const ui::EditorSession& session = scope.shell->session();
        r.stock_rows  = ui::read_cosmetic_displays(session.carried(), session.corpus());
        r.edited_rows = ui::displays_with_picks(r.stock_rows, nodeid, ui::slot_edits_of(*r.actor), ui::customization_edits_of(*r.actor));
        for (const codecs::CustomizationRow& row : r.stock_rows.customization)
            if (r.stock == nullptr && row.head.actornodeid == nodeid) r.stock = &row;
        if (r.stock != nullptr && !r.edited_rows.customization.empty()) r.edited = &r.edited_rows.customization.front();
        return r;
    }
};

// F16 C6b: the carried body and equipment rows, every word named and read only. They sit on the global levels, not
// on an object of this map, so there is nothing here to write them through.
class BodyRowAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "body_row"; }
    std::string_view summary() const override {
        return "The carried CR15BodyCR (animation binding: component and 17 clip/animation-set pairs, all core) and "
               "CR15NetPlayerEquipmentCR rows (weaponslot, abilityslot, grenadeslot by gear name, weaponarm). Read only.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("type", FieldType::Text, {}, false, "the carried table"), field("row", FieldType::Number, {}, false, "the row index")};
    }
    bool fields_vary() const override { return true; }
    bool entity_fields_read_only() const override { return true; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.unscoped) return;
        const auto& files = scope.shell->session().carried().files;
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (codecs::flat_cr_words(files[i].type_name).empty()) continue;
            const std::optional<codecs::FlatCrFile> table = table_of(scope, i);
            for (std::size_t r = 0; table && r < table->rows.size(); ++r) {
                Entity e;
                e.id = "body:" + std::to_string(i) + ":" + std::to_string(r), e.sub = files[i].type_name;
                e.unreachable = "E_CORE", e.why = "the rows sit on the global level, not on an object of this map";
                e.key[0] = i, e.key[1] = r;
                if (!emit(std::move(e))) return;
            }
        }
    }
    std::vector<FieldDescriptor> fields(const EntityScope&, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        std::string_view type;   // a row type's name; never keyed
        if (const auto type_text = e.sub.text_form()) type = *type_text;
        for (const codecs::FlatCrWord& w : codecs::flat_cr_words(type)) {
            const bool gear = !codecs::equipment_gear_names(w.name).empty();
            FieldDescriptor d = field(std::string(w.name), gear ? FieldType::Enum : FieldType::Text, {}, false, std::string(w.role));
            for (std::string_view g : codecs::equipment_gear_names(w.name)) d.items.emplace_back(g);
            out.push_back(std::move(d));
        }
        return out;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        if (d.label == "type") return value_of(id_json(e.sub));
        if (d.label == "row") return value_of(static_cast<u64>(e.key[1]));
        const std::optional<codecs::FlatCrFile> table = table_of(scope, e.key[0]);
        if (!table || e.key[1] >= table->rows.size()) return {};
        std::string_view type;
        if (const auto type_text = e.sub.text_form()) type = *type_text;
        for (const codecs::FlatCrWord& w : codecs::flat_cr_words(type)) {
            if (w.name != d.label) continue;
            const u64 v = codecs::flat_cr_word(table->rows[e.key[1]], w);
            for (std::string_view g : codecs::equipment_gear_names(w.name))
                if (static_cast<u64>(rad_hash(g)) == v) return value_of(std::string(g));
            if (w.size == 4 || w.name == "weaponarm") return value_of(v);
            return value_of(v == codecs::kNoSymbol ? std::string("none") : ui::display_symbol(scope.shell->session().names(), v));
        }
        return {};
    }

private:
    static std::optional<codecs::FlatCrFile> table_of(const EntityScope& scope, std::size_t file) {
        const auto& files = scope.shell->session().carried().files;
        if (file >= files.size()) return std::nullopt;
        std::ifstream         in(scope.shell->session().corpus() / files[file].locator, std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Result<codecs::FlatCrFile> decoded = codecs::decode_flat_cr_rows(bytes);
        if (!decoded.has_value()) return std::nullopt;
        return std::move(decoded.value());
    }
};

// The editor's own view, which the user sets from the View menu: one entity, kept in the editor settings.
class ViewportAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "viewport"; }
    std::string_view summary() const override {
        return "The editor viewport's settings (one entity, id viewport): fov_deg is its vertical field of view in "
               "degrees, 20 to 120, as the View menu's slider sets it; show_stale_lighting (View > Show unfinished "
               "Lighting) stripes the objects that need a bake, and false shows them with their last bake, or probe "
               "light when they have none; show_map_cost (View > Map cost) opens or closes the Map cost window, "
               "whose numbers the map_cost read returns; debug (View > Debug) is how the viewport draws the level: off, "
               "wireframe (triangle edges), unlit (surface colours without lighting), normals (which way each surface "
               "faces, as a colour) or overdraw (brighter where more surfaces are drawn over each other); it is not "
               "saved and never shows in Game View. Not part of the map.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("fov_deg", FieldType::Number, "deg", true), field("show_stale_lighting", FieldType::Bool, "", true),
                field("show_map_cost", FieldType::Bool, "", true),
                enumerated(field("debug", FieldType::Enum, {}, true), {"off", "wireframe", "unlit", "normals", "overdraw"})};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (!scope.unscoped) return;
        Entity e;
        e.id = "viewport";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope&, const Entity&, const FieldDescriptor& d) const override {
        if (d.label == "fov_deg") return value_of(Json(static_cast<double>(ui::viewport_fov_deg())));
        if (d.label == "show_stale_lighting") return value_of(Json(ui::stale_lighting_shown()));
        if (d.label == "show_map_cost") return value_of(Json(ui::map_cost_window_open()));
        if (d.label == "debug") return value_of(Json(std::string(shell::debug_view_name(shell::debug_view()))));
        return {};
    }
    Status write(OpContext& ctx, const Entity&, const Json& fields) const override {
        Status status;
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            const Json& v = fields.items()[i];
            if (fields.keys()[i] == "show_stale_lighting" || fields.keys()[i] == "show_map_cost") {
                if (!v.is_bool()) status.add(agent_error("E_FIELD_TYPE", "viewport: " + fields.keys()[i] + " is true or false", {}));
            } else if (fields.keys()[i] == "debug") {
                if (!v.is_string() || !shell::debug_view_from_name(v.as_string()))
                    status.add(agent_error("E_FIELD_RANGE", "viewport: debug is one of off, wireframe, unlit, normals, overdraw", {}));
            } else if (fields.keys()[i] != "fov_deg") {
                status.add(agent_error("E_FIELD_UNKNOWN", "viewport: no field " + fields.keys()[i] + "; the fields are fov_deg, show_stale_lighting, show_map_cost and debug", {}));
            } else if (!v.is_number() || !(v.as_number() >= ui::kViewFovMinDeg && v.as_number() <= ui::kViewFovMaxDeg)) {
                status.add(agent_error("E_FIELD_RANGE", "viewport: fov_deg is a number of degrees from 20 to 120", {}));
            }
        }
        if (!status.ok() || ctx.dry_run) return status;   // not a document edit: the batch's rollback cannot revert it
        if (fields.is_object() && !fields["fov_deg"].is_null()) ui::set_viewport_fov_deg(static_cast<f32>(fields["fov_deg"].as_number()));
        if (fields.is_object() && fields["show_stale_lighting"].is_bool()) ui::set_stale_lighting_shown(fields["show_stale_lighting"].as_bool());
        if (fields.is_object() && fields["show_map_cost"].is_bool()) ui::set_map_cost_window_open(fields["show_map_cost"].as_bool());
        if (fields.is_object() && fields["debug"].is_string()) shell::set_debug_view(*shell::debug_view_from_name(fields["debug"].as_string()));
        return status;
    }
    std::vector<std::string_view> written_labels() const override { return {"fov_deg", "show_stale_lighting", "show_map_cost", "debug"}; }
};

// Preferences > Interface > Layout (View > Layout): one entity, kept in the editor settings, not part of the map.
class PreferencesAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "preferences"; }
    std::string_view summary() const override {
        return "The editor's preferences (one entity, id preferences), read only: layout is the window layout the next start "
               "uses, always \"new\"; layout_running is the one this session started with (\"classic\" only when the editor was "
               "started with --layout old). The Quest data folder is quest.source.set. Not part of the map.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("layout", FieldType::Text, "", false), field("layout_running", FieldType::Text, "", false)};
    }
    bool entity_fields_read_only() const override { return true; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (!scope.unscoped) return;
        Entity e;
        e.id = "preferences";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope&, const Entity&, const FieldDescriptor& d) const override {
        if (d.label == "layout") return value_of(std::string("new"));
        if (d.label == "layout_running") return value_of(std::string(ui::published_layout().new_layout_running ? "new" : "classic"));
        return {};
    }
    Status write(OpContext&, const Entity&, const Json& fields) const override {
        Status status;
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            if (label == "layout" || label == "layout_running") {
                status.add(agent_error("E_FIELD_READ_ONLY", "preferences: " + label + " can't be set, because the editor always starts with its one layout. "
                                                            "For the old layout the user starts EchoConstruct.exe with --layout old", {}));
            } else {
                status.add(agent_error("E_FIELD_UNKNOWN", "preferences: no field " + label + "; the fields are layout and layout_running", {}));
            }
        }
        return status;
    }
};

// The skeletons of the level's models, decoded and read only: bone data stays fixed (design decision).
class SkeletonAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "skeleton"; }
    std::string_view summary() const override {
        return "The CSkeletonResource of each model the level's load list gives one (a body, a rigged prop): joint count, "
               "joint names with their parents, and the bind pose's extent. Read only: bone data stays fixed.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("model", FieldType::Text, {}, false, "the model the skeleton belongs to"),
                field("joints", FieldType::Number, {}, false, "the joint count"),
                field("root", FieldType::Text, {}, false, "the first joint without a parent"),
                field("joint_names", FieldType::Text, {}, false, "each joint index, name and <parent index"),
                field("bind_pose", FieldType::Text, {}, false, "the bind pose's model-space extent, or why the skeleton is unreadable")};
    }
    bool entity_fields_read_only() const override { return true; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.unscoped) return;
        for (const ui::SkeletonView& v : skeletons(scope)) {
            Entity e;
            e.id = KeyText("skeleton:", HexKey(v.model), IdKind::Model), e.sub = v.name, e.key[0] = v.model;
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const std::vector<ui::SkeletonView> all = skeletons(scope);
        const auto v = std::ranges::find(all, static_cast<u64>(e.key[0]), &ui::SkeletonView::model);
        if (v == all.end()) return {};
        if (d.label == "model") return value_of(v->name);
        if (d.label == "joints") return value_of(static_cast<u64>(v->joints.size()));
        if (d.label == "root") {
            const auto root = std::ranges::find(v->joints, -1, &ui::SkeletonJointView::parent);
            return value_of(root == v->joints.end() ? std::string("none") : root->name);
        }
        if (d.label == "joint_names") return value_of(ui::skeleton_joint_list(*v));
        if (d.label == "bind_pose") return value_of(v->why.empty() ? v->bind_pose : v->why);
        return {};
    }

private:
    static std::vector<ui::SkeletonView> skeletons(const EntityScope& scope) {
        const ui::EditorSession& session = scope.shell->session();
        return ui::level_skeletons(session.carried(), session.corpus(), session.names());
    }
};

// ---------------------------------------------------------------------------------------------------------------
// Particle emitters (PARTICLES P4): one entity per CParticleEffectCR row, id "fx:<actor>.<component index>". The
// card's fields plus the effect's inputs (param.<label>), read through the game's effect catalog.

namespace particle = model::particle;

Symbol64 input_symbol(std::string_view name) { return static_cast<Symbol64>(static_cast<u64>(rad_hash(name))); }

// The inputs a uniform shorthand writes; it is editable when the effect takes at least one of them.
struct Shorthand {
    std::string_view                label;
    std::array<std::string_view, 3> inputs;
};
constexpr Shorthand kShorthands[] = {{"rate_scale", {"EmissionRateScale"}},
                                     {"life_scale", {"ParticleLifeScale"}},
                                     {"particle_scale", {"ParticleScaleX", "ParticleScaleY"}},
                                     {"emitter_scale", {"EmitterScaleX", "EmitterScaleY", "EmitterScaleZ"}}};
constexpr std::string_view kColorScale = "ColorScale";
constexpr std::string_view kSpawnColor = "SpawnColor";
constexpr f32              kMaxColourScale = 8.f;

KeyText effect_id(u64 effect) { return KeyText({}, HexKey(effect, foundation::k0xHex16), IdKind::Asset); }
FieldRead effect_value(u64 effect) { return value_of(id_json(effect_id(effect))); }

std::optional<u64> symbol_value(const model::FieldValue* v) {
    if (v == nullptr) return std::nullopt;
    if (const Symbol64* s = std::get_if<Symbol64>(&v->v)) return static_cast<u64>(*s);
    if (const u64* w = std::get_if<u64>(&v->v)) return *w;
    return std::nullopt;
}

std::optional<bool> flag_value(const model::FieldValue* v) {
    if (v == nullptr) return std::nullopt;
    return std::visit([](const auto& x) -> std::optional<bool> {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, bool>) return x;
        else if constexpr (std::is_integral_v<T>) return x != 0;
        else return std::nullopt;
    }, v->v);
}

model::FieldValue* stored_mut(model::ComponentInstance& comp, std::string_view field_name) {
    const std::optional<FieldId> id = inspect::field_id(comp.system, field_name);
    if (!id) return nullptr;
    const auto it = std::ranges::find(comp.fields, *id, &std::pair<FieldId, model::FieldValue>::first);
    return it == comp.fields.end() ? nullptr : &it->second;
}

u32 lanes_of(particle::ParamType t) { return t == particle::ParamType::Unknown ? 0 : static_cast<u32>(t) + 1; }

KeyText input_label(const importers::EffectParamName* input, Symbol64 name) {
    // The catalog's fallback label ("param 0x...") has a space; a field label is one token.
    if (input != nullptr && !input->label.empty() && input->label.find(' ') == std::string::npos) return input->label;
    return KeyText({}, HexKey(static_cast<u64>(name), foundation::k0xHex16), IdKind::Field);
}

// One emitter as its fields read it: the row, its effect (null when the catalog is not read or the effect is not the
// game's) and its stored overrides.
struct Emitter {
    const model::ComponentInstance*             comp{};
    std::shared_ptr<const importers::EffectCatalog> catalog;
    const importers::StockEffect*                effect{};
    std::vector<particle::EffectParam>           stored;
    bool                                         stored_ok{};

    const importers::EffectParamName* input(Symbol64 name) const {
        if (effect == nullptr) return nullptr;
        const auto it = std::ranges::find(effect->params, name, &importers::EffectParamName::name);
        return it == effect->params.end() ? nullptr : &*it;
    }
    const particle::EffectParam* own(Symbol64 name) const {
        const auto it = std::ranges::find(stored, name, &particle::EffectParam::name);
        return it == stored.end() ? nullptr : &*it;
    }
    // The value the emitter plays: its own override, else the effect's default.
    std::optional<particle::EffectParam> value(Symbol64 name) const {
        if (const particle::EffectParam* p = own(name)) return *p;
        if (effect != nullptr) {
            const auto it = std::ranges::find(effect->defaults, name, &particle::EffectParam::name);
            if (it != effect->defaults.end()) return *it;
        }
        return std::nullopt;
    }
};

Emitter emitter_of(const model::ComponentInstance& comp, bool with_params) {
    Emitter em;
    em.comp    = &comp;
    em.catalog = ui::effect_catalog();
    if (const std::optional<u64> asset = symbol_value(stored(comp, "assetname")); asset && em.catalog) em.effect = em.catalog->find(*asset);
    if (with_params) {
        Result<std::vector<particle::EffectParam>> read = particle::read_params(comp);
        em.stored_ok = read.has_value();
        if (read.has_value()) em.stored = std::move(read.value());
    }
    return em;
}

// The input a colour write solves: ColorScale, else SpawnColor (the begin colour is base x ColorScale x SpawnColor).
std::optional<Symbol64> tint_input(const Emitter& em) {
    for (std::string_view n : {kColorScale, kSpawnColor}) {
        if (em.input(input_symbol(n)) != nullptr) return input_symbol(n);
    }
    return std::nullopt;
}

// Why a colour write cannot reach the emitter's begin hue; empty when it can.
std::string colour_unreachable(const Emitter& em) {
    if (em.effect == nullptr) return "PARTICLE.UNKNOWN_EFFECT: the effect is not one of the game's (or the effect list is not read yet), so its colour is unknown";
    if (!em.effect->base_colour) return "PARTICLE.NO_BASE_COLOUR: this effect's colour is part of the effect itself, not a value an input scales";
    if (!tint_input(em)) return "PARTICLE.NO_INPUT: the effect takes neither ColorScale nor SpawnColor, so its colour cannot be tinted";
    return {};
}

FieldRead param_read(const particle::EffectParam& p, FieldType type) {
    if (type == FieldType::Number) return value_of(num(p.v[0], 4));
    if (type == FieldType::Colour) return colour_of({p.v[0], p.v[1], p.v[2]});
    if (type == FieldType::Vec3) return value_of(vec_json({p.v[0], p.v[1], p.v[2]}, 4));
    Json lanes = Json::array();
    for (u32 i = 0; i < lanes_of(p.type); ++i) lanes.push(num(p.v[i], 4));
    return value_of(std::move(lanes));
}

FieldDescriptor param_field(const Emitter& em, Symbol64 name, particle::ParamType type, bool colour) {
    const KeyText label = KeyText("param.").append(input_label(em.input(name), name));
    if (type == particle::ParamType::Unknown) {
        return field(label, FieldType::Text, {}, false, "PARTICLE.PARAM.TYPE_UNKNOWN: stored with a type the editor does not know; kept as is");
    }
    FieldDescriptor d = type == particle::ParamType::Real ? field(label, FieldType::Number, {}, true)
                      : type == particle::ParamType::Real3 ? field(label, colour ? FieldType::Colour : FieldType::Vec3, colour ? "linear" : "", true)
                      : field(label, FieldType::Text, type == particle::ParamType::Real2 ? "[x,y]" : "[x,y,z,w]", true);
    d.nullable = true;
    return d;
}

std::optional<u64> stem_value(std::string_view s) {
    if (!s.starts_with("0x") && !s.starts_with("0X")) return std::nullopt;
    u64 v = 0;
    const auto [end, ec] = std::from_chars(s.data() + 2, s.data() + s.size(), v, 16);
    return ec == std::errc{} && end == s.data() + s.size() && s.size() > 2 ? std::optional<u64>(v) : std::nullopt;
}

// PARTICLES Â§3.7 (A1): the map's edited copies of game particle effects, made by effect.fork or the Effect card. Each
// write is one History step through the same recipe function the Effect panel uses.
class EffectRecipeAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "effect_recipe"; }
    std::string_view summary() const override {
        return "Every edited copy of a game particle effect in this map (fxr:0x<key>; effect.fork makes one): base, texture.<row> and graph.<row> "
               "(stems {k:catalog,domain:effect_parts} lists; a graph must bind like the one it replaces), default.<input> (the effect's own "
               "input values, numbers or \"a,b,c\"), users, emitters.";
    }
    bool fields_vary() const override { return true; }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("base", FieldType::Ref, {}, false, "the game effect it copies"), field("label", FieldType::Text, {}, true),
                field("users", FieldType::Number, {}, false, "emitters playing it"),
                field("emitters", FieldType::Text, {}, false, "PARTICLE.EDIT.COMPOSE_UNAVAILABLE: composing emitters from several effects waits for the effect codec")};
    }
    std::vector<std::string_view> written_labels() const override { return {"*", "label"}; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        for (const model::Resource& r : scope.shell->document().resources) {
            if (r.kind != model::ResourceKind::ParticleEffectEdit) continue;
            Entity e;
            e.id = KeyText("fxr:").append(effect_id(static_cast<u64>(r.name)));
            e.key[0] = static_cast<u64>(r.name);
            if (!emit(std::move(e))) return;
        }
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const override {
        if (!id.starts_with("fxr:")) return std::nullopt;
        return EntityAdapter::resolve(scope, id, sub);
    }
    std::vector<FieldDescriptor> fields(const EntityScope& scope, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        const model::ParticleEffectEditBody* body = scope.shell ? ui::effect_fork_body(scope.shell->document(), e.key[0]) : nullptr;
        const importers::StockEffect* base = body ? stock_of(*body) : nullptr;
        if (base == nullptr) return out;
        const std::string lock = ui::fork_texture_lock(*scope.shell, *body);
        for (std::size_t i = 0; i < base->textures.size(); ++i) {
            FieldDescriptor d = field("texture." + std::to_string(i), FieldType::Ref, {}, lock.empty() && base->table_verified[1], lock.empty() ? std::string("a texture stem") : lock);
            if (!base->table_verified[1]) d.why_readonly = "PARTICLE.EDIT.TABLE_UNVERIFIED: the effect's texture table could not be located";
            out.push_back(std::move(d));
        }
        for (std::size_t i = 0; i < base->graphs.size(); ++i) {
            FieldDescriptor d = field("graph." + std::to_string(i), FieldType::Ref, {}, base->table_verified[0], "a graph stem that binds like this one");
            if (!base->table_verified[0]) d.why_readonly = "PARTICLE.EDIT.TABLE_UNVERIFIED: the effect's graph table could not be located";
            out.push_back(std::move(d));
        }
        for (const model::particle::EffectParam& p : base->defaults) {
            FieldDescriptor d = field(KeyText("default.").append(default_label(*base, p.name)), p.type == model::particle::ParamType::Real ? FieldType::Number : FieldType::Text, {}, base->d4_verified);
            if (!base->d4_verified) d.why_readonly = "PARTICLE.EDIT.D4_UNVERIFIED: the effect's input defaults could not be located";
            out.push_back(std::move(d));
        }
        return out;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const model::ParticleEffectEditBody* body = scope.shell ? ui::effect_fork_body(scope.shell->document(), e.key[0]) : nullptr;
        if (body == nullptr) return {};
        const KeyText& n = d.label;
        if (n == "base") return effect_value(static_cast<u64>(body->base));
        if (n == "label") return value_of(body->label.value_or(""));
        if (n == "users") return value_of(static_cast<u64>(ui::emitters_playing(scope.shell->document(), e.key[0]).size()));
        if (n == "emitters") return value_of(std::string(body->emitters.empty() ? "the base's own" : "composed"));
        const importers::StockEffect* base = stock_of(*body);
        if (base == nullptr) return {};
        const auto swapped = [](const std::vector<std::pair<u32, Symbol64>>& rows, u32 row, u64 stock) {
            const auto at = std::ranges::find(rows, row, &std::pair<u32, Symbol64>::first);
            return at != rows.end() ? static_cast<u64>(at->second) : stock;
        };
        if (const std::optional<u32> row = indexed_key(n, "texture."); row && *row < base->textures.size()) return effect_value(swapped(body->textures, *row, base->textures[*row]));
        if (const std::optional<u32> row = indexed_key(n, "graph."); row && *row < base->graphs.size()) return effect_value(swapped(body->graphs, *row, base->graphs[*row]));
        for (const model::particle::EffectParam& p : base->defaults) {
            if (n != KeyText("default.").append(default_label(*base, p.name))) continue;
            const auto own = std::ranges::find(body->defaults, p.name, &model::particle::EffectParam::name);
            const model::particle::EffectParam& v = own != body->defaults.end() ? *own : p;
            const u32 lanes = v.type == model::particle::ParamType::Unknown ? 0 : static_cast<u32>(v.type) + 1;
            if (lanes == 1) return value_of(num(v.v[0], 4));
            std::string text;
            for (u32 k = 0; k < lanes; ++k) text += (k ? "," : "") + std::to_string(v.v[k]);
            return value_of(text);
        }
        return {};
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        const model::ParticleEffectEditBody* body = ui::effect_fork_body(ctx.shell.document(), e.key[0]);
        if (body == nullptr) return refused("E_TARGET_GONE", ctx, KeyText(e.id).text(" is gone"));
        const importers::StockEffect* base = stock_of(*body);
        if (base == nullptr) return refused("PARTICLE.CATALOG_MISSING", ui::effect_catalog_unavailable());
        model::ParticleEffectEditBody next = *body;
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& n = fields.keys()[i];
            const Json&        v = fields.items()[i];
            if (n.starts_with('$')) continue;
            if (n == "label") {
                next.label = v.as_string();
                continue;
            }
            const std::optional<u32> texture = indexed(n, "texture."), graph = indexed(n, "graph.");
            if (texture || graph) {
                const std::size_t rows = texture ? base->textures.size() : base->graphs.size();
                const u32 row = texture ? *texture : *graph;
                const std::optional<u64> key = stem_value(v.as_string());
                if (row >= rows) return refused("E_FIELD_UNKNOWN", n + ": the effect has " + std::to_string(rows) + " such rows");
                if (!key) return refused("E_FIELD_TYPE", n + " takes a stem 0x<hex>");
                auto& swaps = texture ? next.textures : next.graphs;
                const auto at = std::ranges::lower_bound(swaps, row, {}, &std::pair<u32, Symbol64>::first);
                if (at != swaps.end() && at->first == row) at->second = static_cast<Symbol64>(*key);
                else swaps.insert(at, {row, static_cast<Symbol64>(*key)});
                if (texture) {
                    if (const std::string lock = ui::fork_texture_lock(ctx.shell, *body, *key); !lock.empty()) return refused(lock.substr(0, lock.find(':')), n + ": " + lock.substr(lock.find(':') + 2));
                }
                continue;
            }
            const auto input = std::ranges::find_if(base->defaults, [&](const model::particle::EffectParam& p) { return KeyText("default.").append(default_label(*base, p.name)) == n; });
            if (input == base->defaults.end()) return refused("E_FIELD_UNKNOWN", ctx, KeyText(n + " is not a field of ").append(e.id));
            const auto own = std::ranges::find(next.defaults, input->name, &model::particle::EffectParam::name);
            model::particle::EffectParam p = own != next.defaults.end() ? *own : *input;
            const u32 lanes = p.type == model::particle::ParamType::Unknown ? 0 : static_cast<u32>(p.type) + 1;
            if (v.is_number()) {
                p.v[0] = static_cast<f32>(v.as_number());
            } else if (v.is_array()) {
                for (std::size_t k = 0; k < v.size() && k < lanes; ++k) p.v[k] = static_cast<f32>(v[k].as_number());
            } else {
                std::string_view rest = v.as_string();
                for (u32 k = 0; k < lanes && !rest.empty(); ++k) {
                    const std::size_t comma = rest.find(',');
                    const std::string lane(rest.substr(0, comma));
                    char* end = nullptr;
                    p.v[k] = std::strtof(lane.c_str(), &end);
                    if (end == lane.c_str()) return refused("E_FIELD_TYPE", n + " takes numbers separated by commas");
                    rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
                }
            }
            if (own != next.defaults.end()) *own = p;
            else next.defaults.push_back(p);
        }
        return ui::set_effect_recipe(ctx.shell, e.key[0], std::move(next), "Edit the effect copy");
    }

private:
    static const importers::StockEffect* stock_of(const model::ParticleEffectEditBody& body) {
        const std::shared_ptr<const importers::EffectCatalog> catalog = ui::effect_catalog();
        return catalog ? catalog->find(static_cast<u64>(body.base)) : nullptr;
    }
    static KeyText default_label(const importers::StockEffect& base, Symbol64 name) {
        const auto p = std::ranges::find(base.params, name, &importers::EffectParamName::name);
        return p != base.params.end() ? KeyText(p->label) : KeyText({}, HexKey(static_cast<u64>(name)), IdKind::Field);
    }
    static std::optional<u32> indexed_key(const KeyText& label, std::string_view prefix) {
        if (const auto text = label.text_form()) return indexed(*text, prefix);
        return std::nullopt;   // a keyed label is an input default, never a row
    }
    static std::optional<u32> indexed(std::string_view label, std::string_view prefix) {
        if (!label.starts_with(prefix)) return std::nullopt;
        u32 v = 0;
        const std::string_view digits = label.substr(prefix.size());
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), v);
        return ec == std::errc{} && end == digits.data() + digits.size() && !digits.empty() ? std::optional<u32>(v) : std::nullopt;
    }
};

class ParticleAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "particle"; }
    std::string_view summary() const override {
        return "Every particle emitter (fx:<object>.<card index>): its effect (a stem or a label {k:catalog,domain:effects} lists), offset/rot/scale, "
               "begin colour (linear, solved through the effect's ColorScale), the inputs the effect takes as param.<label> (null resets one to the "
               "effect's own value) and the tint/rate/life/size shorthands.";
    }
    bool fields_vary() const override { return true; }
    std::vector<FieldDescriptor> kind_fields() const override {
        std::vector<FieldDescriptor> f{
            field("effect", FieldType::Ref, {}, true),
            field("effect_name", FieldType::Text, {}, false, "follows effect"),
            field("attach", FieldType::Ref, {}, false, "pick the attach point with set_fields on the object's Particle effect card (kind component, field \"Attach to\")"),
            field("pos", FieldType::Vec3, "m", false, "the emitter's world position: move the object with transform ops, or set offset"),
            ranged(field("offset", FieldType::Vec3, "m", true), -100, 100),
            ranged(field("rot", FieldType::Vec3, "deg", true), -360, 360),
            ranged(field("scale", FieldType::Vec3, "x", true), 0.01, 100),
            field("ignore_attach_rot", FieldType::Bool, {}, true),
            field("keep_updating", FieldType::Bool, {}, true),
            field("colour", FieldType::Colour, "linear", true),
            field("colour_end", FieldType::Colour, "linear", false, "the effect's end colour is part of the effect itself"),
            enumerated(field("colour_from", FieldType::Enum, {}, false, "where colour comes from"), {"override", "effect", "unknown"}),
            enumerated(field("draw", FieldType::Enum, {}, false, "the effect's own draw kind"), {"billboard", "ribbon", "mesh", "mixed", "unknown"}),
            field("quest", FieldType::Text, {}, false, "Quest exports drop the game's particle effects"),
            field("preview", FieldType::Text, {}, false, "what the editor's preview draws for it"),
            field("tint", FieldType::Colour, "linear", true),
            ranged(field("tint_alpha", FieldType::Number, {}, true), 0, kMaxColourScale)};
        for (const Shorthand& s : kShorthands) f.push_back(ranged(field(std::string(s.label), FieldType::Number, {}, true), 0, 100));
        return f;
    }
    std::vector<std::string_view> written_labels() const override {
        std::vector<std::string_view> w{"*", "effect", "offset", "rot", "scale", "ignore_attach_rot", "keep_updating", "colour", "tint", "tint_alpha"};
        for (const Shorthand& s : kShorthands) w.push_back(s.label);
        return w;
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const model::Document& doc = scope.shell->document();
        for_scoped_actors(scope, [&](const ActorRow& row) {
            const model::Actor* actor = model::find_actor(doc, row.id);
            if (actor == nullptr) return true;
            for (u32 i = 0; i < actor->components.size(); ++i) {
                if (!particle::is_particle(actor->components[i])) continue;
                const Result<particle::EmitterPose> pose = particle::emitter_world_pose(doc, actor->id, i);
                Entity e;
                e.id = "fx:" + std::to_string(static_cast<u32>(actor->id)) + "." + std::to_string(i);
                e.pos = pose.has_value() ? pose.value().world.pos : centre_of(row.bounds);
                e.region = region_at(scope, *e.pos);
                e.key[0] = static_cast<u32>(actor->id), e.key[1] = i;
                if (!emit(std::move(e))) return false;
            }
            return true;
        });
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const override {
        if (!id.starts_with("fx:")) return std::nullopt;
        return EntityAdapter::resolve(scope, id, sub);
    }
    std::vector<FieldDescriptor> fields(const EntityScope& scope, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        const model::ComponentInstance* comp = component_of(scope.shell, e);
        if (comp == nullptr) return out;
        const Emitter em = emitter_of(*comp, true);
        const auto set_readonly = [&out](std::string_view label, std::string why) {
            const auto d = std::ranges::find(out, label, &FieldDescriptor::label);
            d->editable = false, d->why_readonly = std::move(why);
        };
        if (std::string why = colour_unreachable(em); !why.empty() && !g_mutant_particle_colour_unchecked) set_readonly("colour", std::move(why));
        const importers::EffectParamName* colour_scale = em.input(input_symbol(kColorScale));
        if (colour_scale == nullptr) {
            set_readonly("tint", "PARTICLE.NO_INPUT: the effect takes no ColorScale input");
            set_readonly("tint_alpha", "PARTICLE.NO_INPUT: the effect takes no ColorScale input");
        } else if (colour_scale->type != particle::ParamType::Real4) {
            set_readonly("tint_alpha", "PARTICLE.NO_INPUT: the effect's ColorScale has no alpha lane");
        }
        for (const Shorthand& s : kShorthands) {
            if (std::ranges::none_of(s.inputs, [&](std::string_view n) { return !n.empty() && em.input(input_symbol(n)) != nullptr; })) {
                set_readonly(s.label, "PARTICLE.NO_INPUT: the effect takes none of its inputs");
            }
        }
        if (em.effect != nullptr) {
            for (const importers::EffectParamName& input : em.effect->params) {
                const std::optional<particle::EffectParam> v = em.value(input.name);
                FieldDescriptor d = param_field(em, input.name, v ? v->type : input.type, input.colour);
                if (std::ranges::none_of(out, [&d](const FieldDescriptor& k) { return k.label == d.label; })) out.push_back(std::move(d));
            }
        }
        for (const particle::EffectParam& own : em.stored) {
            FieldDescriptor d = param_field(em, own.name, own.type, false);
            if (std::ranges::none_of(out, [&d](const FieldDescriptor& k) { return k.label == d.label; })) out.push_back(std::move(d));
        }
        // A colour this emitter has no value for (no base colour, no default) is not a colour a find could match.
        for (FieldDescriptor& d : out) {
            if (d.type == FieldType::Colour && !read(scope, e, d).linear) d.type = FieldType::Text, d.units = "linear rgb; unknown for this emitter";
        }
        return out;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const model::ComponentInstance* comp = component_of(scope.shell, e);
        if (comp == nullptr) return {};
        const KeyText& n = d.label;
        if (n == "pos") return value_of(vec_json(*e.pos));
        if (n == "effect") {
            const std::optional<u64> asset = symbol_value(stored(*comp, "assetname"));
            return asset ? effect_value(*asset) : FieldRead{};
        }
        if (n == "attach") {
            const std::optional<u64> attach = symbol_value(stored(*comp, "attachment"));
            return attach && *attach != 0 ? effect_value(*attach) : FieldRead{};
        }
        for (const auto& [label, card] : {std::pair{"offset", "offset"}, std::pair{"rot", "rot"}, std::pair{"scale", "scale"}}) {
            if (n != label) continue;
            const model::FieldValue* v = stored(*comp, card);
            const Vec3* x = v ? std::get_if<Vec3>(&v->v) : nullptr;
            return x ? value_of(vec_json(*x, 4)) : FieldRead{};
        }
        for (const auto& [label, card] : {std::pair{"ignore_attach_rot", "ignoreattachrot"}, std::pair{"keep_updating", "updateondisable"}}) {
            if (n != label) continue;
            const std::optional<bool> on = flag_value(stored(*comp, card));
            return on ? value_of(Json(*on)) : FieldRead{};
        }
        if (n == "preview") {
            std::string reason;
            return value_of(std::string(ui::no_particle_preview(ui::particle_key(ActorId{static_cast<u32>(e.key[0])}, static_cast<u32>(e.key[1])), reason) ? "fallback" : "running"));
        }
        const Emitter em = emitter_of(*comp, true);
        if (n == "effect_name") {
            if (em.effect != nullptr) return value_of(em.effect->label);
            const std::optional<u64> asset = symbol_value(stored(*comp, "assetname"));
            return asset ? value_of("effect " + foundation::id_name(*asset, IdKind::Asset)) : FieldRead{};
        }
        if (n == "colour") {
            const std::optional<std::array<f32, 3>> c = importers::effective_colour(em.effect, em.stored);
            return c ? colour_of(*c) : FieldRead{};
        }
        if (n == "colour_end") return em.effect && em.effect->end_colour ? colour_of(*em.effect->end_colour) : FieldRead{};
        if (n == "colour_from") {
            if (em.own(input_symbol(kColorScale)) || em.own(input_symbol(kSpawnColor))) return value_of(std::string("override"));
            return value_of(std::string(importers::effective_colour(em.effect, em.stored) ? "effect" : "unknown"));
        }
        if (n == "draw") {
            constexpr std::string_view kDraw[] = {"billboard", "ribbon", "mesh", "mixed", "unknown"};
            return value_of(std::string(kDraw[static_cast<std::size_t>(em.effect ? em.effect->draw : importers::EffectDraw::Unknown)]));
        }
        if (n == "quest") return value_of(std::string(em.effect == nullptr || em.effect->pc_only ? "dropped on Quest" : "kept on Quest"));
        if (n == "tint" || n == "tint_alpha") {
            const std::optional<particle::EffectParam> v = em.value(input_symbol(kColorScale));
            if (!v) return {};
            if (n == "tint") return colour_of({v->v[0], v->v[1], v->v[2]});
            return v->type == particle::ParamType::Real4 ? value_of(num(v->v[3], 4)) : FieldRead{};
        }
        for (const Shorthand& s : kShorthands) {
            if (n != s.label) continue;
            for (std::string_view input : s.inputs) {
                if (input.empty()) continue;
                if (const std::optional<particle::EffectParam> v = em.value(input_symbol(input))) return value_of(num(v->v[0], 4));
            }
            return {};
        }
        if (n.starts_with("param.")) {
            for (const particle::EffectParam& own : em.stored) {
                if (KeyText("param.").append(input_label(em.input(own.name), own.name)) == n) return param_read(own, d.type);
            }
            if (em.effect != nullptr) {
                for (const importers::EffectParamName& input : em.effect->params) {
                    if (KeyText("param.").append(input_label(&input, input.name)) != n) continue;
                    const std::optional<particle::EffectParam> v = em.value(input.name);
                    return v ? param_read(*v, d.type) : FieldRead{};
                }
            }
        }
        return {};
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        const model::Actor* actor = model::find_actor(ctx.shell.document(), ActorId{static_cast<u32>(e.key[0])});
        if (actor == nullptr || e.key[1] >= actor->components.size() || !particle::is_particle(actor->components[e.key[1]])) {
            return refused("E_TARGET_GONE", ctx, KeyText(e.id).text(" is gone"));
        }
        model::ComponentInstance next = actor->components[e.key[1]];
        Emitter em = emitter_of(next, true);
        if (!em.stored_ok) return refused("PARTICLE.PARAMS_UNREADABLE", ctx, KeyText(e.id).text(": its effect inputs could not be read, so nothing was written"));
        // The effect first: the inputs and colour written beside it are the new effect's.
        if (const Json* v = fields.find("effect")) {
            if (em.catalog == nullptr || em.catalog->all().empty()) return refused("PARTICLE.CATALOG_MISSING", ui::effect_catalog_unavailable());
            const importers::StockEffect* to = find_effect(*em.catalog, v->as_string());
            if (to == nullptr) return refused("E_FIELD_ENUM", "effect takes a stem (0x<hex>) or a label {\"k\":\"catalog\",\"domain\":\"effects\"} lists, not \"" + v->as_string() + "\"");
            model::FieldValue* asset = stored_mut(next, "assetname");
            if (asset == nullptr) return refused("PARTICLE.FIELD_MISSING", ctx, KeyText(e.id).text(" stores no effect name"));
            if (Symbol64* s = std::get_if<Symbol64>(&asset->v)) *s = static_cast<Symbol64>(to->name);
            else if (u64* w = std::get_if<u64>(&asset->v)) *w = to->name;
            else return refused("PARTICLE.FIELD_MISSING", ctx, KeyText(e.id).text(" stores its effect name in a form the editor does not write"));
            em.effect = to;
        }
        const auto put_param = [&](particle::EffectParam p) -> Status {
            Result<model::ComponentInstance> r = particle::set_param(next, p);
            if (!r.has_value()) return refused_from(r);
            next = std::move(r.value());
            Result<std::vector<particle::EffectParam>> again = particle::read_params(next);
            if (!again.has_value()) return refused_from(again);
            em.stored = std::move(again.value());
            return {};
        };
        // A new override starts from the value the emitter plays, so lanes the write leaves alone keep theirs.
        const auto param_for = [&](Symbol64 name) -> std::optional<particle::EffectParam> {
            if (std::optional<particle::EffectParam> v = em.value(name)) return v;
            const importers::EffectParamName* input = em.input(name);
            if (input == nullptr) return std::nullopt;
            particle::EffectParam p{.name = name, .type = input->type, .raw_type = static_cast<u32>(input->type)};
            if (name == input_symbol(kColorScale) || name == input_symbol(kSpawnColor)) p.v = {1, 1, 1, 1};
            return p;
        };
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& n = fields.keys()[i];
            const Json&        v = fields.items()[i];
            if (n == "effect" || n.starts_with('$')) continue;
            if (n == "offset" || n == "rot" || n == "scale") {
                model::FieldValue* f = stored_mut(next, n);
                Vec3* x = f ? std::get_if<Vec3>(&f->v) : nullptr;
                if (x == nullptr) return refused("PARTICLE.FIELD_MISSING", ctx, KeyText(e.id).text(" stores no ").text(n));
                *x = vec3_from(v);
            } else if (n == "ignore_attach_rot" || n == "keep_updating") {
                model::FieldValue* f = stored_mut(next, n == "keep_updating" ? "updateondisable" : "ignoreattachrot");
                const bool on = v.as_bool();
                const bool set = f && std::visit([on](auto& x) -> bool {
                    using T = std::decay_t<decltype(x)>;
                    if constexpr (std::is_same_v<T, bool>) {
                        x = on;
                        return true;
                    } else if constexpr (std::is_integral_v<T>) {
                        x = static_cast<T>(on ? 1 : 0);
                        return true;
                    } else {
                        return false;
                    }
                }, f->v);
                if (!set) return refused("PARTICLE.FIELD_MISSING", ctx, KeyText(e.id).text(" stores no ").text(n));
            } else if (n == "colour") {
                const bool unchecked = g_mutant_particle_colour_unchecked && em.effect != nullptr && tint_input(em);
                if (std::string why = colour_unreachable(em); !why.empty() && !unchecked) return refused(why.substr(0, why.find(':')), n + ": " + why.substr(why.find(':') + 2));
                const std::array<f32, 3> base = em.effect->base_colour.value_or(std::array<f32, 3>{1, 1, 1});
                // tint = target / (base x the other input): effective_colour multiplies them back to the target.
                const Symbol64 solved = *tint_input(em);
                std::optional<particle::EffectParam> scale = param_for(solved);
                const std::optional<particle::EffectParam> spawn = em.value(input_symbol(solved == input_symbol(kColorScale) ? kSpawnColor : kColorScale));
                const Vec3 target = vec3_from(v);
                const f32 want[3] = {target.x, target.y, target.z};
                for (u32 c = 0; c < 3; ++c) {
                    const f32 under = base[c] * (spawn ? spawn->v[c] : 1.f);
                    if (under <= 0.f && want[c] > 0.f && !g_mutant_particle_colour_unchecked) {
                        return refused("PARTICLE.COLOUR_CHANNEL_ZERO", std::string("colour: the effect's ") + "rgb"[c]
                                                                           + " channel is 0 (its base colour times the other colour input), so no tint can raise it");
                    }
                    scale->v[c] = under > 0.f ? std::clamp(want[c] / under, 0.f, kMaxColourScale) : scale->v[c];
                }
                if (Status s = put_param(*scale); !s.ok()) return s;
            } else if (n == "tint" || n == "tint_alpha") {
                std::optional<particle::EffectParam> scale = param_for(input_symbol(kColorScale));
                if (!scale) return refused("PARTICLE.NO_INPUT", n + ": the effect takes no ColorScale input");
                if (n == "tint") {
                    const Vec3 t = vec3_from(v);
                    if (std::max({t.x, t.y, t.z}) > kMaxColourScale) return refused("E_FIELD_RANGE", "tint channels are 0..8");
                    scale->v[0] = t.x, scale->v[1] = t.y, scale->v[2] = t.z;
                } else {
                    if (scale->type != particle::ParamType::Real4) return refused("PARTICLE.NO_INPUT", "tint_alpha: the effect's ColorScale has no alpha lane");
                    scale->v[3] = static_cast<f32>(v.as_number());
                }
                if (Status s = put_param(*scale); !s.ok()) return s;
            } else if (const auto s = std::ranges::find(kShorthands, n, &Shorthand::label); s != std::end(kShorthands)) {
                bool wrote = false;
                for (std::string_view input : s->inputs) {
                    if (input.empty() || em.input(input_symbol(input)) == nullptr) continue;
                    std::optional<particle::EffectParam> p = param_for(input_symbol(input));
                    p->v[0] = static_cast<f32>(v.as_number());
                    if (Status st = put_param(*p); !st.ok()) return st;
                    wrote = true;
                }
                if (!wrote) return refused("PARTICLE.NO_INPUT", n + ": the effect takes none of its inputs");
            } else if (n.starts_with("param.")) {
                const std::string_view wanted = std::string_view(n).substr(6);
                std::optional<Symbol64> name;
                for (const particle::EffectParam& own : em.stored) {
                    if (input_label(em.input(own.name), own.name) == wanted) name = own.name;
                }
                if (!name && em.effect != nullptr) {
                    for (const importers::EffectParamName& input : em.effect->params) {
                        if (input_label(&input, input.name) == wanted) name = input.name;
                    }
                }
                if (!name) return refused("PARTICLE.NO_INPUT", n + ": the effect has no input " + std::string(wanted));
                if (v.is_null() && !g_mutant_particle_null_as_zero) {
                    if (em.own(*name) == nullptr) continue;   // erasing an absent override changes nothing
                    Result<model::ComponentInstance> r = particle::erase_param(next, *name);
                    if (!r.has_value()) return refused_from(r);
                    next = std::move(r.value());
                    Result<std::vector<particle::EffectParam>> again = particle::read_params(next);
                    if (!again.has_value()) return refused_from(again);
                    em.stored = std::move(again.value());
                    continue;
                }
                std::optional<particle::EffectParam> p = param_for(*name);
                const u32 lanes = lanes_of(p->type);
                if (v.is_null()) {
                    p->v = {};
                } else if (v.is_number()) {
                    if (lanes != 1) return refused("E_FIELD_TYPE", n + " takes " + std::to_string(lanes) + " numbers");
                    p->v[0] = static_cast<f32>(v.as_number());
                } else {
                    if (!v.is_array() || v.size() != lanes) return refused("E_FIELD_TYPE", n + " takes " + std::to_string(lanes) + " numbers");
                    for (u32 k = 0; k < lanes; ++k) p->v[k] = static_cast<f32>(v[k].as_number());
                }
                if (Status st = put_param(*p); !st.ok()) return st;
            }
        }
        return ctx.shell.replace_component(actor->id, static_cast<int>(e.key[1]), std::move(next), "Set particle effect");
    }

private:
    static const model::ComponentInstance* component_of(const ui::EditorController* shell, const Entity& e) {
        if (shell == nullptr) return nullptr;
        const model::Actor* actor = model::find_actor(shell->document(), ActorId{static_cast<u32>(e.key[0])});
        return actor && e.key[1] < actor->components.size() ? &actor->components[e.key[1]] : nullptr;
    }
};

// Every object with Animated mover rows, and the triggers of the graphs that actually run them (ui::mover_drivers): what
// the Inspector's Animated mover card shows.
template <class Point>
Json platform_rows(const model::Actor& a, const Point& point) {
    Json rows = Json::array();
    for (std::size_t i = 0; i < a.components.size(); ++i) {
        const model::ComponentInstance& row = a.components[i];
        const model::PlatformPointFields* fields = model::platform_point_fields_of(row.system);
        if (fields == nullptr) continue;
        const auto same = std::count_if(a.components.begin(), a.components.begin() + static_cast<std::ptrdiff_t>(i),
                                        [&](const model::ComponentInstance& other) { return other.system == row.system; });
        Json entry = Json::object();
        entry.set("card", card_title(row.system) + (same > 0 ? " #" + std::to_string(same + 1) : std::string()));
        for (const auto& [field, value] : row.fields) {
            const Vec3* v = std::get_if<Vec3>(&value.v);
            if (v != nullptr && field == fields->begin) entry.set("start", point(*v));
            if (v != nullptr && field == fields->end) entry.set("end", point(*v));
        }
        rows.push(std::move(entry));
    }
    return rows;
}

class MoverAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "mover"; }
    std::string_view summary() const override {
        return "Objects with Animated mover rows (doors): drivers (the attached script graphs whose EnablePlatform runs them) and each "
               "driver's open_on and close_on triggers, {event, name, graph, node} (round events, state entries such as main_loop_enter, the "
               "level's own). prefab.apply builds one (slide, rotate, door or platform); a trigger is edited in its graph (the Movement card, or the script ops).";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        const std::string why = "read from the graphs that drive it: edit the trigger in its graph";
        return {field("name", FieldType::Text, {}, false, "the object's name"), field("drivers", FieldType::Text, {}, false, why),
                field("open_on", FieldType::Text, {}, false, why), field("close_on", FieldType::Text, {}, false, why),
                field("collision_off_while_open", FieldType::Bool, {}, false,
                      "a driver turns the object's collision off for the open and on at the close (a door; a lift stays solid)"),
                field("rows", FieldType::Text, {}, false,
                      "each moving-platform row: {card, start, end}, world points; edit them as the card's Path start (world) and Path end (world)"),
                field("left_behind", FieldType::Text, {}, false,
                      "null when its rows start where it stands; else {home, at}: the rows still start at home, so in game it jumps back "
                      "there (validate VAL.MOVER.LEFT_BEHIND, fix reaim_platform_rows)")};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        for (const model::Actor& a : scope.shell->document().actors) {
            if (!ui::is_mover(a) || !(scope.unscoped || scope.has_actor(a.id))) continue;
            Entity e;
            e.id     = handle_of(a);
            e.key[0] = static_cast<u32>(a.id);
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        if (scope.shell == nullptr) return {};
        const ui::EditorController& c = *scope.shell;
        const auto actor = std::ranges::find_if(c.document().actors, [&](const model::Actor& a) { return static_cast<u32>(a.id) == e.key[0]; });
        if (actor == c.document().actors.end()) return {};
        if (d.label == "name") {
            if (const auto renamed = c.editor_labels().find(static_cast<u64>(actor->nodeid)); renamed != c.editor_labels().end()) {
                return value_of(renamed->second);
            }
            const ui::ActorLabel own = ui::actor_label_of(*actor, c.session().names());
            const bool recovered = own.source != ui::LabelSource::Hash && own.source != ui::LabelSource::Prefab;
            return value_of(recovered ? own.text : ui::object_ref_label(c.document(), *actor, c.session().names(), &c.editor_labels()));
        }
        const auto point = [](Vec3 v) {
            Json xyz = Json::array();
            for (const f32 f : {v.x, v.y, v.z}) xyz.push(Json(static_cast<double>(f)));
            return xyz;
        };
        if (d.label == "rows") return value_of(platform_rows(*actor, point));
        if (d.label == "left_behind") {
            const std::optional<model::RowsLeftBehind> behind =
                model::platform_rows_left_behind(*actor, c.import_pose(static_cast<u64>(actor->nodeid)));
            if (!behind) return value_of(Json());
            Json out = Json::object();
            out.set("sure", Json(behind->stock_pose.has_value()));
            out.set("home", point(behind->home));
            out.set("at", point(behind->at));
            return value_of(std::move(out));
        }
        const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
        if (store == nullptr) return value_of(Json::array());
        const std::vector<ui::MoverDriver> drivers = ui::mover_drivers(c.document(), *store, c.session().export_map_name(), actor->id);
        Json list = Json::array();
        if (d.label == "drivers") {
            for (const ui::MoverDriver& driver : drivers) list.push(driver.graph);
            return value_of(std::move(list));
        }
        if (d.label == "collision_off_while_open") {
            return value_of(Json(std::ranges::any_of(drivers, &ui::MoverDriver::collision_off_while_open)));
        }
        const bool opens = d.label == "open_on";
        const script::EventRegistry& events = level_events(c);
        for (const ui::MoverDriver& driver : drivers) {
            for (const ui::MoverTrigger& t : driver.triggers) {
                if (t.opens != opens) continue;
                Json row = Json::object();
                if (t.event != 0) {
                    set_id(row, "event", HexKey(t.event, foundation::k0xHex16), IdKind::Event);
                    if (const script::EventRef* known = events.find(t.event)) {
                        row.set("name", known->name);
                        row.set("event_name", known->name);
                    }
                } else {
                    row.set("entry", std::string(t.type));
                }
                row.set("graph", driver.graph);
                row.set("node", Json(t.node));
                list.push(std::move(row));
            }
        }
        return value_of(std::move(list));
    }
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<MoverAdapter>());
    register_entity_adapter(std::make_unique<CustomizationAdapter>());
    register_entity_adapter(std::make_unique<BodyRowAdapter>());
    register_entity_adapter(std::make_unique<SkeletonAdapter>());
    register_entity_adapter(std::make_unique<ViewportAdapter>());
    register_entity_adapter(std::make_unique<PreferencesAdapter>());
    register_entity_adapter(std::make_unique<ActorAdapter>());
    register_entity_adapter(std::make_unique<ComponentAdapter>());
    register_entity_adapter(std::make_unique<LightAdapter>(false));
    register_entity_adapter(std::make_unique<LightAdapter>(true));
    register_entity_adapter(std::make_unique<ParticleAdapter>());
    register_entity_adapter(std::make_unique<EffectRecipeAdapter>());
    register_entity_adapter(std::make_unique<VolumetricAdapter>());
    register_entity_adapter(std::make_unique<MaterialAdapter>());
    register_entity_adapter(std::make_unique<TextureSlotAdapter>());
    register_entity_adapter(std::make_unique<ScreenAdapter>());
    register_entity_adapter(std::make_unique<ColourSourceAdapter>());
    register_entity_adapter(std::make_unique<SoundZoneAdapter>());
    register_entity_adapter(std::make_unique<VisZoneAdapter>());
    register_entity_adapter(std::make_unique<QuestAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
