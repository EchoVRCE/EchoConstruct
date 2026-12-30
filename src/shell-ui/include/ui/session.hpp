#pragma once

// The editor session: one open project. It owns the Document, the command stack that is the only
// way to write to it, the import report that gives every number its denominator, and the name table
// that turns hashes into words.
//
// It is TOOLKIT-FREE on purpose. Everything a window needs to draw the editor is a query against
// this object, so the Win32 host and the ImGui/D3D12 shell F0-Stack owns are two presentations of
// one state rather than two editors.
//
// ★ WHERE THE LEVEL NAME LIVES. `persist::ProjectSettings` — here, in the shell — and nowhere else.
//   The Document has no name (`14` §1): the export path may not link the type that carries it, and
//   `model::LevelToken` is minted from the name by `IdentityFactory` in `persistence`. So the shell
//   is the layer that knows "mpl_arena_a", stamps the identity onto the Document once, and hands
//   the assembler a Document with nothing in it to branch on.

#include <echo/document-model/mode_spec.hpp>
#include <chrono>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/placement_model.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/document-model/game_rules.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/importers/stock_level.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/derived_light_set.hpp>
#include <ui/derived_lighting.hpp>
#include <ui/level_layers.hpp>
#include <ui/lighting_miss.hpp>
#include <ui/names.hpp>
#include <ui/file_edits.hpp>
#include <ui/solved_lighting.hpp>
#include <echo/persistence/level_data.hpp>
#include <echo/persistence/level_settings.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/event_registry.hpp>
#include <ui/views.hpp>

namespace echo::script {
class GraphStore;   // echo/scripting/graph_commands.hpp; not every host of this header links scripting
}

namespace echo::ui {

struct SessionSidecars;
class StagedSave;   // ui/map_files.hpp

// The journal kind of a script graph edit: it changes only the graph section, never the document.
inline constexpr std::string_view kGraphEditKind = "script.graph_edit";
// The journal kind of Regenerate sound ids' id change: carried by the .sounds side file, never the document.
inline constexpr std::string_view kSoundIdsKind = "sound.ids";

// One level found in a corpus extract, before it is opened.
struct StockLevelEntry {
    std::string stem;   // the file stem as it appears on disk: "mpl_arena_a" or "0x576E…"
    std::string name;   // the plaintext name, when the pool resolves it; else empty
    u64         hash{};
};

// Enumerated from the extract's CGameLevelInfoResource directory, which every level ships. Levels
// the editor can open come first, by name; the ones it cannot follow, by stem.
std::vector<StockLevelEntry> enumerate_stock_levels(const std::filesystem::path& corpus_root,
                                                    const NameTable&);
// The hosts among enumerated levels, matched by plaintext name: mpl_lobby_b2 ships under a hash stem, so its stem
// is not its name. Levels without a name are skipped.
std::vector<HostChoice> stock_hosts(std::span<const StockLevelEntry> levels);

// A level the game ships is one the level roster names; any other is the user's own map, whose import
// carries its own files (StockLevelSource::carry_own_files), whatever it is called. Without the
// roster the two cannot be told apart, and the answer is empty.
std::optional<bool> is_stock_level_hash(const NameTable&, u64 level_hash);

// level_names.json: ECHO_LEVEL_NAMES, else the copy beside the executable.
std::filesystem::path default_level_roster();
// The folder holding the running executable; runtime data ships beside it.
std::filesystem::path executable_dir();

// Why the editor cannot open this level, as one plain sentence; empty when it can. A level with no
// name is refused by open_stock_level (UI.OPEN.UNNAMED), so the menus show it greyed with this.
std::string_view level_unavailable_reason(const StockLevelEntry&);

// One row of the Open Level menu, in enumerate_stock_levels' order (row i is level i).
struct LevelMenuRow {
    std::string      label;
    std::string      stem;
    std::string_view unavailable;   // empty: choosing the row opens the level
};
std::vector<LevelMenuRow> level_menu_rows(const std::vector<StockLevelEntry>&);
// The line under the greyed rows saying why they are greyed; empty when every row opens.
std::string_view level_menu_note(const std::vector<LevelMenuRow>&);

// The honest numbers, each with its denominator. A fraction without one is the failure this packet
// exists to avoid, so the type does not let you carry a numerator alone.
struct Coverage {
    std::size_t files_present{};
    std::size_t files_modelled{};
    std::size_t bytes_present{};
    std::size_t bytes_modelled{};
    std::size_t gap_files{};
    std::size_t gap_bytes{};
};

struct SessionStats {
    Coverage    coverage;
    std::size_t actors{};
    std::size_t components{};        // every instance in the Document
    std::size_t archive_components{};// those decoded from an archive record (excludes the D-17 carrier)
    // ★ A ROW IS NOT A COMPONENT. `numpooled` (+0x12) is an instance multiplier at load
    //   (SR-G2-UNIQUENAME2 Ev 6, VERIFIED): the engine creates `numpooled` components per row,
    //   0xFFFF meaning one, separated by a pool index inside SActor. The Document holds one
    //   instance per ROW — that is what the file stores and what a round-trip must reproduce — so
    //   both numbers are carried and neither is quietly substituted for the other.
    std::size_t engine_instances{};
    std::size_t pooled_rows{};       // rows whose numpooled is not 0xFFFF
    std::size_t resources{};
    // Label provenance, published rather than summed into one flattering number.
    std::size_t label_from_nodeid{};
    std::size_t label_from_name_symbol{};
    std::size_t label_from_prefab{};
    std::size_t label_from_hash{};
    std::size_t named_actors{};      // the three recovered sources together
    double      import_ms{};
    double      index_ms{};          // building the hierarchy adjacency
};

struct FitProgress;
class ExplicitSolve;

// A level whose derived lighting is missing, or was derived for other stock bytes, another law or an
// older fit method. Only an explicit Solve lighting (slow) fits it (ui/lighting_job.hpp), from the unedited
// stock level, whatever the project's edits.
struct LightingRequest {
    std::filesystem::path  corpus;
    std::string            level;          // the stock level fitted to
    std::string            stock_sha256;
    bakes::LightAssignment law;
    std::string            why;            // "missing", or what made the saved row stale
    LightingMiss           miss = LightingMiss::NeverSolved;
    std::string            refusal;        // CannotCalibrate: why the stock lightmaps cannot calibrate it
};

// Opens `request.level` unedited in a session of its own and fits it (lighting_derivation.hpp). Blocks.
// A new map's lighting settings over the '*' law.
Result<bakes::LightAssignment> template_light_law(std::string_view template_key, std::string_view settings);
Result<DerivedLighting> derive_requested_lighting(const LightingRequest&, const NameTable&, FitProgress*, ExplicitSolve);

// The one conversion between the Document's engine-limit request and the export format's.
inline kfclvl::EngineLimits to_engine_limits(const model::EngineLimitRequest& r) noexcept {
    return {r.thread_scratch_mb, r.physics_zone_stack_mb, r.stack_max_allocs};
}
inline model::EngineLimitRequest to_limit_request(const kfclvl::EngineLimits& l) noexcept {
    return {l.thread_scratch_mb, l.physics_zone_stack_mb, l.stack_max_allocs};
}

}  // namespace echo::ui
namespace echo::quest {
class QuestSource;
class ConversionReport;
struct StageProgress;
class StageTextureEncoder;
}
namespace echo::ui {

// The stock mode family ("arena", ...) a Quest level takes from its PC twin and parent; "" when none.
std::string quest_mode_family(std::string_view pc_twin, std::string_view pc_parent);

struct StagedQuestLevel {
    std::filesystem::path stage_root;
    std::string           level_name;
    bool                  reused{};
    std::shared_ptr<const quest::ConversionReport> report;
    std::size_t           pending_textures{};   // uncompressed stand-ins left for quest::finish_stage_textures
};
// The plan and stage half of EditorSession::open_quest_level. It reads no session state, so a background job may
// run it; `game_levels` is EditorSession::quest_game_levels() and `retarget` its quest_retarget(). `progress`
// (optional) counts textures and cancels. `defer_textures`: the stage opens with stand-ins (ReverseContext).
Result<StagedQuestLevel> stage_quest_level_for_open(const quest::QuestSource& source, std::string_view quest_level,
                                                    const std::filesystem::path& pc_corpus, const std::filesystem::path& cache_dir,
                                                    std::span<const u64> game_levels, bool retarget, quest::StageProgress* progress,
                                                    bool defer_textures = false);

namespace detail {
// ui6_tests --ui6-mutant open-refuse: an unreadable script graph refuses the open again.
inline bool g_mutant_open_refuses_unreadable_graph = false;
}

class EditorSession {
public:
    EditorSession();
    ~EditorSession();
    EditorSession(const EditorSession&)            = delete;   // its command stack and the open-session list hold its address
    EditorSession& operator=(const EditorSession&) = delete;

