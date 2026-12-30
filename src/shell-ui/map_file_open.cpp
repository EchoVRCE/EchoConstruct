#include <ui/map_file_open.hpp>

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <echo/codecs/tables.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/map_file_reader.hpp>
#include <echo/distribution/owned_dir.hpp>
#include <echo/distribution/play.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/importers/carry.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/mcp/json.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/scripting/client_program.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/controller.hpp>
#include <ui/game_script_names.hpp>
#include <ui/map_programs.hpp>
#include <ui/map_templates.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;
using mcp::Json;

constexpr const char* kFactsFile = "opened_map.json";
constexpr u64         kMaxFactsBytes = 1 << 16;

std::vector<Diagnostic> refused(std::string_view code, std::string message, std::string subject = {}) {
    return {{Severity::Blocking, std::string(code), std::move(message), std::move(subject), {}}};
}

std::vector<Diagnostic> damaged(std::string why) {
    return refused(dist::kMapFileDamaged, "This map file is damaged or isn't complete, so it can't be opened. Download or copy it again.", std::move(why));
}

template <class T>
std::vector<Diagnostic> diagnostics_of(const T& from) {
    return {from.diagnostics().begin(), from.diagnostics().end()};
}

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

std::optional<u64> hash_in(const Json& value) {
    const std::string& text = value.as_string();
    u64                hash = 0;
    if (text.size() != 16) return std::nullopt;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), hash, 16);
    return ec == std::errc{} && end == text.data() + text.size() ? std::optional(hash) : std::nullopt;
}

u32 limit_in(const Json& value, u32 ceiling) {
    const double n = value.as_number();
    return n > 0 ? static_cast<u32>(std::min(n, static_cast<double>(ceiling))) : 0;
}

// A folder on the way, and a name or a disk Windows refuses, end up here too.
Status write_stage_file(const fs::path& file, std::span<const u8> bytes) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    if (fs_bytes::write_all_bytes(file, bytes).ok()) return {};
    return Status(refused("MAPFILE.WRITE", "The map couldn't be unpacked to " + path_utf8(file.parent_path()) + ". Is there enough free space?", path_utf8(file)));
}

// A map that replaces a level of the game ships only the files it changed. The rest of the level is the game's.
Status add_missing_level_files(const fs::path& corpus, const fs::path& stage, std::string_view level) {
    std::error_code ec;
    for (const fs::directory_entry& type : fs::directory_iterator(corpus, ec)) {
        if (!type.is_directory(ec)) continue;
        const std::string folder = path_utf8(type.path().filename());
        const fs::path    game = data_file(corpus, folder, level, hash_of(level));
        const fs::path    here = stage / dist::corpus_bucket_name(data_name_key(folder)) / dist::corpus_file_name(hash_of(level));
        if (!fs::is_regular_file(game, ec) || fs::exists(here, ec)) continue;
        const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(game);
        if (!bytes.has_value()) return Status(diagnostics_of(bytes));
        if (Status wrote = write_stage_file(here, bytes.value()); !wrote.ok()) return wrote;
    }
    return {};
}

struct StageInUse {
    fs::path                       dir;
    std::shared_ptr<const MapMark> mark;   // tells other editors; Windows drops it when this one ends, also by a crash
};

std::vector<StageInUse>& stages_in_use() {
    static std::vector<StageInUse> stages;
    return stages;
}

// The import of an unpacked map, into a document that is then dropped: open_staged_quest_level closes the open map before it
// knows whether the new one can be read.
Status try_import(const fs::path& corpus, const StagedMapFile& map, const NameTable& names) {
    const Result<std::vector<u8>> info = fs_bytes::read_all_bytes(map.stage_root / dist::corpus_bucket_name(hash_of("CGameLevelInfoResourceWin10"))
                                                                  / dist::corpus_file_name(hash_of(map.name)));
    if (!info.has_value()) return Status(diagnostics_of(info));
    importers::StockLevelSource source{corpus, map.name, {}};
    if (const Result<Symbol64> parent = codecs::decode_level_info_parent(info.value());
        parent.has_value() && static_cast<u64>(parent.value()) != codecs::kUnsetSymbol) {
        source.parent_name = names.lookup(static_cast<u64>(parent.value()));
        if (source.parent_name.empty()) return Status(damaged("the level it belongs to has no name here"));
    }
    source.files_root = map.stage_root;
    source.carry_own_files = true;
    source.game_levels = names.roster_levels();

    model::Document doc;
    doc.identity.self = IdentityFactory::mint(map.name);
    doc.identity.parent = source.parent_name.empty() ? IdentityFactory::null_token() : IdentityFactory::mint(source.parent_name);
    model::CommandStack stack(doc);
    const Result<importers::ImportReport> imported = importers::import_stock_level(doc, stack, source);
    return imported.has_value() ? Status{} : Status(diagnostics_of(imported));
}

