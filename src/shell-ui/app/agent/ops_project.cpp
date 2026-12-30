// AIP-E parity: the level's rules files as a registry kind with rules.set over any path the rules table knows, the
// Inspector's model swap, and rename for objects and lights. Main thread: everything reads the controller.
#include <algorithm>
#include <ui/names.hpp>
#include <cctype>
#include <cmath>
#include <charconv>
#include <unordered_set>
#include <string>
#include <vector>
#include <echo/codecs/emitters.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/document-model/game_rules.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/importers/resource_catalog.hpp>
#include <ui/controller.hpp>
#include <ui/game_rules.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/session.hpp>
#include "content.hpp"
#include "entity_registry.hpp"
#include "gui_parity.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"

namespace echo::agent {
namespace {

namespace rules = model::rules;

Diagnostic refusal(std::string code, std::string message) { return agent_error(std::move(code), std::move(message)); }

// The level's stock rules files, read once per level and corpus, as the Level & Rules panel reads them.
struct RulesCache {
    std::string                   key;
    std::optional<ui::StockRules> stock;
    std::string                   error;
};

const ui::StockRules* level_rules(const ui::EditorController& c, std::string* why = nullptr) {
    static RulesCache cache;
    if (!c.session().is_open()) {
        if (why) *why = "no level is open";
        return nullptr;
    }
    const std::string& level = c.session().settings().level_name;
    const std::string  key = level + "|" + echo::path_utf8(c.session().corpus()) + "|" + std::to_string(c.session().generation());
    if (cache.key != key) {
        cache = {};
        cache.key = key;
        Result<ui::StockRules> read = ui::stock_rules(ui::read_balance_list(c.session().document()), c.session().corpus(), level);
        if (read.has_value()) cache.stock = std::move(read.value());
        else cache.error = read.diagnostics().empty() ? "the rules files could not be read" : read.diagnostics().front().message;
    }
    if (!cache.stock && why) *why = cache.error;
    return cache.stock ? &*cache.stock : nullptr;
}

constexpr rules::File kRulesFiles[] = {rules::File::MapSettings, rules::File::ArenaRules};

const ui::StockRulesFile* rules_file(const ui::EditorController& c, std::string_view key, std::string& why) {
    const std::optional<rules::File> file = rules::file_from_key(key);
    if (!file) {
        why = "E_ARGS: file is map_settings or arena_rules";
        return nullptr;
    }
    const ui::StockRules* stock = level_rules(c, &why);
    if (stock == nullptr) {
        why = "E_UNAVAILABLE: the level's rules files cannot be read here (" + why + ")";
        return nullptr;
    }
    const ui::StockRulesFile* f = stock->file(*file);
    if (f == nullptr) why = "E_RULE_UNKNOWN: this level ships no " + std::string(key) + " file";
    return f;
}

// One scalar of a rules body as the registry shows it: every number and boolean is listed; the ones the rules
// table knows are editable with its range, the rest read-only because an edit to them would not survive a save.
struct RulesScalar {
    std::string        path;
    rules::ScalarKind  kind{};
    std::string        literal;
    const rules::Field* field{};
};

std::vector<RulesScalar> scalars_of(const ui::StockRulesFile& stock, const rules::Edits& edits) {
    std::vector<RulesScalar> out;
    const Result<std::string> body = ui::effective_body(stock, edits);
    if (!body.has_value()) return out;
    const Result<std::vector<rules::Scalar>> scanned = rules::scan_json(body.value());
    if (!scanned.has_value()) return out;
    for (const rules::Scalar& s : scanned.value()) {
        out.push_back({s.path, s.kind, body.value().substr(s.offset, s.length), rules::field_for(stock.file, s.path)});
    }
    return out;
}

FieldDescriptor rules_descriptor(const RulesScalar& s) {
    FieldDescriptor d;
    d.label = s.path;
    d.type = s.kind == rules::ScalarKind::Number ? FieldType::Number : s.kind == rules::ScalarKind::Bool ? FieldType::Bool : FieldType::Text;
    const bool known = s.field != nullptr && (s.kind == rules::ScalarKind::Number || s.kind == rules::ScalarKind::Bool);
    d.editable = known;
    if (!known) d.why_readonly = "E_RULE_UNKNOWN: not in the rules table (Level does not show it either)";
    if (known && s.field->kind != rules::Kind::Bool) d.range = std::pair<double, double>{s.field->min, s.field->max};
    if (known) d.units = std::string(s.field->label);
    return d;
}

Json rules_value(const RulesScalar& s) {
    if (s.kind == rules::ScalarKind::Bool) return Json(s.literal == "true");
    if (s.kind == rules::ScalarKind::Number) {
        const std::optional<double> v = rules::parse_literal(s.literal);
        return v ? Json(*v) : Json();
    }
    if (s.kind == rules::ScalarKind::String && s.literal.size() >= 2) return Json(s.literal.substr(1, s.literal.size() - 2));
    return Json();
}

// Every value checked before the first write, so a bad one leaves the rules untouched. Writes go through set_rule,
// the panel's own call: the same range refusal, the same cross-field warnings, one undo entry each inside the batch.
Status write_rules(ui::EditorController& c, const ui::StockRulesFile& stock, const Json& fields) {
    if (!fields.is_object() || fields.size() == 0) return Status(std::vector<Diagnostic>{refusal("E_ARGS", "rules: `fields` is {path: value}")});
    const std::vector<RulesScalar> scalars = scalars_of(stock, c.session().rule_edits());
    std::vector<std::pair<std::string, double>> writes;
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& path = fields.keys()[i];
        const Json&        value = fields.items()[i];
        const auto s = std::ranges::find_if(scalars, [&](const RulesScalar& r) { return r.path == path; });
        if (s == scalars.end()) {
            return Status(std::vector<Diagnostic>{refusal("E_FIELD_UNKNOWN", "rules: " + std::string(rules::file_key(stock.file)) + " has no value at \"" + path +
                                                                                 "\"; find {kinds:[\"rules\"]} lists every path")});
        }
        const FieldDescriptor d = rules_descriptor(*s);
        if (!d.editable) return Status(std::vector<Diagnostic>{refusal("E_FIELD_READONLY", "rules: \"" + path + "\" is read-only: " + d.why_readonly)});
        double number = 0;
        if (value.is_null()) {   // back to the stock value
            Result<std::vector<rules::Value>> stock_values = rules::known_values(stock.file, stock.resource.body);
            const auto v = stock_values.has_value() ? std::ranges::find_if(stock_values.value(), [&](const rules::Value& r) { return r.path == path; })
                                                    : std::vector<rules::Value>::const_iterator{};
            if (!stock_values.has_value() || v == stock_values.value().end()) return Status(std::vector<Diagnostic>{refusal("E_FIELD_UNKNOWN", "rules: no stock value at " + path)});
            number = v->number;
        } else if (d.type == FieldType::Bool) {
            if (!value.is_bool()) return Status(std::vector<Diagnostic>{refusal("E_FIELD_TYPE", "rules: " + path + " takes true or false")});
            number = value.as_bool() ? 1 : 0;
        } else {
            if (!value.is_number()) return Status(std::vector<Diagnostic>{refusal("E_FIELD_TYPE", "rules: " + path + " takes a number")});
            number = value.as_number();
            const std::vector<Diagnostic> range = rules::check_value(*s->field, path, number);
            if (!range.empty()) return Status(std::vector<Diagnostic>{refusal("E_FIELD_RANGE", "rules: " + range.front().message)});
        }
        writes.emplace_back(path, number);
    }
    Status status;
    for (const auto& [path, number] : writes) {
        const Status one = c.set_rule(stock, path, number);
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
        if (!one.ok()) return status;
    }
    return status;
}

class RulesAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "rules"; }
    std::string_view summary() const override {
        return "The level's rules JSON files (rules:map_settings, rules:arena_rules): every number and boolean by its '|' path; the rules table's own are editable "
               "with its range.";
    }
    std::vector<FieldDescriptor> kind_fields() const override { return {}; }
    bool fields_vary() const override { return true; }
    std::vector<std::string_view> written_labels() const override { return {"*"}; }   // write_rules: every path, refusing read-only ones
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const ui::StockRules* stock = level_rules(*scope.shell);
        if (stock == nullptr) return;
        for (rules::File f : kRulesFiles) {
            if (stock->file(f) == nullptr) continue;
            Entity e;
            e.id = "rules:" + std::string(rules::file_key(f));
            e.key[0] = static_cast<u64>(f);
            if (!emit(std::move(e))) return;
        }
    }
    std::vector<FieldDescriptor> fields(const EntityScope& scope, const Entity& e) const override {
        std::vector<FieldDescriptor> out;
        const ui::StockRulesFile* stock = file_of(scope, e);
        if (stock == nullptr) return out;
        for (const RulesScalar& s : scalars_of(*stock, scope.shell->session().rule_edits())) out.push_back(rules_descriptor(s));
        return out;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const ui::StockRulesFile* stock = file_of(scope, e);
        if (stock == nullptr) return {};
        for (const RulesScalar& s : scalars_of(*stock, scope.shell->session().rule_edits())) {
            if (s.path == d.label) return {rules_value(s), {}, {}};
        }
        return {};
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view) const override {
        if (!id.starts_with("rules:")) return std::nullopt;
        return EntityAdapter::resolve(scope, id, {});
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        const ui::StockRules* stock = level_rules(ctx.shell);
        const ui::StockRulesFile* file = stock ? stock->file(static_cast<rules::File>(e.key[0])) : nullptr;
        if (file == nullptr) return Status(std::vector<Diagnostic>{refusal("E_TARGET_UNKNOWN", "rules: " + ui::shown_key_text(e.id, ctx.shell.session().names(), &ctx.shell.document()) + " is not loaded")});
        return write_rules(ctx.shell, *file, fields);
    }

