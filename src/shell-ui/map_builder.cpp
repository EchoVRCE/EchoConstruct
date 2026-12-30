#include <ui/map_builder.hpp>
#include <ui/map_file_open.hpp>
#include <ui/map_programs.hpp>
#include <ui/target_source.hpp>
#include <ui/sound_banks.hpp>
#include <ui/custom_bank.hpp>
#include <echo/distribution/nevrmap_writer.hpp>
#include <echo/quest/quest_stage.hpp>
#include <ui/preflight.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/document-model/kit.hpp>
#include <ui/script_export.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <unordered_set>
#include <iterator>

#include <echo/assembler/carried_stage.hpp>
#include <echo/assembler/collision_stage.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/level_family.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/bakes/bake.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/resource_closure.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/game_script_names.hpp>
#include <echo/scripting/screen_buttons.hpp>
#include <echo/scripting/script_const_export.hpp>
#include <echo/assembler/canvas_stage.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/stock_edits.hpp>
#include <echo/assembler/level_script_reach.hpp>
#include <echo/assembler/material_stage.hpp>
#include <echo/assembler/package.hpp>
#include <echo/assembler/visibility_policy.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/backdrop_materials.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/importers/carry.hpp>
#include <ui/level_layers.hpp>
#include <ui/object_names.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/codecs/bvh_resource.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/codecs/material_conform.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/distribution/identities.hpp>
#include <echo/persistence/mode_checklist.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/texture_streaming.hpp>
#include <echo/spec-registry/registry.hpp>

#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <echo/foundation/work_counters.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/planted_text.hpp>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

