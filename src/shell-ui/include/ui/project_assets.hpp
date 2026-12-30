#pragma once
// The project's imported models as the Assets panel lists them: where each came from, whether that
// file has changed since, where it is used and what it costs. The source records live beside the
// project (`<project>.imports`), like the editor labels: they describe files outside the Document.
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/collision_model.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/blockout.hpp>

namespace echo::ui {

// A file as it was read: size and write time for a cheap check, the content hash to confirm it.
struct SourceStamp {
    u64 size{};
    i64 write_time{};
    u64 hash{};
    bool operator==(const SourceStamp&) const = default;
};
// Reads the whole file. nullopt when it cannot be read.
std::optional<SourceStamp> stamp_source(const std::filesystem::path&);
// Size and write time only; `hash` is 0. nullopt when the file is missing.
std::optional<SourceStamp> peek_source(const std::filesystem::path&);

struct ImportOrigin {
    std::filesystem::path file;
    f32                   scale{1.f};
    importers::UpAxis     up{importers::UpAxis::Z};
    SourceStamp           stamp;
    std::optional<BlockoutParams> blockout;   // set: an editor-made blockout shape, which has no file
    bool                  separate_objects{};   // the import options re-import uses again (design 3.8)
    bool                  keep_lods{};
    // Named by the project but not chosen by the user on this PC: `file` is empty then, and nothing opens this one.
    std::filesystem::path not_chosen;

