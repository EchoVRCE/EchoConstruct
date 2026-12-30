#include <echo/scripting/script_rekey.hpp>

#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/level_hash_sites.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>
#include <unordered_set>

namespace echo::script {
namespace {

detail::RekeyMutant g_rekey_mutant = detail::RekeyMutant::None;

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::optional<FieldId> script_asset_field() {
    Result<CsNameHash> system = script_component_system();
    if (!system.has_value()) return std::nullopt;
    return codecs::record_field_id(system.value(), "scriptasset");
}

// Calls `visit(u64& asset)` for every CScriptCR row's scriptasset.
template <class Doc, class Visit>
void for_each_script_asset(Doc& doc, Visit&& visit) {
    Result<CsNameHash> system = script_component_system();
    const std::optional<FieldId> field = script_asset_field();
    if (!system.has_value() || !field) return;
    for (auto& actor : doc.actors) {
        for (auto& comp : actor.components) {
            if (comp.system != system.value()) continue;
            for (auto& [id, value] : comp.fields) {
                if (id != *field) continue;
                if (auto* asset = std::get_if<u64>(&value.v)) visit(*asset);
            }
        }
    }
}

Result<std::optional<LevelScriptDll>> carried_script(const std::filesystem::path& corpus, u64 asset) {
    std::error_code       ec;
    std::filesystem::path path = carried_script_path(corpus, asset);
    if (const std::optional<DataOverlay> overlay = data_overlay(); overlay && overlay->corpus_root == corpus) {   // an opened .kfclvl's own
        if (std::filesystem::path own = carried_script_path(overlay->files_root, asset); std::filesystem::is_regular_file(own, ec)) path = std::move(own);
    }
    if (!std::filesystem::is_regular_file(path, ec)) return std::optional<LevelScriptDll>{};
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
    return std::optional<LevelScriptDll>(LevelScriptDll{std::move(bytes.value()), true});
}

}  // namespace

Result<LevelHashScan> scan_level_hash(std::span<const u8> dll, u64 level, std::string_view subject) {
    std::vector<level_hash::RawRange> code;
    if (const char* damaged = level_hash::executable_ranges(dll, code)) {
        return std::vector{blocking("SCR.REKEY.PE", std::string("The script is not a readable PE image: ") + damaged + ".", std::string(subject))};
    }
    level_hash::Sites sites = level_hash::find_sites(dll, code, level);
    return LevelHashScan{std::move(sites.immediates), std::move(sites.elsewhere)};
}

Result<std::optional<std::vector<u8>>> stock_script_dll(const std::filesystem::path& corpus, u64 asset) {
    const std::filesystem::path path = data_file(corpus, "StreamingScriptWin10", {}, asset);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return std::optional<std::vector<u8>>{};
    Result<std::vector<u8>> container = fs_bytes::read_all_bytes(path);
    if (!container.has_value()) return std::vector<Diagnostic>(container.diagnostics().begin(), container.diagnostics().end());
    Result<ScriptModule> module = ScriptModule::open(std::move(container.value()), hex16(asset));
    if (!module.has_value()) {
        return std::vector{blocking("SCR.REKEY.CONTAINER",
                                    "The game's script " + hex16(asset) + " could not be read from the level files, so the "
                                    "editor cannot tell whether it names this level.",
                                    hex16(asset))};
    }
    const std::span<const u8> dll = module.value().dll();
    return std::optional<std::vector<u8>>(std::vector<u8>(dll.begin(), dll.end()));
}

std::vector<u64> script_assets(const model::Document& doc) {
    std::vector<u64> out;
    for_each_script_asset(doc, [&](const u64& asset) { out.push_back(asset); });
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::size_t repoint_script_rows(model::Document& doc, const std::unordered_map<u64, u64>& to) {
    std::size_t changed = 0;
    for_each_script_asset(doc, [&](u64& asset) {
        if (const auto it = to.find(asset); it != to.end()) {
            asset = it->second;
            ++changed;
        }
    });
    return changed;
}

std::filesystem::path carried_script_path(const std::filesystem::path& corpus, u64 asset) {
    return corpus / "scripts" / (hex16(asset) + ".dll");
}

Result<std::optional<LevelScriptDll>> level_script_dll(const std::filesystem::path& corpus, u64 asset) {
    Result<std::optional<std::vector<u8>>> stock = stock_script_dll(corpus, asset);
    if (!stock.has_value()) return std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end());
    if (stock.value()) return std::optional<LevelScriptDll>(LevelScriptDll{std::move(*stock.value()), false});
    return carried_script(corpus, asset);
}

void detail::set_rekey_mutant(RekeyMutant mutant) noexcept { g_rekey_mutant = mutant; }

Result<std::vector<ShippedScript>> level_scripts_for_export(const model::Document& doc, const std::filesystem::path& corpus,
                                                            std::string_view level, std::string_view map_name) {
    return level_scripts_for_export(doc, corpus, level, map_name, {});
}

Result<std::vector<ShippedScript>> level_scripts_for_export(const model::Document& doc, const std::filesystem::path& corpus,
                                                            std::string_view level, std::string_view map_name,
                                                            std::span<const std::string> kit_sources) {
    return level_scripts_for_export(doc, corpus, level, map_name, kit_sources, {});
}

Result<std::vector<ShippedScript>> level_scripts_for_export(const model::Document& doc, const std::filesystem::path& corpus,
                                                            std::string_view level, std::string_view map_name,
                                                            std::span<const std::string> kit_sources,
                                                            std::span<const std::pair<std::string, std::string>> level_renames) {
    const bool renamed = map_name != level;
    const u64 map_self = static_cast<u64>(rad_hash(map_name));
    struct Foreign {
        std::string_view name;
        u64              self{};
        u64              to{};
        bool             family{};
    };
    std::vector<Foreign> foreign;   // a level this map is not, its hash, and the hash its immediates take
    const auto add_foreign = [&](std::string_view name, u64 to, bool family) {
        const u64 self = static_cast<u64>(rad_hash(name));
        if (self == map_self || std::ranges::any_of(foreign, [&](const Foreign& f) { return f.self == self; })) return;
        foreign.push_back({name, self, to, family});
    };
    if (renamed) add_foreign(level, map_self, true);
    for (const auto& [stock, copy] : level_renames) add_foreign(stock, static_cast<u64>(rad_hash(copy)), true);
    for (const std::string& source : kit_sources) add_foreign(source, map_self, false);

    std::vector<ShippedScript> out;
    std::vector<Diagnostic>    refused;
    for (u64 asset : script_assets(doc)) {
        // With no foreign level only a carried script ships, so the stock containers need no read.
        Result<std::optional<LevelScriptDll>> found = foreign.empty() ? carried_script(corpus, asset) : level_script_dll(corpus, asset);
        if (!found.has_value()) {
            refused.insert(refused.end(), found.diagnostics().begin(), found.diagnostics().end());
            continue;
        }
        if (!found.value()) continue;
        LevelScriptDll& script = *found.value();
        std::vector<std::pair<std::size_t, u64>> immediates;   // offset, the hash written there
        bool level_self_held = false;
        bool refuses = false;
        for (const auto& [name, self, to, family] : foreign) {
            Result<LevelHashScan> scan = scan_level_hash(script.dll, self, hex16(asset));
            if (!scan.has_value()) {
                refused.insert(refused.end(), scan.diagnostics().begin(), scan.diagnostics().end());
                refuses = true;
                break;
            }
            if (!scan.value().elsewhere.empty()) {
                refused.push_back(blocking("SCR.REKEY.UNPLACED",
                                           "The script " + hex16(asset) + " holds the name of '" + std::string(name) +
                                               "' in a form the editor cannot re-point, so under the name '" + std::string(map_name) +
                                               "' it would still act on '" + std::string(name) + "'.",
                                           hex16(asset)));
                refuses = true;
                break;
            }
            if (family && !scan.value().immediates.empty()) level_self_held = true;
            for (std::size_t at : scan.value().immediates) immediates.emplace_back(at, to);
        }
        if (refuses) continue;
        if (!immediates.empty()) {
            // A script that names only a kit's source level ships as the kit's copy (FROMSCRATCH_PLAN §10.5).
            const std::string scope = (level_self_held ? "rekeyed/" : "kit/") + hex16(asset);
            Result<keys::MapScopedKey> key = keys::map_scoped(map_name, scope);
            if (!key.has_value()) {
                refused.insert(refused.end(), key.diagnostics().begin(), key.diagnostics().end());
                continue;
            }
            for (const auto& [at, to] : immediates) std::memcpy(script.dll.data() + at, &to, sizeof to);
            out.push_back({asset, static_cast<u64>(key.value().hash), std::move(script.dll), immediates.size()});
            continue;
        }
        if (script.carried || g_rekey_mutant == detail::RekeyMutant::ShipsStockUnchanged) out.push_back({asset, asset, std::move(script.dll), 0});
    }
    if (!refused.empty()) return refused;
    return out;
}

Status check_no_stock_self(const model::Document& doc, const std::unordered_map<u64, std::span<const u8>>& shipped,
                           const std::filesystem::path& corpus, std::string_view stock_level) {
    const std::string levels[] = {std::string(stock_level)};
    return check_no_stock_self(doc, shipped, corpus, levels);
}

Status check_no_stock_self(const model::Document& doc, const std::unordered_map<u64, std::span<const u8>>& shipped,
                           const std::filesystem::path& corpus, std::span<const std::string> stock_levels) {
    std::vector<Diagnostic> refused;
    const auto check = [&](u64 asset, std::span<const u8> dll) {
        for (const std::string& level : stock_levels) {
            Result<LevelHashScan> scan = scan_level_hash(dll, static_cast<u64>(rad_hash(level)), hex16(asset));
            if (!scan.has_value()) {
                refused.insert(refused.end(), scan.diagnostics().begin(), scan.diagnostics().end());
                return;
            }
            const std::size_t held = scan.value().immediates.size() + scan.value().elsewhere.size();
            if (held == 0) continue;
            refused.push_back(blocking("SCR.REKEY.STOCK_SELF",
                                       "Script " + foundation::id_name(asset, foundation::IdKind::Script) + " still names '" + level + "' " + std::to_string(held) +
                                           " time(s). Under a new name the level would load or act on '" + level +
                                           "' instead of itself, so the map was not written.",
                                       hex16(asset)));
        }
    };
    for (const auto& [asset, dll] : shipped) check(asset, dll);
    for (u64 asset : script_assets(doc)) {
        if (shipped.contains(asset)) continue;
        Result<std::optional<LevelScriptDll>> script = level_script_dll(corpus, asset);
        if (!script.has_value()) {
            refused.insert(refused.end(), script.diagnostics().begin(), script.diagnostics().end());
            continue;
        }
        if (script.value()) check(asset, script.value()->dll);
    }
    return refused.empty() ? Status{} : Status(std::move(refused));
}

namespace {

// Calls `visit(name)` for every script actordata row's actor_name that names an actor of the source
// level the document no longer holds.
template <class Doc, class Visit>
void for_each_deleted_actor_ref(Doc& doc, Visit&& visit) {
    const std::optional<std::unordered_map<u64, Trs>> imported = codecs::import_pose_map(doc);
    Result<CsNameHash> system = script_component_system();
    if (!imported || !system.has_value()) return;
    Result<model::NestedFieldRef> column = model::NestedAccess::resolve(system.value(), "actordata", "actor_name");
    if (!column.has_value()) return;
    std::unordered_set<u64> held;
    for (const model::Actor& actor : doc.actors) held.insert(static_cast<u64>(actor.nodeid));
    for (auto& actor : doc.actors) {
        for (auto& comp : actor.components) {
            const std::vector<const model::FieldValue*> names = model::NestedAccess::read(comp, column.value());
            if (names.empty()) continue;
            const std::unordered_set<const model::FieldValue*> rows(names.begin(), names.end());
            for (auto& [id, value] : comp.fields) {
                if (!rows.contains(&value)) continue;
                auto* name = std::get_if<u64>(&value.v);
                if (name != nullptr && imported->contains(*name) && !held.contains(*name)) visit(*name);
            }
        }
    }
}

}  // namespace

std::size_t deleted_actor_refs(const model::Document& doc) {
    std::size_t refs = 0;
    for_each_deleted_actor_ref(doc, [&](const u64&) { ++refs; });
    return refs;
}

std::size_t retarget_deleted_actor_refs(model::Document& doc) {
    std::size_t changed = 0;
    for_each_deleted_actor_ref(doc, [&](u64& name) {
        name = kNoActor;
        ++changed;
    });
    return changed;
}

}  // namespace echo::script
