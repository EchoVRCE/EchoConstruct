#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>
#include <ui/object_names.hpp>

namespace echo::ui::evidence {
namespace {

constexpr std::string_view kPartPrefix   = "part.";
constexpr std::string_view kVolumePrefix = "volume:";
constexpr std::string_view kFwStarter    = "fw_";

// Rows sorted by key, so lookups take a string_view and never allocate (the Graph panel asks per row per frame).
struct FeatureTable {
    std::vector<Feature>    rows;
    std::vector<Diagnostic> problems;   // why the file's rows were refused; rows is then empty
};

std::atomic<u64>           g_generation{1};

std::mutex                 g_table_mutex;
std::deque<FeatureTable>   g_tables;   // every table ever installed stays alive, so a Feature* never dangles
std::atomic<const FeatureTable*> g_current{nullptr};

std::mutex                 g_log_mutex;
std::set<std::string, std::less<>> g_logged;

struct Registries {
    std::vector<std::pair<std::string, RowGateResolver>> row_resolvers;
    std::vector<std::pair<std::string, ModeGateScanner>> scanners;
    StarterKindResolver                                  starter_kind{};
    std::vector<std::string>                             errors;
};
Registries& registries() {
    static Registries r;
    return r;
}

void log_once(std::string_view code, std::string_view key) {
    std::string tag = std::string(code) + " " + std::string(key);
    {
        std::lock_guard lock(g_log_mutex);
        if (!g_logged.insert(tag).second) return;
    }
    std::fprintf(stderr, "%s: '%.*s'\n", std::string(code).c_str(), static_cast<int>(key.size()), key.data());
}

void install(std::vector<Feature> rows, std::vector<Diagnostic> problems) {
    std::sort(rows.begin(), rows.end(), [](const Feature& a, const Feature& b) { return a.key < b.key; });
    std::lock_guard lock(g_table_mutex);
    g_tables.push_back(FeatureTable{std::move(rows), std::move(problems)});
    g_current.store(&g_tables.back(), std::memory_order_release);
    g_generation.fetch_add(1, std::memory_order_acq_rel);
}

const FeatureTable& current_table() {
    if (const FeatureTable* t = g_current.load(std::memory_order_acquire)) return *t;
    // Test exes and tools that never call load_features read the shipped table beside the kits.
    const Status loaded = load_features(EditorController::data_folder_with("evidence"));
    for (const Diagnostic& d : loaded.diagnostics()) log_once(d.code, d.message);
    return *g_current.load(std::memory_order_acquire);
}

const Feature* find_feature(std::string_view key) {
    const std::vector<Feature>& rows = current_table().rows;
    const auto it = std::lower_bound(rows.begin(), rows.end(), key, [](const Feature& f, std::string_view k) { return f.key < k; });
    return it != rows.end() && it->key == key ? &*it : nullptr;
}

// The features row of pattern `key` ("part.<key>"), found without building the string.
const Feature* find_part(std::string_view key) {
    const std::vector<Feature>& rows = current_table().rows;
    auto it = std::lower_bound(rows.begin(), rows.end(), kPartPrefix, [](const Feature& f, std::string_view k) { return f.key < k; });
    for (; it != rows.end() && std::string_view(it->key).starts_with(kPartPrefix); ++it) {
        const std::string_view suffix = std::string_view(it->key).substr(kPartPrefix.size());
        if (suffix == key) return &*it;
        if (suffix > key) break;
    }
    return nullptr;
}

// Whether feature_keys.hpp names "part.<key>": the note shows even when features.tsv is missing or damaged.
bool compiled_part(std::string_view key) {
    return std::ranges::any_of(feature_keys::kAll, [&](std::string_view k) {
        return k.size() == kPartPrefix.size() + key.size() && k.starts_with(kPartPrefix) && k.ends_with(key);
    });
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    std::size_t at = 0;
    while (true) {
        const std::size_t tab = line.find('\t', at);
        cells.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
        if (tab == std::string_view::npos) return cells;
        at = tab + 1;
    }
}

std::optional<UseClass> parse_use(std::string_view cell) {
    if (cell == "record") return UseClass::Record;
    if (cell == "mode") return UseClass::Mode;
    if (cell == "display") return UseClass::Display;
    if (cell == "none") return UseClass::None;
    return std::nullopt;
}

// Document::actors keeps import or creation order (document.hpp: canonical order is a view), so no binary search.
const model::Actor* actor_by_nodeid(const model::Document& doc, u64 nodeid) {
    return model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(nodeid));
}

bool carries_script_row(const model::Actor& actor, const std::optional<CsNameHash>& script_system) {
    if (!script_system) return false;
    return std::any_of(actor.components.begin(), actor.components.end(),
                       [&](const model::ComponentInstance& c) { return c.system == *script_system; });
}

std::optional<CsNameHash> script_system() {
    Result<CsNameHash> system = script::script_component_system();
    return system.has_value() ? std::optional<CsNameHash>(system.value()) : std::nullopt;
}

bool graph_exists(const script::GraphStore* graphs, const std::string& name) { return graphs == nullptr || graphs->get(name) != nullptr; }

// `resource_names` sorted; the record scan builds it once.
bool record_live(const model::FeatureOrigin& r, const model::Document& doc, const script::GraphStore* graphs,
                 const std::optional<CsNameHash>& system, std::span<const u64> resource_names) {
    switch (r.subject) {
    case model::FeatureOrigin::Subject::Actor: {
        const model::Actor* actor = actor_by_nodeid(doc, r.key);
        if (actor == nullptr) return false;
        return r.graph.empty() || graph_exists(graphs, r.graph) || carries_script_row(*actor, system);
    }
    case model::FeatureOrigin::Subject::Resource:
        return std::binary_search(resource_names.begin(), resource_names.end(), r.key);
    case model::FeatureOrigin::Subject::ModeGraph:
        return graph_exists(graphs, r.graph);
    }
    return false;
}

bool gate_is_use(std::string_view gate) {
    const std::optional<Evidence> e = gate_evidence(gate);
    return !e || *e != Evidence::Verified;
}

std::vector<u64> sorted_resource_names(const model::Document& doc) {
    std::vector<u64> names;
    names.reserve(doc.resources.size());
    for (const model::Resource& r : doc.resources) names.push_back(static_cast<u64>(r.name));
    std::sort(names.begin(), names.end());
    return names;
}

struct TemplateRow {
    bool                    gated{};
    std::optional<Evidence> evidence;
    std::string             why;
};

TemplateRow template_row(bool pattern, std::string_view key) {
    TemplateRow row;
    if (pattern) {
        const Feature* f = find_part(key);
        row.gated = f != nullptr || compiled_part(key);
        if (f != nullptr) {
            row.evidence = f->evidence;
            row.why = f->why;
        }
        return row;
    }
    if (!key.starts_with(kFwStarter)) return row;
    row.gated = true;
    if (const StarterKindResolver resolver = registries().starter_kind) {
        if (std::optional<StarterKind> kind = resolver(key)) {
            row.evidence = gate_evidence(std::string(kVolumePrefix) + kind->kind);
            row.why = std::move(kind->why);
        }
    }
    return row;
}

}  // namespace