    // Display aid only; a failure to load leaves every hash readable as hex.
    Status load_names(const std::filesystem::path& symbol_pool);
    Status add_level_roster(const std::filesystem::path& roster);
    Status add_recovered_names(const std::filesystem::path& ledger);   // NameRecovery names.json, approved rows
    Status add_echo_symbols(const std::filesystem::path& table);       // echo_symbols.tsv, lowest priority
    void   use_names(NameTable names) { names_ = std::make_shared<const NameTable>(std::move(names)); }
    const NameTable& names() const noexcept { return *names_; }
    // What a worker reads (FWR-113 M1): an edit swaps in a new table, so a job's table never changes under it.
    std::shared_ptr<const NameTable> names_shared() const noexcept { return names_; }

    // Opens one stock level out of a corpus extract. `stem` is the on-disk file stem, plaintext or
    // "0x…"; the level's plaintext NAME is required to mint an identity, so an unresolvable stem is
    // a Blocking failure rather than a level opened without one.
    // It also picks up the level's derived lighting row when a shipped or cached derivation holds it (a
    // cheap read); otherwise lighting_request() asks for it.
    // `omit` (a template's kit-supplied pieces) leaves those actors and their subtrees out of the opened level
    // (persist::author_stock_omission); the level's history starts without them.
    Status open_stock_level(const std::filesystem::path& corpus_root, std::string_view stem, std::span<const u64> omit = {});
    // Opens a Quest level from `source`'s catalogue: stages it in the PC layout under `cache_dir` (a complete stage
    // of the same plan and converters is reused, nothing is converted again) and opens the stage over `pc_corpus`.
    Status open_quest_level(const quest::QuestSource& source, std::string_view quest_level, const std::filesystem::path& pc_corpus,
                            const std::filesystem::path& cache_dir);
    // The roster levels a Quest plan resolves against (the default roster is added first when none is loaded).
    std::vector<u64> quest_game_levels();
    // Opens what stage_quest_level_for_open returned; a refusal closes the level and keeps its diagnostics.
    Status open_staged_quest_level(const std::filesystem::path& pc_corpus, const Result<StagedQuestLevel>& staged);
    // Opens a level already staged at `stage_root` as a custom map over `pc_corpus` (the level's own files from the
    // stage only, its load list's files stage first), and keeps every corpus read on that rule while it is open
    // (echo::DataOverlay). Refuses QUEST.OPEN.NO_STAGE when the stage folder is gone.
    Status open_quest_stage(const std::filesystem::path& pc_corpus, const std::filesystem::path& stage_root, std::string_view level_name);
    // What an unpacked .kfclvl has beyond its load list; nothing for a Quest level's stage (map_file_open.cpp).
    void finish_map_file_open();
    void restore_map_file_light();
    // The stage the open Quest level reads (empty for any other level), and whether its open reused it.
    const std::filesystem::path& quest_stage() const noexcept { return quest_stage_; }
    bool                         quest_stage_reused() const noexcept { return quest_stage_reused_; }
    // The encode of the open stage's texture stand-ins, which Export and Play wait for; null when none runs.
    void set_quest_texture_encoder(std::shared_ptr<const quest::StageTextureEncoder> encoder) { quest_textures_ = std::move(encoder); }
    const std::shared_ptr<const quest::StageTextureEncoder>& quest_texture_encoder() const noexcept { return quest_textures_; }
    // The conversion report of the open Quest level's stage; null for any other level.
    const quest::ConversionReport* quest_report() const noexcept { return quest_report_.get(); }
    // Test hook for the on-screen must-fail: while false, Quest opens stage without the shaderset retarget pass.
    void set_quest_retarget(bool on) noexcept { quest_retarget_ = on; }
    bool quest_retarget() const noexcept { return quest_retarget_; }
    // What the last save copied into the project's level data (all zero when the level is not a Quest level).
    const persist::LevelDataCopy& level_data_copy() const noexcept { return level_data_copy_; }
    void   close();

