#include <echo/importers/stock_level.hpp>

#include <echo/importers/carry.hpp>
#include <echo/importers/collision_import.hpp>
#include <echo/importers/palette_index.hpp>

#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/persistence/scene_rows.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace echo::importers {
namespace {

model::FieldValue u32_value(u32 v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::U32;
    value.v = v;
    return value;
}
model::FieldValue sym_value(Symbol64 v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::Sym;
    value.v = v;
    return value;
}

// The extract encodes a resource's NAME HASH in the file stem: as the plaintext name when the name
// was recovered, and as "0x<HEX>" when it was not. Both forms address the same resource, so import
// resolves the stem from the hash rather than assuming the name survived extraction.
std::string hash_stem(std::string_view level_name) {
    char buffer[24];
    std::snprintf(buffer, sizeof buffer, "0x%016llX",
                  static_cast<unsigned long long>(static_cast<u64>(rad_hash(level_name))));
    return buffer;
}

// The corpus directory the level's look lives in. `document.cpp` maps ResourceKind::
// PostProcessSettings to the type name "CGFSEffectsResource"; the Win10 extract suffixes it.
constexpr std::string_view kPostProcessTypeName = "CGFSEffectsResourceWin10";
constexpr std::string_view kGameLevelTypeName = "CGameLevelResourceWin10";
constexpr std::string_view kProbeCubesTypeName = "0x5004F0B9F6645271";   // the reflection cubes' GPU sidecar
// Stated here rather than reached for out of the renderer: `importers` does not link `renderer`,
// and the two agree on 32/32 stock levels. A blob of any other size is not modelled; it is carried as bytes.
constexpr std::size_t kPostProcessBytes = 1416;

// Swaps the platform suffix at the end of a type name, or before its "gpu" sidecar tail. Hex names pass unchanged.
std::string swap_suffix(std::string_view type_name, std::string_view from, std::string_view to) {
    for (std::string_view tail : {std::string_view(), std::string_view("gpu")}) {
        const std::size_t cut = type_name.size() - tail.size();
        if (type_name.size() >= from.size() + tail.size() && type_name.substr(cut) == tail
            && type_name.substr(cut - from.size(), from.size()) == from) {
            return std::string(type_name.substr(0, cut - from.size())) + std::string(to) + std::string(tail);
        }
    }
    return std::string(type_name);
}

// The corpus folder of a Document type name, and the Document type name of a corpus folder.
std::string corpus_type(const StockLevelSource& src, std::string_view type_name) { return swap_suffix(type_name, "Win10", src.type_suffix); }
std::string document_type(const StockLevelSource& src, std::string_view folder) { return swap_suffix(folder, src.type_suffix, "Win10"); }

// The level's own files come from files_root (a Quest import's stage) when it is set; the game's load lists
// and the shared files collision reads stay on the corpus.
bool reads_stage(const StockLevelSource& src) { return !src.files_root.empty() && src.files_root != src.corpus_root; }
const std::filesystem::path& level_root(const StockLevelSource& src) { return reads_stage(src) ? src.files_root : src.corpus_root; }
// A carried file's locator: corpus-relative for a corpus file, absolute for a staged one, so every reader's
// `corpus / locator` finds the bytes the import read.
std::filesystem::path level_locator(const StockLevelSource& src, const std::filesystem::path& relative) {
    return reads_stage(src) ? src.files_root / relative : relative;
}

std::filesystem::path file_of(const StockLevelSource& src, std::string_view type_name) {
    return corpus_file(level_root(src), corpus_type(src, type_name), src.level_name);
}

// ── The placement files (X4) ────────────────────────────────────────────────────────────────────
// A scene row copies an actor's transform when its rotation and position are bit-identical to the
// actor's (placement_codec_tests section C: 12,106 of 12,145 rows). Several actors can stand at one
// pose, so a row keeps every candidate and export decides; a row no actor stands at is not a copy.
// System-qualified: (actor, name) is not a unique key, so a name-only write could not say which of a
// legitimate triple it meant.
void write_component(model::DocumentEditor& editor, ActorId owner, const codecs::CrEmitter& emitter,
                     const codecs::ComponentRecord& record) {
    editor.create_component(owner, emitter.system, record.instance_name);
    editor.set_field(owner, emitter.system, record.instance_name, codecs::slot_field(), u32_value(record.slot));
    editor.set_field(owner, emitter.system, record.instance_name, codecs::bitmap_bit_field(),
                     u32_value(record.bitmap_bit ? 1u : 0u));
    for (const auto& field : record.fields) {
        editor.set_field(owner, emitter.system, record.instance_name, field.first, field.second);
    }
}

using PoseKey = std::array<u8, sizeof(Quat) + sizeof(Vec3)>;
using PositionKey = std::array<u8, sizeof(Vec3)>;

PoseKey pose_key(const Quat& rot, const Vec3& pos) {
    PoseKey key{};
    std::memcpy(key.data(), &rot, sizeof(Quat));
    std::memcpy(key.data() + sizeof(Quat), &pos, sizeof(Vec3));
    return key;
}

PositionKey position_key(const Vec3& pos) {
    PositionKey key{};
    std::memcpy(key.data(), &pos, sizeof(Vec3));
    return key;
}

bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

template <class Key>
std::vector<u64> owners_at(const std::map<Key, std::vector<u64>>& index, const Key& key) {
    const auto it = index.find(key);
    return it == index.end() ? std::vector<u64>{} : it->second;
}

// The stored scene holds no copy of an actor's transform: every owned row and light is zeroed
// here and rebuilt from the actors at export.
Result<model::OpaqueBody> scene_model(std::span<const u8> bytes, const codecs::ActorTable& actors) {
    Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(bytes);
    if (!decoded.has_value()) {
        return Result<model::OpaqueBody>(
            std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    }
    codecs::SceneResource& scene = decoded.value();
    codecs::ScenePlacementModel model;
    std::map<PoseKey, std::vector<u64>> by_pose;
    std::map<PositionKey, std::vector<u64>> by_position;
    for (const codecs::ActorRow& row : actors.rows) {
        const u64 nodeid = static_cast<u64>(row.nodeid);
        by_pose[pose_key(row.rot, row.pos)].push_back(nodeid);
        by_position[position_key(row.pos)].push_back(nodeid);
        model.import_poses.push_back({nodeid, Trs{row.rot, row.pos, row.scale}});
        model.import_table_order.push_back(nodeid);
    }
    for (auto& entry : by_pose) std::sort(entry.second.begin(), entry.second.end(), signed_less);
    for (auto& entry : by_position) std::sort(entry.second.begin(), entry.second.end(), signed_less);
    std::sort(model.import_poses.begin(), model.import_poses.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    for (codecs::SceneTransform& row : scene.transforms_816) {
        std::vector<u64> owners = owners_at(by_pose, pose_key(row.rotation, row.position));
        if (!owners.empty()) {
            row.rotation = Quat{0.f, 0.f, 0.f, 0.f};
            row.position = Vec3{};
        }
        model.prop_owners.push_back(std::move(owners));
    }
    // A light at the origin is not evidence of an owner: many actors stand there.
    const Vec3 origin{};
    for (codecs::SceneLight& light : scene.lights) {
        std::vector<u64> owners;
        if (std::memcmp(&light.position, &origin, sizeof(Vec3)) != 0) {
            owners = owners_at(by_position, position_key(light.position));
        }
        if (!owners.empty()) light.position = Vec3{};
        model.light_owners.push_back(std::move(owners));
    }

    Result<std::vector<u8>> remainder = codecs::encode_scene_resource(scene);
    if (!remainder.has_value()) {
        return Result<model::OpaqueBody>(
            std::vector<Diagnostic>(remainder.diagnostics().begin(), remainder.diagnostics().end()));
    }
    model.remainder = std::move(remainder.value());
    return codecs::scene_model_to_body(model);
}

// The decoded level, before anything is written into the Document. Keeping the two apart is what
// lets the replay be granular: the transaction below re-authors every field through the editor
// rather than installing an object.
struct StockLevel {
    codecs::ActorTable                         actors;
    bool                                       has_actors{false};
    codecs::ComponentSpace                     space;
    bool                                       has_space{false};
    Symbol64                                   parent{};
    bool                                       has_parent{false};
    std::vector<std::pair<const codecs::CrEmitter*, codecs::CrTable>> tables;
    // ★ THE LEVEL'S LOOK, CARRIED AS BYTES. `CGFullScreenEffectSettings` -- exposure, the tone
    //   curve, fog, vignette, screen tint, saturation, bloom, the outline channels. It enters the
    //   Document so that it can be EDITED and so that an edit survives a save: a project stores
    //   its per-level data in the Document and nowhere else.
    //   ★ Kept RAW rather than decoded into fields. `renderer/look_constants` maps 340 of the
    //     1,416 bytes and the other 1,076 are not understood by anything in this tree; a decode
    //     into named fields would have to invent the rest. `PostProcessBody` is the frozen
    //     contract's type for exactly this shape, and the renderer decodes and re-encodes these
    //     bytes with the 1,076 preserved byte-for-byte.
    std::vector<u8>                            post_process;
    bool                                       has_post_process{false};
    // The map's own environment light (LevelFacts::sky), from the neutral background of its shipped
    // reflection cubes; nullopt: the level shows none and bakes on the global law's ambient.
    std::optional<std::array<f32, 3>>          environment;
    // The game applies the level's look at load (LevelFacts::own_post_effects): set on maps made here, never on stock.
    bool                                       own_post_effects{false};
    std::optional<model::OpaqueBody>           scene;
    std::optional<model::OpaqueBody>           static_instances;
    std::optional<model::OpaqueBody>           lightmap_uvs;
    std::optional<model::OpaqueBody>           visibility;
    std::optional<model::OpaqueBody>           occluders;
    std::optional<CollisionModels>             collision;
    ImportReport                               report;
};

// The replay. A BulkTransaction takes the same DocumentEditor a Command does, so an importer cannot
// install a Document wholesale either (03 §6).
class Replay final : public model::BulkTransaction {
public:
    Replay(StockLevel& level, std::size_t ops_per_slice)
        : level_(&level), budget_(ops_per_slice) {}

    bool step(model::DocumentEditor& editor, std::chrono::milliseconds) override {
        std::size_t spent = 0;
        while (spent < budget_) {
            if (!next(editor)) return false;
            ++spent;
        }
        return true;
    }

    void abort(model::DocumentEditor& editor) override {
        for (std::size_t i = 0; i < actor_ids_.size(); ++i) editor.remove_actor(actor_ids_[i]);
        actor_ids_.clear();
    }

private:
    bool next(model::DocumentEditor& editor) {
        switch (phase_) {
            case 0: return create_actor(editor);
            case 1: return link_parent(editor);
            case 2: return place_component(editor);
            case 3: return create_resources(editor);
            default: return false;
        }
    }

    void advance() {
        cursor_ = 0;
        table_ = 0;
        ++phase_;
    }

    bool create_actor(model::DocumentEditor& editor) {
        if (!level_->has_actors || cursor_ >= level_->actors.rows.size()) {
            advance();
            return true;
        }
        const codecs::ActorRow& row = level_->actors.rows[cursor_];
        const auto nodeid = static_cast<ActorNameHash>(static_cast<u64>(row.nodeid));
        const ActorId id = editor.create_actor(nodeid);
        actor_ids_.push_back(id);
        by_nodeid_.emplace(static_cast<u64>(nodeid), id);
        Trs trs;
        trs.rot = row.rot;
        trs.pos = row.pos;
        trs.scale = row.scale;
        editor.set_actor_transform(id, trs);
        using codecs::ActorExtra;
        const Symbol64   extras = codecs::actor_extras_instance_name();
        const CsNameHash extras_system = codecs::actor_extras_system();
        const auto set = [&](FieldId field, model::FieldValue value) {
            editor.set_field(id, extras_system, extras, field, std::move(value));
        };
        editor.create_component(id, extras_system, extras);
        set(codecs::slot_field(), u32_value(static_cast<u32>(cursor_)));
        set(codecs::actor_extra_field(ActorExtra::NameSymbol), sym_value(row.name));
        set(codecs::actor_extra_field(ActorExtra::PrefabId), sym_value(row.prefabid));
        set(codecs::actor_extra_field(ActorExtra::NumPooled), u32_value(row.numpooled));
        set(codecs::actor_extra_field(ActorExtra::XfPad0), u32_value(row.xf_pad0));
        set(codecs::actor_extra_field(ActorExtra::XfPad1), u32_value(row.xf_pad1));
        for (u32 b = 0; b < 5; ++b) {
            set(codecs::actor_extra_field(
                    static_cast<ActorExtra>(static_cast<u32>(ActorExtra::Bit0) + b)),
                u32_value(row.bits[b] ? 1u : 0u));
        }
        ++cursor_;
        return true;
    }

    bool link_parent(model::DocumentEditor& editor) {
        if (!level_->has_actors || cursor_ >= level_->actors.rows.size()) {
            advance();
            return true;
        }
        const codecs::ActorRow& row = level_->actors.rows[cursor_];
        if (row.parent != 0xFFFFu && row.parent < actor_ids_.size()) {
            editor.set_actor_parent(actor_ids_[cursor_], actor_ids_[row.parent]);
        }
        ++cursor_;
        return true;
    }

    bool place_component(model::DocumentEditor& editor) {
        while (table_ < level_->tables.size()
               && cursor_ >= level_->tables[table_].second.records.size()) {
            ++table_;
            cursor_ = 0;
        }
        if (table_ >= level_->tables.size()) {
            advance();
            return true;
        }
        const codecs::CrEmitter& emitter = *level_->tables[table_].first;
        const codecs::ComponentRecord& record = level_->tables[table_].second.records[cursor_];
        const ActorId owner = actor_of(record.owner);
        if (owner != ActorId{0}) {
            write_component(editor, owner, emitter, record);
            ++level_->report.components;
        }
        ++cursor_;
        return true;
    }

    ActorId actor_of(ActorNameHash nodeid) const {
        const auto it = by_nodeid_.find(static_cast<u64>(nodeid));
        return it == by_nodeid_.end() ? ActorId{0} : it->second;
    }

    bool create_resources(model::DocumentEditor& editor) {
        if (cursor_ == 0) {
            if (level_->environment) {
                const std::array<f32, 3>& rgb = *level_->environment;
                const f32 intensity = std::max({rgb[0], rgb[1], rgb[2]});
                model::LevelFacts facts = editor.level_facts();
                facts.sky.intensity = intensity;
                facts.sky.colour_linear = {rgb[0] / intensity, rgb[1] / intensity, rgb[2] / intensity};
                editor.set_level_facts(std::move(facts));
            }
            if (level_->own_post_effects) {
                model::LevelFacts facts = editor.level_facts();
                facts.own_post_effects = true;
                editor.set_level_facts(std::move(facts));
            }
            if (level_->has_post_process) {
                // Named for the resource TYPE, exactly as every other resource here is, so the
                // Document keeps one naming rule rather than two.
                const auto name = static_cast<ResourceNameHash>(
                    static_cast<u64>(rad_hash(kPostProcessTypeName)));
                const ResourceId id =
                    editor.create_resource(model::ResourceKind::PostProcessSettings, name);
                editor.set_resource_body(
                    id, model::PostProcessBody{level_->post_process, codecs::kNoSpec});
            }
            if (level_->scene) {
                make_resource(editor, codecs::scene_emitter().type_name, std::move(*level_->scene));
            }
            if (level_->static_instances) {
                make_resource(editor, codecs::static_instance_emitter().type_name,
                              std::move(*level_->static_instances));
            }
            if (level_->lightmap_uvs) {
                make_resource(editor, codecs::lightmap_uv_emitter().type_name, std::move(*level_->lightmap_uvs));
            }
            if (level_->visibility) {
                make_resource(editor, codecs::visibility_emitter().type_name, std::move(*level_->visibility));
            }
            if (level_->occluders) {
                make_resource(editor, codecs::occluder_mesh_cr_emitter().type_name, std::move(*level_->occluders));
            }
            if (level_->collision) {
                make_resource(editor, codecs::bvh_emitter().type_name, std::move(level_->collision->bvh));
                make_resource(editor, codecs::material_types_emitter().type_name,
                              std::move(level_->collision->material_types));
                make_resource(editor, codecs::physics_emitter().type_name, std::move(level_->collision->physics));
            }
            if (level_->has_actors) {
                make_resource(editor, codecs::actor_table_emitter().type_name,
                              codecs::actor_table_state_body(level_->actors,
                                                             codecs::actor_table_emitter().layout));
            }
            if (level_->has_space) {
                make_resource(editor, codecs::component_space_emitter().type_name,
                              codecs::component_space_state_body(
                                  level_->space, codecs::component_space_emitter().layout));
            }
        }
        if (cursor_ >= level_->tables.size()) {
            advance();
            return false;
        }
        const codecs::CrEmitter& emitter = *level_->tables[cursor_].first;
        make_resource(editor, emitter.type_name,
                      codecs::table_meta_to_body(emitter, level_->tables[cursor_].second));
        ++cursor_;
        return true;
    }

    static void make_resource(model::DocumentEditor& editor, std::string_view type_name,
                              model::OpaqueBody body) {
        const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
        const ResourceId id = editor.create_resource(model::ResourceKind::Opaque, name);
        editor.set_resource_body(id, std::move(body));
    }

    std::unordered_map<u64, ActorId> by_nodeid_;
    StockLevel*          level_;
    std::size_t          budget_;
    std::size_t          phase_{0};
    std::size_t          cursor_{0};
    std::size_t          table_{0};
    std::vector<ActorId> actor_ids_;
};


constexpr std::string_view kLoadListType = "carchiveresourceWin10";

std::string hex_stem(u64 value) {
    char buffer[24];
    std::snprintf(buffer, sizeof buffer, "0x%016llX", static_cast<unsigned long long>(value));
    return buffer;
}

// The corpus's type directories by type hash: each is named by its engine type name, or "0x<hash>".
std::unordered_map<u64, std::string> type_directories(const std::filesystem::path& corpus_root) {
    std::unordered_map<u64, std::string> dirs;
    std::error_code ec;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(corpus_root, ec)) {
        if (!entry.is_directory(ec)) continue;
        const std::string name = echo::path_utf8(entry.path().filename());
        u64 hash = 0;
        const bool hex = name.starts_with("0x")
                         && std::from_chars(name.data() + 2, name.data() + name.size(), hash, 16).ptr == name.data() + name.size();
        dirs.emplace(hex ? hash : static_cast<u64>(rad_hash(name)), name);
    }
    return dirs;
}

using FileKey = std::pair<u64, u64>;   // (type, name)

// Every (type, name) the game's own levels load, sorted: the files the game ships, which a level
// references and never carries. The roster's levels' load lists count, and the load lists those
// name; no other list does, so a file this map shares with another custom map stays its own.
std::vector<FileKey> listed_by_game_levels(const StockLevelSource& src, std::vector<Diagnostic>& diags) {
    const std::filesystem::path& corpus_root = src.corpus_root;
    const std::vector<u64>&      game_levels = src.game_levels;
    const std::string            list_folder = corpus_type(src, kLoadListType);
    const u64 list_type = static_cast<u64>(rad_hash(list_folder));
    std::unordered_map<u64, std::filesystem::path> archives;
    std::error_code ec;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(corpus_root / list_folder, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string stem = echo::path_utf8(entry.path().stem());
        u64 hash = 0;
        const bool hex = stem.starts_with("0x")
                         && std::from_chars(stem.data() + 2, stem.data() + stem.size(), hash, 16).ptr == stem.data() + stem.size();
        archives.emplace(hex ? hash : static_cast<u64>(rad_hash(stem)), entry.path());
    }
    std::vector<FileKey> listed;
    std::unordered_set<u64> visited;
    std::vector<u64> pending(game_levels.begin(), game_levels.end());
    while (!pending.empty()) {
        const u64 archive_name = pending.back();
        pending.pop_back();
        if (!visited.insert(archive_name).second) continue;
        const auto archive = archives.find(archive_name);
        if (archive == archives.end()) continue;
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(archive->second);
        Result<LoadList> list = bytes.has_value() ? decode_load_list(bytes.value()) : Result<LoadList>(std::vector<Diagnostic>{});
        if (!list.has_value()) {
            diags.push_back({Severity::Warning, "IMP.OWN.ARCHIVE",
                             "a game level's load list could not be read, so a file only it lists counts as this map's own: "
                                 + echo::path_utf8(archive->second),
                             list_folder, {}});
            continue;
        }
        for (const FileKey& key : list.value().entries) {
            listed.push_back(key);
            if (key.first == list_type) pending.push_back(key.second);
        }
    }
    std::sort(listed.begin(), listed.end());
    listed.erase(std::unique(listed.begin(), listed.end()), listed.end());
    return listed;
}

// A custom map's own files: each one its load list names that no game level lists and that is not
// named after the level (those are carried by type). A listed file the data folder lacks, or a volume
// texture its scene uses that nothing lists, refuses the import: the export would ship a level that
// references a file no package and no game holds.
Result<std::vector<model::CarriedFile>> carry_own_files(const StockLevelSource& src, const model::CarriedFile& archive,
                                                         const std::optional<std::vector<u8>>& scene) {
    std::vector<Diagnostic> diags;
    const auto refuse = [&](std::string code, std::string message, std::string subject) {
        diags.push_back({Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}});
    };
    Result<std::vector<u8>> archive_bytes = fs_bytes::read_all_bytes(src.corpus_root / archive.locator);
    Result<LoadList> list = archive_bytes.has_value() ? decode_load_list(archive_bytes.value()) : Result<LoadList>(std::vector<Diagnostic>{});
    if (!list.has_value()) {
        refuse("IMP.OWN.LOAD_LIST", "this map's load list does not decode, so the files its package carries cannot be found",
               archive.locator);
        return Result<std::vector<model::CarriedFile>>(std::move(diags));
    }

    const std::vector<FileKey> shipped_by_game = listed_by_game_levels(src, diags);
    const auto game_ships = [&](FileKey key) { return std::binary_search(shipped_by_game.begin(), shipped_by_game.end(), key); };
    const u64 level_hash = static_cast<u64>(rad_hash(src.level_name));
    const u64 parent_hash = src.parent_name.empty() ? 0 : static_cast<u64>(rad_hash(src.parent_name));
    // Files another import owns, which the export writes again from the data folder: "<level>_map_settings"
    // and "<level>_arena_rules" (the rules import, with the redirect that makes the game read the arena
    // file) and every script resource (the script import ships each with its DLL). Carried too, they
    // would ship twice under one key.
    const Result<keys::LevelDerivedKey> map_settings = keys::map_settings(src.level_name);
    const Result<keys::LevelDerivedKey> arena_rules = keys::arena_rules(src.level_name);
    const u64 settings_hash = map_settings.has_value() ? static_cast<u64>(map_settings.value().hash) : 0;
    const u64 arena_rules_hash = arena_rules.has_value() ? static_cast<u64>(arena_rules.value().hash) : 0;
    const u64 script_type = static_cast<u64>(rad_hash(corpus_type(src, "CScriptResourceWin10")));
    const auto other_import_owns = [&](const FileKey& key) {
        return key.first == script_type || key.second == settings_hash || key.second == arena_rules_hash;
    };

    std::vector<FileKey> own;
    for (const FileKey& key : list.value().entries) {
        if (key.second != level_hash && key.second != parent_hash && !other_import_owns(key) && !game_ships(key)) own.push_back(key);
    }
    std::sort(own.begin(), own.end());
    own.erase(std::unique(own.begin(), own.end()), own.end());

    if (scene) {
        const Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(*scene);
        const Result<codecs::IrradianceVolumesData> volumes =
            decoded.has_value() && !decoded.value().irradiance_volumes.empty()
                ? codecs::decode_irradiance_volumes(decoded.value().irradiance_volumes)
                : Result<codecs::IrradianceVolumesData>(codecs::IrradianceVolumesData{});
        const u64 texture_type = static_cast<u64>(rad_hash(corpus_type(src, "cgtextureresourceWin10")));
        if (volumes.has_value()) {
            const codecs::IrradianceVolumesData& v = volumes.value();
            for (const std::vector<u64>* table : {&v.texturenames, &v.diffusetexturenames, &v.dirshadowvolumenames, &v.lightshadowvolumenames}) {
                for (u64 name : *table) {
                    // 0 and ~0 are the engine's "no texture" (Quest lowspec volumes carry ~0), never a file.
                    if (name == 0 || name == ~0ull) continue;
                    const FileKey key{texture_type, name};
                    if (std::binary_search(own.begin(), own.end(), key) || game_ships(key)) continue;
                    refuse("IMP.OWN.UNLISTED",
                           "this map's lighting volumes use texture " + hex_stem(name)
                               + ", which neither its own load list nor any of the game's levels lists, so it would export without it",
                           src.level_name);
                }
            }
        }
    }

    // The stage overlays the corpus: an own file is read from files_root when the stage holds it.
    const std::unordered_map<u64, std::string> corpus_dirs = type_directories(src.corpus_root);
    const std::unordered_map<u64, std::string> stage_dirs =
        reads_stage(src) ? type_directories(src.files_root) : std::unordered_map<u64, std::string>{};
    std::vector<model::CarriedFile> files;
    files.reserve(own.size());
    for (const auto& [type, name] : own) {
        std::error_code ec;
        const std::filesystem::path* root = &src.files_root;
        const std::unordered_map<u64, std::string>* dirs = &stage_dirs;
        auto dir = stage_dirs.find(type);
        if (dir == stage_dirs.end() || !std::filesystem::is_regular_file(src.files_root / dir->second / (hex_stem(name) + ".bin"), ec)) {
            root = &src.corpus_root;
            dirs = &corpus_dirs;
            dir = corpus_dirs.find(type);
        }
        const std::filesystem::path locator =
            std::filesystem::path(dir != dirs->end() ? dir->second : hex_stem(type)) / (hex_stem(name) + ".bin");
        if (dir == dirs->end() || !std::filesystem::is_regular_file(*root / locator, ec)) {
            refuse("IMP.OWN.MISSING",
                   "this map's load list names file " + echo::generic_path_utf8(locator)
                       + ", which is not in the data folder and no level of the game lists, so the map would export without it",
                   src.level_name);
            continue;
        }
        const auto carry = [&](const std::string& type_dir, const std::filesystem::path& at) {
            const std::filesystem::path located = root == &src.corpus_root ? at : *root / at;
            Result<model::CarriedFile> file = carry_file(src.corpus_root, located, document_type(src, type_dir), src.level_name, src.parent_name);
            for (const Diagnostic& d : file.diagnostics()) diags.push_back(d);
            if (!file.has_value()) return;
            file.value().name = name;
            files.push_back(std::move(file.value()));
        };
        carry(dir->second, locator);

        // A resource's pixel or vertex data travels in its "<type>gpu" sidecar under the same name. No
        // load list names that type, so the sidecar joins with the file that does.
        const auto sidecar_dir = dirs->find(static_cast<u64>(rad_hash(dir->second + "gpu")));
        const std::filesystem::path sidecar =
            std::filesystem::path(sidecar_dir != dirs->end() ? sidecar_dir->second : dir->second + "gpu") / locator.filename();
        if (sidecar_dir != dirs->end() && std::filesystem::is_regular_file(*root / sidecar, ec)) {
            carry(sidecar_dir->second, sidecar);
        } else if (dir->second == corpus_type(src, "cgtextureresourceWin10")) {
            refuse("IMP.OWN.MISSING",
                   "this map's texture " + echo::generic_path_utf8(locator) + " has no pixel data (" + echo::generic_path_utf8(sidecar)
                       + ") in the data folder, so the map would export a texture the game cannot draw",
                   src.level_name);
        }
    }
    if (std::any_of(diags.begin(), diags.end(), [](const Diagnostic& d) { return d.severity == Severity::Blocking; })) {
        return Result<std::vector<model::CarriedFile>>(std::move(diags));
    }
    Result<std::vector<model::CarriedFile>> carried(std::move(files));
    for (const Diagnostic& d : diags) carried.add(d);
    return carried;
}
}  // namespace