namespace echo::ui {
namespace {

using foundation::id_name;
using foundation::IdKind;

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

// The subject is kept as an id and named (FW-HEXFIX 2.2); its readers take subject_id first.
Diagnostic about(Severity severity, std::string code, std::string message, u64 id, IdKind kind) {
    Diagnostic d{severity, std::move(code), std::move(message), id_name(id, kind), {}};
    d.subject_id   = id;
    d.subject_kind = kind;
    return d;
}

Diagnostic refusal_about(std::string code, std::string message, u64 id, IdKind kind) {
    return about(Severity::Blocking, std::move(code), std::move(message), id, kind);
}

template <class T>
std::vector<Diagnostic> diagnostics_of(const T& result) {
    return {result.diagnostics().begin(), result.diagnostics().end()};
}

u64 level_hash(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

// The engine resolves a placed model through its row's index into the table's model list and
// trusts it: an index past the list faulted L1's E1 at load, one on another entry draws that model.
std::vector<Diagnostic> misplaced_model_list_indices(const Package& package) {
    std::vector<Diagnostic>   out;
    const std::span<const u8> bytes = package.bytes();
    std::size_t               cursor = 0;
    for (const Package::IndexEntry& e : package.index()) {
        const std::span<const u8> resource = bytes.subspan(cursor, e.bytes);
        cursor += e.bytes;
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(e.type);
        if (emitter == nullptr || codecs::pooled_indices(*emitter).empty()) continue;
        const std::string type(emitter->type_name);
        Result<codecs::CrTable> table = codecs::decode_cr_table(*emitter, resource);
        Result<std::vector<codecs::MisplacedIndex>> misplaced =
            table.has_value() ? codecs::misplaced_pooled_indices(*emitter, table.value())
                              : Result<std::vector<codecs::MisplacedIndex>>(diagnostics_of(table));
        if (!misplaced.has_value()) {
            out.push_back(refusal("EXPORT.MODEL_LIST.UNREADABLE",
                                  "The exported " + type + " table cannot be read back, so the editor cannot confirm that every "
                                  "placed model points at its own model. The map was not written.",
                                  type));
            continue;
        }
        if (misplaced.value().empty()) continue;
        const codecs::MisplacedIndex& first = misplaced.value().front();
        const std::string own = first.own.empty() ? std::string("nothing") : id_name(first.own.front(), IdKind::Model);
        const std::string lands = first.landed.empty()
                                      ? "past the end of the level's " + std::to_string(first.pool_size) + "-entry model list"
                                      : "on " + id_name(first.landed.front(), IdKind::Model) + " instead";
        out.push_back(refusal("EXPORT.MODEL_LIST.INDEX",
                              std::to_string(misplaced.value().size()) + " placed object(s) in " + type +
                                  " point at the wrong model. The first, on actor " + id_name(static_cast<u64>(first.owner), IdKind::Actor) +
                                  ", should show " + own + " but its index " + std::to_string(first.index) + " lands " + lands +
                                  ". The game would show another model or crash while loading this map, so the map was not written.",
                              type));
    }
    return out;
}

// A movable whose physics row takes its model's body finds it only as a CPhysicsResource under the model's
// "~instance_phys" name that the load list names (CPhysicsCS::InitPhysicsCI); without one players pass through it.
std::vector<Diagnostic> unresolved_movable_bodies(const model::Document& doc, const Package& package) {
    const std::vector<MovableBody> wanted = movable_bodies(doc);
    if (wanted.empty()) return {};
    const u64 physics_type = static_cast<u64>(codecs::physics_emitter().type);
    const u64 archive = level_hash(registry::kArchiveType);
    std::unordered_set<u64> shipped;
    std::unordered_set<u64> listed;
    const std::span<const u8> bytes = package.bytes();
    std::size_t cursor = 0;
    for (const Package::IndexEntry& e : package.index()) {
        const std::span<const u8> resource = bytes.subspan(cursor, e.bytes);
        cursor += e.bytes;
        if (static_cast<u64>(e.type) == physics_type) shipped.insert(static_cast<u64>(e.name));
        if (static_cast<u64>(e.type) != archive) continue;
        if (Result<importers::LoadList> list = importers::decode_load_list(resource); list.has_value()) {
            for (const auto& [type, name] : list.value().entries) {
                if (type == physics_type) listed.insert(name);
            }
        }
    }
    std::vector<MovableBodyShipped> found;
    found.reserve(wanted.size());
    for (const MovableBody& m : wanted) found.push_back({m.actor->name, m.name, m.mesh, shipped.contains(m.name), listed.contains(m.name)});
    return movable_body_findings(found);
}

constexpr std::string_view kModelType = "CGInstancedModelResourceWin10";
constexpr std::string_view kStreamingType = "CGTextureStreamingResourceWin10";
constexpr std::string_view kLightMapType = "CGLightMapResourceWin10";
constexpr std::string_view kMaterialType = "CGMaterialResourceWin10";
constexpr std::string_view kTextureType = "cgtextureresourceWin10";
constexpr std::string_view kStaticInstanceType = "CGStaticInstanceResourceWin10";

// The rules checks and the settings re-point read the modelled balance-settings rows. A carried copy
// (its import refused) would hide the list from both.
bool carries_balance_list(const std::vector<model::CarriedBlob>& blobs) {
    return std::any_of(blobs.begin(), blobs.end(),
                       [](const model::CarriedBlob& b) { return b.file != nullptr && b.file->type_name == kBalanceListType; });
}

// The actor that holds the CJsonConfigCR row registering the map's own settings file: the level's
// first root actor by nodeid. Each balance-settings row sits on an actor of the level's own table
// (every stock row's owner resolves there: k1b_tables_tests), and global_mp keeps its rows on one
// actor of its own table, so any actor the level owns resolves.
}  // namespace

// An unlisted body is never looked up, so the movable loads and is not solid: the same outcome the collision stage
// already ships with a Warning when it cannot build that body. A listed body the package lacks is a broken load list.
std::vector<Diagnostic> movable_body_findings(std::span<const MovableBodyShipped> bodies) {
    std::vector<Diagnostic> out;
    const bool refuse_unlisted = perf::mutant("no-body-refuse");
    for (const MovableBodyShipped& m : bodies) {
        if (m.shipped && m.listed) continue;
        if (m.listed) {
            out.push_back(refusal_about("EXP.PHYSICS.NO_BODY",
                                  "The export lists the collision body (" + id_name(m.name, IdKind::Mesh) + ") of movable \"" + m.actor
                                      + "\" for loading but does not carry it, so the game could not load this map. Export again; "
                                        "if it repeats, set the object's collision to None and report the level.",
                                  m.mesh, IdKind::Mesh));
            continue;
        }
        Diagnostic d = refusal_about("EXP.PHYSICS.NO_BODY",
                               "\"" + m.actor + "\" is movable and takes its collision from its model, but its collision body ("
                                   + id_name(m.name, IdKind::Mesh) + (m.shipped ? ") is not listed for loading" : ") could not be built")
                                   + ", so the game loads it without one and players and discs pass through it. The export's collision warnings for this object say why; set its collision to "
                                   "None to stop this note.",
                               m.mesh, IdKind::Mesh);
        if (!refuse_unlisted) d.severity = Severity::Warning;
        out.push_back(std::move(d));
    }
    return out;
}

Result<ActorId> rules_owner(const model::Document& doc) {
    const auto first_by_nodeid = [&](bool roots_only) {
        const model::Actor* owner = nullptr;
        for (const model::Actor& a : doc.actors) {
            if (roots_only && a.parent) continue;
            if (owner == nullptr || static_cast<i64>(a.nodeid) < static_cast<i64>(owner->nodeid)) owner = &a;
        }
        return owner;
    };
    if (const model::Actor* root = first_by_nodeid(true)) return root->id;
    const model::Actor* any = perf::mutant("no-owner-refuse") ? nullptr : first_by_nodeid(false);
    if (any == nullptr) {
        return std::vector{refusal("RULES.EXPORT.NO_OWNER",
                                   "This level has no object to hold the row that registers its own rules file. Add any "
                                   "object to the level, then export again.")};
    }
    Result<ActorId> healed(any->id);
    healed.add({Severity::Warning, "RULES.EXPORT.NO_OWNER",
                "Every object in this level sits under another one, so its rules file is registered on \"" + shown_object_name(*any)
                    + "\", which the level owns like any other.",
                any->name, {}});
    return healed;
}

namespace {

// Stock = the game ships it. With the recovered level roster loaded the name table holds every level
// the game ships, so a level found only in the corpus is a map's own files laid out as a corpus (a
// reopened export). Without the roster the corpus's level info is the fallback.
using RenameLabels = std::shared_ptr<const std::unordered_map<u64, std::string>>;

// What the editor that holds `doc` on this thread calls every object, null when none does.
RenameLabels editor_names(const model::Document& doc) {
    const EditorController* editor = document_editor(doc).editor;
    if (editor == nullptr) return nullptr;
    auto labels = std::make_shared<std::unordered_map<u64, std::string>>(editor->editor_labels());
    for (const model::Actor& actor : doc.actors) {
        const u64 nodeid = static_cast<u64>(actor.nodeid);
        if (!labels->contains(nodeid)) labels->emplace(nodeid, actor_label_of(actor, editor->session().names()).text);
    }
    return labels;
}

ActorLabeler renamed_as(RenameLabels labels) {
    if (!labels) return {};
    return [labels = std::move(labels)](const model::Actor& actor) {
        const auto shown = labels->find(static_cast<u64>(actor.nodeid));
        return shown != labels->end() ? shown->second : std::string();
    };
}

struct ExportSource {
    const model::Document&       document;
    const std::string&           level;
    const std::string&           parent;
    const model::CarriedSet&     carried;
    const std::filesystem::path& corpus;
    const NameTable&             names;
    const model::rules::Edits&   rule_edits;
    kfclvl::EngineLimits         engine_limits;   // by value: EditorSession::engine_limits() returns a temporary
    const script::GraphStore*    graphs;
    const BakeStageInput*        bake{};   // null: stock lighting and reflections ship
    const script::EventRegistry* events{};   // the project's minted events, spelled in the generated scripts
    std::filesystem::path        solved_lighting;   // EditorSession::solved_lighting_file()
    const FileEdits*             file_edits{};   // E5: null ships every JSON file as the game has it
    std::filesystem::path        files_root;     // a Quest level's stage: the level is imported again from it
    const CustomSoundSet*        custom_sounds{};   // null ships no bank of the map's own
    ActorLabeler                 actor_label;    // empty: refusals name actors by their stored names
    bool                         stock_scripts_only{};   // ExportSnapshot::stock_scripts_only
};

ScriptStageInput script_stage_input(const model::Document& doc, const script::GraphStore* graphs, const script::NodeCatalog* catalog,
                                    const std::string& name, const script::EventRegistry* events, const std::filesystem::path& corpus) {
    ScriptStageInput in{&doc, graphs, catalog, name, script_work_dir(), {}, nullptr, {}, script_export_mutant(), events, editor_script_proof()};
    in.game_script = is_game_script;
    if (script::detail::target_set_mutant() != script::detail::TargetSetMutant::ExpandPanelOnly) in.targets = make_target_source(doc, corpus);
    return in;
}

// The graphs this map attaches as programs, checked against the graphs being exported. The caller's
// provider (the Graph panel's) is used when given; every other build, headless ones included, builds
// the session's graphs itself, so no path ships an attached row without its script.
Result<std::vector<CompiledScript>> authored_scripts(const ExportSource& source, const model::Document& doc,
                                                     const std::string& name, const ScriptProvider& scripts, const ExportOptions& options) {
    if (!options.allow_level_owner_script_host) {
        if (Status hosts = verify_script_hosts(doc, source.graphs, name); !hosts.ok()) return diagnostics_of(hosts);
    }
    if (Status named = verify_script_map_name(doc, source.graphs, name, is_game_script); !named.ok()) return diagnostics_of(named);
    if (Status rows = verify_script_rows(doc, source.graphs, name); !rows.ok()) return diagnostics_of(rows);
    const bool attaches =
        source.graphs != nullptr &&
        std::ranges::any_of(script::attached_scripts(doc, *source.graphs, name), [](const script::Attached& a) { return a.graph.has_value(); });
    if (!attaches) return scripts ? scripts(doc, name) : std::vector<CompiledScript>{};
    std::string                why;
    const script::NodeCatalog* catalog = script_catalog(&why);
    if (catalog == nullptr) return std::vector{refusal("SCR.GRAPH.CATALOG_MISSING", "The level's scripts cannot be compiled: " + why)};
    const ScriptStageInput input = script_stage_input(doc, source.graphs, catalog, name, source.events, source.corpus);
    Result<std::vector<CompiledScript>> compiled = options.compiled_scripts ? compile_scripts(input)
                                                   : scripts                ? scripts(doc, name)
                                                                            : build_script_programs(input);
    if (!compiled.has_value()) return compiled;
    if (Status fresh = verify_compiled_scripts(input, compiled.value()); !fresh.ok()) return diagnostics_of(fresh);
    return compiled;
}

std::optional<bool> is_stock_level(const ExportSource& source, std::string_view name) {
    return is_stock_level_hash(source.names, level_hash(name));
}

Diagnostic no_roster(std::string_view name) {
    return refusal("UI.EXPORT.NO_ROSTER",
                   "The level roster (level_names.json) is not loaded, so the editor cannot tell whether " + std::string(name)
                       + " is a level the game ships or your own map, and which files its package must carry.",
                   std::string(name));
}

// The level as the session opened it, imported again from the corpus it was opened from: the
// carried files resolve only while those bytes are unchanged, so a reopened project gets the same.
Result<importers::ImportReport> import_as_opened(const ExportSource& source, model::Document& scratch) {
    model::CommandStack stack(scratch);
    stack.editor().set_level_name(source.level);
    scratch.identity.parent = source.parent.empty() ? IdentityFactory::null_token() : IdentityFactory::mint(source.parent);
    const std::optional<bool> stock = is_stock_level(source, source.level);
    if (!stock) return std::vector{no_roster(source.level)};
    importers::StockLevelSource src{source.corpus, source.level, source.parent};
    src.files_root = source.files_root;
    src.carry_own_files = !*stock;
    src.game_levels = source.names.roster_levels();
    return importers::import_stock_level(scratch, stack, src);
}

// A light still holding the light solver's value (the import wrote it) ships its stock row: the fit only steers the
// editor's own bake, and the game keeps running the stock lights, so an unedited replacement ships no scene file. A light
// the solver added stays out for the same reason until the user changes it: its light is in the baked lighting.
Status restore_stock_light_rows(const ExportSource& source, bool level_is_stock, std::optional<model::Document>& exported) {
    if (!level_is_stock || source.solved_lighting.empty()) return {};
    std::vector<SolvedLighting> shipped = solved_lighting_ever_shipped(source.solved_lighting);
    std::erase_if(shipped, [&](const SolvedLighting& s) { return s.level != source.level || (s.lights.empty() && s.derived.empty()); });
    if (shipped.empty()) return {};
    model::Document                 stock;
    Result<importers::ImportReport> imported = import_as_opened(source, stock);
    if (!imported.has_value()) return Status(diagnostics_of(imported));
    std::vector<std::pair<u32, u32>> held;
    for (const SolvedLighting& s : shipped)
        for (const auto& pair : lights_holding_solved_values(exported ? *exported : source.document, stock, s)) held.push_back(pair);
    if (!held.empty() && !exported) exported.emplace(source.document);
    for (const auto& [at, from] : held) exported->lights[at].row = stock.lights[from].row;
    for (const SolvedLighting& s : shipped) {
        const std::vector<u32> added = untouched_derived_lights(exported ? *exported : source.document, s);
        if (added.empty()) continue;
        if (!exported) exported.emplace(source.document);
        for (auto at = added.rbegin(); at != added.rend(); ++at) exported->lights.erase(exported->lights.begin() + *at);
    }
    return {};
}

// XLEVEL X4: the level's carried scene mesh list and its gpu sidecar become the donor's, every draw pointed at the
// scene rows emit_scene adds for the donor (add_backdrop_source_rows). The stock PVS indexes the mesh rows it
// was traced with, so a grafted level ships the all-visible PVS with the donor's row count (visibility stage).
// The grafted blobs point at `storage`'s records: the donor's size, sha256 and its own name's offsets, which the
// carried stage re-keys to the map's name. The donor's parent is not the map's, so no parent offsets are kept.
Status graft_backdrop(const ExportSource& source, std::vector<model::CarriedBlob>& blobs,
                      std::vector<std::unique_ptr<model::CarriedFile>>& storage) {
    const model::Document&       doc = source.document;
    const model::BackdropSource& backdrop = doc.backdrop_source;
    if (backdrop.level.empty()) return {};
    const auto refused = [&](std::string why) {
        return Status(std::vector{refusal("UI.EXPORT.BACKDROP_SOURCE", "The backdrop of " + backdrop.level + " cannot be exported: " + why)});
    };
    const u64 list_type = level_hash("CGMeshListResourceWin10");
    const u64 gpu_type = 0xE642BFB1ABCF76DFull;
    model::CarriedBlob* header = nullptr;
    model::CarriedBlob* gpu = nullptr;
    for (model::CarriedBlob& b : blobs) {
        if (b.file->name != 0) continue;
        if (static_cast<u64>(b.file->type) == list_type) header = &b;
        if (static_cast<u64>(b.file->type) == gpu_type) gpu = &b;
    }
    if (header == nullptr || gpu == nullptr) return refused("the level carries no scene mesh list to replace.");
    Result<std::shared_ptr<const importers::CorpusResources>> corpus = importers::CorpusResources::shared(source.corpus);
    if (!corpus.has_value()) return refused("the game's level files cannot be read.");
    const auto read = [&](u64 type, std::vector<u8>& out) {
        const std::filesystem::path* path = corpus.value()->find(type, level_hash(backdrop.level));
        if (path == nullptr) return false;
        std::ifstream in(*path, std::ios::binary);
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return static_cast<bool>(in) || in.eof();
    };
    std::vector<u8> donor_header, donor_gpu;
    if (!read(list_type, donor_header) || !read(gpu_type, donor_gpu)) return refused("its files are not in the game's level files.");
    codecs::MeshListReader reader;
    std::string            error;
    if (!reader.decode(donor_header, donor_gpu, error)) return refused("its mesh list does not decode (" + error + ").");
    Result<codecs::SceneResource> scene = codecs::stored_scene_resource(doc);
    if (!scene.has_value()) return refused("the level's scene does not decode.");
    const codecs::BackdropMaterialRows plan =
        codecs::plan_backdrop_source_rows(scene.value().symbols_2832, scene.value().table_2888, backdrop);
    if (!codecs::repoint_meshlist_draws(donor_header, reader.resource(), backdrop, plan)) {
        return refused("its files changed since it was chosen. Choose it again under Level > Backdrop.");
    }
    for (auto [blob, bytes] : {std::pair{header, &donor_header}, std::pair{gpu, &donor_gpu}}) {
        Result<model::Sha256> digest = persist::sha256(*bytes);
        if (!digest.has_value()) return Status(diagnostics_of(digest));
        auto record = std::make_unique<model::CarriedFile>(*blob->file);
        record->size = bytes->size();
        record->sha256 = digest.value();
        record->identity_offsets = importers::find_level_hash(*bytes, level_hash(backdrop.level));
        record->parent_offsets.clear();
        blob->file = record.get();
        blob->bytes = std::move(*bytes);
        storage.push_back(std::move(record));
    }
    return {};
}

// Every stock scene's CBoxTree has one leaf per row of its scene mesh list, and the game culls that list through it:
// with the host's tree over its own rows, a grafted backdrop drew nothing in game. The donor's tree goes with its list.
Status take_donor_box_tree(const ExportSource& source, model::BackdropSource& backdrop) {
    const auto refused = [&](std::string why) {
        return Status(std::vector{refusal("UI.EXPORT.BACKDROP_SOURCE", "The backdrop of " + backdrop.level + " cannot be exported: " + why)});
    };
    Result<std::shared_ptr<const importers::CorpusResources>> corpus = importers::CorpusResources::shared(source.corpus);
    if (!corpus.has_value()) return refused("the game's level files cannot be read.");
    const std::filesystem::path* path = corpus.value()->find(level_hash("CGSceneResourceWin10"), level_hash(backdrop.level));
    if (path == nullptr) return refused("its scene is not in the game's level files.");
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path);
    Result<codecs::SceneResource> scene = bytes.has_value() ? codecs::decode_scene_resource(bytes.value())
                                                            : Result<codecs::SceneResource>(diagnostics_of(bytes));
    if (!scene.has_value()) return refused("its scene does not decode.");
    const std::vector<codecs::SceneBoxNode>& tree = scene.value().box_tree;
    const auto leaves = std::ranges::count_if(tree, [](const codecs::SceneBoxNode& n) { return n.child0 == 0; });
    if (static_cast<u64>(leaves) != backdrop.mesh_rows) {
        return refused("its scene's culling tree does not cover its " + std::to_string(backdrop.mesh_rows) + " mesh rows.");
    }
    backdrop.box_tree.resize(tree.size() * sizeof(codecs::SceneBoxNode));
    std::memcpy(backdrop.box_tree.data(), tree.data(), backdrop.box_tree.size());
    return {};
}

// BACKDROP2: each swapped backdrop piece draws the scene row emit_scene adds for it. The rows are planned from the
// stored scene's tables, as emit_scene plans them.
Status swap_backdrop_materials(const model::Document& doc, std::vector<model::CarriedBlob>& blobs) {
    if (doc.backdrop_materials.empty()) return {};
    const auto refused = [](std::string why) {
        return Status(std::vector{refusal("UI.EXPORT.BACKDROP_MATERIAL", "Swapped backdrop materials cannot be exported: " + why)});
    };
    Result<codecs::SceneResource> scene = codecs::stored_scene_resource(doc);
    if (!scene.has_value()) return refused("the level's scene does not decode.");
    codecs::add_backdrop_source_rows(scene.value(), doc.backdrop_source);
    const auto list_type = static_cast<ResourceTypeHash>(level_hash("CGMeshListResourceWin10"));
    const auto gpu_type = static_cast<ResourceTypeHash>(0xE642BFB1ABCF76DFull);
    model::CarriedBlob* header = nullptr;
    const model::CarriedBlob* gpu = nullptr;
    for (model::CarriedBlob& b : blobs) {
        if (b.file->name != 0) continue;
        if (b.file->type == list_type) header = &b;
        if (b.file->type == gpu_type) gpu = &b;
    }
    codecs::MeshListReader reader;
    std::string            error = "the level carries no scene mesh list";
    if (header == nullptr || gpu == nullptr || !reader.decode(header->bytes, gpu->bytes, error)) return refused(error + ".");
    const codecs::BackdropMaterialRows plan =
        codecs::plan_backdrop_material_rows(scene.value().symbols_2832, scene.value().table_2888, doc.backdrop_materials);
    const std::vector<model::BackdropPiece> unmatched = codecs::swap_meshlist_materials(header->bytes, reader.resource(), plan, doc.backdrop_materials);
    if (!unmatched.empty()) {
        return refused(std::to_string(unmatched.size()) + " swapped piece(s) name no draw of this level's backdrop. Swap them again in Details.");
    }
    return {};
}

// BACKDROP: the Document's hidden backdrop pieces leave the level's carried scene mesh list (the backdrop) undrawn.
Status hide_backdrop_pieces(const model::Document& doc, std::vector<model::CarriedBlob>& blobs) {
    if (doc.hidden_backdrop.empty()) return {};
    const auto list_type = static_cast<ResourceTypeHash>(level_hash("CGMeshListResourceWin10"));
    const auto gpu_type = static_cast<ResourceTypeHash>(0xE642BFB1ABCF76DFull);
    model::CarriedBlob* header = nullptr;
    const model::CarriedBlob* gpu = nullptr;
    for (model::CarriedBlob& b : blobs) {
        if (b.file->name != 0) continue;
        if (b.file->type == list_type) header = &b;
        if (b.file->type == gpu_type) gpu = &b;
    }
    codecs::MeshListReader reader;
    std::string            error = "the level carries no scene mesh list";
    if (header == nullptr || gpu == nullptr || !reader.decode(header->bytes, gpu->bytes, error)) {
        return Status(std::vector{refusal("UI.EXPORT.BACKDROP", "Hidden backdrop pieces cannot be left out: " + error + ".")});
    }
    const std::vector<model::BackdropPiece> unmatched = codecs::hide_meshlist_pieces(header->bytes, reader.resource(), doc.hidden_backdrop);
    if (!unmatched.empty()) {
        return Status(std::vector{refusal("UI.EXPORT.BACKDROP", std::to_string(unmatched.size()) + " hidden backdrop piece(s) name no draw of this "
                                                                    "level's backdrop. Show every backdrop piece again and hide them anew.")});
    }
    return {};
}

// BACKDEL1: the Document's deleted backdrop pieces leave the level: their draws submit nothing and their geometry is
// zeroed in the list's GPU file. `triangles` gets their world triangles first, for the collision stage (BACKDEL2).
std::pair<model::CarriedBlob*, model::CarriedBlob*> scene_mesh_list_blobs(std::vector<model::CarriedBlob>& blobs) {
    const auto list_type = static_cast<ResourceTypeHash>(level_hash("CGMeshListResourceWin10"));
    const auto gpu_type = static_cast<ResourceTypeHash>(0xE642BFB1ABCF76DFull);
    model::CarriedBlob* header = nullptr;
    model::CarriedBlob* gpu = nullptr;
    for (model::CarriedBlob& b : blobs) {
        if (b.file->name != 0) continue;
        if (b.file->type == list_type) header = &b;
        if (b.file->type == gpu_type) gpu = &b;
    }
    return {header, gpu};
}

// BACKSWAP: a level that keeps its stock world and takes another map's backdrop loses its own, collision included.
// Every piece of the carried list, read before graft_backdrop replaces it, goes to the collision stage as a deleted
// piece does. A blank map has no stock collision to lose.
Status replaced_backdrop_triangles(const model::Document& doc, std::vector<model::CarriedBlob>& blobs,
                                   std::vector<std::array<Vec3, 3>>& triangles) {
    if (doc.backdrop_source.level.empty() || codecs::stock_world_removed(doc)) return {};
    const auto [header, gpu] = scene_mesh_list_blobs(blobs);
    codecs::MeshListReader reader;
    std::string            error = "the level carries no scene mesh list";
    if (header == nullptr || gpu == nullptr || !reader.decode(header->bytes, gpu->bytes, error)) {
        return Status(std::vector{refusal("UI.EXPORT.BACKDROP_SOURCE", "The level's own backdrop cannot be replaced: " + error + ".")});
    }
    const codecs::MeshListResource& list = reader.resource();
    std::vector<model::BackdropPiece> own;
    for (u32 row = 0; row < list.meshes.size(); ++row) {
        for (const u32 d : list.distinct_draws(row)) own.push_back({row, list.draws[d].first_index});
    }
    std::ranges::sort(own);
    own.erase(std::unique(own.begin(), own.end()), own.end());
    triangles = codecs::meshlist_piece_triangles(reader, own);
    return {};
}

Status delete_backdrop_pieces(const model::Document& doc, std::vector<model::CarriedBlob>& blobs,
                              std::vector<std::array<Vec3, 3>>& triangles) {
    if (doc.deleted_backdrop.empty()) return {};
    const auto [header, gpu] = scene_mesh_list_blobs(blobs);
    codecs::MeshListReader reader;
    std::string            error = "the level carries no scene mesh list";
    if (header == nullptr || gpu == nullptr || !reader.decode(header->bytes, gpu->bytes, error)) {
        return Status(std::vector{refusal("UI.EXPORT.BACKDROP", "Deleted backdrop pieces cannot be removed: " + error + ".")});
    }
    triangles = codecs::meshlist_piece_triangles(reader, doc.deleted_backdrop);
    const std::vector<model::BackdropPiece> unmatched =
        codecs::delete_meshlist_pieces(header->bytes, gpu->bytes, reader.resource(), doc.deleted_backdrop);
    if (!unmatched.empty()) {
        return Status(std::vector{refusal("UI.EXPORT.BACKDROP", std::to_string(unmatched.size()) + " deleted backdrop piece(s) name no draw "
                                                                    "of this level's backdrop. Restore deleted pieces (Level) and delete them again.")});
    }
    return {};
}

// The session's carried set, or for a stock level whose import report is gone (a reopened project),
// the same set re-derived by importing the level from the corpus into a scratch document.
Result<model::CarriedSet> carried_for_export(const ExportSource& source, bool stock) {
    if (!stock || !source.carried.files.empty()) return source.carried;
    const std::string&              level = source.level;
    model::Document                 scratch;
    Result<importers::ImportReport> imported = import_as_opened(source, scratch);
    if (!imported.has_value()) return diagnostics_of(imported);
    if (imported.value().carried.files.empty()) {
        return std::vector{refusal("UI.EXPORT.NO_CARRIED",
                                   "This level is one the game ships, but the files it carries unchanged could not be found in "
                                   "the game's files, so the map would be incomplete.",
                                   level)};
    }
    return std::move(imported.value().carried);
}


// A custom host family's carried files name each other by level hash: each stock member's hash outside the
// file's own identity and parent slots is re-pointed at that member's copy. The count of links per rename.
std::vector<std::size_t> link_renamed_levels(std::vector<model::CarriedBlob>& blobs,
                                             std::span<const std::pair<std::string, std::string>> renames) {
    std::vector<std::size_t> linked(renames.size());
    if (layer_mutant("skip-level-links") || layer_mutant("unguarded-links")) return linked;
    for (model::CarriedBlob& blob : blobs) {
        const model::CarriedFile& file = *blob.file;
        const auto own_slot = [&](u32 offset) {
            return std::ranges::find(file.identity_offsets, offset) != file.identity_offsets.end()
                   || std::ranges::find(file.parent_offsets, offset) != file.parent_offsets.end();
        };
        for (std::size_t i = 0; i < renames.size(); ++i) {
            const model::LevelToken target = IdentityFactory::mint(renames[i].second);
            for (u32 offset : importers::find_level_hash(blob.bytes, level_hash(renames[i].first))) {
                if (own_slot(offset)) continue;
                blob.links.push_back({offset, target});
                ++linked[i];
            }
        }
    }
    return linked;
}

// The decoded component records name the family by level hash as well: CLODRegionCR's external regions list the
// host's sections, and each section names the host back. Adds the re-pointed values to `linked`, per rename.
void link_renamed_components(model::Document& doc, std::span<const std::pair<std::string, std::string>> renames,
                             std::vector<std::size_t>& linked) {
    if (layer_mutant("skip-level-links") || layer_mutant("unguarded-links")) return;
    std::vector<std::pair<u64, u64>> hashes;
    for (const auto& [stock, copy] : renames) hashes.emplace_back(level_hash(stock), level_hash(copy));
    const auto renamed = [&](u64 value) -> std::optional<std::pair<std::size_t, u64>> {
        for (std::size_t i = 0; i < hashes.size(); ++i) {
            if (hashes[i].first == value) return std::pair(i, hashes[i].second);
        }
        return std::nullopt;
    };
    for (model::Actor& actor : doc.actors) {
        for (model::ComponentInstance& component : actor.components) {
            for (auto& [field, value] : component.fields) {
                if (u64* plain = std::get_if<u64>(&value.v)) {
                    if (const auto to = renamed(*plain)) {
                        *plain = to->second;
                        ++linked[to->first];
                    }
                } else if (Symbol64* symbol = std::get_if<Symbol64>(&value.v)) {
                    if (const auto to = renamed(static_cast<u64>(*symbol))) {
                        *symbol = static_cast<Symbol64>(to->second);
                        ++linked[to->first];
                    }
                } else if (std::vector<u8>* bytes = std::get_if<std::vector<u8>>(&value.v)) {
                    for (std::size_t i = 0; i < hashes.size(); ++i) {
                        for (u32 offset : importers::find_level_hash(*bytes, hashes[i].first)) {
                            std::memcpy(bytes->data() + offset, &hashes[i].second, sizeof(u64));
                            ++linked[i];
                        }
                    }
                }
            }
        }
    }
}

// A stock script a custom host family runs names a stock member by hash. Script-held values change
// only through a recompile, so the copy ships the script recompiled from its lifted graph with the copies' names
// (build_family_copy), which needs a whole lift whose recompile the oracle verified. Any other script refuses the copy.
Diagnostic loader_script_refusal(std::string_view runner, u64 asset, std::string_view stock, std::string_view subject,
                                 std::string_view why = {}) {
    return refusal("UI.EXPORT.HOST_COPY_STOCK_REF",
                   "The host's loader script '" + script_display_name(asset) + "' (run by " + std::string(runner) + ") loads stock sub-levels by name ("
                       + std::string(stock) + ") and isn't editable yet" + (why.empty() ? std::string() : ": " + std::string(why))
                       + ", so a custom copy would load the stock levels. Use \"Replace stock in place\" for now.",
                   std::string(subject));
}

// Nullopt when `lift` is a whole lift with a verified recompile, the one kind a copy may rebuild with its own names.
std::optional<Diagnostic> loader_lift_refusal(const script::StockLift& lift, std::string_view runner, u64 asset, std::string_view stock,
                                              std::string_view subject) {
    if (lift.complete()) return std::nullopt;
    if (stock_lift_needs_compiler(lift)) {
        return refusal("UI.EXPORT.HOST_COPY_NEEDS_COMPILER",
                       "A custom copy rebuilds the host's loader script '" + script_display_name(asset) + "' (run by " + std::string(runner)
                           + ") with the copies' level names in place of " + std::string(stock)
                           + ", and that needs the script compiler.\n\n" + script::script_toolchain_install_help(),
                       std::string(subject));
    }
    return loader_script_refusal(runner, asset, stock, subject, lift.reason);
}

std::vector<std::size_t> find_u32(std::span<const u8> bytes, u32 value) {
    std::vector<std::size_t> offsets;
    if (bytes.size() < sizeof value) return offsets;
    u8 pattern[sizeof value];
    std::memcpy(pattern, &value, sizeof value);
    const u8* const begin = bytes.data();
    const u8* const last = begin + bytes.size() - sizeof value;
    for (const u8* p = begin; p <= last; ++p) {
        p = static_cast<const u8*>(std::memchr(p, pattern[0], static_cast<std::size_t>(last - p) + 1));
        if (p == nullptr) break;
        if (std::memcmp(p, pattern, sizeof pattern) == 0) offsets.push_back(static_cast<std::size_t>(p - begin));
    }
    return offsets;
}

}  // namespace

bool script_names_level(std::span<const u8> dll, u64 level_hash) {
    if (!importers::find_level_hash(dll, level_hash).empty()) return true;
    if (layer_mutant("whole-hash-scan")) return false;
    // Two `mov dword ptr [rsp+disp32], imm32` are 11 bytes each; 64 leaves room for a few interleaved instructions.
    constexpr std::size_t kSplitReach = 64;
    const std::vector<std::size_t> lows = find_u32(dll, static_cast<u32>(level_hash));
    if (lows.empty()) return false;
    const std::vector<std::size_t> highs = find_u32(dll, static_cast<u32>(level_hash >> 32));
    for (std::size_t low : lows) {
        const auto close_high = std::ranges::find_if(highs, [low](std::size_t high) {
            const std::size_t apart = high > low ? high - low : low - high;
            return apart >= sizeof(u32) && apart <= kSplitReach;
        });
        if (close_high != highs.end()) return true;
    }
    return false;
}

namespace {

// The first stock family level other than `self` that `dll` names by hash.
const std::string* other_family_level(std::span<const u8> dll, std::span<const std::pair<std::string, std::string>> renames,
                                      std::string_view self) {
    for (const auto& [stock, copy] : renames) {
        if (stock != self && script_names_level(dll, level_hash(stock))) return &stock;
    }
    return nullptr;
}

// Stock level `stock` of a host family imported from `corpus` under its stock parent, as build_family_copy builds it.
Result<ExportSnapshot> import_family_member(const std::filesystem::path& corpus, const NameTable& names, std::string_view stock) {
    std::string parent;
    if (Result<dist::LevelFamily> family = dist::level_family(level_hash(stock)); family.has_value() && !family.value().parent_chain.empty()) {
        parent = dist::stock_level_name(family.value().parent_chain.front()).value_or(std::string{});
    }
    ExportSnapshot member;
    member.level = std::string(stock);
    member.parent = parent;
    member.corpus = corpus;
    member.names = names;
    model::CommandStack stack(member.document);
    stack.editor().set_level_name(member.level);
    member.document.identity.parent = parent.empty() ? IdentityFactory::null_token() : IdentityFactory::mint(parent);
    importers::StockLevelSource src{corpus, member.level, parent};
    src.game_levels = names.roster_levels();
    Result<importers::ImportReport> imported = importers::import_stock_level(member.document, stack, src);
    if (!imported.has_value()) return diagnostics_of(imported);
    member.carried = std::move(imported.value().carried);
    member.document.identity.self = IdentityFactory::mint(member.level);
    return member;
}

// A loader may name an object this level does not place (b2's names one that b_arena's script rows also name). The
// rebuilt script must pass the game the same id the stock one does, so such a literal keeps the stock id
// (Literal::external) instead of resolving to an actor of the member; the family's copies keep every object's id.
void keep_external_actors(script::AuthoredGraph& graph, const model::Document& member) {
    for (script::GraphNode& n : graph.nodes) {
        for (auto& [port, lit] : n.literals) {
            if (lit.type != script::PinType::Actor || lit.bits == 0 || lit.game_none) continue;
            lit.external = model::find_actor_by_nodeid(member, static_cast<ActorNameHash>(lit.bits)) == nullptr;
        }
    }
}

// build_family_copy's recompile of every stock script `member` runs that names another family level: the verified
// lift, its level names retyped through the graph editor's own literal edit, opened as the copy's graph in place of
// the stock script exactly as the Scripts panel's "Open graph" does. The export then builds it like any graph.
Status recompile_family_loaders(ExportSnapshot& member, const ExportOptions& options) {
    const std::string copy = options.map_name.empty() ? member.level : options.map_name;
    std::unordered_map<u64, u64> renames;
    for (const auto& [stock, renamed] : options.level_renames) renames.emplace(level_hash(stock), level_hash(renamed));
    std::shared_ptr<script::GraphStore> store;
    model::CommandStack stack(member.document);
    for (u64 asset : script::script_assets(member.document)) {
        Result<std::optional<script::LevelScriptDll>> run = script::level_script_dll(member.corpus, asset);
        if (!run.has_value()) return Status(diagnostics_of(run));
        if (!run.value()) continue;
        const std::string* other = other_family_level(run.value()->dll, options.level_renames, member.level);
        if (other == nullptr) continue;   // a script naming only its own level is re-keyed (level_scripts_for_export)
        const script::StockLift lift = lift_stock_script_now(member.corpus, asset);
        if (std::optional<Diagnostic> refused = loader_lift_refusal(lift, member.level, asset, *other, copy)) return Status(std::vector{*refused});
        std::string why;
        const script::NodeCatalog* catalog = script_catalog(&why);
        if (catalog == nullptr) return Status(std::vector{refusal("SCR.GRAPH.CATALOG_MISSING", "The loader script cannot be rebuilt: " + why)});
        Result<script::AuthoredGraph> graph = script::parse_graph(lift.graph);
        if (!graph.has_value()) return Status(diagnostics_of(graph));
        keep_external_actors(graph.value(), member.document);
        std::string text = script::serialize(graph.value());
        if (!layer_mutant("skip-loader-rename")) {
            std::size_t      renamed = 0;
            const script::Edit edit = script::rename_symbol_literals(graph.value(), *catalog, renames, renamed);
            if (!edit.graph) {
                return Status(std::vector{refusal("UI.EXPORT.HOST_COPY_RENAME",
                                                  "The level names in loader script '" + script_display_name(asset) + "' cannot be retyped: " + edit.refusal, copy)});
            }
            text = script::serialize(*edit.graph);
        }
        if (!store) store = std::make_shared<script::GraphStore>();   // a member imported from the corpus has no graphs of its own
        Result<persist::AuthoredCommand> opened = open_stock_graph_text(member.document, store, asset, copy, text);
        if (!opened.has_value()) return Status(diagnostics_of(opened));
        stack.apply(std::move(opened.value().command));
    }
    if (store) member.graphs = std::move(store);
    return Status{};
}

// The first resource or script of a custom host family member that still names a stock member: the scripts it
// ships, and every stock script its rows run.
std::optional<Diagnostic> stock_reference_left(const BuiltMap& built, std::span<const std::pair<std::string, std::string>> renames,
                                               std::string_view name, const model::Document& doc, const std::filesystem::path& corpus) {
    if (layer_mutant("unguarded-links")) return std::nullopt;
    const auto names_stock = [&](std::span<const u8> bytes) -> const std::string* {
        for (const auto& [stock, copy] : renames) {
            if (!importers::find_level_hash(bytes, level_hash(stock)).empty()) return &stock;
        }
        return nullptr;
    };
    const auto script_names_stock = [&](std::span<const u8> dll) -> const std::string* {
        for (const auto& [stock, copy] : renames) {
            if (script_names_level(dll, level_hash(stock))) return &stock;
        }
        return nullptr;
    };
    const auto left = [&](const std::string& stock, const std::string& where) {
        return refusal("UI.EXPORT.HOST_COPY_STOCK_REF",
                       std::string(name) + "'s " + where + " still names the stock level " + stock + ", so the custom copy would load "
                           + "or point back at the stock level. The editor cannot re-point this file yet; choose \"Replace the stock "
                           + "sub-level in place\" in the map's host settings instead.",
                       std::string(name));
    };
    const std::span<const u8> bytes = built.package.bytes();
    std::size_t               cursor = 0;
    for (const Package::IndexEntry& e : built.package.index()) {
        if (const std::string* stock = names_stock(bytes.subspan(cursor, e.bytes))) {
            return left(*stock, "file of type " + id_name(static_cast<u64>(e.type), IdKind::Asset));
        }
        cursor += e.bytes;
    }
    std::set<u64> shipped;
    for (const CompiledScript& script : built.scripts) {
        if (const std::string* stock = script_names_stock(script.bytes())) return left(*stock, "script '" + script_display_name(script.asset) + "'");
        shipped.insert(script.asset);
    }
    for (u64 asset : layer_mutant("unguarded-scripts") ? std::vector<u64>{} : script::script_assets(doc)) {
        if (shipped.contains(asset)) continue;
        Result<std::optional<script::LevelScriptDll>> run = script::level_script_dll(corpus, asset);
        if (!run.has_value()) return run.diagnostics().front();
        if (!run.value()) continue;
        if (const std::string* stock = script_names_stock(run.value()->dll)) return loader_script_refusal(name, asset, *stock, name);
    }
    return std::nullopt;
}

}  // namespace

bool CorpusNames::has(std::string_view type, u64 name) {
    auto [dir, fresh] = dirs_.try_emplace(std::string(type));
    if (fresh) {
        for (const std::filesystem::path& root : roots_) {
            std::error_code ec;
            for (const auto& e : std::filesystem::directory_iterator(root / dir->first, ec)) {
                const std::string stem = echo::path_utf8(e.path().stem());
                const bool hex = stem.size() == 18 && stem[0] == '0' && (stem[1] == 'x' || stem[1] == 'X');
                dir->second.insert(hex ? static_cast<u64>(std::strtoull(stem.c_str() + 2, nullptr, 16)) : static_cast<u64>(rad_hash(stem)));
            }
        }
    }
    return dir->second.contains(name);
}

namespace {

// A model is named by its own name, else by an object that draws it. Runs only while a refusal is worded.
ExportLabels export_labels(const model::Document& doc, const NameTable& names) {
    ExportLabels labels;
    labels.model = [&doc, &names](u64 model) -> std::string {
        if (const std::string_view name = names.lookup(model); !name.empty()) return "model '" + std::string(name) + "'";
        for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
            if (actor->name.empty()) continue;
            // Only what it draws: a row that names no model holds 0, and so does some field of nearly every object.
            const std::vector<importers::DrawnModel> drawn = importers::drawn_models(*actor);
            if (std::ranges::find(drawn, model, &importers::DrawnModel::asset) != drawn.end())
                return "the model of '" + shown_object_name(*actor) + "'";
        }
        return {};
    };
    labels.material = [&names](u64 material) -> std::string {
        const std::string_view name = names.lookup(material);
        return name.empty() ? std::string() : "'" + std::string(name) + "'";
    };
    return labels;
}

std::string capitalized(std::string text) {
    if (!text.empty()) text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    return text;
}

}  // namespace