    // GI_PARITY F3: the level's lighting row, fitted to its stock lightmaps. Saved inside the project
    // file (autosaves included); every bake of the project, edited or not, uses it.
    const std::optional<DerivedLighting>& derived_lighting() const noexcept { return lighting_; }
    // A row set here becomes the level's law (LevelFacts::law), as an adopted one does; it is not cached.
    // Clearing the row clears that law, so the level bakes on the global law. Refused while nothing is open.
    Status set_derived_lighting(std::optional<DerivedLighting> d);
    // Set by an open when the row is missing or stale and neither a shipped nor a cached derivation has
    // it. The editor runs it as a LightingJob; until it lands the level bakes on the row it has (a stale
    // one, else the global law) and the editor says so.
    const std::optional<LightingRequest>& lighting_request() const noexcept { return lighting_request_; }
    // The stock level the lighting derives from (a template map's source), kept in the project.
    const std::string& lighting_source() const noexcept { return lighting_source_; }
    // BAKEQUALITY: the Final bake's quality, kept in the project's lighting record. A change is unsaved work.
    const bakes::FinalQualitySetting& bake_quality() const noexcept { return bake_quality_; }
    void set_bake_quality(const bakes::FinalQualitySetting&);
    // Where a stock import looks for <level>.tsv (shipped_solved_lighting_dir); tests point it elsewhere.
    void set_solved_lighting_dir(std::filesystem::path dir) { solved_lighting_dir_ = std::move(dir); }
    const std::filesystem::path& solved_lighting_dir() const noexcept { return solved_lighting_dir_; }
    // That folder's file for the lighting source level; empty when there is none.
    std::filesystem::path solved_lighting_file() const;
    // A finished derivation: it becomes the row, is cached, and the project has unsaved work.
    Status adopt_derived_lighting(DerivedLighting);
    // A map made from a template bakes on the template's settings over the '*' law, stored as the level's law
    // by one journaled level-settings edit and never refitted: its source "template:<key>" names no stock
    // lightmap and is display data only.
    Status adopt_template_lighting(std::string_view template_key, std::string_view settings);
    // The request failed or was cancelled: it is dropped until the next open, with `why` as a Warning.
    Status decline_lighting_request(const std::string& why);
    // The request, fitted here and now (tests and command-line tools; the editor uses a LightingJob).
    // Nothing to do when there is no request.
    Status derive_stock_lighting(ExplicitSolve);

    // BAKE_LIGHTS_AUTHORING §4.6 and §5.10, frozen by LS0; packet DA builds the bodies (session_lights.cpp).
    // Tags live in the project's lighting record, never in the Document; undo hides them, never deletes them.
    const DerivedLightTags& derived_light_tags() const noexcept { return light_tags_; }
    // Marks lights the derived-light fit added (the light solver's write-back); saved in the lighting record.
    void add_derived_light_tags(std::vector<DerivedLightTag> tags);
    // D8: one journaled compound "Derived lighting: N lights" appending Baked only, unattached lights, and their
    // tags. Import applies a shipped or cached set only when the project holds no tags at all.
    Status apply_derived_light_set(const DerivedLightSet&);
    Status add_source_derived_lights();   // D14: a template map's opt-in to its source level's shipped set
    Status derive_light_set();            // the fit here and now (tests, tools); the editor runs a LightingJob
    Status rederive_lights();             // D9: replaces only derived lights still equal to their fitted rows
    Status make_light_ordinary(u64 engine_id);   // drops its tag; the light stays
    Status remove_derived_lighting();     // deletes the unedited derived lights (one undo entry), drops every tag

