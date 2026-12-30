#include <echo/scripting/target_sets.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <numeric>
#include <unordered_set>

#define NOMINMAX
#include <windows.h>

#include <echo/document-model/document.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::script {
namespace {

std::atomic<detail::TargetSetMutant> g_mutant{detail::TargetSetMutant::None};
std::atomic<bool> g_tset_disabled{[] {
    char v[4]{};
    return GetEnvironmentVariableA("ECHO_TSET_DISABLED", v, sizeof v) == 1 && v[0] == '1';
}()};

bool mutant(detail::TargetSetMutant m) { return g_mutant.load(std::memory_order_relaxed) == m; }

Diagnostic diag(Severity severity, std::string code, std::string message) {
    return Diagnostic{severity, std::move(code), std::move(message), {}, {}};
}

std::string plural(std::size_t n, std::string_view one, std::string_view many) {
    return std::to_string(n) + " " + std::string(n == 1 ? one : many);
}

class DocTargetSource final : public TargetSource {
public:
    explicit DocTargetSource(const model::Document& doc) : lights_(runtime_lights_of(doc)) {}
    ExpandMode mode() const override { return ExpandMode::Check; }
    std::span<const LightTarget> runtime_lights() const override { return lights_; }
    std::optional<std::array<f32, 4>> authored_value(u64, u64) const override { return std::nullopt; }

private:
    std::vector<LightTarget> lights_;
};

std::optional<std::filesystem::path> find_rules_file() {
    wchar_t exe[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) {
        const std::filesystem::path beside = std::filesystem::path(exe).parent_path() / "script" / "scripts" / "target_sets.tsv";
        if (std::filesystem::exists(beside)) return beside;
    }
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::current_path(ec);
    for (int up = 0; up < 8 && !dir.empty(); ++up, dir = dir.parent_path()) {
        if (std::filesystem::exists(dir / "data" / "scripts" / "target_sets.tsv")) return dir / "data" / "scripts" / "target_sets.tsv";
        if (dir == dir.parent_path()) break;
    }
    return std::nullopt;
}

std::mutex  g_rules_mutex;
ExpandRules g_rules;
bool        g_rules_loaded{};

// The lights the "lights_max" rule keeps, strongest first by influence, then back in document order.
std::vector<LightTarget> strongest(std::span<const LightTarget> lights, std::size_t keep) {
    if (keep == 0 || keep >= lights.size()) return {lights.begin(), lights.end()};
    std::vector<std::size_t> order(lights.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        if (lights[a].directional != lights[b].directional) return lights[a].directional;
        return lights[a].influence > lights[b].influence;
    });
    order.resize(keep);
    std::sort(order.begin(), order.end());
    std::vector<LightTarget> out;
    for (const std::size_t i : order) out.push_back(lights[i]);
    return out;
}

std::vector<LightTarget> lights_for_expansion(const TargetSource& src, const ExpandRules& rules) {
    if (mutant(detail::TargetSetMutant::LightsAtCreate)) {
        static const std::vector<LightTarget> first = strongest(src.runtime_lights(), rules.lights_max);
        return first;
    }
    return strongest(src.runtime_lights(), rules.lights_max);
}

f32 restore_scale(const TargetSet& set, const ExpandRules& rules) {
    if (set.restore_scale) return *set.restore_scale;
    if (mutant(detail::TargetSetMutant::ScaleFrozenAtCreate)) {
        static const f32 frozen = rules.light_restore_scale;
        return frozen;
    }
    return rules.light_restore_scale;
}

u64 real_bits(f32 v) { return std::bit_cast<u32>(v); }

PinType field_type(TargetField f) {
    switch (f) {
    case TargetField::LightId:
    case TargetField::Material:
    case TargetField::Parameter: return PinType::Symbol;
    case TargetField::Actor:     return PinType::Actor;
    default:                     return PinType::Real;
    }
}

struct Target {
    const LightTarget*  light{};
    const ObjectRow*    row{};
    std::array<f32, 4>  restore{};
};

