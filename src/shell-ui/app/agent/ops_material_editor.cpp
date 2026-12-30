// MATED P6 (design 4.6, R6): the Material Editor's generic agent ops. Each calls exactly the API the window calls:
// material.describe reads the schema, UV plan, slot recipes and Quest plan; material.texture installs a recipe map
// that ec_job texture_recipe made; material.library and material.file save, list, export and import .ecmat files.
#include "material_editor_jobs.hpp"

#include <algorithm>
#include <charconv>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <utility>

#include <echo/foundation/primitives.hpp>
#include <ui/material_api.hpp>
#include <ui/material_ball.hpp>
#include <ui/material_file.hpp>
#include <ui/material_quest_plan.hpp>
#include <ui/material_recipe.hpp>
#include <ui/material_schema.hpp>
#include <ui/material_uv.hpp>

#include "../../material_sidecar.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "texture_files.hpp"

namespace echo::agent {
namespace {

namespace fs = std::filesystem;

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

template <class T, class Outcome>   // a Result or a Status
Result<T> forward(const Outcome& r) {
    return Result<T>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

// A small cache from job to op; the oldest entry goes first once it is full.
template <class Key, class T>
class Prepared {
public:
    void put(Key key, T value) {
        std::lock_guard lock(mutex_);
        std::erase_if(entries_, [&](const auto& e) { return e.first == key; });
        if (entries_.size() == kKept) entries_.pop_front();
        entries_.emplace_back(std::move(key), std::move(value));
    }
    std::optional<T> copy(const Key& key) const {
        std::lock_guard lock(mutex_);
        for (const auto& e : entries_) {
            if (e.first == key) return e.second;
        }
        return std::nullopt;
    }
    void erase(const Key& key) {
        std::lock_guard lock(mutex_);
        std::erase_if(entries_, [&](const auto& e) { return e.first == key; });
    }
private:
    static constexpr std::size_t kKept = 4;
    mutable std::mutex mutex_;
    std::deque<std::pair<Key, T>> entries_;
};

// A recipe map made for one material input; nothing is spelled, so the identity is the three values themselves.
struct MapKey {
    u64         material{};
    u64         input{};
    std::string recipe;   // the recipe's dump()
    friend bool operator==(const MapKey&, const MapKey&) = default;
};

Prepared<MapKey, importers::TextureImportResult>& prepared_maps() {
    static Prepared<MapKey, importers::TextureImportResult> store;
    return store;
}
Prepared<std::string, ui::PreparedEcmat>& prepared_imports() {
    static Prepared<std::string, ui::PreparedEcmat> store;
    return store;
}

KeyText material_handle(u64 key) { return KeyText("mat:", HexKey(key), IdKind::Material); }

std::optional<u64> parse_hex(std::string_view text) {
    u64 value{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

std::optional<u64> material_key(std::string_view text) { return text.starts_with("mat:") ? parse_hex(text.substr(4)) : std::nullopt; }
// A handle an earlier op bound: "mat:" and one key, or the same as text.
std::optional<u64> bound_material_key(const KeyText& handle) {
    if (const std::optional<std::string_view> text = handle.text_form()) return material_key(*text);
    if (handle.key_count() == 1 && handle == material_handle(handle.key_value(0))) return handle.key_value(0);
    return std::nullopt;
}

struct Target {
    u64        key{};
    ResourceId id{};
};

// "mat:<hex>" of a project material, or a $ref an earlier material.create in this batch bound.
Result<Target> project_material(const ui::EditorController& c, const Handles* handles, const Json& v, std::string_view op) {
    if (!v.is_string()) return refuse<Target>("E_ARGS", std::string(op) + ": ref is a material id (mat:<hex>)");
    const std::string text = v.as_string();
    std::optional<u64> key;
    if (text.starts_with("$") && handles != nullptr) {
        const auto bound = handles->bound.find(text.substr(1));
        if (bound == handles->bound.end() || bound->second.added.empty())
            return refuse<Target>("E_REF_UNBOUND", text + " is not bound by an earlier op's `as`");
        key = bound_material_key(bound->second.added.front());
    } else {
        key = material_key(text);
    }
    if (!key) return refuse<Target>("E_ARGS", std::string(op) + ": '" + text + "' is not a material id (mat:<hex>)");
    for (const ui::MaterialSummary& m : ui::project_materials(c)) {
        if (m.key == *key) return Target{m.key, m.id};
    }
    return refuse<Target>("MAT.CUSTOM.UNKNOWN", std::string(op) + ": " + text + " is not a project material; material.create makes one");
}

Status user_lets_read(const std::string& what, std::span<const fs::path> files) {
    std::string question = files.size() == 1 ? "Let the assistant read this file for a material?" : "Let the assistant read these files for a material?";
    for (const fs::path& file : files) question += "\n" + path_utf8(file);
    return user_says_yes(what, question, files, false);
}

Result<std::vector<fs::path>> recipe_files(const Json& recipe) {
    std::vector<fs::path> files;
    for (const Json& layer : recipe["layers"].items()) {
        for (const char* source : {"colour", "mask"}) {
            const Json* file = layer[source].find("file");
            if (file == nullptr) continue;
            Result<fs::path> local = checked_local_path(file->as_string(), "file");
            if (!local.ok()) return forward<std::vector<fs::path>>(local);
            files.push_back(std::move(local.value()));
        }
    }
    return files;
}

// Image layers may name a file; it is stored in the project's sources and replaced by its sha, as the window does.
Result<Json> resolve_files(ui::EditorController* c, const Json& recipe) {
    if (!recipe.is_object()) return refuse<Json>("MAT.RECIPE.ARGS", "recipe: an object with target and layers");
    Json out = Json::object();
    for (const std::string& key : recipe.keys()) {
        if (key != "layers") out.set(key, recipe[key]);
    }
    Json layers = Json::array();
    const auto source = [&](const Json& s) -> Result<Json> {
        if (!s.is_object() || s.find("file") == nullptr) return s;
        if (c == nullptr) return refuse<Json>("MAT.RECIPE.ARGS", "recipe: a file source is resolved on the main thread");
        const Result<fs::path> file = checked_local_path(s["file"].as_string(), "file");
        if (!file.ok()) return forward<Json>(file);
        Result<std::string> sha = ui::add_recipe_source(*c, file.value());
        if (!sha.ok()) return forward<Json>(sha);
        Json copy = Json::object();
        for (const std::string& key : s.keys()) {
            if (key != "file") copy.set(key, s[key]);
        }
        copy.set("image", sha.value());
        return copy;
    };
    for (const Json& layer : recipe["layers"].items()) {
        Json copy = Json::object();
        for (const std::string& key : layer.keys()) {
            if (key != "colour" && key != "mask") {
                copy.set(key, layer[key]);
                continue;
            }
            Result<Json> resolved = source(layer[key]);
            if (!resolved.ok()) return resolved;
            copy.set(key, std::move(resolved.value()));
        }
        layers.push(std::move(copy));
    }
    out.set("layers", std::move(layers));
    return out;
}

Result<Symbol64> input_of(const Json& v, std::string_view op) {
    const std::optional<ui::SocketId> input = v.is_string() ? ui::parse_socket_id(v.as_string()) : std::nullopt;
    if (!input || input->kind != ui::SocketKeyKind::Tex) return refuse<Symbol64>("E_ARGS", std::string(op) + ": input is the map's input in hex (tex:<hex> from material.describe)");
    return Symbol64{input->value};
}

MapKey map_key(u64 material, Symbol64 input, const Json& recipe) { return {material, static_cast<u64>(input), recipe.dump()}; }

std::string file_key(const fs::path& path) { return path_utf8(fs::weakly_canonical(path)); }

const char* kind_name(ui::ControlKind k) {
    constexpr std::array<const char*, 8> kNames{"colour", "hdr_colour", "slider", "angle", "switch", "map", "uv_set", "info"};
    return kNames[static_cast<std::size_t>(k)];
}

Json uv_json(const ui::UvTransform& t) {
    Json o = Json::object();
    o.set("tile_u", static_cast<double>(t.tile_u));
    o.set("tile_v", static_cast<double>(t.tile_v));
    o.set("offset_u", static_cast<double>(t.offset_u));
    o.set("offset_v", static_cast<double>(t.offset_v));
    o.set("rotation", static_cast<double>(t.rotation_deg));
    o.set("scroll", static_cast<double>(t.scroll));
    return o;
}

Result<OpResult> run_describe(OpContext& ctx, const Json& args) {
    const Result<Target> target = project_material(ctx.shell, &ctx.handles, args["ref"], "material.describe");
    if (!target.ok()) return failed_from(target);
    const Result<ui::MaterialGraph> graph = ui::material_graph(ctx.shell, target.value().id);
    if (!graph.ok()) return failed_from(graph);
    const ui::MaterialGraph& g = graph.value();
    const ui::MaterialSchema schema = ui::material_schema(g);
    const ui::QuestMaterialPlan quest = ui::quest_material_plan(ctx.shell, target.value().id);
    Json controls = Json::array();
    Json recipes = Json::object();
    const codecs::MaterialRef ref{target.value().key, target.value().id};
    for (const ui::Control& control : schema.controls) {
        Json row = Json::object();
        const ui::Socket* s = control.socket < g.sockets.size() ? &g.sockets[control.socket] : nullptr;
        row.set("id", s != nullptr ? ui::saved_text(s->id) : std::string());
        row.set("label", control.label);
        row.set("section", static_cast<u64>(control.section));
        row.set("kind", kind_name(control.kind));
        if (s != nullptr && s->kind != ui::SocketKind::Texture) {
            Json value = Json::array();
            for (u8 k = 0; k < std::max<u8>(s->count, 1); ++k) value.push(static_cast<double>(s->value[k]));
            row.set("value", std::move(value));
        }
        if (s != nullptr && s->bound) row.set("map", ui::map_text(s->bound));
        row.set("min", static_cast<double>(control.min));
        row.set("max", static_cast<double>(control.max));
        row.set("enabled", control.enabled);
        if (!control.why.empty()) row.set("why", control.why);
        if (!control.help.empty()) row.set("help", control.help);
        if (s != nullptr) {
            if (const ui::QuestLoss* loss = ui::quest_loss_of(quest, s->id)) row.set("quest", loss->sentence);
            if (control.kind == ui::ControlKind::Map) {
                if (const std::optional<u64> input = ui::key_value(s->id, ui::SocketKeyKind::Tex)) {
                    if (const std::optional<importers::TextureRecipe> recipe = ui::slot_recipe(ctx.shell, ref, Symbol64{*input})) {
                        if (Result<std::string> text = importers::recipe_to_json(*recipe); text.ok()) {
                            recipes.set(ui::saved_text(s->id), Json::parse(text.value()).value_or(Json::object()));
                        }
                    }
                }
            }
        }
        controls.push(std::move(row));
    }
    Json sections = Json::array();
    for (const ui::Section& section : schema.sections) {
        Json row = Json::object();
        row.set("label", section.label);
        row.set("drawable", section.drawable);
        if (!section.why.empty()) row.set("why", section.why);
        Json ids = Json::array();
        for (const std::size_t i : section.controls) ids.push(static_cast<u64>(i));
        row.set("controls", std::move(ids));
        sections.push(std::move(row));
    }
    const ui::UvPlan plan = ui::material_uv_plan(ctx.shell, target.value().id);
    const ui::MaterialUv uv = ui::material_uv(ctx.shell, target.value().id);
    Json tiling = Json::object();
    tiling.set("channel", plan.channel == ui::UvChannel::Shader ? "shader" : plan.channel == ui::UvChannel::Mesh ? "mesh" : "none");
    tiling.set("rotation", plan.rotation);
    tiling.set("scroll", plan.scroll);
    if (!plan.why.empty()) tiling.set("why", plan.why);
    tiling.set("linked", uv_json(uv.linked));
    Json groups = Json::array();
    for (const ui::UvGroupValue& group : uv.groups) {
        Json row = uv_json(group.value);
        row.set("group", group.prefix);
        row.set("label", group.label);
        row.set("overridden", group.overridden);
        row.set("previewed", group.previewed);
        groups.push(std::move(row));
    }
    tiling.set("groups", std::move(groups));
    Json quest_json = Json::object();
    constexpr std::array<const char*, 5> kOutcomes{"same", "stand_in", "basic_stand_in", "not_available", "unknown"};
    quest_json.set("outcome", kOutcomes[static_cast<std::size_t>(quest.outcome)]);
    if (!quest.stand_in_label.empty()) quest_json.set("stand_in", quest.stand_in_label);
    quest_json.set("summary", quest.summary.empty() ? quest.why : quest.summary);
    Json losses = Json::array();
    for (const ui::QuestLoss& loss : quest.losses) {
        Json row = Json::object();
        row.set("id", ui::saved_text(loss.socket_id));
        row.set("sentence", loss.sentence);
        losses.push(std::move(row));
    }
    quest_json.set("losses", std::move(losses));
    Json out = Json::object();
    const ui::BothSides sides = ui::both_sides_of(ctx.shell, target.value().id);
    Json both_sides = Json::object();
    both_sides.set("on", sides.on);
    both_sides.set("available", sides.available);
    both_sides.set("fronts", static_cast<u64>(sides.fronts));
    both_sides.set("backs", static_cast<u64>(sides.backs));
    if (!sides.why.empty()) both_sides.set("why", sides.why);
    const ui::BallLook look = ui::preview_look();
    out.set("ref", id_json(material_handle(target.value().key)));
    out.set("name", g.summary.label);
    out.set("both_sides", std::move(both_sides));
    out.set("preview_shape", std::string(ui::kBallShapeKeys[static_cast<std::size_t>(look.shape)]));
    out.set("preview_light", std::string(ui::kBallLightKeys[static_cast<std::size_t>(look.light)]));
    out.set("sections", std::move(sections));
    out.set("controls", std::move(controls));
    out.set("uv", std::move(tiling));
    out.set("recipes", std::move(recipes));
    out.set("quest", std::move(quest_json));
    OpResult result;
    result.value_json = out.dump();
    return result;
}

// The Material panel's Both sides checkbox, through the same ui::set_both_sides: one undo entry.
Result<OpResult> run_both_sides(OpContext& ctx, const Json& args) {
    const Result<Target> target = project_material(ctx.shell, &ctx.handles, args["ref"], "material.both_sides");
    if (!target.ok()) return failed_from(target);
    const Json& on = args["on"];
    if (!on.is_bool()) return refuse<OpResult>("E_ARGS", "material.both_sides: on is true or false");
    return settle(ui::set_both_sides(ctx.shell, target.value().id, on.as_bool()), OpResult{});
}

// The Material panel's Shape and Light combos. With neither, it reads the choice.
Result<OpResult> run_preview(OpContext&, const Json& args) {
    ui::BallLook next = ui::preview_look();
    if (const Json& shape = args["shape"]; !shape.is_null()) {
        const std::optional<ui::BallShape> named = shape.is_string() ? ui::ball_shape_named(shape.as_string()) : std::nullopt;
        if (!named) return refuse<OpResult>("E_ARGS", "material.preview: shape is sphere, cube or plane");
        next.shape = *named;
    }
    if (const Json& light = args["light"]; !light.is_null()) {
        const std::optional<ui::BallLight> named = light.is_string() ? ui::ball_light_named(light.as_string()) : std::nullopt;
        if (!named) return refuse<OpResult>("E_ARGS", "material.preview: light is level or neutral");
        next.light = *named;
    }
    ui::preview_look() = next;
    Json out = Json::object();
    out.set("shape", std::string(ui::kBallShapeKeys[static_cast<std::size_t>(next.shape)]));
    out.set("light", std::string(ui::kBallLightKeys[static_cast<std::size_t>(next.light)]));
    OpResult result;
    result.value_json = out.dump();
    return result;
}

Result<OpResult> run_texture(OpContext& ctx, const Json& args) {
    const Result<Target> target = project_material(ctx.shell, &ctx.handles, args["ref"], "material.texture");
    if (!target.ok()) return failed_from(target);
    const Result<Symbol64> input = input_of(args["input"], "material.texture");
    if (!input.ok()) return failed_from(input);
    const Result<Json> recipe_json = resolve_files(&ctx.shell, args["recipe"]);
    if (!recipe_json.ok()) return failed_from(recipe_json);
    const MapKey key = map_key(target.value().key, input.value(), recipe_json.value());
    std::optional<importers::TextureImportResult> encoded = prepared_maps().copy(key);
    if (!encoded) {
        return failed("E_NOT_PREPARED", "material.texture: run ec_job kind texture_recipe {ref, input, recipe} with the same three first; "
                                        "it makes the map off the frame");
    }
    Result<importers::TextureRecipe> recipe = importers::recipe_from_json(recipe_json.value().dump());
    if (!recipe.ok()) return failed_from(recipe);
    const codecs::EditScope scope = args["scope"].as_string() == "selected" ? codecs::EditScope::OnlySelected : codecs::EditScope::Everywhere;
    const Status status = ui::install_recipe_texture(ctx.shell, codecs::MaterialRef{target.value().key, target.value().id}, scope,
                                                     input.value(), recipe.value(), std::move(*encoded));
    if (status.ok() && !ctx.dry_run) prepared_maps().erase(key);
    OpResult result;
    result.changed.push_back(material_handle(target.value().key));
    return settle(status, std::move(result));
}

Result<OpResult> apply_import(OpContext& ctx, const fs::path& file, std::string_view op, std::string_view call, std::string name) {
    const std::string key = file_key(file);
    std::optional<ui::PreparedEcmat> prepared = prepared_imports().copy(key);
    if (!prepared) {
        return failed("E_NOT_PREPARED", std::string(op) + ": run ec_job kind material_import {path: \"" + path_utf8(file) + "\"} first (" +
                                            std::string(call) + "); it reads and checks the file off the frame");
    }
    Result<ResourceId> made = ui::apply_ecmat_import(ctx.shell, std::move(*prepared), name);
    if (!made.ok()) return failed_from(made);
    if (!ctx.dry_run) prepared_imports().erase(key);
    OpResult result;
    for (const ui::MaterialSummary& m : ui::project_materials(ctx.shell)) {
        if (m.id == made.value()) result.added.push_back(material_handle(m.key));
    }
    return result;
}

Result<OpResult> run_file(OpContext& ctx, const Json& args) {
    const std::string action = args["action"].as_string();
    if (action == "import") {
        if (!args["path"].is_string()) return failed("E_ARGS", "material.file import: path is the .ecmat file");
        const Result<fs::path> source = checked_local_path(args["path"].as_string(), "path");
        if (!source.ok()) return failed_from(source);
        return apply_import(ctx, source.value(), "material.file import",
                            "ec_job kind material_import", args["name"].is_string() ? args["name"].as_string() : std::string());
    }
    if (action != "export") return failed("E_ARGS", "material.file: action is export or import");
    const Result<Target> target = project_material(ctx.shell, &ctx.handles, args["ref"], "material.file export");
    if (!target.ok()) return failed_from(target);
    Result<fs::path> file = checked_output_file(args["path"].as_string(), ".ecmat", args["replace"].as_bool(false));
    if (!file.ok()) return failed_from(file);
    Result<ui::EcmatPackage> package = ui::package_material(ctx.shell, target.value().id, {});
    if (!package.ok()) return failed_from(package);
    Result<std::vector<u8>> bytes = ui::write_ecmat(package.value());
    if (!bytes.ok()) return failed_from(bytes);
    OpResult result;
    if (const Status may = user_lets_overwrite(ctx, "material.file", file.value()); !may.ok()) return settle(may, OpResult{});
    if (!ctx.dry_run) {
        std::ofstream out(file.value(), std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.value().data()), static_cast<std::streamsize>(bytes.value().size()));
        if (!out) return failed("E_IO", "material.file export: could not write " + path_utf8(file.value()));
    }
    Json value = Json::object();
    value.set("path", path_utf8(file.value()));
    value.set("bytes", static_cast<u64>(bytes.value().size()));
    result.value_json = value.dump();
    return result;
}

Result<OpResult> run_library(OpContext& ctx, const Json& args) {
    const std::string action = args["action"].as_string();
    const ui::LibraryScope scope = args["scope"].as_string() == "user" ? ui::LibraryScope::User : ui::LibraryScope::Project;
    const fs::path dir = ui::library_dir(ctx.shell, scope);
    const std::string name = args["name"].is_string() ? args["name"].as_string() : std::string();
    const fs::path named = dir / fs::path(std::u8string(name.begin(), name.end())).concat(u8".ecmat");
    const fs::path& project = ctx.shell.session().project_path();
    if (action == "list") {
        Json rows = Json::array();
        std::vector<fs::path> files;
        if (scope == ui::LibraryScope::Project) {
            files = ui::mated::library_files(project);
        } else {
            std::error_code ec;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) files.push_back(it->path());
        }
        for (const fs::path& file : files)
            if (file.extension() == ".ecmat") rows.push(path_utf8(file.stem()));
        Json value = Json::object();
        value.set("dir", path_utf8(dir));
        value.set("names", std::move(rows));
        OpResult result;
        result.value_json = value.dump();
        return result;
    }
    if (name.empty() && action != "list") return failed("MAT.LIB.NAME", "material.library " + action + ": name is the library entry's name");
    if (name.find_first_of("/\\:") != std::string::npos) return failed("MAT.LIB.NAME", "material.library: name is an entry's name, not a path");
    if (action == "save") {
        const Result<Target> target = project_material(ctx.shell, &ctx.handles, args["ref"], "material.library save");
        if (!target.ok()) return failed_from(target);
        if (ctx.dry_run) return OpResult{};
        const bool overwrite = args["overwrite"].is_bool() && args["overwrite"].as_bool();
        Result<fs::path> saved = ui::save_to_library(ctx.shell, target.value().id, scope, name, false, {});
        if (!saved.ok() && overwrite && saved.diagnostics().front().code == "MAT.LIB.EXISTS") {
            const Status may = user_lets_replace(ctx, "material.library", path_from_utf8(saved.diagnostics().front().subject),
                                                 "Replace the material \"" + name + "\" in your library?\nThe saved one is lost.");
            if (!may.ok()) return settle(may, OpResult{});
            saved = ui::save_to_library(ctx.shell, target.value().id, scope, name, true, {});
        }
        if (!saved.ok()) return failed_from(saved);
        OpResult result;
        result.value_json = "{\"path\":" + Json(path_utf8(saved.value())).dump() + "}";
        return result;
    }
    if (action == "delete") {
        if (ctx.dry_run) return OpResult{};
        if (const Status may = user_lets_replace(ctx, "material.library", named, "Delete the material \"" + name + "\" from your library?\nThis can't be undone."); !may.ok())
            return settle(may, OpResult{});
        const Status removed = ui::remove_from_library(ctx.shell, named);
        return settle(removed, OpResult{});
    }
    if (action == "load") {
        const fs::path listed = scope == ui::LibraryScope::Project ? ui::mated::find_library_file(project, named.filename()) : fs::path();
        return apply_import(ctx, listed.empty() ? named : listed, "material.library load", "ec_job kind material_import with that path", name);
    }
    return failed("E_ARGS", "material.library: action is list, save, load or delete");
}

Result<std::function<Result<Json>()>> recipe_job(const ui::EditorController& c, const Json& args) {
    using Work = std::function<Result<Json>()>;
    const Result<Target> target = project_material(c, nullptr, args["ref"], "ec_job texture_recipe");
    if (!target.ok()) return forward<Work>(target);
    const Result<Symbol64> input = input_of(args["input"], "ec_job texture_recipe");
    if (!input.ok()) return forward<Work>(input);
    const Result<std::vector<fs::path>> files = recipe_files(args["recipe"]);
    if (!files.ok()) return forward<Work>(files);
    if (!files.value().empty()) {
        if (const Status may = user_lets_read("texture_recipe", files.value()); !may.ok()) return forward<Work>(may);
    }
    // ec_job runs on the main thread, so a file source can be stored now (const_cast: the store is the sources folder).
    Result<Json> resolved = resolve_files(const_cast<ui::EditorController*>(&c), args["recipe"]);
    if (!resolved.ok()) return forward<Work>(resolved);
    Result<importers::TextureRecipe> recipe = importers::recipe_from_json(resolved.value().dump());
    if (!recipe.ok()) return forward<Work>(recipe);
    const codecs::MaterialRef ref{target.value().key, target.value().id};
    Result<ui::RecipeSlotFormat> format = ui::recipe_slot_format(c, ref, input.value());
    if (!format.ok()) return forward<Work>(format);
    MapKey key = map_key(target.value().key, input.value(), resolved.value());
    importers::RecipeInputs inputs = ui::mated::with_document_maps(c, recipe.value(), ui::recipe_inputs(c));
    return Work([key = std::move(key), recipe = std::move(recipe.value()), format = std::move(format.value()), inputs = std::move(inputs)]() -> Result<Json> {
        importers::RecipeScratch scratch;
        importers::RecipeImage image;
        const Status made = importers::evaluate_recipe(recipe, inputs, format.default_side, importers::kRecipeMaxSide, scratch, image);
        if (!made.ok()) return Result<Json>(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        importers::PixelImportRequest request;
        request.width = image.width;
        request.height = image.height;
        request.rgba = image.rgba;
        request.linear = recipe.target == importers::RecipeTarget::Colour || recipe.target == importers::RecipeTarget::Glow;
        request.dxgi_format = format.dxgi_format;
        request.census_slot = format.census;
        request.role = format.role;
        Result<importers::TextureImportResult> encoded = importers::import_texture_pixels(request);
        if (!encoded.ok()) return forward<Json>(encoded);
        Json out = Json::object();
        out.set("width", static_cast<u64>(image.width));
        out.set("height", static_cast<u64>(image.height));
        out.set("dxgi_format", static_cast<u64>(encoded.value().body.dxgi_format));
        prepared_maps().put(key, std::move(encoded.value()));
        return out;
    });
}

Result<std::function<Result<Json>()>> import_job(const ui::EditorController& c, const Json& args) {
    using Work = std::function<Result<Json>()>;
    if (!args["path"].is_string()) return refuse<Work>("E_ARGS", "ec_job material_import: path is the .ecmat file");
    const Result<fs::path> local = checked_local_path(args["path"].as_string(), "path");
    if (!local.ok()) return forward<Work>(local);
    const fs::path& file = local.value();
    if (const Status may = user_lets_read("material_import", std::span(&file, 1)); !may.ok()) return forward<Work>(may);
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.ok()) return forward<Work>(bytes);
    Result<ui::EcmatPackage> package = ui::read_ecmat(bytes.value());
    if (!package.ok()) return forward<Work>(package);
    ui::EcmatImportContext context = ui::ecmat_import_context(c, package.value());
    if (!context.fit.fits) return refuse<Work>(context.fit.code.empty() ? "MAT.FILE.BASE_MISSING" : context.fit.code, context.fit.why);
    return Work([key = file_key(file), package = std::move(package.value()), context = std::move(context)]() mutable -> Result<Json> {
        Result<ui::PreparedEcmat> prepared = ui::prepare_ecmat_import(std::move(package), context);
        if (!prepared.ok()) return forward<Json>(prepared);
        Json out = Json::object();
        out.set("name", prepared.value().package.name);
        Json notes = Json::array();
        for (const std::string& note : prepared.value().notes) notes.push(note);
        out.set("notes", std::move(notes));
        prepared_imports().put(key, std::move(prepared.value()));
        return out;
    });
}

const bool registered = [] {
    OpDef describe;
    describe.name      = "material.describe";
    describe.signature = "material.describe {ref}";
    describe.summary   = "Everything the Materials window shows for a project material: sections and controls {id, label, section, kind, "
                         "value, min, max, enabled, why, quest}, the tiling plan, the map recipes and the Quest plan.";
    describe.examples  = {R"({"op":"material.describe","ref":"mat:<hex>"})"};
    describe.undoable  = false;
    describe.run       = run_describe;
    register_op(std::move(describe));

    OpDef texture;
    texture.name      = "material.texture";
    texture.signature = "material.texture {ref, input, recipe, scope?}";
    texture.summary   = "Installs a map made from layers (a recipe) on a project material's map input. Run ec_job kind texture_recipe "
                        "{ref, input, recipe} first; without it this refuses E_NOT_PREPARED. Image layers take \"file\": \"<path>\".";
    texture.examples  = {R"({"op":"material.texture","ref":"mat:<hex>","input":"tex:<hex>","recipe":{"target":"colour","layers":[{"name":"paint","colour":{"kind":"solid","a":[0.8,0.1,0.1,1]}}]}})"};
    texture.run       = run_texture;
    register_op(std::move(texture));

    OpDef library;
    library.name      = "material.library";
    library.signature = "material.library {action: list|save|load|delete, scope: project|user, ref?, name?, overwrite?}";
    library.summary   = "The saved-material libraries. load is two-phase: ec_job kind material_import {path} on the entry's file first.";
    library.examples  = {R"({"op":"material.library","action":"save","scope":"project","ref":"mat:<hex>","name":"Rusty steel"})"};
    library.run       = run_library;
    register_op(std::move(library));

    OpDef both_sides;
    both_sides.name      = "material.both_sides";
    both_sides.signature = "material.both_sides {ref, on}";
    both_sides.summary   = "The Materials window's Both sides: on gives every face of the imported models drawing the material a back "
                           "face, off takes them out again. One undo step. Refused, with the reason, for a material a game model "
                           "also draws; material.describe's both_sides says whether it is on and available.";
    both_sides.examples  = {R"({"op":"material.both_sides","ref":"mat:<hex>","on":true})"};
    both_sides.run       = run_both_sides;
    register_op(std::move(both_sides));

    OpDef preview;
    preview.name      = "material.preview";
    preview.signature = "material.preview {shape?: sphere|cube|plane, light?: level|neutral}";
    preview.summary   = "The Materials window's Shape and Light for the moving picture; returns {shape, light}. With neither it "
                        "only reads them. material.describe shows them as preview_shape and preview_light.";
    preview.examples  = {R"({"op":"material.preview","shape":"cube","light":"neutral"})"};
    preview.undoable  = false;
    preview.run       = run_preview;
    register_op(std::move(preview));

    OpDef file;
    file.name      = "material.file";
    file.signature = "material.file {action: export|import, path, ref?, name?, replace?}";
    file.summary   = "Exports a project material to an .ecmat file (never inside the game folder), or imports one after ec_job kind "
                     "material_import {path}; without that job import refuses E_NOT_PREPARED.";
    file.examples  = {R"({"op":"material.file","action":"export","ref":"mat:<hex>","path":"D:\\materials\\rusty.ecmat"})"};
    file.run       = run_file;
    register_op(std::move(file));
    return true;
}();

}  // namespace

Result<std::function<Result<Json>()>> material_editor_job(const ui::EditorController& c, std::string_view kind, const Json& args) {
    if (kind == "texture_recipe") return recipe_job(c, args);
    return import_job(c, args);
}

Status set_material_uv_fields(ui::EditorController& c, ResourceId material, const Json& set) {
    const ui::MaterialUv uv = ui::material_uv(c, material);
    const std::string group = set.find("uv.group") != nullptr ? set["uv.group"].as_string() : std::string();
    ui::UvTransform next = uv.linked;
    if (!group.empty()) {
        const auto at = std::ranges::find(uv.groups, group, &ui::UvGroupValue::prefix);
        if (at == uv.groups.end()) return Status(std::vector<Diagnostic>{agent_error("E_ARGS", "material.set: uv.group '" + group + "' is not one of the material's tiling groups (material.describe lists them)")});
        next = at->value;
    }
    bool any = false;
    for (const std::string& key : set.keys()) {
        if (!key.starts_with("uv.") || key == "uv.group") continue;
        any = true;
        const Json& v = set[key];
        if (!v.is_number()) return Status(std::vector<Diagnostic>{agent_error("E_ARGS", "material.set: " + key + " takes a number")});
        const f32 n = static_cast<f32>(v.as_number());
        if (key == "uv.tile_u") next.tile_u = n;
        else if (key == "uv.tile_v") next.tile_v = n;
        else if (key == "uv.offset_u") next.offset_u = n;
        else if (key == "uv.offset_v") next.offset_v = n;
        else if (key == "uv.rotation") next.rotation_deg = n;
        else if (key == "uv.scroll") next.scroll = n;
        else return Status(std::vector<Diagnostic>{agent_error("E_ARGS", "material.set: " + key + " is not a tiling field (uv.tile_u, uv.tile_v, "
                                                                          "uv.offset_u, uv.offset_v, uv.rotation, uv.scroll, uv.group)")});
    }
    if (!any) return {};
    if (!group.empty()) return ui::set_material_uv_group(c, material, group, next);
    if (g_mutant_ops_bypass_uv_api) {
        Status all;
        for (const ui::UvGroupValue& g : uv.groups) all = ui::set_material_uv_group(c, material, g.prefix, next);
        return all;
    }
    return ui::set_material_uv(c, material, next);
}

}  // namespace echo::agent
