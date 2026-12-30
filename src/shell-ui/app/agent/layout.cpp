// Agent keys and ec_edit.layout (MCP_DESIGN 8.5). A layout spec is diffed against the keyed set spec:<id> and
// compiled into ordinary ops (create, pose, place, set_fields, mirror, delete, key.bind) that run in the call's one
// BatchScope, so a spec of any size is one History step, and an identical re-apply compiles to nothing.

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include <ui/agent_keys_sidecar.hpp>

#include "agent/spatial_math.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

using KeyTable = std::map<std::string, KeyEntry, std::less<>>;

struct KeyStore {
    std::string scope;
    KeyTable    table;
};

KeyStore& key_store() {
    static KeyStore store;   // main thread only, like every op
    return store;
}

// One open of one level: the document generation changes on every open, new and close, so keys never cross projects.
std::string scope_of(const ui::EditorController& c) {
    if (!c.session().is_open()) return {};
    return std::to_string(c.document_generation()) + "|" + c.session().settings().level_name;
}

const KeyTable* table_of(const OpContext& ctx) {
    const KeyStore& store = key_store();
    return store.scope == scope_of(ctx.shell) ? &store.table : nullptr;
}

// The sidecar holds the keys of live objects by nodeid, the only identity that survives a reopen; an undone object
// has no row to rebind to.
std::string agent_keys_text(const ui::EditorController& c) {
    const KeyStore& store = key_store();
    if (g_mutant_keys_not_persisted || store.table.empty() || store.scope != scope_of(c)) return {};
    Json keys = Json::array();
    for (const auto& [key, entry] : store.table) {
        const model::Actor* actor = model::find_actor(c.document(), static_cast<ActorId>(entry.actor));
        if (actor == nullptr || static_cast<u64>(actor->nodeid) != entry.nodeid) continue;
        Json row = Json::object();
        row.set("key", key);
        set_id(row, "nodeid", HexKey(entry.nodeid), IdKind::Actor);
        row.set("spec", entry.spec);
        row.set("object", entry.object);
        keys.push(std::move(row));
    }
    if (keys.size() == 0) return {};
    Json out = Json::object();
    out.set("level", c.session().settings().level_name);
    out.set("keys", std::move(keys));
    return out.dump();
}

void restore_agent_keys(ui::EditorController& c, std::string_view text) {
    const std::optional<Json> parsed = Json::parse(text);
    if (!c.session().is_open() || !parsed || (*parsed)["level"].as_string() != c.session().settings().level_name) return;
    std::unordered_map<u64, ActorId> by_nodeid;
    std::unordered_set<u64>          shared;
    for (const model::Actor& actor : c.document().actors) {
        if (!by_nodeid.try_emplace(static_cast<u64>(actor.nodeid), actor.id).second) shared.insert(static_cast<u64>(actor.nodeid));
    }
    KeyTable table;
    for (const Json& row : (*parsed)["keys"].items()) {
        const std::string& key = row["key"].as_string();
        const std::string& hex = row["nodeid"].as_string();
        u64                nodeid{};
        const auto [end, error] = std::from_chars(hex.data(), hex.data() + hex.size(), nodeid, 16);
        if (key.empty() || error != std::errc{} || end != hex.data() + hex.size()) continue;
        const auto found = by_nodeid.find(nodeid);
        // Two objects share the name: neither is provably the keyed one, so the key stays unbound.
        if (found == by_nodeid.end() || shared.contains(nodeid)) continue;
        table.insert_or_assign(key, KeyEntry{nodeid, static_cast<u32>(found->second), row["spec"].as_string(), row["object"].as_string()});
    }
    key_store() = {scope_of(c), std::move(table)};
}

// echo_agent is an OBJECT library, so every binary that links the agent installs this.
[[maybe_unused]] const bool g_key_sidecar_installed = (ui::install_agent_keys_sidecar({&agent_keys_text, &restore_agent_keys}), true);

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

constexpr f32 kSamePosM   = 1e-3f;
constexpr f32 kSameYawDeg = 0.05f;