    // ★★ THE CORPUS IS APPLICATION STATE, NOT DOCUMENT STATE, AND THAT IS THE WHOLE FIX.
    //    It is WHERE the stock content lives on THIS machine. It is not a property of the project:
    //    `open_stock_level` is handed one because it is told which extract to read, but a project
    //    reopened later must resolve against the corpus the APPLICATION has, not against one
    //    recovered from a file.
    //    ★ It was set in exactly one place -- open_stock_level -- and wiped by close(). So
    //      `open_project` produced a session whose corpus was empty, every Corpus*Provider was
    //      constructed on an empty path and found nothing, and the reopened project drew markers
    //      and a bounds wireframe with no level in it. The editor HAD the corpus; it did not reach
    //      the provider.
    //    ★ DELIBERATELY NOT PERSISTED INTO THE .emk2. An absolute machine path recorded inside a
    //      project makes the same project render differently on two machines -- the invisible
    //      channel D-29 rejects filename-derived identity for, in the same shape. What identifies
    //      the content is already in ProjectSettings (level_name / parent_level_name); WHERE that
    //      content lives is the application's business, and when it has none the shell says so
    //      rather than showing a 0/0 coverage that reads as complete.
    void set_corpus(std::filesystem::path root) { corpus_ = std::move(root); }

    bool                    is_open()   const noexcept { return open_; }
    // Changes whenever a level closes or another opens: work started under one level can tell it has gone.
    u64                     generation() const noexcept { return generation_; }
    const model::Document&  document()  const noexcept { return doc_; }
    model::CommandStack&    commands()        noexcept { return *stack_; }
    const model::CommandStack& commands() const noexcept { return *stack_; }
    const HierarchyModel&   hierarchy() const noexcept { return hierarchy_; }

    // D2 composite view: the open level's family, as read-only layers (level_layers.hpp). Every open and
    // parent change sets a new request and drops the layers; the editor loads them off the UI thread with
    // ui::load_layers and hands them back. They never enter document(), the journal or the export.
    std::optional<LayerRequest>    layer_request() const noexcept { return layer_request_; }
    // The editor answers layer requests (the Hierarchy loads them on a worker); a headless host never does.
    // With a loader, an unanswered request is a load in flight, which bake, Play and Export wait for.
    void                           set_layer_loader(bool answers) noexcept { layer_loader_ = answers; }
    std::optional<LayerRequest>    layer_load_in_flight() const noexcept { return layer_loader_ ? layer_request_ : std::nullopt; }
    // Ignored unless `request` is the current request (same level and generation); consumes it.
    void                           adopt_layers(const LayerRequest& request, std::vector<LevelLayer> layers);
    const std::vector<LevelLayer>& layers() const noexcept { return layers_; }
    // The sub-levels the game loads with the open level as it ships (plan_layers): under the stock level's own
    // name, every one it hosts. A map that ships under a name of its own loads only the sub-level copies its export
    // ships (shipped_level_renames): a copy of a stock level ships them all, a blank map none.
    std::vector<u64>               loaded_children() const;
    bool                           set_layer_visible(std::size_t index, bool visible);
    bool                           set_layer_in_bake(std::size_t index, bool in_bake);
    // The layers a bake includes (bake toggle on, whatever the eye shows), by name.
    std::vector<std::string>       bake_layers() const { return bake_layer_names(layers_); }

    // Re-derives the parent/child adjacency after a structural edit. A field edit does not need it.
    void refresh_hierarchy();
    // Brings the adjacency up to date after one published delta batch, in O(the batch) where it can.
    HierarchyModel::Update refresh_hierarchy(std::span<const model::SceneDelta>);

    // Off only in the test that proves the export refuses a project left carrying its balance list.
    static inline bool model_carried_balance_list_on_open = true;

    // ── The project ─────────────────────────────────────────────────────────────────────────────
    //
    // ★★ THE SINGLE APPLY PATH. One call produces the live command AND its journal entry from the
    //    same arguments (persist::author_*), so an edit cannot reach the document without also
    //    reaching the journal. That is the drift channel removed rather than tested for: there is
    //    no code path here that pushes a command without recording it.
    bool apply(Result<persist::AuthoredCommand>);
    bool undo();
    // Reverts the newest command above `keep_depth` undo groups and forgets it (no redo): a rolled-back agent
    // batch unwinds this way a few commands per frame. False once the stack is back at `keep_depth`.
    bool drop_last_command(std::size_t keep_depth);
    bool redo();
    void discard_redo();
    // The next edit starts a new undo step even when its coalesce key matches the last one.
    void seal_history() noexcept {
        if (stack_ && (agent_key_ == CommandId{} || mutant_seal_inside_agent_group)) stack_->seal();
    }
    // MCP A3 (BatchScope, MCP_DESIGN 8.3): while a group is open every applied command joins one undo step keyed
    // `key` and labelled `label`, and seal_history() does nothing, so one agent batch is one History step.
    void begin_agent_group(CommandId key, std::string label);
    void end_agent_group() noexcept;
    // BatchScope holds the redo branch (stack, journal and saved position) aside while a batch runs. A batch that
    // rolls back or applies nothing puts it back; a committed one drops it, as any new edit would.
    void stash_redo();
    void restore_redo();
    void drop_redo_stash() noexcept;
    bool agent_group_open() const noexcept { return agent_key_ != CommandId{}; }
    // MCP A3e (MCP_DESIGN 8.7): set between the frames of a sliced agent batch. apply() then refuses every command,
    // so nothing else joins the open agent group.
    void set_edit_lock(bool locked) noexcept { edit_locked_ = locked; }
    bool edit_locked() const noexcept { return edit_locked_; }
    // Must-fail switches for agent_batch_tests: each splits a batch into several History steps.
    static inline bool mutant_seal_inside_agent_group = false;
    static inline bool mutant_skip_agent_grouping     = false;
    static inline bool mutant_agent_steps_unmarked    = false;
    static inline bool mutant_no_redo_stash           = false;   // a rolled-back batch loses the redo branch
    static inline bool mutant_ignore_edit_lock        = false;   // a user edit lands inside a sliced batch
    static inline bool mutant_skip_level_data         = false;   // a Quest level saves without copying its stage
    static inline bool mutant_autosave_stage          = false;   // an autosave keeps the stage's absolute locators
    static inline bool mutant_autosave_over_project   = false;   // an autosave is written over the project file