static Result<ImportReport> import_level_files(model::CommandStack& stack, const StockLevelSource& src) {
    std::vector<Diagnostic> diags;
    StockLevel level;
    if (!is_plain_file_name(src.level_name)) {
        diags.push_back({Severity::Blocking, "IMP.LEVEL_NAME", "\"" + src.level_name + "\" can't be the name of a game level.", src.level_name, {}});
        return Result<ImportReport>(std::move(diags));
    }

    // The denominator: every file the level actually ships. It is enumerated from the extract
    // rather than from our own type list, so a type we cannot decode still shows up in the report.
    std::error_code ec;
    const std::string stem = hash_stem(src.level_name);
    for (const auto& entry : std::filesystem::directory_iterator(level_root(src), ec)) {
        if (!entry.is_directory()) continue;
        std::filesystem::path candidate = entry.path() / (src.level_name + ".bin");
        if (!std::filesystem::exists(candidate, ec)) candidate = entry.path() / (stem + ".bin");
        if (!std::filesystem::exists(candidate, ec)) continue;
        ImportTypeRow row;
        row.type_name = document_type(src, echo::path_utf8(entry.path().filename()));
        row.bytes = static_cast<std::size_t>(std::filesystem::file_size(candidate, ec));
        level.report.types.push_back(std::move(row));
    }
    if (level.report.types.empty()) {
        diags.push_back({Severity::Blocking, "IMP.NOLEVEL",
                         "no file named '" + src.level_name + ".bin' or '" + stem + ".bin' under "
                             + echo::path_utf8(level_root(src)),
                         src.level_name, {}});
        return Result<ImportReport>(std::move(diags));
    }
    std::stable_sort(level.report.types.begin(), level.report.types.end(),
                     [](const ImportTypeRow& a, const ImportTypeRow& b) {
                         return a.type_name < b.type_name;
                     });
    for (const ImportTypeRow& row : level.report.types) {
        ++level.report.files_present;
        level.report.bytes_present += row.bytes;
    }

    const auto mark = [&](std::string_view type_name, std::size_t bytes, bool ok, std::string why) {
        for (ImportTypeRow& row : level.report.types) {
            if (row.type_name != type_name) continue;
            row.decoded = ok;
            row.blocked_by = std::move(why);
            if (ok) {
                ++level.report.files_decoded;
                level.report.bytes_decoded += bytes;
            }
            return;
        }
    };

    const auto load = [&](std::string_view type_name) -> std::optional<std::vector<u8>> {
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file_of(src, type_name));
        if (!bytes.has_value()) return std::nullopt;
        return std::move(bytes.value());
    };

    if (const auto bytes = load(codecs::level_info_emitter().type_name)) {
        Result<Symbol64> parent = codecs::decode_level_info_parent(*bytes);
        for (const Diagnostic& d : parent.diagnostics()) diags.push_back(d);
        if (parent.has_value()) {
            level.parent = parent.value();
            level.has_parent = true;
            mark(codecs::level_info_emitter().type_name, bytes->size(), true, {});
            const u64 expected = src.parent_name.empty()
                                     ? codecs::kUnsetSymbol
                                     : static_cast<u64>(rad_hash(src.parent_name));
            if (static_cast<u64>(level.parent) != expected) {
                diags.push_back({Severity::Blocking, "IMP.PARENT.MISMATCH",
                                 "the level's declared parent is not rad_hash(parent_level_name); "
                                 "the project settings and the level disagree",
                                 src.level_name, {}});
            }
        }
    }

    if (const auto cubes = load(kProbeCubesTypeName)) level.environment = codecs::probe_environment(*cubes);

    if (const auto bytes = load(kGameLevelTypeName); bytes && bytes->size() > codecs::kGameLevelFlagsOffset)
        level.own_post_effects = ((*bytes)[codecs::kGameLevelFlagsOffset] & codecs::kOwnPostEffectsBit) != 0;

    // ★ THE LOOK. Carried verbatim, and the coverage row says so: this is the one type here that
    //   is modelled as BYTES rather than decoded into fields, because 1,076 of its 1,416 bytes are
    //   not understood by anything in this tree. Counting it as decoded would overstate coverage;
    //   leaving it out of the Document would mean an edited look could not survive a save.
    if (const auto bytes = load(kPostProcessTypeName)) {
        if (bytes->size() == kPostProcessBytes) {
            level.post_process = *bytes;
            level.has_post_process = true;
            mark(kPostProcessTypeName, bytes->size(), false,
                 "carried as raw bytes: 340 of its 1416 bytes are mapped by "
                 "renderer/look_constants and the rest are not understood, so it round-trips "
                 "rather than decoding into fields");
        } else {
            mark(kPostProcessTypeName, bytes->size(), false,
                 "CGFullScreenEffectSettings is exactly 1416 bytes and this blob is not, so it is "
                 "not modelled; it is carried byte-for-byte instead");
        }
    }

    if (const auto bytes = load(codecs::actor_table_emitter().type_name)) {
        Result<codecs::ActorTable> table = codecs::decode_actor_table(*bytes);
        for (const Diagnostic& d : table.diagnostics()) diags.push_back(d);
        if (table.has_value()) {
            level.actors = std::move(table.value());
            level.has_actors = true;
            level.report.actors = level.actors.rows.size();
            mark(codecs::actor_table_emitter().type_name, bytes->size(), true, {});
        } else {
            mark(codecs::actor_table_emitter().type_name, bytes->size(), false,
                 "CActorDataResource did not decode");
        }
    }

    if (const auto bytes = load(codecs::component_space_emitter().type_name)) {
        Result<codecs::ComponentSpace> space = codecs::decode_component_space(*bytes);
        for (const Diagnostic& d : space.diagnostics()) diags.push_back(d);
        if (space.has_value()) {
            level.space = std::move(space.value());
            level.has_space = true;
            mark(codecs::component_space_emitter().type_name, bytes->size(), true, {});
        }
    }

    for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) {
        const auto bytes = load(emitter.type_name);
        if (!bytes) continue;
        Result<codecs::CrTable> table = codecs::decode_cr_table(emitter, *bytes);
        for (const Diagnostic& d : table.diagnostics()) diags.push_back(d);
        if (!table.has_value()) {
            mark(emitter.type_name, bytes->size(), false, "the CR table did not decode");
            continue;
        }
        mark(emitter.type_name, bytes->size(), true, {});
        level.tables.emplace_back(&emitter, std::move(table.value()));
    }

    // Every file we did not decode is a TRACKED GAP and is named, because 04 §4.2 makes an
    // un-LOCKED layout a failure state rather than an excuse state.
    for (ImportTypeRow& row : level.report.types) {
        if (!row.decoded && row.blocked_by.empty()) {
            row.blocked_by = "no LOCKED layout for this type";
        }
    }

    // ── Admissibility, BEFORE anything is written into the Document ─────────────────────────────
    // A table is modellable only if every record names an actor this level owns and no two records
    // claim the same (actor, instance name). SR-G2-UNIQUENAME makes the second unrepresentable, so
    // a level that ships one cannot be imported and the blocking TYPES are named — the whole table
    // is refused rather than quietly losing the rows that lost the race (04 §4.2, 07 §2.1).
    {
        std::unordered_set<u64> owned;
        for (const codecs::ActorRow& row : level.actors.rows) owned.insert(static_cast<u64>(row.nodeid));

        // ★ THE KEY IS (ACTOR, COMPONENT SYSTEM, INSTANCE NAME) — SR-G2-UNIQUENAME2 [VERIFIED],
        //   our notes. The engine's instance key table is
        //   CSimpleKeyTable<u16, CSimpleTable, SComponentID{SActor, CSymbol64}> and there is ONE
        //   PER COMPONENT SYSTEM, so a name can only collide inside one system. Keying this map on
        //   (actor, name) alone refused 34 legitimate corpus triples — each a CTransform +
        //   CFrustumCull + COcclusionCull set that CBaseInstanceModelCS addresses with a SINGLE
        //   symbol, so forcing them apart would have broken rendering rather than fixed anything.
        //   RE-KEYED, NOT LOOSENED: a duplicate inside one system is still Blocking.
        using Claim = std::tuple<u64, u64, u64>;   // actor nodeid, system key, instance name
        std::map<Claim, std::vector<std::string_view>> claims;
        for (const codecs::ActorRow& row : level.actors.rows) {
            claims[{static_cast<u64>(row.nodeid),
                    static_cast<u64>(codecs::actor_extras_system()),
                    static_cast<u64>(codecs::actor_extras_instance_name())}]
                .push_back(codecs::actor_table_emitter().type_name);
        }
        std::map<std::string_view, std::size_t> unowned;
        for (const auto& table : level.tables) {
            for (const codecs::ComponentRecord& record : table.second.records) {
                const u64 owner = static_cast<u64>(record.owner);
                if (owned.find(owner) == owned.end()) {
                    ++unowned[table.first->type_name];
                    continue;
                }
                claims[{owner, static_cast<u64>(table.first->system),
                        static_cast<u64>(record.instance_name)}]
                    .push_back(table.first->type_name);
            }
        }
        std::map<std::string_view, std::size_t> collisions;
        for (const auto& claim : claims) {
            if (claim.second.size() < 2) continue;
            for (std::string_view type_name : claim.second) ++collisions[type_name];
        }

        const auto leave_unmodelled = [&](std::string_view type_name, const char* code, std::string why) {
            for (ImportTypeRow& row : level.report.types) {
                if (row.type_name != type_name || !row.decoded) continue;
                row.decoded = false;
                row.blocked_by = why;
                --level.report.files_decoded;
                level.report.bytes_decoded -= row.bytes;
                // The import goes on: the type is not modelled, so its file travels as the stock bytes.
                diags.push_back({Severity::Warning, code, std::move(why) + "; the file travels as stock bytes and its records cannot be edited",
                                 std::string(type_name), {}});
                return;
            }
        };
        for (const auto& entry : unowned) {
            leave_unmodelled(entry.first, "IMP.RECORD.UNOWNED",
                   std::to_string(entry.second)
                       + " record(s) name an actor this level's actor table does not contain");
        }
        for (const auto& entry : collisions) {
            leave_unmodelled(entry.first, "IMP.RECORD.NAMECLASH",
                   std::to_string(entry.second)
                       + " record(s) share an (actor, component system, instance name) with "
                         "another record; that system's key table rejects the second insert, so the "
                         "component would be silently unaddressable (SR-G2-UNIQUENAME2)");
        }
        level.tables.erase(
            std::remove_if(level.tables.begin(), level.tables.end(),
                           [&](const auto& table) {
                               return unowned.count(table.first->type_name) != 0
                                      || collisions.count(table.first->type_name) != 0;
                           }),
            level.tables.end());
    }

    // Whether a placement, collision or visibility file holds the level identity, which modelling it
    // would drop. None does on the 32 stock levels, and the export writes none into these files, so
    // in a custom map's (the export's own output) the map's name hash is data: an object or node that
    // shares the map's name, like mpl_arena_a's "arena" under a map called arena. Counting it would
    // carry the scene for one name and model it for another.
    const auto holds_level_identity = [&](std::span<const u8> bytes) {
        return (!src.carry_own_files && !find_level_hash(bytes, static_cast<u64>(rad_hash(src.level_name))).empty())
               || (!src.parent_name.empty() && !find_level_hash(bytes, static_cast<u64>(rad_hash(src.parent_name))).empty());
    };

    // The scene and static-instance files are modelled when their bytes hold no level identity and
    // the actor table decoded, since the pairing needs it. Otherwise they stay carried, exactly as
    // before.
    if (level.has_actors) {
        const auto model_placement_file = [&](std::string_view type_name, auto&& build,
                                              std::optional<model::OpaqueBody>& out) {
            const auto bytes = load(type_name);
            if (!bytes || holds_level_identity(*bytes)) return;
            Result<model::OpaqueBody> body = build(*bytes);
            for (const Diagnostic& d : body.diagnostics()) diags.push_back(d);
            if (!body.has_value()) return;
            out = std::move(body.value());
            mark(type_name, bytes->size(), true, {});
        };
        model_placement_file(codecs::scene_emitter().type_name,
                             [&](std::span<const u8> bytes) { return scene_model(bytes, level.actors); },
                             level.scene);
        model_placement_file(codecs::static_instance_emitter().type_name,
                             [](std::span<const u8> bytes) -> Result<model::OpaqueBody> {
                                 Result<codecs::StaticInstanceResource> si =
                                     codecs::decode_static_instance_resource(bytes);
                                 if (!si.has_value()) {
                                     return Result<model::OpaqueBody>(std::vector<Diagnostic>(
                                         si.diagnostics().begin(), si.diagnostics().end()));
                                 }
                                 return codecs::static_instance_model_to_body(
                                     std::vector<u8>(bytes.begin(), bytes.end()));
                             },
                             level.static_instances);
        // The UV pool is modelled with the table that addresses it, so the export can append to both.
        if (level.static_instances) {
            Result<std::vector<u8>> table_bytes = codecs::static_instance_model_from_body(*level.static_instances);
            Result<codecs::StaticInstanceResource> table =
                table_bytes.has_value() ? codecs::decode_static_instance_resource(table_bytes.value())
                                        : Result<codecs::StaticInstanceResource>(std::vector<Diagnostic>{});
            if (table.has_value()) {
                const u64 pool_bytes = table.value().lightmap_uv_bytes;
                model_placement_file(codecs::lightmap_uv_emitter().type_name,
                                     [pool_bytes](std::span<const u8> bytes) -> Result<model::OpaqueBody> {
                                         if (bytes.size() != pool_bytes) {
                                             return Result<model::OpaqueBody>({{Severity::Warning, "IMP.LIGHTUV.SIZE",
                                                 "the lightmap UV pool is not the size the static-instance table "
                                                 "gives it, so it travels as stock bytes",
                                                 std::string(codecs::lightmap_uv_emitter().type_name), {}}});
                                         }
                                         return codecs::lightmap_uv_model_to_body(std::vector<u8>(bytes.begin(), bytes.end()));
                                     },
                                     level.lightmap_uvs);
            }
        }

        // The three collision files are modelled together or not at all: the export derives the
        // material map and the solver bodies from the same ownership as the raycast tree.
        const auto bvh = load(codecs::bvh_emitter().type_name);
        const auto materials = load(codecs::material_types_emitter().type_name);
        const auto physics = load(codecs::physics_emitter().type_name);
        if (src.model_collision && src.type_suffix == "Win10" && bvh && materials && physics && !holds_level_identity(*bvh) && !holds_level_identity(*materials)
            && !holds_level_identity(*physics)) {
            Result<CollisionModels> models = model_collision(*bvh, *materials, *physics, level.actors, level.tables, src.corpus_root);
            if (models.has_value()) {
                level.collision = std::move(models.value());
                mark(codecs::bvh_emitter().type_name, bvh->size(), true, {});
                mark(codecs::material_types_emitter().type_name, materials->size(), true, {});
                mark(codecs::physics_emitter().type_name, physics->size(), true, {});
            } else {
                diags.push_back({Severity::Warning, "IMP.COLLISION.CARRIED",
                                 "the collision files did not decode, so they travel as stock bytes and "
                                 "will not follow edited props",
                                 "collision", {}});
            }
        }
    }

    // Visibility is modelled when it decodes and holds no level identity; the occluder table when the
    // level's hash appears only as a row's mesh name.
    const u64 level_hash = static_cast<u64>(rad_hash(src.level_name));
    if (const auto bytes = load(codecs::visibility_emitter().type_name);
        bytes && !holds_level_identity(*bytes) && codecs::decode_visibility_resource(*bytes).has_value()) {
        level.visibility = codecs::visibility_model_to_body(*bytes);
        mark(codecs::visibility_emitter().type_name, bytes->size(), true, {});
    }
    if (const auto bytes = load(codecs::occluder_mesh_cr_emitter().type_name);
        bytes && (src.parent_name.empty()
                  || find_level_hash(*bytes, static_cast<u64>(rad_hash(src.parent_name))).empty())) {
        Result<model::OpaqueBody> body = codecs::occluder_model_to_body(*bytes, level_hash);
        if (body.has_value()) {
            level.occluders = std::move(body.value());
            mark(codecs::occluder_mesh_cr_emitter().type_name, bytes->size(), true, {});
        }
    }

    // Every file the Document does not hold travels byte-for-byte, so an export
    // under a new name still ships the whole level. A file that cannot be carried refuses the
    // import: a level short by one file would export without it and nothing downstream would know.
    bool carry_failed = false;
    for (ImportTypeRow& row : level.report.types) {
        const bool in_document =
            row.decoded || (row.type_name == kPostProcessTypeName && level.has_post_process);
        if (in_document) continue;
        const std::filesystem::path locator =
            level_locator(src, std::filesystem::path(corpus_type(src, row.type_name)) / file_of(src, row.type_name).filename());
        Result<model::CarriedFile> file =
            carry_file(src.corpus_root, locator, row.type_name, src.level_name,
                       src.parent_name);
        for (const Diagnostic& d : file.diagnostics()) diags.push_back(d);
        if (!file.has_value()) {
            carry_failed = true;
            continue;
        }
        row.carried = true;
        level.report.carried.files.push_back(std::move(file.value()));
    }
    if (carry_failed) return Result<ImportReport>(std::move(diags));

    if (src.carry_own_files) {
        std::vector<model::CarriedFile>& carried = level.report.carried.files;
        const auto archive = std::find_if(carried.begin(), carried.end(),
                                          [](const model::CarriedFile& f) { return f.type_name == kLoadListType; });
        if (archive == carried.end()) {
            diags.push_back({Severity::Blocking, "IMP.OWN.LOAD_LIST",
                             "this map has no load list, so the files its package carries cannot be found", src.level_name, {}});
            return Result<ImportReport>(std::move(diags));
        }
        Result<std::vector<model::CarriedFile>> own = carry_own_files(src, *archive, load(codecs::scene_emitter().type_name));
        for (const Diagnostic& d : own.diagnostics()) diags.push_back(d);
        if (!own.has_value()) return Result<ImportReport>(std::move(diags));
        carried.insert(carried.end(), std::make_move_iterator(own.value().begin()), std::make_move_iterator(own.value().end()));
        std::sort(carried.begin(), carried.end(), [](const model::CarriedFile& a, const model::CarriedFile& b) {
            return std::tie(a.type_name, a.name) < std::tie(b.type_name, b.name);
        });
    }

    Replay replay(level, 256);
    stack.run_bulk(replay, std::chrono::milliseconds(8));
    for (const Diagnostic& d : stack.diagnostics()) diags.push_back(d);

    Result<ImportReport> result(std::move(level.report));
    for (const Diagnostic& d : diags) result.add(d);
    return result;
}

