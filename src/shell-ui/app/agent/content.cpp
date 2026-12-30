// MCP A6: the content reads (catalog, gamemode, screens, validate) and ops (create from a model, prop.make,
// mode.template, mode.setting, validate.fix). Each op is one controller call inside the batch's
// BatchScope, so the batch engine gives it one undo step, the dry run and $refs.

#include <algorithm>
#include <echo/foundation/planted_text.hpp>
#include <echo/persistence/minted_name.hpp>
#include <limits>
#include <cctype>
#include <cstdio>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <ui/audio_parts.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/material_api.hpp>
#include <ui/object_names.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/gamemode_parts.hpp>
#include <ui/gamemode_presets.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/screen_edits.hpp>
#include <ui/gated_insert.hpp>
#include <ui/event_xref.hpp>
#include <ui/kit_catalog.hpp>
#include <echo/importers/effect_catalog.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/particle_parts.hpp>
#include <charconv>
#include <map>
#include <ui/gamemode_build.hpp>
#include <cmath>
#include <unordered_map>
#include <ui/mode_templates.hpp>
#include <ui/prefabs.hpp>
#include <ui/prop_models.hpp>
#include <ui/screen_kinds.hpp>

#include "content.hpp"
#include "row_source.hpp"
#include "screen_element_arg.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "script_graphs.hpp"

