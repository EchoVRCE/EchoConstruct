#pragma once
// data/bake_level_verdicts.tsv: which stock levels' edited maps bake their own irradiance volumes and
// re-capture their reflection probes. A row is keyed by the level's content hash (stock_level_sha256), so
// a game update that changes the level drops it back to the original parts until the gates run again.
// The gates write their own columns with the numbers that decided them (bake_volume_tests and
// probe_capture_tests --write-verdicts); those runs fail when a listed verdict disagrees with what they
// measure, and level_verdicts_tests fails when a listed level no longer hashes to its row. A level with no
// row, or with an empty verdict, keeps its original volumes and reflections, and its badge says so.
// A blank map is not decided here: its bake is gated when it runs (G-LOOK (c), G-V2).
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui {

enum class VolumeVerdict { Original, Baked };
enum class ReflectionVerdict { Original, Recaptured };

struct LevelVerdictRow {
    std::string       level_sha256;   // 64 hex, stock_level_sha256
    std::string       level;          // the name the gates ran it under, to recompute the hash
    VolumeVerdict     volumes{VolumeVerdict::Original};
    std::string       volumes_evidence;
    ReflectionVerdict reflections{ReflectionVerdict::Original};
    std::string       reflections_evidence;
};

inline constexpr std::string_view kLevelVerdictsFile = "bake_level_verdicts.tsv";

Result<std::vector<LevelVerdictRow>> parse_level_verdicts(std::string_view tsv);
std::string                          format_level_verdicts(const std::vector<LevelVerdictRow>&);
const LevelVerdictRow*               find_level_verdict(const std::vector<LevelVerdictRow>&, std::string_view level_sha256);
// Replaces the row of `level` (whatever its old hash) or appends one, keeping the other columns.
LevelVerdictRow&                     upsert_level_verdict(std::vector<LevelVerdictRow>&, std::string_view level_sha256, std::string_view level);

// sha256 over every file of the extract filed under the level's own key, bucket by bucket in name order
// (bucket name and the file's sha256 per line). Empty when the level has no file in `corpus`.
std::string stock_level_sha256(const std::filesystem::path& corpus, std::string_view level);
// The files stock_level_sha256 reads, in its order.
std::vector<std::filesystem::path> stock_level_files(const std::filesystem::path& corpus, std::string_view level);

// The shipped table: bake/ beside the executable, where the build copies it, else data/ in the source
// checkout above it. Missing or unreadable: no rows, so every level keeps its original parts.
std::vector<LevelVerdictRow> shipped_level_verdicts();

struct LevelParts { bool volumes{}; bool reflections{}; };
LevelParts level_parts(const std::filesystem::path& corpus, std::string_view level);

}  // namespace echo::ui