bool model_carried_table(model::DocumentEditor& editor, const model::Document& doc, const codecs::CrEmitter& emitter,
                         std::span<const u8> bytes) {
    const auto table_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(emitter.type_name)));
    if (std::any_of(doc.resources.begin(), doc.resources.end(), [&](const model::Resource& r) { return r.name == table_name; })) {
        return false;
    }
    Result<codecs::CrTable> table = codecs::decode_cr_table(emitter, bytes);
    if (!table.has_value()) return false;

    // The import's admissibility rule: every row on an actor of this level, no (actor, name) twice in
    // the system.
    std::unordered_map<u64, const model::Actor*> by_nodeid;
    for (const model::Actor& actor : doc.actors) by_nodeid.emplace(static_cast<u64>(actor.nodeid), &actor);
    std::vector<ActorId> owners;
    owners.reserve(table.value().records.size());
    std::set<std::pair<u32, u64>> claimed;
    for (const codecs::ComponentRecord& record : table.value().records) {
        const auto it = by_nodeid.find(static_cast<u64>(record.owner));
        if (it == by_nodeid.end()) return false;
        const model::Actor& actor = *it->second;
        const bool held = std::any_of(actor.components.begin(), actor.components.end(), [&](const model::ComponentInstance& c) {
            return c.system == emitter.system && c.instance_name == record.instance_name;
        });
        if (held || !claimed.emplace(static_cast<u32>(actor.id), static_cast<u64>(record.instance_name)).second) return false;
        owners.push_back(actor.id);
    }

    for (std::size_t i = 0; i < owners.size(); ++i) write_component(editor, owners[i], emitter, table.value().records[i]);
    const ResourceId id = editor.create_resource(model::ResourceKind::Opaque, table_name);
    editor.set_resource_body(id, codecs::table_meta_to_body(emitter, table.value()));
    return true;
}