    Status new_project(std::string_view level_name, std::string_view parent_name);
    // A project saved from a Quest level opens over its level data (persist::level_data_dir), and refuses
    // PROJ.LEVEL_DATA.MISSING when files it carries are not there.
    Status open_project(const std::filesystem::path&);
    // A Quest level's stage is copied into the project's level data first (only files whose bytes differ), and
    // the open level then reads that copy.
    Status save_project(const std::filesystem::path&);
    // save_project() in two steps, for the controller, which writes its own parts between them: everything goes to
    // staged.base(), and saved_as() follows once that has replaced the map at `path`.
    struct StagedMap {
        model::CarriedSet carried;
        CustomSoundSet    sounds;
    };
    Status stage_save(StagedSave& staged, const std::filesystem::path& path, StagedMap& map);
    void   saved_as(const std::filesystem::path& path, StagedMap map);
    // The 0.2 copy (2.7): what save_project writes, read without touching the session.
    SessionSidecars                        save_sidecars() const;
    model::mode::ModeSpec                  mode_to_save(model::mode::ModeSpec) const;   // rules and family folded in
    std::vector<persist::JournaledCommand> saved_journal() const;
    // persist::save of `doc` to `path` with this session's settings, carried files, host, lighting and events, after
    // the Quest level data; `history_cut` empty keeps the session's own cut. The session is not changed.
    Status save_copy(const model::Document& doc, std::span<const persist::JournaledCommand> kept, const std::string& history_cut,
                     std::vector<persist::ScriptGraphText> texts, const std::filesystem::path& path) const;
    // Written beside `project_path()`; a project never saved autosaves beside `untitled` instead,
    // so a crash before the first save still leaves something to recover. A Quest level's stage is
    // copied into level_data_dir of that path first, as a save does.
    Status autosave(const std::filesystem::path& untitled = {}, bool even_if_clean = false);
    // autosave() in three steps, so the write can run on a worker while editing goes on: copy what the
    // autosave holds (nullopt: nothing to autosave), write that copy on any thread, then note on the
    // session's thread what the write mirrored.
    // The project's lighting record as values, so a save on another thread holds nothing of the session (FWR-128).
    // It is persist::save's derived_lighting writer.
    struct LightingRecord {
        std::string                    source;
        bakes::FinalQualitySetting     quality;
        DerivedLightTags               tags;
        std::optional<DerivedLighting> derived;
        void operator()(std::ostream&) const;
    };
    struct AutosaveSnapshot {
        std::filesystem::path                  beside;   // the project, or the never-saved map's stand-in path
        model::Document                        doc;
        persist::ProjectSettings               settings;
        std::vector<persist::JournaledCommand> history;
        std::string                            history_cut;
        model::CarriedSet                      carried;
        std::vector<persist::ScriptGraphText>  graphs;
        std::optional<u64>                     level_script_host;
        LightingRecord                         lighting;
        std::vector<persist::MintedEvent>      minted_events;
        std::shared_ptr<const SessionSidecars> parts;   // the files beside the map, as a save writes them
        std::filesystem::path                  quest_stage;   // empty: not a Quest level
        bool                                   copy_stage{};   // the stage is not mirrored beside `beside` yet
        bool                                   stage_copied{};   // set by the write
    };
    std::optional<AutosaveSnapshot> autosave_snapshot(const std::filesystem::path& untitled = {}, bool even_if_clean = false) const;
    // The map itself, to `file`; its `parts` are the caller's to write beside it.
    static Status write_autosave_snapshot(AutosaveSnapshot&, const std::filesystem::path& file);
    void autosave_written(const AutosaveSnapshot&);
    // Opens an autosave as `project` (empty: never saved, the autosave's own path less ".autosave").
    // Its level data resolves against that path. Recovered work reads unsaved until the next save,
    // however far it is undone: the file on disk does not hold it.
    Status recover(const std::filesystem::path& autosave, const std::filesystem::path& project);
    // Drops the undo history: the document as it stands is where undo stops. Still unsaved.
    void start_history_here();
    // A blank map: the export drops the source level's world collision and PVS (codecs::remove_stock_world).
    // Not an undoable edit: a template does it once, before start_history_here.
    Status remove_stock_world();
    // Its source level's chart density, for a map that keeps none of the source's lightmap charts.
    Status record_chart_density(codecs::ChartDensity);

    // ── Level settings (FROMSCRATCH LS0) ─────────────────────────────────────────────────────────────
    // The export name, the parent and the level facts live in the Document and change only through the
    // journaled level commands, so they undo, save and reopen like any edit. The setters below are thin
    // wrappers that apply one of them; an unchanged value applies nothing.
    persist::LevelSettings level_settings() const;
    bool set_level_settings(const persist::LevelSettings& next, std::string label);

    // The map name the project exports and plays under (Export's rename and re-key); empty uses
    // the default.
    const std::string& map_name() const noexcept { return doc_.export_name; }
    void set_map_name(std::string name);
    // The name the level exports and plays under: the map name, else, for a saved project on a stock level, a
    // name of its own derived from the project (the stock name would replace the game's level), else the level's.
    // Derived on each call, so opening a project leaves its Document as saved.
    std::string export_map_name() const;
    bool is_stock_name(std::string_view name) const;   // a level the game ships, by its name
    // The name the map would export under once the project is saved at `project`.
    std::string export_map_name_at(const std::filesystem::path& project) const;
    bool        derives_map_name() const;
    // Commits the name the export would derive (the project's file name, else the level's, else "my_map", never
    // a stock name) as the map name; `defaulted` says the commit landed. Returns the set name when there is one.
    std::string commit_map_name(bool& defaulted);

