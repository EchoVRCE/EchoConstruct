#pragma once
// What is known of each feature's behaviour in a real match. A feature nobody has seen work there is offered like any
// other and carries one short note where it is picked; the export check lists its uses as information. A feature the
// game cannot do (evidence A) stays off, with its reason.
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/mode_spec.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo_contracts.hpp>

namespace echo::script { class GraphStore; }

namespace echo::ui::evidence {

enum class Evidence : u8 { Verified, Read, Assumed };            // the V | R | A cell of every gated row
std::optional<Evidence> parse(std::string_view cell) noexcept;   // "V" | "R" | "A"; anything else nullopt
std::optional<Evidence> parse(char cell) noexcept;               // published_values' char column
bool offered(Evidence) noexcept;                                 // all but Assumed
u64  generation() noexcept;                                      // counts features.tsv (re)loads

inline constexpr std::string_view kNotTestedNote = "Not tested in game yet";
std::string_view note(Evidence) noexcept;                        // kNotTestedNote for Read, else empty

// data/evidence/features.tsv: key <TAB> evidence <TAB> ig <TAB> use <TAB> carry <TAB> why. Keys are the constants of
// feature_keys.hpp.
enum class UseClass : u8 { Record, Mode, Display, None };
struct Feature { std::string key; Evidence evidence{}; std::string ig; UseClass use{}; std::string why; bool carry{true}; };
Status           load_features(const std::filesystem::path& data_dir);   // EVIDENCE.DATA.* with file:line
const Feature*   feature(std::string_view key);
// A key with no row (the table missing or damaged) is offered with the note.
bool             feature_offered(std::string_view key);
std::string_view feature_note(std::string_view key);
std::string      not_offered_why(std::string_view key);
// A gate's name for user-facing text: "tubes.move_whole" reads "tubes: move whole", "volume:push_path" "push path volume".
std::string      gate_title(std::string_view gate);

// The evidence of any gate by its key: a features.tsv key, or "<table>:<row key>" resolved by the table's owner
// (volume_kinds registers "volume"). nullopt: unknown key or no resolver; logged once per key.
using RowGateResolver = std::optional<Evidence> (*)(std::string_view row_key);
struct RowGateRegistration { RowGateRegistration(std::string_view table, RowGateResolver); };
std::optional<Evidence> gate_evidence(std::string_view gate);

// A not-Verified gate in use in the open map. `parts`: for a mode scanner's use, the indices of the ModeSpec parts it
// comes from; empty for a record use.
struct GateUse { std::string gate, what; Evidence evidence{}; std::vector<ActorId> actors; std::vector<u32> parts; };
using ModeGateScanner = void (*)(const model::mode::ModeSpec&, std::vector<GateUse>& out);
struct ModeGateScannerRegistration { ModeGateScannerRegistration(std::string_view id, ModeGateScanner); };
// `graphs` is the session's GraphStore; nullptr: every named graph counts as existing.
std::vector<GateUse> unchecked_uses(const model::Document&, const script::GraphStore* graphs,
                                    const model::mode::ModeSpec*);
// Every registered mode scanner over `spec`.
std::vector<GateUse> mode_uses(const model::mode::ModeSpec& spec);
// Whether a tool must write a record for a gate that needs no stored identity: true while it is not Verified.
bool use_record_needed(std::string_view gate);
// Whether a copy of a recorded actor carries the record: features.tsv `carry`; "volume:<key>" always; unknown gate true.
bool carries(std::string_view gate);
// The record's subject still exists and its gate is not Verified (an unknown gate counts as a use).
bool record_is_use(const model::FeatureOrigin&, const model::Document&, const script::GraphStore*);

// A pattern is gated when feature_keys.hpp or features.tsv names its part.<key>, a starter by its fw_ prefix.
inline constexpr std::string_view kTemplateNotOffered = "SCR.TEMPLATE.NOT_OFFERED";
struct TemplateGate { bool offered{true}; std::string why; std::string_view note; };
TemplateGate template_gate(bool pattern, std::string_view key);
// The gate over a whole list: a row held off says why, a row not tested in game carries the note in its sentence.
std::vector<script::StarterOffer> gated_offers(bool pattern, std::vector<script::StarterOffer>);

// The volume kind whose `starter` column names an fw_ starter, so template_gate can ask "volume:<kind>". volume_kinds
// registers it with its table.
struct StarterKind { std::string kind, why; };
using StarterKindResolver = std::optional<StarterKind> (*)(std::string_view starter);
struct StarterKindRegistration { explicit StarterKindRegistration(StarterKindResolver); };

// features.tsv missing or damaged, and a refused second StarterKindRegistration, one Problems entry each.
struct GateProblem { std::string code, message, hint; };
std::vector<GateProblem> gate_problems();

namespace detail {
// Test fixture only: replaces the features table without a file (bumps generation()).
void set_features_for_test(std::vector<Feature>);
}  // namespace detail

}  // namespace echo::ui::evidence
