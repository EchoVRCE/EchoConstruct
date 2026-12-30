// MCP A6b (F11 M5): material.create, .set, .assign, .pass, .rename and .delete as batch ops over material_api.hpp.
// Each op is material API calls only inside the batch's BatchScope, so the batch gives one undo step, all-or-nothing,
// the dry run and $refs. A material's handle is "mat:<key hex>", the same id scene reads and selectors use.

#include <charconv>

#include <ui/material_api.hpp>
#include <ui/material_capability.hpp>
#include <ui/material_layers.hpp>
#include <ui/material_presets.hpp>
#include <ui/split_job.hpp>

#include "content.hpp"
#include "material_editor_jobs.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

KeyText material_handle(u64 key) { return KeyText("mat:", HexKey(key), IdKind::Material); }

std::optional<u64> key_of(std::string_view text) {
    if (!text.starts_with("mat:")) return std::nullopt;
    text.remove_prefix(4);
    u64 key{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), key, 16);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return key;
}

// A handle an earlier op bound: "mat:" and one key, or the same as text.
std::optional<u64> bound_material_key(const KeyText& handle) {
    if (const std::optional<std::string_view> text = handle.text_form()) return key_of(*text);
    if (handle.key_count() == 1 && handle == material_handle(handle.key_value(0))) return handle.key_value(0);
    return std::nullopt;
}

struct MaterialRef {
    u64                       key{};
    std::optional<ResourceId> custom;   // empty: a game (stock) material
};

// `v` is "mat:<hex>" or "$name", the handle an earlier material.create in this batch bound with `as`.
Result<MaterialRef> find_material(const OpContext& ctx, const Json& v, std::string_view field) {
    if (!v.is_string()) return refuse<MaterialRef>("E_ARGS", std::string(field) + " is a material id (mat:<hex>) or a $ref to a material.create");
    const std::string text = v.as_string();
    std::optional<u64> key;
    if (text.starts_with("$")) {
        const std::string name = text.substr(1, text.find('.') == std::string::npos ? std::string::npos : text.find('.') - 1);
        if (ctx.handles.failed.contains(name)) return refuse<MaterialRef>("E_REF_FAILED", text + " names an op that failed");
        const auto bound = ctx.handles.bound.find(name);
        if (bound == ctx.handles.bound.end()) return refuse<MaterialRef>("E_REF_UNBOUND", text + " is not bound by an earlier op's `as`");
        if (bound->second.added.empty()) return refuse<MaterialRef>("E_REF_EMPTY", text + " added nothing");
        key = bound_material_key(bound->second.added.front());
    } else {
        key = key_of(text);
    }
    if (!key) return refuse<MaterialRef>("E_ARGS", std::string(field) + ": '" + text + "' is not a material id (mat:<hex>)");
    for (const ui::MaterialSummary& m : ui::project_materials(ctx.shell)) {
        if (m.key != *key) continue;
        if (g_mutant_material_ref_base) return MaterialRef{m.base, std::nullopt};
        return MaterialRef{m.key, m.id};
    }
    return MaterialRef{*key, std::nullopt};
}

// A custom material only: game materials are read-only.
Result<MaterialRef> custom_of(const OpContext& ctx, const Json& v, std::string_view op, std::string_view field) {
    Result<MaterialRef> ref = find_material(ctx, v, field);
    if (!ref.ok()) return ref;
    if (!ref.value().custom)
        return refuse<MaterialRef>("MAT.CUSTOM.UNKNOWN", std::string(op) + ": " + foundation::id_name(ref.value().key, IdKind::Material) +
                                                             " is a game material; make a custom one from it with material.create first");
    return ref;
}

std::optional<ui::MaterialPass> pass_named(std::string_view name) {
    if (name == "opaque") return ui::MaterialPass::Opaque;
    if (name == "cutout") return ui::MaterialPass::Cutout;
    if (name == "translucent" || name == "see_through") return ui::MaterialPass::Translucent;
    if (name == "additive") return ui::MaterialPass::Additive;
    if (name == "glass") return ui::MaterialPass::Glass;
    return std::nullopt;
}

