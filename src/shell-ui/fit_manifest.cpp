// The shipped fit set's manifest (data/derived_lighting/fits.tsv), the batch's attempts and their classifier, the
// unsolved approvals, the gather-digest check and the lookup's miss (LIGHTING-FIT-SHIP 4.2-4.4).
#include <ui/lighting_derivation.hpp>
#include <ui/lighting_refusal.hpp>

#include <algorithm>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include <ui/map_builder.hpp>
#include <ui/session.hpp>

#include <echo/persistence/blob_ref.hpp>
#include <ui/solved_lighting.hpp>

namespace echo::ui {
namespace {

constexpr std::string_view kManifestTitle =
    "# EchoConstruct shipped lighting fits. Written by tools/ship_lighting_fits.ps1; never edit by hand.";
constexpr std::string_view kManifestColumns =
    "level\toutcome\tstock_lightmap_sha256\tfile\tseconds\tattempts\tcode\tstages\tgather_digest\tnote";
constexpr std::size_t kManifestCells = 10;
constexpr std::string_view kOutcomes[] = {"fitted", "solved", "refused", "unsolved", "no_stock_lightmap"};
constexpr std::string_view kHeaderKeys[] = {"key_scheme", "law_key", "law_row_sha256", "fit_method",
                                            "baker",      "fit_code", "fit_code_proof"};
constexpr std::string_view kApprovalColumns = "level\tlaw_key\tapproved_on\treason";

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    for (;;) {
        const std::size_t tab = line.find('\t');
        cells.push_back(line.substr(0, tab));
        if (tab == std::string_view::npos) return cells;
        line.remove_prefix(tab + 1);
    }
}

bool is_iso_date(std::string_view text) {
    if (text.size() != 10) return false;
    for (std::size_t i = 0; i < text.size(); ++i)
        if (i == 4 || i == 7 ? text[i] != '-' : text[i] < '0' || text[i] > '9') return false;
    return true;
}

std::string one_line(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return out;
}

std::string cell(std::string_view text) { return text.empty() ? std::string("-") : one_line(text); }
std::string from_cell(std::string_view text) { return text == "-" ? std::string() : std::string(text); }

template <class N>
bool parse_number(std::string_view text, N& out) {
    return !text.empty() && std::from_chars(text.data(), text.data() + text.size(), out).ec == std::errc{};
}

std::optional<std::string> read_text(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Calls `line` with each line (CR stripped) and its 1-based number until it returns false.
template <class F>
void for_each_line(std::string_view text, F&& line) {
    u32 number = 0;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view l = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
        if (!line(++number, l)) return;
    }
}

Diagnostic ship_refusal(std::string message, std::string subject) {
    return {Severity::Blocking, "LIGHTING.SHIP.MANIFEST", std::move(message), std::move(subject), {}};
}

}  // namespace

bool is_deterministic_fit_refusal(std::string_view code) {
    return std::ranges::find(kDeterministicFitRefusals, code) != std::end(kDeterministicFitRefusals);
}

const FitManifestRow* FitManifest::row(std::string_view level) const {
    const auto found = std::ranges::find(rows, level, &FitManifestRow::level);
    return found == rows.end() ? nullptr : &*found;
}

std::string fit_manifest_text(const FitManifest& m) {
    std::string out(kManifestTitle);
    out += '\n';
    const auto header = [&out](std::string_view key, const std::string& value) {
        out += '#';
        out += key;
        out += '\t';
        out += value;
        out += '\n';
    };
    header("key_scheme", m.key_scheme);
    header("law_key", m.law_key);
    header("law_row_sha256", m.law_row_sha256);
    header("fit_method", std::to_string(m.fit_method));
    header("baker", std::to_string(m.baker));
    header("fit_code", m.fit_code);
    header("fit_code_proof", m.fit_code_proof);
    out += kManifestColumns;
    out += '\n';
    for (const FitManifestRow& r : m.rows) {
        out += r.level + '\t' + r.outcome + '\t' + cell(r.stock_sha256) + '\t' + cell(r.file) + '\t' +
               std::to_string(std::llround(r.seconds)) + '\t' + std::to_string(r.attempts) + '\t' + cell(r.code) + '\t' +
               cell(r.stages) + '\t' + cell(r.gather_digest) + '\t' + cell(r.note) + '\n';
    }
    return out;
}