namespace echo::agent {
namespace {

ContentServices g_services;

constexpr std::size_t kPageDefault = 50, kPageMax = 200;

std::string folded(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

const char* severity_name(Severity s) {
    switch (s) {
        case Severity::Blocking: return "blocking";
        case Severity::Warning: return "warning";
        default: return "note";
    }
}

Result<std::string> read_failed(std::string code, std::string message) {
    return Result<std::string>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

struct CatalogRow {
    std::string name, description;
    Json        extra = Json::object();
};

std::string srgb_hex(const std::array<f32, 3>& linear) {
    char text[8];
    int  byte[3];
    for (std::size_t c = 0; c < 3; ++c) {
        const f32 l = std::clamp(linear[c], 0.f, 1.f);
        const f32 s = l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
        byte[c] = static_cast<int>(std::lround(s * 255.f));
    }
    std::snprintf(text, sizeof text, "#%02x%02x%02x", byte[0], byte[1], byte[2]);
    return text;
}

std::string_view draw_name(importers::EffectDraw d) {
    constexpr std::string_view kDraw[] = {"billboard", "ribbon", "mesh", "mixed", "unknown"};
    return kDraw[static_cast<std::size_t>(d)];
}

Result<std::shared_ptr<const importers::EffectCatalog>> ready_effects(std::string_view domain) {
    std::shared_ptr<const importers::EffectCatalog> effects = ui::effect_catalog();
    if (effects == nullptr) {
        return std::vector<Diagnostic>{agent_error("E_BUSY", "catalog " + std::string(domain) + ": " + ui::effect_catalog_unavailable())};
    }
    if (effects->all().empty()) {
        return std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "catalog " + std::string(domain) + ": " + ui::effect_catalog_unavailable())};
    }
    return effects;
}

std::string prop_key_of(const importers::PaletteEntry& e) { return e.level + '\n' + e.label; }

void prop_rows(const std::vector<importers::PaletteEntry>& entries, std::vector<CatalogRow>& rows) {
    std::unordered_map<std::string, u32> total, seen;
    for (const importers::PaletteEntry& e : entries) ++total[prop_key_of(e)];
    rows.reserve(entries.size());
    for (const importers::PaletteEntry& e : entries) {
        const std::string key = prop_key_of(e);
        const u32         n   = ++seen[key];
        CatalogRow& row = rows.emplace_back(CatalogRow{
            e.label, e.physics() ? "a physics object from " + e.level : "from " + e.level + ", placed " + std::to_string(e.placed) + " times there"});
        row.extra.set("level", e.level);
        row.extra.set("category", e.category);
        Json spec = Json::object();
        spec.set("name", e.label);
        spec.set("level", e.level);
        if (total[key] > 1) {
            row.extra.set("n", static_cast<u64>(n));
            spec.set("n", static_cast<u64>(n));
        }
        Json from = Json::object();
        from.set("prop", std::move(spec));
        row.extra.set("create", R"(ec_edit {"op":"create","from":)" + from.dump() + R"(,"at":[0,0,0]})");
    }
}

void effect_rows(const importers::EffectCatalog& effects, std::vector<CatalogRow>& rows) {
    std::span<const importers::StockEffect> all = effects.all();
    if (g_mutant_effects_drop_last && !all.empty()) all = all.first(all.size() - 1);
    for (const importers::StockEffect& fx : all) {
        std::string note = "only in a global level";
        if (!fx.levels.empty()) {
            note = "placed " + std::to_string(fx.placed) + (fx.placed == 1 ? " time in " : " times in ") + fx.levels.front();
            if (fx.levels.size() > 1) note += " and " + std::to_string(fx.levels.size() - 1) + " other levels";
        }
        CatalogRow& row = rows.emplace_back(CatalogRow{fx.label, std::move(note)});
        set_id(row.extra, "effect", HexKey(fx.name, foundation::k0xHex16), IdKind::Asset);
        row.extra.set("placed", static_cast<double>(fx.placed));
        Json levels = Json::array();
        for (const std::string& level : fx.levels) levels.push(level);
        row.extra.set("levels", std::move(levels));
        Json inputs = Json::array();
        for (const importers::EffectParamName& input : fx.params) inputs.push(input.label);
        row.extra.set("inputs", std::move(inputs));
        const std::optional<std::array<f32, 3>> colour = importers::effective_colour(&fx, {});
        row.extra.set("colour", colour ? Json(srgb_hex(*colour)) : Json());
        row.extra.set("draw", std::string(draw_name(fx.draw)));
        row.extra.set("quest", std::string(fx.pc_only ? "dropped" : "kept"));
    }
}

// The graphs (D1), textures (D2) and meshes (D3) the effects use, each once, with the effects using it. A table whose
// location did not validate lists nothing.
void effect_part_rows(std::span<const importers::StockEffect* const> effects, std::vector<CatalogRow>& rows) {
    constexpr std::string_view kPart[] = {"graph", "texture", "mesh"};
    std::unordered_map<u64, std::size_t> seen[3];
    std::vector<std::vector<std::string>> used_by;
    for (const importers::StockEffect* fx : effects) {
        const std::vector<u64>* tables[] = {&fx->graphs, &fx->textures, &fx->meshes};
        for (std::size_t t = 0; t < 3; ++t) {
            if (!fx->table_verified[t]) continue;
            for (const u64 key : *tables[t]) {
                auto [it, fresh] = seen[t].try_emplace(key, rows.size());
                if (fresh) {
                    CatalogRow& row = rows.emplace_back(CatalogRow{std::string(kPart[t]) + " " + foundation::id_name(key, IdKind::Asset), {}});
                    row.extra.set("part", std::string(kPart[t]));
                    set_id(row.extra, "key", HexKey(key, foundation::k0xHex16), IdKind::Asset);
                    used_by.emplace_back();
                }
                std::vector<std::string>& users = used_by[it->second - (rows.size() - used_by.size())];
                if (users.empty() || users.back() != fx->label) users.push_back(fx->label);
            }
        }
    }
    const std::size_t first = rows.size() - used_by.size();
    for (std::size_t i = 0; i < used_by.size(); ++i) {
        CatalogRow& row = rows[first + i];
        row.description = "used by " + std::to_string(used_by[i].size()) + (used_by[i].size() == 1 ? " effect" : " effects");
        Json users = Json::array();
        for (std::string& label : used_by[i]) users.push(std::move(label));
        row.extra.set("used_by", std::move(users));
    }
}

// One page of `rows` matching `q` (a case-insensitive substring of the name or description).
std::string catalog_page(std::string_view domain, const std::vector<CatalogRow>& rows, const Json& args) {
    const std::string q      = folded(args["q"].as_string());
    const std::size_t limit  = std::clamp<std::size_t>(static_cast<std::size_t>(args["limit"].as_number(kPageDefault)), 1, kPageMax);
    std::size_t       offset = 0;
    if (!g_mutant_catalog_ignores_cursor && args["cursor"].is_string()) {
        try {
            offset = static_cast<std::size_t>(std::stoull(args["cursor"].as_string()));
        } catch (...) {
            offset = 0;
        }
    }
    std::vector<const CatalogRow*> matched;
    for (const CatalogRow& row : rows) {
        if (q.empty() || folded(row.name).find(q) != std::string::npos || folded(row.description).find(q) != std::string::npos) matched.push_back(&row);
    }
    Json list = Json::array();
    for (std::size_t i = offset; i < matched.size() && i < offset + limit; ++i) {
        Json r = matched[i]->extra;
        r.set("name", matched[i]->name);
        if (!matched[i]->description.empty()) r.set("description", matched[i]->description);
        list.push(std::move(r));
    }
    Json out = Json::object();
    out.set("domain", std::string(domain));
    out.set("total", static_cast<u64>(matched.size()));
    out.set("rows", std::move(list));
    if (offset + limit < matched.size()) out.set("cursor", std::to_string(offset + limit));
    return out.dump();
}

Result<std::string> read_catalog(const ReadContext& rc, const Json& args) {
    const std::string domain = args["domain"].is_string() ? args["domain"].as_string() : "templates";
    std::vector<CatalogRow> rows;
    const std::vector<std::string>* prefab_problems = nullptr;
    if (domain == "templates") {
        if (!g_services.kinds) return read_failed("E_UNAVAILABLE", "catalog templates: the stock census is not available in this editor (census:\"unavailable\")");
        const std::optional<std::vector<KindRow>> kinds = g_services.kinds();
        if (!kinds) return read_failed("E_BUSY", "catalog templates: the stock census is still being read (census:\"loading\"); retry in a few seconds");
        for (const KindRow& k : *kinds) {
            CatalogRow& row = rows.emplace_back(CatalogRow{k.name, k.description});
            Json required = Json::array();
            for (const std::string& c : k.required) required.push(c);
            row.extra.set("required", std::move(required));
        }
    } else if (domain == "components") {
        for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) rows.push_back({std::string(emitter.type_name), {}});
    } else if (domain == "models") {
        if (rc.shell == nullptr) return read_failed("E_BUSY", "catalog models reads the editor on its main thread");
        for (const ui::PropModel& m : ui::prop_models(*rc.shell)) {
            CatalogRow& row = rows.emplace_back(CatalogRow{m.name, {}});
            row.extra.set("parts", static_cast<u64>(m.meshes.size()));
        }
    } else if (domain == "mode_templates") {
        const script::StarterLibrary* library = g_services.starters ? g_services.starters() : nullptr;
        if (library == nullptr) return read_failed("E_UNAVAILABLE", "catalog mode_templates: the starter graphs are not loaded");
        const std::string family = args["family"].is_string() ? args["family"].as_string()
                                   : rc.shell                 ? std::string(rc.shell->play_preset().key)
                                                              : std::string("arena");
        for (const ui::ModeTemplate& t : ui::mode_templates(*library, family)) {
            CatalogRow& row = rows.emplace_back(CatalogRow{t.starter->key, t.sentence});
            row.extra.set("title", t.starter->title);
            row.extra.set("available", t.available);
        }
    } else if (domain == "starters") {
        const script::StarterLibrary* library = g_services.starters ? g_services.starters() : nullptr;
        if (library == nullptr) return read_failed("E_UNAVAILABLE", "catalog starters: the starter graphs are not loaded");
        for (const script::Starter& st : library->starters) {
            CatalogRow& row = rows.emplace_back(CatalogRow{st.key, st.sentence});
            row.extra.set("title", st.title);
            Json params = Json::array();
            for (const script::StarterParam& p : st.params) {
                Json param = Json::object();
                param.set("name", p.name);
                param.set("type", std::string(script::pin_type_name(p.type)));
                param.set("required", !p.fallback.has_value());
                if (p.minimum) param.set("min", *p.minimum);
                if (p.team) param.set("per_team", true);
                if (p.screen) param.set("screen", true);
                if (p.item) param.set("item", true);
                if (p.player) param.set("player", true);
                if (p.trigger) param.set("trigger", true);
                if (!p.choices.empty()) {
                    Json choices = Json::array();
                    for (const script::StarterChoice& c : p.choices) choices.push(c.label);
                    param.set("choices", std::move(choices));
                }
                params.push(std::move(param));
            }
            row.extra.set("params", std::move(params));
        }
    } else if (domain == "materials") {
        if (rc.shell == nullptr) return read_failed("E_BUSY", "catalog materials reads the editor on its main thread");
        const std::string source = args["source"].is_string() ? args["source"].as_string() : "stock";
        if (source != "stock" && source != "project") return read_failed("E_ARGS", "catalog materials: source is stock or project");
        static constexpr const char* kPassNames[] = {"opaque", "cutout", "translucent", "additive", "glass", "other"};
        const std::vector<ui::MaterialSummary> materials =
            source == "stock" ? ui::stock_material_catalog(*rc.shell, "", std::numeric_limits<std::size_t>::max()) : ui::project_materials(*rc.shell);
        for (const ui::MaterialSummary& m : materials) {
            CatalogRow& row = rows.emplace_back(CatalogRow{g_mutant_material_name_raw ? foundation::planted_text("material_name_raw", {.value = m.key}) : m.label, m.note});
            set_id(row.extra, "id", HexKey(m.key), IdKind::Material, "mat:");
            row.extra.set("pass", kPassNames[static_cast<std::size_t>(m.pass)]);
            row.extra.set("users", m.users);
            if (source == "project") set_id(row.extra, "base", HexKey(m.base), IdKind::Material, "mat:");
        }
        // Imported materials are the Document's own; they stay listed, unused ones too, until the user deletes them.
        if (source == "project") {
            const model::Document& doc = rc.shell->document();
            std::map<ResourceId, u64> users;
            for (const model::Resource& r : doc.resources)
                if (const auto* mesh = r.kind == model::ResourceKind::Mesh ? std::get_if<model::MeshBody>(&r.body) : nullptr)
                    for (const model::MeshSubmesh& s : mesh->submeshes) ++users[s.material];
            for (const model::Resource& r : doc.resources) {
                if (r.kind != model::ResourceKind::Material) continue;
                const auto used = users.find(r.id);
                const auto* body = std::get_if<model::MaterialBody>(&r.body);
                const bool converted = body != nullptr && body->converted_from.has_value();
                CatalogRow& row = rows.emplace_back(CatalogRow{converted ? "converted material" : "imported material",
                                                               "the project's own; material.create from it makes a copy"});
                set_id(row.extra, "id", HexKey(static_cast<u64>(r.name)), IdKind::Material, "mat:");
                row.extra.set("source", converted ? "converted" : "imported");
                row.extra.set("users", used == users.end() ? u64{0} : used->second);
            }
        }
    } else if (domain == "screens") {
        for (const ui::ScreenKind& k : ui::screen_kinds()) rows.push_back({std::string(k.type_name), std::string(k.description)});
    } else if (domain == "sounds") {
        const std::shared_ptr<const ui::SoundEventCatalog> sounds = ui::sound_events();
        if (sounds->empty()) return read_failed("E_BUSY", "catalog sounds: " + ui::sound_events_unavailable());
        std::vector<const ui::SoundEvent*> listed;
        sounds->search({}, listed);
        const ui::CustomSoundSet* custom = rc.shell != nullptr ? &rc.shell->session().custom_sounds() : nullptr;
        for (const ui::SoundEvent* e : listed) {
            CatalogRow& row = rows.emplace_back(CatalogRow{e->label, e->stock_ambient_tables > 0 ? "stock levels play it as an ambient sound" : ""});
            set_id(row.extra, "event", HexKey(e->id, foundation::k0xHex8), IdKind::Sound);
            row.extra.set("event_name", e->label);
            if (e->stock_audible_distance > 0.f) row.extra.set("stock_distance_m", static_cast<double>(e->stock_audible_distance));
            const ui::CustomSound* own = custom != nullptr ? custom->find(e->name) : nullptr;
            if (own == nullptr || own->ids.event != e->id) continue;
            row.description = "this project's sound, imported from a WAV file; sound.set changes it";
            row.extra.set("custom", true);
            row.extra.set("name", own->name);
            row.extra.set("volume_db", static_cast<double>(own->volume_db));
            row.extra.set("mode", own->positional_3d ? "3d" : "2d");
            row.extra.set("max_distance", static_cast<double>(own->max_distance_m));
            row.extra.set("loop", own->loop);
        }
    } else if (domain == "effects") {
        Result<std::shared_ptr<const importers::EffectCatalog>> effects = ready_effects(domain);
        if (!effects.has_value()) return Result<std::string>(std::vector<Diagnostic>(effects.diagnostics().begin(), effects.diagnostics().end()));
        effect_rows(*effects.value(), rows);
    } else if (domain == "effect_parts") {
        Result<std::shared_ptr<const importers::EffectCatalog>> effects = ready_effects(domain);
        if (!effects.has_value()) return Result<std::string>(std::vector<Diagnostic>(effects.diagnostics().begin(), effects.diagnostics().end()));
        std::vector<const importers::StockEffect*> listed;
        if (args["effect"].is_string()) {
            const importers::StockEffect* one = find_effect(*effects.value(), args["effect"].as_string());
            if (one == nullptr) return read_failed("E_ARGS", "catalog effect_parts: \"" + args["effect"].as_string() + "\" is not an effect {\"k\":\"catalog\",\"domain\":\"effects\"} lists");
            listed.push_back(one);
        } else {
            for (const importers::StockEffect& fx : effects.value()->all()) listed.push_back(&fx);
        }
        effect_part_rows(listed, rows);
    } else if (domain == "reverbs" || domain == "sound_zones") {
        if (rc.shell == nullptr) return read_failed("E_BUSY", "catalog " + std::string(domain) + " reads the editor on its main thread");
        const std::optional<codecs::SoundVolumesData> zones = rc.shell->sound_zones();
        if (!zones) return read_failed("E_UNAVAILABLE", "catalog " + std::string(domain) + ": this level's scene file could not be read");
        const auto vec = [](const Vec3& v) {
            Json out = Json::array();
            out.push(static_cast<double>(v.x));
            out.push(static_cast<double>(v.y));
            out.push(static_cast<double>(v.z));
            return out;
        };
        if (domain == "reverbs") {
            for (const u32 bus : rc.shell->sound_zone_buses()) {
                const auto used = std::ranges::count_if(zones->volumes, [&](const codecs::SoundVolume& v) { return !v.aux_sends.empty() && v.aux_sends.front().bus == bus; });
                CatalogRow& row = rows.emplace_back(CatalogRow{ui::aux_bus_label(bus), used > 0 ? std::to_string(used) + " zone(s) of this level use it" : ""});
                set_id(row.extra, "bus", HexKey(bus, foundation::k0xHex8), IdKind::Sound);
                row.extra.set("bus_name", ui::aux_bus_label(bus));
            }
        } else {
            for (std::size_t i = 0; i < zones->volumes.size(); ++i) {
                const codecs::SoundVolume& v = zones->volumes[i];
                CatalogRow& row = rows.emplace_back(CatalogRow{"Zone " + std::to_string(i + 1), persist::sound_zone_is_box(v) ? "one box: move and resize" : "stock shape: move only"});
                row.extra.set("zone", static_cast<double>(i));
                if (!v.aux_sends.empty()) {
                    set_id(row.extra, "bus", HexKey(v.aux_sends.front().bus, foundation::k0xHex8), IdKind::Sound);
                    row.extra.set("bus_name", ui::aux_bus_label(v.aux_sends.front().bus));
                    row.extra.set("level", static_cast<double>(v.aux_sends.front().level));
                }
                if (const std::optional<persist::SoundZoneBox> box = persist::sound_zone_bounds(v)) {
                    row.extra.set("center", vec(box->center));
                    row.extra.set("half_extents", vec(box->half));
                }
            }
        }
    } else if (domain == "gamemode_presets") {
        if (rc.shell == nullptr) return read_failed("E_BUSY", "catalog gamemode_presets reads the editor on its main thread");
        std::string why;
        const ui::gamemode::Presets* presets = ui::gamemode::mode_presets(&why);
        if (presets == nullptr) return read_failed("E_UNAVAILABLE", "catalog gamemode_presets: the presets are not loaded (" + why + ")");
        const std::string family = args["family"].is_string() ? args["family"].as_string() : ui::gamemode::request_family(*rc.shell);
        for (const ui::gamemode::Preset& p : presets->rows) rows.emplace_back(CatalogRow{p.key, p.sentence}).extra = preset_row(p, family);
    } else if (domain == "props") {
        if (rc.shell == nullptr) return read_failed("E_BUSY", "catalog props reads the editor on its main thread");
        Result<const std::vector<importers::PaletteEntry>*> props = ready_props("catalog props");
        if (!props.has_value()) return Result<std::string>(std::vector<Diagnostic>(props.diagnostics().begin(), props.diagnostics().end()));
        prop_rows(*props.value(), rows);
    } else if (domain == "kits") {
        std::vector<kits::Kit> all;
        for (Result<kits::Kit>& k : kits::read_kits(ui::EditorController::kits_directory()))
            if (k.has_value()) all.push_back(std::move(k.value()));
        for (const kits::Kit& kit : all) {
            const ui::KitCard card = ui::kit_card(kit, all);
            CatalogRow&       row = rows.emplace_back(CatalogRow{card.title, card.line});
            row.extra.set("key", kit.key);
            row.extra.set("mode", card.mode);
            row.extra.set("count", card.count);
            if (!card.needs.empty()) row.extra.set("needs", card.needs);
            row.extra.set("create", R"(ec_edit {"op":"create","from":{"kit":")" + kit.key + R"("},"at":[0,0,0]})");
        }
    } else if (domain == "prefabs") {
        std::string why;
        const ui::PrefabLibrary* library = rc.shell != nullptr ? ui::prefabs_for(*rc.shell, &why) : ui::prefab_library(&why);
        if (library == nullptr) return read_failed("E_UNAVAILABLE", "catalog prefabs: " + why);
        for (const ui::Prefab& p : library->prefabs) {
            CatalogRow& row = rows.emplace_back(CatalogRow{p.key, p.sentence});
            row.extra.set("title", p.title);
            Json steps = Json::array();
            for (const ui::PrefabStepKind step : p.steps) {
                steps.push(Json(std::string(step == ui::PrefabStepKind::Movable ? "movable" : step == ui::PrefabStepKind::MoverRows ? "mover_rows" : "graph")));
            }
            row.extra.set("steps", std::move(steps));
            if (!p.starter.empty()) row.extra.set("starter", p.starter);
            Json list = Json::array();
            for (const ui::PrefabArg& a : p.args) {
                constexpr const char* kTypes[] = {"real", "vec3", "event", "bool"};
                Json arg = Json::object();
                arg.set("name", a.name);
                arg.set("type", std::string(kTypes[static_cast<int>(a.type)]));
                if (a.fallback_event) set_id(arg, "default", HexKey(*a.fallback_event, foundation::k0xHex16), IdKind::Event);
                else arg.set("default", a.fallback);
                if (a.minimum) arg.set("min", *a.minimum);
                arg.set("label", a.label);
                if (!a.tip.empty()) arg.set("tip", a.tip);
                list.push(std::move(arg));
            }
            row.extra.set("args", std::move(list));
            row.extra.set("apply", R"(ec_edit {"op":"prefab.apply","id":"<object>","prefab":")" + p.key + R"("})");
        }
        prefab_problems = &library->problems;
    } else {
        return read_failed("E_ARGS", "catalog domain is templates, components, models, materials, mode_templates, starters, gamemode_presets, screens, sounds, effects, effect_parts, reverbs, sound_zones, props, kits or prefabs");
    }
    if (prefab_problems != nullptr) {
        std::optional<Json> page = Json::parse(catalog_page(domain, rows, args));
        if (!page) return read_failed("E_INTERNAL", "catalog prefabs: the page did not build");
        Json problems = Json::array();
        for (const std::string& p : *prefab_problems) problems.push(Json(p));
        page->set("problems", std::move(problems));
        return page->dump();
    }
    return catalog_page(domain, rows, args);
}

Json diagnostics_json(std::span<const Diagnostic> diags) {
    Json list = Json::array();
    for (const Diagnostic& d : diags) {
        Json row = Json::object();
        row.set("severity", severity_name(d.severity));
        row.set("code", d.code);
        row.set("message", d.message);
        list.push(std::move(row));
    }
    return list;
}

// F16 C6: the Level Rules Bodies section as data.
Result<std::string> read_bodies(const ReadContext& rc, const Json&) {
    ui::EditorController& c = *rc.shell;
    if (!c.session().is_open()) return read_failed("E_NO_LEVEL", "No level is open");
    const model::Document& doc = c.session().document();
    const ui::BodySummary summary = ui::body_summary(doc, c.session().carried());
    Json out = Json::object();
    Json rows = Json::array();
    for (const ui::BodyCountRow& r : ui::body_count_rows(summary)) {
        Json row = Json::object();
        row.set("key", std::string(r.key));
        row.set("label", std::string(r.label));
        row.set("count", static_cast<double>(r.actors.size()));
        Json actors = Json::array();
        for (ActorId id : r.actors) {
            Json actor = Json::object();
            if (const model::Actor* a = model::find_actor(doc, id)) {
                actor.set("id", handle_of(*a));
                actor.set("name", ui::shown_object_name(*a));
            }
            actors.push(std::move(actor));
        }
        row.set("actors", std::move(actors));
        rows.push(std::move(row));
    }
    out.set("rows", std::move(rows));
    Json carried = Json::array();
    for (const ui::CarriedBodyKind* kind : summary.carried) {
        Json k = Json::object();
        k.set("type", std::string(kind->type_name));
        k.set("title", std::string(kind->title));
        k.set("about", std::string(kind->about));
        carried.push(std::move(k));
    }
    out.set("carried", std::move(carried));
    out.set("add_zones", R"(create {"from":{"kit":"combat_chassis_zones"},"at":[0,0,0]})");
    out.set("chassis_rules", "none: the game's rules files hold no per-chassis or body-type values");
    return out.dump();
}

Result<std::string> read_gamemode(const ReadContext& rc, const Json&) {
    ui::EditorController& c = *rc.shell;
    if (!c.session().is_open()) return read_failed("E_NO_LEVEL", "No level is open");
    const model::mode::ModeSpec spec = c.mode();
    Json out = Json::object();
    out.set("name", spec.name);
    out.set("kind", std::string(model::mode::kind_key(spec.kind)));
    out.set("family", spec.family);
    Json gametypes = Json::array();
    for (const std::string& g : spec.gametypes) gametypes.push(g);
    out.set("gametypes", std::move(gametypes));
    out.set("runs_as", ui::gamemode::runs_as(spec, ui::gamemode::identity_table().rows));
    out.set("template", spec.template_key);
    Json settings = Json::array();
    for (const model::mode::ModeSetting& s : spec.settings) {
        Json row = Json::object();
        row.set("key", s.key);
        row.set("label", s.label);
        row.set("value", s.value_literal.empty() ? s.default_literal : s.value_literal);
        row.set("default", s.default_literal);
        if (s.min != s.max) {
            row.set("min", s.min);
            row.set("max", s.max);
        }
        settings.push(std::move(row));
    }
    out.set("settings", std::move(settings));
    // The required objects and the mode's own refusals, as Export checks them.
    out.set("checks", diagnostics_json(c.mode_checks()));
    if (const script::StarterLibrary* library = g_services.starters ? g_services.starters() : nullptr) {
        Json templates = Json::array();
        for (const ui::ModeTemplate& t : ui::mode_templates(*library, spec.family)) {
            Json row = Json::object();
            row.set("key", t.starter->key);
            row.set("available", t.available);
            row.set("sentence", t.sentence);
            templates.push(std::move(row));
        }
        out.set("templates", std::move(templates));
    }
    add_gamemode_fields(out, c);
    return out.dump();
}

const codecs::CanvasField* canvas_field(const codecs::CanvasElement& e, std::string_view path) {
    const auto it = std::ranges::find(e.fields, path, &codecs::CanvasField::path);
    return it == e.fields.end() ? nullptr : &*it;
}

std::string canvas_text(const codecs::CanvasDoc& doc, const codecs::CanvasField& f) {
    const char* at = reinterpret_cast<const char*>(doc.bytes.data() + f.offset);
    return std::string(at, strnlen(at, f.width));
}

// The Screens page's element list for one screen object: per canvas row, each element's text (with the room the stock
// canvas reserves) and colour, the fields screen.set_field writes. Long text is cut to keep the reply small.
Result<std::string> read_screen_elements(const ReadContext& rc, const Json& args) {
    ui::EditorController& c = *rc.shell;
    if (!c.session().is_open()) return read_failed("E_NO_LEVEL", "No level is open");
    const model::Document& doc   = c.document();
    const std::string&     id    = args["id"].as_string();
    const model::Actor*    actor = nullptr;
    if (id.starts_with("actor:")) {   // the gamemode read's screen literal
        u64 nodeid = 0;
        const char* hex = id.data() + 6;
        if (std::from_chars(hex, id.data() + id.size(), nodeid, 16).ptr == id.data() + id.size() && id.size() == 6 + 16) {
            actor = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(nodeid));
        }
    }
    for (const model::Actor& a : doc.actors) {
        if (handle_of(a) == id || (!a.name.empty() && a.name == id)) actor = &a;
    }
    if (actor == nullptr) return read_failed("E_NOT_FOUND", "screen_elements: no object \"" + id + "\"; {\"k\":\"screens\"} lists the screens");
    const std::size_t limit = static_cast<std::size_t>(std::clamp(args["limit"].as_number(60), 1.0, 400.0));
    std::size_t       shown = 0, total = 0;