std::optional<Evidence> parse(std::string_view cell) noexcept {
    return cell.size() == 1 ? parse(cell.front()) : std::nullopt;
}

std::optional<Evidence> parse(char cell) noexcept {
    switch (cell) {
    case 'V': return Evidence::Verified;
    case 'R': return Evidence::Read;
    case 'A': return Evidence::Assumed;
    default: return std::nullopt;
    }
}

bool offered(Evidence e) noexcept { return e != Evidence::Assumed; }

std::string_view note(Evidence e) noexcept { return e == Evidence::Read ? kNotTestedNote : std::string_view{}; }

u64 generation() noexcept { return g_generation.load(std::memory_order_acquire); }

Status load_features(const std::filesystem::path& data_dir) {
    const std::filesystem::path file = data_dir / "evidence" / "features.tsv";
    const std::string where = echo::generic_path_utf8(file);
    std::vector<Diagnostic> problems;
    auto refuse = [&](std::string code, std::size_t line, std::string why) {
        problems.push_back({Severity::Blocking, std::move(code), where + ":" + std::to_string(line) + ": " + std::move(why), where, {}});
    };
    std::vector<Feature> rows;
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        refuse("EVIDENCE.DATA.FILE", 0, "the features table could not be opened");
    }
    std::string text;
    std::size_t line_no = 0;
    while (in && std::getline(in, text)) {
        ++line_no;
        if (!text.empty() && text.back() == '\r') text.pop_back();
        if (text.empty() || text.front() == '#') continue;
        const std::vector<std::string_view> c = split_tabs(text);
        if (c.size() != 6) {
            refuse("EVIDENCE.DATA.COLUMNS", line_no, "expected key, evidence, ig, use, carry, why (6 columns), found " + std::to_string(c.size()));
            continue;
        }
        const std::optional<Evidence> e = parse(c[1]);
        const std::optional<UseClass> use = parse_use(c[3]);
        if (!e) { refuse("EVIDENCE.DATA.EVIDENCE", line_no, "evidence must be V, R or A"); continue; }
        if (!use) { refuse("EVIDENCE.DATA.USE", line_no, "use must be record, mode, display or none"); continue; }
        if (c[4] != "yes" && c[4] != "no") { refuse("EVIDENCE.DATA.CARRY", line_no, "carry must be yes or no"); continue; }
        if (c[0].empty() || c[5].empty()) { refuse("EVIDENCE.DATA.EMPTY", line_no, "key and why must not be empty"); continue; }
        const bool duplicate = std::any_of(rows.begin(), rows.end(), [&](const Feature& f) { return f.key == c[0]; });
        if (duplicate) { refuse("EVIDENCE.DATA.DUPLICATE", line_no, "key '" + std::string(c[0]) + "' is listed twice"); continue; }
        rows.push_back({std::string(c[0]), *e, std::string(c[2]), *use, std::string(c[5]), c[4] == "yes"});
    }
    // A bad table is used not at all rather than in part.
    if (!problems.empty()) rows.clear();
    install(std::move(rows), problems);
    return Status(std::move(problems));
}