Result<FitManifest> parse_fit_manifest(std::string_view text) {
    FitManifest m;
    std::set<std::string, std::less<>> headers, levels;
    std::map<std::string, std::string> level_of_file;
    bool columns = false;
    std::string error;
    for_each_line(text, [&](u32 number, std::string_view line) {
        const auto bad = [&](const std::string& what) {
            error = "line " + std::to_string(number) + " " + what;
            return false;
        };
        if (line.empty() || line == "#" || line.starts_with("# ")) return true;
        if (line.front() == '#') {
            const std::vector<std::string_view> kv = split_tabs(line.substr(1));
            if (kv.size() != 2 || std::ranges::find(kHeaderKeys, kv[0]) == std::end(kHeaderKeys))
                return bad("is not a known '#key<tab>value' header (\"" + one_line(line) + "\")");
            if (columns) return bad("is a header after the column line");
            if (!headers.emplace(kv[0]).second) return bad("repeats the #" + std::string(kv[0]) + " header");
            const std::string value(kv[1]);
            if (kv[0] == "key_scheme") m.key_scheme = value;
            else if (kv[0] == "law_key") m.law_key = value;
            else if (kv[0] == "law_row_sha256") m.law_row_sha256 = value;
            else if (kv[0] == "fit_code") m.fit_code = value;
            else if (kv[0] == "fit_code_proof") m.fit_code_proof = value;
            else if (!parse_number(kv[1], kv[0] == "baker" ? m.baker : m.fit_method))
                return bad("has #" + std::string(kv[0]) + " \"" + value + "\", which is not a number");
            return true;
        }
        if (!columns) {
            if (line != kManifestColumns) return bad("is not the column line \"" + one_line(kManifestColumns) + "\"");
            columns = true;
            return true;
        }
        const std::vector<std::string_view> cells = split_tabs(line);
        if (cells.size() != kManifestCells)
            return bad("has " + std::to_string(cells.size()) + " cells, not " + std::to_string(kManifestCells));
        FitManifestRow r;
        r.level = cells[0];
        r.outcome = cells[1];
        r.stock_sha256 = from_cell(cells[2]);
        r.file = from_cell(cells[3]);
        r.code = from_cell(cells[6]);
        r.stages = from_cell(cells[7]);
        r.gather_digest = from_cell(cells[8]);
        r.note = from_cell(cells[9]);
        if (r.level.empty() || r.level == "-") return bad("has no level");
        if (std::ranges::find(kOutcomes, r.outcome) == std::end(kOutcomes))
            return bad("has outcome \"" + r.outcome + "\" (fitted, solved, refused, unsolved or no_stock_lightmap)");
        if (!parse_number(cells[4], r.seconds) || !parse_number(cells[5], r.attempts))
            return bad("has seconds or attempts that are not numbers");
        if (!levels.insert(r.level).second) return bad("repeats level " + r.level);
        const bool fitted = r.outcome == "fitted";
        if (fitted && (r.file.empty() || r.stock_sha256.empty())) return bad("is fitted with no file or stock digest");
        const bool solved = r.outcome == "solved";
        if (solved && r.file != r.level + ".tsv") return bad("is solved but does not name its solved lighting file " + r.level + ".tsv");
        if (!fitted && !solved && !r.file.empty()) return bad("names a file but is " + r.outcome);
        if (fitted) {
            // NTFS names ignore case, so two rows that differ only in case would still write one file.
            std::string folded = r.file;
            std::ranges::transform(folded, folded.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
            if (const auto [at, fresh] = level_of_file.emplace(std::move(folded), r.level); !fresh)
                return bad("names file " + r.file + ", which level " + at->second + " already names; two levels never share a fit file");
        }
        if ((r.outcome == "no_stock_lightmap") != r.stock_sha256.empty())
            return bad(r.stock_sha256.empty() ? "has no stock digest" : "is no_stock_lightmap with a stock digest");
        m.rows.push_back(std::move(r));
        return true;
    });
    if (error.empty()) {
        for (const std::string_view key : kHeaderKeys)
            if (!headers.contains(key)) {
                error = "has no #" + std::string(key) + " header";
                break;
            }
        if (error.empty() && !columns) error = "has no column line";
    }
    if (!error.empty()) return Result<FitManifest>(std::vector<Diagnostic>{ship_refusal("fits.tsv " + error + ".", "fits.tsv")});
    return m;
}

Result<FitManifest> read_fit_manifest(const std::filesystem::path& file) {
    const std::optional<std::string> text = read_text(file);
    if (!text) return Result<FitManifest>(std::vector<Diagnostic>{ship_refusal(path_utf8(file) + " does not open.", path_utf8(file))});
    Result<FitManifest> m = parse_fit_manifest(*text);
    if (m.ok()) return m;
    Diagnostic d = m.diagnostics().front();
    d.message = path_utf8(file) + ": " + d.message;
    return Result<FitManifest>(std::vector<Diagnostic>{std::move(d)});
}

const ShippedManifestState& shipped_fit_manifest() {
    struct Loaded {
        FitManifest manifest;
        ShippedManifestState state;
    };
    static std::mutex mutex;
    static std::map<std::filesystem::path, std::unique_ptr<Loaded>> by_dir;
    const std::filesystem::path dir = shipped_lighting_dir();
    std::lock_guard lock(mutex);
    std::unique_ptr<Loaded>& slot = by_dir[dir];
    if (slot && slot->state.manifest) return slot->state;
    if (!slot) slot = std::make_unique<Loaded>();   // a failed read may have been a passing lock, so it is tried again
    const std::filesystem::path file = dir / "fits.tsv";
    std::error_code ec;
    if (dir.empty() || !std::filesystem::exists(file, ec)) {
        slot->state = {nullptr, dir.empty() ? "no derived_lighting folder in this installation" : "no " + path_utf8(file), true};
        return slot->state;
    }
    Result<FitManifest> m = read_fit_manifest(file);
    if (!m.ok()) {
        slot->state = {nullptr, m.diagnostics().front().message, false};
        return slot->state;
    }
    slot->manifest = std::move(m.value());
    slot->state = {&slot->manifest, {}, false};
    return slot->state;
}

// ---- the batch's attempts --------------------------------------------------------------------------------

std::vector<FitAttempt> current_fit_attempts(const std::vector<FitAttempt>& all, std::string_view fit_key,
                                             std::string_view stock_sha256, u32* ignored) {
    std::vector<FitAttempt> current;
    for (const FitAttempt& a : all)
        if (a.fit_key == fit_key && a.stock_sha256 == stock_sha256) current.push_back(a);
    if (ignored) *ignored = static_cast<u32>(all.size() - current.size());
    return current;
}

FitOutcome classify_fit_attempts(const std::vector<FitAttempt>& attempts, bool has_valid_file, FitAttemptRule rule) {
    if (has_valid_file) return FitOutcome::Fitted;
    if (std::ranges::any_of(attempts, [](const FitAttempt& a) { return a.code == kSolvedLightingCode; })) return FitOutcome::Solved;
    std::map<std::pair<std::string, std::string>, std::set<u32>> refusals;   // (code, reason_id) -> attempt numbers
    std::set<u32> distinct;
    for (const FitAttempt& a : attempts) {
        distinct.insert(a.attempt);
        if (!is_deterministic_fit_refusal(a.code) || a.reason_id.empty()) continue;
        std::set<u32>& seen = refusals[{a.code, a.reason_id}];
        seen.insert(a.attempt);
        if (seen.size() >= rule.refusal_repeats) return FitOutcome::Refused;
    }
    return distinct.size() >= rule.max_attempts ? FitOutcome::Unsolved : FitOutcome::Pending;
}

SolvedLightingFile shipped_solved_lighting_file(const std::string& level) {
    const std::filesystem::path file = shipped_solved_lighting_dir() / (level + ".tsv");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return {};
    std::ifstream in(file, std::ios::binary);
    const std::vector<u8> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    Result<model::Sha256> sha = persist::sha256(bytes);
    return in && sha.ok() ? SolvedLightingFile{file, persist::sha256_hex(sha.value())} : SolvedLightingFile{};
}

std::string fit_attempt_line(const FitAttempt& a) {
    char seconds[32];
    std::snprintf(seconds, sizeof seconds, "%.1f", a.seconds);
    return cell(a.fit_key) + '\t' + cell(a.stock_sha256) + '\t' + std::to_string(a.attempt) + '\t' + cell(a.code) + '\t' +
           cell(a.reason_id) + '\t' + seconds + '\t' + cell(a.message);
}

std::vector<FitAttempt> read_fit_attempts(const std::filesystem::path& file, u32* malformed) {
    std::vector<FitAttempt> attempts;
    u32 bad = 0;
    if (const std::optional<std::string> text = read_text(file)) {
        for_each_line(*text, [&](u32, std::string_view line) {
            if (line.empty()) return true;
            const std::vector<std::string_view> cells = split_tabs(line);
            FitAttempt a;
            if (cells.size() != 7 || !parse_number(cells[2], a.attempt) || !parse_number(cells[5], a.seconds)) {
                ++bad;   // a line cut short by a killed writer
                return true;
            }
            a.fit_key = from_cell(cells[0]);
            a.stock_sha256 = from_cell(cells[1]);
            a.code = from_cell(cells[3]);
            a.reason_id = from_cell(cells[4]);
            a.message = from_cell(cells[6]);
            attempts.push_back(std::move(a));
            return true;
        });
    }
    if (malformed) *malformed = bad;
    return attempts;
}

// ---- the unsolved approvals ----------------------------------------------------------------------

Result<std::vector<UnsolvedApproval>> read_unsolved_approvals(const std::filesystem::path& file) {
    using R = Result<std::vector<UnsolvedApproval>>;
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return std::vector<UnsolvedApproval>{};
    const std::optional<std::string> text = read_text(file);
    if (!text) return R(std::vector<Diagnostic>{ship_refusal(path_utf8(file) + " does not open.", path_utf8(file))});
    std::vector<UnsolvedApproval> approvals;
    bool header = false;
    std::string error;
    for_each_line(*text, [&](u32 number, std::string_view line) {
        if (line.empty() || line.front() == '#') return true;
        if (!header) {
            header = line == kApprovalColumns;
            if (!header) error = "line " + std::to_string(number) + " is not the column line \"" + one_line(kApprovalColumns) + "\"";
            return header;
        }
        const std::vector<std::string_view> cells = split_tabs(line);
        if (cells.size() != 4 || cells[0].empty() || cells[1].empty()) {
            error = "line " + std::to_string(number) + " is not 'level, law_key, approved_on, reason'";
            return false;
        }
        if (!is_iso_date(cells[2]) || cells[3].find_first_not_of(" \r") == std::string_view::npos) {
            error = "line " + std::to_string(number) + " needs an approval date (YYYY-MM-DD) and a reason";
            return false;
        }
        if (std::ranges::find(approvals, cells[0], &UnsolvedApproval::level) != approvals.end()) {
            error = "line " + std::to_string(number) + " approves " + std::string(cells[0]) + " twice";
            return false;
        }
        approvals.push_back({std::string(cells[0]), std::string(cells[1]), std::string(cells[2]), std::string(cells[3])});
        return true;
    });
    if (!error.empty()) return R(std::vector<Diagnostic>{ship_refusal(path_utf8(file) + ": " + error + ".", path_utf8(file))});
    return approvals;
}

ApprovalCheck check_unsolved_approvals(const FitManifest& m, const std::vector<UnsolvedApproval>& approvals) {
    ApprovalCheck check;
    for (const FitManifestRow& r : m.rows) {
        if (r.outcome != "unsolved") continue;
        const auto approval = std::ranges::find(approvals, r.level, &UnsolvedApproval::level);
        if (approval == approvals.end())
            check.failures.push_back(r.level + " is unsolved and not approved; re-run tools\\ship_lighting_fits.ps1, or "
                                     "add it to data\\derived_lighting\\unsolved_approved.tsv");
    }
    for (const UnsolvedApproval& a : approvals) {
        const FitManifestRow* r = m.row(a.level);
        if (!r || r->outcome != "unsolved")
            check.failures.push_back("approval for " + a.level + " names a level the manifest calls " +
                                     (r ? r->outcome : std::string("nothing")) + ", not unsolved");
        else if (a.law_key != m.law_key)
            check.failures.push_back("approval for " + a.level + " was given under another law key");
        else
            check.approved.push_back(a.level + " ships unsolved (" + a.reason + ")");
    }
    return check;
}

// ---- the gather digest -----------------------------------------------------------------------------------

GatherDigestReport check_gather_digests(EditorSession& session, const std::filesystem::path& corpus,
                                        const FitManifest& manifest, const bakes::LightAssignment& law) {
    GatherDigestReport report;
    std::error_code ec;
    if (corpus.empty() || !std::filesystem::is_directory(corpus, ec)) {
        report.not_evaluable = "no game corpus at \"" + path_utf8(corpus) + "\"";
        return report;
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (const FitManifestRow& r : manifest.rows) {
        if (r.outcome != "fitted") continue;
        ++report.checked;
        if (r.gather_digest.empty()) {
            report.failures.push_back(r.level + ": the shipped lighting records no gather digest; re-run tools\\ship_lighting_fits.ps1");
            continue;
        }
        if (Status opened = session.open_stock_level(corpus, r.level); !opened.ok()) {
            report.failures.push_back(r.level + ": the level does not open (" + opened.diagnostics().front().message + ")");
            continue;
        }
        Result<std::string> digest = gather_digest(snapshot_for_export(session), law);
        if (!digest.ok())
            report.failures.push_back(r.level + ": the gather refuses (" + digest.diagnostics().front().message + ")");
        else if (digest.value() != r.gather_digest)
            report.failures.push_back(r.level + ": lighting inputs changed (gather digest " + digest.value() + ", shipped " +
                                      r.gather_digest + "); re-run tools\\ship_lighting_fits.ps1");
    }
    report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    report.evaluable = report.checked > 0;
    if (!report.evaluable) report.not_evaluable = "the manifest lists no fitted level";
    return report;
}

// ---- the lookup's miss -----------------------------------------------------------------------------------

LightingMiss classify_lighting_miss(const ShippedManifestState& shipped, const LawLoad& law, const std::string& level,
                                    const std::string& stock_sha256) {
    if (!shipped.manifest) return shipped.missing ? LightingMiss::ShippedMissing : LightingMiss::ShippedUnreadable;
    const FitManifest& m = *shipped.manifest;
    if (m.fit_method != bakes::kLightFitMethodVersion || m.baker != bakes::kBakerVersion || m.key_scheme != bakes::kFitKeyScheme)
        return LightingMiss::BuildMismatch;
    if (law.origin != LawLoad::Origin::Table) return LightingMiss::LawMissing;
    if (m.law_key != bakes::law_fit_key(law.law)) return LightingMiss::LawChanged;
    const FitManifestRow* row = m.row(level);
    if (!row) return LightingMiss::NeverSolved;
    if (row->stock_sha256 != stock_sha256) return LightingMiss::GameFilesDiffer;
    if (row->outcome == "unsolved") return LightingMiss::NotSolvedAtBuild;
    if (row->outcome == "refused") return LightingMiss::CannotCalibrate;
    if (row->outcome == "solved") return LightingMiss::MapWithoutValues;
    // A fitted row the lookup missed: its file is gone, does not parse or is not current.
    return LightingMiss::ShippedUnreadable;
}

std::string lighting_miss_detail(LightingMiss miss, const ShippedManifestState& shipped, const LawLoad& law, const std::string& level) {
    switch (miss) {
        case LightingMiss::BuildMismatch: {
            if (!shipped.manifest) return {};
            const FitManifest& m = *shipped.manifest;
            if (m.baker != bakes::kBakerVersion)
                return "light baker " + std::to_string(bakes::kBakerVersion) + ", solved with " + std::to_string(m.baker);
            if (m.fit_method != bakes::kLightFitMethodVersion)
                return "fit method " + std::to_string(bakes::kLightFitMethodVersion) + ", solved with " + std::to_string(m.fit_method);
            return "fit key scheme " + std::string(bakes::kFitKeyScheme) + ", solved with " + m.key_scheme;
        }
        case LightingMiss::LawMissing: return law.why;
        case LightingMiss::CannotCalibrate: {
            const FitManifestRow* row = shipped.manifest ? shipped.manifest->row(level) : nullptr;
            return row ? plain_refusal_reason(level, row->note) : std::string();
        }
        default: return {};
    }
}

// The texts are the fit's own (light_fit_stages.cpp, bakes::unusable_fit_level), which shipped fits.tsv notes carry.
std::string plain_refusal_reason(std::string_view level, std::string_view refusal) {
    std::string_view r = refusal;
    if (!level.empty() && r.starts_with(level) && r.substr(level.size()).starts_with(": ")) r.remove_prefix(level.size() + 2);
    while (r.ends_with('.')) r.remove_suffix(1);
    constexpr std::string_view kCannotCalibrate = "the stock lightmap cannot calibrate this level: ";
    if (r.starts_with(kCannotCalibrate)) r.remove_prefix(kCannotCalibrate.size());
    constexpr std::string_view kTooFew = "it has too few places to compare with";
    if (r == "no odd-chart samples" || r == "no even-chart samples") return std::string(kTooFew);
    constexpr std::string_view kBlack = " % of the samples read black stock";
    if (const std::size_t at = r.find(kBlack);
        at != std::string_view::npos && at > 0 && std::ranges::all_of(r.substr(0, at), [](char c) { return c >= '0' && c <= '9'; }))
        return "it is " + std::string(r.substr(0, at)) + " % black, so " + std::string(kTooFew);
    constexpr std::string_view kNoTexture = "it has no stock lightmap: its lightmap resource names no texture, so ";
    if (r.starts_with(kNoTexture)) return "there is none, so " + std::string(r.substr(kNoTexture.size()));
    return std::string(r);
}

std::string lighting_miss_text(LightingMiss miss, std::string_view detail) {
    const std::string paren = detail.empty() ? std::string() : " (" + std::string(detail) + ")";
    switch (miss) {
        case LightingMiss::ShippedMissing:
            return "the solved lighting that ships with EchoConstruct is missing from this installation; reinstall EchoConstruct";
        case LightingMiss::ShippedUnreadable:
            return "the solved lighting that ships with EchoConstruct could not be read. Open the map again, and reinstall EchoConstruct "
                   "only if this comes back";
        case LightingMiss::MapWithoutValues: return "this map was made without the light values that now ship for this level";
        case LightingMiss::BuildMismatch:
            return "this EchoConstruct build bakes light differently from the one its shipped lighting was solved with" + paren;
        case LightingMiss::LawMissing:
            return "the lighting law table data\\bake_calibration.tsv is missing or does not read" + paren;
        case LightingMiss::LawChanged:
            return "the lighting law in data\\bake_calibration.tsv was changed after the shipped lighting was solved";
        case LightingMiss::NeverSolved: return "no solved lighting ships for this level";
        case LightingMiss::GameFilesDiffer:
            return "your game's lightmaps for this level differ from the ones its shipped lighting was solved for";
        case LightingMiss::NotSolvedAtBuild:
            return "its lighting could not be solved when this EchoConstruct release was built";
        case LightingMiss::CannotCalibrate: return "its original lightmap can't be used as a guide" + paren;
    }
    return "its solved lighting cannot be used";
}

}  // namespace echo::ui