Result<OpResult> run_create(OpContext& ctx, const Json& args) {
    ui::CreateMaterial request;
    request.label = args["name"].as_string();
    const Json& from = args["from"];
    if (from.is_object()) {
        const std::optional<ui::MaterialPass> preset = pass_named(from["preset"].as_string());
        if (!preset) return failed("E_ARGS", "material.create: preset is opaque, cutout, translucent, additive or glass");
        request.from.preset = *preset;
    } else {
        Result<MaterialRef> base = find_material(ctx, from, "from");
        if (!base.ok()) return failed_from(base);
        // An imported or converted material is copied through its key (create_material's from.stock rule), not as a custom.
        const std::vector<ui::MaterialSummary> library = ui::project_materials(ctx.shell);
        const auto own = std::ranges::find(library, base.value().key, &ui::MaterialSummary::key);
        if (base.value().custom && own != library.end() && own->origin == ui::MaterialOrigin::Custom) request.from.custom = *base.value().custom;
        else request.from.stock = base.value().key;
    }
    const Result<ResourceId> made = ui::create_material(ctx.shell, request);
    if (!made.ok()) return failed_from(made);
    OpResult result;
    for (const ui::MaterialSummary& m : ui::project_materials(ctx.shell)) {
        if (m.id == made.value()) result.added.push_back(material_handle(m.key));
    }
    if (const model::Resource* copied = model::find_resource(ctx.shell.document(), made.value()); copied && copied->kind == model::ResourceKind::Material) {
        result.added.push_back(material_handle(static_cast<u64>(copied->name)));   // a copy of an imported material
    }
    if (result.added.empty()) return failed("E_INTERNAL", "material.create: the new material is not in the project's list");
    return result;
}

// One socket write. Numbers overwrite the socket's current components from the first, so a colour given as RGB
// keeps its alpha; "reset" restores the base's value or map.
Result<ui::SocketWrite> socket_write(const ui::MaterialGraph& graph, const std::string& id, const Json& v) {
    ui::SocketWrite w{id, std::nullopt, std::nullopt};
    if (v.is_string()) {
        if (v.as_string() != "reset") w.texture = v.as_string();
        return w;
    }
    std::array<f32, 4> value{};
    for (const ui::Socket& s : graph.sockets) {
        if (s.id == id) value = s.value;
    }
    if (v.is_number() || v.is_bool()) {
        value[0] = v.is_bool() ? (v.as_bool() ? 1.0f : 0.0f) : static_cast<f32>(v.as_number());
    } else if (v.is_array() && v.size() >= 1 && v.size() <= 4) {
        for (std::size_t i = 0; i < v.size(); ++i) {
            if (!v[i].is_number()) return refuse<ui::SocketWrite>("E_ARGS", "material.set: " + id + " takes 1 to 4 numbers");
            value[i] = static_cast<f32>(v[i].as_number());
        }
    } else {
        return refuse<ui::SocketWrite>("E_ARGS", "material.set: " + id + " takes a number, 1 to 4 numbers, \"tex:<id>\", \"map:<hex>\", \"default\" or \"reset\"");
    }
    w.value = value;
    return w;
}

Result<OpResult> run_set(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.set", "ref");
    if (!ref.ok()) return failed_from(ref);
    const ResourceId id = *ref.value().custom;
    const Json& set = args["set"];
    if (!set.is_object() || set.keys().empty()) return failed("E_ARGS", "material.set: `set` maps socket ids to values; ec_read resource include graph lists them");
    const Result<ui::MaterialGraph> graph = ui::material_graph(ctx.shell, id);
    if (!graph.ok()) return failed_from(graph);
    std::vector<ui::SocketWrite> writes;
    for (const std::string& socket : set.keys()) {
        if (socket.starts_with("uv.")) continue;   // tiling: set_material_uv below, in the same batch
        Result<ui::SocketWrite> w = socket_write(graph.value(), socket, set[socket]);
        if (!w.ok()) return failed_from(w);
        writes.push_back(std::move(w.value()));
    }
    OpResult result;
    result.changed.push_back(material_handle(ref.value().key));
    if (!writes.empty()) {
        const Status written = ui::set_material(ctx.shell, id, writes);
        if (!written.ok()) return settle(written, std::move(result));
        for (const Diagnostic& d : written.diagnostics()) result.warnings.push_back(d.code + ": " + d.message);
    }
    return settle(set_material_uv_fields(ctx.shell, id, set), std::move(result));
}

