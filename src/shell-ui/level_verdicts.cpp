#include <ui/level_verdicts.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <system_error>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/blob_ref.hpp>

namespace echo::ui {

namespace {

constexpr std::string_view kColumns = "level_sha256\tlevel\tvolumes\tvolumes_evidence\treflections\treflections_evidence";

Diagnostic refusal(std::string message) {
    return {Severity::Blocking, "BAKE.LEVEL_VERDICTS", std::move(message), std::string(kLevelVerdictsFile), {}};
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    for (;;) {
        const std::size_t tab = line.find('\t');
        cells.push_back(line.substr(0, tab));
        if (tab == std::string_view::npos) return cells;
        line.remove_prefix(tab + 1);
    }
}

bool is_sha256_hex(std::string_view s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string sha256_hex_of(std::span<const u8> bytes) {
    const Result<model::Sha256> sha = persist::sha256(bytes);
    return sha.ok() ? persist::sha256_hex(sha.value()) : std::string();
}

bool read_file(const std::filesystem::path& path, std::vector<u8>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

}  // namespace

Result<std::vector<LevelVerdictRow>> parse_level_verdicts(std::string_view tsv) {
    using R = Result<std::vector<LevelVerdictRow>>;
    std::vector<LevelVerdictRow> rows;
    bool header = false;
    while (!tsv.empty()) {
        const std::size_t end = tsv.find('\n');
        std::string_view line = tsv.substr(0, end);
        tsv = end == std::string_view::npos ? std::string_view{} : tsv.substr(end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        if (!header) {
            if (line != kColumns) return R(std::vector<Diagnostic>{refusal("the first row is not the column header \"" + std::string(kColumns) + "\".")});
            header = true;
            continue;
        }
        const std::vector<std::string_view> cells = split_tabs(line);
        const std::string where = "the row \"" + std::string(line) + "\"";
        if (cells.size() != 6) return R(std::vector<Diagnostic>{refusal(where + " has " + std::to_string(cells.size()) + " cells, not 6.")});
        LevelVerdictRow row;
        row.level_sha256 = cells[0];
        row.level = cells[1];
        if (!is_sha256_hex(row.level_sha256)) return R(std::vector<Diagnostic>{refusal(where + " is not keyed by 64 lowercase hex digits.")});
        if (row.level.empty()) return R(std::vector<Diagnostic>{refusal(where + " names no level.")});
        if (cells[2] == "baked") row.volumes = VolumeVerdict::Baked;
        else if (cells[2] != "original") return R(std::vector<Diagnostic>{refusal(where + ": volumes must be baked or original.")});
        if (cells[4] == "recaptured") row.reflections = ReflectionVerdict::Recaptured;
        else if (cells[4] != "original") return R(std::vector<Diagnostic>{refusal(where + ": reflections must be recaptured or original.")});
        if (row.volumes == VolumeVerdict::Baked && cells[3].empty()) return R(std::vector<Diagnostic>{refusal(where + " bakes volumes with no gate numbers.")});
        if (row.reflections == ReflectionVerdict::Recaptured && cells[5].empty())
            return R(std::vector<Diagnostic>{refusal(where + " re-captures reflections with no gate numbers.")});
        row.volumes_evidence = cells[3];
        row.reflections_evidence = cells[5];
        if (find_level_verdict(rows, row.level_sha256) || std::any_of(rows.begin(), rows.end(), [&](const LevelVerdictRow& r) { return r.level == row.level; }))
            return R(std::vector<Diagnostic>{refusal(where + " repeats a level or a hash.")});
        rows.push_back(std::move(row));
    }
    if (!header) return R(std::vector<Diagnostic>{refusal("the table has no column header.")});
    return rows;
}

std::string format_level_verdicts(const std::vector<LevelVerdictRow>& rows) {
    std::string out =
        "# Per-level bake verdicts (ui/level_verdicts.hpp), written by the gates, never by hand:\n"
        "#   bake_volume_tests --write-verdicts      the volumes columns (every volume gate on the level passes)\n"
        "#   probe_capture_tests --write-verdicts    the reflections columns (G-LOOK (a)+(b) and its must-fails)\n"
        "# Keyed by stock_level_sha256 of the level in the extract; level_verdicts_tests fails on a stale key.\n";
    out += kColumns;
    out += '\n';
    for (const LevelVerdictRow& r : rows) {
        out += r.level_sha256 + '\t' + r.level + '\t' + (r.volumes == VolumeVerdict::Baked ? "baked" : "original") + '\t' + r.volumes_evidence + '\t'
             + (r.reflections == ReflectionVerdict::Recaptured ? "recaptured" : "original") + '\t' + r.reflections_evidence + '\n';
    }
    return out;
}

const LevelVerdictRow* find_level_verdict(const std::vector<LevelVerdictRow>& rows, std::string_view level_sha256) {
    const auto found = std::find_if(rows.begin(), rows.end(), [&](const LevelVerdictRow& r) { return r.level_sha256 == level_sha256; });
    return found == rows.end() ? nullptr : &*found;
}

LevelVerdictRow& upsert_level_verdict(std::vector<LevelVerdictRow>& rows, std::string_view level_sha256, std::string_view level) {
    auto found = std::find_if(rows.begin(), rows.end(), [&](const LevelVerdictRow& r) { return r.level == level; });
    if (found == rows.end()) {
        rows.push_back(LevelVerdictRow{std::string(level_sha256), std::string(level)});
        return rows.back();
    }
    if (found->level_sha256 != level_sha256) *found = LevelVerdictRow{std::string(level_sha256), std::string(level)};
    return *found;
}

std::vector<std::filesystem::path> stock_level_files(const std::filesystem::path& corpus, std::string_view level) {
    std::vector<std::filesystem::path> files;
    if (corpus.empty() || level.empty()) return files;
    const std::string             by_name = std::string(level) + ".bin";
    const foundation::HexKey      by_hash(static_cast<u64>(rad_hash(level)), foundation::kStemBin);

    std::error_code ec;
    std::vector<std::filesystem::path> buckets;
    for (const auto& entry : std::filesystem::directory_iterator(corpus, ec))
        if (entry.is_directory(ec)) buckets.push_back(entry.path());
    std::sort(buckets.begin(), buckets.end());

    for (const std::filesystem::path& bucket : buckets) {
        for (std::filesystem::path file : {bucket / by_name, bucket / by_hash}) {
            if (!std::filesystem::is_regular_file(file, ec)) continue;
            files.push_back(std::move(file));
            break;
        }
    }
    return files;
}

std::string stock_level_sha256(const std::filesystem::path& corpus, std::string_view level) {
    std::string listing;
    std::vector<u8> bytes;
    for (const std::filesystem::path& file : stock_level_files(corpus, level)) {
        if (!read_file(file, bytes)) return {};
        listing += echo::path_utf8(file.parent_path().filename()) + '\t' + sha256_hex_of(bytes) + '\n';
    }
    if (listing.empty()) return {};
    return sha256_hex_of(std::span<const u8>(reinterpret_cast<const u8*>(listing.data()), listing.size()));
}

std::vector<LevelVerdictRow> shipped_level_verdicts() {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return {};
    const std::filesystem::path dir = std::filesystem::path(exe).parent_path();
    std::vector<std::filesystem::path> candidates{dir / "bake" / kLevelVerdictsFile};
    std::filesystem::path up = dir;
    for (int level = 0; level < 6 && up.has_relative_path(); ++level, up = up.parent_path()) candidates.push_back(up / "data" / kLevelVerdictsFile);
    for (const std::filesystem::path& candidate : candidates) {
        std::ifstream file(candidate, std::ios::binary);
        if (!file) continue;
        const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        Result<std::vector<LevelVerdictRow>> rows = parse_level_verdicts(text);
        return rows.ok() ? std::move(rows.value()) : std::vector<LevelVerdictRow>{};
    }
    return {};
}

LevelParts level_parts(const std::filesystem::path& corpus, std::string_view level) {
    const std::vector<LevelVerdictRow> rows = shipped_level_verdicts();
    if (rows.empty()) return {};
    const LevelVerdictRow* row = find_level_verdict(rows, stock_level_sha256(corpus, level));
    if (!row) return {};
    return {row->volumes == VolumeVerdict::Baked, row->reflections == ReflectionVerdict::Recaptured};
}

}  // namespace echo::ui