std::string model_label(const ExportLabels& labels, u64 model) {
    if (perf::mutant("label-hex")) return foundation::planted_text("label-hex", {.value = model});
    std::string named = labels.model ? labels.model(model) : std::string();
    return named.empty() ? id_name(model, IdKind::Model) : named;
}

std::vector<Diagnostic> name_material_notices(std::span<const Diagnostic> found, const model::Document& doc, const ExportLabels& labels,
                                              const StockFileFetch& game_files) {
    static constexpr std::string_view kCarriedLead = "this material was edited on an older version of the game's material";
    static constexpr std::string_view kStaleTintLead = "this material tints a game texture that a game update changed";
    const bool plant_hex = perf::mutant("material-label-hex");
    const auto label = [&](u64 key) -> std::string {
        if (plant_hex) return std::string();
        return labels.material ? labels.material(key) : std::string();
    };
    const auto edit_of = [&](const Diagnostic& d) -> const model::Resource* {
        u64 key = d.subject_id;
        if (key == 0) {
            const std::string_view subject = d.subject;
            const auto parsed = std::from_chars(subject.data(), subject.data() + subject.size(), key, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != subject.data() + subject.size()) return nullptr;
        }
        for (const model::Resource& r : doc.resources) {
            if (static_cast<u64>(r.name) == key && std::holds_alternative<model::MaterialEditBody>(r.body)) return &r;
        }
        return nullptr;
    };
    std::vector<Diagnostic> out;
    out.reserve(found.size());
    std::unordered_set<std::string> tints_named;
    for (const Diagnostic& d : found) {
        const bool carried = d.code == "MAT.BASE.CARRIED" && d.message.starts_with(kCarriedLead);
        const bool stale = d.code == "TEX.TINT.STALE_BASE" && d.message.starts_with(kStaleTintLead);
        const model::Resource* res = carried || stale ? edit_of(d) : nullptr;
        if (res == nullptr) {
            out.push_back(d);
            continue;
        }
        const auto& edit = std::get<model::MaterialEditBody>(res->body);
        std::string material = edit.label && !edit.label->empty() && !plant_hex ? "'" + *edit.label + "'" : label(static_cast<u64>(res->name));
        material = material.empty() ? "this material" : "material " + material;
        const auto add_named = [&](std::string message) {
            Diagnostic named = d;
            named.message = std::move(message);
            out.push_back(std::move(named));
        };
        if (carried) {
            const std::string base = label(static_cast<u64>(edit.base));
            add_named(material + " was edited on an older version of the game's material" + (base.empty() ? "" : " " + base)
                      + d.message.substr(kCarriedLead.size()));
            continue;
        }
        // The stage reports one finding per changed tint of a material; they are named together, in tint order.
        if (!tints_named.insert(d.subject).second) continue;
        const std::size_t before = out.size();
        for (const model::TextureTint& tint : edit.texture_tints) {
            const u64 texture = static_cast<u64>(tint.base_texture);
            std::vector<u8> header;
            std::vector<u8> gpu;
            if (!game_files(static_cast<u64>(rad_hash("cgtextureresourceWin10")), texture, header)) continue;
            if (!game_files(static_cast<u64>(rad_hash("cgtextureresourceWin10gpu")), texture, gpu)) gpu.clear();
            if (bakes::texture_base_sha(header, gpu) == tint.base_sha) continue;
            const std::string name = label(texture);
            add_named(material + " tints the game's texture" + (name.empty() ? "" : " " + name) + ", which a game update changed"
                      + d.message.substr(kStaleTintLead.size()));
        }
        if (out.size() == before) out.push_back(d);
    }
    return out;
}