void bind_literal(GraphNode& n, const TargetBinding& b, const Target& t, f32 scale) {
    if (b.field == TargetField::Actor) {
        if (t.row != nullptr) n.literals[b.port] = t.row->actor;
        return;
    }
    u64 bits = 0;
    switch (b.field) {
    case TargetField::LightId:       bits = t.light ? t.light->engine_id : 0; break;
    case TargetField::LightRestoreX: bits = real_bits(t.light ? t.light->colour_linear[0] * scale : 0.f); break;
    case TargetField::LightRestoreY: bits = real_bits(t.light ? t.light->colour_linear[1] * scale : 0.f); break;
    case TargetField::LightRestoreZ: bits = real_bits(t.light ? t.light->colour_linear[2] * scale : 0.f); break;
    case TargetField::Material:      bits = t.row ? t.row->material : 0; break;
    case TargetField::Parameter:     bits = t.row ? t.row->parameter : 0; break;
    case TargetField::RestoreX:      bits = real_bits(t.restore[0]); break;
    case TargetField::RestoreY:      bits = real_bits(t.restore[1]); break;
    case TargetField::RestoreZ:      bits = real_bits(t.restore[2]); break;
    case TargetField::RestoreW:      bits = real_bits(t.restore[3]); break;
    case TargetField::Actor:         break;
    }
    Literal& lit = n.literals[b.port];
    if (lit.type == PinType{} && lit.bits == 0 && lit.text.empty()) lit.type = field_type(b.field);
    lit.bits = bits;
}

// Stable across runs, so the TU (and the cache entry) is the same build after build.
u32 copy_id_for(const AuthoredGraph& g, u32 unit, std::string_view set, std::size_t k, const std::unordered_set<u32>& taken) {
    const std::string key = std::to_string(unit) + "/" + std::string(set) + "/" + std::to_string(k);
    for (u64 salt = 0;; ++salt) {
        const u32 id = static_cast<u32>(rad_hash_seeded(~0ull - salt, key));
        if (id != 0 && !taken.contains(id) && g.node(id) == nullptr) return id;
    }
}

// Zero targets in Ship: the unit goes, and whatever ran into it runs straight on to what followed it.
void remove_unit(AuthoredGraph& g, u32 unit) {
    if (!mutant(detail::TargetSetMutant::NoRelink)) {
        std::vector<ExecLink> into, out_of;
        for (const ExecLink& l : g.links) {
            if (l.to == unit) into.push_back(l);
            if (l.from == unit) out_of.push_back(l);
        }
        for (const ExecLink& in : into) {
            for (const ExecLink& out : out_of) g.links.push_back({in.from, in.exit, out.to});
        }
    }
    const u32 ids[] = {unit};
    if (Edit e = remove_nodes(g, ids); e.graph) g = std::move(*e.graph);
}

}  // namespace

void detail::set_target_set_mutant(TargetSetMutant m) noexcept { g_mutant = m; }
detail::TargetSetMutant detail::target_set_mutant() noexcept { return g_mutant; }
void detail::set_tset_disabled(bool off) noexcept { g_tset_disabled = off; }
bool detail::tset_disabled() noexcept { return g_tset_disabled; }

std::vector<LightTarget> runtime_lights_of(const model::Document& doc) {
    std::vector<LightTarget> out;
    out.reserve(doc.lights.size());
    for (const model::SceneLight& light : doc.lights) {
        if (model::use_of(light) == model::LightUse::BakedOnly) continue;
        const model::LightFields f = model::read_fields(light);
        const f32 brightest = std::max({f.colour_linear.r, f.colour_linear.g, f.colour_linear.b});
        out.push_back({model::light_engine_id(light), light.name, {f.colour_linear.r, f.colour_linear.g, f.colour_linear.b},
                       f.range * f.range * f.intensity * brightest, f.kind == LightKind::Directional});
    }
    return out;
}

std::unique_ptr<TargetSource> doc_target_source(const model::Document& doc) { return std::make_unique<DocTargetSource>(doc); }