    // The mode parts whose screen args resolve to an element of this actor, keyed by (component, element).
    std::map<std::pair<u64, u64>, std::vector<u32>> bound;
    if (const script::StarterLibrary* lib = ui::gamemode::mode_starter_library()) {
        for (const auto& part : c.session().mode_spec().parts) {
            const script::Starter* pattern = lib->find_pattern(part.pattern);
            if (pattern == nullptr) continue;
            for (const script::StarterParam& p : pattern->params) {
                const auto arg = std::ranges::find_if(part.args, [&](const auto& a) { return a.name == p.name; });
                if (!p.screen || arg == part.args.end() || arg->literal.empty()) continue;
                const Result<script::ScreenBinding> b = ui::gamemode::resolve_screen_arg(doc, arg->literal);
                if (!b.has_value() || b.value().actor != actor->id) continue;
                const u64 element = g_mutant_bound_by_component_only ? 0 : b.value().element.symbol;
                bound[{b.value().component.symbol, element}].push_back(part.id);
            }
        }
    }

    const std::unordered_map<u64, std::string> names = ui::gamemode::known_element_names(c.session().mode_spec());
    Json rows = Json::array();
    for (const ui::gamemode::ScreenCanvas& canvas : ui::gamemode::screen_canvas_rows(doc, *actor)) {
        const u64 component = canvas.component.symbol;
        Json row = Json::object();
        row.set("row", static_cast<u64>(canvas.row));
        row.set("component", id_json(HexKey(canvas.component.symbol, foundation::k0xHex16)));
        Json elements = Json::array();
        if (!canvas.view) row.set("problem", "the canvas cannot be read");
        if (canvas.view) {
            for (const codecs::CanvasElement& e : canvas.view->doc.elements) {
                const codecs::CanvasField* text   = canvas_field(e, "text");
                const codecs::CanvasField* colour = canvas_field(e, "rgba");
                if (colour != nullptr && colour->width != 16) colour = nullptr;
                if (text == nullptr && colour == nullptr) continue;
                if (++total > limit) continue;
                ++shown;
                Json el = Json::object();
                const auto known = names.find(e.name_sym);
                if (known != names.end()) el.set("name", known->second);
                else set_id(el, "name", HexKey(e.name_sym, foundation::k0xHex16), IdKind::Element);   // the key stays the address
                if (text != nullptr) {
                    std::string value = canvas_text(canvas.view->doc, *text);
                    if (value.size() > 40) value = value.substr(0, 40) + "...";
                    el.set("text", value);
                    el.set("cap", static_cast<u64>(text->width - 1));
                }
                if (const auto parts = bound.find({component, g_mutant_bound_by_component_only ? 0 : e.name_sym}); parts != bound.end()) {
                    Json ids = Json::array();
                    for (const u32 part : parts->second) ids.push(static_cast<u64>(part));
                    el.set("bound_by", std::move(ids));
                }
                if (colour != nullptr) {
                    if (const std::optional<std::array<f32, 4>> rgba = model::canvas_f32x4({canvas.view->doc.bytes.data() + colour->offset, 16})) {
                        Json lanes = Json::array();
                        for (const f32 lane : *rgba) lanes.push(std::round(lane * 1000.0) / 1000.0);
                        el.set("colour", std::move(lanes));
                    }
                }
                elements.push(std::move(el));
            }
        }
        row.set("elements", std::move(elements));
        rows.push(std::move(row));
    }
    if (rows.size() == 0) return read_failed("E_NOT_SCREEN", "screen_elements: \"" + id + "\" shows no canvas");
    Json out = Json::object();
    out.set("id", handle_of(*actor));
    out.set("rows", std::move(rows));
    if (shown < total) out.set("truncated", static_cast<u64>(total - shown));
    return out.dump();
}