Result<ModelLoadCheck> check_model_load(u64 model, std::span<const u8> header, std::optional<std::span<const u8>> streaming,
                                        std::span<const u32> si_shaderset_rows, const ResourceAvailable& available,
                                        const ExportLabels& labels) {
    const std::string shown = capitalized(model_label(labels, model));
    const auto refused = [&](std::string code, const std::string& message, const std::string& fix = {}) {
        return Result<ModelLoadCheck>(std::vector{refusal_about(std::move(code),
                                                                shown + ": " + message +
                                                                    " The game would fail to load it, so the map was not written." +
                                                                    (fix.empty() ? "" : " " + fix),
                                                                model, IdKind::Model)});
    };
    Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header);
    if (!facts.has_value()) {
        const Diagnostic& why = facts.diagnostics().front();
        return refused("EXPORT.MODEL.HEADER", "its header does not read back (" + why.code + ": " + why.message + ").");
    }
    ModelLoadCheck check{model, std::move(facts.value()), {}};
    if (check.facts.lightmap != codecs::kModelNoLightMap && !available(kLightMapType, check.facts.lightmap)) {
        return refused("EXPORT.MODEL.LIGHTMAP", "its lightmap field names " + id_name(check.facts.lightmap, IdKind::Asset) +
                                                    ", which is neither -1 (none) nor a lightmap the map or the game provides.");
    }
    for (u64 material : check.facts.materials) {
        if (available(kMaterialType, material)) continue;
        const std::string material_name = labels.material ? labels.material(material) : std::string();
        return refused("EXPORT.MODEL.MATERIAL",
                       "it is drawn with " + (material_name.empty() ? std::string("a material") : "material " + material_name) +
                           " that neither ships with the map nor is one of the game's.",
                       "Re-import the model so its materials come with it, or delete the objects that draw it, then export again.");
    }
    for (u32 rows : si_shaderset_rows) {
        if (rows != check.facts.shadersets) {
            return refused("EXPORT.MODEL.SHADERSET_COUNT", "a static-instance row places it with " + std::to_string(rows) +
                                                               " shaderset rows but the model has " +
                                                               std::to_string(check.facts.shadersets) + ".");
        }
    }
    if (!streaming) return refused("EXPORT.MODEL.STREAMING", "it has no texture-streaming resource under its name.");
    Result<codecs::TextureStreamingResource> ts = codecs::decode_texture_streaming(*streaming);
    if (!ts.has_value() || !codecs::is_model_texture_streaming(ts.value())) {
        return refused("EXPORT.MODEL.STREAMING", "its texture-streaming resource is not a model's.");
    }
    for (const codecs::TextureStreamingScale& s : ts.value().scales) {
        const u64 texture = ts.value().textures[s.texture];
        if (!available(kTextureType, texture)) {
            return refused("EXPORT.MODEL.STREAMING_TEXTURE",
                           "its texture-streaming resource lists texture " + id_name(texture, IdKind::Texture) + ", which is not provided.");
        }
        if (!codecs::is_streamable_scale(s.scale)) {
            return refused("EXPORT.MODEL.STREAMING_SCALE", "its texture-streaming resource gives texture " + id_name(texture, IdKind::Texture) +
                                                               " the scale " + std::to_string(s.scale) +
                                                               ", which keeps the texture at its lowest mip.");
        }
        check.streaming.emplace_back(texture, s.scale);
    }
    return Result<ModelLoadCheck>(std::move(check));
}

namespace {

using ResourceBytes = std::function<std::optional<std::vector<u8>>(std::string_view type, u64 name)>;

// A file of the given type and name in a corpus-shaped tree (<root>/<type>/<name or 0xHEX>.bin).
std::optional<std::vector<u8>> corpus_file(const std::filesystem::path& root, std::string_view type, u64 name) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(root / type, ec)) {
        const std::string stem = echo::path_utf8(e.path().stem());
        const bool is_hex = stem.size() == 18 && stem[0] == '0' && (stem[1] == 'x' || stem[1] == 'X');
        if ((is_hex ? std::strtoull(stem.c_str() + 2, nullptr, 16) : level_hash(stem)) != name) continue;
        std::ifstream in(e.path(), std::ios::binary);
        return std::vector<u8>(std::istreambuf_iterator<char>(in), {});
    }
    return std::nullopt;
}

// EXPORT.SI.LIGHTMAP_PAGE: the engine lights a static model from the CGLightMap page its asset row
// names and the set its instance's word8 names on that page. A page without textures
// draws the model unlit, which is black where the sun does not light statics.
void check_lightmap_pages(const codecs::StaticInstanceResource& si, u64 table, const ResourceBytes& resource,
                          std::vector<Diagnostic>& refusals) {
    const auto refuse = [&](u64 id, IdKind kind, const std::string& why) {
        refusals.push_back(refusal_about("EXPORT.SI.LIGHTMAP_PAGE", why + " The map was not written.", id, kind));
    };
    std::vector<std::array<u64, codecs::kLightMapPageSlots>> pages;
    const bool names_a_page = std::any_of(si.assets.begin(), si.assets.end(),
                                          [](const codecs::StaticInstanceAsset& a) { return a.lightmap_page != codecs::kNoLightmapPage; });
    if (names_a_page) {
        const std::optional<std::vector<u8>> bytes = resource(kLightMapType, table);
        Result<codecs::LightMapResource> map = bytes ? codecs::read_light_map_resource(*bytes)
                                                     : Result<codecs::LightMapResource>(std::vector<Diagnostic>{});
        if (!map.has_value()) {
            refuse(table, IdKind::Asset, "Static-instance table " + id_name(table, IdKind::Asset) +
                                     " names lightmap pages, but the level's CGLightMap is neither shipped nor readable.");
            return;
        }
        pages = std::move(map.value().pages);
    }
    std::map<u64, std::optional<u32>> sets_of_page;   // the AO0 array's slice count: one slice per lightmap set
    for (const codecs::StaticInstanceAsset& a : si.assets) {
        const u64 page = a.lightmap_page;
        if (page == codecs::kNoLightmapPage) continue;
        if (page >= pages.size() || pages[page][0] == codecs::kLightMapNoTexture) {
            refuse(a.model, IdKind::Model, "Model " + id_name(a.model, IdKind::Model) + " reads lightmap page " + std::to_string(page) + ", but the level's " +
                                       std::to_string(pages.size()) +
                                       "-page CGLightMap has no textures there, so it would render unlit (black) in game.");
            continue;
        }
        if (sets_of_page.contains(page)) continue;
        constexpr std::size_t kArraySizeAt = 208;   // texture_resource.hpp: the resource header's array size
        const std::optional<std::vector<u8>> ao0 = resource("cgtextureresourceWin10", pages[page][1]);
        std::optional<u32> sets;   // unknown when a stand-in corpus lacks the stock texture
        if (ao0 && ao0->size() >= kArraySizeAt + 4) std::memcpy(&sets.emplace(), ao0->data() + kArraySizeAt, 4);
        sets_of_page[page] = sets;
    }
    // Stock levels light their statics from one page. A level holding props whose shaders read the other GI
    // k has a second page for them (encode_lighting); the instance row does not name its model, so a lit
    // instance's set is bounded by the largest lit page.
    std::optional<u32> sets = 0;
    for (const auto& [page, page_sets] : sets_of_page) {
        if (!page_sets) {
            sets.reset();
            break;
        }
        sets = std::max(*sets, *page_sets);
    }
    if (!sets) return;
    for (const codecs::StaticInstance& row : si.instances) {
        if (row.word8 == codecs::kNoLightmap || row.word8 < *sets) continue;
        refuse(row.actor, IdKind::Actor, "Static prop " + id_name(row.actor, IdKind::Actor) + " is lit from lightmap set " + std::to_string(row.word8) +
                                     ", but the level's lit page holds " + std::to_string(*sets) + " sets.");
    }
}

}  // namespace

LightmapPageSweep check_extracted_lightmap_pages(std::span<const std::filesystem::path> roots) {
    LightmapPageSweep sweep;
    std::vector<Diagnostic>& refusals = sweep.refusals;
    if (roots.empty()) return sweep;
    const ResourceBytes resource = [&](std::string_view type, u64 name) -> std::optional<std::vector<u8>> {
        for (const std::filesystem::path& root : roots) {
            if (std::optional<std::vector<u8>> found = corpus_file(root, type, name)) return found;
        }
        return std::nullopt;
    };
    const std::filesystem::path tables = roots.front() / kStaticInstanceType;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(tables, ec)) {
        ++sweep.tables;
        std::ifstream in(e.path(), std::ios::binary);
        const std::vector<u8> bytes{std::istreambuf_iterator<char>(in), {}};
        Result<codecs::StaticInstanceResource> si = codecs::decode_static_instance_resource(bytes);
        if (!si.has_value()) {
            refusals.push_back(refusal("EXPORT.MODEL.STATIC_INSTANCES", "The static-instance table " + echo::path_utf8(e.path()) + " cannot be read back."));
            continue;
        }
        const std::string stem = echo::path_utf8(e.path().stem());
        const bool is_hex = stem.size() == 18 && stem[0] == '0' && (stem[1] == 'x' || stem[1] == 'X');
        check_lightmap_pages(si.value(), is_hex ? std::strtoull(stem.c_str() + 2, nullptr, 16) : level_hash(stem), resource, refusals);
    }
    if (sweep.tables == 0) {
        refusals.push_back(refusal("EXPORT.SI.LIGHTMAP_PAGE", "There is no static-instance table under " + echo::path_utf8(tables) +
                                                               ", so no lightmap page was checked."));
    }
    return sweep;
}

Result<std::vector<u64>> instance_model_table_models(std::span<const u8> table) {
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(level_hash("CInstanceModelCRWin10")));
    if (emitter == nullptr) return Result<std::vector<u64>>(std::vector{refusal("EXPORT.MODEL.DYNAMIC_TABLE", "no CInstanceModelCRWin10 emitter")});
    Result<codecs::CrTable> decoded = codecs::decode_cr_table(*emitter, table);
    if (!decoded.has_value()) return Result<std::vector<u64>>(diagnostics_of(decoded));
    Result<std::vector<std::vector<codecs::PoolEntry>>> pools = codecs::pool_entries(*emitter, decoded.value());
    if (!pools.has_value()) return Result<std::vector<u64>>(diagnostics_of(pools));
    if (pools.value().empty()) return Result<std::vector<u64>>(std::vector{refusal("EXPORT.MODEL.DYNAMIC_TABLE", "the table has no asset pool")});
    std::vector<u64> models;
    for (const codecs::PoolEntry& entry : pools.value().front()) {
        if (!entry.empty()) models.push_back(entry.front());
    }
    return Result<std::vector<u64>>(std::move(models));
}

