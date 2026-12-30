#include "agent/entity_registry.hpp"

#include <echo/foundation/primitives.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <unordered_set>

#include <ui/controller.hpp>
#include <ui/project_assets.hpp>
#include <ui/scene_groups.hpp>

#include "agent/row_source.hpp"

#include "agent/colour_query.hpp"
#include "agent/colour_rows.hpp"
#include "agent/drawn_geometry.hpp"
#include "agent/placement.hpp"
#include "agent/spatial_math.hpp"
#include "agent/texture_files.hpp"

namespace echo::agent {
namespace {

std::vector<std::unique_ptr<EntityAdapter>>& owned_adapters() {
    static std::vector<std::unique_ptr<EntityAdapter>> adapters;
    return adapters;
}
std::vector<const EntityAdapter*>& adapter_views() {
    static std::vector<const EntityAdapter*> views;
    return views;
}

constexpr std::pair<std::string_view, std::string_view> kNotCovered[] = {
    {"vis_zone (stock, unedited)", "carried PVS volumes are not Document data; a stock zone is listed once it has been edited"},
    {"baked lighting", "lightmaps and probes are bake outputs: change the lights or volumetric rows, then rebake (bake_stale)"},
};

// The bridge answers within 30 s. The default keeps an interactive find quick and leaves the rest undecided.
constexpr std::chrono::milliseconds kPixelBudget{8000};
constexpr std::chrono::milliseconds kPixelWaitBudget{25000};

constexpr std::string_view kOps = "eq, ne, lt, gt, between, contains, glob, hue_between, near_colour, sat_gt";

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message), {})});
}