private:
    static const ui::StockRulesFile* file_of(const EntityScope& scope, const Entity& e) {
        if (scope.shell == nullptr) return nullptr;
        const ui::StockRules* stock = level_rules(*scope.shell);
        return stock ? stock->file(static_cast<rules::File>(e.key[0])) : nullptr;
    }
};

Result<OpResult> run_rules_set(OpContext& ctx, const Json& args) {
    std::string why;
    const ui::StockRulesFile* stock = rules_file(ctx.shell, args["file"].as_string(), why);
    if (stock == nullptr) {
        const std::size_t colon = why.find(':');
        return failed(why.substr(0, colon), "rules.set: " + why.substr(colon + 2));
    }
    Json fields = args["fields"];
    if (args["path"].is_string()) {
        fields = Json::object();
        fields.set(args["path"].as_string(), args["value"]);
    }
    OpResult result;
    result.changed.push_back("rules:" + std::string(rules::file_key(stock->file)));
    return settle(write_rules(ctx.shell, *stock, fields), std::move(result));
}

// ---------------------------------------------------------------------------------------------------------------

std::optional<u64> parse_symbol(const Json& v) {
    if (v.is_number()) return static_cast<u64>(v.as_number());
    if (!v.is_string()) return std::nullopt;
    std::string_view s = v.as_string();   // a string is hex, as find and catalog print symbols, with or without 0x
    if (std::optional<u64> unnamed = ui::resolve_unnamed(s)) return unnamed;
    if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
    u64 out = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out, 16);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty()) return std::nullopt;
    return out;
}

