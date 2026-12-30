#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/stream_sinks.hpp>
#include <ui/session.hpp>
#include <ui/map_files.hpp>
#include <ui/open_runner.hpp>
#include <ui/project_sidecars.hpp>
#include <ui/publish_info.hpp>
#include <ui/scripts_by_others.hpp>
#include <echo/foundation/work_counters.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <ui/lighting_derivation.hpp>
#include <ui/lighting_refusal.hpp>

#include <echo/foundation/primitives.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/distribution/level_family.hpp>
#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/quest/material_quest.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/level_data.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <ui/game_rules.hpp>
#include <ui/light_defaults.hpp>
#include <ui/map_builder.hpp>
#include <ui/object_names.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <ranges>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <ostream>
#include <iterator>

namespace echo::ui {
namespace {

std::filesystem::path sidecar_path(const std::filesystem::path& project, const char* suffix) {
    std::filesystem::path path = project;
    path += suffix;
    return path;
}

std::filesystem::path map_name_path(const std::filesystem::path& project) { return sidecar_path(project, ".level"); }

std::string read_sidecar(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::string   name;
    std::getline(in, name);
    if (!name.empty() && name.back() == '\r') name.pop_back();
    return name;
}

std::string read_map_name(const std::filesystem::path& project) { return read_sidecar(map_name_path(project)); }

// Written to a temporary and renamed over the target, so a failed write keeps the previous value.
bool write_sidecar(const std::filesystem::path& path, const std::string& name) {
    std::error_code ec;
    if (name.empty()) {
        std::filesystem::remove(path, ec);
        return !ec;
    }
    std::filesystem::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << name << '\n';
        if (!out.flush()) return false;
    }
    std::filesystem::rename(temp, path, ec);
    if (ec) std::filesystem::remove(temp, ec);
    return !ec;
}

std::filesystem::path lighting_path(const std::filesystem::path& project) { return sidecar_path(project, ".lighting"); }

// Line 1 is the preset key; each further line one rule edit (model::rules::encode_edits).
bool write_rules(const std::filesystem::path& project, const std::string& preset, const model::rules::Edits& edits) {
    std::string text = preset;
    if (!edits.empty()) {
        text += '\n' + model::rules::encode_edits(edits);
        text.pop_back();
    }
    return write_sidecar(sidecar_path(project, ".rules"), text);
}

std::filesystem::path limits_path(const std::filesystem::path& project) { return sidecar_path(project, ".limits"); }
std::filesystem::path rules_path(const std::filesystem::path& project) { return sidecar_path(project, ".rules"); }

constexpr const char* kLimitsLine = "thread_scratch_mb=%u physics_zone_stack_mb=%u stack_max_allocs=%u";

// A missing or unreadable sidecar is stock: the loader treats an absent request the same way.
kfclvl::EngineLimits read_limits(const std::filesystem::path& project) {
    const std::string    line = read_sidecar(limits_path(project));
    kfclvl::EngineLimits l;
    unsigned             t = 0, z = 0, a = 0;
    if (std::sscanf(line.c_str(), kLimitsLine, &t, &z, &a) == 3) l = {t, z, a};
    return l;
}

bool same_facts(const model::LevelFacts& a, const model::LevelFacts& b) {
    model::Document x;
    model::Document y;
    x.level = a;
    y.level = b;
    return model::field_equal(x, y);
}

model::rules::Edits read_rule_edits(const std::filesystem::path& project) {
    std::ifstream in(sidecar_path(project, ".rules"), std::ios::binary);
    std::string   preset_line;
    std::getline(in, preset_line);
    const std::string rest((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return model::rules::decode_edits(rest);
}

bool looks_like_hash_stem(std::string_view stem) noexcept {
    if (stem.size() != 18) return false;
    if (stem[0] != '0' || (stem[1] != 'x' && stem[1] != 'X')) return false;
    for (std::size_t i = 2; i < stem.size(); ++i) {
        const char c = stem[i];
        const bool digit = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!digit) return false;
    }
    return true;
}

u64 hash_of_stem(std::string_view stem) noexcept {
    if (looks_like_hash_stem(stem)) {
        return std::strtoull(std::string(stem.substr(2)).c_str(), nullptr, 16);
    }
    return static_cast<u64>(rad_hash(stem));
}

// How many components the engine creates from one row. `numpooled == 0xFFFF` means "not pooled",
// which is one; anything else is the multiplier.
u32 pooled_count(const model::ComponentInstance& comp) noexcept {
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    if (layout == nullptr || layout->record == nullptr) return 1;
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (field.name != "numpooled") continue;
        for (const auto& entry : comp.fields) {
            if (entry.first != field.id) continue;
            const u32* value = std::get_if<u32>(&entry.second.v);
            if (value == nullptr) return 1;
            return (*value == 0xFFFFu) ? 1u : *value;
        }
    }
    return 1;
}

double ms_since(std::chrono::steady_clock::time_point from) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

}  // namespace

std::optional<bool> is_stock_level_hash(const NameTable& names, u64 level_hash) {
    if (names.from_roster() == 0) return std::nullopt;
    return names.in_roster(level_hash);
}

std::filesystem::path executable_dir() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) return {};
        if (length < path.size()) return std::filesystem::path(path.substr(0, length)).parent_path();
        path.resize(path.size() * 2);
    }
}

std::filesystem::path default_level_roster() {
    if (const char* env = std::getenv("ECHO_LEVEL_NAMES"); env != nullptr && *env != '\0') return env;
    return executable_dir() / "level_names.json";
}

std::vector<StockLevelEntry> enumerate_stock_levels(const std::filesystem::path& corpus_root,
                                                    const NameTable& names) {
    std::vector<StockLevelEntry> out;
    // Every level ships a CGameLevelInfoResource — it is what carries the parent link — so its
    // directory IS the level roster, derived from the extract rather than from a list we maintain.
    std::error_code ec;
    const std::filesystem::path dir = corpus_root / codecs::level_info_emitter().type_name;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".bin") continue;
        StockLevelEntry level;
        level.stem = echo::path_utf8(entry.path().stem());
        level.hash = hash_of_stem(level.stem);
        level.name = looks_like_hash_stem(level.stem) ? std::string(names.lookup(level.hash))
                                                      : level.stem;
        out.push_back(std::move(level));
    }
    std::sort(out.begin(), out.end(), [](const StockLevelEntry& a, const StockLevelEntry& b) {
        if (a.name.empty() != b.name.empty()) return b.name.empty();
        return a.name.empty() ? a.stem < b.stem : a.name < b.name;
    });
    return out;
}

std::vector<HostChoice> stock_hosts(std::span<const StockLevelEntry> levels) {
    std::vector<std::string> names;
    for (const StockLevelEntry& level : levels)
        if (!level.name.empty()) names.push_back(level.name);
    return stock_hosts(names);
}

std::string_view level_unavailable_reason(const StockLevelEntry& level) {
    if (level.name.empty()) return "This level has no name in the game files, so the editor can't open it.";
    return {};
}

std::vector<LevelMenuRow> level_menu_rows(const std::vector<StockLevelEntry>& levels) {
    std::vector<LevelMenuRow> rows;
    rows.reserve(levels.size());
    for (const StockLevelEntry& level : levels) {
        rows.push_back({level.name.empty() ? level.stem : level.name, level.stem, level_unavailable_reason(level)});
    }
    return rows;
}

std::string_view level_menu_note(const std::vector<LevelMenuRow>& rows) {
    const bool any_greyed = std::any_of(rows.begin(), rows.end(), [](const LevelMenuRow& r) { return !r.unavailable.empty(); });
    if (!any_greyed) return {};
    return "Greyed levels have no name in the game files, so the editor can't open them.";
}

namespace {
OpenRunner g_open_runner;
}  // namespace

void   set_open_runner(OpenRunner runner) { g_open_runner = std::move(runner); }
Status run_open(const std::function<Status()>& work) { return g_open_runner ? g_open_runner(work) : work(); }

EditorSession::EditorSession() : graphs_(std::make_shared<script::GraphStore>()) {
    stack_.emplace(doc_);
    detail::session_opened(*this);
}

EditorSession::~EditorSession() { detail::session_closed(*this); }

Status EditorSession::load_names(const std::filesystem::path& symbol_pool) {
    return edit_names([&](NameTable& t) { return t.load(symbol_pool); });
}

Status EditorSession::add_level_roster(const std::filesystem::path& roster) {
    return edit_names([&](NameTable& t) { return t.add_roster(roster); });
}

Status EditorSession::add_recovered_names(const std::filesystem::path& ledger) {
    return edit_names([&](NameTable& t) { return t.add_recovered(ledger); });
}

Status EditorSession::add_echo_symbols(const std::filesystem::path& table) {
    return edit_names([&](NameTable& t) { return t.add_echo_symbols(table); });
}

void EditorSession::close() {
    ++generation_;
    stack_.reset();
    doc_ = model::Document{};
    settings_ = persist::ProjectSettings{};
    report_ = importers::ImportReport{};
    diags_.clear();
    stats_ = SessionStats{};
    hierarchy_.clear();
    history_.clear();
    undone_.clear();
    agent_key_ = CommandId{};
    agent_label_.clear();
    drop_redo_stash();
    project_.clear();
    baseline_depth_   = kNoBaseline;
    baseline_on_disk_ = false;
    graphs_ = std::make_shared<script::GraphStore>();
    unreadable_graphs_.clear();
    level_script_host_.reset();
    history_cut_.clear();
    project_events_ = script::EventRegistry{};
    custom_sounds_ = {};
    rule_edits_.clear();
    saved_rule_edits_.clear();
    file_edits_.clear();
    mode_spec_ = {};
    saved_mode_spec_ = {};
    mode_load_error_.clear();
    lighting_.reset();
    lighting_source_.clear();
    light_tags_ = {};
    bake_quality_ = {};
    lighting_request_.reset();
    layer_request_.reset();
    ++layer_generation_;
    layers_.clear();
    dist::set_project_families({});
    // ★ `corpus_` is NOT cleared: it is where stock content lives on this machine, not a property
    //   of the document being closed. Wiping it here is what left `open_project` with no corpus.
    open_ = false;
    quest_stage_.clear();
    quest_textures_.reset();
    quest_stage_reused_ = false;
    quest_report_.reset();
    autosaved_stage_.clear();
    autosaved_level_data_.clear();
    overlay_claim_.release();
    stack_.emplace(doc_);
}

Status EditorSession::open_stock_level(const std::filesystem::path& corpus_root,
                                       std::string_view stem, std::span<const u64> omit) {
    return run_open([&] { return open_level_files(corpus_root, {}, stem, omit, false); });
}

std::string quest_mode_family(std::string_view pc_twin, std::string_view pc_parent) {
    const std::optional<model::gameplay::Mode> mode = stock_family_mode(pc_twin, pc_parent);
    return mode ? std::string(model::gameplay::preset_of(*mode).key) : std::string();
}