const Feature* feature(std::string_view key) { return find_feature(key); }

std::string gate_title(std::string_view gate) {
    std::string out;
    if (gate.starts_with(kVolumePrefix)) {
        out = std::string(gate.substr(kVolumePrefix.size())) + " volume";
    } else if (const std::size_t dot = gate.find('.'); dot != std::string_view::npos) {
        out = std::string(gate.substr(0, dot)) + ": " + std::string(gate.substr(dot + 1));
    } else {
        out = std::string(gate);
    }
    std::replace(out.begin(), out.end(), '_', ' ');
    return out;
}

bool feature_offered(std::string_view key) {
    const Feature* f = find_feature(key);
    if (f == nullptr) log_once("EVIDENCE.FEATURE.UNKNOWN", key);
    return f == nullptr || offered(f->evidence);
}

std::string_view feature_note(std::string_view key) {
    const Feature* f = find_feature(key);
    return f != nullptr ? note(f->evidence) : kNotTestedNote;
}

std::string not_offered_why(std::string_view key) {
    const Feature* f = find_feature(key);
    return f != nullptr ? f->why : std::string();
}

RowGateRegistration::RowGateRegistration(std::string_view table, RowGateResolver resolver) {
    registries().row_resolvers.emplace_back(std::string(table), resolver);
}

std::optional<Evidence> gate_evidence(std::string_view gate) {
    std::optional<Evidence> e;
    if (const std::size_t colon = gate.find(':'); colon != std::string_view::npos) {
        const std::string_view table = gate.substr(0, colon);
        for (const auto& [name, resolver] : registries().row_resolvers) {
            if (name == table && resolver != nullptr) {
                e = resolver(gate.substr(colon + 1));
                break;
            }
        }
    } else if (const Feature* f = find_feature(gate)) {
        e = f->evidence;
    }
    if (!e) log_once("EVIDENCE.GATE.UNKNOWN", gate);
    return e;
}

ModeGateScannerRegistration::ModeGateScannerRegistration(std::string_view id, ModeGateScanner scanner) {
    registries().scanners.emplace_back(std::string(id), scanner);
}

std::vector<GateUse> mode_uses(const model::mode::ModeSpec& spec) {
    std::vector<GateUse> out;
    for (const auto& [id, scanner] : registries().scanners) {
        if (scanner != nullptr) scanner(spec, out);
    }
    return out;
}