u64 static_model_of(const model::ComponentInstance& row) {
    const std::optional<FieldId> id = ui::inspect::field_id(row.system, "asset");   // the card's kStaticAssetField
    if (!id) return 0;
    for (const auto& [fid, value] : row.fields) {
        if (fid != *id) continue;
        if (const Symbol64* s = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*s);
        if (const u64* w = std::get_if<u64>(&value.v)) return *w;
    }
    return 0;
}

// The Inspector's Change model on a static prop: the level's own static models plus the other levels' models the
// picker lists (other_level_models). Each prop is placed again from the new model through swap_static_model.
// `like` names a static prop whose model the targets take (the GUI's Replace with).
std::optional<u64> model_of_like(const OpContext& ctx, const Json& like, CsNameHash statics) {
    const Result<std::vector<std::string>> named = resolve_targets(ctx, like, 1);
    if (!named.ok() || named.value().size() != 1) return std::nullopt;
    const std::vector<ActorId> ids    = actors_of(ctx.shell, named.value());
    const model::Actor*        source = ids.empty() ? nullptr : model::find_actor(ctx.shell.document(), ids.front());
    if (source == nullptr) return std::nullopt;
    for (const model::ComponentInstance& row : source->components) {
        if (row.system == statics) return static_model_of(row);
    }
    return std::nullopt;
}

Result<OpResult> run_model_swap(OpContext& ctx, const Json& args) {
    const CsNameHash         statics = codecs::system_of_type("CStaticInstanceModelCRWin10");
    const bool               by_like = args.find("like") != nullptr;
    const std::optional<u64> next    = by_like ? model_of_like(ctx, args["like"], statics) : parse_symbol(args["model"]);
    if (by_like && (!next || *next == 0)) return failed("E_NOT_STATIC", "model.swap: `like` names one static prop whose model the targets take");
    if (!next || *next == 0) return failed("E_ARGS", "model.swap: `model` is a model symbol (\"0x...\"), as catalog models or find lists it, or `like` names a static prop");
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    ui::EditorController& c = ctx.shell;
    std::unordered_set<u64> level_models;
    for (const model::Actor& a : c.document().actors) {
        for (const model::ComponentInstance& row : a.components) {
            if (row.system == statics) level_models.insert(static_model_of(row));
        }
    }
    struct Swap {
        ActorId  actor;
        Symbol64 instance;
    };
    std::vector<Swap> swaps;
    for (ActorId id : live.value()) {
        const model::Actor* actor = model::find_actor(c.document(), id);
        const auto row = actor ? std::ranges::find_if(actor->components, [&](const model::ComponentInstance& r) { return r.system == statics; })
                               : std::vector<model::ComponentInstance>::const_iterator{};
        if (actor == nullptr || row == actor->components.end()) {
            return failed("E_NOT_STATIC", "model.swap: " + (actor ? handle_of(*actor) : std::string("a target")) + " is not a static prop (no Static model card); set its `model` field with set_fields, which takes what its Model card's picker lists");
        }
        const u64 own = static_model_of(*row);
        bool offered = level_models.contains(*next);
        if (!offered) {
            for (const importers::CatalogModel* m : c.other_level_models(own)) offered = offered || m->model == *next;
        }
        if (!offered) {
            return failed("E_MODEL_UNKNOWN", "model.swap: " + foundation::id_name(*next, IdKind::Model) + " is neither a static model of this level nor one the Change model picker offers for " +
                                                 handle_of(*actor));
        }
        if (own != *next) swaps.push_back({id, row->instance_name});
    }
    OpResult result;
    Status status;
    for (const Swap& s : swaps) {
        const Status one = c.swap_static_model(s.actor, s.instance, *next, "Change model");
        for (const Diagnostic& d : one.diagnostics()) status.add(d);
        if (!one.ok()) return settle(status, {});
        result.changed.push_back(handle_of(*model::find_actor(c.document(), s.actor)));
    }
    result.resolved = static_cast<u32>(live.value().size());
    return settle(status, std::move(result));
}