Result<StagedQuestLevel> stage_quest_level_for_open(const quest::QuestSource& source, std::string_view quest_level,
                                                    const std::filesystem::path& pc_corpus, const std::filesystem::path& cache_dir,
                                                    std::span<const u64> game_levels, bool retarget, quest::StageProgress* progress,
                                                    bool defer_textures) {
    using R = Result<StagedQuestLevel>;
    const auto refuse = [](std::span<const Diagnostic> why) { return R(std::vector<Diagnostic>(why.begin(), why.end())); };
    const Result<dist::StockIndex> pc = dist::StockIndex::load(pc_corpus.parent_path(), platform::Platform::Win10);
    if (!pc.has_value()) return refuse(pc.diagnostics());
    const Result<std::vector<quest::QuestLevelEntry>> levels =
        quest::enumerate_quest_levels(source, pc.value(), quest::roster_level_names(), quest_mode_family);
    if (!levels.has_value()) return refuse(levels.diagnostics());
    const auto entry = std::ranges::find(levels.value(), quest_level, &quest::QuestLevelEntry::quest_name);
    if (entry == levels.value().end()) {
        const Diagnostic d{Severity::Blocking, "QUEST.OPEN.UNKNOWN", std::string(quest_level) + " is not a level of this Quest data.", std::string(quest_level), {}};
        return refuse(std::span(&d, 1));
    }
    if (!entry->unavailable_reason.empty()) {
        const Diagnostic d{Severity::Blocking, "QUEST.OPEN.UNAVAILABLE", entry->quest_name + " cannot be opened: " + entry->unavailable_reason, entry->quest_name, {}};
        return refuse(std::span(&d, 1));
    }
    const std::vector<u64> levels_in_game(game_levels.begin(), game_levels.end());
    const Result<quest::StagePlan> plan = quest::plan_quest_level(source, pc.value(), levels_in_game, pc_corpus, *entry);
    if (!plan.has_value()) return refuse(plan.diagnostics());
    const quest::QuestMaterialLayouts layouts = quest::load_quest_material_layouts(source);
    quest::ReverseRegistry            registry = quest::make_reverse_registry();
    if (!retarget) std::erase_if(registry.passes, [](const auto& pass) { return pass->name() == "shaderset retarget"; });
    const quest::ReverseContext       context{source, pc.value(), pc_corpus, &layouts, cache_dir, progress, nullptr, defer_textures};
    quest::ConversionReport           report;
    const Result<quest::StagedLevel>  staged = quest::stage_quest_level(plan.value(), context, registry, report);
    if (!staged.has_value()) return refuse(staged.diagnostics());
    return R(StagedQuestLevel{staged.value().root, plan.value().level_name, staged.value().reused,
                              std::make_shared<const quest::ConversionReport>(std::move(report)), staged.value().pending_textures});
}

std::vector<u64> EditorSession::quest_game_levels() {
    if (names_->from_roster() == 0) (void)edit_names([](NameTable& t) { return t.add_roster(default_level_roster()); });
    return names_->roster_levels();
}

Status EditorSession::open_staged_quest_level(const std::filesystem::path& pc_corpus, const Result<StagedQuestLevel>& staged) {
    if (!staged.has_value()) {
        close();
        Status status;
        for (const Diagnostic& d : staged.diagnostics()) {
            diags_.push_back(d);
            status.add(d);
        }
        return status;
    }
    Status status = run_open([&] { return open_quest_stage(pc_corpus, staged.value().stage_root, staged.value().level_name); });
    if (status.ok()) {
        quest_stage_reused_ = staged.value().reused;
        quest_report_       = staged.value().report;
        finish_map_file_open();
    }
    return status;
}

Status EditorSession::open_quest_level(const quest::QuestSource& source, std::string_view quest_level,
                                       const std::filesystem::path& pc_corpus, const std::filesystem::path& cache_dir) {
    const std::vector<u64> game_levels = quest_game_levels();
    return open_staged_quest_level(pc_corpus, stage_quest_level_for_open(source, quest_level, pc_corpus, cache_dir, game_levels, quest_retarget_, nullptr));
}

Status EditorSession::open_quest_stage(const std::filesystem::path& pc_corpus, const std::filesystem::path& stage_root,
                                       std::string_view level_name) {
    std::error_code ec;
    if (stage_root.empty() || !std::filesystem::is_directory(stage_root, ec)) {
        close();
        const Diagnostic d{Severity::Blocking, "QUEST.OPEN.NO_STAGE",
                           "The converted Quest files of " + std::string(level_name) + " are not at " + echo::path_utf8(stage_root)
                               + " (the folder was removed). Open the Quest level again from File > Open to convert them.",
                           std::string(level_name), {}};
        diags_.push_back(d);
        Status status;
        status.add(d);
        return status;
    }
    Status status = open_level_files(pc_corpus, stage_root, level_name, {}, true);
    if (status.ok()) {
        quest_stage_ = stage_root;
        restore_map_file_light();
    }
    return status;
}

Status EditorSession::open_level_files(const std::filesystem::path& corpus_root, const std::filesystem::path& files_root,
                                       std::string_view stem, std::span<const u64> omit, bool force_custom) {
    close();
    corpus_ = corpus_root;
    Status status;
    // Whether the level is the game's or the user's own map decides which files its package carries.
    if (names_->from_roster() == 0) (void)edit_names([](NameTable& t) { return t.add_roster(default_level_roster()); });
    // A refusal has to be READABLE afterwards. Reporting it only through the returned Status left
    // `diagnostics()` empty, so the editor's own report said a level failed to open and could not
    // say why -- which is how three of the four levels tried in verification looked identical.
    const auto refuse = [&](const char* code, std::string message, std::string subject) {
        const Diagnostic d{Severity::Blocking, code, std::move(message), std::move(subject), {}};
        diags_.push_back(d);
        status.add(d);
    };

    // ── 1. The level's NAME. The identity is minted from it and from nothing else, so a stem we
    //    cannot name is a level we cannot open — reported as such rather than opened nameless.
    const u64 level_hash = hash_of_stem(stem);
    std::string level_name(looks_like_hash_stem(stem) ? names_->lookup(level_hash) : stem);
    if (level_name.empty()) {
        refuse("UI.OPEN.UNNAMED",
               "The level file " + std::string(stem)
                   + " is named only by a number, and the editor can't find the level's real name for it, "
                     "so it can't be opened. Open the level by name from the level list, "
                     "or rename the file to the level's name.",
               std::string(stem));
        return status;
    }
    if (static_cast<u64>(rad_hash(level_name)) != level_hash) {
        refuse("UI.OPEN.NAMEMISMATCH",
               "rad_hash of this name is not the hash its file is named for, which is "
                   + foundation::id_name(level_hash, foundation::IdKind::Level), level_name);
        return status;
    }

    // ── 2. The PARENT, read out of the level's own bytes rather than guessed. The name comes back
    //    through the same self-verifying pool, so the parent token is minted from a name the level
    //    itself declares.
    std::string parent_name;
    {
        const std::filesystem::path dir = (files_root.empty() ? corpus_root : files_root) / codecs::level_info_emitter().type_name;
        std::error_code ec;
        std::filesystem::path file = dir / (level_name + ".bin");
        if (!std::filesystem::exists(file, ec)) file = dir / foundation::HexKey(level_hash, foundation::kStemBin);
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
        if (bytes.has_value()) {
            Result<Symbol64> parent = codecs::decode_level_info_parent(bytes.value());
            if (parent.has_value() && static_cast<u64>(parent.value()) != codecs::kUnsetSymbol) {
                const u64 parent_hash = static_cast<u64>(parent.value());
                parent_name = std::string(names_->lookup(parent_hash));
                if (parent_name.empty()) {
                    refuse("UI.OPEN.PARENT_UNNAMED",
                           "This level is made from the game level " + foundation::id_name(parent_hash, foundation::IdKind::Level)
                               + ", whose name the editor can't find, "
                                 "so it can't be opened. Update or repair EchoConstruct so its list of game levels "
                                 "includes that level.",
                           level_name);
                    return status;
                }
            }
        } else {
            refuse("UI.OPEN.NOLEVELINFO",
                   "no CGameLevelInfoResource for this level: " + echo::path_utf8(file), level_name);
            return status;
        }
    }

    settings_.level_name = level_name;
    settings_.parent_level_name =
        parent_name.empty() ? std::optional<std::string>{} : std::optional<std::string>(parent_name);

    // ── 3. The identity triple, stamped once, here. `DocumentEditor` has `set_parent_token` and no
    //    `set_self_token`, so a Document's OWN identity cannot be authored through the command path
    //    at all (reported as a contract observation). The shell is the layer that holds the name, so
    //    the shell is where the mint happens.
    doc_.identity.self = IdentityFactory::mint(level_name);
    doc_.identity.parent = parent_name.empty() ? IdentityFactory::null_token()
                                               : IdentityFactory::mint(parent_name);

    // ── 4. The import, through the same BulkTransaction every other write goes through.
    const std::optional<bool> stock = force_custom ? std::optional<bool>(false) : is_stock_level_hash(*names_, level_hash);
    if (!stock) {
        refuse("UI.OPEN.NO_ROSTER",
               "The level roster (level_names.json) is not loaded and none was found at "
                   + echo::path_utf8(default_level_roster()) + ", so the editor cannot tell whether " + level_name
                   + " is a level the game ships or your own map. Opened as a game level, your map would lose its "
                     "own files. Load level_names.json and open it again.",
               level_name);
        return status;
    }
    importers::StockLevelSource src{corpus_root, level_name, parent_name};
    src.files_root = files_root;
    src.carry_own_files = !*stock;
    src.game_levels = names_->roster_levels();
    const auto started = std::chrono::steady_clock::now();
    Result<importers::ImportReport> imported = importers::import_stock_level(doc_, *stack_, src);
    stats_.import_ms = ms_since(started);

    for (const Diagnostic& d : imported.diagnostics()) diags_.push_back(d);
    if (!imported.has_value()) {
        for (const Diagnostic& d : diags_) status.add(d);
        return status;
    }
    report_ = imported.value();
    if (!files_root.empty()) overlay_claim_.install(DataOverlay{corpus_root, files_root, level_hash});

    // ── 5. The numbers, every one with its denominator.
    stats_.coverage.files_present = report_.files_present;
    stats_.coverage.files_modelled = report_.files_decoded;
    stats_.coverage.bytes_present = report_.bytes_present;
    stats_.coverage.bytes_modelled = report_.bytes_decoded;
    for (const importers::ImportTypeRow& row : report_.types) {
        if (row.decoded) continue;
        ++stats_.coverage.gap_files;
        stats_.coverage.gap_bytes += row.bytes;
    }

    if (!omit.empty()) {
        Result<persist::AuthoredCommand> omitted = persist::author_stock_omission(doc_, omit);
        for (const Diagnostic& d : omitted.diagnostics()) diags_.push_back(d);
        if (!omitted.has_value()) {
            for (const Diagnostic& d : diags_) status.add(d);
            return status;
        }
        stack_->apply(std::move(omitted.value().command));
        stack_.emplace(doc_);
    }

    const CsNameHash extras = codecs::actor_extras_system();
    stats_.actors = doc_.actors.size();
    stats_.resources = doc_.resources.size();
    for (const model::Actor& actor : doc_.actors) {
        stats_.components += actor.components.size();
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system == extras) continue;
            ++stats_.archive_components;
            const u32 pooled = pooled_count(comp);
            stats_.engine_instances += pooled;
            if (pooled != 1) ++stats_.pooled_rows;
        }
        switch (actor_label_of(actor, *names_).source) {
            case LabelSource::Authored:
            case LabelSource::Minted:
            case LabelSource::Nodeid:     ++stats_.label_from_nodeid; break;
            case LabelSource::NameSymbol: ++stats_.label_from_name_symbol; break;
            case LabelSource::Prefab:     ++stats_.label_from_prefab; break;
            case LabelSource::Hash:       ++stats_.label_from_hash; break;
        }
    }

    refresh_hierarchy();

    stats_.named_actors = stats_.label_from_nodeid + stats_.label_from_name_symbol
                          + stats_.label_from_prefab;

    // An imported level is an UNSAVED project, and it is dirty from the first instant: the import
    // itself is the work that must not be lost. `import 90 s + edit 3 h + close` is the failure
    // this packet exists to prevent, and it starts at the import, not at the first edit.
    if (*stock) apply_solved_lighting_file(level_name);
    lighting_source_ = level_name;
    resolve_lighting();
    fold_lighting_law();
    set_baseline(false);
    open_ = true;
    publish_family();
    for (const Diagnostic& d : diags_) status.add(d);
    return status;
}