Result<ExpandRules> load_expand_rules(const std::filesystem::path& tsv) {
    std::ifstream in(tsv);
    if (!in) return std::vector{diag(Severity::Blocking, "SCR.SET.RULES", "The target-set rules " + echo::path_utf8(tsv) + " cannot be opened.")};
    ExpandRules rules;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::size_t tab = line.find('\t');
        const std::string key = line.substr(0, tab);
        const std::string value = tab == std::string::npos ? std::string() : line.substr(tab + 1);
        if (key == "unsupported_path") {
            const std::size_t gap = value.find('\t');
            const std::string name = value.substr(0, gap);
            const std::string reason = gap == std::string::npos ? std::string() : value.substr(gap + 1);
            const ModelPath path = name == "model" ? ModelPath::Model : name == "instance_model" ? ModelPath::InstanceModel
                                 : name == "twin" ? ModelPath::Twin : ModelPath::None;
            if (path == ModelPath::None || reason.empty()) {
                return std::vector{diag(Severity::Blocking, "SCR.SET.RULES", echo::path_utf8(tsv) + ": 'unsupported_path' needs model, instance_model or twin and a reason, not '" + value + "'.")};
            }
            rules.unsupported_paths.emplace_back(path, reason);
            continue;
        }
        char* end = nullptr;
        const double number = std::strtod(value.c_str(), &end);
        if (value.empty() || end == value.c_str() || *end != '\0' || number < 0) {
            return std::vector{diag(Severity::Blocking, "SCR.SET.RULES", echo::path_utf8(tsv) + ": '" + key + "' needs a number, not '" + value + "'.")};
        }
        if (key == "max_nodes") rules.max_nodes = static_cast<std::size_t>(number);
        else if (key == "shard_max_nodes") rules.shard_max_nodes = static_cast<std::size_t>(number);
        else if (key == "lights_max") rules.lights_max = static_cast<std::size_t>(number);
        else if (key == "light_restore_scale") rules.light_restore_scale = static_cast<f32>(number);
        else return std::vector{diag(Severity::Blocking, "SCR.SET.RULES", echo::path_utf8(tsv) + " has an unknown rule '" + key + "'.")};
    }
    return rules;
}

const ExpandRules& expand_rules() {
    std::lock_guard lock(g_rules_mutex);
    if (!g_rules_loaded) {
        g_rules_loaded = true;
        if (const auto file = find_rules_file()) {
            if (Result<ExpandRules> loaded = load_expand_rules(*file); loaded.has_value()) g_rules = loaded.value();
        }
    }
    return g_rules;
}

void set_expand_rules(const ExpandRules& rules) {
    std::lock_guard lock(g_rules_mutex);
    g_rules = rules;
    g_rules_loaded = true;
}

bool in_shard(const TargetSet& set, std::size_t index) {
    if (!set.shard || set.shard->second == 0) return true;
    const std::size_t at = index % set.shard->second;
    return at == set.shard->first || (mutant(detail::TargetSetMutant::ShardOverlap) && at < set.shard->first);
}

std::vector<std::size_t> shard_lights(const TargetSet& set, std::size_t count) {
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < count; ++i) {
        if (in_shard(set, i)) out.push_back(i);
    }
    return out;
}

namespace {
std::size_t shard_row_count(const TargetSet& set) {
    std::size_t on_path = 0, kept = 0;
    for (const ObjectRow& row : set.rows) {
        if (row.path == set.path && in_shard(set, on_path++)) ++kept;
    }
    return kept;
}
}  // namespace

std::size_t projected_set_nodes(const AuthoredGraph& g, std::size_t runtime_light_count) {
    std::size_t total = g.nodes.size();
    for (const TargetSet& set : g.target_sets) {
        const std::size_t n = set.kind == TargetKind::RuntimeLights
                                  ? shard_lights(set, runtime_light_count).size()
                                  : shard_row_count(set);
        for (const u32 unit : set.units) {
            if (g.node(unit) == nullptr) continue;
            total = n == 0 ? total - 1 : total + (n - 1);
        }
    }
    return total;
}

std::optional<Diagnostic> ship_source_refusal(const AuthoredGraph& g, const TargetSource* targets, std::string_view graph) {
    if (g.target_sets.empty() || detail::tset_disabled()) return std::nullopt;
    if (targets != nullptr && targets->mode() == ExpandMode::Ship) return std::nullopt;
    Diagnostic d = diag(Severity::Blocking, "SCR.SET.NO_SOURCE",
                        "Script graph '" + std::string(graph) + "' acts on each room light or listed object, and this build "
                        "was started without the level's lights and materials, so it cannot ship. Export or Play from the editor.");
    d.subject = std::string(graph);
    return d;
}