    // G3: the game-mode preset key ("arena", "combat", "social"; empty = inferred from the level's
    // content). A key that names no mode is refused with a diagnostic.
    std::string rules_preset() const { return std::string(persist::level_mode_token(doc_.level.mode)); }
    void set_rules_preset(std::string key);
    // The -gametype Play uses (M1); empty: the mode's public one. A new mode clears it.
    std::string gametype() const { return doc_.level.gametype; }
    void        set_gametype(std::string gametype);
    // G3b: the rule values edited over the level's stock balance files, saved in the same sidecar
    // after the preset line; a change is unsaved work. Undo is the controller's (set_rule).
    const model::rules::Edits& rule_edits() const noexcept { return rule_edits_; }
    void set_rule_edits(model::rules::Edits edits) { rule_edits_ = std::move(edits); }
    // E5: whole-file edits of the level's JSON files (ui/file_edits.hpp), saved as <project>.files. Each
    // change is a main-stack command (file_edit_command), so the undo position says whether it is saved.
    const FileEdits& file_edits() const noexcept { return file_edits_; }
    void set_file_edit(u64 hash, const std::optional<FileEdit>& edit) {
        if (edit) {
            file_edits_.insert_or_assign(hash, *edit);
        } else {
            file_edits_.erase(hash);
        }
        ++file_edits_revision_;
    }
    // Counts every change, so a view of one file knows to reload it after an undo or a reopen.
    u64 file_edits_revision() const noexcept { return file_edits_revision_; }
    // The game mode (SCRIPTING_V3 §7.2). Its family and overrides are the preset and rule_edits() above;
    // the spec adds the kind, name, custom settings and combat sub-mode. Saved as <project>.mode.
    const model::mode::ModeSpec& mode_spec() const noexcept { return mode_spec_; }
    void set_mode_spec(model::mode::ModeSpec spec) {
        mode_spec_ = std::move(spec);
        mode_load_error_.clear();
    }
    // The stamp of the mode's built script set right without counting as a change to save.
    void restamp_mode(u64 built_body_hash) noexcept { mode_spec_.built_body_hash = saved_mode_spec_.built_body_hash = built_body_hash; }
    // Why the .mode beside the project did not load; while it is set, Save leaves that file as it is.
    const std::string& mode_load_error() const noexcept { return mode_load_error_; }
    // The engine capacities the exported map asks the loader for (Level & Rules > Engine limits). Zero = stock.
    kfclvl::EngineLimits engine_limits() const noexcept { return to_engine_limits(doc_.level.engine_limits); }
    void set_engine_limits(kfclvl::EngineLimits limits);
    // The map's environment light (Level & Rules > Environment light): colour x intensity is the radiance the
    // bake's occlusion-gated ambient sees. Intensity 0: none authored, the global law's ambient.
    const model::SkySettings& environment_light() const noexcept { return doc_.level.sky; }
    void set_environment_light(model::SkySettings sky);
    // What the global law lights this map's ambient with when it authors none (its exposure applied); empty
    // intensity when the law cannot be read.
    model::SkySettings law_environment_light() const;
    // The level the map loads under: re-mints the Document's parent token, which export writes into the
    // level's CGameLevelResource. The project setting follows the applied command.
    void set_parent_level(std::string_view name);
    // A custom level loaded inside stock host `host` in place of its sub-level `replaces` (empty: not
    // hosted). Recorded in the project, not journaled; ui::hosted_play_name decides Play from it.
    // A non-empty `copy_suffix` makes the host a custom copy (ProjectSettings::host_copy_suffix); change_host keeps it.
    void set_host(std::string host, std::string replaces, std::string copy_suffix = {});
    // The project's own Play launch arguments; nullopt: the Play settings'.
    void set_play_launch_args(std::optional<std::string> args);
    // Which targets Export writes and how the Quest pack is made (QUEST_EXPORT_DESIGN §5.1, §7). Recorded in the
    // project, not journaled; the defaults (both targets, the map's own name on the headset) are stored as unset,
    // so a project that never changes them saves as before.
    persist::ExportTargets       export_targets() const { return settings_.export_targets.value_or(persist::ExportTargets{}); }
    persist::QuestExportSettings quest_export() const { return settings_.quest_export.value_or(persist::QuestExportSettings{}); }
    void set_export_targets(persist::ExportTargets targets);
    void set_quest_export(persist::QuestExportSettings quest);
    // Level rules' host row: checks `replaces` is one of `host`'s sub-levels, then sets both and moves the
    // parent to that sub-level's parent, where the game loads it. An empty host makes the map its own level.
    Status change_host(std::string host, std::string replaces);

    // What Undo and Redo would change next, as the commands name themselves; empty when nothing.
    std::string undo_label() const { return history_.empty() ? std::string() : history_.back().label; }
    std::string redo_label() const { return undone_.empty() ? std::string() : undone_.back().label; }
    // Every group's label: the done ones oldest first; the undone ones next redo first.
    std::vector<std::string> undo_labels() const {
        std::vector<std::string> out;
        for (const HistoryGroup& g : history_) out.push_back(g.label);
        return out;
    }
    std::vector<std::string> redo_labels() const {
        std::vector<std::string> out;
        for (auto g = undone_.rbegin(); g != undone_.rend(); ++g) out.push_back(g->label);
        return out;
    }
    // Which of those groups an agent batch made, in the same orders.
    std::vector<bool> undo_agent_marks() const {
        std::vector<bool> out;
        for (const HistoryGroup& g : history_) out.push_back(g.agent);
        return out;
    }
    std::vector<bool> redo_agent_marks() const {
        std::vector<bool> out;
        for (auto g = undone_.rbegin(); g != undone_.rend(); ++g) out.push_back(g->agent);
        return out;
    }