// The light solver's values for this stock level, when the editor ships them: written like the import's own
// lights, with no undo entry, before the lighting resolves (a fitted law row keeps its own routing).
void EditorSession::apply_solved_lighting_file(const std::string& level_name) {
    const std::filesystem::path file = solved_lighting_dir_.empty() ? std::filesystem::path() : solved_lighting_dir_ / (level_name + ".tsv");
    std::error_code ec;
    if (file.empty() || !std::filesystem::is_regular_file(file, ec)) {
        std::fprintf(stderr, "solved lighting: %s: not found, stock values kept\n", level_name.c_str());
        return;
    }
    std::ifstream in(file, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    Result<SolvedLighting> solved = parse_solved_lighting(text);
    std::vector<DerivedLightTag> derived;
    Result<std::size_t> applied = solved.has_value() ? apply_solved_lighting(stack_->editor(), doc_, solved.value(), &derived)
                                                      : Result<std::size_t>(std::vector<Diagnostic>(solved.diagnostics().begin(), solved.diagnostics().end()));
    if (!applied.has_value()) {
        const std::string why = applied.diagnostics().empty() ? std::string("refused") : applied.diagnostics().front().message;
        std::fprintf(stderr, "solved lighting: %s: %s refused (%s), stock values kept\n", level_name.c_str(), echo::path_utf8(file).c_str(), why.c_str());
        diags_.push_back({Severity::Warning, "UI.LIGHTING.SOLVED_REFUSED", "The solved light values in " + echo::path_utf8(file) + " were not applied: " + why,
                          level_name, {}});
        return;
    }
    // The derived lights are part of the import, like its own lights: tagged without marking the lighting edited.
    for (DerivedLightTag& tag : derived) light_tags_.tags.push_back(std::move(tag));
    std::fprintf(stderr, "solved lighting: %s: applied %s (%zu lights, %zu derived, %zu writes)\n", level_name.c_str(), echo::path_utf8(file).c_str(),
                 solved.value().lights.size(), solved.value().derived.size(), applied.value());
    if (const std::string stale = stale_solved_lighting(solved.value()); !stale.empty())
        std::fprintf(stderr, "solved lighting: %s: OUT OF DATE, %s\n", level_name.c_str(), stale.c_str());
}

std::filesystem::path EditorSession::solved_lighting_file() const {
    // A template's source is "template:<key>", never a level.
    if (solved_lighting_dir_.empty() || lighting_source_.empty() || lighting_source_.find(':') != std::string::npos) return {};
    std::filesystem::path file = solved_lighting_dir_ / (lighting_source_ + ".tsv");
    return solved_lighting_ever_shipped(file).empty() ? std::filesystem::path() : file;
}

namespace {

// The project's lighting record: "source=<level>", "bake_quality=<setting>" unless it is Normal, the tags, then the
// derived row's own lines when there is one. Nothing at all for a level with none of them.
void write_lighting_lines(std::ostream& out, const std::string& source, const bakes::FinalQualitySetting& quality_setting,
                          const DerivedLightTags& tags, const std::optional<DerivedLighting>& derived) {
    const std::string quality = bakes::format_final_quality(quality_setting);
    if (source.empty() && !derived && quality.empty() && tags.tags.empty()) return;
    out << "source=" << source << '\n';
    if (!quality.empty()) out << "bake_quality=" << quality << '\n';
    write_derived_light_tags(out, tags);
    if (derived) out << lighting_sidecar_text(*derived);
}

}  // namespace

void EditorSession::LightingRecord::operator()(std::ostream& out) const { write_lighting_lines(out, source, quality, tags, derived); }

void EditorSession::write_lighting_record(std::ostream& out) const {
    write_lighting_lines(out, lighting_source_, bake_quality_, light_tags_, lighting_);
}

void EditorSession::add_derived_light_tags(std::vector<DerivedLightTag> tags) {
    if (tags.empty()) return;
    for (DerivedLightTag& t : tags) light_tags_.tags.push_back(std::move(t));
    ++lighting_revision_;
}

void EditorSession::set_bake_quality(const bakes::FinalQualitySetting& setting) {
    const bakes::FinalQualitySetting next = bakes::clamped(setting);
    if (next == bake_quality_) return;
    bake_quality_ = next;
    ++lighting_revision_;
}

// A level or "template:<key>". Either becomes part of a path, and the map that names it may be somebody else's.
static bool names_a_source(std::string_view source) {
    constexpr std::string_view kTemplate = "template:";
    return is_plain_file_name(source.starts_with(kTemplate) ? source.substr(kTemplate.size()) : source);
}

void EditorSession::resolve_lighting() {
    lighting_request_.reset();
    // A map the light solver fitted keeps its own row: its values live in its lights, materials and sky.
    if (const Result<bakes::LightAssignment> own = bakes::parse_assignment(doc_.level.law); own.ok() && bakes::is_fitted_row(own.value()))
        return;
    if (lighting_source_.empty() && lighting_ && names_a_source(lighting_->level)) lighting_source_ = lighting_->level;
    // A project saved before the source was kept is a stock level's own import (or a map made from one
    // under that level's name).
    if (lighting_source_.empty()) lighting_source_ = settings_.level_name;
    // So does a new map opened from its export: its source is the level its template came from.
    if (const Result<bakes::LightAssignment> own = bakes::parse_assignment(doc_.level.law); own.ok() && bakes::is_template_row(own.value()))
        return;
    if (corpus_.empty()) return;   // no game files on this machine: the saved row is all there is
    Result<bakes::LightAssignment> law = global_light_law();
    if (!law.ok()) {
        LightingRequest unreadable{corpus_, lighting_source_, {}, {}, "the lighting law table does not read", LightingMiss::LawMissing};
        unreadable.refusal = law.diagnostics().empty() ? std::string("it has no '*' row") : law.diagnostics().front().message;
        lighting_request_ = std::move(unreadable);
        return;
    }
    const std::string stock_sha = stock_lightmap_sha256(corpus_, lighting_source_);
    if (stock_sha.empty()) return;   // no stock lightmap to fit to: the global law, and the badge says Uncalibrated
    if (lighting_ && lighting_is_current(*lighting_, stock_sha, law.value())) return;
    if (std::optional<DerivedLighting> cached = cached_lighting(lighting_source_, stock_sha, law.value())) {
        lighting_ = std::move(cached);
        ++lighting_revision_;
        fold_lighting_law();
        return;
    }
    LightingRequest request{corpus_, lighting_source_, stock_sha, law.value(), "missing"};
    if (lighting_) {
        // The project's saved row is out of date: `why` says what changed since it was solved.
        if (lighting_->method_version != bakes::kLightFitMethodVersion) {
            request.miss = LightingMiss::BuildMismatch;
            request.why = "this EchoConstruct build solves lighting differently from the one that solved the lighting saved in this "
                          "project (lighting fit method " + std::to_string(bakes::kLightFitMethodVersion) + ", solved with " +
                          std::to_string(lighting_->method_version) + ")";
        } else if (lighting_->stock_sha256 != stock_sha) {
            request.miss = LightingMiss::GameFilesDiffer;
            request.why = "your game's lighting for this level differs from the ones the lighting saved in this project was solved for";
        } else {
            request.miss = LightingMiss::LawChanged;
            request.why = "the lighting law in data\\bake_calibration.tsv was changed after the lighting saved in this project was solved";
        }
    } else {
        request.miss = classify_lighting_miss(shipped_fit_manifest(), global_light_law_load(), lighting_source_, stock_sha);
        // The notice and Solve's disabled reason say why the shipped refusal stands (its fits.tsv note).
        if (request.miss == LightingMiss::CannotCalibrate)
            request.refusal = lighting_miss_detail(request.miss, shipped_fit_manifest(), global_light_law_load(), lighting_source_);
    }
    lighting_request_ = std::move(request);
}

Status EditorSession::set_derived_lighting(std::optional<DerivedLighting> d) {
    if (!open_)
        return Status({Diagnostic{Severity::Blocking, "UI.LIGHTING.NO_LEVEL",
                                  "Open a level or project before setting its lighting.", {}, {}}});
    lighting_ = std::move(d);
    ++lighting_revision_;
    if (lighting_) {
        fold_lighting_law();
    } else if (!doc_.level.law.empty()) {
        model::LevelFacts facts = doc_.level;
        facts.law.clear();
        stack_->editor().set_level_facts(std::move(facts));
    }
    return {};
}

Status EditorSession::adopt_derived_lighting(DerivedLighting derived) {
    Status status;
    lighting_ = std::move(derived);
    ++lighting_revision_;
    lighting_request_.reset();
    fold_lighting_law();
    if (!store_cached_lighting(*lighting_))
        status.add({Severity::Info, "UI.LIGHTING.NOT_CACHED",
                    "The derived lighting could not be cached in " + echo::path_utf8(lighting_cache_dir()) + "; the next open fits it again.", {}, {}});
    return status;
}

Result<bakes::LightAssignment> template_light_law(std::string_view template_key, std::string_view settings) {
    Result<bakes::LightAssignment> law = global_light_law();
    if (!law.ok()) return law;
    std::vector<std::pair<std::string, std::string>> fields;
    const auto put_all = [&fields](std::string_view cell) {
        while (!cell.empty()) {
            const std::size_t end = cell.find(';');
            const std::string_view pair = cell.substr(0, end);
            cell = end == std::string_view::npos ? std::string_view{} : cell.substr(end + 1);
            if (pair.empty()) continue;
            const std::size_t eq = pair.find('=');
            std::string key(pair.substr(0, eq));
            std::string value(eq == std::string_view::npos ? std::string_view{} : pair.substr(eq + 1));
            const auto it = std::find_if(fields.begin(), fields.end(), [&](const auto& f) { return f.first == key; });
            if (it == fields.end()) fields.emplace_back(std::move(key), std::move(value));
            else it->second = std::move(value);
        }
    };
    put_all(bakes::serialise(law.value()));
    put_all(settings);
    std::string cell;
    for (const auto& [key, value] : fields) cell += (cell.empty() ? "" : ";") + key + "=" + value;
    Result<bakes::LightAssignment> row = bakes::parse_assignment(cell);
    if (!row.ok()) {
        std::vector<Diagnostic> why;
        for (const Diagnostic& d : row.diagnostics())
            why.push_back({Severity::Blocking, "UI.TEMPLATE.LIGHTING",
                           "The template '" + std::string(template_key) + "' has bad lighting settings: " + d.message, {}, {}});
        return why;
    }
    row.value().source = "template|" + std::string(template_key);
    return row;
}

Status EditorSession::adopt_template_lighting(std::string_view template_key, std::string_view settings) {
    Result<bakes::LightAssignment> row = template_light_law(template_key, settings);
    if (!row.ok()) return Status(std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end()));
    persist::LevelSettings next = level_settings();
    next.facts.law = bakes::serialise(row.value());
    const std::size_t reported = diags_.size();
    if (!set_level_settings(next, "Template lighting"))
        return Status(std::vector<Diagnostic>(diags_.begin() + static_cast<std::ptrdiff_t>(reported), diags_.end()));
    DerivedLighting lighting;
    lighting.assignment = std::move(row.value());
    lighting.level = "template:" + std::string(template_key);
    lighting_source_ = lighting.level;
    lighting_ = std::move(lighting);
    lighting_request_.reset();
    return {};
}

