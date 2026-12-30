#include <ui/origin_rebuild.hpp>
#include <ui/object_names.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/project.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/finding_producers.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace detail {

enum class RecognizerRefusal : u8 { NoFunction, NotARecordGate, Twice };

struct OriginRecognizerRegistry {
    struct Refused {
        std::string       gate;
        std::string       file;
        RecognizerRefusal why{};
    };
    std::vector<OriginRecognizerRow> rows;
    std::vector<Refused>             refused;
    std::vector<std::string>         verified;   // ScopedOriginRecognizers only
};

}  // namespace detail
namespace {

constexpr std::string_view kLabel        = "Rebuild origin records";
constexpr std::string_view kVolumePrefix = "volume:";
constexpr std::string_view kPartPrefix   = "part.";

// Design 2.5: the volume_kinds rows that write a record. The Scripted and Path kinds always do (identity);
// player_gravity is Scripted since FWR-24. The Component kinds record only while not Verified.
constexpr std::array<std::string_view, 6> kIdentityVolumeKinds{
    "out_of_bounds_return", "disc_reset", "object_gravity", "push", "push_path", "player_gravity",
};
constexpr std::array<std::string_view, 2> kComponentVolumeKinds{"out_of_bounds_respawn", "checkpoint_scratch"};

detail::OriginRecognizerRegistry& registry() {
    static detail::OriginRecognizerRegistry instance;
    return instance;
}

bool listed(std::span<const std::string_view> kinds, std::string_view kind) {
    return std::ranges::find(kinds, kind) != kinds.end();
}

bool identity_gate(std::string_view gate) {
    if (perf::mutant("origin-recognizer-identity-skipped")) return false;
    return gate.starts_with(kVolumePrefix) && listed(kIdentityVolumeKinds, gate.substr(kVolumePrefix.size()));
}

// Compile-time tables only, so a registration can be checked during static initialisation, before features.tsv loads.
bool candidate_gate(std::string_view gate) {
    if (gate.starts_with(kVolumePrefix)) {
        const std::string_view kind = gate.substr(kVolumePrefix.size());
        return listed(kIdentityVolumeKinds, kind) || listed(kComponentVolumeKinds, kind);
    }
    return std::ranges::any_of(feature_keys::kAll, [&](std::string_view key) { return key == gate; });
}

// features.tsv's half of the classification, once it is loaded; a key with no row records (fail closed).
bool records(std::string_view gate) {
    if (gate.starts_with(kVolumePrefix) || gate.starts_with(kPartPrefix)) return true;
    const evidence::Feature* row = evidence::feature(gate);
    return row == nullptr || row->use == evidence::UseClass::Record;
}

void add_registration(detail::OriginRecognizerRow row) {
    detail::OriginRecognizerRegistry& reg = registry();
    std::optional<detail::RecognizerRefusal> refusal;
    if (row.recognize == nullptr) {
        refusal = detail::RecognizerRefusal::NoFunction;
    } else if (!candidate_gate(row.gate)) {
        refusal = detail::RecognizerRefusal::NotARecordGate;
    } else if (std::ranges::any_of(reg.rows, [&](const detail::OriginRecognizerRow& r) { return r.gate == row.gate; })) {
        refusal = detail::RecognizerRefusal::Twice;
    }
    if (refusal) reg.refused.push_back({std::move(row.gate), std::move(row.file), *refusal});
    else reg.rows.push_back(std::move(row));
}

std::string owner_text(std::string_view file) {
    const std::string packet = detail::origin_packet(file);
    if (!packet.empty()) return " It belongs to packet " + packet + ".";
    const std::string_view name = file.substr(file.find_last_of("/\\") + 1);
    if (name.empty()) return " No packet's origin file registered it.";
    return " It was registered from " + std::string(name) + ", which is no packet's origin file (app/fw_<packet>_origin.cpp).";
}

std::string reason_text(const std::string& feature, detail::RecognizerRefusal why) {
    switch (why) {
        case detail::RecognizerRefusal::NoFunction:
            return "The origin recogniser registered for " + feature + " has no function, so it was refused.";
        case detail::RecognizerRefusal::NotARecordGate:
            return "An origin recogniser was registered for " + feature
                   + ", which is not a feature that writes origin records, so it was refused.";
        case detail::RecognizerRefusal::Twice:
            return "A second origin recogniser was registered for " + feature + ", so it was refused; the first one is used.";
    }
    return {};
}

std::string problem_text(std::string_view gate, std::string_view file, detail::RecognizerRefusal why) {
    const std::string feature = gate.empty() ? std::string("a feature with no name") : "'" + evidence::gate_title(gate) + "'";
    return reason_text(feature, why) + owner_text(file);
}

// origin-recognizer-missing: the first registered recogniser is treated as absent.
bool hidden(std::size_t index) { return index == 0 && perf::mutant("origin-recognizer-missing"); }

bool usable(std::size_t index) { return !hidden(index) && records(registry().rows[index].gate); }

bool registered(std::string_view gate) {
    const std::vector<detail::OriginRecognizerRow>& rows = registry().rows;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].gate == gate && usable(i)) return true;
    }
    return false;
}