// The Screens page's text and colour edits: the same canvas edit command, one undo step.
Result<OpResult> run_screen_set_field(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, args["id"], 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "screen.set_field: `id` names exactly one screen object");
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const model::Document& doc   = ctx.shell.document();
    const model::Actor*    actor = model::find_actor(doc, live.value().front());
    const std::optional<u64> key   = element_arg(args["element"]);
    const std::string&     field = args["field"].as_string();
    const std::string&     id    = targets.value().front();
    const std::span<const ui::screen_edits::FloatField> floats = ui::screen_edits::float_fields();
    const auto float_field = std::ranges::find(floats, field, &ui::screen_edits::FloatField::key);
    if (actor == nullptr || !key || (field != "text" && field != "colour" && float_field == floats.end())) {
        return failed("E_ARGS", "screen.set_field needs id, element (its name, or 0x<16 hex>) and field:text|colour|opacity with value");
    }
    const std::vector<ui::gamemode::ScreenCanvas> rows = ui::gamemode::screen_canvas_rows(doc, *actor);
    if (rows.empty()) return failed("E_NOT_SCREEN", "screen.set_field: " + id + " shows no canvas");
    const ui::gamemode::ScreenCanvas* canvas  = nullptr;
    const codecs::CanvasElement*      element = nullptr;
    for (const ui::gamemode::ScreenCanvas& row : rows) {
        if (args["row"].is_number() && row.row != static_cast<u32>(args["row"].as_number())) continue;
        if (!row.view) continue;
        const auto it = std::ranges::find(row.view->doc.elements, *key, &codecs::CanvasElement::name_sym);
        if (it == row.view->doc.elements.end()) continue;
        canvas  = &row;
        element = &*it;
        break;
    }
    if (element == nullptr) {
        return failed("E_NOT_FOUND", "screen.set_field: no element \"" + codecs::canvas_element_shown(*key) + "\" on " + id + "; {\"k\":\"screen_elements\",\"id\":\"" + id +
                                         "\"} lists them");
    }
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    if (float_field != floats.end()) {
        if (!args["value"].is_number()) return failed("E_ARGS", "screen.set_field: " + field + " is a number");
        return settle(ui::screen_edits::set_float(ctx.shell, actor->id, canvas->row, element->name_sym, *float_field, static_cast<f32>(args["value"].as_number())),
                      std::move(result));
    }
    Json fields = Json::object();
    if (field == "text") {
        fields.set("text", args["value"]);
    } else {
        const Json& v = args["value"];
        if (!v.is_array() || (v.size() != 3 && v.size() != 4)) return failed("E_ARGS", "screen.set_field: a colour is [r,g,b] or [r,g,b,a], each 0..1");
        fields.set("colour", v);
        if (v.size() == 3) fields.set("alpha", 1.0);   // the op's [r,g,b] has always meant opaque
    }
    return settle(write_screen_element(ctx, actor->id, canvas->row, element->name_sym, fields), std::move(result));
}