Result<std::vector<ModelLoadCheck>> check_exported_models(const Package& package, const std::filesystem::path& corpus,
                                                          const ExportLabels& labels) {
    const std::span<const u8> bytes = package.bytes();
    std::map<std::pair<u64, u64>, std::span<const u8>> shipped;
    std::size_t cursor = 0;
    for (const Package::IndexEntry& e : package.index()) {
        shipped[{static_cast<u64>(e.type), static_cast<u64>(e.name)}] = bytes.subspan(cursor, e.bytes);
        cursor += e.bytes;
    }
    const ResourceBytes shipped_or_stock = [&](std::string_view type, u64 name) -> std::optional<std::vector<u8>> {
        if (const auto it = shipped.find({level_hash(type), name}); it != shipped.end()) {
            return std::vector<u8>(it->second.begin(), it->second.end());
        }
        return corpus_file(corpus, type, name);
    };
    const u64 model_type = level_hash(kModelType);
    const u64 streaming_type = level_hash(kStreamingType);
    const u64 static_instance_type = level_hash(kStaticInstanceType);

    std::vector<Diagnostic> refusals;
    std::map<u64, std::vector<u32>> placed;
    std::vector<std::span<const u8>> static_instance_tables;
    for (const auto& [key, resource] : shipped) {
        if (key.first != static_instance_type) continue;
        static_instance_tables.push_back(resource);
        Result<codecs::StaticInstanceResource> si = codecs::decode_static_instance_resource(resource);
        if (!si.has_value()) {
            refusals.push_back(refusal("EXPORT.MODEL.STATIC_INSTANCES",
                                       "The exported static-instance table " + id_name(key.second, IdKind::Asset) +
                                           " cannot be read back, so the editor cannot confirm its models load. The map was not written."));
            continue;
        }
        check_lightmap_pages(si.value(), key.second, shipped_or_stock, refusals);
        for (const codecs::StaticInstanceAsset& a : si.value().assets) placed[a.model].push_back(a.shaderset_row_count);
    }
    const std::vector<codecs::DrawnMaterialRow> drawn = codecs::drawn_material_rows(
        static_instance_tables, [&](u64 model) -> std::optional<std::span<const u8>> {
            const auto it = shipped.find({model_type, model});
            if (it == shipped.end()) return std::nullopt;
            return it->second;
        });
    const u64 material_type = level_hash(kMaterialType);
    // Every material the map ships and a model draws must carry what the stock materials drawn
    // with the same shaderset row carry (material_family.hpp); the game's own materials already do.
    // `drawn` is sorted by (model, placing, row), so a model's pairs are one range in today's order.
    const auto check_materials = [&](const ModelLoadCheck& model) {
        const auto first = std::partition_point(drawn.begin(), drawn.end(), [&](const codecs::DrawnMaterialRow& d) { return d.model < model.model; });
        for (auto pair = first; pair != drawn.end() && pair->model == model.model; ++pair) {
            const auto bytes = shipped.find({material_type, pair->material});
            if (bytes == shipped.end()) continue;
            const auto refuse = [&](const std::string& code, const std::string& why) {
                const std::string material_name = labels.material ? labels.material(pair->material) : std::string();
                refusals.push_back(refusal_about(code, "Material " + (material_name.empty() ? id_name(pair->material, IdKind::Material) : material_name) +
                                                           " of " + model_label(labels, model.model) + ": " + why + " The map was not written.",
                                                 pair->material, IdKind::Material));
            };
            const codecs::MaterialFamily* family = codecs::material_family(pair->shaderset, pair->element);
            codecs::MaterialReader reader;
            std::string error;
            if (family == nullptr) {
                refuse("EXPORT.MODEL.MATERIAL_ROW", "it is drawn with shaderset row " + id_name(pair->shaderset, IdKind::Shaderset) + "/" + std::to_string(pair->element) +
                                                        ", which no stock material is drawn with, so nothing says what it must carry.");
            } else if (!reader.decode(std::vector<u8>(bytes->second.begin(), bytes->second.end()), error)) {
                refuse("EXPORT.MODEL.MATERIAL_CONSTANTS", "it does not read back (" + error + ").");
            } else if (std::optional<codecs::MaterialRefusal> why = codecs::material_constants_refusal(reader.resource(), *family)) {
                refuse(why->code, why->message);
            }
        }
    };

    CorpusNames names({corpus});
    const ResourceAvailable available = [&](std::string_view type, u64 name) {
        return shipped.contains({level_hash(type), name}) || names.has(type, name);
    };
    // A movable object whose model the map does not ship and the game lacks crashes the load (L20).
    std::set<u64> dynamic;
    const u64 dynamic_table_type = level_hash("CInstanceModelCRWin10");
    for (const auto& [key, resource] : shipped) {
        if (key.first != dynamic_table_type) continue;
        Result<std::vector<u64>> models = instance_model_table_models(resource);
        if (!models.has_value()) {
            refusals.push_back(refusal("EXPORT.MODEL.DYNAMIC_TABLE",
                                       "The exported CInstanceModelCRWin10 table cannot be read back, so the editor cannot confirm that "
                                       "every movable object's model loads. The map was not written."));
            continue;
        }
        for (const u64 model : models.value()) {
            dynamic.insert(model);
            if (available(kModelType, model)) continue;
            refusals.push_back(refusal_about("EXPORT.MODEL.DYNAMIC_MISSING",
                                       (model == 0 ? std::string("A moving object has no model.")
                                                   : "A moving object can't be exported: " + model_label(labels, model) + " is missing.") +
                                           " The game would crash loading this map, so it was not written. Delete the object and add it "
                                           "again, then export.",
                                       model, IdKind::Model));
        }
    }
    const std::vector<u32> no_static_rows;
    std::vector<ModelLoadCheck> checked;
    for (const auto& [key, header] : shipped) {
        if (key.first != model_type) continue;
        const bool drawn_dynamic = dynamic.contains(key.second);
        const auto rows = placed.find(key.second);
        if (drawn_dynamic && rows != placed.end()) {
            refusals.push_back(refusal_about("EXPORT.MODEL.MOVABLE_AND_STATIC",
                                       capitalized(model_label(labels, key.second)) + " is drawn both by a movable object and by a static one. The game "
                                           "builds the two kinds differently, so one model cannot be both. The map was not written.",
                                       key.second, IdKind::Model));
            continue;
        }
        if (rows == placed.end() && !drawn_dynamic) {
            refusals.push_back(refusal_about("EXPORT.MODEL.NOT_PLACED",
                                       capitalized(model_label(labels, key.second)) +
                                           " ships with the map but no static-instance row places it, so nothing says how many "
                                           "shaderset rows it draws with. The map was not written.",
                                       key.second, IdKind::Model));
            continue;
        }
        const auto ts = shipped.find({streaming_type, key.second});
        Result<ModelLoadCheck> check = check_model_load(
            key.second, header, ts == shipped.end() ? std::nullopt : std::optional<std::span<const u8>>(ts->second),
            rows == placed.end() ? std::span<const u32>(no_static_rows) : std::span<const u32>(rows->second), available, labels);
        if (!check.has_value()) refusals.insert(refusals.end(), check.diagnostics().begin(), check.diagnostics().end());
        else if (drawn_dynamic && !check.value().facts.dynamic_instanced) {
            refusals.push_back(refusal_about("EXPORT.MODEL.MOVABLE_CLASS",
                                       capitalized(model_label(labels, key.second)) + " is drawn by a movable object but is built as a static one. The "
                                           "game would fail to load it, so the map was not written.",
                                       key.second, IdKind::Model));
        } else if (drawn_dynamic && std::ranges::any_of(check.value().facts.shaderset_rows, [&](const auto& row) {
                       return !available("CGShaderSetResourceWin10", row.first);
                   })) {
            refusals.push_back(refusal_about("EXPORT.MODEL.MOVABLE_SHADERSET",
                                       capitalized(model_label(labels, key.second)) + " is drawn by a movable object, which takes its shaders from the "
                                           "model's own rows, and a row names a shaderset neither the map nor the game provides. The map "
                                           "was not written.",
                                       key.second, IdKind::Model));
        } else {
            check_materials(check.value());
            checked.push_back(std::move(check.value()));
        }
    }
    // A placed model the map does not ship is the game's own: Load finds it by name in the game's
    // files, and every model there passes check_model_load (load_list_stock_export's control).
    for (const auto& [model, rows] : placed) {
        if (shipped.contains({model_type, model}) || names.has(kModelType, model)) continue;
        refusals.push_back(refusal_about("EXPORT.MODEL.NOT_PROVIDED",
                                   capitalized(model_label(labels, model)) +
                                       " is placed by a static-instance row, but it neither ships with the map nor is one of "
                                       "the game's models, so the game cannot load it. The map was not written. Re-import the model, or delete "
                                       "the objects that place it, then export again.",
                                   model, IdKind::Model));
    }
    if (!refusals.empty()) return refusals;
    return Result<std::vector<ModelLoadCheck>>(std::move(checked));
}

std::vector<dist::PlayEvent> PlayMonitor::poll() {
    if (!watch_) return {};
    return watch_->poll();
}

bool PlayMonitor::running() const { return watch_ && watch_->process().running(); }

bool PlayMonitor::killed_for_network() const { return watch_ && watch_->killed_for_network(); }
bool PlayMonitor::network_guarded() const { return watch_ && watch_->network_guarded(); }

bool PlayMonitor::stop() { return !watch_ || watch_->process().kill(); }

void PlayMonitor::watch(dist::PlayWatch watch) { watch_.emplace(std::move(watch)); }