std::string folded(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// An agent message naming a label or id: its keys by name (FWR-149 R3), against the open document.
std::string shown(const KeyText& key) {
    static const ui::NameTable no_names;
    const ui::DisplayRefs refs = ui::display_refs();
    return ui::shown_key_text(key, refs.names != nullptr ? *refs.names : no_names, refs.document);
}

bool box_has(const Aabb& b, Vec3 p) noexcept {
    return p.x >= b.lo.x && p.x <= b.hi.x && p.y >= b.lo.y && p.y <= b.hi.y && p.z >= b.lo.z && p.z <= b.hi.z;
}

// A filter's or a `fields` entry's field: a label, a glob over labels, or "*<type>*" for every field of a type.
struct FieldPattern {
    std::string              text;
    std::optional<FieldType> type;
    bool                     glob{};
    bool names_text(std::string_view label) const {
        const std::string f = folded(label);
        return glob ? glob_match(text, f) : f == text;
    }
    // A keyed label (a field known by its hash) matches by its folded spelling, read in place: any glob, or exactly
    // (a non-glob, non-type pattern holds no '*' or '?'). Never reached for a type pattern.
    bool names(const KeyText& label) const {
        if (const auto t = label.text_form()) return names_text(*t);
        return label.glob_match(text);
    }
    bool matches(const FieldDescriptor& d) const {
        if (type) return d.type == *type;
        return names(d.label) || std::ranges::any_of(d.aliases, [this](const KeyText& a) { return names(a); });
    }
    // The key a row's values use: the alias this exact name spells, else the label.
    const KeyText& key_for(const FieldDescriptor& d) const {
        if (type || glob || names(d.label)) return d.label;
        const auto alias = std::ranges::find_if(d.aliases, [this](const KeyText& a) { return names(a); });
        return alias != d.aliases.end() ? *alias : d.label;
    }
};

FieldPattern pattern_of(std::string_view given) {
    FieldPattern p{folded(given)};
    if (p.text.size() > 2 && p.text.front() == '*' && p.text.back() == '*') {
        std::string inner = p.text.substr(1, p.text.size() - 2);
        if (inner == "color") inner = "colour";
        for (std::size_t i = 0; i < std::size(kFieldTypeNames); ++i) {
            if (kFieldTypeNames[i] == inner) p.type = static_cast<FieldType>(i);
        }
    }
    p.glob = !p.type && p.text.find_first_of("*?") != std::string::npos;
    return p;
}

enum class Op : u8 { Eq, Ne, Lt, Gt, Between, Contains, Glob, Colour };
enum class Verdict : u8 { Pass, Fail, Unknown };

struct Filter {
    std::string  given;
    FieldPattern field;
    Op           op{};
    Json         value;
    double          lo{}, hi{};
    ColourFilter colour;
    f32          min_coverage{0.02f};
};

KeyText entity_key(std::string_view kind, const KeyText& id, const KeyText& sub) {
    KeyText key(kind);
    key.text("\x1f").append(id).text("\x1f").append(sub);
    return key;
}

bool is_pair(const Json& v) { return v.is_array() && v.size() == 2 && v[std::size_t{0}].is_number() && v[1].is_number(); }

// Colour terms on one field fold into one ColourFilter, so hue_between plus sat_gt test the same colour (and, for
// pixels, the same texels).
Result<std::vector<Filter>> parse_filters(const Json& list) {
    using Out = Result<std::vector<Filter>>;
    std::vector<Filter> out;
    if (list.is_null()) return Out(std::move(out));
    if (!list.is_array()) return refuse<std::vector<Filter>>("E_ARGS", "find: filters is [{field, op, value}]");
    std::vector<std::pair<std::string, Json>> colour_terms;   // field -> parse_colour_filter args
    std::vector<f32> colour_coverage;
    for (const Json& f : list.items()) {
        const Json& field = f["field"];
        const Json& op    = f["op"];
        const Json& value = f["value"];
        if (!field.is_string() || field.as_string().empty() || !op.is_string()) return refuse<std::vector<Filter>>("E_ARGS", "find: a filter is {field, op, value}; op is one of " + std::string(kOps));
        const std::string& name = op.as_string();
        const std::string  label = "find: filter " + field.as_string() + " " + name;
        if (name == "hue_between" || name == "near_colour" || name == "sat_gt") {
            const std::string key = folded(field.as_string());
            auto it = std::ranges::find(colour_terms, key, &std::pair<std::string, Json>::first);
            if (it == colour_terms.end()) {
                colour_terms.emplace_back(key, Json::object());
                colour_coverage.push_back(0.02f);
                it = colour_terms.end() - 1;
            }
            Json& term = it->second;
            if (name == "hue_between") {
                if (!is_pair(value)) return refuse<std::vector<Filter>>("E_ARGS", label + " takes [lo,hi] in degrees (lo > hi wraps through 0)");
                term.set("hue", value);
            } else if (name == "near_colour") {
                Json near = value;
                if (value.is_array()) near = Json::object(), near.set("srgb", value);
                if (!near.is_object()) return refuse<std::vector<Filter>>("E_ARGS", label + " takes [r,g,b] (sRGB 0..1) or {srgb, tol_deg?}");
                term.set("near", near);
            } else {
                if (!value.is_number()) return refuse<std::vector<Filter>>("E_ARGS", label + " takes a saturation 0..1");
                term.set("min_sat", value);
            }
            if (f["min_val"].is_number()) term.set("min_val", f["min_val"]);
            if (f["min_coverage"].is_number()) colour_coverage[static_cast<std::size_t>(it - colour_terms.begin())] = static_cast<f32>(std::clamp(f["min_coverage"].as_number(), 0.0, 1.0));
            continue;
        }
        Filter out_f{field.as_string(), pattern_of(field.as_string())};
        out_f.value = value;
        if (name == "eq" || name == "ne") {
            if (value.is_null() || value.is_object()) return refuse<std::vector<Filter>>("E_ARGS", label + " takes a number, true/false, text or [x,y,z]");
            out_f.op = name == "eq" ? Op::Eq : Op::Ne;
        } else if (name == "lt" || name == "gt") {
            if (!value.is_number()) return refuse<std::vector<Filter>>("E_ARGS", label + " takes a number");
            out_f.op = name == "lt" ? Op::Lt : Op::Gt;
            out_f.lo = out_f.hi = value.as_number();
        } else if (name == "between") {
            if (!is_pair(value)) return refuse<std::vector<Filter>>("E_ARGS", label + " takes [lo,hi]");
            out_f.op = Op::Between;
            out_f.lo = value[std::size_t{0}].as_number(), out_f.hi = value[1].as_number();
        } else if (name == "contains") {
            if (!value.is_string()) return refuse<std::vector<Filter>>("E_ARGS", label + " takes text");
            out_f.op = Op::Contains;
        } else if (name == "glob") {
            if (!value.is_string()) return refuse<std::vector<Filter>>("E_ARGS", label + " takes a pattern such as \"*lobby*/actor_*\" (* and ?, any case)");
            out_f.op = Op::Glob;
        } else {
            return refuse<std::vector<Filter>>("E_ARGS", "find: unknown op \"" + name + "\"; ops are " + std::string(kOps));
        }
        out.push_back(std::move(out_f));
    }
    for (std::size_t i = 0; i < colour_terms.size(); ++i) {
        Json& term = colour_terms[i].second;
        if (term["hue"].is_null() && term["near"].is_null()) term.set("hue", Json::parse("[0,360]").value());
        if (!term["hue"].is_null() && !term["near"].is_null()) return refuse<std::vector<Filter>>("E_ARGS", "find: " + colour_terms[i].first + " takes hue_between or near_colour, not both");
        Result<ColourFilter> colour = parse_colour_filter(term);
        if (!colour.has_value()) return Out(std::vector<Diagnostic>(colour.diagnostics().begin(), colour.diagnostics().end()));
        Filter f{colour_terms[i].first, pattern_of(colour_terms[i].first), Op::Colour};
        f.colour       = colour.value();
        f.min_coverage = colour_coverage[i];
        // Colour terms are the costly ones on texture slots; they go last so cheaper filters reject first.
        out.push_back(std::move(f));
    }
    return Out(std::move(out));
}

bool close(double a, double b) { return std::fabs(a - b) <= 1e-4 * std::max(1.0, std::fabs(b)); }

bool equal(const Json& have, const Json& want) {
    if (want.is_number()) return have.is_number() && close(have.as_number(), want.as_number());
    if (want.is_bool()) return have.is_bool() && have.as_bool() == want.as_bool();
    if (want.is_string()) return have.is_string() && folded(have.as_string()) == folded(want.as_string());
    if (!want.is_array() || !have.is_array() || have.size() != want.size()) return false;
    for (std::size_t i = 0; i < want.size(); ++i) {
        if (!have[i].is_number() || !want[i].is_number() || !close(have[i].as_number(), want[i].as_number())) return false;
    }
    return true;
}

Verdict test_field(const Filter& f, const FieldDescriptor& d, const FieldRead& r) {
    if (f.op == Op::Colour) {
        if (d.type != FieldType::Colour) return Verdict::Fail;
        if (r.linear) return f.colour.matches(hsv_of_linear(*r.linear)) ? Verdict::Pass : Verdict::Fail;
        if (r.pixels && r.pixels->texels > 0) return r.pixels->coverage(f.colour) >= f.min_coverage ? Verdict::Pass : Verdict::Fail;
        return Verdict::Unknown;
    }
    const Json& v = r.value;
    if (v.is_null()) return d.computed ? Verdict::Unknown : Verdict::Fail;
    switch (f.op) {
        case Op::Eq: return equal(v, f.value) ? Verdict::Pass : Verdict::Fail;
        case Op::Ne: return equal(v, f.value) ? Verdict::Fail : Verdict::Pass;
        case Op::Lt: return v.is_number() && v.as_number() < f.lo ? Verdict::Pass : Verdict::Fail;
        case Op::Gt: return v.is_number() && v.as_number() > f.lo ? Verdict::Pass : Verdict::Fail;
        case Op::Between: {
            const double lo = std::min(f.lo, f.hi), hi = std::max(f.lo, f.hi);
            return v.is_number() && v.as_number() >= lo && v.as_number() <= hi ? Verdict::Pass : Verdict::Fail;
        }
        case Op::Contains:
            return v.is_string() && folded(v.as_string()).find(folded(f.value.as_string())) != std::string::npos ? Verdict::Pass : Verdict::Fail;
        case Op::Glob:
            return v.is_string() && glob_match(folded(f.value.as_string()), folded(v.as_string())) ? Verdict::Pass : Verdict::Fail;
        case Op::Colour: break;
    }
    return Verdict::Fail;
}

Json pixels_json(const HueHistogram& h, const ColourFilter& colour) {
    Json out = Json::object();
    out.set("coverage", num(h.coverage(colour), 3));
    const ColourHsv mean = h.mean_passing(ColourFilter{0.0f, 360.0f, colour.min_sat, colour.min_val});
    out.set("mean_hue", num(mean.hue, 1));
    out.set("mean_sat", num(mean.sat, 3));
    out.set("texels", h.texels);
    Json size = Json::array();
    size.push(static_cast<u64>(h.width)), size.push(static_cast<u64>(h.height));
    out.set("size", std::move(size));
    return out;
}

Json rendered(const FieldRead& r, const EntityScope& scope) {
    if (r.linear) return colour_json(*r.linear);
    if (r.pixels && r.value.is_null()) return pixels_json(*r.pixels, scope.coverage_colour);
    return r.value;
}

// One entity's fields and the reads made of them; a field is read at most once.
struct EntityReads {
    const EntityAdapter&          adapter;
    const EntityScope&            scope;
    const Entity&                 entity;
    std::vector<FieldDescriptor>  fields;
    std::vector<std::optional<FieldRead>> reads;
    EntityReads(const EntityAdapter& a, const EntityScope& s, const Entity& e) : adapter(a), scope(s), entity(e), fields(a.fields(s, e)), reads(fields.size()) {}
    const FieldRead& get(std::size_t i) {
        if (!reads[i]) reads[i] = adapter.read(scope, entity, fields[i]);
        return *reads[i];
    }
};

// Cheap fields first: a filter decided by them never reads a computed field.
Verdict evaluate(const Filter& f, EntityReads& er, bool computed, std::vector<std::size_t>& passed, bool& matched_any) {
    bool unknown = false, pass = false;
    for (std::size_t i = 0; i < er.fields.size(); ++i) {
        const FieldDescriptor& d = er.fields[i];
        if (d.computed != computed || !f.field.matches(d)) continue;
        matched_any = true;
        const Verdict v = test_field(f, d, er.get(i));
        if (v == Verdict::Pass) pass = true, passed.push_back(i);
        if (v == Verdict::Unknown) unknown = true;
    }
    return pass ? Verdict::Pass : unknown ? Verdict::Unknown : Verdict::Fail;
}

bool has_computed_match(const Filter& f, const std::vector<FieldDescriptor>& fields) {
    return std::ranges::any_of(fields, [&f](const FieldDescriptor& d) { return d.computed && f.field.matches(d); });
}

Json descriptor_json(const FieldDescriptor& d) {
    Json out = Json::object();
    out.set("label", id_json(d.label));
    out.set("type", std::string(field_type_name(d.type)));
    if (!d.units.empty()) out.set("units", d.units);
    if (d.range) {
        Json range = Json::array();
        range.push(num(d.range->first, 4)), range.push(num(d.range->second, 4));
        out.set("range", std::move(range));
    }
    if (!d.items.empty()) {
        Json items = Json::array();
        for (const std::string& item : d.items) items.push(item);
        out.set("items", std::move(items));
    }
    out.set("editable", d.editable);
    if (!d.editable && !d.why_readonly.empty()) out.set("why_readonly", d.why_readonly);
    if (d.computed) out.set("computed", true);
    if (!d.aliases.empty()) {
        Json aliases = Json::array();
        for (const KeyText& a : d.aliases) aliases.push(id_json(a));
        out.set("aliases", std::move(aliases));
    }
    return out;
}

void add_identity(Json& row, const EntityAdapter& a, const Entity& e, const EntityScope& scope) {
    row.set("kind", std::string(a.kind()));
    row.set("id", id_json(e.id));
    if (!e.sub.empty()) row.set("sub", id_json(e.sub));
    if (e.region) row.set("region", scope.region_name(*e.region));
    if (e.pos) row.set("pos", vec_json(*e.pos));
}

std::vector<const EntityAdapter*> chosen(std::span<const EntityAdapter* const> given) {
    const std::span<const EntityAdapter* const> all = given.empty() ? entity_adapters() : given;
    return {all.begin(), all.end()};
}

std::string kind_list(std::span<const EntityAdapter* const> adapters) {
    std::string out;
    for (const EntityAdapter* a : adapters) out += (out.empty() ? "" : ", ") + std::string(a->kind());
    return out;
}


}  // namespace