// The Screens page's Reset to stock (the element's edits) and Remove element, one undo step.
Result<OpResult> run_screen_reset(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, args["id"], 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "screen.reset: `id` names exactly one screen object");
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const model::Document& doc   = ctx.shell.document();
    const model::Actor*    actor = model::find_actor(doc, live.value().front());
    const std::optional<u64> key   = element_arg(args["element"]);
    if (actor == nullptr || !key) return failed("E_ARGS", "screen.reset needs id and element (its name, or 0x<16 hex>); remove:true takes the element out");
    std::optional<u32> row;
    u64 element = 0;
    for (const ui::gamemode::ScreenCanvas& c : ui::gamemode::screen_canvas_rows(doc, *actor)) {
        if (row || !c.view || (args["row"].is_number() && c.row != static_cast<u32>(args["row"].as_number()))) continue;
        if (const auto it = std::ranges::find(c.view->doc.elements, *key, &codecs::CanvasElement::name_sym); it != c.view->doc.elements.end()) {
            row = c.row;
            element = it->name_sym;
        }
    }
    if (!row) return failed("E_NOT_FOUND", "screen.reset: no element \"" + codecs::canvas_element_shown(*key) + "\" on " + targets.value().front());
    const bool        remove = args["remove"].as_bool();
    const char* const label = remove ? "Remove screen element" : "Reset screen element";
    Result<persist::AuthoredCommand> cmd =
        persist::author_actor_canvas_clear(doc, actor->id, element, remove ? persist::CanvasClear::Element : persist::CanvasClear::Fields, label, *row);
    if (!cmd.ok()) return failed_from(cmd);
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    return settle(ctx.shell.submit_command(std::move(cmd.value()), label), std::move(result));
}

Result<std::string> read_screens(const ReadContext& rc, const Json&) {
    ui::EditorController& c = *rc.shell;
    if (!c.session().is_open()) return read_failed("E_NO_LEVEL", "No level is open");
    const ScriptServices& scripts = script_services();
    const ui::StockLifts  lifts   = scripts.lifts ? scripts.lifts() : ui::StockLifts{};
    Json screens = Json::array();
    const model::Document& doc = c.document();
    for (const model::Actor& actor : doc.actors) {
        if (!ui::is_screen_actor(actor)) continue;
        Json row = Json::object();
        row.set("id", handle_of(actor));
        row.set("name", ui::shown_object_name(actor));
        Json list = Json::array();
        for (const ui::ScreenScript& s : ui::screen_scripts_of(actor, lifts)) {
            Json script = Json::object();
            script.set("script", ui::screen_script_label(doc, actor.id, s.asset));
            const bool editable = s.editable || g_mutant_screens_all_editable;
            script.set("editable", editable);
            if (s.pending) script.set("status", "pending");
            else if (!editable) script.set("status", "script not editable: " + s.why);
            list.push(std::move(script));
        }
        row.set("scripts", std::move(list));
        screens.push(std::move(row));
    }
    Json out = Json::object();
    out.set("screens", std::move(screens));
    return out.dump();
}

std::optional<ui::PreflightIntent> intent_of(const Json& args) {
    const std::string intent = args["intent"].is_string() ? args["intent"].as_string() : "export";
    if (intent == "export") return ui::PreflightIntent::Export;
    if (intent == "play") return ui::PreflightIntent::Play;
    return std::nullopt;
}

Result<std::string> read_validate(const ReadContext& rc, const Json& args) {
    ui::EditorController& c = *rc.shell;
    if (!c.session().is_open()) return read_failed("E_NO_LEVEL", "No level is open");
    const std::optional<ui::PreflightIntent> intent = intent_of(args);
    if (!intent) return read_failed("E_ARGS", "validate intent is play or export");
    Json list = Json::array();
    u64  blocking = 0;
    for (const ui::PreflightFinding& f : preflight_findings(c, *intent)) {
        Json row = Json::object();
        row.set("severity", severity_name(f.severity));
        row.set("code", f.code);
        row.set("message", f.message);
        if (!f.hint.empty()) row.set("hint", f.hint);
        if (!f.details.empty()) {
            Json details = Json::array();
            for (const std::string& line : f.details) details.push(line);
            row.set("details", std::move(details));
        }
        if (!f.go_to.empty()) row.set("go_to", f.go_to);
        if (!f.graph.empty()) row.set("graph", f.graph);
        if (f.node != 0) row.set("node", static_cast<u64>(f.node));
        Json actors = Json::array();
        for (ActorId id : f.actors) {
            if (const model::Actor* a = model::find_actor(c.document(), id)) actors.push(handle_of(*a));
        }
        if (actors.size() > 0) row.set("ids", std::move(actors));
        if (f.fix != ui::PreflightFix::None) row.set("fix", std::string(ui::preflight_fix_id(f.fix)));
        if (f.alt_fix != ui::PreflightFix::None) row.set("alt_fix", std::string(ui::preflight_fix_id(f.alt_fix)));
        if (!f.fix_label.empty()) row.set("fix_label", f.fix_label);
        blocking += ui::blocks(f);
        list.push(std::move(row));
    }
    Json out = Json::object();
    out.set("green", blocking == 0);
    out.set("blocking", blocking);
    out.set("findings", std::move(list));
    return out.dump();
}

std::vector<std::string> added_handles(const model::Document& doc, std::size_t before) {
    std::vector<std::string> out;
    for (std::size_t i = before; i < doc.actors.size(); ++i) out.push_back(handle_of(doc.actors[i]));
    return out;
}

std::optional<codecs::CollisionShape> shape_of(const Json& v) {
    if (!v.is_string()) return codecs::CollisionShape::Simplified;
    const std::string& s = v.as_string();
    if (s == "simplified") return codecs::CollisionShape::Simplified;
    if (s == "exact") return codecs::CollisionShape::Exact;
    if (s == "convex") return codecs::CollisionShape::ConvexHull;
    return std::nullopt;
}