Json op_of(const char* name) {
    Json op = Json::object();
    op.set("op", std::string(name));
    return op;
}

Json key_bind(const Json& target, const std::string& key, const std::string& spec, const std::string& object) {
    Json op = op_of("key.bind");
    op.set("id", target);
    op.set("key", key);
    op.set("spec", spec);
    op.set("object", *Json::parse(object));
    return op;
}

Json delete_key(const std::string& key) {
    Json op = op_of("delete");
    op.set("id", "key:" + key);
    op.set("confirm", true);   // MCP_DESIGN 8.10: actors in a spec: set do not count against the delete guard
    return op;
}

void push_fields(std::vector<Json>& out, const Json& target, const Json& fields) {
    for (std::size_t i = 0; i < fields.size(); ++i) {
        Json op = op_of("set_fields");
        op.set("id", target);
        op.set("component", fields.keys()[i]);
        op.set("fields", fields.items()[i]);
        out.push_back(std::move(op));
    }
}

std::string member(const std::string& stored, const char* field) {
    const std::optional<Json> j = Json::parse(stored);
    return j ? (*j)[field].dump() : std::string();
}

f32 yaw_gap(f32 a, f32 b) {
    f32 d = std::fmod(std::fabs(a - b), 360.f);
    return d > 180.f ? 360.f - d : d;
}

Status check_object(const Json& o, std::size_t i, std::set<std::string, std::less<>>& keys) {
    const std::string where = "layout.objects[" + std::to_string(i) + "]";
    if (!o.is_object()) return Status(std::vector{agent_error("E_ARGS", where + " is an object")});
    for (const std::string& k : o.keys()) {
        if (k != "key" && k != "from" && k != "at" && k != "yaw" && k != "place" && k != "fields") {
            return Status(std::vector{agent_error("E_ARGS", where + "." + k + " is not a layout field; the fields are key, from, at, yaw, place, fields")});
        }
    }
    if (!o["key"].is_string() || o["key"].as_string().empty()) return Status(std::vector{agent_error("E_ARGS", where + ".key is a non-empty string")});
    if (!keys.insert(o["key"].as_string()).second) return Status(std::vector{agent_error("E_ARGS", where + ": key " + o["key"].as_string() + " appears twice")});
    if (!o["from"].is_object() || o["from"].size() != 1) return Status(std::vector{agent_error("E_ARGS", where + ".from is a create source, e.g. {\"copy_of\":\"<handle>\"}")});
    const bool at = o.find("at") != nullptr, place = o.find("place") != nullptr;
    if (at == place) return Status(std::vector{agent_error("E_ARGS", where + " gives at:[x,y,z] or place:{...}, exactly one")});
    if (place && !o["place"].is_object()) return Status(std::vector{agent_error("E_ARGS", where + ".place is a placement relation object")});
    if (o.find("fields") && !o["fields"].is_object()) return Status(std::vector{agent_error("E_ARGS", where + ".fields is {component:{label:value}}")});
    return {};
}

void collect_anchor_keys(const Json& v, std::vector<std::string>& out) {
    if (v.is_string()) {
        if (v.as_string().starts_with("key:")) out.push_back(v.as_string().substr(4));
        return;
    }
    if (v.is_array() || v.is_object()) {
        for (const Json& item : v.items()) collect_anchor_keys(item, out);
    }
}