Json bake_stale_json(const EntityScope& scope) {
    if (scope.bake_stale) return *scope.bake_stale;
    if (scope.shell == nullptr || !scope.shell->bake_delta().known) return Json();
    return Json(scope.shell->bake_delta().lighting_stale || scope.shell->bake_delta().probes_stale);
}

bool EntityScope::has_point(Vec3 p) const noexcept {
    if (actor_terms) return false;
    // A team half or mid is decided by its plane alone: lights and volumetric rows can sit outside the rows' box.
    const auto holds = [p](const Region& r) {
        if (!r.has_plane) return r.contains(p);
        const f32 d = (p.x - r.plane_point.x) * r.plane_normal.x + (p.y - r.plane_point.y) * r.plane_normal.y + (p.z - r.plane_point.z) * r.plane_normal.z;
        return r.slab_half > 0.f ? std::fabs(d) <= r.slab_half : d * r.plane_sign >= 0.f;
    };
    if (!regions.empty() && std::ranges::none_of(regions, holds)) return false;
    if (where.box && !box_has(*where.box, p)) return false;
    if (where.within) {
        const Vec3 c = where.within->first;
        const f32  dx = p.x - c.x, dy = p.y - c.y, dz = p.z - c.z;
        if (dx * dx + dy * dy + dz * dz > where.within->second * where.within->second) return false;
    }
    if (where.geometry_box && !contains(*where.geometry_box, p)) return false;
    return true;
}

std::string EntityScope::region_name(u16 region) const {
    return snap != nullptr && region < snap->regions().list.size() ? snap->regions().list[region].name : std::string();
}