struct MapFileFacts {
    std::string clone_source;   // a level of the game, or empty
    std::string submode;
};

// The file travels in <project>.level_data, so somebody else may have written it.
std::optional<MapFileFacts> read_facts(const fs::path& stage_root, const NameTable& names) {
    std::error_code ec;
    const fs::path  file = stage_root / kFactsFile;
    if (stage_root.empty() || !fs::is_regular_file(file, ec) || fs::file_size(file, ec) > kMaxFactsBytes) return std::nullopt;
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return std::nullopt;
    const std::optional<Json> json = Json::parse({reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size()});
    if (!json) return std::nullopt;
    MapFileFacts facts;
    if (const std::string& level = (*json)["clone_source"].as_string(); names.in_roster(hash_of(level))) facts.clone_source = level;
    if (const std::string& submode = (*json)[kfclvl::kSubmodeKey].as_string(); kfclvl::is_submode(submode)) facts.submode = submode;
    return facts;
}

// A map with a stored mode can't be exported without what the mode needs. One that was exported without it is a section
// of a level (mpl_lobby_b_arena), a tutorial or a map with rules of its own.
bool has_what_mode_needs(const model::ModeEvidence& evidence, std::optional<model::StoredMode> mode) {
    return std::ranges::none_of(evidence.rows, [&](const model::ModeRowResult& row) {
        const bool from_parent = row.subject == "spawn" && !evidence.parent_spawn_ids.empty();
        return row.mode == mode && row.severity == Severity::Blocking && row.objective.empty() && row.have < row.min && !from_parent;
    });
}

}  // namespace

bool is_exported_map(const fs::path& file) { return _wcsicmp(file.extension().c_str(), L".kfclvl") == 0; }

fs::path map_file_stages() {
    const fs::path root = app_data_root();
    return root.empty() ? root : root / "opened_maps";
}

void remove_unused_map_stages() {
    std::error_code       ec;
    std::vector<fs::path> dirs;
    for (const fs::directory_entry& dir : fs::directory_iterator(map_file_stages(), ec)) dirs.push_back(dir.path());
    for (const fs::path& dir : dirs) {
        if (std::ranges::find(stages_in_use(), dir, &StageInUse::dir) != stages_in_use().end()) continue;
        if (const std::shared_ptr<const MapMark> free = mark_map_open(dir)) (void)dist::remove_owned_dir(dir);
    }
}

std::string map_file_note() {
    return "An exported map holds less than its project. Names you gave to objects, groups and folders are gone, and so are the "
           "steps of its own scripts: those still run, but can't be edited here. If you have the project (.emk2), open that instead.";
}