Result<OpResult> run_pass(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.pass", "ref");
    if (!ref.ok()) return failed_from(ref);
    const std::optional<ui::MaterialPass> pass = pass_named(args["pass"].as_string());
    if (!pass) return failed("E_ARGS", "material.pass: pass is opaque, cutout, translucent, additive or glass");
    const bool drop = args["drop"].is_bool() && args["drop"].as_bool();
    OpResult result;
    result.changed.push_back(material_handle(ref.value().key));
    if (g_mutant_material_ops_skip_api) return result;
    return settle(ui::rebase_material(ctx.shell, *ref.value().custom, *pass, drop), std::move(result));
}

Result<OpResult> run_rename(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.rename", "ref");
    if (!ref.ok()) return failed_from(ref);
    if (!args["name"].is_string() || args["name"].as_string().empty()) return failed("E_ARGS", "material.rename: name is a non-empty string");
    OpResult result;
    result.changed.push_back(material_handle(ref.value().key));
    if (g_mutant_material_ops_skip_api) return result;
    return settle(ui::rename_material(ctx.shell, *ref.value().custom, args["name"].as_string()), std::move(result));
}

Result<OpResult> run_delete(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.delete", "ref");
    if (!ref.ok()) return failed_from(ref);
    OpResult result;
    result.removed.push_back(material_handle(ref.value().key));
    if (g_mutant_material_ops_skip_api) return result;
    return settle(ui::delete_material(ctx.shell, *ref.value().custom), std::move(result));
}

// material.assign with `faces`: an imported model's faces move to a new part of its own mesh (`part` plus triangle
// indices); a game prop's faces ([mesh_row, triangle] pairs, as face.split takes) split into a piece drawing it.
Result<OpResult> run_assign_faces(OpContext& ctx, const Json& args, ResourceId material) {
    Result<std::vector<std::string>> handles = resolve_targets(ctx, targets_of(args));
    if (!handles.ok()) return failed_from(handles);
    const Result<std::vector<ActorId>> actors = live_actors(ctx, handles.value());
    if (!actors.ok()) return failed_from(actors);
    if (actors.value().size() != 1) return failed("E_ARGS", "material.assign: faces names exactly one object");
    const ActorId actor = actors.value().front();
    if (!args["faces"].is_array() || args["faces"].size() == 0) return failed("E_ARGS", "material.assign: faces is a non-empty array");
    OpResult result;
    result.changed.assign(handles.value().begin(), handles.value().end());
    if (const std::optional<ResourceId> mesh = ui::import_mesh_of(ctx.shell, actor)) {
        if (!args["part"].is_number() || args["part"].as_number() < 0) return failed("E_ARGS", "material.assign: an imported model's faces need part, its part index");
        std::vector<u32> triangles;
        for (const Json& f : args["faces"].items()) {
            if (!f.is_number() || f.as_number() < 0) return failed("E_ARGS", "material.assign: an imported model's faces are the part's triangle indices");
            triangles.push_back(static_cast<u32>(f.as_number()));
        }
        return settle(ui::assign_import_faces(ctx.shell, *mesh, static_cast<u32>(args["part"].as_number()), triangles, material), std::move(result));
    }
    ui::SplitRequest request;
    request.actor = actor;
    for (const Json& f : args["faces"].items()) {
        if (!f.is_array() || f.size() != 2 || !f[std::size_t{0}].is_number() || !f[std::size_t{1}].is_number()) {
            return failed("E_ARGS", "material.assign: a game prop's faces are [mesh_row, triangle] pairs (face.split's form)");
        }
        request.faces.push_back({static_cast<u32>(f[std::size_t{0}].as_number()), static_cast<u32>(f[std::size_t{1}].as_number())});
    }
    return settle(ui::assign_stock_faces(ctx.shell, actor, std::move(request), material), std::move(result));
}