namespace {

// Read from the roster: the open project's family overlay re-parents the very level being copied.
bool loads_level(u64 parent, u64 level) {
    if (parent == level) return true;
    const std::optional<std::vector<u64>> chain = dist::stock_parent_chain(parent);
    return chain && std::ranges::find(*chain, level) != chain->end();
}

// A copy under its own source level (or under a level that loads it) streams the stock level in next to the
// copy and neither finishes loading. The copy belongs where its source sits: the source's stock parent.
std::optional<std::string> standalone_parent(std::string_view parent, std::string_view level, std::string_view name, bool level_is_stock) {
    if (name == level || !level_is_stock || parent.empty() || !loads_level(level_hash(parent), level_hash(level))) return std::nullopt;
    const std::optional<std::vector<u64>> chain = dist::stock_parent_chain(level_hash(level));
    if (!chain) return std::nullopt;
    if (chain->empty()) return std::string{};
    return dist::stock_level_name(chain->front());
}

std::string ancestor_outside_family(std::string_view level, std::span<const std::pair<std::string, std::string>> renames) {
    const std::optional<std::vector<u64>> chain = dist::stock_parent_chain(level_hash(level));
    if (!chain) return {};
    for (u64 up : *chain) {
        const std::optional<std::string> name = dist::stock_level_name(up);
        if (!name) return {};
        if (std::ranges::none_of(renames, [&](const auto& r) { return r.first == *name; })) return *name;
    }
    return {};
}

// What the export's first steps leave for the long ones.
struct PreparedMap {
    bool                                             level_is_stock{}, replaces_stock{};
    std::optional<std::string>                       own_parent;
    model::CarriedSet                                carried;         // blobs point into it
    std::vector<std::unique_ptr<model::CarriedFile>> grafted_files;   // and into these
    std::vector<model::CarriedBlob>                  blobs;
    std::vector<std::array<Vec3, 3>>                 deleted_backdrop;
    std::vector<std::size_t>                         linked;     // per ExportOptions::level_renames
    std::optional<model::Document>                   exported;   // unset: the source's document ships as it is
    std::vector<u64>                                 stock_registered;
    std::vector<RulesRow>                            rule_rows;
    std::vector<std::pair<u64, u64>>                 shipped, withdrawn;
    std::vector<Diagnostic>                          unplaced_notes, owner_notes, rules_notes;
};

// Every step before the scripts are compiled. Check map runs it too (export_refusals), so what refuses here shows there.
Result<PreparedMap> prepare_map(const ExportSource& source, const ExportOptions& options) {
    const std::string& level = source.level;
    const std::string  name = options.map_name.empty() ? level : options.map_name;
    if (source.corpus.empty() && !source.names.knows(level_hash(level))) {
        return std::vector{refusal("UI.EXPORT.NO_CORPUS",
                                   "The game's level files are not set, so the editor cannot tell whether this level is one the "
                                   "game ships and which files it must carry.",
                                   level)};
    }
    const std::optional<bool> stock_level = is_stock_level(source, level);
    // A stock name replaces that level; the writer refuses it without the acknowledgement (R4).
    const std::optional<bool> stock_name = is_stock_level(source, name);
    if (!stock_level) return std::vector{no_roster(level)};
    if (!stock_name) return std::vector{no_roster(name)};
    const bool level_is_stock = *stock_level;
    const bool replaces_stock = *stock_name;
    const std::optional<std::string> own_parent = standalone_parent(source.parent, level, name, level_is_stock);
    const std::string&               parent = own_parent ? *own_parent : source.parent;

    Result<model::CarriedSet> carried = carried_for_export(source, level_is_stock);
    if (!carried.has_value()) return diagnostics_of(carried);
    Result<std::vector<model::CarriedBlob>> blobs = persist::resolve_carried(carried.value(), source.corpus);
    if (!blobs.has_value()) return diagnostics_of(blobs);
    std::vector<std::array<Vec3, 3>> replaced_backdrop;
    if (Status replaced = replaced_backdrop_triangles(source.document, blobs.value(), replaced_backdrop); !replaced.ok()) {
        return diagnostics_of(replaced);
    }
    std::vector<std::unique_ptr<model::CarriedFile>> grafted_files;
    if (Status grafted = graft_backdrop(source, blobs.value(), grafted_files); !grafted.ok()) return diagnostics_of(grafted);
    if (Status swapped = swap_backdrop_materials(source.document, blobs.value()); !swapped.ok()) return diagnostics_of(swapped);
    // Before hiding: a hidden piece's zeroed draw would hide its index range from the delete.
    std::vector<std::array<Vec3, 3>> deleted_backdrop;
    if (Status deleted = delete_backdrop_pieces(source.document, blobs.value(), deleted_backdrop); !deleted.ok()) {
        return diagnostics_of(deleted);
    }
    deleted_backdrop.insert(deleted_backdrop.end(), replaced_backdrop.begin(), replaced_backdrop.end());
    if (Status hidden = hide_backdrop_pieces(source.document, blobs.value()); !hidden.ok()) return diagnostics_of(hidden);
    std::vector<std::size_t> linked = link_renamed_levels(blobs.value(), options.level_renames);
    std::optional<model::Document> renamed_doc;
    if (!options.level_renames.empty()) {
        renamed_doc.emplace(source.document);
        link_renamed_components(*renamed_doc, options.level_renames, linked);
    }
    Result<std::optional<model::Document>> pruned =
        importers::without_unplaced_models(renamed_doc ? *renamed_doc : source.document, blobs.value());
    if (!pruned.has_value()) return diagnostics_of(pruned);
    const std::vector<Diagnostic> unplaced_notes(pruned.diagnostics().begin(), pruned.diagnostics().end());
    std::optional<model::Document> exported = pruned.value() ? std::move(pruned.value()) : std::move(renamed_doc);
    if (Status restored = restore_stock_light_rows(source, level_is_stock, exported); !restored.ok()) return diagnostics_of(restored);
    if (!source.document.backdrop_source.level.empty()) {
        if (!exported) exported.emplace(source.document);
        if (Status tree = take_donor_box_tree(source, exported->backdrop_source); !tree.ok()) return diagnostics_of(tree);
    }
    const auto document = [&]() -> const model::Document& { return exported ? *exported : source.document; };

    Result<std::vector<u64>> stock_registered = stock_json_configs(source.corpus, parent);
    if (!stock_registered.has_value()) return diagnostics_of(stock_registered);

    if (carries_balance_list(blobs.value())) {
        return std::vector{refusal("RULES.EXPORT.LIST_CARRIED",
                                   "The list of rules files of '" + parent + "' could not be read when the level was opened, so "
                                   "it was kept exactly as the game ships it. The editor cannot check that list or point it at "
                                   "this map's own rules, and a map exported without them would play by other rules. If the "
                                   "level was opened by an older editor, open '" + parent + "' again from the game folder; "
                                   "otherwise please report it.")};
    }
    // A combat map under a new name re-points the balance list's settings entry to its own file.
    std::vector<EditedRulesText> edited_texts;
    if (source.file_edits != nullptr) {
        for (const auto& [hash, edit] : *source.file_edits) edited_texts.push_back({hash, edit.body});
    }
    std::vector<Diagnostic> rules_notes;
    Result<std::vector<RulesRow>> rule_rows =
        export_rules(document(), source.rule_edits, source.corpus, level, name, level_is_stock, source.names, edited_texts, &rules_notes);
    if (!rule_rows.has_value()) return diagnostics_of(rule_rows);
    if (source.file_edits != nullptr) {
        Status files = apply_file_edits(rule_rows.value(), *source.file_edits, document(), source.corpus, level);
        if (!files.ok()) return diagnostics_of(files);
    }
    for (const RulesRow& row : rule_rows.value()) {
        if (!row.relisted) continue;
        if (!exported) exported.emplace(source.document);
        Status relisted = relist_settings_file(*exported, row.replaces, row.name);
        if (!relisted.ok()) return diagnostics_of(relisted);
    }

    // The game finds a settings file only through a CJsonConfigCR row of a loaded level, and loads
    // it only through a load list: global_mp does both for the stock files, the map for its own.
    const u64 json_type = level_hash(codecs::kJsonResourceType);
    std::vector<std::pair<u64, u64>> shipped;
    std::vector<std::pair<u64, u64>> withdrawn;
    // A settings-file copy (Make my copy) is registered by the objects' own CJsonConfigCR rows: it needs only its load-list entry.
    const std::vector<u64> registered_by_objects = codecs::json_config_assets(document());
    std::vector<Diagnostic> owner_notes;
    for (const RulesRow& row : rule_rows.value()) {
        if (row.type != json_type || row.role != dist::RowRole::Add) continue;
        if (std::ranges::find(registered_by_objects, row.name) != registered_by_objects.end()) {
            shipped.emplace_back(json_type, row.name);
            continue;
        }
        if (!exported) exported.emplace(source.document);
        Result<ActorId> owner = rules_owner(*exported);
        if (!owner.has_value()) return diagnostics_of(owner);
        if (owner_notes.empty()) owner_notes = diagnostics_of(owner);
        Result<std::vector<u8>> donor =
            fs_bytes::read_all_bytes(source.corpus / codecs::kJsonConfigType / "r14_glb_global_mp.bin");
        if (!donor.has_value()) {
            return std::vector{refusal("RULES.EXPORT.NO_JSONCONFIG",
                                       "The game's global_mp CJsonConfigCR file is not in the level files, so this map's own "
                                       "rules file cannot be registered the way the game registers its own. Set the game folder in "
                                       "Settings > Game so the editor reads the game files again, then export again.")};
        }
        Status registered = codecs::register_json_config(*exported, row.name, row.replaces, owner.value(), donor.value());
        if (!registered.ok()) return diagnostics_of(registered);
        shipped.emplace_back(json_type, row.name);
        if (row.replaces != 0) withdrawn.emplace_back(json_type, row.replaces);
    }
    // A listed settings file the game ships but no loaded level registers (a kit's or another level's list entry)
    // is registered by the map the way it registers its own, instead of the export refusing RULES.EXPORT.UNREGISTERED.
    if (const std::vector<u64> rules_files = read_balance_list(document()); !rules_files.empty()) {
        std::vector<u64> registered = codecs::json_config_assets(document());
        registered.insert(registered.end(), stock_registered.value().begin(), stock_registered.value().end());
        const std::vector<u64> adopted = registrable_rules_files(rules_files, registered, source.corpus);
        if (!adopted.empty()) {
            if (!exported) exported.emplace(source.document);
            Result<ActorId> owner = rules_owner(*exported);
            if (!owner.has_value()) return diagnostics_of(owner);
            if (owner_notes.empty()) owner_notes = diagnostics_of(owner);
            Result<std::vector<u8>> donor =
                fs_bytes::read_all_bytes(source.corpus / codecs::kJsonConfigType / "r14_glb_global_mp.bin");
            if (!donor.has_value()) {
                return std::vector{refusal("RULES.EXPORT.NO_JSONCONFIG",
                                           "The game's global_mp CJsonConfigCR file is not in the level files, so the settings "
                                           "files the level's rules list names cannot be registered.")};
            }
            for (const u64 file : adopted) {
                Status registered_one = codecs::register_json_config(*exported, file, 0, owner.value(), donor.value());
                if (!registered_one.ok()) return diagnostics_of(registered_one);
                shipped.emplace_back(json_type, file);
                rules_notes.push_back(about(Severity::Info, "RULES.EXPORT.REGISTERED",
                                            "The level's rules list names the game's settings file " + id_name(file, IdKind::Asset)
                                                + ", which no level the map loads registers, so the map registers it itself.",
                                            file, IdKind::Asset));
            }
        }
    }

    if (Status checked = model::validate(document()); !checked.ok()) return diagnostics_of(checked);

    PreparedMap out;
    out.level_is_stock = level_is_stock;
    out.replaces_stock = replaces_stock;
    out.own_parent = own_parent;
    out.carried = std::move(carried.value());
    out.grafted_files = std::move(grafted_files);
    out.blobs = std::move(blobs.value());
    out.deleted_backdrop = std::move(deleted_backdrop);
    out.linked = std::move(linked);
    out.exported = std::move(exported);
    out.stock_registered = std::move(stock_registered.value());
    out.rule_rows = std::move(rule_rows.value());
    out.shipped = std::move(shipped);
    out.withdrawn = std::move(withdrawn);
    out.unplaced_notes = unplaced_notes;
    out.owner_notes = std::move(owner_notes);
    out.rules_notes = std::move(rules_notes);
    return Result<PreparedMap>(std::move(out));
}

Result<BuiltMap> build_from(const ExportSource& source, const ExportOptions& options, std::string_view author,
                            const ScriptProvider& scripts = {}) {
    Result<PreparedMap> prepared = prepare_map(source, options);
    if (!prepared.has_value()) return diagnostics_of(prepared);
    PreparedMap&                               ready = prepared.value();
    const std::string&                         level = source.level;
    const std::string                          name = options.map_name.empty() ? level : options.map_name;
    const bool                                 level_is_stock = ready.level_is_stock;
    const std::optional<std::string>&          own_parent = ready.own_parent;
    const std::string&                         parent = own_parent ? *own_parent : source.parent;
    std::vector<model::CarriedBlob>&           blobs = ready.blobs;
    std::optional<model::Document>&            exported = ready.exported;
    std::vector<std::pair<u64, u64>>&          shipped = ready.shipped;
    std::vector<std::pair<u64, u64>>&          withdrawn = ready.withdrawn;
    const auto document = [&]() -> const model::Document& { return exported ? *exported : source.document; };
    // A must-link no carried file names may still be started by a script the copy ships (a verified rebuild with the
    // copies' names); that is only known once the scripts are compiled, below.
    const std::string* unlinked_copy = nullptr;
    for (std::size_t i = 0; i < options.level_renames.size(); ++i) {
        if (options.level_renames[i].first == options.must_link && ready.linked[i] == 0) unlinked_copy = &options.level_renames[i].second;
    }

    // What the level's rows referenced as opened already loads, so only an edit's references are
    // load-list candidates.
    std::vector<u64> opened_values;
    std::vector<u64> opened_scripts;
    std::vector<u32> opened_sounds;
    const auto archive_type = static_cast<ResourceTypeHash>(level_hash(registry::kArchiveType));
    if (std::any_of(blobs.begin(), blobs.end(), [&](const model::CarriedBlob& b) { return b.file->type == archive_type; })) {
        model::Document                 opened;
        Result<importers::ImportReport> reimported = import_as_opened(source, opened);
        if (!reimported.has_value()) return diagnostics_of(reimported);
        opened_values = importers::row_values(opened);
        opened_scripts = script::script_assets(opened);
        opened_sounds = component_sound_events(opened);
    }

    // The map's own graphs compile before the load list is extended: like every stock script, each
    // ships a CScriptResource stub and a load-list entry beside its DLL.
    Result<std::vector<CompiledScript>> authored = authored_scripts(source, document(), name, scripts, options);
    if (!authored.has_value()) return diagnostics_of(authored);
    for (const CompiledScript& c : authored.value()) shipped.emplace_back(script::kScriptResourceType, c.asset);

    // Under a new name a script that names the level would act on it (dyson's room list unloads the
    // renamed level): the map ships a re-keyed copy and its rows and load list name the copy. A
    // reopened map's own scripts ship again as they are.
    Result<std::vector<script::ShippedScript>> level_scripts =
        source.stock_scripts_only ? std::vector<script::ShippedScript>{}
                                  : script::level_scripts_for_export(document(), source.corpus, level, name, {}, options.level_renames);
    if (!level_scripts.has_value()) return diagnostics_of(level_scripts);
    // The project's script constant edits patch the DLL the rows run; a stock script ships as a map-scoped
    // copy, which the loop below re-points the rows to.
    if (Status edits = script::apply_script_const_edits(document(), source.corpus, name, level_scripts.value()); !edits.ok())
        return diagnostics_of(edits);
    // X1c: every script the project holds structural edits for ships with its next_node patched.
    if (const auto edited = script::ship_stock_graph_edits(document(), source.corpus, name, level_scripts.value());
        !edited.has_value())
        return diagnostics_of(edited);
    // Redirect / Disable / Replace on a button panel: its own scripts ship with it muted, and a copy answering it runs
    // the action it takes now.
    Result<std::vector<script::ButtonCopyScript>> action_scripts =
        script::apply_button_actions(source.document, source.corpus, name, level_scripts.value());
    if (!action_scripts.has_value()) return diagnostics_of(action_scripts);
    // A stock script switched off for this map leaves the load list with its last row.
    const std::vector<u64> running = script::script_assets(document());
    for (const u64 asset : opened_scripts) {
        if (!std::binary_search(running.begin(), running.end(), asset)) withdrawn.emplace_back(script::kScriptResourceType, asset);
    }
    std::unordered_map<u64, u64> repoint;
    for (const script::ShippedScript& s : level_scripts.value()) {
        shipped.emplace_back(script::kScriptResourceType, s.asset);
        if (s.asset == s.source_asset) continue;
        repoint.emplace(s.source_asset, s.asset);
        withdrawn.emplace_back(script::kScriptResourceType, s.source_asset);
    }
    Result<std::vector<OpenedProgram>> programs = opened_programs(document(), source.files_root, level, name, options.level_renames);
    if (!programs.has_value()) return diagnostics_of(programs);
    for (const OpenedProgram& p : programs.value()) {
        shipped.emplace_back(script::kScriptResourceType, p.asset);
        if (p.asset == p.source_asset) continue;
        repoint.emplace(p.source_asset, p.asset);
        withdrawn.emplace_back(script::kScriptResourceType, p.source_asset);
    }
    if (!repoint.empty()) {
        if (!exported) exported.emplace(source.document);
        script::repoint_script_rows(*exported, repoint);
    }
    // A button copied onto a screen runs its donor's action ("Same as donor"): a renamed copy of each script answering
    // the donor ships beside it, run by a row next to each of that script's rows.
    Result<std::vector<script::ButtonCopyScript>> button_scripts =
        source.stock_scripts_only ? std::vector<script::ButtonCopyScript>{}
                                  : script::button_copy_scripts(source.document, source.corpus, name, level_scripts.value());
    if (!button_scripts.has_value()) return diagnostics_of(button_scripts);
    for (script::ButtonCopyScript& b : action_scripts.value()) button_scripts.value().push_back(std::move(b));
    if (!button_scripts.value().empty()) {
        if (!exported) exported.emplace(source.document);
        const model::Document& rows_doc = *exported;
        script::add_button_copy_rows(*exported, button_scripts.value(), repoint,
                                     [&](u64 canvas) { return persist::actors_showing(rows_doc, canvas); });
        for (const script::ButtonCopyScript& b : button_scripts.value()) shipped.emplace_back(script::kScriptResourceType, b.asset);
    }
    if (script::deleted_actor_refs(document()) != 0) {
        if (!exported) exported.emplace(source.document);
        script::retarget_deleted_actor_refs(*exported);
    }
    // An edited screen ships as its actor's own canvas copy, which that actor's CCanvasUICR already names
    // (persist::author_actor_canvas_edits); every other actor keeps the stock canvas.
    Result<std::vector<EditedCanvas>> canvases =
        edited_canvas_copies(document(), source.corpus, persist::shown_canvases(document()), options.canvas_mutant);
    if (!canvases.has_value()) return diagnostics_of(canvases);
    for (const EditedCanvas& c : canvases.value()) shipped.emplace_back(canvas_resource_type(), c.asset);
    // A canvas edited under its stock id (a game menu) keeps that key and ships as an override row. It stays off the
    // load list: whatever level already loads it is served the map's bytes.
    Result<std::vector<EditedCanvas>> stock_canvases = edited_stock_canvases(document(), source.corpus, options.canvas_mutant);
    if (!stock_canvases.has_value()) return diagnostics_of(stock_canvases);

    // A blank map never ships the volumes of the world it removed: with no baked ones it takes sky-only volumes.
    const BakeStageInput* bake = source.bake;
    std::optional<BakeStageInput> with_sky;
    std::optional<Diagnostic> sky_note;
    const bool baked_volumes = bake != nullptr && bake->bake.lighting && !bake->bake.lighting->irradiance_block.empty();
    if (codecs::stock_world_removed(document()) && !baked_volumes) {
        Result<std::shared_ptr<const bakes::LightingArtifacts>> sky =
            blank_map_sky_volumes(document(), level, source.corpus, source.carried);
        if (!sky.ok()) return diagnostics_of(sky);
        with_sky = bake != nullptr ? *bake : BakeStageInput{};
        with_sky->sky_volumes = std::move(sky.value());
        bake = &*with_sky;
        sky_note = Diagnostic{Severity::Warning, "BAKE.VOLUMES_SKY", blank_sky_volumes_text(bake->bake.lighting != nullptr), name, {}};
    }

    // A bake's new files load only through the load list; the stock ids it replaced leave it.
    if (bake != nullptr) {
        const BakeLoadListRows rows = bake_load_list_rows(*bake);
        shipped.insert(shipped.end(), rows.add.begin(), rows.add.end());
        withdrawn.insert(withdrawn.end(), rows.drop.begin(), rows.drop.end());
        Result<std::vector<std::pair<u64, u64>>> stale = stale_baked_files(document(), blobs, *bake);
        if (!stale.has_value()) return diagnostics_of(stale);
        withdrawn.insert(withdrawn.end(), stale.value().begin(), stale.value().end());
    }

    // VZ9: a level with no PVS of its own gets one at export (EmitVisibility), named after the level; the game
    // loads it only through the load list, as every stock level lists its own.
    const bool has_load_list = std::ranges::any_of(blobs, [&](const model::CarriedBlob& b) { return b.file->type == archive_type; });
    if (has_load_list && vis_ships_new_pvs(document())) shipped.emplace_back(level_hash(codecs::visibility_emitter().type_name), level_hash(level));

    // A movable's own collision body loads only through the load list, as every stock "~instance_phys" file does.
    for (const MovableBody& m : movable_bodies(document())) shipped.emplace_back(static_cast<u64>(codecs::physics_emitter().type), m.name);

    if (has_load_list) {
        const StockFileFetch game_file = [&](u64 type, u64 key, std::vector<u8>& out) { return dist::read_corpus_file(source.corpus, type, key, out); };
        std::ranges::copy(movable_material_files(document(), game_file), std::back_inserter(shipped));
    }

    // The project's imported sounds ship as the map's own bank, which the game loads only through the load list.
    std::optional<CustomBank> custom_bank;
    if (source.custom_sounds != nullptr) {
        Result<std::optional<CustomBank>> bank = build_custom_bank(*source.custom_sounds);
        if (!bank.has_value()) return diagnostics_of(bank);
        custom_bank = std::move(bank.value());
    }
    std::vector<u32> covered_sounds = opened_sounds;
    std::vector<Diagnostic> custom_sound_notes;
    if (custom_bank) {
        shipped.emplace_back(nevrmap::kTypeSoundBank, custom_bank->name);
        covered_sounds.insert(covered_sounds.end(), custom_bank->events.begin(), custom_bank->events.end());
        std::ranges::sort(covered_sounds);
        covered_sounds.erase(std::unique(covered_sounds.begin(), covered_sounds.end()), covered_sounds.end());
        if (!has_load_list) {
            custom_sound_notes.push_back({Severity::Warning, "UI.EXPORT.CUSTOM_SOUND_UNLISTED",
                                          name + " has no load list, so the game would not load the project's own sounds; they stay silent "
                                                 "in this map.",
                                          name, {}});
        }
    }

    // A sound picked from another level plays only if the load list names the bank it lives in.
    std::vector<Diagnostic> sound_notes = list_picked_sound_banks(document(), source.graphs, name, parent, source.names, covered_sounds,
                                                                  source.corpus, blobs, shipped);
    std::ranges::move(custom_sound_notes, std::back_inserter(sound_notes));

    // A prop placed from another level loads only if the level's load list names its files.
    std::unique_ptr<model::CarriedFile> load_list;
    Result<importers::LoadListReport> listed = importers::extend_load_list(
        blobs, load_list, document(), source.corpus, level, parent, opened_values, shipped, withdrawn);
    if (!listed.has_value()) return diagnostics_of(listed);

    if (const std::vector<u64> rules_files = read_balance_list(document()); !rules_files.empty()) {
        const std::vector<u64> map_registered = codecs::json_config_assets(document());
        std::vector<u64> registered = map_registered;
        registered.insert(registered.end(), ready.stock_registered.begin(), ready.stock_registered.end());
        std::vector<Diagnostic> unregistered = unregistered_rules_files(rules_files, registered);
        if (!unregistered.empty()) return unregistered;
        const std::string_view sources[] = {level, parent};
        std::vector<Diagnostic> no_settings = missing_level_settings(rules_files, sources, name, name == level && level_is_stock,
                                                                     ready.rule_rows, map_registered);
        if (!no_settings.empty()) return no_settings;
    }

    // Under a new name the Document's own identity is that name, and X7's carried stage re-keys
    // every carried file to it.
    if (name != level) {
        if (!exported) exported.emplace(source.document);
        exported->identity.self = IdentityFactory::mint(name);
    }
    if (own_parent) {
        if (!exported) exported.emplace(source.document);
        exported->identity.parent = own_parent->empty() ? IdentityFactory::null_token() : IdentityFactory::mint(*own_parent);
    }
    // In a custom host family a member's parent may be another member: its files name the copy, while the
    // manifest keeps the stock parent, the only kind the loader accepts.
    for (const auto& [stock, copy] : options.level_renames) {
        if (stock != parent) continue;
        if (!exported) exported.emplace(source.document);
        exported->identity.parent = IdentityFactory::mint(copy);
    }
    // A material edit lowers over the game's own material, read from the same files the editor previews from.
    const std::unordered_set<u64> still = still_own_scripts(document(), source.graphs, name);
    const StockFileFetch game_files = with_own_scripts(
        [&corpus = source.corpus](u64 type, u64 key, std::vector<u8>& out) { return dist::read_corpus_file(corpus, type, key, out); }, still,
        own_scripts_reach(document(), source.graphs, script_catalog(), name));
    // The rewrites above (family links, rules files, script rows) re-express the level for this export; they are not
    // edits. The import record follows them for each object the user's own document still proves unchanged against it.
    if (exported && layer_mutant("pvs-record-unproven")) codecs::record_import_fingerprints(*exported);
    else if (exported && !layer_mutant("pvs-record-kept")) codecs::follow_import_fingerprints(*exported, source.document, still);
    std::optional<ScriptReach> changed_by_scripts;   // read only when a zone the user drew hides something
    if (vis_hides_drawn_zone(document().vis_zones))
        changed_by_scripts = objects_scripts_change(document(), source.graphs, script_catalog(), name, &game_files);
    const ScriptReach* reach = changed_by_scripts ? &*changed_by_scripts : nullptr;
    Result<Package> package = bake != nullptr ? assemble_or_refuse(document(), blobs, *bake, &game_files, ready.deleted_backdrop, source.actor_label, reach)
                                                      : assemble_or_refuse(document(), blobs, &game_files, ready.deleted_backdrop, source.actor_label, reach);
    if (!package.has_value()) {
        return name_material_notices(package.diagnostics(), document(), export_labels(document(), source.names), game_files);
    }
    if (std::vector<Diagnostic> misplaced = misplaced_model_list_indices(package.value()); !misplaced.empty()) return misplaced;
    std::vector<Diagnostic> bodiless = unresolved_movable_bodies(document(), package.value());
    if (std::ranges::any_of(bodiless, [](const Diagnostic& d) { return d.severity == Severity::Blocking; })) return bodiless;
    if (Result<std::vector<ModelLoadCheck>> models = check_exported_models(package.value(), source.corpus, export_labels(document(), source.names));
        !models.has_value()) {
        return diagnostics_of(models);
    }
    // The collision and mesh stages' warnings (an object with no collision, an oversized imported
    // model, a textured model without UV area) are the author's to act on, so they travel with the
    // built map like the engine-limits one. So do the visibility stage's notes on which PVS shipped
    // (VIS.BUILT, VIS.ALL_VISIBLE, VIS.VACATED, ...); its warnings stay with the visibility panel. What the
    // export left out travels too: the unplaced models and the written records it repaired (EXP.*_DROPPED).
    std::vector<Diagnostic> author_warnings = std::move(ready.owner_notes);
    std::ranges::move(bodiless, std::back_inserter(author_warnings));
    std::ranges::move(ready.rules_notes, std::back_inserter(author_warnings));
    std::ranges::move(sound_notes, std::back_inserter(author_warnings));
    std::ranges::move(ready.unplaced_notes, std::back_inserter(author_warnings));
    if (own_parent) {
        author_warnings.push_back({Severity::Warning, "EXPORT.COPY_PARENT",
                                   name + "'s parent level was " + source.parent + ", which loads " + level
                                       + " itself, so the game would stream stock " + level + " in next to the copy and "
                                       + "never finish loading. The copy was exported under "
                                       + (own_parent->empty() ? std::string("no parent") : *own_parent) + ", where " + level
                                       + " sits.",
                                   source.parent, {}});
    }
    for (const Diagnostic& d : name_material_notices(package.diagnostics(), document(), export_labels(document(), source.names),
                                                     game_files)) {
        const bool authors = d.code.starts_with("ASM.COLLISION.") || d.code.starts_with("ASM.MESH.");
        const bool vis_note = d.severity == Severity::Info && d.code.starts_with("VIS.");
        const bool left_out = d.severity == Severity::Info
                              && ((d.code.starts_with("EXP.") && d.code.ends_with("_DROPPED")) || d.code == "ASM.MESH.UNPLACED");
        const bool split_note = d.severity == Severity::Info && d.code == "ASM.COLLISION.SPLIT";   // the author's faces changed
        if ((d.severity == Severity::Warning && authors) || vis_note || left_out || split_note || d.code == "MAT.TINT.VRAM" || d.code == "MAT.BASE.CARRIED")
            author_warnings.push_back(d);
    }

    BuiltMap built(std::move(package.value()), std::move(ready.rule_rows));
    built.canvases = std::move(canvases.value());
    for (EditedCanvas& c : stock_canvases.value()) built.canvases.push_back(std::move(c));
    for (const EditedCanvas& c : built.canvases) built.map.resources.push_back({canvas_resource_type(), c.asset, c.bytes});
    if (custom_bank) {
        built.custom_bank = std::move(custom_bank->resource);
        built.map.resources.push_back({nevrmap::kTypeSoundBank, custom_bank->name, built.custom_bank});
    }
    static constexpr std::array<u8, 4> kScriptResourceStub{};
    built.scripts = std::move(authored.value());
    for (const CompiledScript& c : built.scripts) {
        built.map.resources.push_back({script::kScriptResourceType, c.asset, kScriptResourceStub});
    }
    for (OpenedProgram& p : programs.value()) {
        built.map.resources.push_back({script::kScriptResourceType, p.asset, kScriptResourceStub});
        CompiledScript opened{{}, p.asset, {}};
        opened.program = std::move(p.program);
        opened.origin = {p.asset == p.source_asset ? ScriptOrigin::Scope::Carried : ScriptOrigin::Scope::Rekeyed, p.source_asset};
        built.scripts.push_back(std::move(opened));
    }
    std::unordered_map<u64, u64> made_from;   // a changed or renamed script -> the script it was made from
    for (script::ShippedScript& s : level_scripts.value()) {
        if (std::ranges::any_of(built.scripts, [&](const CompiledScript& c) { return c.asset == s.asset; })) continue;
        made_from.emplace(s.asset, opened_script_source(source.files_root, s.source_asset));
        built.map.resources.push_back({script::kScriptResourceType, s.asset, kScriptResourceStub});
        CompiledScript carried_script{{}, s.asset, std::move(s.dll)};
        carried_script.origin = {s.asset == s.source_asset ? ScriptOrigin::Scope::Carried : ScriptOrigin::Scope::Rekeyed, s.source_asset};
        built.scripts.push_back(std::move(carried_script));
    }
    for (script::ButtonCopyScript& b : button_scripts.value()) {
        made_from.emplace(b.asset, b.source_asset);
        built.map.resources.push_back({script::kScriptResourceType, b.asset, kScriptResourceStub});
        built.scripts.push_back({"button/" + id_name(b.element, IdKind::Element) + "/" + id_name(b.source_asset, IdKind::Script), b.asset,
                                 std::move(b.dll)});
    }
    if (name != level && !source.stock_scripts_only) {
        std::unordered_map<u64, std::span<const u8>> shipped_dlls;
        for (const CompiledScript& script : built.scripts) {
            if (!script.dll.empty()) {
                shipped_dlls.emplace(script.asset, script.dll);
            } else if (script_names_level(script.program, level_hash(level))) {
                return std::vector{refusal("SCR.REKEY.STOCK_SELF",
                                           "Script '" + (script.graph.empty() ? script_display_name(script.asset) : script.graph) + "' still names '" + level +
                                               "'. Under a new name the level would load or act on '" + level + "' instead of itself, so the map was not written.",
                                           script.graph)};
            }
        }
        Status clean = script::check_no_stock_self(document(), shipped_dlls, source.corpus, level);
        if (!clean.ok()) return diagnostics_of(clean);
    }
    if (!options.level_renames.empty()) {
        if (std::optional<Diagnostic> left = stock_reference_left(built, options.level_renames, name, document(), source.corpus)) {
            return std::vector{*left};
        }
    }
    if (unlinked_copy != nullptr) {
        const bool started_by_script = std::ranges::any_of(built.scripts, [&](const CompiledScript& script) {
            return script_names_level(script.bytes(), level_hash(*unlinked_copy));
        });
        if (!started_by_script) {
            return std::vector{refusal("UI.EXPORT.HOST_COPY_NOT_LISTED",
                                       level + " does not name " + options.must_link + " in its level files or in a script the copy "
                                           + "rebuilds: the game starts it from scripts that cannot be rebuilt, so a custom copy of "
                                           + level + " cannot load your map. Choose \"Replace the stock sub-level in place\" in the "
                                           + "map's host settings instead.",
                                       level)};
        }
    }
    std::vector<u64> old_dlls;
    for (CompiledScript& script : built.scripts) {
        dist::MapScript row{script.asset, script.dll, dist::RowRole::Add, 0, {}, {}};
        const auto      from = made_from.find(script.asset);
        if (script.origin.scope != ScriptOrigin::Scope::None && from != made_from.end()) {
            if (std::optional<GameScriptUse> use = game_script_use(script.dll, from->second, source.corpus, name, source.names)) {
                row.game_script = use->source;
                row.level_from = std::move(use->level_from);
            }
        }
        if (row.game_script == 0 && script.program.empty()) {
            const bool made_by_us = from == made_from.end() ? options.compiled_scripts : game_has_script(from->second);
            if (!made_by_us) {
                old_dlls.push_back(script.asset);
            } else if (!options.compiled_scripts) {
                Result<std::vector<u8>> program = changed_script_program(document(), source.corpus, from->second, script.dll);
                if (!program.has_value()) return diagnostics_of(program);
                script.program = std::move(program.value());
            }
        }
        row.program = script.program;
        built.map.scripts.push_back(std::move(row));
    }
    if (!old_dlls.empty()) return std::vector{old_script_refusal(old_dlls)};
    built.map.name = name;
    built.map.gametypes = {options.gametype.empty() ? default_gametype(document(), level, parent) : options.gametype};
    // A replacement loads under the stock level's own parent, which for the root is none (D2c D13).
    if (!parent.empty() || (name == level && level_is_stock)) built.map.parent = parent;
    if (options.parent_outside_family) built.map.parent = ancestor_outside_family(level, options.level_renames);
    built.map.author = std::string(author);
    built.thumbnail_png = options.publish.thumbnail_png;
    apply_export_publish(built.map, options.publish, built.thumbnail_png);
    built.map.engine_limits = source.engine_limits;
    built.map.submode = options.submode.empty() ? std::string(combat_submode(document())) : options.submode;
    built.map.force_replace_stock = ready.replaces_stock && options.force_replace_stock;
    if (name != level && level_is_stock) built.map.clone_source = level;
    add_map_file_facts(source.files_root, source.names, built.map);
    const std::span<const u8> bytes = built.package.bytes();
    const u64                 bvh_type = static_cast<u64>(rad_hash("CBVHResourceWin10"));
    std::size_t               bvh_nodes = 0;
    std::size_t               cursor = 0;
    for (const Package::IndexEntry& e : built.package.index()) {
        const std::span<const u8> resource = bytes.subspan(cursor, e.bytes);
        built.map.resources.push_back({static_cast<u64>(e.type), static_cast<u64>(e.name), resource});
        if (static_cast<u64>(e.type) == bvh_type) {
            if (Result<codecs::BvhResource> bvh = codecs::decode_bvh_resource(resource); bvh.has_value()) {
                bvh_nodes = std::max(bvh_nodes, bvh.value().nodes.size());
            }
        }
        cursor += e.bytes;
    }
    for (const RulesRow& r : built.rule_rows) {
        built.map.resources.push_back({r.type, r.name, r.bytes});
        if (r.answers_for != 0) built.map.config_redirects.push_back({r.answers_for, r.name});
    }
    // Every export reports how many of the game's scripts it carries.
    std::optional<Diagnostic> carried_scripts;
    if (const StockScriptCatalog* catalog = shared_stock_script_catalog()) {
        std::vector<u64> authored_assets;
        for (const CompiledScript& c : built.scripts) authored_assets.push_back(c.asset);
        const StockLifts lifts = stock_lift_results();
        const StockScriptsModel stock = stock_scripts_model(document(), *catalog, authored_assets, &lifts);
        carried_scripts = Diagnostic{Severity::Info, "SCR.STOCK.CARRIED",
                                     stock.count_line() + "; the other " + std::to_string(stock.running - stock.editable)
                                         + " are carried as the game's compiled scripts.",
                                     name, {}};
    }
    Result<BuiltMap> out(std::move(built));
    for (Diagnostic& d : author_warnings) out.add(std::move(d));
    if (carried_scripts) out.add(std::move(*carried_scripts));
    if (sky_note) out.add(std::move(*sky_note));
    if (std::optional<Diagnostic> warning = collision_limit_warning(bvh_nodes, source.engine_limits)) out.add(std::move(*warning));
    return out;
}

Result<std::filesystem::path> export_from(const ExportSource& source, const ExportOptions& options, std::string_view author,
                                          const ScriptProvider& scripts = {}) {
    if (options.output.empty()) return std::vector{refusal("UI.EXPORT.NO_OUTPUT", "Choose where to save the map file.")};
    Result<BuiltMap> built = build_from(source, options, author, scripts);
    if (!built.has_value()) return diagnostics_of(built);
    Result<dist::StockIndex> stock = dist::StockIndex::load(options.install_root, source.corpus);
    if (!stock.has_value()) return diagnostics_of(stock);
    Status wrote = dist::write_map_file(built.value().map, stock.value(), options.output);
    if (!wrote.ok()) return diagnostics_of(wrote);
    Result<std::filesystem::path> out(options.output);
    for (const Diagnostic& d : built.diagnostics()) out.add(d);
    for (const Diagnostic& d : wrote.diagnostics()) out.add(d);
    return out;
}

ExportSource source_of(const EditorSession& session, const std::string& parent) {
    ExportSource source{session.document(), session.settings().level_name, parent, session.carried(), session.corpus(), session.names(),
                        session.rule_edits(), session.engine_limits(), session.graphs().get()};
    source.events = &session.project_events();
    source.solved_lighting = session.solved_lighting_file();
    source.file_edits = &session.file_edits();
    source.files_root = session.quest_stage();
    source.custom_sounds = &session.custom_sounds();
    source.actor_label = renamed_as(editor_names(session.document()));
    return source;
}

ExportSource source_of(const ExportSnapshot& snapshot) {
    ExportSource source{snapshot.document, snapshot.level, snapshot.parent, snapshot.carried, snapshot.corpus, snapshot.names,
                        snapshot.rule_edits, snapshot.engine_limits, snapshot.graphs.get()};
    source.events = snapshot.events.get();
    source.solved_lighting = snapshot.solved_lighting;
    source.file_edits = snapshot.file_edits.get();
    source.files_root = snapshot.files_root;
    source.custom_sounds = &snapshot.custom_sounds;
    source.stock_scripts_only = snapshot.stock_scripts_only;
    source.actor_label = renamed_as(snapshot.actor_labels);
    return source;
}

}  // namespace