// `name` is from.model. One more placement of the import, as the Assets panel's "Place another" makes it: its
// collision preset and materials as the import's. (ui::place_prop refuses inside an agent batch: it checks that its
// placement is the last undo entry, which the batch's group hides; prop.make rebuilds collision as another shape.)
Result<OpResult> run_model_source(OpContext& ctx, const Json& source, const Trs& at) {
    const std::string& name = source.is_object() ? source["name"].as_string() : source.as_string();
    const Json&        lights = source["lights"];
    if (source.is_object() && !lights.is_null() && !lights.is_bool()) return failed("E_ARGS", "create: a model's `lights` is true or false");
    const std::optional<ui::PropModel> model = ui::find_prop_model(ctx.shell, name);
    if (!model) return failed("E_NOT_FOUND", "create: no imported model is named \"" + name + "\"; ec_read catalog models lists them");
    const std::size_t before = ctx.shell.document().actors.size(), lights_before = ctx.shell.document().lights.size();
    const Status      status = ctx.shell.place_import_instance(model->meshes, model->name, at.pos, source.is_object() && lights.as_bool());
    if (!status.ok()) return settle(status, {});
    OpResult result;
    const std::vector<std::string> added = added_handles(ctx.shell.document(), before);
    result.added.assign(added.begin(), added.end());
    for (std::size_t i = lights_before; i < ctx.shell.document().lights.size(); ++i) result.added.push_back(light_handle(ctx.shell.document().lights[i].id));
    return settle(status, std::move(result));
}

Result<OpResult> run_prop_make(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "prop.make: `id` names exactly one object");
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const std::optional<ui::PropModel> model = ui::find_prop_model(ctx.shell, args["model"].as_string());
    if (!model) return failed("E_NOT_FOUND", "prop.make: no imported model is named \"" + args["model"].as_string() + "\"");
    const std::optional<codecs::CollisionShape> shape = shape_of(args["shape"]);
    if (!shape) return failed("E_ARGS", "prop.make: shape is simplified, exact or convex");
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    return settle(ui::make_prop_with_model(ctx.shell, live.value().front(), *model, *shape, {}, "Make prop"), std::move(result));
}

Result<OpResult> run_model_movable(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    OpResult result;
    Status   status;
    for (std::size_t i = 0; i < live.value().size(); ++i) {
        const Status one = ctx.shell.make_movable(live.value()[i], "Make movable");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
        if (!one.ok()) return settle(status, {});
        result.changed.push_back(targets.value()[i]);
    }
    result.resolved = static_cast<u32>(live.value().size());
    return settle(status, std::move(result));
}

Result<OpResult> run_mover_make(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const auto is_vec3 = [](const Json& v) {
        return v.is_array() && v.size() == 3 && v[std::size_t{0}].is_number() && v[std::size_t{1}].is_number() && v[std::size_t{2}].is_number();
    };
    const auto vec3_of = [](const Json& v) {
        return Vec3{static_cast<f32>(v[std::size_t{0}].as_number()), static_cast<f32>(v[std::size_t{1}].as_number()),
                    static_cast<f32>(v[std::size_t{2}].as_number())};
    };
    const Json& offset = args["offset"];
    const Json& turn   = args["turn"];
    if (!is_vec3(offset) || !(turn.is_null() || is_vec3(turn)) || !args["duration"].is_number()) {
        return failed("E_ARGS", "mover.make: `offset` is the open offset [x,y,z] in metres, `turn` (optional) the open turn [x,y,z] "
                                "in degrees, and `duration` the move time in seconds");
    }
    const auto event_arg = [&args, &ctx](const char* key, u64& out) {
        const Json& value = args[key];
        if (value.is_null()) return true;
        if (!value.is_string()) return false;
        const std::optional<u64> event = event_of(ctx.shell, value.as_string());
        if (event) out = *event;
        return event.has_value();
    };
    ui::MoverEvents drive;
    const Json&     auto_close = args["auto_close"];
    const Json&     passable   = args["collision_off_while_open"];
    if (!event_arg("open_on", drive.open_on) || !event_arg("close_on", drive.close_on) || !(auto_close.is_null() || auto_close.is_number()) ||
        !(passable.is_null() || passable.is_bool())) {
        return failed("E_ARGS", "mover.make: `open_on` and `close_on` are events by the name the GUI shows (list them with ec_read "
                                "{\"k\":\"script\",\"op\":\"events\",\"query\":\"...\"}), `auto_close` is seconds and "
                                "`collision_off_while_open` is true or false");
    }
    if (auto_close.is_number()) drive.auto_close = static_cast<f32>(auto_close.as_number());
    drive.collision_off_while_open = passable.is_bool() ? passable.as_bool() : ui::g_mutant_mover_passable_default;
    const Vec3 by = vec3_of(offset);
    const Vec3 turned = turn.is_null() ? Vec3{} : vec3_of(turn);
    script::EventRegistry& events = level_events(ctx.shell);
    for (const u64 event : {drive.open_on, drive.close_on}) {
        if (event != 0 && events.find(event) == nullptr) {
            return failed("E_EVENT_UNKNOWN", "mover.make: " + foundation::id_name(event, IdKind::Event) + " is no event the game or this level knows");
        }
    }
    // A dry run previews the rows only.
    if (ctx.dry_run) drive = {};
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.resolved = static_cast<u32>(live.value().size());
    std::vector<std::string> graphs;
    const Status status = ui::make_driven_mover(ctx.shell, events, live.value(), by, static_cast<f32>(args["duration"].as_number()), drive,
                                                "Animated mover", &graphs, turned);
    Json made = Json::array();
    for (const std::string& name : graphs) made.push(name);
    Json value = Json::object();
    value.set("graphs", std::move(made));
    result.value_json = value.dump();
    return settle(status, std::move(result));
}

Result<OpResult> run_mode_template(OpContext& ctx, const Json& args) {
    const script::StarterLibrary* library = g_services.starters ? g_services.starters() : nullptr;
    if (library == nullptr) return failed("E_UNAVAILABLE", "mode.template: the starter graphs are not loaded in this editor");
    if (!args["key"].is_string()) return failed("E_ARGS", "mode.template: `key` names a template; ec_read catalog mode_templates lists them");
    model::mode::ModeSpec current = ctx.shell.mode();
    if (args["family"].is_string() && args["family"].as_string() != current.family) {
        const std::string& family = args["family"].as_string();
        const char* gametype = family == "arena" ? "echo_arena" : family == "combat" ? "echo_combat" : family == "social" ? "Social_2.0" : nullptr;
        if (gametype == nullptr) return failed("E_ARGS", "mode.template: family is arena, combat or social");
        current = model::mode::mode_from_preset(family, gametype, {});
    }
    Result<ui::ModeFromTemplate> made = ui::mode_from_template(current, current.rules, *library, args["key"].as_string());
    if (!made.ok()) return failed_from(made);
    return settle(ctx.shell.set_mode(std::move(made.value().spec), std::move(made.value().rules), "Mode template"), {});
}

Result<OpResult> run_mode_setting(OpContext& ctx, const Json& args) {
    model::mode::ModeSpec spec = ctx.shell.mode();
    const std::string& key = args["key"].as_string();
    const auto it = std::find_if(spec.settings.begin(), spec.settings.end(), [&key](const model::mode::ModeSetting& s) { return s.key == key; });
    if (it == spec.settings.end()) return failed("E_NOT_FOUND", "mode.setting: the mode has no setting \"" + key + "\"; ec_read gamemode lists them");
    const std::optional<std::string> literal = json_literal(args["value"]);
    if (!literal) return failed("E_ARGS", "mode.setting: `value` is a number, a bool or a string");
    if (it->min != it->max && !g_mutant_setting_unchecked) {
        if (!args["value"].is_number()) return failed("E_ARGS", "mode.setting: \"" + key + "\" takes a number");
        const double value = args["value"].as_number();
        if (value < it->min || value > it->max) {
            char range[96];
            std::snprintf(range, sizeof range, " is outside %g..%g", it->min, it->max);
            return failed("E_RANGE", "mode.setting: " + *literal + range);
        }
    }
    it->value_literal = *literal;
    return settle(ctx.shell.set_mode(std::move(spec), std::nullopt, "Set " + it->label), {});
}