    // Unsaved work exists: an edit since the last open or save, or a document never saved at all.
    bool dirty() const noexcept { return open_ && (edited() || !baseline_on_disk_); }
    // The undo position differs from the one at the last open, import or save. Undoing back to it
    // reads clean again; an edit made after undoing past it can never get back to it.
    bool edited() const noexcept {
        return open_ && (history_.size() != baseline_depth_ || rule_edits_ != saved_rule_edits_ || mode_spec_ != saved_mode_spec_
                         || lighting_revision_ != saved_lighting_revision_ || project_revision_ != saved_project_revision_);
    }
    const std::filesystem::path& project_path() const noexcept { return project_; }
    // Sounds imported from WAV files, kept in <project>.sounds outside undo. A change made through the
    // mutable reference is unsaved work only once custom_sounds_changed() says so.
    const CustomSoundSet& custom_sounds() const noexcept { return custom_sounds_; }
    CustomSoundSet&       custom_sounds() noexcept { return custom_sounds_; }
    void                  custom_sounds_changed() noexcept { ++project_revision_; }
    // The events the user minted (EV1), saved with the project; codegen and export spell them from here.
    const script::EventRegistry& project_events() const noexcept { return project_events_; }
    // A newly kept event is unsaved work (it is not an undo step); naming one the project already keeps is not.
    bool add_project_event(std::string_view full_name, u64 hash) {
        const script::EventRef* known = project_events_.find(hash);
        const bool              fresh = known == nullptr || !known->map_scoped || known->name != full_name;
        if (!project_events_.restore(full_name, hash)) return false;
        if (fresh) ++project_revision_;
        return true;
    }
    // The undo of the step that minted `hash` (a driven mover's relays); false when the project keeps no such event.
    bool drop_project_event(u64 hash) {
        if (!drop_step_event(hash)) return false;
        ++project_revision_;
        return true;
    }
    // An event kept and dropped by its own undo step (a Goal flash's relays): that step's history entry is what makes
    // it unsaved work, so undoing the step reads clean again.
    bool keep_step_event(std::string_view full_name, u64 hash) { return project_events_.restore(full_name, hash); }
    bool drop_step_event(u64 hash) {
        if (project_events_.find(hash) == nullptr) return false;
        script::EventRegistry kept;
        for (const script::EventRef& e : project_events_.all()) {
            if (e.hash != hash) kept.restore(e.name, e.hash);
        }
        project_events_ = std::move(kept);
        return true;
    }
    void set_project_path(std::filesystem::path p) { project_ = std::move(p); }
    // Unsaved work that is no undo step: a project setting changed (an import's auto-reimport switch).
    void note_project_change() noexcept { ++project_revision_; }
    // Counts those and every other change kept with the project but not in the history: export targets, the Quest
    // settings, the host, own sounds, own events.
    u64  project_revision() const noexcept { return project_revision_; }

    // The journal, flattened in application order. Groups exist only so undo removes what one
    // gesture added; the file stores one entry per group (a compound for a multi-entry group), so
    // a reopen makes each entry its own group rather than regrouping equal keys.
    std::vector<persist::JournaledCommand> history() const;
    std::vector<persist::ScriptGraphText>  graph_texts() const;   // live_graph_texts, then the ones this version cannot read
    std::vector<persist::ScriptGraphText>  live_graph_texts() const;
    std::size_t history_size() const noexcept;
    // ★ The number of GROUPS, which is what one undo removes and therefore what
    //   `CommandStack::undo_depth()` must equal after a reopen. `history_size()` counts
    //   ENTRIES, and a coalesced drag is several entries in one group - so the two are equal
    //   only when no gesture coalesced, and the status bar shows both for that reason.
    std::size_t history_group_count() const noexcept { return history_.size(); }
    // Nobody has edited the map since it was made or opened from the game: no edit, saved or not, and none dropped.
    bool untouched() const noexcept { return history_.empty() && history_cut_.empty(); }
    const SessionStats&     stats()     const noexcept { return stats_; }
    const persist::ProjectSettings& settings() const noexcept { return settings_; }
    const std::filesystem::path&    corpus()   const noexcept { return corpus_; }
    // The level files the model does not decode yet; export re-keys and ships them (A12).
    const model::CarriedSet&        carried()  const noexcept { return report_.carried; }

    std::span<const importers::ImportTypeRow> types()       const noexcept { return report_.types; }
    std::span<const Diagnostic>               diagnostics() const& noexcept { return diags_; }
    std::vector<Diagnostic>                   diagnostics() const&& { return diags_; }