Result<ScriptStageInput> export_script_stage_input(const ExportSnapshot& snapshot, const model::Document& doc, const std::string& name) {
    std::string                why;
    const script::NodeCatalog* catalog = script_catalog(&why);
    if (catalog == nullptr) return std::vector{refusal("SCR.GRAPH.CATALOG_MISSING", "The level's scripts cannot be compiled: " + why)};
    return script_stage_input(doc, snapshot.graphs.get(), catalog, name, snapshot.events.get(), snapshot.corpus);
}

std::optional<model::gameplay::Mode> stock_family_mode(std::string_view level, std::string_view parent) {
    using model::gameplay::Mode;
    if (level.starts_with("mpl_arena")) return Mode::Arena;
    if (level.starts_with("mpl_combat") || parent == "mpl_combat_war_room") return Mode::Combat;
    if (level.starts_with("mpl_lobby")) return Mode::Social;
    return std::nullopt;
}

std::string default_gametype(const model::Document& doc, std::string_view level, std::string_view parent) {
    using model::gameplay::Mode;
    using model::StoredMode;
    std::optional<Mode> mode;
    const auto from_stored = [](StoredMode m) -> std::optional<Mode> {
        switch (m) {
            case StoredMode::Arena: return Mode::Arena;
            case StoredMode::Combat: return Mode::Combat;
            case StoredMode::Social: return Mode::Social;
            default: return std::nullopt;
        }
    };
    mode = from_stored(doc.level.mode);
    if (!mode) mode = stock_family_mode(level, parent);
    if (!mode) mode = from_stored(persist::level_mode(doc, {})).value_or(Mode::Social);
    return dist::effective_gametype(model::gameplay::preset_of(*mode).gametype, doc.level.gametype);
}

ExportSnapshot snapshot_for_export(const EditorSession& session) {
    ExportSnapshot snapshot{session.document(), session.settings().level_name, session.settings().parent_level_name.value_or(""),
                            session.carried(), session.corpus(), session.names(), session.rule_edits(), {}, std::nullopt, nullptr,
                            session.engine_limits(), session.graphs() ? snapshot_graphs(*session.graphs()) : nullptr};
    snapshot.files_root = session.quest_stage();
    snapshot.quest_textures = session.quest_texture_encoder();
    snapshot.bake_quality = session.bake_quality();
    snapshot.events = std::make_shared<const script::EventRegistry>(session.project_events());
    snapshot.actor_labels = editor_names(session.document());
    snapshot.solved_lighting = session.solved_lighting_file();
    snapshot.lighting_source = session.lighting_source();
    snapshot.file_edits = std::make_shared<const FileEdits>(session.file_edits());
    snapshot.mode = session.mode_spec();
    for (const LevelLayer& layer : session.layers()) {
        if (layer_in_bake(layer)) snapshot.bake_layers.push_back({layer.level, layer.name, layer.doc, layer.carried});
        if (layer_mutant("leak-layers")) snapshot.document.actors.insert(snapshot.document.actors.end(), layer.doc->actors.begin(), layer.doc->actors.end());
    }
    snapshot.bake_layer_edits = bake_layer_edits(session.layers());
    snapshot.custom_sounds = session.custom_sounds();
    return snapshot;
}

