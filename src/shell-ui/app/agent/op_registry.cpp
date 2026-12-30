#include "op_registry.hpp"
#include "bridge.hpp"
#include "entity_registry.hpp"
#include "spatial_math.hpp"
#include <ui/names.hpp>
#include <echo/persistence/edit_ops.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <numeric>
#include <set>
#include <unordered_set>
#include <utility>

namespace echo::agent {

std::optional<std::string> object_handle(const KeyText& handle) {
    if (const std::optional<std::string_view> text = handle.text_form()) return std::string(*text);
    return std::nullopt;
}

namespace {

struct Registries {
    std::vector<OpDef>        ops;
    std::vector<CreateSource> sources;
    std::vector<ReadKindDef>  reads;
    GraphsCompiler            graphs;
    GraphsVerdicts            verdicts;
    TemplateServices          templates;
    std::vector<Diagnostic>   diagnostics;
};

Registries& registries() {
    static Registries r;
    return r;
}

template <class T, class Key>
bool already(const std::vector<T>& list, Key key, const std::string& name) {
    return std::any_of(list.begin(), list.end(), [&](const T& t) { return t.*key == name; });
}

bool glob_match(std::string_view pattern, std::string_view text) {
    std::size_t p = 0, t = 0, star = std::string_view::npos, resume = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star   = p++;
            resume = t;
        } else if (p < pattern.size() && pattern[p] == text[t]) {
            ++p;
            ++t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

template <class T = std::vector<std::string>>
Result<T> fail(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

std::string folded(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::size_t edit_distance(std::string_view a, std::string_view b) {
    std::vector<std::size_t> row(b.size() + 1);
    std::iota(row.begin(), row.end(), std::size_t{0});
    for (std::size_t i = 0; i < a.size(); ++i) {
        std::size_t diagonal = std::exchange(row[0], i + 1);
        for (std::size_t j = 0; j < b.size(); ++j) {
            const std::size_t replaced = diagonal + (a[i] != b[j]);
            diagonal = row[j + 1];
            row[j + 1] = std::min({replaced, diagonal + 1, row[j] + 1});
        }
    }
    return row.back();
}

// The name the user or an assistant gave an object; the object itself keeps the name it came with.
std::string_view given_name(const ui::EditorController& c, const model::Actor& actor) {
    const auto label = c.editor_labels().find(static_cast<u64>(actor.nodeid));
    return label == c.editor_labels().end() ? std::string_view{} : std::string_view(label->second);
}

// "; the nearest names are $plate0, plate_a": what this call bound and the map's objects. Empty when none is close.
std::string nearest_names(const OpContext& ctx, std::string_view wanted) {
    const std::string sought = folded(wanted);
    if (sought.empty()) return {};
    std::set<std::pair<std::size_t, std::string>> near;
    const auto offer = [&](std::string_view name, std::string shown) {
        const std::string candidate = folded(name);
        if (candidate.empty()) return;
        const bool        within = candidate.size() >= 3 && sought.size() >= 3 && (candidate.find(sought) != std::string::npos || sought.find(candidate) != std::string::npos);
        const std::size_t distance = edit_distance(sought, candidate);
        if (within || distance <= std::max<std::size_t>(1, sought.size() / 3)) near.emplace(within ? std::min<std::size_t>(distance, 1) : distance, std::move(shown));
    };
    for (const auto& [name, result] : ctx.handles.bound) offer(name, "$" + name);
    for (const model::Actor& a : ctx.shell.document().actors) {
        const std::string_view given = given_name(ctx.shell, a);
        const std::string_view name = given.empty() ? std::string_view(a.name) : given;
        offer(name, std::string(name));
    }
    std::string out;
    std::size_t shown = 0;
    for (const auto& [distance, name] : near) {
        if (++shown > 3) break;
        out += (out.empty() ? "; the nearest names are " : ", ") + name;
    }
    return out;
}

bool is_value_path(std::string_view path) {
    return path.starts_with(".bounds") || path.starts_with(".center") || path.starts_with(".value");
}

// B1: a bound handle may name an object a later op of the same batch deleted.
// A bound op's handles as object handles; a keyed one names no object, so it is gone as a deleted object is.
Result<std::vector<std::string>> alive(const OpContext& ctx, std::string_view ref, std::span<const KeyText> bound) {
    std::vector<std::string> handles;
    handles.reserve(bound.size());
    for (const KeyText& h : bound) {
        std::optional<std::string> handle = object_handle(h);
        if (!handle) return fail("E_TARGET_GONE", std::string(ref) + " names an object deleted earlier in this batch");
        handles.push_back(std::move(*handle));
    }
    if (g_mutant_skip_liveness) return handles;
    if (actors_of_handles(ctx.shell.document(), handles).size() != handles.size()) {
        return fail("E_TARGET_GONE", std::string(ref) + " names an object deleted earlier in this batch");
    }
    return handles;
}

Result<std::vector<std::string>> match_selector(const OpContext& ctx, const Json& selector, std::string_view label, u32 max_default) {
    const Json& where = selector.find("where") ? selector["where"] : selector;
    const u32   max   = selector["max"].is_number() ? static_cast<u32>(selector["max"].as_number()) : max_default;
    const Json& name  = where["name"];
    const Json& near  = where["near"];
    // Any other term (kind, region, box, ...) is find's `where` grammar, matched as find matches it.
    const bool grammar = where.is_object() && std::ranges::any_of(where.keys(), [](const std::string& k) { return k != "name" && k != "near" && k != "max"; });
    std::optional<EntityScope> scope;
    if (grammar) {
        Json terms = Json::object();
        for (const std::string& k : where.keys())
            if (k != "name" && k != "near" && k != "max") terms.set(k, where[k]);
        Result<EntityScope> parsed = entity_scope(&ctx.shell, ctx.current(), terms);
        if (!parsed.ok()) {
            const Diagnostic& d = parsed.diagnostics().front();
            return fail("E_SELECTOR_INVALID", std::string(label) + ": " + d.message);
        }
        scope = std::move(parsed.value());
    } else if (!name.is_string() && !near.is_object()) {
        return fail("E_SELECTOR_INVALID", std::string(label) + ": `where` needs a term: name, near, or find's where grammar "
                                                               "(kind, region, box, ...)");
    }
    Vec3  centre{};
    float radius = 0;
    if (near.is_object()) {
        const Json& at = near["at"];
        if (!at.is_array() || at.size() != 3 || !near["r"].is_number()) return fail("E_SELECTOR_INVALID", std::string(label) + ": near needs at:[x,y,z] and r");
        centre = {static_cast<f32>(at[std::size_t{0}].as_number()), static_cast<f32>(at[1].as_number()), static_cast<f32>(at[2].as_number())};
        radius = static_cast<float>(near["r"].as_number());
    }
    std::vector<const model::Actor*> hits;
    for (const model::Actor& a : ctx.shell.document().actors) {
        if (g_mutant_selector_on_before && std::none_of(ctx.before.rows().begin(), ctx.before.rows().end(),
                                                        [&](const ActorRow& r) { return r.id == a.id; })) continue;
        if (scope && !scope->has_actor(a.id)) continue;
        if (name.is_string() && !glob_match(name.as_string(), a.name)) continue;
        if (near.is_object()) {
            const float dx = a.transform.pos.x - centre.x, dy = a.transform.pos.y - centre.y, dz = a.transform.pos.z - centre.z;
            if (dx * dx + dy * dy + dz * dz > radius * radius) continue;
        }
        hits.push_back(&a);
    }
    if (hits.empty()) return fail("E_SELECTOR_EMPTY", std::string(label) + " matched nothing");
    if (hits.size() > max) {
        return fail("E_SELECTOR_TOO_BROAD", std::string(label) + " matched " + std::to_string(hits.size()) + " objects, over its max of " +
                                                std::to_string(max) + "; narrow it or raise max");
    }
    std::sort(hits.begin(), hits.end(), [](const model::Actor* a, const model::Actor* b) { return a->nodeid < b->nodeid; });
    std::vector<std::string> out;
    out.reserve(hits.size());
    for (const model::Actor* a : hits) out.push_back(handle_of(*a));
    return out;
}

Result<std::vector<std::string>> resolve_ref(const OpContext& ctx, std::string_view ref, u32 max_default) {
    const std::size_t cut  = ref.find_first_of(".[", 1);
    const std::string name(ref.substr(1, cut == std::string_view::npos ? std::string_view::npos : cut - 1));
    const std::string_view path = cut == std::string_view::npos ? std::string_view{} : ref.substr(cut);
    Handles& h = ctx.handles;
    if (is_value_path(path)) return fail("E_REF_PATH", std::string(ref) + " is a value (a number or [x,y,z]), not a target");
    if (name == "sel" && path.empty()) {
        std::vector<std::string> out;
        for (ActorId id : h.selection) {
            const model::Actor* a = model::find_actor(ctx.shell.document(), id);
            if (a != nullptr) out.push_back(handle_of(*a));
            else if (!g_mutant_skip_liveness) return fail("E_TARGET_GONE", "$sel: a selected object was deleted earlier in this batch");
        }
        return out;
    }
    if (h.failed.contains(name)) return fail("E_REF_FAILED", std::string(ref) + " names an op that failed");
    if (const auto sel = h.selectors.find(name); sel != h.selectors.end() && path.empty()) {
        Result<std::vector<std::string>> hits = match_selector(ctx, sel->second, ref, max_default);
        if (hits.ok()) h.resolved[name] = static_cast<u32>(hits.value().size());
        return hits;
    }
    const auto bound = h.bound.find(name);
    if (bound == h.bound.end()) {
        return fail("E_REF_UNBOUND", std::string(ref) + " is not bound by an earlier op's `as`" + nearest_names(ctx, name));
    }
    const OpResult& r = bound->second;
    if (path.empty()) {
        if (!r.added.empty()) return alive(ctx, ref, std::span(r.added).first(1));
        if (!r.changed.empty()) return alive(ctx, ref, std::span(r.changed).first(1));
        return fail("E_REF_EMPTY", std::string(ref) + " added and changed nothing");
    }
    const std::vector<KeyText>* list = nullptr;
    std::string_view                rest;
    if (path.starts_with(".added")) {
        list = &r.added;
        rest = path.substr(6);
    } else if (path.starts_with(".changed")) {
        list = &r.changed;
        rest = path.substr(8);
    } else {
        return fail("E_REF_PATH", std::string(ref) + ": a target takes $name, $name.added, $name.added[i] or $name.changed");
    }
    if (rest.empty()) return alive(ctx, ref, *list);
    std::size_t index = 0;
    if (rest.size() < 3 || rest.front() != '[' || rest.back() != ']' ||
        std::from_chars(rest.data() + 1, rest.data() + rest.size() - 1, index).ec != std::errc{}) {
        return fail("E_REF_PATH", std::string(ref) + ": bad index");
    }
    if (index >= list->size()) return fail("E_REF_PATH", std::string(ref) + ": index past the " + std::to_string(list->size()) + " entries");
    return alive(ctx, ref, std::span(*list).subspan(index, 1));
}

Json vec_json(const Vec3& v) {
    Json a = Json::array();
    a.push(static_cast<double>(v.x));
    a.push(static_cast<double>(v.y));
    a.push(static_cast<double>(v.z));
    return a;
}

// Walks ".key", ".x|.y|.z" (of an [x,y,z]) and "[i]" steps of `rest` into `value`.
Result<Json> descend(Json value, std::string_view rest, std::string_view ref) {
    while (!rest.empty()) {
        Json next;
        if (rest.front() == '.') {
            const std::size_t end = rest.find_first_of(".[", 1);
            const std::string key(rest.substr(1, end == std::string_view::npos ? std::string_view::npos : end - 1));
            rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end);
            if (value.is_array() && value.size() == 3 && (key == "x" || key == "y" || key == "z")) {
                next = value[static_cast<std::size_t>(key[0] - 'x')];
            } else if (value.find(key) != nullptr) {
                next = value[key];
            } else {
                return fail<Json>("E_REF_PATH", std::string(ref) + ": no \"" + key + "\" there");
            }
        } else if (rest.front() == '[') {
            const std::size_t close = rest.find(']');
            std::size_t       index = 0;
            if (close == std::string_view::npos || std::from_chars(rest.data() + 1, rest.data() + close, index).ec != std::errc{} ||
                !value.is_array() || index >= value.size()) {
                return fail<Json>("E_REF_PATH", std::string(ref) + ": bad index");
            }
            next = value[index];
            rest = rest.substr(close + 1);
        } else {
            return fail<Json>("E_REF_PATH", std::string(ref) + ": bad path");
        }
        value = std::move(next);
    }
    return value;
}

Result<Json> value_of_ref(const OpContext& ctx, std::string_view ref, std::size_t cut) {
    const std::string      name(ref.substr(1, cut - 1));
    const std::string_view path = ref.substr(cut);
    if (ctx.handles.failed.contains(name)) return fail<Json>("E_REF_FAILED", std::string(ref) + " names an op that failed");
    const auto bound = ctx.handles.bound.find(name);
    if (bound == ctx.handles.bound.end()) return fail<Json>("E_REF_UNBOUND", std::string(ref) + " is not bound by an earlier op's `as`");
    const OpResult& r = bound->second;
    if (path.starts_with(".value")) {
        std::optional<Json> value = r.value_json ? Json::parse(*r.value_json) : std::nullopt;
        if (!value) return fail<Json>("E_REF_PATH", std::string(ref) + ": that op returned no value");
        return descend(std::move(*value), path.substr(6), ref);
    }
    const KeyText* bound_primary = !r.added.empty() ? &r.added.front() : !r.changed.empty() ? &r.changed.front() : nullptr;
    if (bound_primary == nullptr) return fail<Json>("E_REF_EMPTY", std::string(ref) + " added and changed nothing");
    const std::optional<std::string> primary = object_handle(*bound_primary);
    if (!primary) return fail<Json>("E_TARGET_GONE", std::string(ref) + " names an object deleted earlier in this batch");
    const SceneSnapshot&     snap = g_mutant_values_from_before ? ctx.before : ctx.current();
    const std::optional<u32> row  = actor_of_handle(ctx.shell.document(), *primary) ? snap.find_handle(*primary) : std::nullopt;
    if (!row) return fail<Json>("E_TARGET_GONE", std::string(ref) + " names an object deleted earlier in this batch");
    const Aabb& box = snap.row(*row).bounds;
    if (path.starts_with(".bounds")) {
        Json b = Json::object();
        b.set("min", vec_json(box.lo));
        b.set("max", vec_json(box.hi));
        return descend(std::move(b), path.substr(7), ref);
    }
    return descend(vec_json(center_of(box)), path.substr(7), ref);
}

Result<Json> substitute(const OpContext& ctx, const Json& j, bool top) {
    if (j.is_string()) {
        const std::string& s   = j.as_string();
        const std::size_t  cut = s.size() > 1 && s[0] == '$' ? s.find_first_of(".[", 1) : std::string::npos;
        if (cut != std::string::npos && is_value_path(std::string_view(s).substr(cut))) return value_of_ref(ctx, s, cut);
        return j;
    }
    if (!j.is_array() && !j.is_object()) return j;
    Json out = j.is_array() ? Json::array() : Json::object();
    for (std::size_t i = 0; i < j.size(); ++i) {
        const bool keep = top && j.is_object() && j.keys()[i] == "as";
        Result<Json> v = keep ? Result<Json>(j.items()[i]) : substitute(ctx, j.items()[i], false);
        if (!v.ok()) return v;
        if (j.is_array()) out.push(std::move(v.value()));
        else out.set(j.keys()[i], std::move(v.value()));
    }
    return out;
}

Result<std::vector<std::string>> resolve_one(const OpContext& ctx, const Json& target, u32 max_default) {
    if (target.is_object()) return match_selector(ctx, target, "selector", max_default);
    if (!target.is_string()) return fail("E_TARGET_INVALID", "A target is a handle, nodeid, name, $ref or selector object");
    const std::string& s = target.as_string();
    if (s.starts_with("$")) return resolve_ref(ctx, s, max_default);
    if (s.starts_with("key:")) {
        if (std::optional<std::string> h = handle_of_key(ctx, std::string_view(s).substr(4))) return std::vector<std::string>{*h};
        return fail("E_TARGET_UNKNOWN", s + " names no live object in the open level");
    }
    if (handle_kind(s) == HandleKind::Actor) {
        if (!actor_of_handle(ctx.shell.document(), s)) return fail("E_TARGET_UNKNOWN", s + " names no object in the open level");
        return std::vector<std::string>{s};
    }
    u64  nodeid = 0;
    const bool hex = s.starts_with("0x") || s.starts_with("0X");
    const char* first = s.data() + (hex ? 2 : 0);
    const std::optional<u64> unnamed = ui::resolve_unnamed(s);   // the name the agent was shown (FWR-79)
    if (unnamed) nodeid = *unnamed;
    const bool numeric = unnamed.has_value()
                         || (!s.empty() && std::from_chars(first, s.data() + s.size(), nodeid, hex ? 16 : 10).ptr == s.data() + s.size());
    std::vector<std::string> out;
    for (const model::Actor& a : ctx.shell.document().actors) {
        if ((numeric && static_cast<u64>(a.nodeid) == nodeid) || a.name == s || (!s.empty() && given_name(ctx.shell, a) == s)) out.push_back(handle_of(a));
    }
    if (out.empty()) {
        // An object's id is the hash of its name in the game, which the map may not spell out.
        const u64 id = numeric ? nodeid : static_cast<u64>(rad_hash(s));
        const u64 named = persist::actor_of_alias(ctx.shell.document(), id).value_or(id);
        for (const model::Actor& a : ctx.shell.document().actors) {
            if (static_cast<u64>(a.nodeid) == named) return std::vector<std::string>{handle_of(a)};
        }
        return fail("E_TARGET_UNKNOWN", s + " names no object in the open level" +
                                            (numeric ? "; list its objects with ec_read {\"k\":\"find\"}" : nearest_names(ctx, s)));
    }
    if (out.size() > 1) {
        std::string places;   // a refusal's text shows no handles, so the objects are told apart by where they stand
        for (std::size_t i = 0; i < std::min<std::size_t>(out.size(), 5); ++i) {
            const model::Actor* actor = model::find_actor(ctx.shell.document(), *actor_of_handle(ctx.shell.document(), out[i]));
            const Vec3&         at = actor->transform.pos;
            char                place[96];
            std::snprintf(place, sizeof place, "[%.1f,%.1f,%.1f]", at.x, at.y, at.z);
            places += (i == 0 ? " at " : ", ") + std::string(place);
        }
        return fail("E_TARGET_AMBIGUOUS", s + " names " + std::to_string(out.size()) + " objects," + places + (out.size() > 5 ? ", ..." : "") +
                                              "; use the handle ec_read {\"k\":\"find\"} gives for the one you mean");
    }
    return out;
}

}  // namespace

Diagnostic agent_error(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code     = std::move(code);
    d.message  = std::move(message);
    return d;
}

const SceneSnapshot& OpContext::current() const {
    if (deltas != nullptr) {
        // A publish inside the batch (only the snapshot must-fail does one) took the deltas this base needs.
        if (current_ && deltas->size() < deltas_at_) {
            current_   = build_snapshot(shell, before.ver, live);
            deltas_at_ = deltas->size();
            return *current_;
        }
        if (!current_ || deltas_at_ != deltas->size()) {
            const std::span<const model::SceneDelta> fresh(deltas->data() + (current_ ? deltas_at_ : 0), deltas->data() + deltas->size());
            const DocumentRowSource source(shell.document(), live, editor_handles(), before.ver, &shell);
            const SceneSnapshot&    base = current_ ? *current_ : before;
            const ChangeEntry*      last = base.changes().empty() ? nullptr : base.changes().back().get();
            current_   = with_deltas(base, fresh, source);
            deltas_at_ = deltas->size();
            if (!current_->changes().empty() && current_->changes().back().get() != last) changes_since_before.fold(*current_->changes().back());
        }
        return *current_;
    }
    if (!current_ || current_at_ != ops_run) {
        current_    = build_snapshot(shell, before.ver);
        current_at_ = ops_run;
    }
    return *current_;
}

void register_op(OpDef def) {
    Registries& r = registries();
    if (already(r.ops, &OpDef::name, def.name)) {
        r.diagnostics.push_back(agent_error("E_OP_DUPLICATE", "ec_edit op " + def.name + " is registered twice"));
        return;
    }
    r.ops.push_back(std::move(def));
}

std::span<const OpDef> ops() { return registries().ops; }

const OpDef* find_op(std::string_view name) {
    for (const OpDef& d : registries().ops) {
        if (d.name == name) return &d;
    }
    return nullptr;
}

std::vector<Diagnostic> registry_diagnostics() { return registries().diagnostics; }

void register_create_source(CreateSource source) {
    Registries& r = registries();
    if (already(r.sources, &CreateSource::key, source.key)) {
        r.diagnostics.push_back(agent_error("E_OP_DUPLICATE", "create source " + source.key + " is registered twice"));
        return;
    }
    r.sources.push_back(std::move(source));
}

std::span<const CreateSource> create_sources() { return registries().sources; }

void register_read_kind(ReadKindDef def) {
    Registries& r = registries();
    if (already(r.reads, &ReadKindDef::kind, def.kind)) {
        r.diagnostics.push_back(agent_error("E_OP_DUPLICATE", "ec_read kind " + def.kind + " is registered twice"));
        return;
    }
    r.reads.push_back(std::move(def));
}

std::span<const ReadKindDef> read_kinds() { return registries().reads; }

const ReadKindDef* find_read_kind(std::string_view kind) {
    for (const ReadKindDef& d : registries().reads) {
        if (d.kind == kind) return &d;
    }
    return nullptr;
}

void register_graphs_compiler(GraphsCompiler compiler) { registries().graphs = std::move(compiler); }
const GraphsCompiler& graphs_compiler() { return registries().graphs; }
void register_graphs_verdicts(GraphsVerdicts verdicts) { registries().verdicts = std::move(verdicts); }
const GraphsVerdicts& graphs_verdicts() { return registries().verdicts; }

void set_template_services(TemplateServices services) { registries().templates = std::move(services); }
const TemplateServices& template_services() { return registries().templates; }

Result<std::vector<std::string>> resolve_targets(const OpContext& ctx, const Json& ids, u32 max_default) {
    std::vector<std::string>        out;
    std::unordered_set<std::string> taken;
    const auto add = [&](const Json& one) -> Status {
        Result<std::vector<std::string>> r = resolve_one(ctx, one, max_default);
        if (!r.ok()) return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
        for (std::string& h : r.value()) {
            if (taken.insert(h).second) out.push_back(std::move(h));
        }
        return {};
    };
    if (ids.is_array()) {
        // Thousands of handles are looked up in one pass; whatever isn't a live object's handle takes the way of a single one.
        std::vector<std::string> handles;
        for (const Json& one : ids.items())
            if (one.is_string() && handle_kind(one.as_string()) == HandleKind::Actor) handles.push_back(one.as_string());
        const bool all_live = handles.size() == ids.items().size() && actors_of_handles(ctx.shell.document(), handles).size() == handles.size();
        if (all_live) {
            for (std::string& h : handles)
                if (taken.insert(h).second) out.push_back(std::move(h));
        }
        for (const Json& one : all_live ? std::span<const Json>{} : std::span<const Json>(ids.items())) {
            if (Status s = add(one); !s.ok()) return Result<std::vector<std::string>>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
        }
    } else if (Status s = add(ids); !s.ok()) {
        return Result<std::vector<std::string>>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    }
    if (out.empty()) return fail("E_TARGET_EMPTY", "The op names no targets");
    return out;
}

std::vector<ActorId> actors_of(const ui::EditorController& c, std::span<const std::string> handles) {
    return actors_of_handles(c.document(), handles);
}

Result<std::vector<ActorId>> live_actors(const OpContext& ctx, std::span<const std::string> handles) {
    std::vector<ActorId> ids = actors_of_handles(ctx.shell.document(), handles);
    if (ids.size() != handles.size() && !g_mutant_skip_liveness) {
        return fail<std::vector<ActorId>>("E_TARGET_GONE", "A target was deleted earlier in this batch");
    }
    return ids;
}

Result<Json> resolve_values(const OpContext& ctx, const Json& op) { return substitute(ctx, op, true); }

}  // namespace echo::agent