Result<OpResult> run_assign(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["material"], "material.assign", "material");
    if (!ref.ok()) return failed_from(ref);
    const ResourceId id = *ref.value().custom;
    if (args.find("faces") != nullptr) return run_assign_faces(ctx, args, id);
    const std::string scope_name = args["scope"].is_string() ? args["scope"].as_string() : "only_selected";
    if (scope_name != "everywhere" && scope_name != "only_selected") return failed("E_ARGS", "material.assign: scope is everywhere or only_selected");
    const codecs::EditScope scope = scope_name == "everywhere" ? codecs::EditScope::Everywhere : codecs::EditScope::OnlySelected;

    std::optional<u32> slot;
    std::optional<u64> slot_material;
    std::optional<u32> submesh;
    const bool has_slot = args.find("slot") != nullptr, has_submesh = args.find("submesh") != nullptr;
    if (has_slot && has_submesh) return failed("E_ARGS", "material.assign: give slot or submesh, not both");
    if (has_submesh) {
        if (!args["submesh"].is_number() || args["submesh"].as_number() < 0) return failed("E_ARGS", "material.assign: submesh is a part index of an imported model");
        submesh = static_cast<u32>(args["submesh"].as_number());
    } else if (args["slot"].is_number()) {
        slot = static_cast<u32>(args["slot"].as_number());
    } else if (args["slot"].is_object()) {
        Result<MaterialRef> drawn = find_material(ctx, args["slot"]["material"], "slot.material");
        if (!drawn.ok()) return failed_from(drawn);
        slot_material = drawn.value().key;
    } else {
        return failed("E_ARGS", "material.assign: slot is a slot index or {material:\"mat:<hex>\"} (every slot drawing it); submesh is an imported model's part");
    }
    Result<std::vector<std::string>> handles = resolve_targets(ctx, targets_of(args));
    if (!handles.ok()) return failed_from(handles);
    const Result<std::vector<ActorId>> actors = live_actors(ctx, handles.value());
    if (!actors.ok()) return failed_from(actors);
    std::vector<ui::AssignTarget> targets;
    for (std::size_t i = 0; i < actors.value().size(); ++i) {
        const ActorId actor = actors.value()[i];
        ui::AssignTarget& t = targets.emplace_back();
        if (submesh) {
            const std::optional<ResourceId> mesh = ui::import_mesh_of(ctx.shell, actor);
            if (!mesh) return failed("MAT.TARGET.NOT_A_MESH", "material.assign: " + handles.value()[i] + " is not an imported model; submesh needs one");
            t.mesh    = *mesh;
            t.submesh = submesh;
            continue;
        }
        t.prop          = actor;
        t.slot          = slot;
        t.slot_material = slot_material;
    }

    const std::vector<ui::TargetFit> fits = ui::assignment_fit(ctx.shell, targets, id);
    Json fit_list = Json::array();
    bool all_fit  = true;
    for (const ui::TargetFit& f : fits) {
        Json row = Json::object();
        row.set("id", handles.value()[f.target]);
        row.set("fits", f.fits);
        if (!f.fits) {
            row.set("code", f.code);
            row.set("why", f.why);
            all_fit = false;
        }
        fit_list.push(std::move(row));
    }
    OpResult result;
    if (!g_mutant_material_dry_run_no_fits) {
        Json value = Json::object();
        value.set("fits", std::move(fit_list));
        result.value_json = value.dump();
    }
    // A dry run reports every target's fit, writing only when all fit so later ops see the assignment.
    if (ctx.dry_run && !all_fit) {
        if (g_mutant_material_dry_run_lists_refused) result.changed.assign(handles.value().begin(), handles.value().end());
        result.warnings.push_back("material.assign: some targets do not fit; value.fits names them and nothing was assigned");
        return result;
    }
    result.changed.assign(handles.value().begin(), handles.value().end());
    const Status status = ui::assign_material(ctx.shell, targets, id, scope);
    if (!status.ok() && g_mutant_material_gate_masked) return failed("E_ASSIGN", "material.assign: refused");
    if (!status.ok() && status.diagnostics().front().code == "MAT.CUSTOM.CONVERTS") {
        return failed("MAT.CUSTOM.CONVERTS", status.diagnostics().front().message +
                                                 " Its own material: ec_read {\"k\":\"find\",\"kinds\":[\"material\"],\"where\":{\"ids\":[\"<handle>\"]}} names it, then material.set {ref, set} changes it.");
    }
    return settle(status, std::move(result));
}

// The one imported model `target` names, its part and face indices (material.faces, material.back_faces).
struct FacesArgs { ResourceId mesh{}; u32 part{}; std::vector<u32> faces; };

