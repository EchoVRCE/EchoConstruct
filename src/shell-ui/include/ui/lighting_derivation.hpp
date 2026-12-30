#pragma once

// The lighting lookup and solve side. The fit itself (its types and entry points) is declared in
// ui/lighting_fit.hpp and hashed into kFitCode; nothing in this header is (cmake/fit_sources.txt).

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ui/lighting_fit.hpp>
#include <ui/lighting_miss.hpp>

namespace echo::ui {

class EditorSession;

// ---- the shipped fit set, data/derived_lighting/ (LIGHTING-FIT-SHIP 4.2) ----------------------------------

// Refusal codes the batch may record as `refused`: reproduced, they are the level's answer, not bad luck.
inline constexpr std::string_view kDeterministicFitRefusals[] = {kUnusableStockCode, kNoStockLightmapCode};
bool is_deterministic_fit_refusal(std::string_view code);

struct FitManifestRow {
    std::string level, outcome, stock_sha256, file;   // outcome: fitted | solved | refused | unsolved | no_stock_lightmap
    double seconds = 0;
    u32 attempts = 0;
    std::string code, stages, gather_digest, note;   // stages: the FitStages a fitted level ran, comma-separated
};
struct FitManifest {
    std::string key_scheme, law_key, law_row_sha256;
    u32 fit_method = 0, baker = 0;
    std::string fit_code, fit_code_proof;   // the kFitCode it was solved by; "batch" or "proof <level> <stages> byte-identical"
    std::vector<FitManifestRow> rows;
    const FitManifestRow* row(std::string_view level) const;
};
Result<FitManifest> parse_fit_manifest(std::string_view text);
Result<FitManifest> read_fit_manifest(const std::filesystem::path& file);   // refuses a malformed line, naming it
std::string fit_manifest_text(const FitManifest&);                         // the one writer
struct ShippedManifestState {
    const FitManifest* manifest = nullptr;   // null: `why` says missing or unreadable
    std::string why;
    bool missing = false;                    // no fits.tsv at all (else it did not read)
};
const ShippedManifestState& shipped_fit_manifest();   // kept once it reads (per tier override)
std::optional<DerivedLighting> shipped_lighting(const std::string& level, const std::string& stock_sha256, const bakes::LightAssignment& law);

// Test and batch seam: redirects both lookup tiers for its lifetime. Product code never constructs one.
struct ScopedLightingTiers {
    ScopedLightingTiers(std::filesystem::path shipped, std::filesystem::path user);
    ~ScopedLightingTiers();
    ScopedLightingTiers(const ScopedLightingTiers&) = delete;
    ScopedLightingTiers& operator=(const ScopedLightingTiers&) = delete;
};

// The one writer of a .lighting file: <name>.tmp, flushed, then renamed over <name>.
Status write_derived_lighting_file(const std::filesystem::path& dir, const DerivedLighting&);

// ---- the batch's attempts (4.3) -------------------------------------------------------------------------

// One line of <Stage>\attempts\<level>.tsv. fit_key is law_fit_key(law) + ":" + kFitCode.
struct FitAttempt {
    std::string fit_key, stock_sha256;
    u32 attempt = 0;
    std::string code, reason_id;
    double seconds = 0;
    std::string message;   // recorded, never compared
};
// --solve-level's attempt for a level its data/solved_lighting file covers: the editor makes no lighting request for
// it, so no fit applies. reason_id is that file's SHA-256, so the attempt counts only for the file that ships.
inline constexpr std::string_view kSolvedLightingCode = "FIT.SOLVED_LIGHTING";
// The data/solved_lighting file a stock import of `level` applies (shipped_solved_lighting_dir()/<level>.tsv) and
// its SHA-256; both empty when none ships.
struct SolvedLightingFile {
    std::filesystem::path path;
    std::string sha256;
};
SolvedLightingFile shipped_solved_lighting_file(const std::string& level);
enum class FitOutcome : u8 { Pending, Fitted, Refused, Unsolved, Solved };
// A deterministic refusal counts once it is reproduced: `refusal_repeats` distinct attempts with the same code and
// reason_id. `max_attempts` distinct attempts without that or a fit make the level unsolved.
struct FitAttemptRule {
    u32 refusal_repeats = 2;
    u32 max_attempts = 3;
};
// `attempts` are the current key's (current_fit_attempts); a valid file is a fit whatever they say.
FitOutcome classify_fit_attempts(const std::vector<FitAttempt>&, bool has_valid_file, FitAttemptRule rule = {});
// The attempts made under this fit key and stock lightmap; `ignored` counts the rest.
std::vector<FitAttempt> current_fit_attempts(const std::vector<FitAttempt>& all, std::string_view fit_key,
                                             std::string_view stock_sha256, u32* ignored = nullptr);
// A successful solve's attempt line: its code, with the stages that ran as the message.
inline constexpr std::string_view kFitOkCode = "FIT.OK";
std::string fit_attempt_line(const FitAttempt&);   // fit_key, stock_sha256, attempt, code, reason_id, seconds, message
std::vector<FitAttempt> read_fit_attempts(const std::filesystem::path& file, u32* malformed = nullptr);

// data/derived_lighting/unsolved_approved.tsv: rows added by hand (`level  law_key  approved_on  reason`),
// empty by default. A missing file is no approvals.
struct UnsolvedApproval {
    std::string level, law_key, approved_on, reason;
};
Result<std::vector<UnsolvedApproval>> read_unsolved_approvals(const std::filesystem::path& file);
// The shared approval check (check_package 8b, lighting_ship_tests): every unsolved row needs an approval under the
// manifest's law key, and every approval needs an unsolved row. Lines carry no FAIL prefix.
struct ApprovalCheck {
    std::vector<std::string> failures;
    std::vector<std::string> approved;   // "<level> ships unsolved (<reason>)"
};
ApprovalCheck check_unsolved_approvals(const FitManifest&, const std::vector<UnsolvedApproval>&);

// The shipped gather digests against this PC's corpus (the lighting_ship_gather_digest row and check_package): for
// every fitted row, gather_digest() of the level must equal the row's. `session` opens each level in turn.
struct GatherDigestReport {
    bool evaluable = false;              // false: `not_evaluable` says why (no corpus, no fitted row); a package check FAILs
    std::string not_evaluable;
    u32 checked = 0;
    std::vector<std::string> failures;   // "<level>: lighting inputs changed (...)"
    double seconds = 0;
};
GatherDigestReport check_gather_digests(EditorSession& session, const std::filesystem::path& corpus,
                                        const FitManifest& manifest, const bakes::LightAssignment& law);

// ---- the lookup's miss and the notices (4.4) -------------------------------------------------------------

// The '*' law as global_light_law() found it.
struct LawLoad {
    bakes::LightAssignment law;
    enum class Origin : u8 { Table, Missing, Unreadable, NoStarRow } origin = Origin::Table;
    std::string why;
};
LawLoad global_light_law_load();

LightingMiss classify_lighting_miss(const ShippedManifestState&, const LawLoad&, const std::string& level,
                                    const std::string& stock_sha256);
// The reason after "Approximate lighting on <Level>: "; `detail` fills the miss's parenthesis (the baker numbers,
// the law's why, the refusal).
std::string lighting_miss_text(LightingMiss, std::string_view detail);
// The parenthesis lighting_miss_text takes for this miss: the numbers that differ, the law's why, the refusal.
std::string lighting_miss_detail(LightingMiss, const ShippedManifestState&, const LawLoad&, const std::string& level);

// Why Solve lighting (slow) cannot start now, or empty when it can. The menu, the Light panel and the agent show it.
std::string solve_lighting_blocked(const EditorSession&, bool job_running, bool bake_running);

// ---- the first-run check (4.7) ---------------------------------------------------------------------------

struct ShippedLightingReport {
    u32 fitted = 0, fitted_hit = 0, solved = 0, refused = 0, unsolved = 0, without_lightmaps = 0;
    std::vector<std::string> failures;   // empty: every roster level gets the editor's expected answer
};
ShippedLightingReport check_shipped_lighting(const std::filesystem::path& corpus, const std::filesystem::path& roster,
                                             const bakes::LightAssignment& law);

}  // namespace echo::ui