bool reads_verified(std::string_view gate) {
    if (perf::mutant("origin-recognizer-verified-runs")) return false;
    if (std::ranges::find(registry().verified, gate) != registry().verified.end()) return true;
    return evidence::gate_evidence(gate) == evidence::Evidence::Verified;
}

bool subject_fits(std::string_view gate, const model::FeatureOrigin& row) {
    using Subject = model::FeatureOrigin::Subject;
    if (gate.starts_with(kVolumePrefix)) return row.subject == Subject::Actor;
    if (gate.starts_with(kPartPrefix)) {
        return row.subject == Subject::ModeGraph && !row.graph.empty() && row.key == persist::mode_graph_origin_key(row.graph);
    }
    return row.subject == Subject::Actor || row.subject == Subject::Resource;
}

std::string subject_words(model::FeatureOrigin::Subject subject) {
    switch (subject) {
        case model::FeatureOrigin::Subject::Actor: return "an object";
        case model::FeatureOrigin::Subject::Resource: return "an asset";
        case model::FeatureOrigin::Subject::ModeGraph: return "a graph";
    }
    return "a subject";
}

std::string counted(std::size_t n, std::string_view one, std::string_view many) {
    return std::to_string(n) + " " + std::string(n == 1 ? one : many);
}

std::string with_names(std::string count, const std::vector<std::string>& names) {
    constexpr std::size_t kNamed = 4;
    if (names.empty()) return count;
    std::string text = count + " (";
    for (std::size_t i = 0; i < std::min(names.size(), kNamed); ++i) text += (i == 0 ? "" : ", ") + names[i];
    if (names.size() > kNamed) text += ", ...";
    return text + ")";
}

std::string joined(const std::vector<std::string>& parts) {
    std::string text;
    for (std::size_t i = 0; i < parts.size(); ++i) text += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
    return text;
}

class SubjectNames {
public:
    explicit SubjectNames(const model::Document& doc) {
        for (const model::Actor& a : doc.actors) actors_.emplace(static_cast<u64>(a.nodeid), &a);
        for (const model::Resource& res : doc.resources) resources_.emplace(static_cast<u64>(res.name), &res);
    }
    std::string operator()(const model::FeatureOrigin& row) const {
        switch (row.subject) {
            case model::FeatureOrigin::Subject::Actor:
                if (const auto found = actors_.find(row.key); found != actors_.end()) {
                    return "\"" + shown_object_name(*found->second) + "\"";
                }
                return {};
            case model::FeatureOrigin::Subject::ModeGraph: return "the graph '" + row.graph + "'";
            case model::FeatureOrigin::Subject::Resource:
                if (const auto found = resources_.find(row.key); found != resources_.end()) return asset(*found->second);
                return {};
        }
        return {};
    }

private:
    static std::string asset(const model::Resource& res) {
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&res.body); edit && edit->label && !edit->label->empty()) {
            return "the material '" + *edit->label + "'";
        }
        if (res.kind == model::ResourceKind::Material || res.kind == model::ResourceKind::MaterialEdit) return "a material";
        if (res.kind == model::ResourceKind::Texture) return "a texture";
        return "an asset";
    }

    std::unordered_map<u64, const model::Actor*>    actors_;
    std::unordered_map<u64, const model::Resource*> resources_;
};