const TargetSet* bound_port_set(const AuthoredGraph& g, u32 node, std::string_view port) {
    for (const TargetSet& set : g.target_sets) {
        for (const TargetBinding& b : set.bindings) {
            if (b.node == node && b.port == port) return &set;
        }
    }
    return nullptr;
}

std::string bound_port_label(const TargetSet& set, std::size_t runtime_light_count) {
    if (set.kind == TargetKind::RuntimeLights) return "each room light (" + std::to_string(shard_lights(set, runtime_light_count).size()) + ")";
    const std::size_t rows = static_cast<std::size_t>(std::ranges::count(set.rows, set.path, &ObjectRow::path));
    const std::string_view what = set.path == ModelPath::InstanceModel ? "prop" : "model";
    return "each ticked " + std::string(what) + " (" + std::to_string(rows) + ")";
}

std::string repeat_unit(AuthoredGraph& g, u32 node, std::size_t count, const UnitCopyId& copy_id, const UnitBind& bind) {
    if (std::string why = bind(g, node, 0); !why.empty()) return why;
    const bool reorder = mutant(detail::TargetSetMutant::RepeatUnitReorder);
    u32 previous = node;
    for (std::size_t k = 1; k < count; ++k) {
        GraphNode copy = *g.node(node);
        copy.id = copy_id(g, k);
        copy.y += 140.f * static_cast<float>(k);
        const u32 id = copy.id;
        g.nodes.push_back(std::move(copy));
        const std::size_t reads = g.reads.size();
        for (std::size_t r = 0; r < reads; ++r) {
            if (g.reads[r].node != node) continue;
            VariableRead read = g.reads[r];
            read.node = id;
            g.reads.push_back(std::move(read));
        }
        const std::size_t wires = g.data.size();
        for (std::size_t w = 0; w < wires; ++w) {
            if (g.data[w].to != node) continue;
            DataLink wire = g.data[w];
            wire.to = id;
            g.data.push_back(std::move(wire));
        }
        for (ExecLink& l : g.links) {
            if (l.from == previous) l.from = id;
        }
        if (reorder) g.links.insert(g.links.begin(), {previous, 0, id});
        else g.links.push_back({previous, 0, id});
        if (std::string why = bind(g, id, k); !why.empty()) return why;
        previous = id;
    }
    return {};
}