    const std::filesystem::path& named_file() const noexcept { return file.empty() ? not_chosen : file; }   // for text
};

// How the import placed its first copy, kept so a copy can be placed the same way once every placement is gone.
// The materials are on the Mesh resources; the components and bake state are rebuilt as the import builds them.
struct PlacementPart {
    codecs::ImportedCollision              collision;
    std::optional<importers::ShadersetRow> row;   // the shaderset row the part was pinned to; nullopt = the level's most used
};
struct PlacementTemplate {
    bool                                  movable{};   // parts under a root object that draws nothing
    std::vector<PlacementPart>            parts;       // in `meshes` order
    std::vector<importers::ImportedLight> lights;      // the file's lights, local to the copy's first object (a movable's root)
};

// Faces of an imported part the user gave their own material, and back faces the editor added (MATERIALS §5.6, §5.8).
// A re-import re-applies them by triangle key; a back face is keyed as the reversed triangle it generated.
struct FaceOverride { u32 part{}; u64 triangle_key{}; u64 material{}; bool back_face{}; };
// Names a triangle by its corner positions and winding: renumbered or rotated corners keep the key, reversed ones do not.
u64 triangle_key(const Vec3& a, const Vec3& b, const Vec3& c);

struct ImportSource {
    std::string      name;       // the name the model was placed under, numbered when taken ("tri_2")
    ImportOrigin     origin;     // the file and options it was last imported with
    std::vector<u64> meshes;     // its parts' Mesh resource names, in part order
    u64              geometry{}; // geometry_hash of the parts that import produced
    std::vector<std::pair<u64, std::string>> materials;   // Material resource name -> the file's material name
    // [part][submesh] -> the Material resource name the file gave that submesh when last imported. A reimport
    // reads a slot holding another material as the user's override of it. Empty: recorded before slots were.
    std::vector<std::vector<u64>> slots;
    std::optional<PlacementTemplate> placement;   // nullopt: recorded before templates, and no copy was seen since
    std::vector<FaceOverride> faces;
    bool auto_reimport{};   // "Always for this model": a change to the file reimports it without asking
    // A blockout's geometry_hash -> the parameters that made it, so an undone change still shows its own.
    std::vector<std::pair<u64, BlockoutParams>> blockout_revisions;
};
using ImportSources = std::vector<ImportSource>;
// The id the source watcher and the Model card's source actions name a record by: its name, hashed.
u64 import_source_id(std::string_view name) noexcept;
const ImportSource* find_import_source(const ImportSources&, u64 id) noexcept;
// Records the blockout parameters of the record's current geometry (a no-op for a file import). Keeps the newest 64.
void note_blockout_revision(ImportSource&);
// The parameters the Document's geometry of a blockout record was made from; nullopt for a file import.
std::optional<BlockoutParams> blockout_params_now(const model::Document&, const ImportSource&);

// Every custom material the project ever made (`<project>.materials`): a mesh export names a custom by its key, so a
// Blender round trip of a key the Document no longer holds still finds its base and label. Deleted ones stay as tombstones.
struct LedgerEntry { u64 key{}; u64 base{}; std::string label; bool deleted{}; };
using MaterialLedger = std::vector<LedgerEntry>;   // sorted by key
std::filesystem::path material_ledger_path(const std::filesystem::path& project);
MaterialLedger read_material_ledger(const std::filesystem::path& project);   // missing or corrupt: empty
bool           write_material_ledger(const std::filesystem::path& project, const MaterialLedger&);
// Every custom material in the Document, and every earlier entry it no longer holds, as a tombstone.
MaterialLedger updated_ledger(const MaterialLedger& before, const model::Document&);
const LedgerEntry* find_ledger_entry(const MaterialLedger&, u64 key);

// Positions, indices and lightmap UVs of the parts, in order.
u64 geometry_hash(std::span<const model::MeshBody* const> parts);

std::filesystem::path import_sources_path(const std::filesystem::path& project);
// A record that does not parse is skipped: the model then lists as imported without a source.
ImportSources read_import_sources(const std::filesystem::path& project);
bool          write_import_sources(const std::filesystem::path& project, const ImportSources&);

enum class SourceState : u8 {
    Current,       // the file is as imported and the Document holds that import
    Changed,       // the file's size or write time differs from the import's
    Missing,       // the file is gone, or the user has not chosen it on this PC
    NotCurrent,    // the file is as imported, but the Document's geometry is not that import (an undo)
    NotRecorded,   // imported before sources were recorded, or the record was lost
};

struct AssetRow {
    std::string             name;
    const ImportSource*     source{};   // null for NotRecorded
    SourceState             state{SourceState::NotRecorded};
    std::vector<ResourceId> meshes, materials, textures;
    std::size_t             placements{};        // actors drawing any of its meshes
    std::size_t             vertices{}, triangles{};
    std::size_t             bytes{};             // geometry and texture data the export ships
    std::size_t             lightmap_uv_parts{}; // parts with a full lightmap UV set
    std::size_t             collision_none{};    // placements with collision preset None
    bool                    unused{};            // no placement: the export drops it, Remove Unused removes it
};

// A texture slot's imported map (MATERIALS_SPLITTER §6.8): the file it was made from, so the slot can offer
// Reload. Kept beside the project as `<project>.textures`, one record per Texture resource name.
struct TextureSource {
    u64                   texture{};   // the Texture resource's name
    std::filesystem::path file;
    SourceStamp           stamp;       // the file when it was read for that import
    u64                   body{};      // texture_body_hash of the body that import produced
    std::filesystem::path not_chosen;  // as in ImportOrigin

    const std::filesystem::path& named_file() const noexcept { return file.empty() ? not_chosen : file; }
};
using TextureSources = std::vector<TextureSource>;
u64 texture_body_hash(const model::TextureBody&);
std::filesystem::path texture_sources_path(const std::filesystem::path& project);
TextureSources read_texture_sources(const std::filesystem::path& project);
bool           write_texture_sources(const std::filesystem::path& project, const TextureSources&);

// The files on this computer the project names that nobody chose here (outside_name.hpp), each once. Empty when the user
// said no to them before. Files that are not there and files on other computers are left out.
std::vector<std::filesystem::path> files_to_ask_about(const std::filesystem::path& project);
// Missing, Changed (size or write time), NotCurrent (`current` is not that import's body: an undo) or Current.
SourceState texture_source_state(const TextureSource&, const model::TextureBody* current,
                                 std::optional<SourceStamp> (*stat)(const std::filesystem::path&) = peek_source);

// One row per recorded import with a mesh in the Document, then one per Document mesh no record
// names. `stat` checks a source file (peek_source in the editor; a test can pass its own).
std::vector<AssetRow> list_project_assets(const model::Document&, const ImportSources&,
                                          std::optional<SourceStamp> (*stat)(const std::filesystem::path&) = peek_source);

}  // namespace echo::ui
