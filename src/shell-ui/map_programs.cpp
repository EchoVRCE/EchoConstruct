#include <ui/map_programs.hpp>

#include <echo/assembler/script_stage.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/client_program.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/recompile_oracle.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/stock_lift.hpp>
#include <ui/script_export.hpp>
#include <ui/stock_scripts.hpp>

#include <cstring>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

template <class T>
std::vector<Diagnostic> diagnostics_of(const T& from) {
    return {from.diagnostics().begin(), from.diagnostics().end()};
}

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

std::size_t replace_hash(std::vector<u8>& bytes, u64 from, u64 to) {
    std::size_t replaced = 0;
    for (std::size_t at = 0; at + sizeof from <= bytes.size();) {
        if (std::memcmp(bytes.data() + at, &from, sizeof from) != 0) {
            ++at;
            continue;
        }
        std::memcpy(bytes.data() + at, &to, sizeof to);
        at += sizeof to;
        ++replaced;
    }
    return replaced;
}

}  // namespace

bool game_has_script(u64 asset) { return kfclvl::find_game_script(kfclvl::kGameScripts, asset) != nullptr; }

Result<std::vector<u8>> changed_script_program(const model::Document& doc, const fs::path& corpus, u64 source, std::span<const u8> dll) {
    const auto refused = [&](std::string why) {
        return std::vector{Diagnostic{Severity::Blocking, "SCR.CHANGED.PROGRAM",
                                      "Your changes to the game's script '" + script_display_name(source) + "' can't go into the map: " + std::move(why) +
                                          ". Undo them to export the rest.",
                                      script_display_name(source), {}}};
    };
    std::string                why;
    const script::NodeCatalog* catalog = script_catalog(&why);
    if (catalog == nullptr) return refused(why);
    const script::StockLift lift = script::lift_changed_script(doc, corpus, source, dll, *catalog);
    if (!lift.complete())
        return refused("they change a part that the editor can't build again yet, often the wire right after an On Event or On Initialize (" + lift.reason + ")");
    const Result<script::AuthoredGraph> graph = script::parse_graph(lift.graph);
    if (!graph.has_value()) return refused(graph.diagnostics().front().message);
    const Result<script::GeneratedModule> module = script::recompile_source(graph.value(), *catalog, source);
    if (!module.has_value()) return refused(module.diagnostics().front().message);
    Result<std::vector<u8>> program = script_program(module.value(), graph.value(), *catalog);
    if (!program.has_value()) return refused(program.diagnostics().front().message);
    return program;
}

fs::path opened_program_path(const fs::path& files_root, u64 asset) { return script::carried_script_path(files_root, asset).replace_extension(".ecsp"); }
fs::path opened_source_path(const fs::path& files_root, u64 asset) { return script::carried_script_path(files_root, asset).replace_extension(".source"); }

u64 opened_script_source(const fs::path& files_root, u64 asset) {
    std::error_code ec;
    if (files_root.empty() || !fs::is_regular_file(opened_source_path(files_root, asset), ec)) return asset;
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(opened_source_path(files_root, asset));
    u64                           source = 0;
    if (!bytes.has_value() || bytes.value().size() != sizeof source) return asset;
    std::memcpy(&source, bytes.value().data(), sizeof source);
    return game_has_script(source) ? source : asset;
}

std::vector<u64> old_script_dlls(const model::Document& doc, const fs::path& corpus, const fs::path& files_root) {
    std::vector<u64> out;
    for (const u64 asset : script::script_assets(doc)) {
        std::error_code ec;
        if (game_has_script(opened_script_source(files_root, asset))) continue;
        if (!files_root.empty() && fs::is_regular_file(opened_program_path(files_root, asset), ec)) continue;
        const Result<std::optional<script::LevelScriptDll>> dll = script::level_script_dll(corpus, asset);
        if (dll.has_value() && dll.value()) out.push_back(asset);
    }
    return out;
}

Diagnostic old_script_refusal(std::span<const u64> assets) {
    const bool one = assets.size() == 1;   // such a script has no name in the file
    return {Severity::Blocking, "SCR.OLD.DLL",
            "An older EchoConstruct built " + (one ? std::string("a script") : std::to_string(assets.size()) + " scripts") +
                " of this map in a form that maps can't hold any more. Open the map's own project (.emk2) and export that, or remove " +
                (one ? "this script here and go on without it." : "these scripts here and go on without them."),
            {}, {}};
}

Result<std::vector<OpenedProgram>> opened_programs(const model::Document& doc, const fs::path& files_root, std::string_view level,
                                                   std::string_view map_name, std::span<const std::pair<std::string, std::string>> level_renames) {
    std::vector<OpenedProgram> out;
    if (files_root.empty()) return out;
    std::vector<std::pair<u64, u64>> renames;
    if (level != map_name) renames.emplace_back(hash_of(level), hash_of(map_name));
    for (const auto& [from, to] : level_renames)
        if (from != level) renames.emplace_back(hash_of(from), hash_of(to));
    for (const u64 asset : script::script_assets(doc)) {
        const fs::path  file = opened_program_path(files_root, asset);
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) continue;
        Result<std::vector<u8>> program = fs_bytes::read_all_bytes(file);
        if (!program.has_value()) return diagnostics_of(program);
        OpenedProgram made{asset, asset, std::move(program.value())};
        std::size_t   renamed = 0;
        for (const auto& [from, to] : renames) renamed += replace_hash(made.program, from, to);
        if (renamed != 0) {
            const Result<keys::MapScopedKey> key = keys::map_scoped(map_name, "rekeyed/" + path_utf8(file.stem()));
            if (!key.has_value()) return diagnostics_of(key);
            made.asset = static_cast<u64>(key.value().hash);
        }
        const std::string_view bytes(reinterpret_cast<const char*>(made.program.data()), made.program.size());
        if (const Result<script::ClientProgram> read = script::read_client_program(bytes); !read.has_value()) return diagnostics_of(read);
        out.push_back(std::move(made));
    }
    return out;
}

}  // namespace echo::ui