// The spec's objects with every object after the objects its `place` relation anchors on (spec order otherwise),
// so a re-placed anchor is posed before the objects placed against it.
Result<std::vector<std::size_t>> anchor_order(const Json& objects, std::vector<std::vector<std::string>>& anchors) {
    std::unordered_map<std::string, std::size_t> index;
    for (std::size_t i = 0; i < objects.size(); ++i) index.emplace(objects[i]["key"].as_string(), i);
    std::vector<std::vector<std::size_t>> dependents(objects.size());
    std::vector<std::size_t>              waiting(objects.size(), 0);
    anchors.assign(objects.size(), {});
    for (std::size_t i = 0; i < objects.size(); ++i) {
        std::vector<std::string> named;
        collect_anchor_keys(objects[i]["place"], named);
        for (std::string& key : named) {
            const auto it = index.find(key);
            if (it == index.end()) continue;
            if (it->second == i) return refuse<std::vector<std::size_t>>("E_ARGS", "layout: " + key + " is placed against itself");
            dependents[it->second].push_back(i);
            ++waiting[i];
            anchors[i].push_back(std::move(key));
        }
    }
    std::set<std::size_t>    ready;
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < objects.size(); ++i)
        if (waiting[i] == 0) ready.insert(i);
    while (!ready.empty()) {
        const std::size_t i = *ready.begin();
        ready.erase(ready.begin());
        order.push_back(i);
        for (std::size_t d : dependents[i])
            if (--waiting[d] == 0) ready.insert(d);
    }
    if (order.size() != objects.size()) return refuse<std::vector<std::size_t>>("E_ARGS", "layout: the place relations' key: anchors form a cycle");
    return order;
}

}  // namespace

const KeyEntry* find_key(const OpContext& ctx, std::string_view key) {
    const KeyTable* table = table_of(ctx);
    if (table == nullptr) return nullptr;
    const auto it = table->find(key);
    return it == table->end() ? nullptr : &it->second;
}

std::optional<std::string> handle_of_key(const OpContext& ctx, std::string_view key) {
    if (const auto pending = ctx.handles.keys.find(key); pending != ctx.handles.keys.end()) {
        const std::string& h = pending->second.handle;
        if (h.empty() || !actor_of_handle(ctx.shell.document(), h)) return std::nullopt;
        return h;
    }
    const KeyEntry* entry = find_key(ctx, key);
    if (entry == nullptr) return std::nullopt;
    const SceneSnapshot&     snap = ctx.current();
    // Same nodeid is only the same name: a twin, or an object made later with the freed name, is not the keyed one.
    std::optional<u32> row = snap.find_actor(entry->nodeid, static_cast<ActorId>(entry->actor));
    if (g_mutant_keys_by_nodeid) {
        const auto [first, end] = snap.nodeid_rows(entry->nodeid);
        row = first < end ? std::optional<u32>(first) : std::nullopt;
    }
    if (!row) return std::nullopt;
    const std::string& handle = snap.row(*row).handle;
    if (!g_mutant_keys_by_nodeid && actor_of_handle(ctx.shell.document(), handle) != static_cast<ActorId>(entry->actor)) return std::nullopt;
    return handle;
}

std::vector<std::pair<std::string, KeyEntry>> keys_of_spec(const OpContext& ctx, std::string_view spec) {
    std::vector<std::pair<std::string, KeyEntry>> out;
    const KeyTable* table = table_of(ctx);
    if (table == nullptr) return out;
    for (const auto& [key, entry] : *table)
        if (entry.spec == spec) out.emplace_back(key, entry);
    return out;
}

void bind_key(OpContext& ctx, std::string key, std::string handle, std::string spec, std::string object) {
    ctx.handles.keys[std::move(key)] = {std::move(handle), std::move(spec), std::move(object)};
}

void commit_keys(const OpContext& ctx) {
    if (ctx.handles.keys.empty()) return;
    KeyStore& store = key_store();
    if (const std::string scope = scope_of(ctx.shell); store.scope != scope) store = {scope, {}};
    KeyTable& table = store.table;
    for (const auto& [key, pending] : ctx.handles.keys) {
        const std::optional<ActorId> id = pending.handle.empty() ? std::nullopt : actor_of_handle(ctx.shell.document(), pending.handle);
        const model::Actor* actor = id ? model::find_actor(ctx.shell.document(), *id) : nullptr;
        if (actor == nullptr) {
            table.erase(key);
            continue;
        }
        table.insert_or_assign(key, KeyEntry{static_cast<u64>(actor->nodeid), static_cast<u32>(actor->id), pending.spec, pending.object});
    }
}

void clear_keys() { key_store() = {}; }