Result<FacesArgs> faces_args(OpContext& ctx, const Json& args, std::string_view op) {
    Result<std::vector<std::string>> handles = resolve_targets(ctx, args.find("target") ? args["target"] : targets_of(args));
    if (!handles.ok()) return Result<FacesArgs>(std::vector<Diagnostic>(handles.diagnostics().begin(), handles.diagnostics().end()));
    const Result<std::vector<ActorId>> actors = live_actors(ctx, handles.value());
    if (!actors.ok()) return Result<FacesArgs>(std::vector<Diagnostic>(actors.diagnostics().begin(), actors.diagnostics().end()));
    if (actors.value().size() != 1) return refuse<FacesArgs>("E_ARGS", std::string(op) + ": name exactly one imported model");
    const std::optional<ResourceId> mesh = ui::import_mesh_of(ctx.shell, actors.value().front());
    if (!mesh) return refuse<FacesArgs>("MAT.TARGET.NOT_A_MESH", std::string(op) + ": the target is not an imported model");
    FacesArgs out{*mesh, 0, {}};
    if (!args["part"].is_number() || args["part"].as_number() < 0) return refuse<FacesArgs>("E_ARGS", std::string(op) + ": part is a part index");
    out.part = static_cast<u32>(args["part"].as_number());
    if (!args["faces"].is_array()) return refuse<FacesArgs>("E_ARGS", std::string(op) + ": faces is an array of the part's triangle indices");
    for (const Json& f : args["faces"].items()) {
        if (!f.is_number() || f.as_number() < 0) return refuse<FacesArgs>("E_ARGS", std::string(op) + ": faces holds triangle indices");
        out.faces.push_back(static_cast<u32>(f.as_number()));
    }
    return out;
}

Result<OpResult> run_faces(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.faces", "ref");
    if (!ref.ok()) return failed_from(ref);
    const Result<FacesArgs> faces = faces_args(ctx, args, "material.faces");
    if (!faces.ok()) return failed_from(faces);
    OpResult result;
    result.changed.push_back(material_handle(ref.value().key));
    return settle(ui::assign_import_faces(ctx.shell, faces.value().mesh, faces.value().part, faces.value().faces, *ref.value().custom), std::move(result));
}

Result<OpResult> run_back_faces(OpContext& ctx, const Json& args) {
    const Result<FacesArgs> faces = faces_args(ctx, args, "material.back_faces");
    if (!faces.ok()) return failed_from(faces);
    return settle(ui::add_back_faces(ctx.shell, faces.value().mesh, faces.value().part, faces.value().faces), OpResult{});
}

Result<OpResult> run_layer_off(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.layer_off", "ref");
    if (!ref.ok()) return failed_from(ref);
    static constexpr std::pair<std::string_view, ui::LayerId> kNames[] = {{"base", ui::LayerId::Base}, {"normal", ui::LayerId::Normal},
        {"surface", ui::LayerId::Surface}, {"emission", ui::LayerId::Emission}, {"alpha", ui::LayerId::Alpha}, {"advanced", ui::LayerId::Advanced}};
    const std::string name = args["layer"].is_string() ? args["layer"].as_string() : std::string();
    const auto layer = std::ranges::find_if(kNames, [&](const auto& n) { return n.first == name; });
    if (layer == std::end(kNames)) return failed("E_ARGS", "material.layer_off: layer is base, normal, surface, emission, alpha or advanced");
    OpResult result;
    result.changed.push_back(material_handle(ref.value().key));
    return settle(ui::set_layer_off(ctx.shell, *ref.value().custom, layer->second), std::move(result));
}

std::string pass_token(ui::MaterialPass pass) {
    switch (pass) {
        case ui::MaterialPass::Opaque: return "opaque";
        case ui::MaterialPass::Cutout: return "cutout";
        case ui::MaterialPass::Translucent: return "see_through";
        case ui::MaterialPass::Additive: return "additive";
        case ui::MaterialPass::Glass: return "glass";
        case ui::MaterialPass::Other: break;
    }
    return "other";
}