Result<StagedMapFile> stage_map_file(const fs::path& file, const fs::path& corpus, const NameTable& names, const fs::path& stages) {
    if (stages.empty()) return refused("MAPFILE.WRITE", "The editor has no folder to unpack the map to.");
    Result<dist::MapFileParts> parts = dist::read_map_file_parts(file);
    if (!parts.has_value()) return diagnostics_of(parts);
    const std::optional<Json> manifest = Json::parse(parts.value().manifest);
    if (!manifest || !manifest->is_object()) return damaged("manifest.json");

    const std::vector<u64> game_levels = names.roster_levels();
    const auto             game_level = [&](u64 hash) { return std::ranges::binary_search(game_levels, hash); };
    StagedMapFile          out;
    out.name = (*manifest)["name"].as_string();
    if (!kfclvl::is_valid_map_name(out.name) || hash_in((*manifest)["level_hash"]) != hash_of(out.name)) return damaged("the map's name");
    if (const std::string& gametype = (*manifest)["gametypes"][std::size_t{0}].as_string(); kfclvl::is_valid_gametype(gametype)) out.gametype = gametype;
    if (const std::optional<u64> source = hash_in((*manifest)["clone_source_hash"]); source && game_level(*source)) out.clone_source = names.lookup(*source);
    const Json& limits = (*manifest)[kfclvl::kEngineLimitsKey];
    out.engine_limits = {limit_in(limits["thread_scratch_mb"], kfclvl::kCeilingThreadScratchMb),
                         limit_in(limits["physics_zone_stack_mb"], kfclvl::kCeilingPhysicsZoneStackMb),
                         limit_in(limits["stack_max_allocs"], kfclvl::kCeilingStackMaxAllocs)};

    // A changed file of the game lies in the map under an alias; the level asks for it by the game's name.
    std::map<std::pair<u64, u64>, u64> game_name_of;
    for (const Json& row : (*manifest)["overrides"].items()) {
        const std::optional<u64> type = hash_in(row["type"]), name = hash_in(row["name"]), alias = hash_in(row["alias"]);
        if (!type || !name || !alias || !game_name_of.emplace(std::pair(*type, *alias), *name).second) return damaged("the list of changed game files");
    }

    std::map<u64, std::vector<u8>> scripts = std::move(parts.value().scripts), programs;
    std::map<u64, u64>             sources;   // a game script under other level names -> the game's own
    if ((*manifest)["scripts"].items().size() > 1024) return damaged("the list of scripts");   // the game has 567
    for (const Json& row : (*manifest)["scripts"].items()) {
        const std::string&       kind = row["kind"].as_string();
        const std::optional<u64> asset = hash_in(row["asset"]), source = hash_in(row["source"]);
        if (kind.empty()) continue;   // a DLL of the file, read above
        if (kind == "program") {
            const auto program = asset ? parts.value().programs.find(*asset) : parts.value().programs.end();
            if (program == parts.value().programs.end()) return damaged("script " + row["asset"].as_string() + " is missing");
            const Result<model::Sha256> digest = persist::sha256(program->second);
            const std::string_view      bytes(reinterpret_cast<const char*>(program->second.data()), program->second.size());
            if (!digest.has_value() || persist::sha256_hex(digest.value()) != row["sha256"].as_string() || !script::read_client_program(bytes).has_value())
                return damaged("script " + row["asset"].as_string());
            if (!programs.emplace(*asset, std::move(program->second)).second) return damaged("two scripts of one name");
            continue;
        }
        if (kind != "game") return refused("MAPFILE.SCRIPT", "This map has a kind of script this EchoConstruct doesn't know. Update EchoConstruct, then open it again.");
        if (!asset || !source) return damaged("the list of scripts");
        if (*asset != *source) sources.emplace(*asset, *source);
        GameScriptUse use{*source, {}};
        for (const Json& rename : row["level_from"].items()) use.level_from.push_back({rename["from"].as_string(), rename["to"].as_string()});
        std::optional<std::vector<u8>> dll = game_script_dll(use, row["sha256"].as_string(), corpus);
        if (!dll) return damaged("script " + row["asset"].as_string() + " is not the game's");
        if (*asset != *source && !scripts.emplace(*asset, std::move(*dll)).second) return damaged("two scripts of one name");
    }

    std::error_code ec;
    fs::path        dir;
    for (int n = 1; !out.in_use; ++n) {
        dir = stages / (out.name + "-" + std::to_string(n));
        if (!fs::exists(dir, ec)) out.in_use = mark_map_open(dir);   // null: another editor is about to make it
    }
    out.stage_root = dir / "files";
    fs::create_directories(stages, ec);
    if (Status made = dist::make_owned_dir(dir); !made.ok()) return diagnostics_of(made);

    // The game's own compiled scripts never travel in a map, and one that did would stand in for the game's.
    const u64  compiled_script = hash_of("StreamingScriptWin10");
    const auto fill = [&]() -> Status {
        const Status rows = dist::read_map_file_rows(parts.value(), [&](u64 type, u64 name, std::span<const u8> bytes) -> Status {
            if (type == compiled_script) {
                ++out.left_out;
                return {};
            }
            const auto game_name = game_name_of.find({type, name});
            return write_stage_file(out.stage_root / dist::corpus_bucket_name(type)
                                        / dist::corpus_file_name(game_name == game_name_of.end() ? name : game_name->second), bytes);
        });
        if (!rows.ok()) return rows;
        if (game_level(hash_of(out.name))) {
            if (Status added = add_missing_level_files(corpus, out.stage_root, out.name); !added.ok()) return added;
        }
        if (!fs::is_regular_file(out.stage_root / dist::corpus_bucket_name(hash_of("CGameLevelInfoResourceWin10"))
                                     / dist::corpus_file_name(hash_of(out.name)), ec)) {
            return Status(damaged("no level of the map's name"));
        }
        for (const auto& [asset, dll] : scripts) {
            if (Status wrote = write_stage_file(script::carried_script_path(out.stage_root, asset), dll); !wrote.ok()) return wrote;
        }
        for (const auto& [asset, program] : programs) {
            if (Status wrote = write_stage_file(opened_program_path(out.stage_root, asset), program); !wrote.ok()) return wrote;
        }
        for (const auto& [asset, source] : sources) {
            const std::span<const u8> bytes(reinterpret_cast<const u8*>(&source), sizeof source);
            if (Status wrote = write_stage_file(opened_source_path(out.stage_root, asset), bytes); !wrote.ok()) return wrote;
        }
        Json facts = Json::object();
        facts.set("clone_source", out.clone_source);
        const std::string& submode = (*manifest)[kfclvl::kSubmodeKey].as_string();
        if (kfclvl::is_submode(submode)) facts.set("submode", submode);
        const std::string text = facts.dump();
        return write_stage_file(out.stage_root / kFactsFile, {reinterpret_cast<const u8*>(text.data()), text.size()});
    };
    Status filled;
    try {
        filled = fill();
    } catch (...) {
        (void)dist::remove_owned_dir(dir);
        throw;
    }
    if (!filled.ok()) {
        (void)dist::remove_owned_dir(dir);
        return diagnostics_of(filled);
    }
    return out;
}