// A derived row (an import's, a cache hit's or a finished fit's) becomes the level's law. It is derived data,
// not an authoring step, so it is written through the editor without an undo entry; a facts edit writes only
// the fields it changed, so undoing one never takes this law back.
void EditorSession::fold_lighting_law() {
    if (!lighting_) return;
    if (const Result<bakes::LightAssignment> own = bakes::parse_assignment(doc_.level.law); own.ok() && bakes::is_fitted_row(own.value()))
        return;
    std::string law = bakes::serialise(lighting_->assignment);
    if (doc_.level.law == law) return;
    model::LevelFacts facts = doc_.level;
    facts.law = std::move(law);
    stack_->editor().set_level_facts(std::move(facts));
}

Status EditorSession::decline_lighting_request(const std::string& why) {
    if (!lighting_request_) return {};
    // The request stays, so the notice stays true; Solve lighting (slow) now gives this refusal instead of starting.
    lighting_request_->miss    = LightingMiss::CannotCalibrate;
    const std::string level = lighting_request_->level;
    lighting_request_->refusal = plain_refusal_reason(level, why);
    const Diagnostic d{Severity::Warning, "UI.LIGHTING.NOT_DERIVED",
                       "This level's original lighting can't be used as a guide (" + lighting_request_->refusal + "), so it bakes " +
                           (lighting_ ? "with the lighting the project was saved with, which is out of date."
                                      : "with a general lighting estimate, so results are approximate."),
                       level, {}};
    diags_.push_back(d);
    return Status({d});
}

Status EditorSession::derive_stock_lighting(ExplicitSolve solve) {
    if (!lighting_request_) return {};
    Result<DerivedLighting> derived = derive_requested_lighting(*lighting_request_, *names_, nullptr, solve);
    if (!derived.ok()) return decline_lighting_request(derived.diagnostics().empty() ? "the fit refused" : derived.diagnostics().front().message);
    return adopt_derived_lighting(std::move(derived.value()));
}

Result<DerivedLighting> derive_requested_lighting(const LightingRequest& request, const NameTable& names, FitProgress* progress,
                                                  ExplicitSolve solve) {
    if (progress && progress->cancel)
        return Result<DerivedLighting>(std::vector<Diagnostic>{
            {Severity::Blocking, "BAKE.LIGHTING.DERIVE_CANCELLED", request.level + ": the lighting fit was cancelled.", request.level, {}}});
    EditorSession stock;
    stock.use_names(names);
    const Status opened = stock.open_stock_level(request.corpus, request.level);
    if (!opened.ok() || !stock.is_open())
        return Result<DerivedLighting>(std::vector<Diagnostic>{
            {Severity::Blocking, "UI.LIGHTING.NO_STOCK",
             request.level + " did not open (" + (opened.diagnostics().empty() ? std::string("no reason") : opened.diagnostics().front().message) + ")",
             request.level, {}}});
    return derive_level_lighting(snapshot_for_export(stock), request.law, progress, solve);
}

// ─────────────────────────────────────────────────────────────────────────────
// The project
// ─────────────────────────────────────────────────────────────────────────────
namespace {

// One command of an agent batch: the wrapped command keyed and labelled as the batch, so the stack and the
// journal group every command of the batch into one undo step.
class AgentGroupStep final : public model::Command {
public:
    AgentGroupStep(std::unique_ptr<model::Command> inner, CommandId key, std::string label)
        : inner_(std::move(inner)), key_(key), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { inner_->apply(e); }
    void        revert(model::DocumentEditor& e) override { inner_->revert(e); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return key_; }
    std::size_t approx_bytes() const override { return inner_->approx_bytes() + sizeof(*this) + label_.size(); }

private:
    std::unique_ptr<model::Command> inner_;
    CommandId                       key_;
    std::string                     label_;
};

}  // namespace

void EditorSession::begin_agent_group(CommandId key, std::string label) {
    seal_history();
    agent_key_   = key;
    agent_label_ = std::move(label);
}

void EditorSession::end_agent_group() noexcept {
    agent_key_ = CommandId{};
    agent_label_.clear();
    if (stack_) stack_->seal();
}

void EditorSession::stash_redo() {
    if (!stack_ || mutant_no_redo_stash) return;
    stashed_redo_     = stack_->take_redo();
    stashed_undone_   = std::exchange(undone_, {});
    stashed_baseline_ = baseline_depth_;
}

void EditorSession::restore_redo() {
    if (!stack_ || mutant_no_redo_stash) return;
    stack_->restore_redo(std::move(stashed_redo_));
    undone_         = std::move(stashed_undone_);
    baseline_depth_ = stashed_baseline_;
    drop_redo_stash();
}

void EditorSession::drop_redo_stash() noexcept {
    stashed_redo_.clear();
    stashed_undone_.clear();
    stashed_baseline_ = kNoBaseline;
}

bool EditorSession::apply(Result<persist::AuthoredCommand> authored) {
    perf::PhaseScope phase(perf::Phase::session_apply);
    if (!authored.has_value()) {
        for (const Diagnostic& d : authored.diagnostics()) diags_.push_back(d);
        return false;
    }
    if (edit_locked_ && !mutant_ignore_edit_lock) {
        diags_.push_back({Severity::Blocking, "UI.EDIT.AGENT_APPLYING", "The agent is applying a batch; the edit was not made.", {}, {}});
        return false;
    }
    if (agent_key_ != CommandId{} && !mutant_skip_agent_grouping) {
        authored.value().command =
            std::make_unique<AgentGroupStep>(std::move(authored.value().command), agent_key_, agent_label_);
    }
    // The journal group is keyed the way CommandStack keys its undo group, so one undo removes
    // exactly what one gesture added.
    const CommandId key = authored.value().command->coalesce_key();
    const bool coalesced = !history_.empty() && stack_->joins_open_group(key);
    // Growing the group at the baseline, or discarding the redo branch that holds it, leaves no
    // undo position that reproduces the baseline document.
    if ((coalesced && baseline_depth_ == history_.size()) ||
        (baseline_depth_ != kNoBaseline && baseline_depth_ > history_.size())) {
        baseline_depth_ = kNoBaseline;
    }
    follow_parent(std::span(&authored.value().entry, 1), false);
    if (coalesced) {
        history_.back().entries.push_back(std::move(authored.value().entry));
    } else {
        history_.push_back(HistoryGroup{{std::move(authored.value().entry)},
                                        authored.value().command->label(),
                                        agent_key_ != CommandId{} && !mutant_agent_steps_unmarked});
    }
    // A new edit discards the redo branch, exactly as the command stack does.
    undone_.clear();
    stack_->apply(std::move(authored.value().command));
    return true;
}

bool EditorSession::undo() {
    if (!stack_->undo()) return false;
    if (!history_.empty()) {
        follow_parent(history_.back().entries, true);
        undone_.push_back(std::move(history_.back()));
        history_.pop_back();
    }
    return true;
}

bool EditorSession::drop_last_command(std::size_t keep_depth) {
    if (!stack_->drop_last(keep_depth)) return false;
    // apply() journals one entry per command, grouped as the stack groups them.
    if (!history_.empty() && !history_.back().entries.empty()) {
        follow_parent(std::span(&history_.back().entries.back(), 1), true);
        history_.back().entries.pop_back();
        if (history_.back().entries.empty()) history_.pop_back();
    }
    if (baseline_depth_ != kNoBaseline && baseline_depth_ > history_.size()) baseline_depth_ = kNoBaseline;
    return true;
}

void EditorSession::discard_redo() {
    stack_->discard_redo();
    undone_.clear();
    if (baseline_depth_ != kNoBaseline && baseline_depth_ > history_.size()) baseline_depth_ = kNoBaseline;
}

bool EditorSession::redo() {
    if (!stack_->redo()) return false;
    if (!undone_.empty()) {
        follow_parent(undone_.back().entries, false);
        history_.push_back(std::move(undone_.back()));
        undone_.pop_back();
    }
    return true;
}

std::optional<ActorId> EditorSession::level_script_host() const {
    // Projects from before L8a may have pinned the level owner, where graphs never tick in game.
    const std::optional<ActorId> root = script::level_root(doc_);
    if (level_script_host_) {
        for (const model::Actor& a : doc_.actors) {
            if (static_cast<u64>(a.nodeid) == *level_script_host_ && a.id != root) return a.id;
        }
    }
    return script::level_script_owner(doc_);
}

void EditorSession::pin_level_script_host(ActorId actor) {
    if (const model::Actor* a = model::find_actor(doc_, actor)) level_script_host_ = static_cast<u64>(a->nodeid);
}

std::vector<persist::ScriptGraphText> EditorSession::live_graph_texts() const {
    std::vector<persist::ScriptGraphText> out;
    for (const std::string& name : graphs_->names()) {
        out.push_back({name, script::serialize(script::actor_refs_to_nodeids(*graphs_->get(name), doc_))});
    }
    return out;
}

std::vector<persist::ScriptGraphText> EditorSession::graph_texts() const {
    std::vector<persist::ScriptGraphText> out = live_graph_texts();
    out.insert(out.end(), unreadable_graphs_.begin(), unreadable_graphs_.end());
    return out;
}

std::vector<persist::JournaledCommand> EditorSession::history() const { return saved_history().entries; }

EditorSession::SavedHistory EditorSession::saved_history() const {
    // Graph edits and script attaches undo within a session but have no rebinder; what they did is
    // in the snapshot and the graph section, so the file carries no entry that a reopen would refuse.
    // An attach or stock toggle also moves document rows, so every entry older than one would undo
    // against a table it was not recorded on (a delete's rows re-entering at stale slots split an
    // actor's run): the saved history starts after the newest such edit. Graph edits touch only the
    // graph section and leave no hole.
    // The cut names the newest such edit whenever it drops history a reopen could otherwise undo.
    const std::span<const std::string_view> kinds = persist::journalled_kinds();
    std::vector<persist::JournaledCommand> flat;
    std::string cut = history_cut_;
    for (const HistoryGroup& group : history_) {
        std::vector<persist::JournaledCommand> journalled;
        bool hole = false;
        for (const persist::JournaledCommand& entry : group.entries) {
            if (std::find(kinds.begin(), kinds.end(), entry.kind) != kinds.end()) journalled.push_back(entry);
            else if (entry.kind != kGraphEditKind && entry.kind != kFileEditKind) hole = true;
        }
        if (hole) {
            if (!flat.empty() || !cut.empty()) cut = group.label;
            flat.clear();
            continue;
        }
        if (journalled.size() == 1) flat.push_back(std::move(journalled.front()));
        else if (journalled.size() > 1) flat.push_back(persist::compound_entry(journalled, group.label));
    }
    return {std::move(flat), std::move(cut)};
}

std::size_t EditorSession::history_size() const noexcept {
    std::size_t n = 0;
    for (const HistoryGroup& group : history_) n += group.entries.size();
    return n;
}

Status EditorSession::new_project(std::string_view level_name, std::string_view parent_name) {
    close();
    Status status;
    if (level_name.empty()) {
        status.add({Severity::Blocking, "UI.NEW.NO_NAME",
                    "a level's identity is minted from its name, so a new project needs one", {}, {}});
        return status;
    }
    settings_.level_name = std::string(level_name);
    settings_.parent_level_name =
        parent_name.empty() ? std::optional<std::string>{} : std::optional<std::string>(parent_name);

    // ★ THE IDENTITY IS AUTHORED THROUGH THE COMMAND PATH (D-26), not assigned to the struct, so it
    //   is journalled and replays like every other edit.
    stack_->editor().set_level_name(level_name);
    doc_.identity.parent = parent_name.empty() ? IdentityFactory::null_token()
                                               : IdentityFactory::mint(parent_name);
    for (const Diagnostic& d : stack_->diagnostics()) status.add(d);

    refresh_hierarchy();
    open_ = status.ok();
    set_baseline(false);
    if (open_) publish_family();
    return status;
}