Result<OpResult> run_validate_fix(OpContext& ctx, const Json& args) {
    const std::optional<ui::PreflightIntent> intent = intent_of(args);
    if (!intent) return failed("E_ARGS", "validate.fix: intent is play or export");
    const std::string& code = args["code"].as_string();
    std::optional<ActorId> wanted;
    if (args.find("id")) {
        Result<std::vector<std::string>> targets = resolve_targets(ctx, args["id"], 1);
        if (!targets.ok()) return failed_from(targets);
        const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
        if (!live.ok()) return failed_from(live);
        if (!live.value().empty()) wanted = live.value().front();
    }
    std::vector<ui::PreflightFinding> findings = preflight_findings(ctx.shell, *intent);
    // {fix} picks a finding's second fix by its id (alt_fixes in ec_read validate); the first fix is the default.
    const std::string& fix_id = args["fix"].as_string();
    for (ui::PreflightFinding& f : findings) {
        if (!fix_id.empty() && f.alt_fix != ui::PreflightFix::None && ui::preflight_fix_id(f.alt_fix) == fix_id) f = ui::as_alt_fix(f);
    }
    const auto it = std::find_if(findings.begin(), findings.end(), [&](const ui::PreflightFinding& f) {
        return f.code == code && f.fix != ui::PreflightFix::None && (fix_id.empty() || ui::preflight_fix_id(f.fix) == fix_id) &&
               (!wanted || std::find(f.actors.begin(), f.actors.end(), *wanted) != f.actors.end());
    });
    if (it == findings.end()) return failed("E_NOT_FOUND", "validate.fix: no finding " + code + " with a fix; ec_read validate lists the findings and their fix ids");
    Vec3 near{};
    if (args["at"].is_array() && args["at"].size() == 3) {
        near = {static_cast<f32>(args["at"][std::size_t{0}].as_number()), static_cast<f32>(args["at"][std::size_t{1}].as_number()),
                static_cast<f32>(args["at"][std::size_t{2}].as_number())};
    } else if (!it->actors.empty()) {
        if (const model::Actor* a = model::find_actor(ctx.shell.document(), it->actors.front())) near = a->transform.pos;
    }
    std::vector<std::pair<ActorId, std::string>> named;   // the finding's objects as they were before the fix
    for (ActorId id : it->actors) {
        if (const model::Actor* a = model::find_actor(ctx.shell.document(), id)) named.emplace_back(id, handle_of(*a));
    }
    const std::size_t before = ctx.shell.document().actors.size();
    const Status      status = g_mutant_fix_applies_nothing ? Status{} : ui::apply_fix(ctx.shell, *it, near);
    if (!status.ok()) return settle(status, {});
    OpResult result;
    const std::vector<std::string> added = added_handles(ctx.shell.document(), before);
    result.added.assign(added.begin(), added.end());
    for (const auto& [id, handle] : named) {
        if (const model::Actor* a = model::find_actor(ctx.shell.document(), id)) {
            result.changed.push_back(handle_of(*a));
        } else {
            result.removed.push_back(handle);
        }
    }
    result.value_json = "{\"fix\":\"" + std::string(ui::preflight_fix_id(it->fix)) + "\"}";
    return settle(status, std::move(result));
}

const bool registered = [] {
    ReadKindDef catalog;
    catalog.kind      = "catalog";
    catalog.signature = "catalog {domain, q?, cursor?, limit?}";
    catalog.summary   = "What can be made: object templates, addable components, imported models, materials (source stock|project), mode templates, gamemode presets, screen kinds, props (every stock level's Content panel props: create {\"from\":{\"prop\":{name, level, n?}}}), kits (create {\"from\":{\"kit\":key}}), prefabs (prefab.apply {id, prefab:key}). Paginated.";
    catalog.main_thread_if = [](const Json& args) {
        const std::string& d = args["domain"].as_string();
        return d == "models" || d == "materials" || (d == "mode_templates" && !args["family"].is_string()) || d == "gamemode_presets" || d == "reverbs" || d == "sound_zones" || d == "props" || d == "sounds" || d == "prefabs";
    };
    catalog.run = read_catalog;
    register_read_kind(std::move(catalog));

    ReadKindDef gamemode;
    gamemode.kind        = "gamemode";
    gamemode.signature   = "gamemode {}";
    gamemode.summary     = "The level's mode: summary, win_sentence, status, settings, rules, parts with proof, patterns, graph_state, findings with fixes, screens.";
    gamemode.main_thread = true;
    gamemode.run         = read_gamemode;
    register_read_kind(std::move(gamemode));

    ReadKindDef bodies;
    bodies.kind        = "bodies";
    bodies.signature   = "bodies {}";
    bodies.summary     = "What swaps the player's body: arena and combat land zones and launch tube launchers (counts and actors), the body, equipment and bot rows the level carries with what each is, and how to add combat chassis zones.";
    bodies.main_thread = true;
    bodies.run         = read_bodies;
    register_read_kind(std::move(bodies));

    ReadKindDef screens;
    screens.kind        = "screens";
    screens.signature   = "screens {}";
    screens.summary     = "Every screen object and its scripts, each editable or \"script not editable\" with the reason.";
    screens.main_thread = true;
    screens.run         = read_screens;
    register_read_kind(std::move(screens));

    ReadKindDef screen_elements;
    screen_elements.kind        = "screen_elements";
    screen_elements.signature   = "screen_elements {id, limit?}";
    screen_elements.summary     = "A screen object's text and colour elements per canvas row: name, text with its cap, colour, bound_by (the mode parts that write it). id is a handle, a name or the gamemode read's actor:<nodeid>.";
    screen_elements.examples    = {R"({"k":"screen_elements","id":"<handle>"})"};
    screen_elements.main_thread = true;
    screen_elements.run         = read_screen_elements;
    register_read_kind(std::move(screen_elements));

    OpDef screen_set_field;
    screen_set_field.name      = "screen.set_field";
    screen_set_field.signature = "screen.set_field {id, element, field:text|colour|opacity, value, row?}";
    screen_set_field.summary   = "Sets a screen element's text (within its cap), colour [r,g,b,a?] or opacity 0..1 as the Screen page and canvas card do.";
    screen_set_field.examples  = {R"({"op":"screen.set_field","id":"<handle>","element":"title","field":"text","value":"BLUE WINS"})"};
    screen_set_field.run       = run_screen_set_field;
    register_op(std::move(screen_set_field));

    OpDef screen_reset;
    screen_reset.name      = "screen.reset";
    screen_reset.signature = "screen.reset {id, element, row?, remove?}";
    screen_reset.summary   = "The Screen page's Reset to stock for one element's edits, or Remove element with remove:true; one undo step.";
    screen_reset.examples  = {R"({"op":"screen.reset","id":"<handle>","element":"title"})"};
    screen_reset.run       = run_screen_reset;
    register_op(std::move(screen_reset));

    ReadKindDef validate;
    validate.kind        = "validate";
    validate.signature   = "validate {intent?:play|export}";
    validate.summary     = "What Play or Export would stop on or warn about, each finding with its code, objects and fix id.";
    validate.main_thread = true;
    validate.run         = read_validate;
    register_read_kind(std::move(validate));

    CreateSource model;
    model.key       = "model";
    model.signature = R"(create {from:{model:"<name>"|{name,lights?}}, at})";
    model.summary   = "One more prop drawing a model this project imported, with its collision built as `shape`. lights:true adds the lights in the model's file, attached to the copy.";
    model.examples  = {R"({"op":"create","from":{"model":"crate"},"at":[2,0,4],"as":"$c"})"};
    model.run       = run_model_source;
    register_create_source(std::move(model));

    OpDef prop_make;
    prop_make.name      = "prop.make";
    prop_make.signature = "prop.make {id, model, shape?}";
    prop_make.summary   = "Turns a static prop into one drawing an imported one-part model (its collision rebuilt as `shape`).";
    prop_make.examples  = {R"({"op":"prop.make","id":"$p","model":"crate","shape":"exact"})"};
    prop_make.run       = run_prop_make;
    register_op(std::move(prop_make));

    OpDef model_movable;
    model_movable.name      = "model.movable";
    model_movable.signature = "model.movable {id|ids}";
    model_movable.summary   = "Makes imported static models movable (a door): a physics body from the model so collision moves with it, "
                              "and a network id. Move them with the door starter. prefab.apply (door, platform, movable) does this for any map; "
                              "see catalog prefabs.";
    model_movable.examples  = {R"({"op":"model.movable","id":"$door"})"};
    model_movable.run       = run_model_movable;
    register_op(std::move(model_movable));

    OpDef mover_make;
    mover_make.name      = "mover.make";
    mover_make.signature = "mover.make {id|ids, offset:[x,y,z], turn?:[x,y,z], duration, open_on?, close_on?, auto_close?, collision_off_while_open?}";
    mover_make.summary   = "Gives objects the arena tube doors' platform rows: open slides each by offset in duration seconds, close "
                           "slides it back (imported Static models are made movable first). With open_on (and close_on, events as "
                           "a name such as \"nevt_round_start\"; auto_close seconds) the same undo step builds each object's mover graph on the level host, "
                           "so it moves; without them, only the rows (Details' Movement card does the same). turn [x,y,z] in degrees also "
                           "turns it on the open and back on the close; offset [0,0,0] with a turn turns it in place. "
                           "collision_off_while_open (default false) is for a door: the game never moves a static body, so the "
                           "graph turns the object's collision off for the open and on after the close; a lift or platform leaves it "
                           "false and stays solid. prefab.apply (slide, rotate, door, platform, movable) does this for any map; see catalog prefabs.";
    mover_make.examples  = {R"({"op":"mover.make","id":"$door","offset":[0,0,-3],"duration":2,"open_on":"nevt_round_start","close_on":"nevt_round_restart","collision_off_while_open":true})",
                            R"({"op":"mover.make","id":"$door","offset":[0,0,-3],"duration":2})",
                            R"({"op":"mover.make","id":"$gate","offset":[0,0,0],"turn":[0,90,0],"duration":2,"open_on":"nevt_round_start"})"};
    mover_make.run       = run_mover_make;
    register_op(std::move(mover_make));

    OpDef mode_template;
    mode_template.name      = "mode.template";
    mode_template.signature = "mode.template {key, family?}";
    mode_template.summary   = "Makes the level's mode a custom mode built on a round-ending template (first to N, round timer).";
    mode_template.examples  = {R"({"op":"mode.template","key":"round_timer","family":"arena"})"};
    mode_template.run       = run_mode_template;
    register_op(std::move(mode_template));

    OpDef mode_setting;
    mode_setting.name      = "mode.setting";
    mode_setting.signature = "mode.setting {key, value}";
    mode_setting.summary   = "Sets one of the mode's settings (a template's target score or round length), its range checked.";
    mode_setting.examples  = {R"({"op":"mode.setting","key":"seconds","value":300})"};
    mode_setting.run       = run_mode_setting;
    register_op(std::move(mode_setting));

    OpDef validate_fix;
    validate_fix.name      = "validate.fix";
    validate_fix.signature = "validate.fix {code, id?, intent?, fix?}";
    validate_fix.summary   = "Applies a validate finding's fix (add_spawns, restore_kit, add_components, prop_collision, restore_template, ...) as an edit; "
                             "fix names the finding's alt_fix instead.";
    validate_fix.examples  = {R"({"op":"validate.fix","code":"VAL.SPAWNS.MISSING"})"};
    validate_fix.run       = run_validate_fix;
    register_op(std::move(validate_fix));

    return true;
}();

}  // namespace