Result<EntityScope> entity_scope(const ui::EditorController* shell, const SceneSnapshot& snap, const Json& where, const render::LiveScene* live_scene) {
    EntityScope s;
    s.shell = shell, s.snap = &snap, s.live = live_scene;
    if (!where.is_null()) {
        EntityScope everything;
        everything.shell = shell, everything.snap = &snap;
        WhereLive live;
        live.bounds_of = [&](std::string_view id) -> std::optional<Aabb> {
            for (const ActorRow& row : snap.rows())
                if (row.handle == id) return row.bounds;
            for (const EntityAdapter* a : entity_adapters()) {
                if (a->kind() == "actor" || a->kind() == "component") continue;
                const std::optional<Entity> e = a->resolve(everything, id, "");
                if (!e || !e->pos) continue;
                Vec3 half{};
                for (const FieldDescriptor& d : a->fields(everything, *e))
                    if (d.label == "half") read_vec3(a->read(everything, *e, d).value, half);
                return box_around(*e->pos, half);
            }
            return std::nullopt;
        };
        if (shell != nullptr) {
            live.selection = [&] {
                std::vector<std::string> handles;
                for (const ActorRow& row : snap.rows())
                    if (shell->selection().contains(row.id)) handles.push_back(row.handle);
                return handles;
            };
            live.named = [&](const std::vector<std::string>& globs) {
                const ui::EditorLabels&  given = shell->editor_labels();
                std::vector<std::string> handles;
                for (const ActorRow& row : snap.rows()) {
                    const auto label = given.find(row.nodeid);
                    if (std::ranges::any_of(globs, [&](const std::string& g) { return glob_match(g, row.name) || (label != given.end() && glob_match(g, label->second)); }))
                        handles.push_back(row.handle);
                }
                return handles;
            };
            live.in_set = [&](std::string_view name) -> WhereLive::Handles {
                // The sets follow the controller on every read, which is why scene_data takes it non-const.
                const auto& sets = ui::scene_data(const_cast<ui::EditorController&>(*shell)).sets;
                const auto  set = std::ranges::find(sets, name, &ui::SceneSet::name);
                if (set == sets.end()) return std::nullopt;
                std::vector<std::string> handles;
                for (const ActorRow& row : snap.rows())
                    if (std::ranges::binary_search(set->members, row.nodeid)) handles.push_back(row.handle);
                return handles;
            };
            live.children_of = [&](std::string_view handle) -> WhereLive::Handles {
                for (const ActorRow& parent : snap.rows()) {
                    if (parent.handle != handle) continue;
                    std::vector<std::string> handles;
                    for (const model::Actor& actor : shell->document().actors)
                        if (actor.parent && *actor.parent == parent.id) handles.push_back(handle_of(actor));
                    return handles;
                }
                return std::nullopt;
            };
            live.using_model = [&](std::string_view name) -> WhereLive::Handles {
                const auto& sources = shell->import_sources();
                const auto  source = std::ranges::find(sources, name, &ui::ImportSource::name);
                if (source == sources.end()) return std::nullopt;
                std::vector<std::string> handles;
                for (const model::Actor& actor : shell->document().actors) {
                    const u64 model = ui::actor_model_asset(actor);
                    if (model != 0 && std::ranges::find(source->meshes, model) != source->meshes.end()) handles.push_back(handle_of(actor));
                }
                return handles;
            };
            live.carrying_component = [&](std::string_view glob) {
                std::vector<std::string> handles;
                if (const EntityAdapter* cards = find_entity_adapter("component")) {
                    cards->enumerate(everything, [&](Entity&& e) {
                        // A card's object is its actor row's handle and its sub the card title: both text forms.
                        if (const auto id = e.id.text_form())
                            if (const auto card = e.sub.text_form())
                                if (glob_match(glob, *card) && (handles.empty() || handles.back() != *id)) handles.emplace_back(*id);
                        return true;
                    });
                }
                return handles;
            };
        }
        if (live_scene != nullptr) {
            live.geometry_in_box = [drawn = std::make_shared<const DrawnGeometry>(*live_scene, snap)](const ActorRow& row, const Aabb& box) {
                return drawn->intersects_box(row, box);
            };
        }
        Result<Where> parsed = parse_where(where, &live);
        if (!parsed.has_value()) return Result<EntityScope>(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
        s.where    = std::move(parsed.value());
        s.unscoped = false;
        if (std::string problem = where_problem(snap, s.where); !problem.empty()) {
            constexpr std::string_view unknown = "unknown region ";
            if (problem.starts_with(unknown)) {
                std::string names;
                for (const Region& r : snap.regions().list) names += (names.empty() ? "" : ", ") + r.name;
                problem = "no region " + problem.substr(unknown.size()) + " on this map; available: " + (names.empty() ? std::string("none") : names);
            }
            if (!snap.regions().why.empty()) problem += " (" + snap.regions().why + ")";
            return refuse<EntityScope>("E_TARGET_UNKNOWN", std::move(problem));
        }
    }
    const Where& w = s.where;
    for (const std::string& name : w.regions) {
        if (const std::optional<u16> r = snap.regions().find(name)) s.regions.push_back(snap.regions().list[*r]);
    }
    s.actor_terms = !w.kinds.empty() || !w.f2_kinds.empty() || !w.names.empty() || w.tags_all != 0 || w.has_mesh || w.tilted || !w.facings.empty()
                    || !w.teams.empty() || w.created_by || !w.materials.empty() || w.slot_material || !w.handle_sets.empty() || !w.nots.empty() || !w.any.empty();
    for (const u32 i : match_where(snap, w)) {
        const ActorRow& row = snap.row(i);
        s.actors.emplace(static_cast<u32>(row.id), row.region);
    }
    return Result<EntityScope>(std::move(s));
}

std::optional<Entity> EntityAdapter::resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const {
    std::optional<Entity> found;
    enumerate(scope, [&](Entity&& e) {
        if (e.id != id || (!sub.empty() && e.sub != sub)) return true;
        found = std::move(e);
        return false;
    });
    return found;
}

Status EntityAdapter::write(OpContext&, const Entity&, const Json&) const {
    Status s;
    s.add(agent_error("E_NOT_IMPLEMENTED", "set_fields does not write " + std::string(kind()) + " entities yet", {}));
    return s;
}

bool field_label_matches(std::string_view pattern, const FieldDescriptor& d) { return pattern_of(pattern).matches(d); }

// A "keys" field (a clip curve's keys): the whole list [{frame, value, in?, out?}], or {append?:[key...], remove_at?:[index...]}.
static Status check_key_list(const std::string& label, const Json& v) {
    const auto finite  = [](const Json& x) { return x.is_number() && std::isfinite(x.as_number()); };
    const auto refused = [&label](std::string message) {
        return Status(std::vector{agent_error("E_FIELD_TYPE", "set_fields: " + label + " " + std::move(message), {})});
    };
    const auto keys_ok = [&finite](const Json& list) {
        return list.is_array() && std::ranges::all_of(list.items(), [&finite](const Json& k) {
                   return k.is_object() && finite(k["frame"]) && finite(k["value"]) && (k["in"].is_null() || finite(k["in"])) &&
                          (k["out"].is_null() || finite(k["out"]));
               });
    };
    const std::string shape = "takes a list of keys [{frame, value, in?, out?}], or {append?:[key...], remove_at?:[index...]}";
    if (v.is_array()) return keys_ok(v) ? Status{} : refused(shape);
    if (!v.is_object() || v.size() == 0) return refused(shape);
    for (const std::string& key : v.keys()) {
        if (key != "append" && key != "remove_at") return refused(shape + "; not \"" + key + "\"");
    }
    if (v.find("append") != nullptr && !keys_ok(v["append"])) return refused(shape);
    if (v.find("remove_at") != nullptr) {
        const Json& at = v["remove_at"];
        const bool  ok = at.is_array() && std::ranges::all_of(at.items(), [&finite](const Json& i) {
                            return finite(i) && i.as_number() >= 0 && i.as_number() == std::floor(i.as_number());
                        });
        if (!ok) return refused(shape + "; remove_at holds key indices from 0");
    }
    return Status{};
}

Status check_field_writes(std::span<const FieldDescriptor> descriptors, const Json& fields) {
    Status s;
    const auto refuse = [&s](std::string code, const std::string& message) {
        s.add(agent_error(std::move(code), "set_fields: " + message, {}));
        return s;
    };
    const auto finite = [](const Json& v) { return v.is_number() && std::isfinite(v.as_number()); };
    if (!fields.is_object() || fields.size() == 0) return refuse("E_ARGS", "`fields` is an object {label: value}");
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& label = fields.keys()[i];
        if (label.starts_with('$')) continue;
        const Json& v = fields.items()[i];
        const auto d = std::ranges::find_if(descriptors, [&label](const FieldDescriptor& k) { return k.label == label || std::ranges::find(k.aliases, label) != k.aliases.end(); });
        if (d == descriptors.end()) {
            std::string editable;
            for (const FieldDescriptor& k : descriptors) {
                if (k.editable) editable += (editable.empty() ? "" : ", ") + shown(k.label);
            }
            return refuse("E_FIELD_UNKNOWN", "no field \"" + label + "\"; editable here: " + (editable.empty() ? "none" : editable));
        }
        if (!d->editable) {
            const std::size_t colon = d->why_readonly.find(':');
            const bool coded = colon != std::string::npos && colon > 0 && std::ranges::all_of(d->why_readonly.substr(0, colon), [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
            });
            return refuse(coded ? d->why_readonly.substr(0, colon) : "E_FIELD_READONLY",
                          label + " is read-only: " + (d->why_readonly.empty() ? "no editor writes it" : d->why_readonly));
        }
        if (v.is_null() && d->nullable) continue;
        const auto in_range = [&d](double x) { return !d->range || (x >= d->range->first && x <= d->range->second); };
        const std::string range_text = d->range ? num(d->range->first, 4).dump() + ".." + num(d->range->second, 4).dump() : std::string();
        switch (d->type) {
        case FieldType::Number:
            if (!finite(v)) return refuse("E_FIELD_TYPE", label + " takes a number");
            if (!in_range(v.as_number())) return refuse("E_FIELD_RANGE", label + " takes " + range_text);
            break;
        case FieldType::Bool:
            if (!v.is_bool()) return refuse("E_FIELD_TYPE", label + " takes true or false");
            break;
        case FieldType::Enum:
            if (!v.is_string() || std::ranges::find(d->items, v.as_string()) == d->items.end()) {
                std::string items;
                for (const std::string& item : d->items) items += (items.empty() ? "" : ", ") + item;
                return refuse("E_FIELD_ENUM", label + " takes one of " + items);
            }
            break;
        case FieldType::Colour:
            if (!v.is_array() || v.size() != 3) return refuse("E_FIELD_TYPE", label + " takes [r,g,b] (" + d->units + ")");
            for (std::size_t k = 0; k < 3; ++k) {
                if (!finite(v[k])) return refuse("E_FIELD_TYPE", label + " takes [r,g,b] (" + d->units + ")");
                if (v[k].as_number() < 0 || (d->units == "srgb" && v[k].as_number() > 1)) {
                    return refuse("E_FIELD_RANGE", label + " channels are " + (d->units == "srgb" ? "0..1 (srgb)" : "0 or more (linear)"));
                }
            }
            break;
        case FieldType::Vec3:
            if (!v.is_array() || v.size() != 3) return refuse("E_FIELD_TYPE", label + " takes [x,y,z]");
            for (std::size_t k = 0; k < 3; ++k) {
                if (!finite(v[k])) return refuse("E_FIELD_TYPE", label + " takes [x,y,z]");
                if (!in_range(v[k].as_number())) return refuse("E_FIELD_RANGE", label + " lanes take " + range_text);
            }
            break;
        case FieldType::Text:
            if (d->units == "keys") {
                if (Status bad = check_key_list(label, v); !bad.ok()) return bad;
                break;
            }
            if (!v.is_string() && !v.is_array()) return refuse("E_FIELD_TYPE", label + " takes text");
            if (v.is_array()) {
                for (const Json& lane : v.items()) {
                    if (!finite(lane)) return refuse("E_FIELD_TYPE", label + " takes text or an array of numbers");
                }
            }
            break;
        case FieldType::Ref:
            if (!v.is_string()) return refuse("E_FIELD_TYPE", label + " takes an id");
            break;
        }
    }
    return s;
}