Json suggestion_json(const ui::Suggestion& s) {
    static constexpr const char* kReach[] = {"this_level", "other_levels", "not_indexed"};
    Json row = Json::object(), carried = Json::array(), dropped = Json::array();
    for (const ui::SuggestedSocket& c : s.carried) carried.push(ui::saved_text(c.id));
    for (const ui::SuggestedSocket& d : s.dropped) dropped.push(ui::saved_text(d.id));
    set_id(row, "base", HexKey(s.base), IdKind::Material, "mat:");
    row.set("pass", pass_token(s.pass));
    row.set("name", s.name);
    row.set("reach", kReach[static_cast<std::size_t>(s.reach)]);
    row.set("carried", std::move(carried));
    row.set("dropped", std::move(dropped));
    return row;
}

// The layer names material.suggest's `want` takes, as capability bits.
constexpr std::pair<std::string_view, u32> kWantNames[] = {
    {"base.colour", ui::kCapColour},     {"base.map", ui::kCapBaseMap},       {"normal.map", ui::kCapNormalMap},
    {"normal.strength", ui::kCapBump},   {"surface.metal", ui::kCapMetal},    {"surface.roughness", ui::kCapRough},
    {"surface.map", ui::kCapSurfaceMap}, {"glow.colour", ui::kCapGlow},       {"glow.strength", ui::kCapGlow},
    {"glow.map", ui::kCapGlowMap},       {"alpha.cutoff", ui::kCapCutoff},    {"alpha.opacity", ui::kCapSeeThrough},
    {"alpha.map", ui::kCapOpacityMap},   {"preview_exact", ui::kCapPreviewExact}, {"uv.tiling", ui::kCapTiling}};

Result<OpResult> run_suggest(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.suggest", "ref");
    if (!ref.ok()) return failed_from(ref);
    u32 want = 0;
    for (const Json& w : args["want"].is_array() ? args["want"].items() : std::vector<Json>{}) {
        const auto named = std::ranges::find_if(kWantNames, [&w](const auto& n) { return w.is_string() && n.first == w.as_string(); });
        if (named == std::end(kWantNames)) {
            std::string names;
            for (const auto& [name, bit] : kWantNames) names += (names.empty() ? "" : ", ") + std::string(name);
            return failed("E_ARGS", "material.suggest: want lists layer handles: " + names);
        }
        want |= named->second;
    }
    const std::size_t limit = args["limit"].is_number() ? static_cast<std::size_t>(std::clamp(args["limit"].as_number(), 1.0, 20.0)) : 5;
    OpResult result;
    Json list = Json::array();
    for (const ui::Suggestion& s : ui::suggest(ctx.shell, *ref.value().custom, want, limit)) list.push(suggestion_json(s));
    if (list.size() == 0 && ui::capability_index(ctx.shell) == nullptr) {
        result.warnings.push_back("MAT.INDEX.BUILDING: the game materials are still being indexed; ask again in a moment");
    }
    Json value = Json::object();
    value.set("suggestions", std::move(list));
    result.value_json = value.dump();
    return result;
}

Result<OpResult> run_rebase_to(OpContext& ctx, const Json& args) {
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.rebase", "ref");
    if (!ref.ok()) return failed_from(ref);
    const ResourceId id = *ref.value().custom;
    const std::optional<u64> to = key_of(args["to"].as_string());
    if (!to) return failed("E_ARGS", "material.rebase: to is a game material id (mat:<hex>); material.suggest lists drawable ones");
    ui::MaterialPass pass{};
    if (args["pass"].is_string()) {
        const std::optional<ui::MaterialPass> named = pass_named(args["pass"].as_string());
        if (!named) return failed("E_ARGS", "material.rebase: pass is opaque, cutout, see_through, additive or glass");
        pass = *named;
    } else {
        const Result<ui::MaterialGraph> graph = ui::material_graph(ctx.shell, id);
        if (!graph.ok()) return failed_from(graph);
        pass = graph.value().summary.pass;
    }
    const Result<ui::Suggestion> preview = ui::rebase_preview(ctx.shell, id, *to, pass);
    if (!preview.ok()) return failed_from(preview);
    OpResult result;
    result.changed.push_back(material_handle(ref.value().key));
    result.value_json = suggestion_json(preview.value()).dump();
    return settle(ui::rebase_material_to(ctx.shell, id, *to, pass), std::move(result));
}