// A project saved before BalanceSettings had a layout carries that table as bytes, and the rules
// export reads it modelled. The layout round-trips the bytes exactly, so opening converts it, outside
// the history and without dirtying the project; the next save writes it modelled. A file whose bytes
// hold the level's hash stays carried: a modelled copy would not be re-keyed.
namespace {
void model_carried_balance_list(model::CarriedSet& carried, model::DocumentEditor& editor, const model::Document& doc,
                                const std::filesystem::path& corpus) {
    const auto file = std::find_if(carried.files.begin(), carried.files.end(),
                                   [](const model::CarriedFile& f) { return f.type_name == kBalanceListType; });
    if (file == carried.files.end() || !file->identity_offsets.empty() || !file->parent_offsets.empty()) return;
    const std::span<const codecs::CrEmitter> emitters = codecs::cr_emitters();
    const auto emitter = std::find_if(emitters.begin(), emitters.end(),
                                      [](const codecs::CrEmitter& e) { return e.type_name == kBalanceListType; });
    if (emitter == emitters.end()) return;
    Result<std::vector<model::CarriedBlob>> blobs = persist::resolve_carried(model::CarriedSet{{*file}}, corpus);
    if (!blobs.has_value() || blobs.value().size() != 1) return;
    if (importers::model_carried_table(editor, doc, *emitter, blobs.value().front().bytes)) carried.files.erase(file);
}

// A project saved before the import state left out table positions counts every object as edited once a model is
// imported, and its whole level draws everything. The level is read again for the state it was imported in.
void refresh_import_state(model::Document& doc, const model::CarriedSet& carried, const persist::ProjectSettings& settings,
                          const NameTable& names, const std::filesystem::path& corpus, const std::filesystem::path& files_root) {
    const auto taken = codecs::import_draw_fingerprint_map(doc);
    // A 0 is an object the previews of 0.3.0 could not match with the record and saved as edited.
    if (!codecs::import_fingerprint_map(doc) || (taken && std::ranges::none_of(*taken, [](const auto& entry) { return entry.second == 0; }))) return;
    const std::optional<bool> stock = is_stock_level_hash(names, static_cast<u64>(rad_hash(settings.level_name)));
    if (corpus.empty() || !stock) return;
    const std::string parent = settings.parent_level_name.value_or(std::string());
    model::Document     as_imported;
    model::CommandStack stack(as_imported);
    stack.editor().set_level_name(settings.level_name);
    as_imported.identity.parent = parent.empty() ? IdentityFactory::null_token() : IdentityFactory::mint(parent);
    importers::StockLevelSource src{corpus, settings.level_name, parent};
    src.files_root = files_root;
    src.carry_own_files = !*stock;
    src.game_levels = names.roster_levels();
    if (!importers::import_stock_level(as_imported, stack, src).has_value()) return;
    std::unordered_set<CsNameHash> carried_systems;
    for (const model::CarriedFile& file : carried.files) carried_systems.insert(codecs::system_of_type(file.type_name));
    codecs::take_import_draw_fingerprints(doc, std::move(as_imported), carried_systems);
}
}  // namespace

Status EditorSession::open_project(const std::filesystem::path& path) {
    return run_open([&] { return open_project_file(path, path); });
}