// The Hierarchy's rename (a project display label; the nodeid never changes) and the light panel's rename.
// FWR-108's must-fail arm (ux2c3-rename-own-numbering): the handle's number read as the light's document id, the
// numbering rename kept for itself before it resolved through the one table.
static std::optional<LightId> renamed_light(const model::Document& doc, std::string_view handle) {
    if (!perf::mutant("ux2c3-rename-own-numbering")) return light_of_handle(handle);
    for (const model::SceneLight& light : doc.lights)
        if (handle.substr(2) == std::to_string(static_cast<u32>(light.id))) return light.id;
    return std::nullopt;
}

Result<OpResult> run_rename(OpContext& ctx, const Json& args) {
    if (!args["name"].is_string()) return failed("E_ARGS", "rename: `name` is the new label (\"\" restores an object's generated name)");
    const std::string& name = args["name"].as_string();
    ui::EditorController& c = ctx.shell;
    OpResult result;
    if (args["id"].is_string() && handle_kind(args["id"].as_string()) == HandleKind::Light) {
        const std::string&           want   = args["id"].as_string();
        const std::optional<LightId> wanted = renamed_light(c.document(), want);
        for (const model::SceneLight& light : c.document().lights) {
            if (light.id != wanted) continue;
            if (name.empty()) return failed("E_ARGS", "rename: a light needs a name");
            result.changed.push_back(want);
            return settle(c.rename_light(light.id, name), std::move(result));
        }
        return failed("E_TARGET_UNKNOWN", "rename: no light \"" + want + "\" in the open level");
    }
    Result<std::vector<std::string>> targets = resolve_targets(ctx, args["id"], 1);
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (live.value().size() != 1) return failed("E_ARGS", "rename: `id` names exactly one object or light");
    result.changed.assign(targets.value().begin(), targets.value().end());
    return settle(c.rename_actor(live.value().front(), name), std::move(result));
}

// The Level & Rules settings that are plain values: the setters the panel calls, refused as the panel refuses.
constexpr std::string_view kParentLevels[] = {"r14_glb_global_mp", "mpl_combat_war_room"};   // the panel's kParents

// A map may only carry the options Play accepts from any map file, so the assistant sets no others. What the user typed
// into the map's options may stay in the text.
Status launch_arguments_refusal(const std::string& text, const std::string& now) {
    Result<std::vector<std::string>> next = dist::parse_launch_arguments(text);
    if (!next.has_value()) return Status(std::vector<Diagnostic>{refusal("E_FIELD_RANGE", next.diagnostics().front().message)});
    const Result<std::vector<std::string>> held = dist::parse_launch_arguments(now);
    for (const std::string& option : dist::take_out_unsafe_map_options(next.value())) {
        if (held.has_value() && std::ranges::find(held.value(), option) != held.value().end()) continue;
        return Status(std::vector<Diagnostic>{refusal("E_FIELD_RANGE", "launch_arguments: a map can only bring -noovr, -windowed and -capturevp2, not \"" + option +
                                                                           "\"; ask the user to type it into Extra start options in Settings")});
    }
    return {};
}

class LevelAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "level"; }
    std::string_view summary() const override {
        return "The open level's settings (id \"level\"): map name, parent level, game mode, backdrop, environment light, start options, engine limits.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        std::vector<std::string> modes{""};
        for (const model::gameplay::Preset& p : model::gameplay::presets()) modes.emplace_back(p.key);
        auto make = [](std::string label, FieldType type, bool editable, std::string why = {}) {
            FieldDescriptor d;
            d.label = std::move(label), d.type = type, d.editable = editable, d.why_readonly = std::move(why);
            return d;
        };
        auto choice = [&](std::string label, std::vector<std::string> items) {
            FieldDescriptor d = make(std::move(label), FieldType::Enum, true);
            d.items = std::move(items);
            return d;
        };
        auto limit = [&](std::string label, double ceiling) {
            FieldDescriptor d = make(std::move(label), FieldType::Number, true);
            d.range = std::pair<double, double>{0, ceiling};
            return d;
        };
        return {make("level_name", FieldType::Text, false, "the level's identity; a new project picks it"),
                make("map_name", FieldType::Text, true),
                choice("parent_level", {std::string(kParentLevels[0]), std::string(kParentLevels[1])}),
                choice("game_mode", std::move(modes)),
                make("gametype", FieldType::Text, false, "mode.basics {variant} sets the gametype Play starts"),
                make("backdrop", FieldType::Text, true),
                make("environment_light", FieldType::Bool, true),
                make("launch_arguments", FieldType::Text, true),
                limit("thread_scratch_mb", kfclvl::kCeilingThreadScratchMb),
                limit("physics_stack_mb", kfclvl::kCeilingPhysicsZoneStackMb),
                limit("stack_max_allocs", kfclvl::kCeilingStackMaxAllocs)};
    }
    std::vector<std::string_view> written_labels() const override {
        return {"map_name", "parent_level", "game_mode", "backdrop", "environment_light", "launch_arguments", "thread_scratch_mb", "physics_stack_mb", "stack_max_allocs"};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.shell->session().is_open()) return;
        Entity e;
        e.id = "level";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope& scope, const Entity&, const FieldDescriptor& d) const override {
        if (scope.shell == nullptr) return {};
        const ui::EditorController& c = *scope.shell;
        const ui::EditorSession&    s = c.session();
        const kfclvl::EngineLimits  limits = s.engine_limits();
        const auto v = [](Json j) { return FieldRead{std::move(j), {}, {}}; };
        if (d.label == "level_name") return v(Json(s.settings().level_name));
        if (d.label == "map_name") return v(Json(s.map_name()));
        if (d.label == "parent_level") return v(Json(s.settings().parent_level_name.value_or("")));
        if (d.label == "game_mode") return v(Json(s.rules_preset()));
        if (d.label == "gametype") return v(Json(s.gametype()));
        if (d.label == "backdrop") return v(Json(c.backdrop_is_none() ? std::string("none") : c.document().backdrop_source.level.empty() ? std::string("own") : c.document().backdrop_source.level));
        if (d.label == "environment_light") return v(Json(s.environment_light().intensity != 0));
        if (d.label == "launch_arguments") return v(Json(s.settings().play_launch_args.value_or("")));
        if (d.label == "thread_scratch_mb") return v(Json(static_cast<u64>(limits.thread_scratch_mb)));
        if (d.label == "physics_stack_mb") return v(Json(static_cast<u64>(limits.physics_zone_stack_mb)));
        if (d.label == "stack_max_allocs") return v(Json(static_cast<u64>(limits.stack_max_allocs)));
        return {};
    }
    Status write(OpContext& ctx, const Entity&, const Json& fields) const override {
        ui::EditorController& c = ctx.shell;
        ui::EditorSession&    s = c.session();
        const std::vector<FieldDescriptor> descriptors = kind_fields();
        const auto refuse = [](std::string code, std::string message) { return Status(std::vector<Diagnostic>{refusal(std::move(code), "level: " + std::move(message))}); };
        if (!fields.is_object() || fields.size() == 0) return refuse("E_ARGS", "`fields` is {field: value}; describe {kind:\"level\"} lists them");
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {   // every value checked before the first write
            const std::string& label = fields.keys()[i];
            const Json&        v = fields.items()[i];
            const auto d = std::ranges::find_if(descriptors, [&](const FieldDescriptor& f) { return f.label == label; });
            if (d == descriptors.end()) return refuse("E_FIELD_UNKNOWN", "no field \"" + label + "\"; describe {kind:\"level\"} lists them");
            if (!d->editable) return refuse("E_FIELD_READONLY", label + ": " + d->why_readonly);
            if (d->type == FieldType::Bool ? !v.is_bool() : d->type == FieldType::Number ? !v.is_number() : !v.is_string()) {
                return refuse("E_FIELD_TYPE", label + " takes a " + std::string(field_type_name(d->type)));
            }
            if (d->range && (v.as_number() < d->range->first || v.as_number() > d->range->second || v.as_number() != std::floor(v.as_number()))) {
                return refuse("E_FIELD_RANGE", label + " is a whole number from 0 to " + std::to_string(static_cast<u64>(d->range->second)));
            }
            if (d->type == FieldType::Enum && std::ranges::find(d->items, v.as_string()) == d->items.end()) return refuse("E_FIELD_ENUM", label + " is not one of its choices");
            if (label == "map_name" && !v.as_string().empty() && !kfclvl::is_valid_map_name(v.as_string())) {
                return refuse("E_FIELD_RANGE", "a map name uses lower-case letters, digits and _ only, starts with a letter, and is at most " +
                                                   std::to_string(kfclvl::kMaxMapNameLength) + " characters long");
            }
            if (label == "launch_arguments") {
                if (Status bad = launch_arguments_refusal(v.as_string(), s.settings().play_launch_args.value_or("")); !bad.ok()) return bad;
            }
            if (label == "parent_level" && s.settings().host_level_name) return refuse("E_FIELD_READONLY", "a hosted level loads inside its host, not under a parent");
            if (label == "backdrop" && v.as_string() != "own" && v.as_string() != "none") {
                const std::vector<ui::EditorController::BackdropDonor> donors = c.backdrop_donors();
                if (std::ranges::none_of(donors, [&](const auto& donor) { return donor.level == v.as_string(); })) {
                    return refuse("E_FIELD_ENUM", "backdrop is own, none or a level with a backdrop of its own (" + std::to_string(donors.size()) + " donors)");
                }
            }
        }
        Status status;
        const auto add = [&status](const Status& one) {
            for (const Diagnostic& d : one.diagnostics()) status.add(d);
            return one.ok();
        };
        kfclvl::EngineLimits limits = s.engine_limits();
        bool limits_changed = false;
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        v = fields.items()[i];
            if (label == "map_name") {
                if (!add(ui::gamemode::rename_map(c, v.as_string()))) return status;
            } else if (label == "parent_level") {
                c.set_parent_level(v.as_string());
            } else if (label == "game_mode") {   // the panel also gives a level with no parent the preset's parent
                c.set_level_mode(v.as_string());
                const std::optional<model::gameplay::Mode> mode = model::gameplay::mode_from_key(v.as_string());
                if (mode && !s.settings().parent_level_name) c.set_parent_level(model::gameplay::preset_of(*mode).parent);
            } else if (label == "backdrop") {   // the panel's three kinds of choice, called as the panel calls them
                const std::string& to = v.as_string();
                if (!add(to == "none" ? c.set_backdrop_none(true) : to == "own" ? c.set_backdrop_none(false) : c.set_backdrop_source(to))) return status;
            } else if (label == "launch_arguments") {
                if (!ctx.dry_run) s.set_play_launch_args(v.as_string().empty() ? std::nullopt : std::optional(v.as_string()));   // no undo entry to roll back
            } else if (label == "environment_light") {
                s.set_environment_light(v.as_bool() ? s.law_environment_light() : model::SkySettings{});
            } else {
                const u32 n = static_cast<u32>(v.as_number());
                (label == "thread_scratch_mb" ? limits.thread_scratch_mb : label == "physics_stack_mb" ? limits.physics_zone_stack_mb : limits.stack_max_allocs) = n;
                limits_changed = true;
            }
        }
        if (limits_changed) s.set_engine_limits(limits);
        return status;
    }
};