Result<OpResult> run_preset(OpContext& ctx, const Json& args) {
    const ui::MaterialPreset* preset = ui::find_preset(args["preset"].as_string());
    if (preset == nullptr) {
        std::string names;
        for (const ui::MaterialPreset& p : ui::material_presets()) names += (names.empty() ? "" : ", ") + std::string(p.token);
        return failed("E_ARGS", "material.preset: preset is one of " + names);
    }
    OpResult result;
    if (args["new"].is_string()) {
        if (args["new"].as_string().empty()) return failed("E_ARGS", "material.preset: new is the new material's name");
        const Result<ResourceId> made = ui::create_from_preset(ctx.shell, *preset, args["new"].as_string());
        if (!made.ok()) return failed_from(made);
        for (const ui::MaterialSummary& m : ui::project_materials(ctx.shell)) {
            if (m.id == made.value()) result.added.push_back(material_handle(m.key));
        }
        if (result.added.empty()) return failed("E_INTERNAL", "material.preset: the new material is not in the project's list");
        return result;
    }
    const Result<MaterialRef> ref = custom_of(ctx, args["ref"], "material.preset", "ref");
    if (!ref.ok()) return failed_from(ref);
    const ui::PresetPlan plan = ui::plan_preset(ctx.shell, *ref.value().custom, *preset);
    Json value = Json::object();
    value.set("possible", plan.possible);
    if (!plan.why.empty()) value.set("why", plan.why);
    if (plan.rebase) value.set("rebase", suggestion_json(*plan.rebase));
    result.value_json = value.dump();
    result.changed.push_back(material_handle(ref.value().key));
    const bool rebase_ok = args["rebase"].is_bool() && args["rebase"].as_bool();
    return settle(ui::apply_preset(ctx.shell, *ref.value().custom, *preset, rebase_ok), std::move(result));
}

