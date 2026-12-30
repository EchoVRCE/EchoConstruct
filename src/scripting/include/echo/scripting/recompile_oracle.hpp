#pragma once
// The recompile oracle's verdicts. `mod_load --lift-oracle` compiles a stock script's lifted graph through
// the editor's own path (recompile_source) and runs the result against the stock DLL. Each verdict is
// filed under the SHA-256 of the C++ it compiled, the stock container it was compared against, the MSVC
// version that built it and the oracle build that judged it, so it holds only for that code, that stock
// script and that harness: a change in the lifter, the importer, lower(), codegen, the differential or the
// game's own script reads as unverified until the oracle runs again.
#include <echo/document-model/document.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace echo::script {

// A level holding one actor for each actor nodeid the graph's literals name, so lower() resolves the
// references a stock graph carries without the level it shipped in.
model::Document level_with_named_actors(const AuthoredGraph&);

// The C++ the editor generates when it recompiles `graph` (graph_import's AuthoredGraph of a stock
// script): actor references resolved against level_with_named_actors, then generate().
Result<GeneratedModule> recompile_source(const AuthoredGraph& graph, const NodeCatalog&, u64 asset);

// Census only: what refuses that recompile, every stage asked (codegen_refusals) -- `CODE: message` entries joined
// by " || ", a lowering refusal as `LOWER CODE: message`, and `UNREACHED <stage>` for each stage that could not run.
std::string codegen_refusal_census(const AuthoredGraph& graph, const NodeCatalog&, u64 asset);

// What the differential compared, so a verdict read back reports the counts its compare produced.
struct CompareCounts {
    std::size_t nodes{}, routes{}, stock_faults{};
    friend bool operator==(const CompareCounts&, const CompareCounts&) = default;
};

struct RecompileVerdict {
    u64         asset{};
    bool        identical{};
    std::string detail;   // what was compared, or the first difference
    std::optional<CompareCounts> counts;   // absent in a verdict filed before the counts were kept
};

// The oracle build that judges: the SHA-256 of its executable (mod_load.exe), nullopt when it cannot be read.
std::optional<std::string> oracle_harness_version(const std::filesystem::path& oracle_exe);

// The verdict's file name: the script's key, hashed as its 8 bytes, and the C++ the oracle compiled. Neither carries
// a shown name, so a rename or a process with no id namer (mod_load) reads the same verdict (FWR-172).
std::string recompile_key(u64 asset, std::string_view cpp, std::string_view stock_sha256, std::string_view toolset_version,
                          std::string_view harness_version);
std::filesystem::path recompile_verdict_file(const std::filesystem::path& dir, std::string_view key);
std::optional<RecompileVerdict> read_recompile_verdict(const std::filesystem::path& file);
bool write_recompile_verdict(const std::filesystem::path& file, const RecompileVerdict&);

// The editor's question for a stock graph it opened: did the oracle prove this graph's recompile
// functionally identical to the stock DLL? False when the graph does not parse or generate, when no
// verdict is filed for its C++ under `stock_sha256`, `toolset_version` and `harness_version`, or when the
// filed verdict is a difference.
bool recompile_verified(const std::filesystem::path& dir, std::string_view graph_text, const NodeCatalog&, u64 asset,
                        std::string_view stock_sha256, std::string_view toolset_version, std::string_view harness_version);

namespace detail {
inline bool g_mutant_key_hashes_shown_name = false;   // must-fail lever: recompile_key hashes the script's shown name too
}

}  // namespace echo::script