Status EditorSession::open_project_file(const std::filesystem::path& path, const std::filesystem::path& level_data_owner) {
    // Until close() below only what was read from the file is touched, so a refused file leaves the open map as it is.
    Status status;

    Result<persist::LoadedProject> loaded = persist::load(path);
    for (const Diagnostic& d : loaded.diagnostics()) status.add(d);
    if (!loaded.has_value() || !status.ok()) return status;

    // Read before the document is adopted: a list we cannot read fails the open rather than
    // leaving an empty list for the next save to write over the good one.
    Result<model::CarriedSet> carried = persist::read_carried(path);
    for (const Diagnostic& d : carried.diagnostics()) status.add(d);
    if (!carried.has_value() || !status.ok()) return status;
    Result<bool> quest_level = persist::resolve_level_data(carried.value(), level_data_owner);
    for (const Diagnostic& d : quest_level.diagnostics()) status.add(d);
    if (!quest_level.has_value()) return status;

    // A graph that cannot be read is left out of the open map and kept as its bytes, so a save writes it back
    // unchanged and nothing is lost.
    Result<std::vector<persist::ScriptGraphText>> graph_texts = persist::read_script_graphs(path);
    for (const Diagnostic& d : graph_texts.diagnostics()) status.add(d);
    if (!graph_texts.has_value() || !status.ok()) return status;
    auto graphs = std::make_shared<script::GraphStore>();
    const bool from_this_pc = is_earlier_project(path);
    std::vector<persist::ScriptGraphText> unreadable;
    for (const persist::ScriptGraphText& text : graph_texts.value()) {
        Result<script::AuthoredGraph> parsed = script::parse_graph(text.text);
        if (!parsed.has_value() || graphs->get(text.name)) {
            if (detail::g_mutant_open_refuses_unreadable_graph) {
                status.add({Severity::Blocking, "UI.OPEN.GRAPH_UNREADABLE", "The project's script graph '" + text.name + "' cannot be read.", {}, {}});
                return status;
            }
            unreadable.push_back(text);
            continue;
        }
        graphs->set(text.name, std::make_shared<const script::AuthoredGraph>(
                                   script::actor_refs_from_nodeids(std::move(parsed.value()), loaded.value().doc)));
        if (std::string id = script_id(text); !from_this_pc && !is_known_script(id)) graphs->mark_by_others(text.name, std::move(id));
    }
    if (!from_this_pc) mark_game_scripts_by_others(*graphs, loaded.value().doc);
    Result<std::vector<persist::MintedEvent>> minted = persist::read_minted_events(path);
    if (!minted.has_value()) {
        for (const Diagnostic& d : minted.diagnostics()) status.add(d);
        return status;
    }
    const Result<std::optional<u64>> host = persist::read_level_script_host(path);
    const Result<std::string>        cut = persist::read_history_cut(path);

    close();
    diags_.assign(status.diagnostics().begin(), status.diagnostics().end());
    report_.carried = std::move(carried.value());
    if (quest_level.value()) {
        quest_stage_ = persist::level_data_dir(level_data_owner);
        overlay_claim_.install(DataOverlay{corpus_, quest_stage_, static_cast<u64>(rad_hash(loaded.value().settings.level_name))});
    }
    project_events_ = script::EventRegistry{};
    for (const persist::MintedEvent& e : minted.value()) {
        if (project_events_.restore(e.name, e.hash)) continue;
        const Diagnostic d{Severity::Warning, "UI.OPEN.EVENT_UNREADABLE",
                           "The project's event '" + e.name + "' is left out: " + project_events_.last_refusal() + ".", {}, {}};
        diags_.push_back(d);
        status.add(d);
    }
    graphs_ = std::move(graphs);
    if (!unreadable.empty()) {
        std::string names;
        for (const persist::ScriptGraphText& text : unreadable) names += (names.empty() ? "'" : ", '") + text.name + "'";
        const Diagnostic d{Severity::Warning, "UI.OPEN.GRAPH_UNREADABLE",
                           "The map opened without the script graph " + names + ": this version of the editor cannot read it. "
                               "It stays in the project file unchanged, so saving loses nothing.",
                           unreadable.front().name, {}};
        diags_.push_back(d);
        status.add(d);
    }
    unreadable_graphs_ = std::move(unreadable);
    level_script_host_ = host.has_value() ? host.value() : std::nullopt;
    history_cut_ = cut.has_value() ? cut.value() : std::string();

    if (const std::size_t enabled = script::reenable_graph_rows(loaded.value().doc, *graphs_); enabled != 0) {
        const Diagnostic d{Severity::Warning, "UI.OPEN.GRAPH_ROWS_ENABLED",
                           std::to_string(enabled) + (enabled == 1 ? " script was" : " scripts were") + " saved switched off, so the game never "
                               "started them. They are on now. Save to keep the change.",
                           {}, {}};
        diags_.push_back(d);
        status.add(d);
    }
    codecs::derive_missing_imported_collision(loaded.value().doc);
    std::vector<ActorId> pieces;
    if (Result<std::size_t> rows = codecs::give_rowless_import_pieces_rows(loaded.value().doc, &pieces); !rows.has_value() || rows.value() != 0) {
        constexpr std::size_t kNamed = 3;
        std::string           names, all_names;
        for (std::size_t i = 0; i < pieces.size(); ++i) {
            const std::string name = (i == 0 ? "" : ", ") + shown_object_name(*model::find_actor(loaded.value().doc, pieces[i]));
            if (i < kNamed) names += name;
            all_names += name;
        }
        if (pieces.size() > kNamed) names += " and " + std::to_string(pieces.size() - kNamed) + " more";
        const std::size_t count = pieces.empty() && rows.has_value() ? rows.value() : pieces.size();
        const bool        one = count == 1;
        const std::string what = !pieces.empty() ? std::to_string(count) + (one ? " piece was" : " pieces were") + " repaired when the map opened: " + names + "."
                                                 : std::to_string(count) + (one ? " imported model was" : " imported models were") + " repaired when the map opened.";
        std::string message = rows.has_value() ? what + " Export and Finish lighting had left " + (one ? "it" : "them")
                                                     + " out, so finish the lighting and export the map again. Nothing moved or changed its look here. Save to keep the change."
                                               : "Pieces split off an imported model could not be repaired, so Export and Finish lighting leave them out: "
                                                     + rows.diagnostics().front().message;
        const Diagnostic d{Severity::Warning, "UI.OPEN.IMPORT_PIECE_ROWS", std::move(message), {}, {}};
        diags_.push_back(d);
        status.add(d);
        if (rows.has_value() && pieces.size() > kNamed) status.add({Severity::Info, "UI.OPEN.IMPORT_PIECE_NAMES", "All repaired pieces: " + all_names + ".", {}, {}});
    }
    if (Result<keys::MapScopedKey> key = keys::map_scoped(loaded.value().settings.level_name, "upgrade/mat/default"); key.has_value()) {
        const auto name = static_cast<ResourceNameHash>(static_cast<u64>(key.value().hash));
        if (const std::size_t upgraded = importers::give_bare_submeshes_the_default_material(loaded.value().doc, name)) {
            const Diagnostic d{Severity::Warning, "UI.OPEN.DEFAULT_MATERIAL",
                               std::to_string(upgraded) + " imported model part(s) in this project had no material, which the "
                                   "game cannot load. They now use a plain white default material; change it in the "
                                   "Details if they should look different, and save to keep the change.",
                               {}, {}};
            diags_.push_back(d);
            status.add(d);
        }
    }
    if (const importers::LightmapUvUpgrade lightmap = importers::give_imported_meshes_lightmap_uv(loaded.value().doc);
        lightmap.upgraded + lightmap.unlit != 0) {
        std::string message;
        if (lightmap.upgraded != 0) {
            message = std::to_string(lightmap.upgraded) + " imported model part(s) in this project had no lightmap UVs, so baked "
                      "lighting could not reach them. They were unwrapped now: the shape is unchanged, and vertices were "
                      "split along the new UV seams. Save to keep the change.";
        }
        if (lightmap.unlit != 0) {
            message += std::string(message.empty() ? "" : " ") + std::to_string(lightmap.unlit)
                       + " imported model part(s) could not be unwrapped for lightmaps; the bake lights them through a projected chart, which is approximate.";
        }
        const Diagnostic d{Severity::Warning, "UI.OPEN.LIGHTMAP_UV", std::move(message), {}, {}};
        diags_.push_back(d);
        status.add(d);
    }
    if (const importers::LightmapPageUpgrade page = importers::point_imported_models_at_the_level_page(loaded.value().doc);
        page.relit + page.unlit != 0) {
        std::string message = std::to_string(page.relit + page.unlit) + " imported model(s) in this project read a lightmap page "
                              "that holds no baked lighting on this level, so they rendered black and the level could not be baked.";
        if (page.relit != 0) {
            message += " " + std::to_string(page.relit) + " now read the page of the prop they borrow lighting from.";
        }
        if (page.unlit != 0) message += " " + std::to_string(page.unlit) + " have no baked lighting and now read no page.";
        message += " Save to keep the change.";
        const Diagnostic d{Severity::Warning, "UI.OPEN.LIGHTMAP_PAGE", std::move(message), {}, {}};
        diags_.push_back(d);
        status.add(d);
    }
    if (const std::size_t fixed = start_added_lights_at_the_lamp(loaded.value().doc); fixed != 0) {
        const Diagnostic d{Severity::Warning, "UI.OPEN.ADDED_LIGHT_WINDOW",
                           "Fixed " + std::to_string(fixed) + " added light(s) that started beyond their reach: an older "
                               "editor started their light past their range, so they lit nothing. They now light from the "
                               "lamp out; the game's own lights are unchanged. Save to keep the change.",
                           {}, {}};
        diags_.push_back(d);
        status.add(d);
    }
    if (const std::size_t renamed = model::physics::name_bodies_as_scripts_address(loaded.value().doc); renamed != 0) {
        const Diagnostic d{Severity::Warning, "UI.OPEN.BODY_NAME",
                           "Renamed the physics body of " + std::to_string(renamed) + " object(s) to ncaPhysics: an older editor "
                               "named it after its object, so a script's Enable Collision missed it and a door's collision stayed "
                               "where the door started. Its collision now follows it. Save to keep the change.",
                           {}, {}};
        diags_.push_back(d);
        status.add(d);
    }
    doc_ = std::move(loaded.value().doc);
    settings_ = std::move(loaded.value().settings);
    stack_.emplace(doc_);

    // ★ THE HISTORY IS REBOUND, NOT REPLAYED. The document already IS the post-edit state - it came
    //   from the snapshot - so the rebound commands are pushed ALREADY-APPLIED. That is what keeps
    //   opening a project O(document) rather than O(every edit ever made), and applying them again
    //   would double every edit. Each saved entry is one whole group (saved_history), so it is
    //   pushed sealed: two moves of one actor saved as two steps reopen as two steps.
    //
    // ★★ THIS USED TO FILL `history_` AND NOTHING ELSE, while the comment above it said it filled
    //    the undo stack. It did not: `stack_` never received a command, `undo_depth()` was 0 after
    //    every reopen, and Ctrl+Z on a reopened project did nothing at all. The status line said
    //    "undo 0, journal 1" in the shipped build and nobody read it as the contradiction it was.
    //    A save/reopen that advertises "history survives" and then cannot undo is a broken promise
    //    in the core loop, not a missing nicety.
    // The open sequence is persist::bind_history (PERF_TABLES §3.7): the balance-list repair runs first, through
    // the editor and outside the history; section 9 cuts history whose tables changed since the save; an entry
    // that does not rebind drops with every older one, so undo never crosses a gap.
    const auto open_repairs = [&](model::DocumentEditor& editor) {
        if (model_carried_balance_list_on_open) model_carried_balance_list(report_.carried, editor, doc_, corpus_);
    };
    Result<std::vector<persist::BoundEntry>> rebound = persist::bind_history(loaded.value(), doc_, *stack_, open_repairs);
    for (const Diagnostic& d : rebound.diagnostics()) diags_.push_back(d);
    if (rebound.has_value()) {
        for (persist::BoundEntry& bound : rebound.value()) {
            history_.push_back(HistoryGroup{{std::move(bound.entry)}, std::move(bound.label)});
            stack_->seal();
            stack_->push_applied(std::move(bound.command));
        }
    }

    // After the history is bound: it is cut where a table changed since the save, and this changes one.
    refresh_import_state(doc_, report_.carried, settings_, *names_, corpus_, quest_stage_);

    project_ = path;
    stats_ = SessionStats{};
    stats_.actors = doc_.actors.size();
    stats_.resources = doc_.resources.size();
    const CsNameHash extras = codecs::actor_extras_system();
    for (const model::Actor& actor : doc_.actors) {
        stats_.components += actor.components.size();
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system == extras) continue;
            ++stats_.archive_components;
            const u32 pooled = pooled_count(comp);
            stats_.engine_instances += pooled;
            if (pooled != 1) ++stats_.pooled_rows;
        }
        switch (actor_label_of(actor, *names_).source) {
            case LabelSource::Authored:
            case LabelSource::Minted:
            case LabelSource::Nodeid:     ++stats_.label_from_nodeid; break;
            case LabelSource::NameSymbol: ++stats_.label_from_name_symbol; break;
            case LabelSource::Prefab:     ++stats_.label_from_prefab; break;
            case LabelSource::Hash:       ++stats_.label_from_hash; break;
        }
    }
    stats_.named_actors = stats_.label_from_nodeid + stats_.label_from_name_symbol
                          + stats_.label_from_prefab;

    rule_edits_ = read_rule_edits(path);
    file_edits_ = read_file_edits(sidecar_path(path, ".files"));
    ++file_edits_revision_;
    custom_sounds_ = read_custom_sounds(path);
    custom_sounds_.project_dir = level_data_owner.parent_path();
    {
        std::ifstream     mode_in(sidecar_path(path, ".mode"), std::ios::binary);
        const std::string mode_text((std::istreambuf_iterator<char>(mode_in)), std::istreambuf_iterator<char>());
        Result<model::mode::ModeSpec> stored_mode =
            mode_text.empty() ? Result<model::mode::ModeSpec>() : model::mode::load_mode(mode_text);
        mode_load_error_.clear();
        if (!mode_text.empty() && !stored_mode.has_value()) {
            mode_load_error_ = stored_mode.diagnostics().empty() ? std::string("it is not a mode file") : stored_mode.diagnostics().front().message;
        }
        if (stored_mode.has_value()) diags_.insert(diags_.end(), stored_mode.diagnostics().begin(), stored_mode.diagnostics().end());
        mode_spec_ = stored_mode.has_value() ? std::move(stored_mode.value()) : model::mode::mode_from_preset(rules_preset(), gametype(), rule_edits_);
    }
    // The lighting record is a section of the project file. A project saved by the branch before it was
    // kept there has it beside the file as <project>.lighting, which is read (and never removed) instead.
    std::optional<std::string> record;
    if (Result<std::optional<std::string>> section = persist::read_derived_lighting(path); section.has_value()) record = section.value();
    if (!record)
        if (std::ifstream file{lighting_path(path), std::ios::binary})
            record = std::string{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (record) {
        std::string_view rest = *record;
        if (rest.starts_with("source=")) {
            const std::size_t end = rest.find('\n');
            std::string_view source = rest.substr(7, end == std::string_view::npos ? std::string_view::npos : end - 7);
            if (!source.empty() && source.back() == '\r') source.remove_suffix(1);
            if (names_a_source(source)) lighting_source_ = source;
            rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        }
        if (rest.starts_with("bake_quality=")) {
            const std::size_t end = rest.find('\n');
            std::string_view line = rest.substr(13, end == std::string_view::npos ? std::string_view::npos : end - 13);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (Result<bakes::FinalQualitySetting> quality = bakes::parse_final_quality(line); quality.ok()) bake_quality_ = quality.value();
            else {
                diags_.push_back(quality.diagnostics().front());
                status.add(quality.diagnostics().front());
            }
            rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        }
        std::size_t tag_end = 0;
        while (tag_end < rest.size() && (rest.substr(tag_end).starts_with("light_tag=") || rest.substr(tag_end).starts_with("light_reject="))) {
            const std::size_t eol = rest.find('\n', tag_end);
            tag_end = eol == std::string_view::npos ? rest.size() : eol + 1;
        }
        if (tag_end > 0) {
            if (Result<DerivedLightTags> tags = parse_derived_light_tags(rest.substr(0, tag_end)); tags.ok()) light_tags_ = std::move(tags.value());
            else {
                diags_.push_back(tags.diagnostics().front());
                status.add(tags.diagnostics().front());
            }
            rest = rest.substr(tag_end);
        }
        if (rest.find_first_not_of("\r\n") != std::string_view::npos) {
            Result<DerivedLighting> lighting = parse_lighting_sidecar(rest);
            if (lighting.ok()) lighting_ = std::move(lighting.value());
            else {
                const Diagnostic d{Severity::Warning, "UI.OPEN.LIGHTING",
                                   "The project's derived lighting does not read (" +
                                       (lighting.diagnostics().empty() ? std::string("no reason") : lighting.diagnostics().front().message) +
                                       "), so it is fitted again.",
                                   {}, {}};
                diags_.push_back(d);
                status.add(d);
            }
        }
    }
    if (!persist::level_facts_saved(path)) migrate_sidecars(path);
    note_derived_map_name();
    const u64 saved_revision = lighting_revision_;
    resolve_lighting();
    refresh_hierarchy();
    open_ = true;
    set_baseline(true);
    publish_family();
    // A cached row that replaced a missing or stale one is not in the file yet.
    saved_lighting_revision_ = saved_revision;
    return status;
}

void EditorSession::start_history_here() {
    stack_.emplace(doc_);
    history_.clear();
    undone_.clear();
    set_baseline(false);
}

Status EditorSession::remove_stock_world() { return codecs::remove_stock_world(doc_); }
Status EditorSession::record_chart_density(codecs::ChartDensity d) { return codecs::record_chart_density(doc_, d); }

// A project saved before LS0 keeps its level settings beside it (<project>.level, the .rules preset line,
// .limits) and its law in the lighting record. They fold into the Document once, at history start: not an
// undo step and not unsaved work. The files are left where they are.
void EditorSession::migrate_sidecars(const std::filesystem::path& project) {
    model::LevelFacts facts = doc_.level;
    const std::string preset = read_sidecar(rules_path(project));
    if (const std::optional<model::StoredMode> mode = persist::level_mode_of(preset)) {
        facts.mode = *mode;
    } else {
        diags_.push_back({Severity::Warning, "UI.OPEN.RULES_PRESET",
                          "The project's game mode '" + preset + "' is not one this build knows, so the mode is inferred from the level's content.",
                          {}, {}});
    }
    facts.engine_limits = to_limit_request(read_limits(project));
    if (lighting_) facts.law = bakes::serialise(lighting_->assignment);
    model::DocumentEditor& editor = stack_->editor();
    editor.set_level_facts(std::move(facts));
    if (std::string name = read_map_name(project); is_plain_file_name(name)) editor.set_export_name(std::move(name));
}

bool EditorSession::is_stock_name(std::string_view name) const {
    const u64 hash = static_cast<u64>(rad_hash(name));
    return names().knows(hash) || dist::stock_level_name(hash).has_value();
}

bool EditorSession::derives_map_name() const {
    return doc_.export_name.empty() && !project_.empty() && is_stock_name(settings_.level_name);
}

std::string EditorSession::export_map_name() const { return export_map_name_at(project_); }

std::string EditorSession::export_map_name_at(const std::filesystem::path& project) const {
    if (!doc_.export_name.empty()) return doc_.export_name;
    if (project.empty() || !is_stock_name(settings_.level_name)) return settings_.level_name;
    const std::u8string stem = project.stem().u8string();
    return dist::derived_map_name(std::string(stem.begin(), stem.end()), settings_.level_name,
                                  [this](std::string_view name) { return is_stock_name(name); });
}