std::vector<GateUse> unchecked_uses(const model::Document& doc, const script::GraphStore* graphs, const model::mode::ModeSpec* spec) {
    using Subject = model::FeatureOrigin::Subject;
    std::vector<GateUse>            scanned = spec != nullptr ? mode_uses(*spec) : std::vector<GateUse>{};
    std::vector<GateUse>            out;
    const std::optional<CsNameHash> system = script_system();
    const std::vector<u64>          resources = sorted_resource_names(doc);
    std::map<std::pair<std::string_view, u64>, std::size_t> grouped;   // (gate, group) -> row in `out`
    for (const model::FeatureOrigin& r : doc.feature_origins) {
        if (!record_live(r, doc, graphs, system, resources) || !gate_is_use(r.gate)) continue;
        // A mode graph's record and a scanned part of the same gate are one use: the part's.
        if (r.subject == Subject::ModeGraph && std::ranges::find(scanned, r.gate, &GateUse::gate) != scanned.end()) continue;
        const model::Actor* actor = r.subject == Subject::Actor ? actor_by_nodeid(doc, r.key) : nullptr;
        if (r.group != 0) {
            if (const auto it = grouped.find({r.gate, r.group}); it != grouped.end()) {
                if (actor != nullptr) {
                    out[it->second].what += ", " + shown_object_name(*actor);
                    out[it->second].actors.push_back(actor->id);
                }
                continue;
            }
            grouped.emplace(std::pair<std::string_view, u64>{r.gate, r.group}, out.size());
        }
        GateUse& use = out.emplace_back();
        use.gate = r.gate;
        use.evidence = gate_evidence(r.gate).value_or(Evidence::Assumed);
        switch (r.subject) {
        case Subject::Actor:
            use.what = shown_object_name(*actor);
            use.actors.push_back(actor->id);
            break;
        case Subject::Resource: use.what = "an item added by " + gate_title(r.gate); break;
        case Subject::ModeGraph: use.what = "graph '" + r.graph + "'"; break;
        }
    }
    for (GateUse& u : scanned) out.push_back(std::move(u));
    return out;
}

bool use_record_needed(std::string_view gate) { return gate_is_use(gate); }

bool carries(std::string_view gate) {
    if (gate.starts_with(kVolumePrefix)) return true;
    const Feature* f = gate.find(':') == std::string_view::npos ? find_feature(gate) : nullptr;
    return f == nullptr || f->carry;
}

bool record_is_use(const model::FeatureOrigin& r, const model::Document& doc, const script::GraphStore* graphs) {
    std::vector<u64> resources;
    if (r.subject == model::FeatureOrigin::Subject::Resource) resources = sorted_resource_names(doc);
    return record_live(r, doc, graphs, script_system(), resources) && gate_is_use(r.gate);
}

TemplateGate template_gate(bool pattern, std::string_view key) {
    TemplateRow row = template_row(pattern, key);
    if (!row.gated) return {};
    if (!row.evidence) return {true, {}, kNotTestedNote};
    if (!offered(*row.evidence)) return {false, std::move(row.why), {}};
    return {true, {}, note(*row.evidence)};
}

std::vector<script::StarterOffer> gated_offers(bool pattern, std::vector<script::StarterOffer> offers) {
    for (script::StarterOffer& offer : offers) {
        if (offer.starter == nullptr) continue;
        TemplateGate gate = template_gate(pattern, offer.starter->key);
        if (!gate.offered) {
            offer.available = false;
            offer.sentence = std::move(gate.why);
        } else if (offer.available && !gate.note.empty()) {
            offer.sentence += (offer.sentence.empty() ? "" : " ") + std::string(gate.note) + ".";
        }
    }
    return offers;
}

StarterKindRegistration::StarterKindRegistration(StarterKindResolver resolver) {
    Registries& r = registries();
    if (r.starter_kind == nullptr) {
        r.starter_kind = resolver;
    } else {
        r.errors.push_back("A second volume table registered the starters of its kinds; it was ignored and the first one "
                           "decides what is known of the fw_ starters.");
    }
}

std::vector<GateProblem> gate_problems() {
    std::vector<GateProblem> out;
    const std::vector<Diagnostic>& table = current_table().problems;
    if (!table.empty()) {
        std::string message = "The features table is missing or damaged (" + table.front().message + ")";
        if (table.size() > 1) message += " and " + std::to_string(table.size() - 1) + " more lines are wrong";
        message += ", so the editor cannot tell which features were tested in game.";
        out.push_back({table.front().code, std::move(message),
                       "Reinstall EchoConstruct, or restore data/evidence/features.tsv from its release folder, then restart the editor."});
    }
    for (const std::string& e : registries().errors) {
        out.push_back({"EVIDENCE.STARTER_KIND.TWICE", e, "Keep one StarterKindRegistration, in the volume table's own file."});
    }
    return out;
}

namespace detail {
void set_features_for_test(std::vector<Feature> rows) { install(std::move(rows), {}); }
}  // namespace detail

}  // namespace echo::ui::evidence