// Every GUI command (commands.hpp's Command table) and where the assistant reaches it. A command added to the
// menus without a row here fails agent_parity_tests, so a GUI feature cannot silently skip the assistant.
// "op:" an ec_edit op, "read:" an ec_read kind, "kind:" a registry kind, "job:" an ec_job kind, "view:" editor-only
// state, "gap:" a known gap ranked in our notes.
constexpr std::pair<std::string_view, std::string_view> kGuiParity[] = {
    {"NewFromTemplate", "view:the user creates projects; the assistant edits the open one"},
    {"OpenProject", "view:the user opens projects"},
    {"Save", "view:the user saves; every agent batch is in the undo history"},
    {"SaveAs", "view:the user saves"},
    {"Export", "job:export"},
    {"Play", "job:play"},
    {"Exit", "view:quits the editor"},
    {"Undo", "op:undo"},
    {"Redo", "op:redo"},
    {"Cut", "op:delete"},
    {"Copy", "op:create"},
    {"Paste", "op:create"},
    {"Duplicate", "op:create"},
    {"Delete", "op:delete"},
    {"SelectAll", "op:select"},
    {"Deselect", "op:select"},
    {"FrameSelection", "view:ec_render frames its own camera"},
    {"ShowVolumes", "view:viewport overlay"},
    {"ResetLayout", "view:window layout"},
    {"SelectTool", "view:a mouse tool; op:select selects"},
    {"MoveTool", "op:transform"},
    {"RotateTool", "op:transform"},
    {"ScaleTool", "op:transform"},
    {"Shortcuts", "view:help window"},
    {"Setup", "view:first-run setup"},
    {"About", "view:help window"},
    {"UserGuide", "read:docs"},
    {"AddSpawnBlue", "op:create"},
    {"AddSpawnOrange", "op:create"},
    {"AddSpawnSpectator", "op:create"},
    {"AddSpawnSocial", "op:create"},
    {"AddTriggerVolume", "op:create"},
    {"AddTeleport", "op:create"},
    {"BakeLighting", "job:bake_final"},
    {"BakeLightingPreview", "job:bake_preview"},
    {"FitReflectionProbes", "job:probe_fit"},
    {"ShowStaleLighting", "kind:viewport"},
    {"CycleVisibility", "view:viewport visibility mode"},
    {"OpenCommandSearch", "view:command search"},
    {"OpenAdd", "view:add popover"},
    {"ModeBuild", "view:workspace mode"},
    {"ModeLight", "view:workspace mode"},
    {"ModeScript", "view:workspace mode"},
    {"ModeScreens", "view:workspace mode"},
    {"ModeGamemode", "view:workspace mode"},
    {"ModePublish", "view:workspace mode"},
    {"OpenPreferences", "view:preferences"},
    {"FindReplace", "op:find.replace"},
    {"PlacementOptions", "op:snap.options"},
    {"FaceMode", "view:face mode"},
    {"PreviewBakedOnly", "view:editor view setting"},
    {"SaveAsTemplate", "view:the user creates projects"},
    {"CopyDiagnostics", "view:help window"},
    {"SaveVersion", "op:version.save"},
    {"Versions", "view:versions window"},
    {"SolveLighting", "job:lighting_fit"},
    {"StopLightingSolve", "job:lighting_fit op=cancel"},
    {"ViewTop", "op:camera.view"},
    {"ViewFront", "op:camera.view"},
    {"ViewSide", "op:camera.view"},
    {"ViewPerspective", "op:camera.view"},
    {"HideSelection", "op:view.hide"},
    {"IsolateSelection", "op:view.isolate"},
    {"ShowAll", "op:view.show_all"},
    {"LockSelection", "op:view.lock"},
    {"SelectSimilar", "op:select.similar"},
};

