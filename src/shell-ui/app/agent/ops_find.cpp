// W4-FIND for the assistant: find.query (read), find.replace and find.rename (each one undo step). The GUI's Find
// and replace dialog runs the same two ops, so both share one implementation.
#include <cctype>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/codecs/material_params.hpp>
#include <ui/controller.hpp>
#include <ui/find_index.hpp>
#include "json_util.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"

namespace echo::agent {
namespace {

std::optional<ui::FindScope> scope_arg(const Json& v) {
    if (v.is_null()) return ui::FindScope::All;
    if (!v.is_string()) return std::nullopt;
    const std::string s = v.as_string();
    if (s == "all") return ui::FindScope::All;
    if (s == "names") return ui::FindScope::Names;
    if (s == "models") return ui::FindScope::Models;
    if (s == "materials") return ui::FindScope::Materials;
    if (s == "events") return ui::FindScope::Events;
    return std::nullopt;
}

std::string handle_of_id(const ui::EditorController& c, ActorId id) {
    const model::Actor* a = model::find_actor(c.document(), id);
    return a != nullptr ? handle_of(*a) : std::string{};
}

// find.query {text, scope?, max?}
Result<std::string> read_query(const ReadContext& rc, const Json& args) {
    if (rc.shell == nullptr) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_INTERNAL", "find.query: read on the main thread only")});
    const std::optional<ui::FindScope> scope = scope_arg(args["scope"]);
    if (!scope || !args["text"].is_string()) {
        return Result<std::string>(std::vector<Diagnostic>{agent_error("E_ARGS", "find.query: `text` is plain text; `scope` is all, names, models, materials or events")});
    }
    const std::size_t max = args["max"].is_number() ? static_cast<std::size_t>(args["max"].as_number()) : 200;
    const ui::FindIndex& index = ui::find_index(*rc.shell);
    const std::vector<ui::FindHit> hits = ui::query(index, args["text"].as_string(), *scope);
    Json rows = Json::array();
    for (std::size_t i = 0; i < hits.size() && i < max; ++i) {
        const ui::FindEntry& e = *hits[i].entry;
        Json row = Json::object();
        row.set("kind", Json(std::string(ui::find_kind_noun(e.kind))));
        row.set("text", Json(e.text));
        row.set("id", Json(handle_of_id(*rc.shell, e.actor)));
        row.set("object", Json(e.object));
        row.set("field", Json(e.field));
        row.set("replaceable", e.why_not.empty());
        if (!e.why_not.empty()) row.set("why_not", Json(e.why_not));
        if (e.hidden) row.set("hidden", true);
        if (e.locked) row.set("locked", true);
        rows.push(std::move(row));
    }
    Json out = Json::object();
    out.set("plain_text", true);
    out.set("count", Json(static_cast<u64>(hits.size())));
    out.set("hits", std::move(rows));
    return out.dump();
}

Status replace_names(ui::EditorController& c, const std::vector<ui::FindHit>& hits, std::string_view find, std::string_view with,
                     OpResult& result) {
    std::vector<std::pair<ActorId, std::string>> renames;
    for (const ui::FindHit& h : hits) {
        renames.emplace_back(h.entry->actor, ui::replace_plain(h.entry->text, find, with));
        result.changed.push_back(handle_of_id(c, h.entry->actor));
    }
    return c.rename_actors(renames, "Replace in names");
}

Status replace_models(OpContext& ctx, const std::vector<ui::FindHit>& hits, std::string_view find, std::string_view with,
                      OpResult& result) {
    const OpDef* swap = find_op("model.swap");
    if (swap == nullptr) return Status(std::vector<Diagnostic>{agent_error("E_INTERNAL", "find.replace: model.swap is not registered")});
    // A model is named by a static prop that already draws it, which model.swap's `like` takes.
    std::unordered_map<std::string, ActorId> donor;
    for (const ui::FindEntry& e : ui::find_index(ctx.shell).entries) {
        if (e.kind == ui::FindKind::Model && e.why_not.empty()) donor.try_emplace(e.folded, e.actor);
    }
    std::map<std::string, Json> ids_by_model;
    for (const ui::FindHit& h : hits) {
        const std::string next = ui::replace_plain(h.entry->text, find, with);
        std::string       folded = next;
        for (char& ch : folded) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (!donor.contains(folded)) {
            result.warnings.push_back("No model named " + next + " in this level, so " + h.entry->object + " keeps " + h.entry->text + ".");
            continue;
        }
        auto [slot, added] = ids_by_model.try_emplace(folded, Json::array());
        slot->second.push(Json(handle_of_id(ctx.shell, h.entry->actor)));
    }
    Status status;
    for (auto& [folded, ids] : ids_by_model) {
        Json args = Json::object();
        args.set("ids", ids);
        args.set("like", Json(handle_of_id(ctx.shell, donor.at(folded))));
        Result<OpResult> swapped = swap->run(ctx, args);
        if (!swapped.has_value()) {
            for (const Diagnostic& d : swapped.diagnostics()) status.add(d);
            continue;
        }
        result.changed.insert(result.changed.end(), swapped.value().changed.begin(), swapped.value().changed.end());
    }
    return status;
}

Status replace_materials(ui::EditorController& c, const std::vector<ui::FindHit>& hits, std::string_view find, std::string_view with,
                         OpResult& result) {
    std::unordered_map<std::string, u64> by_name;
    for (const ui::EditorController::LevelMaterial& m : c.level_materials()) {
        std::string folded = c.material_display_name(m.material);
        for (char& ch : folded) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (!folded.empty()) by_name.try_emplace(folded, m.material);
    }
    // A slot swap changes every prop of the model (Everywhere), so each model slot is swapped once.
    std::set<std::pair<u64, u32>> done;
    Status status;
    for (const ui::FindHit& h : hits) {
        const std::string next = ui::replace_plain(h.entry->text, find, with);
        std::string       folded = next;
        for (char& ch : folded) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        const auto material = by_name.find(folded);
        if (material == by_name.end()) {
            result.warnings.push_back("No material named " + next + " in this level, so " + h.entry->object + " keeps " + h.entry->text + ".");
            continue;
        }
        const std::vector<ui::EditorController::PropMaterialSlot> slots = c.prop_material_slots(h.entry->actor);
        if (h.entry->slot >= slots.size() || !done.insert({slots[h.entry->slot].root, h.entry->slot}).second) continue;
        const ActorId one[] = {h.entry->actor};
        const Status  swapped = c.swap_prop_material(one, h.entry->slot, material->second, codecs::EditScope::Everywhere);
        for (const Diagnostic& d : swapped.diagnostics()) status.add(d);
        if (swapped.ok()) result.changed.push_back(handle_of_id(c, h.entry->actor));
    }
    return status;
}

// find.replace {text, with, scope}
Result<OpResult> run_replace(OpContext& ctx, const Json& args) {
    const std::optional<ui::FindScope> scope = scope_arg(args["scope"]);
    if (!scope || !args["text"].is_string() || !args["with"].is_string()) {
        return failed("E_ARGS", "find.replace: `text` and `with` are plain text; `scope` is names, models or materials");
    }
    if (*scope == ui::FindScope::All || *scope == ui::FindScope::Events) {
        return failed("E_ARGS", "find.replace: a replace changes one kind at a time, so `scope` is names, models or materials "
                                "(event names are find only)");
    }
    const std::string find = args["text"].as_string(), with = args["with"].as_string();
    std::vector<ui::FindHit> hits;
    for (const ui::FindHit& h : ui::query(ui::find_index(ctx.shell), find, *scope)) {
        if (h.replaceable()) hits.push_back(h);
    }
    OpResult result;
    result.resolved = static_cast<u32>(hits.size());
    if (hits.empty() || ctx.dry_run) return result;
    // The index can rebuild under a swap; the hits are copied out before the first edit.
    std::vector<ui::FindEntry> entries;
    for (const ui::FindHit& h : hits) entries.push_back(*h.entry);
    for (std::size_t i = 0; i < hits.size(); ++i) hits[i].entry = &entries[i];
    Status status;
    if (*scope == ui::FindScope::Names) status = replace_names(ctx.shell, hits, find, with, result);
    if (*scope == ui::FindScope::Models) status = replace_models(ctx, hits, find, with, result);
    if (*scope == ui::FindScope::Materials) status = replace_materials(ctx.shell, hits, find, with, result);
    return settle(status, std::move(result));
}

// find.rename {ids, name, start?}
Result<OpResult> run_rename(OpContext& ctx, const Json& args) {
    if (!args["name"].is_string() || args["name"].as_string().empty()) return failed("E_ARGS", "find.rename: `name` is the new name, `##` where the number goes");
    if (!args["start"].is_null() && !args["start"].is_number()) return failed("E_ARGS", "find.rename: `start` is the first number");
    const u32 start = args["start"].is_number() ? static_cast<u32>(args["start"].as_number()) : 1;
    Result<std::vector<std::string>> handles = resolve_targets(ctx, targets_of(args));
    if (!handles.has_value()) return failed_from(handles);
    Result<std::vector<ActorId>> ids = live_actors(ctx, handles.value());
    if (!ids.has_value()) return failed_from(ids);
    const std::vector<std::pair<ActorId, std::string>> renames = ui::numbered_names(ctx.shell, ids.value(), args["name"].as_string(), start);
    OpResult result;
    for (const auto& [id, name] : renames) result.changed.push_back(handle_of_id(ctx.shell, id));
    if (ctx.dry_run) return result;
    return settle(ctx.shell.rename_actors(renames, "Batch rename"), std::move(result));
}

const bool registered = [] {
    OpDef replace;
    replace.name      = "find.replace";
    replace.signature = "find.replace {text, with, scope}";
    replace.summary   = "Replaces plain text `text` (any case; no wildcards) with `with` in every object name, model name or "
                        "material name find.query lists for `scope` (names, models or materials), hidden and locked objects "
                        "included. One undo step. Names are renamed; models and materials must already be in the level, and a "
                        "hit whose new name is not is skipped with a warning. Event names are find only.";
    replace.examples  = {R"({"op":"find.replace","text":"crate","with":"barrel","scope":"names"})"};
    replace.run       = run_replace;
    register_op(std::move(replace));

    OpDef rename;
    rename.name      = "find.rename";
    rename.signature = "find.rename {ids, name, start?}";
    rename.summary   = "Batch rename: names `ids` in Scene list order, `##` in `name` replaced by the number from `start` "
                       "(default 1), zero-padded to the number of #s; a name with no # gets the number after a space. One undo step.";
    rename.examples  = {R"({"op":"find.rename","ids":"$sel","name":"Crate ##","start":1})"};
    rename.run       = run_rename;
    register_op(std::move(rename));

    ReadKindDef query;
    query.kind        = "find.query";
    query.signature   = "find.query {text, scope?, max?}";
    query.summary     = "Plain-text, any-case search over object names, model names, material names and event names (scope: "
                        "all, names, models, materials, events). Each hit has the object's id and label, the field, whether "
                        "find.replace can change it (else why_not), and hidden/locked tags: hidden and locked objects are included.";
    query.examples    = {R"({"k":"find.query","text":"door","scope":"all"})"};
    query.main_thread = true;
    query.run         = read_query;
    register_read_kind(std::move(query));
    return true;
}();

}  // namespace
}  // namespace echo::agent