// A project saved with no map name on a stock level exports under a derived name; the open says which.
void EditorSession::note_derived_map_name() {
    if (!derives_map_name()) return;
    const std::string name = export_map_name();
    diags_.push_back({Severity::Info, "UI.OPEN.MAP_NAME",
                      "This project has no map name of its own, so it exports as " + name + ", not over the game's " +
                          settings_.level_name + "; set one in Map settings > General.",
                      name, {}});
}

void EditorSession::follow_parent(std::span<const persist::JournaledCommand> entries, bool undone) {
    if (std::optional<std::optional<std::string>> parent = persist::parent_level_after(entries, undone)) {
        settings_.parent_level_name = std::move(*parent);
        publish_family();
    }
}

void EditorSession::publish_family() {
    const u64 self = static_cast<u64>(rad_hash(settings_.level_name));
    dist::set_project_families({});
    // The roster row answers while the project keeps the level's own parent, so a stock sub-level keeps its
    // host for Play; a custom level, or a template map moved to another parent, is known by its project.
    // A hosted custom level names its stock host in the project.
    if (settings_.parent_level_name) {
        const u64                 parent = static_cast<u64>(rad_hash(*settings_.parent_level_name));
        Result<dist::LevelFamily> roster = dist::level_family(self);
        const bool same_parent = roster.has_value() && !roster.value().parent_chain.empty() && roster.value().parent_chain.front() == parent;
        if (!same_parent || settings_.host_level_name) {
            const std::optional<u64> host = settings_.host_level_name ? std::optional(static_cast<u64>(rad_hash(*settings_.host_level_name)))
                                            : roster.has_value()      ? roster.value().host
                                                                      : std::nullopt;
            dist::set_project_families(std::vector<dist::ProjectLevelFamily>{{self, parent, host}});
        }
    }
    layers_.clear();
    layer_request_ = LayerRequest{self, ++layer_generation_};
}

void EditorSession::adopt_layers(const LayerRequest& request, std::vector<LevelLayer> layers) {
    const bool current = layer_mutant("adopt-by-level") ? layer_request_ && layer_request_->level == request.level
                                                        : layer_request_ == request;
    if (!open_ || !current) return;
    layer_request_.reset();
    layers_ = std::move(layers);
}

std::vector<u64> EditorSession::loaded_children() const {
    if (!open_) return {};
    const Result<std::string> shipped = hosted_play_name(settings_, export_map_name());
    const u64                 self = static_cast<u64>(rad_hash(settings_.level_name));
    const Result<dist::LevelFamily> family = dist::level_family(self);
    if (!shipped.has_value() || !family.has_value()) return {};
    if (static_cast<u64>(rad_hash(shipped.value())) == self) return family.value().children;
    if (layer_mutant("unnamed-children")) return {};
    const std::vector<std::pair<std::string, std::string>> renames = shipped_level_renames(doc_, settings_.level_name, shipped.value());
    std::vector<u64> shipped_children;
    for (u64 child : stock_sublevels(self)) {
        if (std::ranges::any_of(renames | std::views::drop(1), [child](const auto& r) { return static_cast<u64>(rad_hash(r.first)) == child; })) {
            shipped_children.push_back(child);
        }
    }
    return shipped_children;
}

bool EditorSession::set_layer_visible(std::size_t index, bool visible) {
    if (index >= layers_.size()) return false;
    layers_[index].visible = visible;
    return true;
}

bool EditorSession::set_layer_in_bake(std::size_t index, bool in_bake) {
    if (index >= layers_.size()) return false;
    layers_[index].in_bake = in_bake;
    return true;
}

persist::LevelSettings EditorSession::level_settings() const {
    return {doc_.export_name, settings_.parent_level_name.value_or(std::string()), doc_.level};
}

bool EditorSession::set_level_settings(const persist::LevelSettings& next, std::string label) {
    const persist::LevelSettings now = level_settings();
    if (next.map_name == now.map_name && next.parent_level == now.parent_level && same_facts(next.facts, now.facts)) return true;
    return apply(persist::author_set_level_settings(next, now, std::move(label)));
}

void EditorSession::set_map_name(std::string name) {
    persist::LevelSettings next = level_settings();
    next.map_name = std::move(name);
    set_level_settings(next, "Map name");
}

std::string EditorSession::commit_map_name(bool& defaulted) {
    defaulted = false;
    if (!doc_.export_name.empty()) return doc_.export_name;
    const std::u8string stem = project_.stem().u8string();
    const std::string   level = settings_.level_name.empty() ? std::string("my_map") : settings_.level_name;
    std::string name = dist::derived_map_name(std::string(stem.begin(), stem.end()), level,
                                              [this](std::string_view n) { return is_stock_name(n); });
    set_map_name(name);
    defaulted = doc_.export_name == name;
    return name;
}

void EditorSession::set_rules_preset(std::string key) {
    const std::optional<model::StoredMode> mode = persist::level_mode_of(key);
    if (!mode) {
        diags_.push_back({Severity::Warning, "UI.RULES.UNKNOWN_PRESET", "'" + key + "' is not a game mode (arena, combat or social).", key, {}});
        return;
    }
    persist::LevelSettings next = level_settings();
    if (next.facts.mode != *mode) next.facts.gametype.clear();
    next.facts.mode = *mode;
    set_level_settings(next, "Game mode");
}

void EditorSession::set_gametype(std::string gametype) {
    if (!gametype.empty() && !kfclvl::is_valid_gametype(gametype)) {
        diags_.push_back({Severity::Warning, "UI.RULES.BAD_GAMETYPE",
                          "'" + gametype + "' cannot be a gametype: use letters, digits, _ and . (at most 63).", gametype, {}});
        return;
    }
    persist::LevelSettings next = level_settings();
    next.facts.gametype = std::move(gametype);
    set_level_settings(next, "Gametype");
}

void EditorSession::set_engine_limits(kfclvl::EngineLimits limits) {
    persist::LevelSettings next = level_settings();
    next.facts.engine_limits = to_limit_request(limits);
    set_level_settings(next, "Engine limits");
}

void EditorSession::set_environment_light(model::SkySettings sky) {
    persist::LevelSettings next = level_settings();
    next.facts.sky = sky;
    set_level_settings(next, "Environment light");
}

model::SkySettings EditorSession::law_environment_light() const {
    const Result<bakes::LightAssignment> law = global_light_law();
    if (!law.ok()) return {};
    const f32 scale = bakes::sky_scale(law.value().sky_law, bakes::sky_inputs(doc_));
    const bakes::Rgb rgb{law.value().ambient_radiance.r * scale, law.value().ambient_radiance.g * scale,
                         law.value().ambient_radiance.b * scale};
    const f32 intensity = std::max({rgb.r, rgb.g, rgb.b});
    if (!(intensity > 0.f)) return {};
    return {{rgb.r / intensity, rgb.g / intensity, rgb.b / intensity}, intensity};
}

void EditorSession::set_parent_level(std::string_view name) {
    persist::LevelSettings next = level_settings();
    next.parent_level = std::string(name);
    set_level_settings(next, "Parent level");
}

void EditorSession::set_host(std::string host, std::string replaces, std::string copy_suffix) {
    const persist::ProjectSettings before = settings_;
    settings_.host_copy_suffix = host.empty() || copy_suffix.empty() ? std::nullopt : std::optional(std::move(copy_suffix));
    settings_.host_level_name = host.empty() ? std::nullopt : std::optional(std::move(host));
    settings_.replaces_sublevel = replaces.empty() ? std::nullopt : std::optional(std::move(replaces));
    if (settings_.host_level_name != before.host_level_name || settings_.replaces_sublevel != before.replaces_sublevel
        || settings_.host_copy_suffix != before.host_copy_suffix) {
        ++project_revision_;
    }
    if (open_) publish_family();
}

void EditorSession::set_play_launch_args(std::optional<std::string> args) {
    if (settings_.play_launch_args == args) return;
    settings_.play_launch_args = std::move(args);
    ++project_revision_;
}

void EditorSession::set_export_targets(persist::ExportTargets targets) {
    std::optional<persist::ExportTargets> next;
    if (targets != persist::ExportTargets{}) next = targets;
    if (settings_.export_targets == next) return;
    settings_.export_targets = next;
    ++project_revision_;
}

void EditorSession::set_quest_export(persist::QuestExportSettings quest) {
    if (quest.headset_level && quest.headset_level->empty()) quest.headset_level.reset();
    std::optional<persist::QuestExportSettings> next;
    if (quest != persist::QuestExportSettings{}) next = std::move(quest);
    if (settings_.quest_export == next) return;
    settings_.quest_export = std::move(next);
    ++project_revision_;
}

Status EditorSession::change_host(std::string host, std::string replaces) {
    if (host.empty()) {
        set_host({}, {});
        return {};
    }
    persist::ProjectSettings next = settings_;
    next.host_level_name = host;
    next.replaces_sublevel = replaces.empty() ? std::nullopt : std::optional(replaces);
    if (Result<std::string> checked = hosted_play_name(next, settings_.level_name); !checked.has_value()) {
        return Status(std::vector<Diagnostic>(checked.diagnostics().begin(), checked.diagnostics().end()));
    }
    const std::optional<std::string> parent = hosted_parent(replaces);
    if (!parent) {
        return Status({{Severity::Blocking, "LEVEL.HOST_PARENT",
                        "The roster records no parent level for " + replaces + ", so the map cannot take its place inside " + host + ". Pick another level for it to replace.",
                        replaces, {}}});
    }
    set_host(std::move(host), std::move(replaces), settings_.host_copy_suffix.value_or(std::string{}));
    if (settings_.parent_level_name != parent) set_parent_level(*parent);
    return {};
}

std::vector<persist::MintedEvent> EditorSession::minted_events() const {
    std::vector<persist::MintedEvent> out;
    for (const script::EventRef& e : project_events_.all()) {
        if (e.map_scoped) out.push_back({e.name, e.hash});
    }
    return out;
}

bool write_mode_sidecar(const std::filesystem::path& project, const model::mode::ModeSpec& mode) {
    foundation::AtomicTextFile file(sidecar_path(project, ".mode"));
    model::mode::write_mode(file.out(), mode);
    file.out() << '\n';
    return file.commit().ok();
}
bool write_rules_sidecar(const std::filesystem::path& project, const model::rules::Edits& edits) { return write_rules(project, {}, edits); }
std::filesystem::path session_sidecar_path(const std::filesystem::path& project, const char* suffix) { return sidecar_path(project, suffix); }

model::mode::ModeSpec EditorSession::mode_to_save(model::mode::ModeSpec spec) const {
    spec.rules = rule_edits_;
    if (!rules_preset().empty()) spec.family = rules_preset();
    return spec;
}

SessionSidecars EditorSession::save_sidecars() const {
    SessionSidecars out;
    if (mode_load_error_.empty()) out.mode = mode_to_save(mode_spec_);
    else {
        out.mode_kept_why = mode_load_error_;
        out.mode_kept_from = sidecar_path(project_, ".mode");
    }
    out.rule_edits = rule_edits_;
    out.file_edits = file_edits_;
    out.custom_sounds = custom_sounds_;
    return out;
}

std::vector<persist::JournaledCommand> EditorSession::saved_journal() const { return saved_history().entries; }