// The panel actions AIP_E's matrix ranked as gaps, each with the agent path that closed it, or `gap:` while open.
constexpr std::pair<std::string_view, std::string_view> kPanelParity[] = {
    {"Level: map name / parent / game mode / backdrop / limits", "op:level.set"},
    {"Level: rules files", "op:rules.set"},
    {"File Editor: edit / revert a JSON file", "op:file.set"},
    {"Inspector: remove component", "op:remove_component"},
    {"Inspector: change model", "op:model.swap"},
    {"Make it move: slide, rotate, door, platform or allow scripts to move it", "op:prefab.apply"},
    {"Hierarchy: rename", "op:rename"},
    {"Assets: reimport", "job:model_reimport"},
    {"Assets: remove unused", "op:model.remove_unused"},
    {"Volumetric: add", "op:volumetric.add"},
    {"Volumetric: duplicate", "op:volumetric.duplicate"},
    {"Volumetric: delete", "op:volumetric.delete"},
    {"Light: use / attach", "op:light.set"},
    {"Reflection probes: fit", "job:probe_fit"},
    {"Reflection probes: add here", "op:probe.add"},
    {"Reflection probes: move", "op:probe.move"},
    {"Reflection probes: extent", "op:probe.extent"},
    {"Reflection probes: delete", "op:probe.delete"},
    {"Reflection probes: remove all", "op:probe.reset"},
    {"Reflection probes: rows", "kind:probe"},
    {"Inspector: physics knobs / reset / grabbable", "op:physics.set"},
    {"Inspector: collision preset / custom / surface / shape", "op:collision.set"},
    {"Inspector: Make grabbable / Make not grabbable (level surfaces)", "op:surface.grab"},
    {"Level: remove inherited sound emitters / ambient sounds", "op:sound.remove_inherited"},
    {"Level: remove sound volumes", "op:sound.remove_volumes"},
    {"Inspector: keep original bake", "op:bake.keep"},
    {"Backdrop: delete pieces", "op:backdrop.delete"},
    {"Backdrop: restore deleted", "op:backdrop.restore"},
    {"Backdrop: piece material", "op:backdrop.material"},
    {"Material: convert to standard", "op:material.convert"},
    {"Material: swap prop material", "op:material.swap_slot"},
    {"Level: host / loads inside / replaces", "op:level.host"},
    {"Track: insert point", "op:track.insert"},
    {"Track: delete point", "op:track.delete"},
    {"Track: reorder point", "op:track.move"},
    {"Scripts: stock script off / on", "op:stock_script.set"},
    {"Stock graph: rewire / bypass / disable / delete", "op:stock_graph.set"},
    {"Face tool: split off / delete faces", "op:face.split"},
    {"Collision overlay: add smoothing box / panel", "op:smoothing.add"},
    {"Collision overlay: move / resize smoothing", "op:smoothing.box"},
    {"Collision overlay: smoothing filter", "op:smoothing.filter"},
    {"Collision overlay: delete smoothing", "op:smoothing.delete"},
    {"Visibility: add zone (around the selection or in front of the camera)", "op:zone.add"},
    {"Visibility: add area as zone and tie", "op:zone.add"},
    {"Visibility: delete zone", "op:zone.delete"},
    {"Visibility: zone name / mode / box handles / sees", "kind:vis_zone"},
    {"Visibility: zone list and what a zone sees", "read:visibility"},
    {"Inspector: visibility Auto / Always visible / Tied to zones", "kind:actor"},
    {"Issues: visibility finding fixes", "op:validate.fix"},
    {"Visibility checks", "job:vis_check"},
    {"Visibility: preview off / ghost / hide, from the camera or as the game sees it from a zone", "op:zone.preview"},
    {"Viewport: visibility preview chip (zone, N of M drawn)", "read:visibility_from"},
    {"Inspector: Customization card: chassis / bracer / booster models, priority, load time", "kind:customization"},
    {"Inspector: cosmetic display: Shows in <slot> pickers", "kind:customization"},
    {"Inspector: cosmetic display and body rows (read only)", "kind:body_row"},
    {"Level: Bodies rows (select and frame)", "read:bodies"},
    {"Level: Bodies: add combat chassis zones", "op:create"},
    {"Level: Bodies: customization cards", "kind:customization"},
    {"Level: Bodies: Skeletons (joint count, names, bind pose; read only)", "kind:skeleton"},
    {"Level: Bodies: Stat modifier starter (catalog starters lists its params)", "op:graph.from_starter"},
    {"Graph: From starter: choice dropdowns (Stat modifier stat and trigger)", "op:graph.from_starter"},
    {"Screens: element text / colour", "kind:screen_element"},
    {"Screens: reset element to stock / remove element", "op:screen.reset"},
    {"Screens: add a screen kind to the level", "op:create"},
    {"Sound zones: reverb / send level / box", "kind:sound_zone"},
    {"Sound zones: add", "op:create"},
    {"Gamemode: pick a starting point", "op:mode.create"},
    {"Gamemode: part event / element picks, use selected", "op:mode.part.set"},
    {"Gamemode: add part", "op:mode.part.add"},
    {"Gamemode: remove part", "op:mode.part.remove"},
    {"Gamemode: make scoreboard on selected screen", "op:mode.scoreboard"},
    {"Gamemode: Fix", "op:mode.fix"},
    {"Gamemode: Build / Rebuild, discarding edits", "op:mode.build"},
    {"Gamemode: remove mode logic", "op:mode.unbuild"},
    {"Gamemode: Reset to Stock", "op:mode.reset"},
    {"Viewport: click to pick what is drawn under the cursor (one ray, or a grid of them)", "read:space"},
    {"Viewport: look around from a point (what the view shows)", "read:space"},
    {"Viewport: spot floor holes, duplicates and props through a surface by eye", "read:space"},
};