const bool registered = [] {
    OpDef create;
    create.name      = "material.create";
    create.signature = "material.create {from, name}";
    create.summary   = "A custom material from a game, custom or imported material (from:\"mat:<hex>\"; a custom or imported one is copied, maps too) or a "
                       "pass preset (from:{preset:\"glass\"}); adds mat:<hex>.";
    create.examples  = {R"({"op":"material.create","from":"mat:<hex>","name":"Red gloss","as":"$m"})"};
    create.run       = run_create;
    register_op(std::move(create));

    OpDef set;
    set.name      = "material.set";
    set.signature = "material.set {ref, set}";
    set.summary   = "Sets a custom material's sockets (colour, roughness, glow...) to numbers, \"tex:<id>\", \"map:<hex>\" or "
                    "\"reset\"; one bad socket changes nothing.";
    set.examples  = {R"({"op":"material.set","ref":"$m","set":{"colour":[0.8,0.05,0.05],"roughness":0.1}})"};
    set.run       = run_set;
    register_op(std::move(set));

    OpDef assign;
    assign.name      = "material.assign";
    assign.signature = "material.assign {ids, slot | submesh | faces, material, scope?}";
    assign.summary   = "Puts a custom material on props' slots (slot: an index, or {material} for every slot drawing it) or on one "
                       "part of an imported model (submesh), or on faces (an import: part + triangle indices; a game prop: [mesh_row, "
                       "triangle] pairs, split into a piece); MAT.SLOT.* refuses a misfit. Dry run: value.fits.";
    assign.examples  = {R"({"op":"material.assign","ids":["$walls"],"slot":{"material":"mat:<hex>"},"material":"$m"})",
                        R"({"op":"material.assign","ids":["<handle>"],"submesh":1,"material":"$m"})"};
    assign.run       = run_assign;
    register_op(std::move(assign));

    OpDef pass;
    pass.name      = "material.pass";
    pass.signature = "material.pass {ref, pass}";
    pass.summary   = "Moves a custom material to another pass (opaque, cutout, translucent, additive, glass) on a game material of "
                     "that pass; a move that loses values refuses unless drop:true.";
    pass.examples  = {R"({"op":"material.pass","ref":"mat:<hex>","pass":"translucent"})"};
    pass.run       = run_pass;
    register_op(std::move(pass));

    OpDef rename;
    rename.name      = "material.rename";
    rename.signature = "material.rename {ref, name}";
    rename.summary   = "Renames a custom material.";
    rename.examples  = {R"({"op":"material.rename","ref":"mat:<hex>","name":"Blue gloss"})"};
    rename.run       = run_rename;
    register_op(std::move(rename));

    OpDef faces;
    faces.name      = "material.faces";
    faces.signature = "material.faces {target, part, faces, ref}";
    faces.summary   = "Gives some faces of an imported model's part their own material: the triangles move to a new part of the "
                      "model, vertices unchanged. Imported and project materials both apply; one undo step.";
    faces.examples  = {R"({"op":"material.faces","target":"<handle>","part":0,"faces":[0,1],"ref":"mat:<hex>"})"};
    faces.run       = run_faces;
    register_op(std::move(faces));

    OpDef back;
    back.name      = "material.back_faces";
    back.signature = "material.back_faces {target, part, faces}";
    back.summary   = "Adds reversed copies of the chosen faces of an imported model's part: the game draws only the front of a face, so "
                     "this is how a surface shows from both sides. The lightmap UVs are charted again; one undo step.";
    back.examples  = {R"({"op":"material.back_faces","target":"<handle>","part":0,"faces":[0,1,2]})"};
    back.run       = run_back_faces;
    OpDef mesh_back = back;
    mesh_back.name      = "mesh.back_faces";
    mesh_back.signature = "mesh.back_faces {id, part, faces}";
    mesh_back.examples  = {R"({"op":"mesh.back_faces","id":"<handle>","part":0,"faces":[0,1,2]})"};
    register_op(std::move(back));
    register_op(std::move(mesh_back));

    OpDef suggest;
    suggest.name      = "material.suggest";
    suggest.signature = "material.suggest {ref, want, limit?}";
    suggest.summary   = "Game materials (base, pass) a project material can move to that draw every handle in want plus every one it uses; "
                        "value.suggestions, each with carried and dropped. Writes nothing.";
    suggest.examples  = {R"({"op":"material.suggest","ref":"mat:<hex>","want":["glow.colour"]})"};
    suggest.run       = run_suggest;
    register_op(std::move(suggest));

    OpDef rebase;
    rebase.name      = "material.rebase";
    rebase.signature = "material.rebase {ref, to, pass?}";
    rebase.summary   = "Moves a project material onto another game material (to: a mat:<hex>; the pass is kept unless given); values carry "
                       "by handle, maps by role; value lists carried and dropped. One undo step.";
    rebase.examples  = {R"({"op":"material.rebase","ref":"mat:<hex>","to":"mat:<hex>","pass":"glass"})"};
    rebase.run       = run_rebase_to;
    register_op(std::move(rebase));

    OpDef preset;
    preset.name      = "material.preset";
    preset.signature = "material.preset {ref | new, preset, rebase?}";
    preset.summary   = "A preset (standard, painted, metal, plastic, glowing, light_panel, cut_out, decal_cut_out, see_through, glass) as a "
                       "new material (new: its name) or on a project material; a rebase it needs refuses MAT.PRESET.REBASE unless rebase:true.";
    preset.examples  = {R"({"op":"material.preset","new":"Brushed steel","preset":"metal","as":"$m"})",
                        R"({"op":"material.preset","ref":"mat:<hex>","preset":"glass","rebase":true})"};
    preset.run       = run_preset;
    register_op(std::move(preset));

    OpDef layer_off;
    layer_off.name      = "material.layer_off";
    layer_off.signature = "material.layer_off {ref, layer}";
    layer_off.summary   = "Turns a layer of a material's stack off (base, normal, surface, emission, alpha, advanced): resets every value and "
                          "map set in that layer, one undo step. An imported material keeps its file's values.";
    layer_off.examples  = {R"({"op":"material.layer_off","ref":"mat:<hex>","layer":"surface"})"};
    layer_off.run       = run_layer_off;
    register_op(std::move(layer_off));

    OpDef remove;
    remove.name      = "material.delete";
    remove.signature = "material.delete {ref}";
    remove.summary   = "Deletes an unused custom material; MAT.CUSTOM.IN_USE while objects draw it.";
    remove.examples  = {R"({"op":"material.delete","ref":"mat:<hex>"})"};
    remove.run       = run_delete;
    register_op(std::move(remove));
    return true;
}();

}  // namespace
}  // namespace echo::agent