Result<std::optional<AuthoredGraph>> expand_target_sets(const AuthoredGraph& g, const model::Document& doc, const TargetSource& src,
                                                        const ExpandRules& rules, std::vector<Diagnostic>& warnings,
                                                        std::unordered_map<u32, u32>* origin) {
    if (g.target_sets.empty() || detail::tset_disabled()) {
        if (mutant(detail::TargetSetMutant::ExpandTouchAll)) return std::optional<AuthoredGraph>(g);
        return std::optional<AuthoredGraph>{};
    }
    const bool ship = src.mode() == ExpandMode::Ship;
    const bool one_copy = !ship && !mutant(detail::TargetSetMutant::CheckExpandsAll);
    const std::vector<LightTarget> lights = lights_for_expansion(src, rules);

    struct Planned {
        const TargetSet*    set{};
        std::vector<Target> targets;
        bool                unsupported{};   // its path cannot change in game: no copy, in either mode
    };
    std::vector<Planned> plan;
    std::size_t total = g.nodes.size();
    std::string counts;
    for (const TargetSet& set : g.target_sets) {
        for (const u32 unit : set.units) {
            if (g.node(unit) == nullptr) {
                return std::vector{diag(Severity::Blocking, "SCR.SET.BAD_UNIT",
                                        "The graph's '" + set.name + "' set names a node the graph does not have. The graph file was "
                                        "edited by hand; make the starter again.")};
            }
        }
        Planned p{&set, {}};
        if (set.kind == TargetKind::RuntimeLights) {
            for (const std::size_t i : shard_lights(set, lights.size())) p.targets.push_back({&lights[i], nullptr, {}});
        } else {
            std::size_t gone = 0, captured = 0, on_path = 0;
            if (const std::string* why = rules.unsupported(set.path)) {
                const auto listed = static_cast<std::size_t>(std::ranges::count(set.rows, set.path, &ObjectRow::path));
                if (listed != 0) {
                    warnings.push_back(diag(Severity::Warning, "SCR.SET.PATH_UNSUPPORTED",
                                            "'" + set.name + "': " + plural(listed, "listed object is", "listed objects are") +
                                                " left out, because " + *why + "."));
                }
                p.unsupported = true;
                plan.push_back(std::move(p));
                for (std::size_t u = 0; u < set.units.size(); ++u) --total;
                continue;
            }
            for (const ObjectRow& row : set.rows) {
                if (row.path != set.path || !in_shard(set, on_path++)) continue;
                if (!lowered_actor(doc, row.actor)) {
                    ++gone;
                    continue;
                }
                Target t{nullptr, &row, row.restore};
                if (ship) {
                    const std::optional<std::array<f32, 4>> now =
                        mutant(detail::TargetSetMutant::RestoreCapturedOnly) ? std::nullopt : src.authored_value(row.material, row.parameter);
                    if (now) t.restore = *now;
                    else ++captured;
                }
                p.targets.push_back(t);
            }
            if (gone != 0) {
                warnings.push_back(diag(Severity::Warning, "SCR.SET.MISSING_OBJECT",
                                        plural(gone, "listed object is", "listed objects are") + " gone from the level ('" + set.name +
                                            "'); the export leaves them out."));
            }
            if (captured != 0) {
                warnings.push_back(diag(Severity::Warning, "SCR.SET.RESTORE_CAPTURED",
                                        "'" + set.name + "': " + plural(captured, "object returns", "objects return") +
                                            " to the colour it had when the graph was made, because its material could not be read now."));
            }
        }
        const std::size_t n = p.targets.size();
        for (std::size_t u = 0; u < set.units.size(); ++u) total = n == 0 ? total - 1 : total + (n - 1);
        counts += (counts.empty() ? "" : ", ") + set.name + " " + std::to_string(set.units.size() * n);
        if (n == 0) {
            warnings.push_back(diag(Severity::Warning, "SCR.SET.EMPTY",
                                    set.kind == TargetKind::RuntimeLights
                                        ? "No room lights in this level, so the '" + set.name + "' steps are left out."
                                        : "Nothing is listed for '" + set.name + "' in this level, so its steps are left out."));
        }
        plan.push_back(std::move(p));
    }
    if (total > rules.max_nodes) {
        return std::vector{diag(Severity::Blocking, "SCR.SET.TOO_LARGE",
                                "This graph would build " + std::to_string(total) + " nodes (" + counts + "), above the limit of " +
                                    std::to_string(rules.max_nodes) + ". Tick fewer objects or fewer blinks.")};
    }

    AuthoredGraph out = g;
    out.target_sets.clear();
    std::unordered_set<u32> taken;
    for (const Planned& p : plan) {
        const f32 scale = restore_scale(*p.set, rules);
        for (const u32 unit : p.set->units) {
            std::vector<const TargetBinding*> bound;
            for (const TargetBinding& b : p.set->bindings) {
                if (b.node == unit) bound.push_back(&b);
            }
            const std::size_t n = p.targets.size();
            if (n == 0 && (ship || p.unsupported)) {
                remove_unit(out, unit);
                continue;
            }
            const std::size_t copies = n == 0 ? 1 : one_copy ? 1 : n;
            const UnitCopyId copy_id = [&](const AuthoredGraph& graph, std::size_t k) {
                const u32 id = copy_id_for(graph, unit, p.set->name, k, taken);
                taken.insert(id);
                if (origin != nullptr) origin->emplace(id, unit);
                return id;
            };
            const UnitBind bind = [&](AuthoredGraph& graph, u32 node, std::size_t k) {
                if (n == 0) return std::string();   // Check: the placeholder copy keeps its literals
                GraphNode& copy = *graph.node(node);
                for (const TargetBinding* b : bound) bind_literal(copy, *b, p.targets[k], scale);
                return std::string();
            };
            repeat_unit(out, unit, copies, copy_id, bind);
        }
    }
    return std::optional<AuthoredGraph>(std::move(out));
}

}  // namespace echo::script