bool is_map_file_stage(const fs::path& stage_root) {
    std::error_code ec;
    return !stage_root.empty() && fs::is_regular_file(stage_root / kFactsFile, ec);
}

void add_map_file_facts(const fs::path& stage_root, const NameTable& names, dist::MapFile& map) {
    const std::optional<MapFileFacts> facts = read_facts(stage_root, names);
    if (!facts) return;
    if (map.clone_source.empty()) map.clone_source = facts->clone_source;
    if (map.submode.empty()) map.submode = facts->submode;
}

// The file holds none of the rules its light was worked out by. Also for the unedited copy the finished lighting is compared
// with (bake_job.cpp), or the map would read as changed.
void EditorSession::restore_map_file_light() {
    const std::optional<MapFileFacts> facts = read_facts(quest_stage_, *names_);
    if (!facts) return;
    const auto blank = blank_it_was_made_from(doc_, facts->clone_source);
    if (!blank) return;
    const Result<bakes::LightAssignment> law = template_light_law(blank->first, blank->second);
    if (!law.ok()) return;
    model::LevelFacts level = doc_.level;
    level.law = bakes::serialise(law.value());
    stack_->editor().set_level_facts(std::move(level));
}

// What the load list doesn't name, the import doesn't see: changed files of the game, and data other files point to.
void EditorSession::finish_map_file_open() {
    const std::optional<MapFileFacts> facts = read_facts(quest_stage_, *names_);
    if (!facts) return;
    // Its own lighting is finished, so it says nothing about the light law. The level it was made from does.
    if (!facts->clone_source.empty()) {
        lighting_source_ = facts->clone_source;
        resolve_lighting();
        fold_lighting_law();
    } else {
        lighting_request_.reset();
    }

    const std::string& level = settings_.level_name;
    std::set<u64>      not_carried{hash_of(level)};   // the level's own files, and those the rules import writes again
    if (const Result<keys::LevelDerivedKey> key = keys::map_settings(level); key.has_value()) not_carried.insert(static_cast<u64>(key.value().hash));
    if (const Result<keys::LevelDerivedKey> key = keys::arena_rules(level); key.has_value()) not_carried.insert(static_cast<u64>(key.value().hash));

    std::set<std::pair<u64, u64>> carried;
    for (const model::CarriedFile& file : report_.carried.files) carried.emplace(static_cast<u64>(file.type), file.name);
    std::error_code ec;
    for (const fs::directory_entry& folder : fs::directory_iterator(quest_stage_, ec)) {
        if (!folder.is_directory(ec) || folder.path().filename() == "scripts") continue;
        const std::string type_name = path_utf8(folder.path().filename());
        const u64         type = data_name_key(type_name);
        if (type == script::kScriptResourceType) continue;   // the export writes one beside each script
        for (const fs::directory_entry& entry : fs::directory_iterator(folder.path(), ec)) {
            const u64 name = data_name_key(path_utf8(entry.path().stem()));
            if (not_carried.contains(name) || carried.contains({type, name})) continue;
            Result<model::CarriedFile> file = importers::carry_file(corpus_, entry.path(), type_name, level, settings_.parent_level_name.value_or(std::string()));
            if (!file.has_value()) {
                diags_.push_back({Severity::Warning, "MAPFILE.LEFT_OUT", "One file of the map can't be kept, so its next export goes without it: "
                                                                             + (file.diagnostics().empty() ? std::string() : file.diagnostics().front().message),
                                  path_utf8(entry.path().filename()), {}});
                continue;
            }
            file.value().name = name;
            report_.carried.files.push_back(std::move(file.value()));
        }
    }
    std::ranges::sort(report_.carried.files, [](const model::CarriedFile& a, const model::CarriedFile& b) {
        return std::tie(a.type_name, a.name) < std::tie(b.type_name, b.name);
    });
}