Result<OpResult> run_level_set(OpContext& ctx, const Json& args) {
    if (!ctx.shell.session().is_open()) return failed("E_UNAVAILABLE", "level.set: no level is open");
    Entity level;
    level.id = "level";
    OpResult result;
    result.changed.push_back("level");
    return settle(LevelAdapter{}.write(ctx, level, args["fields"]), std::move(result));
}

void add_op(std::string name, std::string signature, std::string summary, std::string example, std::function<Result<OpResult>(OpContext&, const Json&)> run) {
    OpDef op;
    op.name = std::move(name);
    op.signature = std::move(signature);
    op.summary = std::move(summary);
    op.examples = {std::move(example)};
    op.run = std::move(run);
    register_op(std::move(op));
}

const bool registered = [] {
    register_entity_adapter(std::make_unique<RulesAdapter>());
    register_entity_adapter(std::make_unique<LevelAdapter>());
    add_op("rules.set", "rules.set {file, path, value}|{file, fields}",
           "Sets values of the level's rules JSON (map_settings|arena_rules) by '|' path, range-checked as Level checks them; null puts the stock value back.",
           R"({"op":"rules.set","file":"map_settings","path":"round_time","value":300})", run_rules_set);
    add_op("level.set", "level.set {fields}",
           "Sets the open level's settings (map_name, parent_level, game_mode, backdrop, environment_light, launch_arguments, engine limits), checked as Level checks them.",
           R"({"op":"level.set","fields":{"map_name":"my_arena","game_mode":"arena"}})", run_level_set);
    add_op("model.swap", "model.swap {id|ids, model|like}", "Change model on static props: each is placed again from `model`, or the model of the static prop `like` names (its bounds, collision and lighting follow).",
           R"({"op":"model.swap","ids":"$crates","model":"0x8c3e51b2a0d4f7e1"})", run_model_swap);
    add_op("rename", "rename {id, name}", "Renames an object (its display label; the nodeid never changes) or a light (its handle from find).",
           R"({"op":"rename","id":"<light handle from find>","name":"blue_goal_glow"})", run_rename);
    return true;
}();

}  // namespace

bool g_mutant_parity_drops_duplicate = false;

bool parity_path_registered(std::string_view path) {
    const std::size_t colon = path.find(':');
    if (colon == std::string_view::npos) return false;
    const std::string_view target = path.substr(colon + 1);
    if (path.starts_with("op:")) return find_op(target) != nullptr || target == "undo" || target == "redo";
    if (path.starts_with("read:")) return find_read_kind(target.substr(0, target.find(' '))) != nullptr;
    if (path.starts_with("kind:")) return find_entity_adapter(target) != nullptr;
    if (path.starts_with("job:")) {
        const std::string_view kind = target.substr(0, target.find(' '));
        return is_job_kind(kind) || (target.ends_with(" op=cancel") && is_cancel_kind(kind));
    }
    return (path.starts_with("view:") || path.starts_with("gap:")) && !target.empty();
}

std::vector<std::string> gui_parity_gaps(std::string_view commands_source) {
    const std::size_t open = commands_source.find("enum class Command");
    const std::size_t body = commands_source.find('{', open);
    const std::size_t end = commands_source.find("Count", body);
    if (open == std::string_view::npos || body == std::string_view::npos || end == std::string_view::npos) return {"commands.hpp: no Command enum"};
    std::vector<std::string> gaps;
    const std::string_view list = commands_source.substr(body + 1, end - body - 1);
    for (std::size_t at = 0; at < list.size();) {
        const std::size_t comma = std::min(list.find(',', at), list.size());
        std::string_view name = list.substr(at, comma - at);
        at = comma + 1;
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.remove_prefix(1);
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.remove_suffix(1);
        if (name.empty()) continue;
        const auto row = std::ranges::find_if(kGuiParity, [&](const auto& r) { return r.first == name && !(g_mutant_parity_drops_duplicate && name == "Duplicate"); });
        if (row == std::end(kGuiParity)) {
            gaps.push_back(std::string(name) + ": no agent mapping");
            continue;
        }
        if (!parity_path_registered(row->second)) gaps.push_back(std::string(name) + ": maps to " + std::string(row->second) + ", which is not registered");
    }
    for (const auto& [action, path] : kPanelParity) {
        if (!parity_path_registered(path) || path.starts_with("gap:")) gaps.push_back(std::string(action) + ": maps to " + std::string(path) + ", which is not registered");
    }
    return gaps;
}

}  // namespace echo::agent