    // The level's authored script graphs, saved and autosaved with the project. Every open or close
    // installs a NEW store, so a view still holding the previous level's store can tell.
    const std::shared_ptr<script::GraphStore>& graphs() const noexcept { return graphs_; }
    // The actor level-wide graphs attach to: the one this project chose (saved with it) while that
    // actor exists, else script::level_script_owner's pick. Attach to level pins the pick, so it
    // never moves afterwards.
    std::optional<ActorId> level_script_host() const;
    // The edit the saved history starts after, when a save had to drop older history (an attach or
    // stock toggle cannot be undone after a reopen); empty when the history is whole.
    const std::string& history_cut() const noexcept { return history_cut_; }
    void                   pin_level_script_host(ActorId);

private:
    model::Document                      doc_;
    std::optional<model::CommandStack>   stack_;
    persist::ProjectSettings             settings_;
    importers::ImportReport              report_;
    std::vector<Diagnostic>              diags_;
    SessionStats                         stats_;
    HierarchyModel                       hierarchy_;
    std::shared_ptr<const NameTable>     names_ = std::make_shared<const NameTable>();
    template <class Edit>
    auto edit_names(Edit edit) {
        NameTable next = *names_;
        auto result = edit(next);
        names_ = std::make_shared<const NameTable>(std::move(next));
        return result;
    }
    std::filesystem::path                corpus_;
    std::shared_ptr<script::GraphStore>  graphs_;
    std::vector<persist::ScriptGraphText> unreadable_graphs_;   // opened without; saved back byte for byte
    std::optional<u64>                   level_script_host_;   // nodeid
    std::string                          history_cut_;          // read with the project
    CommandId                            agent_key_{};
    std::string                          agent_label_;
    bool                                 edit_locked_{};
    struct SavedHistory {
        std::vector<persist::JournaledCommand> entries;
        std::string                            cut;
    };
    SavedHistory saved_history() const;
    bool                                 open_{false};
    u64                                  generation_{};

    // ★ GROUPED EXACTLY AS `CommandStack` GROUPS, by `Command::coalesce_key`, because the two must
    //   agree about what one undo removes. A drag that emits a value per mouse-move is ONE group
    //   and one undo; if the journal mirrored commands instead of groups, an undo would leave the
    //   surplus entries behind and the reloaded history would not match the document.
    struct HistoryGroup {
        std::vector<persist::JournaledCommand> entries;
        std::string                            label;   // the group's first command's label()
        bool                                   agent{};   // made inside an agent batch's group
    };
    std::vector<HistoryGroup>            history_;
    std::vector<HistoryGroup>            undone_;
    std::filesystem::path                project_;
    script::EventRegistry                project_events_;
    CustomSoundSet                       custom_sounds_;
    static constexpr std::size_t         kNoBaseline = static_cast<std::size_t>(-1);
    std::size_t                          baseline_depth_{kNoBaseline};   // history_.size() at open/save
    bool                                 baseline_on_disk_{false};
    model::CommandStack::RedoBranch      stashed_redo_;
    std::vector<HistoryGroup>            stashed_undone_;
    std::size_t                          stashed_baseline_{kNoBaseline};
    model::rules::Edits                  rule_edits_;
    model::mode::ModeSpec                mode_spec_;
    model::mode::ModeSpec                saved_mode_spec_;
    std::string                          mode_load_error_;
    model::rules::Edits                  saved_rule_edits_;
    FileEdits                            file_edits_;
    u64                                  file_edits_revision_{};
    std::optional<DerivedLighting>       lighting_;
    DerivedLightTags                     light_tags_;
    std::string                          lighting_source_;
    bakes::FinalQualitySetting           bake_quality_;
    std::filesystem::path                solved_lighting_dir_{shipped_solved_lighting_dir()};
    std::optional<LightingRequest>       lighting_request_;
    std::optional<LayerRequest>          layer_request_;
    bool                                 layer_loader_{};
    u64                                  layer_generation_{};
    std::vector<LevelLayer>              layers_;
    // Publishes the open level's family to dist::set_project_families (a level the game does not ship is
    // known only by its project's parent) and asks for its layers again.
    void                                 publish_family();
    u64                                  lighting_revision_{};
    u64                                  saved_lighting_revision_{};
    // Bumped by project-level changes that are not undo steps (minted events, the host choice).
    u64                                  project_revision_{};
    u64                                  saved_project_revision_{};
    void apply_solved_lighting_file(const std::string& level_name);
    // open_stock_level with the level's own files read from `files_root` when it is set; `force_custom` opens the
    // level as a map the game does not ship (its own files carried, no solved lighting), as a Quest level is.
    Status open_level_files(const std::filesystem::path& corpus_root, const std::filesystem::path& files_root, std::string_view stem,
                            std::span<const u64> omit, bool force_custom);
    std::filesystem::path quest_stage_;
    bool                  quest_stage_reused_{};
    std::shared_ptr<const quest::StageTextureEncoder> quest_textures_;
    DataOverlayClaim      overlay_claim_;
    std::shared_ptr<const quest::ConversionReport> quest_report_;
    bool                                           quest_retarget_{true};
    persist::LevelDataCopy level_data_copy_;
    std::filesystem::path autosaved_stage_, autosaved_level_data_;   // the last stage autosave mirrored, and where
    Status open_project_file(const std::filesystem::path& file, const std::filesystem::path& level_data_owner);
    void        resolve_lighting();
    void        fold_lighting_law();
    void        follow_parent(std::span<const persist::JournaledCommand> entries, bool undone);
    void        migrate_sidecars(const std::filesystem::path& project);
    void note_derived_map_name();
    CustomSoundSet copy_custom_wavs(const std::filesystem::path& project, Status& status) const;
    std::vector<persist::MintedEvent> minted_events() const;
    void write_lighting_record(std::ostream&) const;
    void set_baseline(bool on_disk) {
        baseline_depth_     = history_.size();
        baseline_on_disk_   = on_disk;
        saved_rule_edits_   = rule_edits_;
        saved_mode_spec_    = mode_spec_;
        saved_lighting_revision_ = lighting_revision_;
        saved_project_revision_  = project_revision_;
    }
};

}  // namespace echo::ui