std::vector<std::string> write_gaps(std::span<const EntityAdapter* const> adapters) {
    if (adapters.empty()) adapters = entity_adapters();
    std::vector<std::string> gaps;
    for (const EntityAdapter* a : adapters) {
        const std::vector<std::string_view> written = a->written_labels();
        const auto writes = [&written](const KeyText& label) {
            return std::ranges::any_of(written, [&label](std::string_view w) { return label == w; });
        };
        if (writes("*")) continue;
        if (a->fields_vary() && !a->entity_fields_read_only()) gaps.push_back(std::string(a->kind()) + "/*");
        for (const FieldDescriptor& d : a->kind_fields()) {
            if (d.editable && !writes(d.label)) gaps.push_back(std::string(a->kind()) + "/" + shown(d.label));
        }
    }
    return gaps;
}

void register_entity_adapter(std::unique_ptr<EntityAdapter> adapter) {
    adapter_views().push_back(adapter.get());
    owned_adapters().push_back(std::move(adapter));
}

std::span<const EntityAdapter* const> entity_adapters() { return adapter_views(); }

const EntityAdapter* find_entity_adapter(std::string_view kind) {
    for (const EntityAdapter* a : adapter_views()) {
        if (a->kind() == kind) return a;
    }
    return nullptr;
}

std::span<const std::pair<std::string_view, std::string_view>> not_covered_kinds() { return kNotCovered; }

namespace {

using KeySet = std::unordered_set<KeyText, foundation::KeyTextHash, foundation::KeyTextEqual>;

// The entities a nested scope {kinds?, where?, filters?, except?, and?, or?} matches, found or unreachable. Kinds
// default to the outer find's; the where and filters are its own.
Result<KeySet> scope_keys(const EntityScope& outer, const Json& outer_args, const Json& q, std::span<const EntityAdapter* const> given) {
    if (!q.is_object()) return refuse<KeySet>("E_ARGS", "find: except, and, or take scopes {kinds?, where?, filters?} (and, or: a list of them)");
    if (outer.snap == nullptr) return refuse<KeySet>("E_NO_LEVEL", "find: except, and, or need an open level");
    Result<EntityScope> scope = entity_scope(outer.shell, *outer.snap, q["where"], outer.live);
    if (!scope.has_value()) return Result<KeySet>(std::vector<Diagnostic>(scope.diagnostics().begin(), scope.diagnostics().end()));
    scope.value().collision = outer.collision;
    Json args = Json::object();
    args.set("kinds", q.find("kinds") ? q["kinds"] : outer_args["kinds"]);
    for (const char* key : {"filters", "except", "and", "or", "pixels"}) {
        if (q.find(key)) args.set(key, q[key]);
    }
    if (!q.find("pixels") && outer_args.find("pixels")) args.set("pixels", outer_args["pixels"]);
    args.set("max", Json(10000));
    Result<Json> found = find_entities(scope.value(), args, given);
    if (!found.has_value()) return Result<KeySet>(std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end()));
    KeySet keys;
    for (const char* list : {"results", "unreachable"}) {
        for (const Json& row : found.value()[list].items()) keys.insert(entity_key(row["kind"].as_string(), row["id"].as_string(), row["sub"].as_string()));
    }
    return keys;
}

std::string hue_bucket(const Json& colour) {
    if (colour["sat"].as_number() < 0.1) return "grey";
    const int lo = static_cast<int>(colour["hue"].as_number() / 30.0) * 30;
    return std::to_string(lo) + "-" + std::to_string(lo + 30);
}

bool is_colour_value(const Json& v) { return v.is_object() && v.find("hue") && v.find("sat") && v.find("linear"); }

void bump(Json& counts, const std::string& key) { counts.set(key, Json(counts[key].as_number() + 1)); }

Json identity_of(const Json& row) {
    Json id = Json::object();
    id.set("kind", row["kind"]);
    id.set("id", row["id"]);
    if (row.find("sub")) id.set("sub", row["sub"]);
    return id;
}

// Counts per field, per hue bucket of the colour values and per region, and the first rows of each kind.
Json summary_of(const std::vector<Json>& rows) {
    Json fields = Json::object(), hues = Json::object(), regions = Json::object(), samples = Json::array();
    std::map<std::string, int, std::less<>> sampled;
    for (const Json& row : rows) {
        const Json& values = row["values"];
        for (std::size_t i = 0; i < values.keys().size(); ++i) {
            bump(fields, values.keys()[i]);
            if (is_colour_value(values.items()[i])) bump(hues, hue_bucket(values.items()[i]));
        }
        bump(regions, row["region"].is_string() ? row["region"].as_string() : std::string("(none)"));
        if (sampled[row["kind"].as_string()]++ < 3) samples.push(row);
    }
    Json out = Json::object();
    out.set("fields", std::move(fields));
    out.set("hue_buckets", std::move(hues));
    out.set("regions", std::move(regions));
    out.set("samples", std::move(samples));
    return out;
}