Result<std::vector<Json>> compile_layout(const OpContext& ctx, const Json& layout) {
    using Out = std::vector<Json>;
    if (!layout.is_object()) return refuse<Out>("E_ARGS", "layout is {spec_id, objects:[...], prune?, symmetry?}");
    if (!layout["spec_id"].is_string() || layout["spec_id"].as_string().empty()) return refuse<Out>("E_ARGS", "layout.spec_id is a non-empty string");
    const std::string spec    = layout["spec_id"].as_string();
    const Json&       objects = layout["objects"];
    if (!objects.is_array()) return refuse<Out>("E_ARGS", "layout.objects is a list");
    std::set<std::string, std::less<>> spec_keys;
    for (std::size_t i = 0; i < objects.size(); ++i) {
        if (Status s = check_object(objects[i], i, spec_keys); !s.ok()) return Result<Out>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    }
    const Json& symmetry = layout["symmetry"];
    if (!symmetry.is_null() && !symmetry.is_object()) return refuse<Out>("E_ARGS", "layout.symmetry is {mode?, swap_team?, key_suffix?, center?, plane?, strict?}");
    const std::string suffix = symmetry["key_suffix"].is_string() ? symmetry["key_suffix"].as_string() : std::string("_o");
    if (symmetry.is_object()) {
        if (suffix.empty()) return refuse<Out>("E_ARGS", "layout.symmetry.key_suffix is non-empty");
        for (const std::string& k : spec_keys) {
            if (spec_keys.contains(k + suffix)) return refuse<Out>("E_ARGS", "layout: key " + k + suffix + " is both an object and the mirror copy of " + k);
        }
    }

    std::vector<std::vector<std::string>> anchors;
    Result<std::vector<std::size_t>>      order = anchor_order(objects, anchors);
    if (!order.ok()) return Result<Out>(std::vector<Diagnostic>(order.diagnostics().begin(), order.diagnostics().end()));

    Out                                out;
    std::set<std::string, std::less<>> wanted;
    std::set<std::string, std::less<>> posed;   // keys this compile creates, moves or re-places
    const auto owned_elsewhere = [&](const std::string& key) -> std::optional<std::string> {
        const KeyEntry* e = find_key(ctx, key);
        if (e && e->spec != spec && handle_of_key(ctx, key)) return "layout " + spec + ": key " + key + " already names an object outside this spec" +
                                                                    (e->spec.empty() ? std::string() : " (spec " + e->spec + ")");
        return std::nullopt;
    };
    for (const std::size_t i : order.value()) {
        const Json&       o      = objects[i];
        const std::string key    = o["key"].as_string();
        const std::string object = o.dump();
        wanted.insert(key);
        if (std::optional<std::string> why = owned_elsewhere(key)) return refuse<Out>("E_KEY_EXISTS", *why);
        const KeyEntry*                  entry = find_key(ctx, key);
        const std::optional<std::string> live  = handle_of_key(ctx, key);
        bool recreate = live && entry && member(entry->object, "from") != o["from"].dump();
        if (recreate) out.push_back(delete_key(key));
        const bool fresh   = !live || recreate;
        const bool same    = !fresh && entry && entry->object == object && !g_mutant_layout_rediffs;
        const Json target  = fresh ? Json("$__layout" + std::to_string(i)) : Json("key:" + key);
        bool       changed = fresh;
        if (fresh) {
            Json create = op_of("create");
            create.set("from", o["from"]);
            if (o.find("at")) {
                create.set("at", o["at"]);
            } else {
                // The object starts at the relation's point anchor, if it has one, and place moves it from there.
                const Json& rel   = o["place"];
                const Json& point = rel["at"].is_array() ? rel["at"] : rel["near"];
                Json        start = Json::array();
                for (int k = 0; k < 3; ++k) start.push(point.is_array() && point.size() == 3 ? point[static_cast<std::size_t>(k)].as_number(0) : 0.0);
                create.set("at", std::move(start));
            }
            create.set("as", target.as_string());
            out.push_back(std::move(create));
            if (o["yaw"].is_number()) {
                Json pose = op_of("pose");
                pose.set("id", target);
                pose.set("yaw", o["yaw"]);
                out.push_back(std::move(pose));
            }
        } else if (o.find("at")) {
            const SceneSnapshot&     snap = ctx.current();
            const std::optional<u32> row  = snap.find_handle(*live);
            const std::optional<ActorId> id = actor_of_handle(ctx.shell.document(), *live);
            const model::Actor*      actor = id ? model::find_actor(ctx.shell.document(), *id) : nullptr;
            Vec3                     want{};
            for (int k = 0; k < 3; ++k) axis_ref(want, k) = static_cast<f32>(o["at"][static_cast<std::size_t>(k)].as_number(0));
            const bool moved  = !actor || length(actor->transform.pos - want) > kSamePosM;
            const bool turned = o["yaw"].is_number() && (!actor || yaw_gap(yaw_deg_of(actor->transform.rot), static_cast<f32>(o["yaw"].as_number())) > kSameYawDeg);
            if (moved || turned || !same || !row) {
                Json pose = op_of("pose");
                pose.set("id", target);
                pose.set("pos", o["at"]);
                if (o["yaw"].is_number()) pose.set("yaw", o["yaw"]);
                out.push_back(std::move(pose));
                changed = true;
            }
        }
        const bool anchor_moved = !g_mutant_layout_anchor_stale &&
                                  std::any_of(anchors[i].begin(), anchors[i].end(), [&](const std::string& a) { return posed.contains(a); });
        if (o.find("place") && (fresh || !same || anchor_moved)) {
            Json place = op_of("place");
            place.set("id", target);
            place.set("place", o["place"]);
            out.push_back(std::move(place));
            changed = true;
        }
        const bool fields_changed = o.find("fields") && (fresh || !entry || member(entry->object, "fields") != o["fields"].dump() || g_mutant_layout_rediffs);
        if (fields_changed) push_fields(out, target, o["fields"]);
        if (fresh || !same) out.push_back(key_bind(target, key, spec, object));
        if (changed) posed.insert(key);

        if (!symmetry.is_object()) continue;
        const std::string twin = key + suffix;
        wanted.insert(twin);
        if (std::optional<std::string> why = owned_elsewhere(twin)) return refuse<Out>("E_KEY_EXISTS", *why);
        const std::string                twin_object = "[" + object + "," + symmetry.dump() + "]";
        const KeyEntry*                  twin_entry  = find_key(ctx, twin);
        const std::optional<std::string> twin_live   = handle_of_key(ctx, twin);
        Json mirror = op_of("mirror");
        mirror.set("ids", target);
        for (const char* k : {"mode", "swap_team", "center", "plane", "strict"})
            if (symmetry.find(k)) mirror.set(k, symmetry[k]);
        const bool twin_fresh = !twin_live || recreate;
        if (twin_fresh) {
            if (twin_live) out.push_back(delete_key(twin));
            const std::string copy = "$__layout" + std::to_string(i) + "_twin";
            mirror.set("as", copy);
            out.push_back(std::move(mirror));
            out.push_back(key_bind(Json(copy), twin, spec, twin_object));
        } else if (changed || !twin_entry || twin_entry->object != twin_object || g_mutant_layout_rediffs) {
            mirror.set("onto", "key:" + twin);
            out.push_back(std::move(mirror));
            if (fields_changed) push_fields(out, Json("key:" + twin), o["fields"]);
            out.push_back(key_bind(Json("key:" + twin), twin, spec, twin_object));
        }
    }

    if (layout["prune"].as_bool(false)) {
        for (const auto& [key, entry] : keys_of_spec(ctx, spec)) {
            if (wanted.contains(key)) continue;
            if (handle_of_key(ctx, key)) out.push_back(delete_key(key));
            Json drop = op_of("key.bind");
            drop.set("key", key);
            drop.set("drop", true);
            out.push_back(std::move(drop));
        }
    }
    return out;
}

}  // namespace echo::agent
