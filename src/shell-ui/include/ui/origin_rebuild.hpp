#pragma once
// FWR-11 and FWR-30 "Rebuild origin records": the one body behind File > Rebuild origin records, the Fix on
// PRJ.ORIGINS.REFUSED and PRJ.ORIGINS.DAMAGED, and the agent op origins.rebuild. The rule is
// persist::author_rebuild_feature_origins; this layer adds the origin recognisers.
#include <cstddef>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/mode_spec.hpp>
#include <echo/persistence/feature_origins.hpp>

#include <ui/controller.hpp>

namespace echo::script { class GraphStore; }

namespace echo::ui {

// FWR-30 R3a and R6: what a damaged map with an incomplete history is rebuilt from. Each gate that can hold a record
// has one recogniser, registered from the file of the packet that owns the offer. A call is for `ctx.gate` alone (one
// function may be registered under several gates) and returns a row on every subject that gate's offer could have
// made. It may over-match (name that in `over_match`, which the report quotes) and must never under-match.
// The registry decides the rest, so no registration can get it wrong:
// - a recogniser runs only while its gate is not Verified, except the identity gates (the Scripted and Path volume
//   kinds), which always run;
// - every returned row must carry the registered gate and that gate's subject kind (an object for volume:*, a
//   ModeGraph keyed on its graph's name for part.*, an object or an asset otherwise), or the rebuild refuses with
//   Blocking PRJ.ORIGINS.BAD_RECOGNIZER; `carry` is set to evidence::carries(gate) whatever the recogniser wrote;
// - a registration with no function, a gate that is not a record gate, or a gate that already has a recogniser is
//   refused when it is made (at startup); origin_recognizer_problems() names it with its owning packet, and the
//   Problems panel shows each one (Warning PRJ.ORIGINS.RECOGNIZER_REFUSED, FWR-36 O3).
//
// Link rule. A registration in the shell-ui static library is dropped by the linker, and app/ is not linked into the
// tests, so each packet registers from src/shell-ui/app/fw_<pkt>_origin.cpp, pkt one of volumes, tubes, screens3,
// cosmetics, models, parts. The editor compiles every app/*.cpp; tests/fw_origin_main.cpp compiles each of those six
// files that exists into fw_origin_tests. The file therefore includes module headers only (no ImGui, nothing else from
// app/) and declares every name inside namespace echo::ui::origin_<pkt>.
struct OriginRecognizeContext {
    const model::Document&       doc;
    const script::GraphStore*    graphs;   // null when the session has no graph store
    const model::mode::ModeSpec* spec;
    std::string_view             gate;
};
using OriginRecognizer = std::vector<model::FeatureOrigin> (*)(const OriginRecognizeContext&);
struct OriginRecognizerRegistration {
    // `where` stays defaulted: the registering file's name, fw_<pkt>_origin.cpp, names the owning packet.
    OriginRecognizerRegistration(std::string_view gate, OriginRecognizer, std::string_view over_match = {},
                                 std::source_location where = std::source_location::current());
};

// Design 2.5's classification of the gates that can hold a record: every features.tsv row whose `use` is record, every
// part.* key (its ModeGraph records, rev 6 K2), and the volume_kinds rows that write one. With features.tsv not loaded
// every feature key counts (fail closed).
std::vector<std::string> record_gates();
// The record gates no usable recogniser is registered for; the rebuild refuses PRJ.ORIGINS.NO_RECOGNIZER while one is
// left and the history is incomplete (FWR-30 R4).
std::vector<std::string> unrecognised_record_gates();
// One line per refused registration: the feature by its title, why, and the owning packet; empty when none was refused.
std::vector<std::string> origin_recognizer_problems();
// Every usable recogniser's rows over the map, in registration order, checked and stamped as above.
Result<std::vector<model::FeatureOrigin>> recognised_origins(const model::Document&, const script::GraphStore*,
                                                             const model::mode::ModeSpec*);

struct RecognisedFeature {
    std::string              gate, title;   // title: evidence::gate_title(gate)
    std::size_t              count{};
    std::vector<std::string> names;
    std::string              over_match;    // the recogniser's own note, empty when none
};

struct OriginRebuildReport {
    std::size_t                    kept{};                      // rows restored with their own feature
    std::vector<RecognisedFeature> recognised;                  // rows a recogniser added, per feature
    std::size_t                    objects{}, assets{}, graphs{};   // origins.unproven rows, by kind
    std::string                    text;                        // what the user is told, by real names
};

// One undo step. Info PRJ.ORIGINS.NOT_DAMAGED, changing nothing, when the records are not damaged. Blocking
// PRJ.ORIGINS.NO_RECOGNIZER or PRJ.ORIGINS.BAD_RECOGNIZER, changing nothing, when the history is incomplete and a
// record gate has no usable recogniser, or a recogniser returned a row the registry refuses.
Result<OriginRebuildReport> rebuild_origin_records(EditorController&);

namespace detail {
// "FW-SCREENS3" for a path ending in fw_screens3_origin.cpp; empty for a file that is no packet's origin file.
std::string origin_packet(std::string_view file);
struct OriginRecognizerRow {
    std::string      gate;
    OriginRecognizer recognize{};
    std::string      over_match;
    std::string      file;   // the registering source file; its name gives the owning packet
};
struct OriginRecognizerRegistry;
// Test fixture only: the registrations are `rows`, made through the same checks, until this is destroyed. The gates in
// `verified` read as Verified meanwhile, whatever their evidence.
class ScopedOriginRecognizers {
public:
    explicit ScopedOriginRecognizers(std::vector<OriginRecognizerRow> rows, std::vector<std::string> verified = {});
    ~ScopedOriginRecognizers();
    ScopedOriginRecognizers(const ScopedOriginRecognizers&)            = delete;
    ScopedOriginRecognizers& operator=(const ScopedOriginRecognizers&) = delete;

private:
    std::unique_ptr<OriginRecognizerRegistry> saved_;
};
}  // namespace detail

}  // namespace echo::ui