// Rows grouped by a value they carry (each of a row's values is a key), by kind or by region; largest groups first.
Json groups_of(const std::vector<Json>& rows, const std::string& by, std::size_t max, std::size_t& total) {
    struct Group {
        Json field, value, kinds = Json::object(), ids = Json::array();
        u64  count{};
    };
    std::map<std::string, Group, std::less<>> groups;
    const auto add = [&](const std::string& key, const Json& field, const Json& value, const Json& row) {
        Group& g = groups[key];
        if (g.count++ == 0) g.field = field, g.value = value;
        bump(g.kinds, row["kind"].as_string());
        if (g.ids.size() < 20) g.ids.push(identity_of(row));
    };
    for (const Json& row : rows) {
        if (by == "kind" || by == "region" || by == "source") {
            add(row[by].as_string(), Json(), row[by], row);
            continue;
        }
        const Json& values = row["values"];
        for (std::size_t i = 0; i < values.keys().size(); ++i) {
            const Json& v = values.items()[i];
            const Json& compared = is_colour_value(v) ? v["linear"] : v;
            add(values.keys()[i] + "\x1f" + compared.dump(), Json(values.keys()[i]), v, row);
        }
    }
    std::vector<const std::pair<const std::string, Group>*> order;
    for (const auto& g : groups) order.push_back(&g);
    std::ranges::stable_sort(order, [](const auto* a, const auto* b) { return a->second.count > b->second.count; });
    total = order.size();
    Json out = Json::array();
    for (std::size_t i = 0; i < order.size() && i < max; ++i) {
        const auto& [key, g] = *order[i];
        Json row = Json::object();
        if (!g.field.is_null()) row.set("field", g.field);
        row.set("value", g.value);
        row.set("count", Json(g.count));
        row.set("kinds", g.kinds);
        row.set("ids", g.ids);
        out.push(std::move(row));
    }
    return out;
}

Result<std::filesystem::path> write_find_file(const Json& full) {
    namespace fs = std::filesystem;
    static u32 serial = 0;
    std::error_code ec;
    const fs::path dir = agent_work_dir();
    fs::create_directories(dir, ec);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const fs::path file = dir / ("find_" + std::to_string(ms) + "_" + std::to_string(++serial) + ".json");
    std::ofstream out(file, std::ios::binary);
    const std::string text = full.dump();
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    if (!out) return refuse<fs::path>("E_IO", "find: could not write " + echo::path_utf8(file));
    return file;
}

}  // namespace