template <class T>
Result<T> refused(Severity severity, std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{severity, std::move(code), std::move(message), {}, {}}});
}

}  // namespace

OriginRecognizerRegistration::OriginRecognizerRegistration(std::string_view gate, OriginRecognizer recognize,
                                                           std::string_view over_match, std::source_location where) {
    add_registration({std::string(gate), recognize, std::string(over_match), std::string(where.file_name())});
}

std::vector<std::string> record_gates() {
    std::vector<std::string> gates;
    for (const std::string_view kind : kIdentityVolumeKinds) gates.push_back(std::string(kVolumePrefix) + std::string(kind));
    for (const std::string_view kind : kComponentVolumeKinds) gates.push_back(std::string(kVolumePrefix) + std::string(kind));
    for (const std::string_view key : feature_keys::kAll) {
        if (records(key)) gates.emplace_back(key);
    }
    return gates;
}

std::vector<std::string> unrecognised_record_gates() {
    std::vector<std::string> missing;
    for (std::string& gate : record_gates()) {
        if (!registered(gate)) missing.push_back(std::move(gate));
    }
    return missing;
}

std::vector<std::string> origin_recognizer_problems() {
    const detail::OriginRecognizerRegistry& reg = registry();
    std::vector<std::string> lines;
    for (const detail::OriginRecognizerRegistry::Refused& refusal : reg.refused) lines.push_back(problem_text(refusal.gate, refusal.file, refusal.why));
    for (const detail::OriginRecognizerRow& row : reg.rows) {
        if (!records(row.gate)) lines.push_back(problem_text(row.gate, row.file, detail::RecognizerRefusal::NotARecordGate));
    }
    return lines;
}