std::filesystem::path corpus_file(const std::filesystem::path& corpus_root, std::string_view type_name,
                                  std::string_view level_name) {
    return data_file(corpus_root, type_name, level_name, static_cast<u64>(rad_hash(level_name)));
}

Result<std::vector<std::pair<u64, u64>>> game_shipped_keys(const StockLevelSource& src) {
    std::vector<Diagnostic> diags;
    std::vector<FileKey> keys = listed_by_game_levels(src, diags);
    if (!diags.empty()) {
        for (Diagnostic& d : diags) d.severity = Severity::Blocking;
        return Result<std::vector<std::pair<u64, u64>>>(std::move(diags));
    }
    return keys;
}

bool other_import_owns(const StockLevelSource& src, std::pair<u64, u64> key) {
    if (key.first == static_cast<u64>(rad_hash(corpus_type(src, "CScriptResourceWin10")))) return true;
    const Result<keys::LevelDerivedKey> map_settings = keys::map_settings(src.level_name);
    if (map_settings.has_value() && key.second == static_cast<u64>(map_settings.value().hash)) return true;
    const Result<keys::LevelDerivedKey> arena_rules = keys::arena_rules(src.level_name);
    return arena_rules.has_value() && key.second == static_cast<u64>(arena_rules.value().hash);
}