Status open_map_file(EditorController& c, const fs::path& file, const fs::path& corpus) {
    const u64 open_map = c.session().generation();
    std::erase_if(stages_in_use(), [&](const StageInUse& stage) { return stage.dir / "files" != c.session().quest_stage(); });
    remove_unused_map_stages();
    fs::path   unpacked;
    const auto remove_unpacked = [&] {
        if (!unpacked.empty()) (void)dist::remove_owned_dir(unpacked);
    };
    try {
        (void)c.quest_game_levels();   // loads the list of the game's levels when nothing has yet
        Result<StagedMapFile> staged = stage_map_file(file, corpus, c.session().names(), map_file_stages());
        if (!staged.has_value()) return Status(diagnostics_of(staged));
        const StagedMapFile& map = staged.value();
        unpacked = map.stage_root.parent_path();

        Status status = try_import(corpus, map, c.session().names());
        if (status.ok()) status = c.open_staged_quest_level(corpus, StagedQuestLevel{map.stage_root, map.name});
        if (!status.ok()) {
            remove_unpacked();
            return status;
        }
        stages_in_use().push_back({unpacked, map.in_use});

        EditorSession& session = c.session();
        std::string    name = map.name + "_copy";
        if (!kfclvl::is_valid_map_name(name)) name = map.name.substr(0, kfclvl::kMaxMapNameLength - 5) + "_copy";
        session.set_map_name(std::move(name));
        for (const model::gameplay::Preset& preset : model::gameplay::presets()) {
            if (!map.gametype.starts_with(preset.gametype)) continue;
            const bool whole = has_what_mode_needs(c.validation().mode_evidence(), persist::level_mode_of(preset.key));
            if (whole) session.set_rules_preset(std::string(preset.key));
            if (!whole || map.gametype != preset.gametype) session.set_gametype(map.gametype);
        }
        if (map.engine_limits.any()) session.set_engine_limits(map.engine_limits);
        session.start_history_here();
        if (map.left_out != 0) {
            status.add({Severity::Warning, "MAPFILE.LEFT_OUT",
                        std::to_string(map.left_out) + " file(s) of the map were left out: they pose as the game's own scripts.", {}, {}});
        }
        return status;
    } catch (const std::exception& e) {
        if (c.session().generation() != open_map) c.close();   // only half there
        std::erase_if(stages_in_use(), [&](const StageInUse& stage) { return stage.dir == unpacked; });
        remove_unpacked();
        return Status(damaged(e.what()));
    }
}

}  // namespace echo::ui