Result<std::vector<model::FeatureOrigin>> recognised_origins(const model::Document& doc, const script::GraphStore* graphs,
                                                             const model::mode::ModeSpec* spec) {
    const bool trusted = perf::mutant("origin-recognizer-rows-trusted");
    std::vector<model::FeatureOrigin> rows;
    const std::vector<detail::OriginRecognizerRow>& recognizers = registry().rows;
    for (std::size_t i = 0; i < recognizers.size(); ++i) {
        const detail::OriginRecognizerRow& recognizer = recognizers[i];
        if (!usable(i)) continue;
        // A Verified gate's record would be inert, and its tools no longer write one (2.5).
        if (!identity_gate(recognizer.gate) && reads_verified(recognizer.gate)) continue;
        std::vector<model::FeatureOrigin> found = recognizer.recognize({doc, graphs, spec, recognizer.gate});
        const bool carry = evidence::carries(recognizer.gate);
        for (model::FeatureOrigin& row : found) {
            if (!trusted && (row.gate != recognizer.gate || !subject_fits(recognizer.gate, row))) {
                const std::string what = row.gate != recognizer.gate
                                             ? "a record for '" + evidence::gate_title(row.gate) + "'"
                                             : "a record on " + subject_words(row.subject) + ", which that feature never makes";
                return refused<std::vector<model::FeatureOrigin>>(
                    Severity::Blocking, "PRJ.ORIGINS.BAD_RECOGNIZER",
                    "Rebuild origin records stopped: the recogniser for '" + evidence::gate_title(recognizer.gate)
                        + "' returned " + what
                        + ", so its records cannot be trusted. Nothing changed: Export and Publish stay refused. This is a "
                          "defect in EchoConstruct; open a backup copy saved before the damage.");
            }
            if (!trusted) row.carry = carry;
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

Result<OriginRebuildReport> rebuild_origin_records(EditorController& c) {
    const auto not_damaged = [] {
        return refused<OriginRebuildReport>(Severity::Info, "PRJ.ORIGINS.NOT_DAMAGED", "This map's origin records are not damaged, so there is nothing to rebuild.");
    };
    const model::Document& doc = c.document();
    if (doc.damaged_feature_origins.empty()) return not_damaged();

    const std::vector<persist::JournaledCommand> history = c.session().history();
    const script::GraphStore*                    graphs  = c.session().graphs().get();
    const model::mode::ModeSpec&                 spec    = c.session().mode_spec();
    std::vector<model::FeatureOrigin> recognised;
    if (!persist::origin_history_complete(history)) {
        const std::vector<std::string> missing = unrecognised_record_gates();
        if (!missing.empty() && !perf::mutant("origin-rebuild-ignores-coverage")) {
            std::vector<std::string> titles;
            for (const std::string& gate : missing) titles.push_back("'" + evidence::gate_title(gate) + "'");
            std::string problems;
            for (const std::string& line : origin_recognizer_problems()) problems += " " + line;
            return refused<OriginRebuildReport>(Severity::Blocking, "PRJ.ORIGINS.NO_RECOGNIZER",
                           "Rebuild origin records stopped: this map's history does not reach back to its first origin "
                           "record, and this EchoConstruct cannot yet recognise what " + joined(titles)
                               + " made, so it cannot rebuild the records without missing some. Nothing changed: "
                                 "Export and Publish stay refused. Open a backup copy saved before the damage, or "
                                 "rebuild in an EchoConstruct that recognises those features."
                               + problems);
        }
        Result<std::vector<model::FeatureOrigin>> found = recognised_origins(doc, graphs, &spec);
        if (!found.has_value()) {
            return Result<OriginRebuildReport>(std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end()));
        }
        recognised = std::move(found.value());
    }

    std::vector<std::string> graph_names;
    for (persist::ScriptGraphText& graph : c.session().graph_texts()) graph_names.push_back(std::move(graph.name));
    std::optional<persist::OriginRebuild> rebuild =
        persist::author_rebuild_feature_origins(doc, history, graph_names, recognised, std::string(kLabel));
    if (!rebuild) return not_damaged();

    const SubjectNames name_of(doc);
    OriginRebuildReport report;
    std::vector<std::string> kept_names, object_names, asset_names, graph_list;
    std::map<std::string, RecognisedFeature> by_gate;
    for (std::size_t i = 0; i < rebuild->added.size(); ++i) {
        const model::FeatureOrigin& row = rebuild->added[i];
        std::string name = name_of(row);
        switch (rebuild->reasons[i]) {
            case persist::RebuildReason::Kept:
                ++report.kept;
                if (!name.empty()) kept_names.push_back(std::move(name));
                break;
            case persist::RebuildReason::Recognised: {
                RecognisedFeature& feature = by_gate[row.gate];
                feature.gate = row.gate;
                ++feature.count;
                if (!name.empty()) feature.names.push_back(std::move(name));
                break;
            }
            case persist::RebuildReason::Damaged:
                if (row.subject == model::FeatureOrigin::Subject::Actor) {
                    ++report.objects;
                    if (!name.empty()) object_names.push_back(std::move(name));
                } else if (row.subject == model::FeatureOrigin::Subject::Resource) {
                    ++report.assets;
                    if (!name.empty()) asset_names.push_back(std::move(name));
                } else {
                    ++report.graphs;
                    graph_list.push_back(std::move(name));
                }
                break;
        }
    }
    for (auto& [gate, feature] : by_gate) {
        feature.title = evidence::gate_title(gate);
        for (const detail::OriginRecognizerRow& recognizer : registry().rows) {
            if (recognizer.gate == gate && !recognizer.over_match.empty()) feature.over_match = recognizer.over_match;
        }
        report.recognised.push_back(std::move(feature));
    }

    const Status applied = c.submit_command(std::move(rebuild->step), std::string(kLabel));
    if (!applied.ok()) return Result<OriginRebuildReport>(std::vector<Diagnostic>(applied.diagnostics().begin(), applied.diagnostics().end()));

    report.text = "Rebuilt the origin records: " + with_names(counted(report.kept, "record", "records"), kept_names)
                  + " restored with the feature that made it.";
    if (rebuild->history_complete) {
        report.text += " The map's history holds every origin record it ever had, so nothing else was added.";
    }
    for (const RecognisedFeature& feature : report.recognised) {
        report.text += " Recognised as made by '" + feature.title + "': "
                       + with_names(counted(feature.count, "item", "items"), feature.names) + ".";
        if (!feature.over_match.empty()) report.text += " " + feature.over_match;
    }
    if (report.objects + report.assets + report.graphs > 0) {
        std::vector<std::string> parts;
        if (report.objects > 0) parts.push_back(with_names(counted(report.objects, "object", "objects"), object_names));
        if (report.assets > 0) parts.push_back(with_names(counted(report.assets, "asset", "assets"), asset_names));
        if (report.graphs > 0) parts.push_back(with_names(counted(report.graphs, "graph", "graphs"), graph_list));
        report.text += " The damaged record still names " + joined(parts)
                       + " without saying which feature made them, so they count as made by a feature not tested in game yet.";
    }
    report.text += " Undo puts the damaged record back.";
    return report;
}

namespace detail {
std::string origin_packet(std::string_view file) {
    constexpr std::string_view kPrefix = "fw_";
    constexpr std::string_view kSuffix = "_origin.cpp";
    const std::string_view name = file.substr(file.find_last_of("/\\") + 1);
    if (name.size() <= kPrefix.size() + kSuffix.size() || !name.starts_with(kPrefix) || !name.ends_with(kSuffix)) return {};
    std::string packet = "FW-";
    for (const char c : name.substr(kPrefix.size(), name.size() - kPrefix.size() - kSuffix.size()))
        packet += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return packet;
}

ScopedOriginRecognizers::ScopedOriginRecognizers(std::vector<OriginRecognizerRow> rows, std::vector<std::string> verified)
    : saved_(std::make_unique<OriginRecognizerRegistry>(std::move(registry()))) {
    registry() = OriginRecognizerRegistry{};
    registry().verified = std::move(verified);
    for (OriginRecognizerRow& row : rows) add_registration(std::move(row));
}
ScopedOriginRecognizers::~ScopedOriginRecognizers() { registry() = std::move(*saved_); }
}  // namespace detail

namespace {

// FWR-36 O3: without this a registration refused at startup surfaces only when a rebuild is refused.
void recognizer_problem_findings(const ProducerInput&, std::vector<PreflightFinding>& add) {
    if (perf::mutant("origin-recognizer-producer-removed")) return;
    for (std::string& line : origin_recognizer_problems()) {
        PreflightFinding& finding = add.emplace_back();
        finding.severity = Severity::Warning;
        finding.code     = "PRJ.ORIGINS.RECOGNIZER_REFUSED";
        finding.message  = std::move(line);
        finding.hint     = "This is a fault in the editor, not in your map. Copy details and report it, naming the packet.";
    }
}

// The findings are exactly these lines, which also move when features.tsv loads; no allocation while none is refused.
u64 recognizer_problems_generation(const ProducerContext&) {
    u64 hash = 14695981039346656037ull;
    for (const std::string& line : origin_recognizer_problems()) {
        for (const char c : line) hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
        hash = (hash ^ 0xffu) * 1099511628211ull;
    }
    return hash;
}

// This TU is linked wherever the rebuild is, so the registration is never dropped.
const FindingProducerRegistration g_recognizer_problems{"origin_recognizers", recognizer_problem_findings,
                                                        recognizer_problems_generation};

}  // namespace

}  // namespace echo::ui