Result<Json> find_entities(const EntityScope& given_scope, const Json& args, std::span<const EntityAdapter* const> given) {
    std::vector<const EntityAdapter*> adapters = chosen(given);
    const bool kinds_named = args["kinds"].is_array();
    if (kinds_named) {
        std::vector<const EntityAdapter*> picked;
        for (const Json& k : args["kinds"].items()) {
            const auto it = std::ranges::find_if(adapters, [&k](const EntityAdapter* a) { return k.is_string() && a->kind() == k.as_string(); });
            if (it == adapters.end()) return refuse<Json>("E_ARGS", "find: unknown kind " + k.dump() + "; kinds are " + kind_list(adapters));
            if (std::ranges::find(picked, *it) == picked.end()) picked.push_back(*it);
        }
        adapters = std::move(picked);
    } else if (!args["kinds"].is_null()) {
        return refuse<Json>("E_ARGS", "find: kinds is a list of kind names");
    }
    Result<std::vector<Filter>> parsed = parse_filters(args["filters"]);
    if (!parsed.has_value()) return Result<Json>(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
    const std::vector<Filter>& filters = parsed.value();
    std::vector<FieldPattern> wanted;
    if (args["fields"].is_array()) {
        for (const Json& f : args["fields"].items()) {
            if (!f.is_string()) return refuse<Json>("E_ARGS", "find: fields is a list of labels or patterns (\"*colour*\")");
            wanted.push_back(pattern_of(f.as_string()));
        }
    }
    const std::size_t max = static_cast<std::size_t>(std::clamp(args["max"].as_number(100.0), 1.0, 10000.0));
    std::size_t start = 0;
    if (const Json* cursor = args.find("cursor")) {
        const std::string text = cursor->is_number() ? std::to_string(static_cast<long long>(cursor->as_number())) : cursor->as_string();
        if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos || text.size() > 9) {
            return refuse<Json>("E_ARGS", "find: cursor is the next_cursor an earlier find returned");
        }
        start = std::stoul(text);
    }
    const std::string group_by = args["group_by"].as_string();
    if (args.find("group_by") && group_by != "value" && group_by != "kind" && group_by != "region" && group_by != "source") {
        return refuse<Json>("E_ARGS", "find: group_by is \"value\", \"kind\", \"region\" or \"source\"");
    }
    const bool summary = args["summary"].as_bool(), to_file = args["to_file"].as_bool();

    std::optional<KeySet> excluded, any_of;
    std::vector<KeySet>   all_of;
    if (const Json* q = args.find("except")) {
        Result<KeySet> keys = scope_keys(given_scope, args, *q, given);
        if (!keys.has_value()) return Result<Json>(std::vector<Diagnostic>(keys.diagnostics().begin(), keys.diagnostics().end()));
        excluded = std::move(keys.value());
    }
    for (const std::string_view combine : {"and", "or"}) {
        const Json* list = args.find(combine);
        if (list == nullptr) continue;
        if (!list->is_array() || list->size() == 0) return refuse<Json>("E_ARGS", "find: " + std::string(combine) + " is a non-empty list of scopes {kinds?, where?, filters?}");
        if (combine == "or") any_of.emplace();
        for (const Json& q : list->items()) {
            Result<KeySet> keys = scope_keys(given_scope, args, q, given);
            if (!keys.has_value()) return Result<Json>(std::vector<Diagnostic>(keys.diagnostics().begin(), keys.diagnostics().end()));
            if (combine == "or") any_of->insert(keys.value().begin(), keys.value().end());
            else all_of.push_back(std::move(keys.value()));
        }
    }
    const auto combined_out = [&](const EntityAdapter& a, const Entity& e) {
        if (!excluded && !any_of && all_of.empty()) return false;
        const KeyText key = entity_key(a.kind(), e.id, e.sub);
        if (excluded && excluded->contains(key)) return true;
        if (any_of && !any_of->contains(key)) return true;
        return std::ranges::any_of(all_of, [&key](const KeySet& s) { return !s.contains(key); });
    };
    const std::string pixel_mode = args["pixels"].is_string() ? args["pixels"].as_string() : std::string("budget");
    if ((!args["pixels"].is_null() && !args["pixels"].is_string()) || (pixel_mode != "budget" && pixel_mode != "wait")) {
        return refuse<Json>("E_ARGS", "find: pixels is \"budget\" (the default) or \"wait\"");
    }
    const auto pixel_deadline = std::chrono::steady_clock::now() + (pixel_mode == "wait" ? kPixelWaitBudget : kPixelBudget);

    EntityScope scope = given_scope;
    const auto first_colour = std::ranges::find(filters, Op::Colour, &Filter::op);
    if (first_colour != filters.end()) scope.coverage_colour = first_colour->colour;

    std::vector<Json> rows;   // every match in walk order: pages, summary, groups and the file all read it
    Json unreachable = Json::array(), undecided = Json::array(), counts = Json::object(), timing = Json::object(), errors = Json::object();
    std::vector<bool> filter_matched(filters.size());
    std::size_t unreachable_n = 0, undecided_n = 0;
    EntityAdapter::PixelProgress pixels;
    bool read_pixels = false;
    // Whether the entity passes the filters: nullopt drops it, true leaves it undecided.
    const auto decide = [&](EntityReads& er, std::vector<std::size_t>& passed) -> std::optional<bool> {
        std::vector<std::size_t> pending;
        bool unknown = false;
        for (std::size_t i = 0; i < filters.size(); ++i) {
            bool matched_any = false;
            const Verdict v = evaluate(filters[i], er, false, passed, matched_any);
            if (matched_any) filter_matched[i] = true;
            if (v == Verdict::Pass) continue;
            if (has_computed_match(filters[i], er.fields)) {
                pending.push_back(i);
                unknown = unknown || v == Verdict::Unknown;
                continue;
            }
            if (v == Verdict::Fail) return std::nullopt;
            unknown = true;
        }
        for (const std::size_t i : pending) {
            bool matched_any = false;
            const Verdict v = evaluate(filters[i], er, true, passed, matched_any);
            if (matched_any) filter_matched[i] = true;
            if (v == Verdict::Fail && !unknown) return std::nullopt;
            if (v != Verdict::Pass) unknown = true;
        }
        return unknown;
    };
    const auto is_wanted = [&wanted](const FieldDescriptor& d) { return std::ranges::any_of(wanted, [&d](const FieldPattern& p) { return p.matches(d); }); };
    for (const EntityAdapter* adapter : adapters) {
        const auto t0 = std::chrono::steady_clock::now();
        u64 kind_found = 0, kind_unreachable = 0;
        const bool reads_pixels = adapter->queues_pixels() && std::ranges::any_of(adapter->kind_fields(), [&](const FieldDescriptor& d) {
            return d.computed && (is_wanted(d) || std::ranges::any_of(filters, [&d](const Filter& f) { return f.field.matches(d); }));
        });
        scope.queue_pixels = reads_pixels;
        // A dry pass queues the textures this find needs, they decode in parallel, then the real pass reads the cache.
        if (reads_pixels) {
            read_pixels = true;
            adapter->enumerate(scope, [&](Entity&& e) {
                if (combined_out(*adapter, e)) return true;
                EntityReads er(*adapter, scope, e);
                std::vector<std::size_t> passed;
                if (decide(er, passed)) {
                    for (std::size_t i = 0; i < er.fields.size(); ++i) {
                        if (er.fields[i].computed && is_wanted(er.fields[i])) er.get(i);
                    }
                }
                return true;
            });
            const EntityAdapter::PixelProgress p = adapter->decode_queued(scope, pixel_deadline);
            pixels.queued += p.queued, pixels.decoded += p.decoded, pixels.failed += p.failed, pixels.left += p.left;
        }
        adapter->enumerate(scope, [&](Entity&& e) {
            if (combined_out(*adapter, e)) return true;
            EntityReads er(*adapter, scope, e);
            std::vector<std::size_t> passed;
            const std::optional<bool> decided = decide(er, passed);
            if (!decided) return true;
            const bool unknown = *decided;
            Json row = Json::object();
            add_identity(row, *adapter, e, scope);
            Json values = Json::object();
            for (const std::size_t i : passed) set_keyed(values, er.fields[i].label, rendered(er.get(i), scope));
            for (std::size_t i = 0; i < er.fields.size(); ++i) {
                const auto p = std::ranges::find_if(wanted, [&](const FieldPattern& w) { return w.matches(er.fields[i]); });
                if (p != wanted.end()) set_keyed(values, p->key_for(er.fields[i]), rendered(er.get(i), scope));
            }
            if (values.size() > 0) row.set("values", std::move(values));
            if (!e.unreachable.empty()) {
                row.set("reason_code", e.unreachable);
                if (!e.why.empty()) row.set("why", e.why);
                if (unknown) row.set("hue_unknown", true);
                ++kind_unreachable;
                if (unreachable_n++ < max) unreachable.push(std::move(row));
                return true;
            }
            if (unknown) {
                if (undecided_n++ < max) undecided.push(std::move(row));
                return true;
            }
            ++kind_found;
            rows.push_back(std::move(row));
            return true;
        });
        if (std::string why = adapter->listing_error(scope); !why.empty()) {
            if (kinds_named) return refuse<Json>("E_LISTING_FAILED", std::move(why));
            errors.set(std::string(adapter->kind()), std::move(why));
        }
        counts.set(std::string(adapter->kind()), kind_found);
        if (kind_unreachable > 0) counts.set(std::string(adapter->kind()) + ".unreachable", kind_unreachable);
        timing.set(std::string(adapter->kind()), num(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), 1));
    }
    if (start > rows.size()) return refuse<Json>("E_ARGS", "find: cursor " + std::to_string(start) + " is past the " + std::to_string(rows.size()) + " matches");
    Json out = Json::object();
    out.set("total", Json(static_cast<u64>(rows.size())));
    if (to_file) {
        Json full = Json::object();
        Json all = Json::array();
        for (const Json& row : rows) all.push(row);
        full.set("results", std::move(all));
        full.set("unreachable", unreachable);
        full.set("undecided", undecided);
        full.set("counts", counts);
        Result<std::filesystem::path> file = write_find_file(full);
        if (!file.has_value()) return Result<Json>(std::vector<Diagnostic>(file.diagnostics().begin(), file.diagnostics().end()));
        out.set("file", echo::path_utf8(file.value()));
        out.set("file_note", "the whole answer, every match uncapped: {results, unreachable, undecided, counts}");
    }
    if (summary) out.set("summary", summary_of(rows));
    if (group_by == "source") {
        // Objects drawing the same mesh (copies of one source model) share a key; anything else groups by its kind.
        std::optional<DrawnGeometry> drawn;
        if (given_scope.live != nullptr) drawn.emplace(*given_scope.live, *given_scope.snap);
        for (Json& row : rows) {
            std::string key;
            if (drawn && row["kind"].as_string() == "actor")
                if (const Result<u32> r = resolve_row(*given_scope.snap, row["id"]); r.ok()) key = drawn->source_key(given_scope.snap->row(r.value()));
            row.set("source", key.empty() ? "kind:" + row["kind"].as_string() : key);
        }
    }
    if (!group_by.empty()) {
        std::size_t groups_total = 0;
        out.set("groups", groups_of(rows, group_by, max, groups_total));
        out.set("groups_total", Json(static_cast<u64>(groups_total)));
        if (groups_total > max) out.set("truncated", true);
    }
    if (!to_file && !summary && group_by.empty()) {
        const std::size_t end = std::min(rows.size(), start + max);
        Json results = Json::array();
        for (std::size_t i = start; i < end; ++i) results.push(std::move(rows[i]));
        out.set("results", std::move(results));
        if (end < rows.size()) {
            out.set("truncated", true);
            out.set("next_cursor", std::to_string(end));
        }
    }
    out.set("unreachable", std::move(unreachable));
    if (undecided.size() > 0) out.set("undecided", std::move(undecided));
    if (read_pixels) {
        Json p = Json::object();
        p.set("mode", pixel_mode);
        p.set("decoded", static_cast<u64>(pixels.decoded)), p.set("failed", static_cast<u64>(pixels.failed)), p.set("left", static_cast<u64>(pixels.left));
        if (pixels.left > 0) p.set("note", "the decode budget ran out; repeat the find (pixels:\"wait\" waits longer) to continue from the cache");
        out.set("pixels", std::move(p));
    }
    out.set("counts", std::move(counts));
    if (errors.size() > 0) out.set("errors", std::move(errors));
    out.set("timing_ms", std::move(timing));
    Json unmatched = Json::array();
    for (std::size_t i = 0; i < filters.size(); ++i) {
        if (!filter_matched[i]) unmatched.push(filters[i].given);
    }
    if (unmatched.size() > 0) out.set("unmatched_fields", std::move(unmatched));
    if (scope.actor_terms) out.set("scope_note", "where terms other than region, box and within match actors only; lights, volumetric rows and zones were left out");
    out.set("bake_stale", bake_stale_json(scope));
    return Result<Json>(std::move(out));
}