Status EditorSession::save_copy(const model::Document& doc, std::span<const persist::JournaledCommand> kept, const std::string& history_cut,
                                std::vector<persist::ScriptGraphText> texts, const std::filesystem::path& path) const {
    if (!quest_stage_.empty()) {
        const std::vector<u64>         stand_ins = quest::pending_stage_textures(quest_stage_);
        Result<persist::LevelDataCopy> copy = persist::copy_level_data(quest_stage_, path);
        if (!copy.has_value()) return Status(std::vector<Diagnostic>(copy.diagnostics().begin(), copy.diagnostics().end()));
        if (!stand_ins.empty() && !quest::write_pending_stage_textures(persist::level_data_dir(path), stand_ins)) {
            return Status(std::vector{Diagnostic{Severity::Blocking, "QUEST.STAGE.WRITE",
                                                 "The list of Quest textures still to compress could not be saved with the project.",
                                                 echo::path_utf8(path), {}}});
        }
    }
    const SavedHistory                     saved = saved_history();
    const std::vector<persist::JournaledCommand> entries(kept.begin(), kept.end());
    const model::CarriedSet                carried = persist::portable_locators(report_.carried, quest_stage_);
    note_own_scripts(*graphs_, std::span(texts).first(std::min(texts.size(), graphs_->names().size())));
    note_own_game_scripts(*graphs_, doc);
    return persist::save(doc, settings_, entries, carried, texts, path, level_script_host_,
                         [this](std::ostream& out) { write_lighting_record(out); }, history_cut.empty() ? saved.cut : history_cut,
                         minted_events());
}

Status EditorSession::save_project(const std::filesystem::path& path) {
    if (Status room = make_room_for_autosave(path); !room.ok()) return room;
    StagedSave staged(path);
    StagedMap  map;
    Status     status = stage_save(staged, path, map);
    if (!status.ok()) return status;
    const Status placed = staged.commit();
    for (const Diagnostic& d : placed.diagnostics()) status.add(d);
    if (!status.ok()) return status;
    saved_as(path, std::move(map));
    remove_autosave(path);
    return status;
}

Status EditorSession::stage_save(StagedSave& staged, const std::filesystem::path& path, StagedMap& map) {
    const SavedHistory saved = saved_history();
    std::error_code    ec;
    level_data_copy_ = {};
    if (!quest_stage_.empty() && !mutant_skip_level_data && !std::filesystem::equivalent(quest_stage_, persist::level_data_dir(path), ec)) {
        // Read before the mirror: the list only shrinks, so it names every stand-in the mirror may copy.
        const std::vector<u64>         stand_ins = quest::pending_stage_textures(quest_stage_);
        Result<persist::LevelDataCopy> copy = persist::copy_level_data(quest_stage_, staged.base());
        if (!copy.has_value()) {
            Status refused;
            for (const Diagnostic& d : copy.diagnostics()) refused.add(d);
            return refused;
        }
        if (!stand_ins.empty() && !quest::write_pending_stage_textures(persist::level_data_dir(staged.base()), stand_ins)) {
            return Status(std::vector{Diagnostic{Severity::Blocking, "QUEST.STAGE.WRITE",
                                                 "The list of Quest textures still to compress could not be saved with the project.",
                                                 echo::path_utf8(path), {}}});
        }
        level_data_copy_ = copy.value();
    }
    map.carried = persist::portable_locators(report_.carried, quest_stage_);
    Status status = persist::save(doc_, settings_, saved.entries, map.carried, graph_texts(), staged.base(), level_script_host_,
                                  [this](std::ostream& out) { write_lighting_record(out); }, saved.cut, minted_events());
    if (!status.ok()) return status;
    map.sounds = copy_custom_wavs(path, status);
    if (!status.ok()) return status;
    SessionSidecars sidecars = save_sidecars();
    sidecars.custom_sounds = map.sounds;
    const Status written = write_project_sidecars(staged.base(), &sidecars, nullptr, nullptr);
    const Status parts = parts_not_saved(written);
    for (const Diagnostic& d : parts.diagnostics()) status.add(d);
    for (const char* part : {".rules", ".files", ".sounds"}) staged.owns(part);
    if (sidecars.mode) staged.owns(".mode");   // else the file that did not load stays
    const Status info = path == project_ ? Status{} : carry_publish_info(project_, staged.base());
    for (const Diagnostic& d : info.diagnostics()) status.add(d);
    return status;
}

void EditorSession::saved_as(const std::filesystem::path& path, StagedMap map) {
    if (!quest_stage_.empty()) {
        // From here the open level reads the project's copy, so the stage may go.
        if (persist::resolve_level_data(map.carried, path).has_value()) report_.carried = std::move(map.carried);
        quest_stage_ = persist::level_data_dir(path);
        if (std::optional<DataOverlay> overlay = overlay_claim_.installed()) {
            overlay->files_root = quest_stage_;
            overlay_claim_.install(std::move(*overlay));
        }
    }
    custom_sounds_ = std::move(map.sounds);
    note_own_scripts(*graphs_, live_graph_texts());
    note_own_game_scripts(*graphs_, doc_);
    project_ = path;
    set_baseline(true);
}

Status EditorSession::autosave(const std::filesystem::path& untitled, bool even_if_clean) {
    std::optional<AutosaveSnapshot> snapshot = autosave_snapshot(untitled, even_if_clean);
    if (!snapshot) return {};
    if (Status room = make_room_for_autosave(snapshot->beside); !room.ok()) return room;
    StagedSave staged(persist::autosave_path_for(snapshot->beside));
    Status     status = write_autosave_snapshot(*snapshot, staged.base());
    if (!status.ok()) return status;
    const Status written = write_project_sidecars(staged.base(), snapshot->parts.get(), nullptr, nullptr);
    const Status parts = parts_not_saved(written);
    for (const Diagnostic& d : parts.diagnostics()) status.add(d);
    for (const char* part : {".mode", ".rules", ".files", ".sounds"}) staged.owns(part);
    if (!status.ok()) return status;
    const Status placed = staged.commit();
    for (const Diagnostic& d : placed.diagnostics()) status.add(d);
    note_own_autosave(persist::autosave_path_for(snapshot->beside));
    if (placed.ok()) autosave_written(*snapshot);
    return status;
}

// The set names its WAVs relative to the project, so a Save As to another folder copies them along.
CustomSoundSet EditorSession::copy_custom_wavs(const std::filesystem::path& project, Status& status) const {
    namespace fs = std::filesystem;
    CustomSoundSet  set = custom_sounds_;
    const fs::path dir = project.parent_path();
    std::error_code ec;
    const bool same_dir = fs::equivalent(dir, custom_sounds_.project_dir, ec) || (ec && dir == custom_sounds_.project_dir);
    if (!same_dir && !custom_sounds_.project_dir.empty()) {
        std::string failed;
        for (CustomSound& s : set.sounds) {
            const Result<std::vector<u8>> wav = fs_bytes::read_all_bytes(custom_sounds_.wav_path(s));
            if (!wav.has_value()) {
                failed += (failed.empty() ? "" : ", ") + s.name;
                continue;
            }
            // Another map's sound of that name stays as it is.
            const fs::path file = free_file_for(dir / path_from_utf8(s.file), wav.value());
            if (!fs::exists(file, ec) && !fs_bytes::write_all_bytes(file, wav.value()).ok()) {
                fs::remove(file, ec);
                status.add({Severity::Blocking, "UI.SAVE.SOUND_WRITE",
                            "The map is not saved: its sound " + s.name + " could not be written to the new place. The drive may be full.", echo::path_utf8(file), {}});
                return set;
            }
            s.file = generic_path_utf8(file.lexically_relative(dir));
        }
        if (!failed.empty()) {
            status.add({Severity::Warning, "UI.SAVE.SOUND_FILES",
                        "The project saved, but these imported sounds' WAV files could not be copied beside it, so they cannot export: " + failed + ".",
                        {}, {}});
        }
    }
    set.project_dir = dir;
    return set;
}

std::optional<EditorSession::AutosaveSnapshot> EditorSession::autosave_snapshot(const std::filesystem::path& untitled,
                                                                                bool even_if_clean) const {
    const std::filesystem::path& beside = project_.empty() ? untitled : project_;
    if (!open_ || (!dirty() && !even_if_clean) || beside.empty()) return std::nullopt;
    SavedHistory saved = saved_history();
    AutosaveSnapshot snapshot{beside, doc_, settings_, std::move(saved.entries), std::move(saved.cut), report_.carried, graph_texts(),
                              level_script_host_, LightingRecord{lighting_source_, bake_quality_, light_tags_, lighting_},
                              minted_events(), std::make_shared<const SessionSidecars>(save_sidecars()), {}, false, false};
    note_own_scripts(*graphs_, live_graph_texts());
    note_own_game_scripts(*graphs_, doc_);
    if (!quest_stage_.empty() && !mutant_autosave_stage) {
        // The stage is fixed while the level is open, so it is mirrored once per stage and destination.
        snapshot.quest_stage = quest_stage_;
        snapshot.copy_stage  = autosaved_stage_ != quest_stage_ || autosaved_level_data_ != persist::level_data_dir(beside);
    }
    return snapshot;
}

Status EditorSession::write_autosave_snapshot(AutosaveSnapshot& snap, const std::filesystem::path& file) {
    std::string copy_failed;
    if (!snap.quest_stage.empty()) {
        if (snap.copy_stage) {
            Result<persist::LevelDataCopy> copy = persist::copy_level_data(snap.quest_stage, snap.beside);
            if (copy.has_value()) {
                snap.stage_copied = true;
                const std::vector<u64> stand_ins = quest::pending_stage_textures(snap.quest_stage);
                if (!stand_ins.empty()) (void)quest::write_pending_stage_textures(persist::level_data_dir(snap.beside), stand_ins);
            }
            else copy_failed = copy.diagnostics().empty() ? std::string("unknown error") : copy.diagnostics().front().message;
        }
        if (copy_failed.empty()) snap.carried = persist::portable_locators(snap.carried, snap.quest_stage);
    }
    Status status = persist::save(snap.doc, snap.settings, snap.history, snap.carried, snap.graphs, mutant_autosave_over_project ? snap.beside : file,
                                  snap.level_script_host, snap.lighting, snap.history_cut, snap.minted_events);
    if (status.ok() && !copy_failed.empty()) {
        status.add({Severity::Warning, "UI.AUTOSAVE.LEVEL_DATA",
                    "The autosave was written, but the level's converted Quest files could not be copied beside it, so "
                    "recovering it needs the stage folder: " + copy_failed,
                    {}, {}});
    }
    return status;
}

void EditorSession::autosave_written(const AutosaveSnapshot& snap) {
    if (!snap.stage_copied) return;
    autosaved_stage_      = snap.quest_stage;
    autosaved_level_data_ = persist::level_data_dir(snap.beside);
}

Status EditorSession::recover(const std::filesystem::path& autosave, const std::filesystem::path& project) {
    const std::filesystem::path owner = project.empty() ? std::filesystem::path(autosave).replace_extension() : project;
    Status status = run_open([&] { return open_project_file(autosave, owner); });
    if (!status.ok()) return status;
    project_ = project;
    baseline_depth_   = kNoBaseline;
    baseline_on_disk_ = false;
    return status;
}

void EditorSession::refresh_hierarchy() {
    perf::PhaseScope phase(perf::Phase::refresh_hierarchy);
    ++perf::counters().hierarchy_rebuilds;
    const auto started = std::chrono::steady_clock::now();
    hierarchy_.rebuild(doc_);
    stats_.index_ms = ms_since(started);
}

HierarchyModel::Update EditorSession::refresh_hierarchy(std::span<const model::SceneDelta> deltas) {
    perf::PhaseScope phase(perf::Phase::refresh_hierarchy);
    const auto started = std::chrono::steady_clock::now();
    const HierarchyModel::Update update = hierarchy_.apply(deltas, doc_);
    if (update == HierarchyModel::Update::Rebuilt) ++perf::counters().hierarchy_rebuilds;
    if (update != HierarchyModel::Update::Unchanged) stats_.index_ms = ms_since(started);
    return update;
}

}  // namespace echo::ui