void set_content_services(ContentServices services) { g_services = std::move(services); }

Status write_screen_element(OpContext& ctx, ActorId actor_id, u32 row, u64 element, const Json& fields) {
    Status status;
    const auto refuse = [&status](std::string code, const std::string& message) {
        status.add(agent_error(std::move(code), "screen: " + message));
        return status;
    };
    const model::Document& doc = ctx.shell.document();
    const model::Actor*    actor = model::find_actor(doc, actor_id);
    if (actor == nullptr || !fields.is_object() || fields.size() == 0) return refuse("E_ARGS", "fields {text?, colour?, alpha?} on a screen object's element");
    const std::vector<ui::gamemode::ScreenCanvas> canvases = ui::gamemode::screen_canvas_rows(doc, *actor);
    const codecs::CanvasElement* el = nullptr;
    const codecs::CanvasDoc*     canvas = nullptr;
    for (const ui::gamemode::ScreenCanvas& c : canvases) {
        if (c.row != row || !c.view) continue;
        const auto it = std::ranges::find(c.view->doc.elements, element, &codecs::CanvasElement::name_sym);
        if (it != c.view->doc.elements.end()) el = &*it, canvas = &c.view->doc;
    }
    const std::string shown = codecs::canvas_element_shown(element);
    if (el == nullptr) return refuse("E_NOT_FOUND", "no element \"" + shown + "\" on canvas row " + std::to_string(row) + " of " + handle_of(*actor));
    std::vector<persist::CanvasValue> values;
    std::optional<std::array<f32, 4>> rgba;
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& label = fields.keys()[i];
        const Json&        v = fields.items()[i];
        if (label == "text") {
            const codecs::CanvasField* text = canvas_field(*el, "text");
            if (text == nullptr) return refuse("E_FIELD_UNKNOWN", "element \"" + shown + "\" has no text");
            if (!v.is_string()) return refuse("E_ARGS", "a text value is a string");
            const std::string& s = v.as_string();
            if (s.size() + 1 > text->width && !g_mutant_screen_text_uncapped) {
                return refuse("E_RANGE", "\"" + shown + "\" holds up to " + std::to_string(text->width - 1) +
                                             " characters, the room the stock canvas reserves; this text has " + std::to_string(s.size()));
            }
            values.push_back({el->name_sym, "text", model::canvas_text_bytes(s)});
        } else if (label == "colour" || label == "alpha") {
            const codecs::CanvasField* f = canvas_field(*el, "rgba");
            if (f == nullptr || f->width != 16) return refuse("E_FIELD_UNKNOWN", "element \"" + shown + "\" has no colour");
            if (!rgba) rgba = model::canvas_f32x4({canvas->bytes.data() + f->offset, 16}).value_or(std::array<f32, 4>{0.f, 0.f, 0.f, 1.f});
            const auto lane_ok = [](const Json& x) { return x.is_number() && x.as_number() >= 0.0 && x.as_number() <= 1.0; };
            if (label == "alpha") {
                if (!lane_ok(v)) return refuse(v.is_number() ? "E_RANGE" : "E_ARGS", "alpha is a number 0..1, not " + v.dump());
                (*rgba)[3] = static_cast<f32>(v.as_number());
                continue;
            }
            if (!v.is_array() || (v.size() != 3 && v.size() != 4)) return refuse("E_ARGS", "a colour is [r,g,b] or [r,g,b,a] (sRGB), each 0..1");
            for (std::size_t lane = 0; lane < v.size(); ++lane) {
                if (!lane_ok(v[lane])) return refuse("E_RANGE", "colour channels are 0..1, not " + v[lane].dump());
                (*rgba)[lane] = static_cast<f32>(v[lane].as_number());
            }
        } else {
            return refuse(label == "element" ? "E_FIELD_READONLY" : "E_FIELD_UNKNOWN", label + " is not written; the fields are text, colour and alpha");
        }
    }
    const bool text_set = !values.empty();
    if (rgba) values.push_back({el->name_sym, "rgba", model::canvas_f32_bytes(*rgba)});
    const char* const label = text_set && rgba ? "Edit screen element" : rgba ? "Edit screen colour" : "Edit screen text";
    Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_edits(doc, actor_id, std::move(values), label, row);
    if (!cmd.ok()) {
        for (const Diagnostic& d : cmd.diagnostics()) status.add(d);
        return status;
    }
    return ctx.shell.submit_command(std::move(cmd.value()), label);
}

std::vector<ui::PreflightFinding> preflight_findings(const ui::EditorController& c, ui::PreflightIntent intent) {
    const std::vector<ui::Issue> bake = g_services.bake_issues ? g_services.bake_issues() : std::vector<ui::Issue>{};
    const std::vector<ActorId> unbaked = g_services.unbaked_imports ? g_services.unbaked_imports() : std::vector<ActorId>{};
    return ui::preflight(c, g_services.graphs ? g_services.graphs() : c.session().graphs().get(), intent, script_map_name(c), bake,
                         g_services.missing_components, unbaked);
}

std::optional<std::string> json_literal(const Json& v) {
    if (v.is_string()) return v.as_string();
    if (v.is_bool()) return std::string(v.as_bool() ? "true" : "false");
    if (v.is_number()) {
        char text[32];
        std::snprintf(text, sizeof text, "%.9g", v.as_number());
        return std::string(text);
    }
    return std::nullopt;
}
const ContentServices& content_services() { return g_services; }

Result<const std::vector<importers::PaletteEntry>*> ready_props(std::string_view who) {
    if (!g_services.props) return std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", std::string(who) + ": the Library's props are not available in this editor")};
    const PropPalette palette = g_services.props();
    if (palette.state == PropPalette::State::Failed) {
        return std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", std::string(who) + ": the Library could not read the stock levels' props: " + palette.why)};
    }
    if (palette.state == PropPalette::State::Loading) {
        static const std::vector<importers::PaletteEntry> none;
        if (g_mutant_props_loading_empty) return &none;
        return std::vector<Diagnostic>{agent_error("E_BUSY", std::string(who) + ": the Library is still reading the props of the stock levels; "
                                                                                "retry_after 2000 ms")};
    }
    return palette.entries;
}

const importers::StockEffect* find_effect(const importers::EffectCatalog& catalog, std::string_view text) {
    if (const importers::StockEffect* by_label = catalog.find_label(text)) return by_label;
    if (!text.starts_with("0x") && !text.starts_with("0X")) return nullptr;
    u64 stem = 0;
    const std::string_view digits = text.substr(2);
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), stem, 16);
    return ec == std::errc{} && end == digits.data() + digits.size() && !digits.empty() ? catalog.find(stem) : nullptr;
}

}  // namespace echo::agent