bakes::LightingFingerprints lighting_fingerprints(const ExportSnapshot& snapshot) {
    bakes::LightingFingerprints f = bakes::fingerprints_of(snapshot.document);
    f.layers = snapshot.bake_layer_edits;
    return f;
}

bakes::LightingFingerprints lighting_fingerprints(const EditorSession& session) {
    bakes::FingerprintMemo memo;
    return lighting_fingerprints(session, memo);
}

bakes::LightingFingerprints lighting_fingerprints(const EditorSession& session, bakes::FingerprintMemo& memo) {
    bakes::LightingFingerprints f = bakes::fingerprints_of(session.document(), memo);
    f.layers = bake_layer_edits(session.layers());
    return f;
}

namespace {
// ENGINE_LIMITS.md section 4: scratch = ceil(3 MB x node ratio + 1 MB).
double unclamped_scratch_mb(std::size_t bvh_nodes) {
    const double ratio = static_cast<double>(bvh_nodes) / static_cast<double>(kStockArenaBvhNodes);
    return std::ceil(kfclvl::kStockThreadScratchMb * ratio + 1.0);
}
}  // namespace

std::uint32_t suggested_thread_scratch_mb(std::size_t bvh_nodes) {
    return static_cast<std::uint32_t>(std::min(unclamped_scratch_mb(bvh_nodes), static_cast<double>(kfclvl::kCeilingThreadScratchMb)));
}

std::optional<Diagnostic> collision_limit_warning(std::size_t bvh_nodes, const kfclvl::EngineLimits& requested) {
    if (bvh_nodes * 10 <= kStockArenaBvhNodes * 11) return std::nullopt;
    const std::uint32_t need = suggested_thread_scratch_mb(bvh_nodes);
    if (requested.thread_scratch_mb >= need) return std::nullopt;
    char ratio[16];
    std::snprintf(ratio, sizeof ratio, "%.2f", static_cast<double>(bvh_nodes) / static_cast<double>(kStockArenaBvhNodes));
    std::string message = "The map's collision tree has " + std::to_string(bvh_nodes) + " nodes, " + ratio +
                          "x the stock arena's. At that size the game can run out of its 3 MB of working memory "
                          "and stop with \"Stack allocator ran out of memory\". In Map settings, set Memory limits > "
                          "Working memory to " + std::to_string(need) + " MB";
    if (unclamped_scratch_mb(bvh_nodes) > kfclvl::kCeilingThreadScratchMb) {
        message += " (the most the loader allows; simplify the collision too)";
    }
    return Diagnostic{Severity::Warning, "UI.EXPORT.ENGINE_LIMITS", message + ".", {}, {}};
}

EngineLimitEdit engine_limit_edit(std::uint32_t current, long long typed, std::uint32_t stock, std::uint32_t ceiling,
                                  std::string_view unit) {
    if (typed <= 0) return {0, {}};
    if (typed <= stock) {
        const std::string u(unit);
        return {current, std::to_string(typed) + u + " is not above the game's own " + std::to_string(stock) + u +
                             ", so it would change nothing. Enter 0 for the game's size, or " + std::to_string(stock + 1) + u +
                             " or more to raise it."};
    }
    return {static_cast<std::uint32_t>(std::min<long long>(typed, ceiling)), {}};
}

std::string engine_limit_status(std::uint32_t value, std::uint32_t stock, std::string_view unit) {
    if (value <= stock) return "stock (no change)";
    return "raised from " + std::to_string(stock) + std::string(unit);
}

std::string_view submode_of_kit(std::string_view kit_key) noexcept {
    if (kit_key == "combat_capture_point") return kfclvl::kSubmodeCapturePoint;
    if (kit_key == "combat_payload") return kfclvl::kSubmodePayload;
    return {};
}

std::string_view combat_submode(const model::Document& doc) noexcept {
    for (const model::KitInstance& kit : doc.level.kits) {
        if (const std::string_view submode = submode_of_kit(kit.key); !submode.empty()) return submode;
    }
    return {};
}

Result<BuiltMap> build_map_file(const EditorSession& session, const ExportOptions& options, std::string_view author,
                                const ScriptProvider& scripts) {
    const std::string parent = session.settings().parent_level_name.value_or("");
    return build_from(source_of(session, parent), options, author, scripts);
}

// A stand-in is the exact uncompressed decode; the map ships the compressed conversion the format calls for.
std::optional<Diagnostic> texture_stand_ins_left(const ExportSnapshot& snapshot) {
    if (snapshot.quest_textures) (void)snapshot.quest_textures->wait();
    if (snapshot.files_root.empty()) return std::nullopt;
    const std::size_t left = quest::pending_stage_textures(snapshot.files_root).size();
    if (left == 0) return std::nullopt;
    return refusal("QUEST.TEXTURES.PENDING",
                   std::to_string(left) + " of the Quest level's textures are not compressed yet, and the export ships them compressed. "
                       "Open the level again from File > Open, with the Quest files set in Settings > Game, to finish them.",
                   path_utf8(snapshot.files_root));
}

ExportCheckInput export_check_input(const EditorSession& session, std::shared_ptr<const model::Document> document) {
    return {std::move(document), session.settings().level_name, session.settings().parent_level_name.value_or(""), session.export_map_name(),
            session.carried(), session.corpus(), session.names_shared(), session.rule_edits(), std::make_shared<const FileEdits>(session.file_edits()),
            session.quest_stage()};
}

std::vector<Diagnostic> export_refusals(const ExportCheckInput& in) {
    ExportSource source{*in.document, in.level, in.parent, in.carried, in.corpus, *in.names, in.rule_edits, {}, nullptr};
    source.file_edits = in.file_edits.get();
    source.files_root = in.files_root;
    ExportOptions options;
    options.map_name = in.map_name;
    const Result<PreparedMap> prepared = prepare_map(source, options);
    return prepared.has_value() ? std::vector<Diagnostic>{} : diagnostics_of(prepared);
}

std::optional<Diagnostic> texture_stand_ins_stuck(const ExportSnapshot& snapshot) {
    if (snapshot.files_root.empty() || (snapshot.quest_textures && !snapshot.quest_textures->done())) return std::nullopt;
    return texture_stand_ins_left(snapshot);
}

Result<BuiltMap> build_map_file(const ExportSnapshot& snapshot, const ExportOptions& options, std::string_view author,
                                const ScriptProvider& scripts) {
    if (std::optional<Diagnostic> left = texture_stand_ins_left(snapshot)) return std::vector{*left};
    return build_from(source_of(snapshot), options, author, scripts);
}

Result<BuiltMap> build_map_file(const ExportSnapshot& snapshot, const ExportOptions& options, std::string_view author,
                                const ScriptProvider& scripts, const BakeStageInput& bake) {
    if (std::optional<Diagnostic> left = texture_stand_ins_left(snapshot)) return std::vector{*left};
    ExportSource source = source_of(snapshot);
    source.bake = &bake;
    return build_from(source, options, author, scripts);
}

// BuiltMap's views (map.resources, map.scripts, map.thumbnail_png) point only into its own members or a static stub,
// never into the snapshot, so moving the FamilyCopy (and the snapshot in it) keeps `built` valid.
Result<FamilyCopy> build_family_copy_parts(const ExportSnapshot& base, std::string_view stock, const ExportOptions& options,
                                           std::string_view author) {
    Result<ExportSnapshot> imported = import_family_member(base.corpus, base.names, stock);
    if (!imported.has_value()) return diagnostics_of(imported);
    ExportSnapshot& member = imported.value();
    if (!options.level_renames.empty()) {
        if (Status loaders = recompile_family_loaders(member, options); !loaders.ok()) return diagnostics_of(loaders);
    }
    Result<BuiltMap> built = build_map_file(member, options, author);
    if (!built.has_value()) return diagnostics_of(built);
    Result<FamilyCopy> copy(FamilyCopy{std::move(member), std::move(built.value())});
    for (const Diagnostic& d : built.diagnostics()) copy.add(d);
    return copy;
}

Result<BuiltMap> build_family_copy(const ExportSnapshot& base, std::string_view stock, const ExportOptions& options,
                                   std::string_view author) {
    Result<FamilyCopy> copy = build_family_copy_parts(base, stock, options, author);
    if (!copy.has_value()) return diagnostics_of(copy);
    Result<BuiltMap> built(std::move(copy.value().built));
    for (const Diagnostic& d : copy.diagnostics()) built.add(d);
    return built;
}

std::vector<std::pair<std::string, std::string>> stock_copy_renames(std::string_view level, std::string_view map_name) {
    std::vector<std::pair<std::string, std::string>> renames;
    if (map_name.empty() || map_name == level) return renames;
    std::vector<std::string> streamed = dist::stock_level_companions(level);
    // A sub-level another level loads at this level's request: the celebration rooms, which r14_glb_global_mp loads
    // when the level script of dyson (their host), gauss, fission or combustion asks.
    if (!layer_mutant("loader-only-sublevels")) {
        for (u64 sub : stock_sublevels(level_hash(level))) {
            std::optional<std::string> name = dist::stock_level_name(sub);
            if (name && std::ranges::find(streamed, *name) == streamed.end()) streamed.push_back(std::move(*name));
        }
        std::ranges::sort(streamed);
    }
    if (streamed.empty()) return renames;
    renames.emplace_back(level, map_name);
    for (const std::string& sub : streamed) {
        const std::string tail = sub.starts_with(level) ? sub.substr(level.size()) : "_" + sub;
        renames.emplace_back(sub, std::string(map_name) + tail);
    }
    return renames;
}

std::vector<std::pair<std::string, std::string>> shipped_level_renames(const model::Document& doc, std::string_view level,
                                                                       std::string_view map_name) {
    std::vector<std::pair<std::string, std::string>> renames = stock_copy_renames(level, map_name);
    // A blank social map shipped copies of both lobby sections and showed neither in game.
    if (!renames.empty() && codecs::stock_world_removed(doc) && !layer_mutant("blank-ships-sublevels")) renames.resize(1);
    return renames;
}

std::string family_loader_graph(u64 asset) {
    // The local half of the key on any map: "_" is a map name map_scoped accepts, and "_/" is cut.
    return stock_graph_key("_", asset).value().name.substr(2);
}

Result<std::vector<HostCopyScript>> host_copy_scripts(const std::filesystem::path& corpus, std::string_view host) {
    using Out = Result<std::vector<HostCopyScript>>;
    const std::string subject(host);
    Result<dist::LevelFamily> family = dist::level_family(level_hash(host));
    if (!family.has_value()) return Out(diagnostics_of(family));
    std::vector<u64> members{family.value().self};
    if (!layer_mutant("host-scripts-self-only")) members.insert(members.end(), family.value().children.begin(), family.value().children.end());
    const CsNameHash             script_system = codecs::system_of_type("CScriptCRWin10");
    const codecs::CrEmitter*     emitter = codecs::cr_emitter_for_system(script_system);
    const std::optional<FieldId> asset_field = codecs::record_field_id(script_system, "scriptasset");
    if (emitter == nullptr || !asset_field) {
        return Out(std::vector{refusal("UI.EXPORT.HOST_COPY_UNCHECKED", "The registry has no CScriptCRWin10 layout, so the scripts of " + subject
                                                                           + " cannot be checked for a custom copy.",
                                       subject)});
    }
    std::vector<HostCopyScript> out;
    std::set<u64>               seen;
    for (u64 member : members) {
        const std::optional<std::string> member_name = dist::stock_level_name(member);
        if (!member_name) {
            return Out(std::vector{refusal("UI.EXPORT.HOST_COPY_UNCHECKED",
                                           subject + " loads a level the level tables do not name, so its scripts cannot be checked.", subject)});
        }
        const std::filesystem::path file = importers::corpus_file(corpus, "CScriptCRWin10", *member_name);
        std::error_code             ec;
        if (!std::filesystem::exists(file, ec)) continue;   // a level with no script table runs no script
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
        if (!bytes.has_value()) return Out(diagnostics_of(bytes));
        Result<codecs::CrTable> table = codecs::decode_cr_table(*emitter, bytes.value());
        if (!table.has_value()) return Out(diagnostics_of(table));
        std::set<u64> assets;
        for (const codecs::ComponentRecord& record : table.value().records) {
            for (const auto& [id, value] : record.fields) {
                if (id != *asset_field) continue;
                if (const auto* symbol = std::get_if<Symbol64>(&value.v)) assets.insert(static_cast<u64>(*symbol));
                else if (const auto* number = std::get_if<u64>(&value.v)) assets.insert(*number);
            }
        }
        for (u64 asset : assets) {
            if (seen.contains(asset)) continue;
            Result<std::optional<script::LevelScriptDll>> run = script::level_script_dll(corpus, asset);
            if (!run.has_value()) return Out(diagnostics_of(run));
            if (!run.value()) continue;
            // A script naming only its own level is re-keyed under the copy's name at export (level_scripts_for_export).
            const auto other = std::ranges::find_if(members, [&](u64 level) {
                return level != member && script_names_level(run.value()->dll, level);
            });
            if (other == members.end()) continue;
            seen.insert(asset);
            out.push_back({*member_name, asset, dist::stock_level_name(*other).value_or(id_name(*other, IdKind::Level))});
        }
    }
    return Out(std::move(out));
}

std::optional<Diagnostic> host_copy_script_refusal(const std::filesystem::path& corpus, std::string_view host, const LoaderLift& lift) {
    if (layer_mutant("unguarded-scripts")) return std::nullopt;
    const LoaderLift lift_of = lift ? lift : [&corpus](u64 asset) { return std::optional(lift_stock_script_now(corpus, asset)); };
    const std::string subject(host);
    if (corpus.empty()) {
        return refusal("UI.EXPORT.HOST_COPY_UNCHECKED", "The game files were not found, so the scripts of " + subject
                                                             + " cannot be checked for a custom copy. Use \"Replace stock in place\" for now.",
                       subject);
    }
    Result<std::vector<HostCopyScript>> scripts = host_copy_scripts(corpus, host);
    if (!scripts.has_value()) return scripts.diagnostics().front();
    for (const HostCopyScript& script : scripts.value()) {
        const std::optional<script::StockLift> lifted = lift_of(script.asset);
        if (!lifted) {
            return Diagnostic{Severity::Warning, "UI.EXPORT.HOST_COPY_CHECKING",
                              "Checking that the host's loader script '" + script_display_name(script.asset) + "' (run by " + script.runner
                                  + ") rebuilds the same with the copies' level names...",
                              subject, {}};
        }
        if (std::optional<Diagnostic> refused = loader_lift_refusal(*lifted, script.runner, script.asset, script.names, subject)) return refused;
    }
    return std::nullopt;
}

Result<std::filesystem::path> export_session(const EditorSession& session, const ExportOptions& options, std::string_view author,
                                             const ScriptProvider& scripts) {
    const std::string parent = session.settings().parent_level_name.value_or("");
    return export_from(source_of(session, parent), options, author, scripts);
}

Result<std::filesystem::path> export_session(const ExportSnapshot& snapshot, const ExportOptions& options, std::string_view author,
                                             const ScriptProvider& scripts) {
    return export_from(source_of(snapshot), options, author, scripts);
}

MapBuilder make_map_builder(MapBuilderConfig config) {
    MapBuilder builder;
    builder.export_map = [author = config.author, scripts = config.scripts, install_root = config.install_root](const EditorSession& session,
                                                                            const ExportOptions& options) {
        ExportOptions with_install = options;
        if (with_install.install_root.empty()) with_install.install_root = install_root;
        return export_session(session, with_install, author, scripts);
    };
    return builder;
}

}  // namespace echo::ui