Result<ImportReport> import_stock_level(model::Document& doc, model::CommandStack& stack, const StockLevelSource& src) {
    if (!stack.edits(doc)) {
        return Result<ImportReport>(std::vector{Diagnostic{Severity::Blocking, "IMP.STOCK.STACK_DOC",
                                                           "the import's command stack edits a different document than the one it fills", src.level_name}});
    }
    Result<ImportReport> imported = import_level_files(stack, src);
    if (!imported.has_value()) return imported;
    Result<std::size_t> noded = persist::migrate_scene_nodes(doc);
    if (!noded.has_value()) {
        std::vector<Diagnostic> diags(imported.diagnostics().begin(), imported.diagnostics().end());
        diags.insert(diags.end(), noded.diagnostics().begin(), noded.diagnostics().end());
        return Result<ImportReport>(std::move(diags));
    }
    for (const Diagnostic& d : noded.diagnostics()) imported.add(d);
    if (src.fill_lights) {
        Result<std::size_t> lit = codecs::fill_scene_lights(doc, stack);
        if (!lit.has_value()) {
            std::vector<Diagnostic> diags(imported.diagnostics().begin(), imported.diagnostics().end());
            diags.insert(diags.end(), lit.diagnostics().begin(), lit.diagnostics().end());
            return Result<ImportReport>(std::move(diags));
        }
        for (const Diagnostic& d : lit.diagnostics()) imported.add(d);
    }
    // Last, so that it records the level exactly as the user first sees it; visibility ships the stock PVS
    // only while every actor still matches.
    codecs::record_import_fingerprints(doc);
    return imported;
}

}  // namespace echo::importers