// An object has no colour field of its own: each thing that colours it is a `sub` of it.
void add_colour_sources(Json& out, const EntityAdapter& sources, const EntityScope& scope, const std::string& id) {
    if (scope.shell == nullptr || scope.snap == nullptr) return;
    Json ids = Json::array(), where = Json::object();
    ids.push(id);
    where.set("ids", std::move(ids));
    const Result<EntityScope> object = entity_scope(scope.shell, *scope.snap, where);
    if (!object.has_value()) return;
    Json rows = Json::array();
    bool any_editable = false;
    sources.enumerate(object.value(), [&](Entity&& e) {
        EntityReads er(sources, object.value(), e);
        Json row = Json::object();
        row.set("sub", id_json(e.sub));
        for (std::size_t i = 0; i < er.fields.size(); ++i) {
            const FieldDescriptor& d = er.fields[i];
            const bool colour = d.label == "colour";
            if (!colour && d.label != "label" && d.label != "drives" && d.label != "note") continue;
            row.set(shown(d.label), rendered(er.get(i), scope));
            if (!colour) continue;
            row.set("editable", d.editable);
            any_editable |= d.editable;
            if (!d.editable) row.set("why_readonly", d.why_readonly);
        }
        rows.push(std::move(row));
        return true;
    });
    if (rows.size() == 0) return;
    out.set("colour_sources", std::move(rows));
    out.set("set_colour", any_editable
                              ? R"({"op":"set_fields","id":"<this id>","sub":"<an editable colour source's sub>","fields":{"colour":[r,g,b]}}, linear)"
                              : R"(its materials: ec_read {"k":"find","kinds":["material"],"where":{"ids":["<this id>"]},"fields":["*colour*"]}, then set_fields on the mat: id)");
}

Result<Json> describe_entities(const EntityScope& scope, const Json& args, std::span<const EntityAdapter* const> given) {
    const std::vector<const EntityAdapter*> adapters = chosen(given);
    const Json& kind = args["kind"];
    const Json& id   = args["id"];
    if (!kind.is_null() && !kind.is_string()) return refuse<Json>("E_ARGS", "describe: kind is a kind name");
    const auto adapter_of = [&adapters](const std::string& k) -> const EntityAdapter* {
        const auto it = std::ranges::find_if(adapters, [&k](const EntityAdapter* a) { return a->kind() == k; });
        return it == adapters.end() ? nullptr : *it;
    };
    Json out = Json::object();
    if (id.is_null() && kind.is_null() && scope.snap != nullptr) {
        Json regions = Json::array();
        for (const Region& r : scope.snap->regions().list) regions.push(r.name);
        out.set("regions", std::move(regions));   // the names where.region takes on this map
    }
    if (id.is_string()) {
        const std::string sub = args["sub"].is_string() ? args["sub"].as_string() : std::string();
        for (const EntityAdapter* a : adapters) {
            if (kind.is_string() && a->kind() != kind.as_string()) continue;
            const std::optional<Entity> e = a->resolve(scope, id.as_string(), sub);
            if (!e) continue;
            add_identity(out, *a, *e, scope);
            if (!e->unreachable.empty()) out.set("reason_code", e->unreachable);
            EntityReads er(*a, scope, *e);
            Json fields = Json::array();
            for (std::size_t i = 0; i < er.fields.size(); ++i) {
                Json d = descriptor_json(er.fields[i]);
                d.set("value", rendered(er.get(i), scope));
                fields.push(std::move(d));
            }
            out.set("fields", std::move(fields));
            const EntityAdapter* sources = a->kind() == "actor" ? adapter_of("colour_source") : nullptr;
            if (sources != nullptr) add_colour_sources(out, *sources, scope, id.as_string());
            return Result<Json>(std::move(out));
        }
        return refuse<Json>("E_TARGET_UNKNOWN", "describe: no entity \"" + id.as_string() + (sub.empty() ? "" : "\" / \"" + sub) + "\"");
    }
    if (kind.is_string()) {
        const EntityAdapter* a = adapter_of(kind.as_string());
        if (a == nullptr) return refuse<Json>("E_ARGS", "describe: unknown kind \"" + kind.as_string() + "\"; kinds are " + kind_list(adapters));
        out.set("kind", std::string(a->kind()));
        out.set("summary", std::string(a->summary()));
        Json fields = Json::array();
        for (const FieldDescriptor& d : a->kind_fields()) fields.push(descriptor_json(d));
        out.set("fields", std::move(fields));
        if (a->fields_vary()) out.set("fields_vary", "each entity carries more fields of its own: describe {id, sub}");
        return Result<Json>(std::move(out));
    }
    Json kinds = Json::array();
    for (const EntityAdapter* a : adapters) {
        Json k = Json::object();
        k.set("kind", std::string(a->kind()));
        k.set("summary", std::string(a->summary()));
        kinds.push(std::move(k));
    }
    out.set("kinds", std::move(kinds));
    Json missing = Json::array();
    for (const auto& [name, why] : not_covered_kinds()) {
        Json m = Json::object();
        m.set("kind", std::string(name));
        m.set("why", std::string(why));
        missing.push(std::move(m));
    }
    out.set("not_covered", std::move(missing));
    out.set("field_types", Json::parse(R"(["number","bool","enum","colour","vec3","ref","text"])").value());
    out.set("filter_ops", std::string(kOps));
    return Result<Json>(std::move(out));
}

std::vector<std::string> unfilterable_colour_fields(const EntityAdapter& adapter, const EntityScope& scope, std::size_t max_entities) {
    std::vector<std::pair<KeyText, bool>> seen;   // label -> some read carried a colour
    std::size_t walked = 0;
    adapter.enumerate(scope, [&](Entity&& e) {
        for (const FieldDescriptor& d : adapter.fields(scope, e)) {
            if (d.type != FieldType::Colour) continue;
            const FieldRead r = adapter.read(scope, e, d);
            auto it = std::ranges::find(seen, d.label, &std::pair<KeyText, bool>::first);
            if (it == seen.end()) it = seen.emplace(seen.end(), d.label, false);
            it->second = it->second || r.linear.has_value() || (r.pixels && r.pixels->texels > 0);
        }
        return ++walked < max_entities;
    });
    std::vector<std::string> out;
    for (const auto& [label, ok] : seen) {
        if (!ok) out.push_back(std::string(adapter.kind()) + "/" + shown(label));
    }
    return out;
}

}  // namespace echo::agent
