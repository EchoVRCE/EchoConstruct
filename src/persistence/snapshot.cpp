#include "journal_entry.hpp"
#include <bit>
#include "snapshot.hpp"
#include "script_const_codec.hpp"
#include "canvas_edit_codec.hpp"

#include "level_facts_codec.hpp"
#include "scene_node_codec.hpp"

#include <algorithm>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/retired_fields.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/document-model/socket_id.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>

#include <array>
#include <map>
#include <cstring>
#include <unordered_map>

namespace echo::persist {
namespace {

Diagnostic blocking(const char* code, std::string message, std::string subject) {
    return {Severity::Blocking, code, std::move(message), std::move(subject), {}};
}

std::string kind_name(model::ResourceKind kind) {
    if (const model::ResourceKindInfo* info = model::resource_kind_info(kind)) {
        return std::string(info->type_name);
    }
    return "resource kind " + std::to_string(static_cast<u32>(kind));
}

void write_value(ByteWriter& w, const model::FieldValue& value) {
    w.u8v(static_cast<u8>(value.kind));
    switch (value.kind) {
        case registry::ValueKind::U32: w.u32v(std::get<u32>(value.v)); break;
        case registry::ValueKind::I32: w.i32v(std::get<i32>(value.v)); break;
        case registry::ValueKind::F32: w.f32v(std::get<f32>(value.v)); break;
        case registry::ValueKind::U64: w.u64v(std::get<u64>(value.v)); break;
        case registry::ValueKind::Sym: w.u64v(static_cast<u64>(std::get<Symbol64>(value.v))); break;
        case registry::ValueKind::Vec3: {
            const Vec3 v = std::get<Vec3>(value.v);
            w.f32v(v.x);
            w.f32v(v.y);
            w.f32v(v.z);
            break;
        }
        case registry::ValueKind::Quat: {
            const Quat q = std::get<Quat>(value.v);
            w.f32v(q.x);
            w.f32v(q.y);
            w.f32v(q.z);
            w.f32v(q.w);
            break;
        }
        case registry::ValueKind::Bytes: w.blob(std::get<std::vector<u8>>(value.v)); break;
        case registry::ValueKind::Ref: w.u32v(static_cast<u32>(std::get<ResourceId>(value.v))); break;
    }
}

// A kind byte read off disk indexes a variant alternative, so it is checked BEFORE it is used
// rather than trusted into a std::get that a corrupt file would turn into undefined behaviour.
bool read_value(ByteReader& r, model::FieldValue& out) {
    const u8 kind = r.u8v();
    if (!r.ok() || kind > static_cast<u8>(registry::ValueKind::Ref)) return false;
    out.kind = static_cast<registry::ValueKind>(kind);
    switch (out.kind) {
        case registry::ValueKind::U32: out.v = r.u32v(); break;
        case registry::ValueKind::I32: out.v = r.i32v(); break;
        case registry::ValueKind::F32: out.v = r.f32v(); break;
        case registry::ValueKind::U64: out.v = r.u64v(); break;
        case registry::ValueKind::Sym: out.v = static_cast<Symbol64>(r.u64v()); break;
        case registry::ValueKind::Vec3: {
            Vec3 v;
            v.x = r.f32v();
            v.y = r.f32v();
            v.z = r.f32v();
            out.v = v;
            break;
        }
        case registry::ValueKind::Quat: {
            Quat q;
            q.x = r.f32v();
            q.y = r.f32v();
            q.z = r.f32v();
            q.w = r.f32v();
            out.v = q;
            break;
        }
        case registry::ValueKind::Bytes: out.v = r.blob(); break;
        case registry::ValueKind::Ref: out.v = static_cast<ResourceId>(r.u32v()); break;
    }
    return r.ok();
}

// ★ ONLY `OpaqueBody` IS WRITTEN, AND EVERY OTHER ALTERNATIVE IS A NAMED REFUSAL, NOT A DROP.
//   It is the only alternative any codec in this tree produces today. When a mesh codec lands, this
//   must learn to write a MeshBody BEFORE a mesh can be authored — refusing loudly is what makes
//   that a build task instead of a data loss the user discovers three hours of editing later.
//   Same rule as the importer's tracked gaps: a type we cannot handle is NAMED, never carried and
//   never quietly skipped.
// A MeshBody (an imported model) is written behind a spec string no roster row can have, so the
// Opaque layout is unchanged and a project saved before meshes existed still reads. Submesh
// materials are written as the material's NAME: resource ids are reallocated on load.
// Opens the schema-3.1 level section after the game mode.
constexpr u8 kLevelFactsTag = 0x4C;
// Schema 3.7: the same section with the gametype after the facts.
constexpr u8 kLevelFactsGametypeTag = 0x47;
// The 3.7 section with LevelFacts::own_post_effects after the gametype; written only when it is set.
constexpr u8 kLevelFactsPostEffectsTag = 0x46;
// Opens the schema-3.2 scene carriage section after the level section (SE-R). Its presence, even with no
// entries, is what tells the opener that no G9 migration is due.
constexpr u8 kSceneCarriageTag = 0x53;
// Opens the schema-3.3 shape order section after the scene carriage (K3b): each carrier's shapes'
// map1_position, in carrier order. Absent when no shape holds one.
constexpr u8 kShapeOrderTag = 0x4F;
// Then SceneNode::owned_shapes, in carrier order. Absent when no node holds a record.
constexpr u8 kShapeClaimTag = 0x43;
// Schema 3.8 (S4P): Document::script_const_edits, after the shape claims. Absent when there are none.
constexpr u8 kScriptConstTag = 0x45;
constexpr u8 kCanvasEditTag = 0x55;   // U1a: Document::canvas_edits
// Opens the schema-3.4 lights section between the level section and the scene carriage: Document::lights in
// order, each with its LightId, so a journal entry naming a light still names it after a reload.
constexpr u8 kLightsTag = 0x6C;
// Schema 3.9 (X1c): Document::stock_graph_edits after the shape claims, by asset. Absent when none.
constexpr u8 kStockGraphTag = 0x58;
// Schema 3.10 (D2C): ProjectSettings' stock host and the sub-level it replaces, last. Absent when not hosted.
constexpr u8 kHostTag = 0x48;
// Schema 3.11: the suffix of a custom host copy (ProjectSettings::host_copy_suffix), after the host. Absent in place.
constexpr u8 kHostCopyTag = 0x43;
// Schema 3.12: ProjectSettings::play_launch_args, last. Absent when the project uses the Play settings'.
constexpr u8 kLaunchArgsTag = 0x50;
// Schema 3.13 (BACKDROP): Document::hidden_backdrop, last. Absent when every backdrop piece is drawn.
constexpr u8 kHiddenBackdropTag = 0x42;
// Schema 3.14 (BACKDROP2): Document::backdrop_materials, last. Absent when no backdrop piece's material is swapped.
constexpr u8 kBackdropMaterialsTag = 0x4D;
// Schema 3.15 (XLEVEL X4): Document::backdrop_source, last. Absent when the level draws its own backdrop.
constexpr u8 kBackdropSourceTag = 0x44;
// LIGHTFIX29: Document::kept_bakes, last. Absent when no static keeps its bake.
constexpr u8 kKeptBakesTag = 0x4B;
// BACKDEL1: Document::deleted_backdrop, last. Absent when no backdrop piece is deleted.
constexpr u8 kDeletedBackdropTag = 0x52;
// VISZONES: Document::vis_zones, then Document::vis_rules, last, each length-prefixed so an invalid one is refused
// alone (empty, with a warning) and the rest of the project still loads. Absent when empty.
constexpr u8 kVisZonesTag = 0x56;
constexpr u8 kVisRulesTag = 0x76;
// QO1: Document::quest_overrides, last, length-prefixed and refused alone like the visibility sections. Absent when
// the project has none, so a project without them saves byte-identically.
constexpr u8 kQuestOverridesTag = 0x51;
// Quest export: ProjectSettings::export_targets and ::quest_export, last, length-prefixed and refused alone. Absent
// when both are unset, so a project that never set them saves byte-identically.
constexpr u8 kQuestExportTag = 0x54;
constexpr u8 kQuestExportLayout = 1;
// QuestExportSettings::headset_test_pack: a trailing byte, absent when false, so older saves read unchanged.
constexpr u8 kQuestExportTestPack = 1;

void write_quest_export(ByteWriter& w, const ProjectSettings& s) {
    w.u8v(kQuestExportLayout);
    w.u8v(static_cast<u8>((s.export_targets ? 1 : 0) | (s.quest_export ? 2 : 0)));
    if (s.export_targets) w.u8v(static_cast<u8>((s.export_targets->pc ? 1 : 0) | (s.export_targets->quest ? 2 : 0)));
    if (s.quest_export) {
        const QuestExportSettings& q = *s.quest_export;
        w.u8v(static_cast<u8>(q.runtime));
        for (const std::optional<std::string>* text : {&q.headset_level, &q.combat_runtime_version}) {
            w.u8v(*text ? 1 : 0);
            if (*text) w.str(**text);
        }
        if (q.headset_test_pack) w.u8v(kQuestExportTestPack);
    }
}

// False leaves both fields unset: an unknown layout, no field, no target, an unknown runtime or an empty name.
bool read_quest_export(ByteReader& r, ProjectSettings& s) {
    if (r.u8v() != kQuestExportLayout) return false;
    const u8 present = r.u8v();
    if (present == 0 || present > 3) return false;
    std::optional<ExportTargets> targets;
    if (present & 1) {
        const u8 bits = r.u8v();
        if (bits == 0 || bits > 3) return false;
        targets = ExportTargets{(bits & 1) != 0, (bits & 2) != 0};
    }
    std::optional<QuestExportSettings> quest;
    if (present & 2) {
        QuestExportSettings q;
        const u8 runtime = r.u8v();
        if (runtime > static_cast<u8>(QuestRuntime::Nevr)) return false;
        q.runtime = static_cast<QuestRuntime>(runtime);
        for (std::optional<std::string>* text : {&q.headset_level, &q.combat_runtime_version}) {
            const u8 has = r.u8v();
            if (has > 1) return false;
            if (has) *text = r.str();
            if (*text && !is_plain_file_name(**text)) return false;
        }
        if (!r.exhausted()) {
            if (r.u8v() != kQuestExportTestPack) return false;
            q.headset_test_pack = true;
        }
        quest = std::move(q);
    }
    if (!r.ok() || !r.exhausted()) return false;
    s.export_targets = targets;
    s.quest_export = std::move(quest);
    return true;
}
// CDN E5: Document::derived_marks, last, length-prefixed. Absent when no asset was duplicated, so such a project
// saves byte-identically. A marks section that does not read refuses the project: dropping it would ship the
// duplicates as if they were the map's own.
constexpr u8 kDerivedMarksTag = 0x64;
// FW-ORIGIN (2.7): Document::feature_origins, last, length-prefixed and refused alone with a warning like the
// visibility sections. Absent when empty, so a project without records saves byte-identically.
constexpr u8 kFeatureOriginsTag = 0x65;
// FWR-4: the bodies of records sections that did not read (Document::damaged_feature_origins), after the records,
// as u32 count and one blob each. Absent when there are none. Saving them again keeps the damage visible: the file
// stays 4.x, and every open warns again and refuses Export and Publish.
constexpr u8 kDamagedFeatureOriginsTag = 0x66;

// The rows a damaged records section held before the damage, by the names the user sees, for PRJ.ORIGINS.REFUSED.
std::string damaged_origin_names(const model::Document& doc, const std::vector<model::FeatureOrigin>& read) {
    constexpr std::size_t kNamed = 4;
    std::string names;
    const std::size_t named = std::min(read.size(), kNamed);
    for (std::size_t i = 0; i < named; ++i) {
        const model::FeatureOrigin& row = read[i];
        std::string name = row.graph.empty() ? row.gate : row.graph;
        if (row.subject == model::FeatureOrigin::Subject::Actor) {
            name = "an unnamed object";
            for (const model::Actor& a : doc.actors) {
                if (static_cast<u64>(a.nodeid) == row.key) {
                    if (!a.name.empty()) name = readable_actor_name(a.name);
                    break;
                }
            }
        }
        const bool last = i + 1 == read.size();
        names += (i == 0 ? "" : last ? " and " : ", ") + ("\"" + name + "\"");
    }
    if (named < read.size()) names += " and " + std::to_string(read.size() - named) + " more";
    return names;
}
// The smallest light on disk: id, empty name, owner flag, TRS, baked, the row's length and bytes.
constexpr std::size_t kMinLightBytes = 4 + 4 + 1 + 40 + 1 + 4 + model::kSceneLightRowBytes;

constexpr std::string_view kMeshBodySpec = "EMK2-MESHBODY-1";
constexpr std::string_view kTextureBodySpec = "EMK2-TEXBODY-1";
constexpr std::string_view kMaterialBodySpec = "EMK2-MATBODY-1";
// Schema 3.5. The -2 forms append the material and mesh fields MATERIALS_SPLITTER P0 added; a body whose new
// fields are all empty is still written in its -1 form, which a 3.4 build reads.
constexpr std::string_view kMeshBodySpec2 = "EMK2-MESHBODY-2";
// 3 adds the levels of detail past the body's own (FWR-45): count, then per band its mesh name and from/to metres.
constexpr std::string_view kMeshBodySpec3 = "EMK2-MESHBODY-3";
constexpr std::string_view kMeshBodySpec4 = "EMK2-MESHBODY-4";   // spec 3 plus each band's near_submesh
constexpr std::string_view kMaterialBodySpec2 = "EMK2-MATBODY-2";
// Schema 3.6. The -3 form appends a MaterialBody's stock texture bindings (route 4 keeps the stock maps); a body
// without any is still written in its -2 or -1 form, which a 3.5 build reads.
constexpr std::string_view kMaterialBodySpec3 = "EMK2-MATBODY-3";
// The -4 form appends the body's label, user-edited sockets and look (F11 v2.1 P2). A body without a label or edits,
// whose look is the one legacy_body_look derives, is still written in an older form.
constexpr std::string_view kMaterialBodySpec4 = "EMK2-MATBODY-4";
constexpr std::string_view kMaterialEditSpec = "EMK2-MATEDIT-1";
// The -2 form appends the edit's bake light output; an edit without one is still written in its -1 form.
constexpr std::string_view kMaterialEditSpec2 = "EMK2-MATEDIT-2";
// Schema 3.11 (F11). The -3 form carries a custom material's label after the optional light output; an edit without
// a label is still written in its -2 or -1 form, which a 3.10 build reads.
constexpr std::string_view kMaterialEditSpec3 = "EMK2-MATEDIT-3";
// Spec 3 plus, after the label, five f32 (from_lo, from_hi, to, sat_scale, feather) for each HueShift tint, in order.
constexpr std::string_view kMaterialEditSpec4 = "EMK2-MATEDIT-4";
bool g_drop_matedit_label = false;
bool g_drop_matbody_annotation = false;
constexpr std::string_view kModelEditSpec = "EMK2-MODELEDIT-1";
// -2 adds the box cuts after the COLOR0 map; a recipe without cuts is still written as -1.
constexpr std::string_view kModelEditSpec2 = "EMK2-MODELEDIT-2";
// -3 adds the detail levels after the cuts, whose count is then always written.
constexpr std::string_view kModelEditSpec3 = "EMK2-MODELEDIT-3";
constexpr std::string_view kParticleEffectEditSpec = "EMK2-FXEDIT-1";

template <typename T>
void write_array(ByteWriter& w, const std::vector<T>& v) {
    w.blob(std::span<const u8>(reinterpret_cast<const u8*>(v.data()), v.size() * sizeof(T)));
}

template <typename T>
bool read_array(ByteReader& r, std::vector<T>& out) {
    const std::vector<u8> bytes = r.blob();
    if (!r.ok() || bytes.size() % sizeof(T) != 0) return false;
    out.resize(bytes.size() / sizeof(T));
    if (!bytes.empty()) std::memcpy(out.data(), bytes.data(), bytes.size());
    return true;
}

u64 name_of(const std::unordered_map<u32, u64>& names, ResourceId id) {
    const auto found = names.find(static_cast<u32>(id));
    return found == names.end() ? 0 : found->second;
}

void write_sha(ByteWriter& w, const std::array<u8, 32>& sha) {
    for (u8 b : sha) w.u8v(b);
}

std::array<u8, 32> read_sha(ByteReader& r) {
    std::array<u8, 32> sha{};
    for (u8& b : sha) b = r.u8v();
    return sha;
}

void write_params(ByteWriter& w, const std::vector<model::MaterialParam>& params) {
    w.u32v(static_cast<u32>(params.size()));
    for (const model::MaterialParam& p : params) {
        w.u64v(static_cast<u64>(p.name));
        w.u8v(p.count);
        for (f32 v : p.value) w.f32v(v);
    }
}

bool read_params(ByteReader& r, std::vector<model::MaterialParam>& out) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 8 + 1 + 16)) return false;
    out.resize(count);
    for (model::MaterialParam& p : out) {
        p.name = static_cast<Symbol64>(r.u64v());
        p.count = r.u8v();
        for (f32& v : p.value) v = r.f32v();
    }
    return r.ok();
}

void write_symbol_pairs(ByteWriter& w, const std::vector<std::pair<Symbol64, Symbol64>>& pairs) {
    w.u32v(static_cast<u32>(pairs.size()));
    for (const auto& [a, b] : pairs) {
        w.u64v(static_cast<u64>(a));
        w.u64v(static_cast<u64>(b));
    }
}

bool read_symbol_pairs(ByteReader& r, std::vector<std::pair<Symbol64, Symbol64>>& out) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 16)) return false;
    out.resize(count);
    for (auto& [a, b] : out) {
        a = static_cast<Symbol64>(r.u64v());
        b = static_cast<Symbol64>(r.u64v());
    }
    return r.ok();
}

void write_mesh_body(ByteWriter& w, const model::MeshBody& mesh,
                     const std::unordered_map<u32, u64>& material_names) {
    const bool lods = !mesh.lod_tiers.empty();
    const bool lineage = lods || mesh.split_root.has_value() || mesh.geometry_cut;
    w.str(lods ? kMeshBodySpec4 : lineage ? kMeshBodySpec2 : kMeshBodySpec);
    write_array(w, mesh.positions);
    write_array(w, mesh.normals);
    write_array(w, mesh.tangents);
    write_array(w, mesh.uv0);
    write_array(w, mesh.uv1_lightmap);
    write_array(w, mesh.colors_rgba8);
    write_array(w, mesh.indices);
    w.u32v(static_cast<u32>(mesh.submeshes.size()));
    for (const model::MeshSubmesh& sm : mesh.submeshes) {
        w.u32v(sm.first_index);
        w.u32v(sm.index_count);
        w.u64v(name_of(material_names, sm.material));
    }
    if (!lineage) return;
    w.boolv(mesh.split_root.has_value());
    if (mesh.split_root) w.u64v(name_of(material_names, *mesh.split_root));
    w.boolv(mesh.geometry_cut);
    if (!lods) return;
    w.u32v(static_cast<u32>(mesh.lod_tiers.size()));
    for (const model::MeshLodBand& band : mesh.lod_tiers) {
        w.u64v(name_of(material_names, band.mesh));
        w.u32v(std::bit_cast<u32>(band.from_m));
        w.u32v(std::bit_cast<u32>(band.to_m));
        w.u64v(band.near_hash);
        w.u32v(static_cast<u32>(band.near_submesh.size()));
        for (const u32 follows : band.near_submesh) w.u32v(follows);
    }
}

void write_texture_body(ByteWriter& w, const model::TextureBody& texture) {
    w.str(kTextureBodySpec);
    w.u32v(texture.dxgi_format);
    w.boolv(texture.streaming_disabled);
    w.u32v(static_cast<u32>(texture.mips.size()));
    for (const model::TextureMip& mip : texture.mips) {
        w.u32v(mip.width);
        w.u32v(mip.height);
        w.blob(mip.blocks);
    }
}

// Bindings are written by texture NAME and resolved after load, as submesh materials are. The
// shaderset is a stock asset and never a Document resource here, so it is not stored.
void write_material_body(ByteWriter& w, const model::MaterialBody& material,
                         const std::unordered_map<u32, u64>& resource_names) {
    const bool annotated = !g_drop_matbody_annotation && (material.label || !material.user_edited.empty() || material.look != model::legacy_body_look(material));
    const bool stock_bound = annotated || !material.stock_textures.empty();
    const bool extended = stock_bound || !material.params.empty() || material.converted_from.has_value()
                          || material.converted_from_sha != std::array<u8, 32>{};
    w.str(annotated ? kMaterialBodySpec4 : stock_bound ? kMaterialBodySpec3 : extended ? kMaterialBodySpec2 : kMaterialBodySpec);
    w.u16v(material.blendmode);
    w.u16v(material.mattype);
    w.u32v(material.flags);
    write_array(w, std::vector<Vec4>{material.bakecolor});
    w.u32v(static_cast<u32>(material.bindings.size()));
    for (const model::TextureBinding& b : material.bindings) {
        w.u64v(static_cast<u64>(b.input_name));
        const auto name = resource_names.find(static_cast<u32>(b.texture));
        w.u64v(name == resource_names.end() ? 0 : name->second);
    }
    w.u32v(static_cast<u32>(material.scalar_params.size()));
    for (const auto& [name, value] : material.scalar_params) {
        w.u64v(static_cast<u64>(name));
        write_array(w, std::vector<f32>{value});
    }
    if (!extended) return;
    write_params(w, material.params);
    w.boolv(material.converted_from.has_value());
    if (material.converted_from) w.u64v(static_cast<u64>(*material.converted_from));
    write_sha(w, material.converted_from_sha);
    if (stock_bound) write_symbol_pairs(w, material.stock_textures);
    if (!annotated) return;
    w.boolv(material.label.has_value());
    if (material.label) w.str(*material.label);
    w.u32v(static_cast<u32>(material.user_edited.size()));
    for (const model::EditedSocket& socket : material.user_edited) {
        w.u32v(static_cast<u32>(model::saved_text_size(socket)));
        model::write_saved_text(socket, [&](char byte) { w.u8v(static_cast<u8>(byte)); });
    }
    w.u8v(static_cast<u8>(material.look));
}

// Texture bindings are written by NAME, in the order body_refs lists them.
void write_material_edit_body(ByteWriter& w, const model::MaterialEditBody& edit,
                              const std::unordered_map<u32, u64>& resource_names) {
    const bool hue_shifts = std::any_of(edit.texture_tints.begin(), edit.texture_tints.end(),
                                        [](const model::TextureTint& t) { return t.mode == model::TintMode::HueShift; });
    const bool labelled   = (edit.label && !g_drop_matedit_label) || hue_shifts;
    w.str(hue_shifts ? kMaterialEditSpec4 : labelled ? kMaterialEditSpec3 : edit.bake_light_output ? kMaterialEditSpec2 : kMaterialEditSpec);
    w.u64v(static_cast<u64>(edit.base));
    write_sha(w, edit.base_sha);
    write_params(w, edit.params);
    w.u32v(static_cast<u32>(edit.textures.size()));
    for (const model::TextureBinding& b : edit.textures) {
        w.u64v(static_cast<u64>(b.input_name));
        w.u64v(name_of(resource_names, b.texture));
    }
    write_symbol_pairs(w, edit.stock_textures);
    w.u32v(static_cast<u32>(edit.texture_tints.size()));
    for (const model::TextureTint& t : edit.texture_tints) {
        w.u64v(static_cast<u64>(t.input));
        w.u64v(static_cast<u64>(t.base_texture));
        write_sha(w, t.base_sha);
        w.f32v(t.tint.r);
        w.f32v(t.tint.g);
        w.f32v(t.tint.b);
        w.u8v(static_cast<u8>(t.mode));
    }
    if (hue_shifts) {
        w.boolv(edit.bake_light_output.has_value());
        if (edit.bake_light_output) w.f32v(*edit.bake_light_output);
        w.boolv(edit.label && !g_drop_matedit_label);
        if (edit.label && !g_drop_matedit_label) w.str(*edit.label);
        for (const model::TextureTint& t : edit.texture_tints) {
            if (t.mode != model::TintMode::HueShift) continue;
            for (const f32 v : {t.hue.from_lo, t.hue.from_hi, t.hue.to, t.hue.sat_scale, t.hue.feather}) w.f32v(v);
        }
    } else if (labelled) {
        w.boolv(edit.bake_light_output.has_value());
        if (edit.bake_light_output) w.f32v(*edit.bake_light_output);
        w.str(*edit.label);
    } else if (edit.bake_light_output) {
        w.f32v(*edit.bake_light_output);
    }
}

void write_model_edit_body(ByteWriter& w, const model::ModelEditBody& edit) {
    const bool with_bands = !edit.lod_bands.empty();
    w.str(with_bands ? kModelEditSpec3 : edit.cuts.empty() ? kModelEditSpec : kModelEditSpec2);
    w.u64v(static_cast<u64>(edit.base));
    write_sha(w, edit.base_sha);
    w.u32v(static_cast<u32>(edit.kept.size()));
    for (const std::vector<model::KeptRange>& row : edit.kept) {
        w.u32v(static_cast<u32>(row.size()));
        for (const model::KeptRange& k : row) {
            w.u32v(k.first);
            w.u32v(k.count);
        }
    }
    write_symbol_pairs(w, edit.materials);
    w.u32v(static_cast<u32>(edit.colour0_map.size()));
    for (const auto& [from, to] : edit.colour0_map) {
        w.u32v(from);
        w.u32v(to);
    }
    if (edit.cuts.empty() && !with_bands) return;
    w.u32v(static_cast<u32>(edit.cuts.size()));
    for (const model::ModelCut& cut : edit.cuts) {
        for (f32 v : {cut.box.pos.x, cut.box.pos.y, cut.box.pos.z, cut.box.rot.x, cut.box.rot.y, cut.box.rot.z, cut.box.rot.w, cut.box.half.x,
                      cut.box.half.y, cut.box.half.z}) {
            w.f32v(v);
        }
        w.u8v(cut.caps ? 1 : 0);
    }
    if (!with_bands) return;
    w.u32v(static_cast<u32>(edit.lod_bands.size()));
    for (const model::ModelLodBand& band : edit.lod_bands) {
        for (f32 v : {band.from, band.to, band.ratio}) w.f32v(v);
    }
}

bool read_material_edit_body(ByteReader& r, model::MaterialEditBody& edit, std::vector<u64>& refs, std::string_view spec) {
    edit.base = static_cast<Symbol64>(r.u64v());
    edit.base_sha = read_sha(r);
    if (!read_params(r, edit.params)) return false;
    const u32 textures = r.u32v();
    if (!r.plausible(textures, 16)) return false;
    refs.clear();
    for (u32 i = 0; i < textures; ++i) {
        model::TextureBinding b;
        b.input_name = static_cast<Symbol64>(r.u64v());
        refs.push_back(r.u64v());
        edit.textures.push_back(b);
    }
    if (!read_symbol_pairs(r, edit.stock_textures)) return false;
    const u32 tints = r.u32v();
    if (!r.plausible(tints, 8 + 8 + 32 + 12 + 1)) return false;
    edit.texture_tints.resize(tints);
    for (model::TextureTint& t : edit.texture_tints) {
        t.input = static_cast<Symbol64>(r.u64v());
        t.base_texture = static_cast<Symbol64>(r.u64v());
        t.base_sha = read_sha(r);
        t.tint.r = r.f32v();
        t.tint.g = r.f32v();
        t.tint.b = r.f32v();
        t.mode = static_cast<model::TintMode>(r.u8v());
    }
    if (spec == kMaterialEditSpec4) {
        if (r.boolv()) edit.bake_light_output = r.f32v();
        if (r.boolv()) edit.label = r.str();
        for (model::TextureTint& t : edit.texture_tints) {
            if (t.mode != model::TintMode::HueShift) continue;
            t.hue.from_lo   = r.f32v();
            t.hue.from_hi   = r.f32v();
            t.hue.to        = r.f32v();
            t.hue.sat_scale = r.f32v();
            t.hue.feather   = r.f32v();
        }
    } else if (spec == kMaterialEditSpec3) {
        if (r.boolv()) edit.bake_light_output = r.f32v();
        edit.label = r.str();
    } else if (spec == kMaterialEditSpec2) {
        edit.bake_light_output = r.f32v();
    }
    return r.ok();
}

void write_particle_effect_edit_body(ByteWriter& w, const model::ParticleEffectEditBody& edit) {
    w.str(kParticleEffectEditSpec);
    w.u64v(static_cast<u64>(edit.base));
    write_sha(w, edit.base_sha);
    for (u32 at : edit.located) w.u32v(at);
    for (const auto* rows : {&edit.textures, &edit.graphs}) {
        w.u32v(static_cast<u32>(rows->size()));
        for (const auto& [row, key] : *rows) {
            w.u32v(row);
            w.u64v(static_cast<u64>(key));
        }
    }
    w.u32v(static_cast<u32>(edit.defaults.size()));
    for (const model::particle::EffectParam& p : edit.defaults) {
        w.u64v(static_cast<u64>(p.name));
        w.u32v(p.raw_type);
        for (f32 v : p.v) w.u32v(std::bit_cast<u32>(v));
        w.u32v(p.pad);
    }
    w.u32v(static_cast<u32>(edit.emitters.size()));
    for (const model::EffectEmitterRef& e : edit.emitters) {
        w.u64v(static_cast<u64>(e.effect));
        w.u32v(e.emitter);
    }
    w.u8v(edit.label ? 1 : 0);
    if (edit.label) w.str(*edit.label);
}

bool read_particle_effect_edit_body(ByteReader& r, model::ParticleEffectEditBody& edit) {
    edit.base = static_cast<Symbol64>(r.u64v());
    edit.base_sha = read_sha(r);
    for (u32& at : edit.located) at = r.u32v();
    for (auto* rows : {&edit.textures, &edit.graphs}) {
        const u32 n = r.u32v();
        if (!r.plausible(n, 12)) return false;
        rows->resize(n);
        for (auto& [row, key] : *rows) {
            row = r.u32v();
            key = static_cast<Symbol64>(r.u64v());
        }
    }
    const u32 params = r.u32v();
    if (!r.plausible(params, 32)) return false;
    edit.defaults.resize(params);
    for (model::particle::EffectParam& p : edit.defaults) {
        p.name = static_cast<Symbol64>(r.u64v());
        p.raw_type = r.u32v();
        p.type = p.raw_type <= 3 ? static_cast<model::particle::ParamType>(p.raw_type) : model::particle::ParamType::Unknown;
        for (f32& v : p.v) v = std::bit_cast<f32>(r.u32v());
        p.pad = r.u32v();
    }
    const u32 emitters = r.u32v();
    if (!r.plausible(emitters, 12)) return false;
    edit.emitters.resize(emitters);
    for (model::EffectEmitterRef& e : edit.emitters) {
        e.effect = static_cast<Symbol64>(r.u64v());
        e.emitter = r.u32v();
    }
    if (r.u8v() != 0) edit.label = r.str();
    return r.ok();
}

bool read_model_edit_body(ByteReader& r, model::ModelEditBody& edit, std::string_view spec) {
    edit.base = static_cast<Symbol64>(r.u64v());
    edit.base_sha = read_sha(r);
    const u32 rows = r.u32v();
    if (!r.plausible(rows, 4)) return false;
    edit.kept.resize(rows);
    for (std::vector<model::KeptRange>& row : edit.kept) {
        const u32 count = r.u32v();
        if (!r.plausible(count, 8)) return false;
        row.resize(count);
        for (model::KeptRange& k : row) {
            k.first = r.u32v();
            k.count = r.u32v();
        }
    }
    if (!read_symbol_pairs(r, edit.materials)) return false;
    const u32 colours = r.u32v();
    if (!r.plausible(colours, 8)) return false;
    edit.colour0_map.resize(colours);
    for (auto& [from, to] : edit.colour0_map) {
        from = r.u32v();
        to = r.u32v();
    }
    if (spec != kModelEditSpec) {
        const u32 cuts = r.u32v();
        if (!r.plausible(cuts, 41)) return false;
        edit.cuts.resize(cuts);
        for (model::ModelCut& cut : edit.cuts) {
            for (f32* v : {&cut.box.pos.x, &cut.box.pos.y, &cut.box.pos.z, &cut.box.rot.x, &cut.box.rot.y, &cut.box.rot.z, &cut.box.rot.w, &cut.box.half.x,
                           &cut.box.half.y, &cut.box.half.z}) {
                *v = r.f32v();
            }
            cut.caps = r.u8v() != 0;
        }
    }
    if (spec == kModelEditSpec3) {
        const u32 bands = r.u32v();
        if (!r.plausible(bands, 12)) return false;
        edit.lod_bands.resize(bands);
        for (model::ModelLodBand& band : edit.lod_bands) {
            for (f32* v : {&band.from, &band.to, &band.ratio}) *v = r.f32v();
        }
    }
    return r.ok();
}

Status write_body(ByteWriter& w, const model::Resource& resource,
                  const std::unordered_map<u32, u64>& material_names) {
    Status status;
    if (const auto* texture = std::get_if<model::TextureBody>(&resource.body)) {
        write_texture_body(w, *texture);
        return status;
    }
    if (const auto* material = std::get_if<model::MaterialBody>(&resource.body)) {
        write_material_body(w, *material, material_names);
        return status;
    }
    // ★ A PostProcessBody IS RAW BYTES, AND IT IS WRITTEN AS RAW BYTES. It carries the level's
    //   look -- 1,416 bytes of CGFullScreenEffectSettings, of which this tree maps 340. It has NO
    //   layout spec written beside it ON PURPOSE: `SR-FMT-POSTPROCESS` is not a row in this
    //   build's roster, and writing a name for a layout nobody has specified would be the false
    //   claim the assembler's Integrity gate exists to catch. A blob whose shape we do not claim
    //   to know round-trips honestly; a blob we mislabel does not.
    if (const auto* look = std::get_if<model::PostProcessBody>(&resource.body)) {
        w.blob(look->raw);
        return status;
    }
    if (const auto* mesh = std::get_if<model::MeshBody>(&resource.body)) {
        write_mesh_body(w, *mesh, material_names);
        return status;
    }
    if (const auto* edit = std::get_if<model::MaterialEditBody>(&resource.body)) {
        write_material_edit_body(w, *edit, material_names);
        return status;
    }
    if (const auto* edit = std::get_if<model::ModelEditBody>(&resource.body)) {
        write_model_edit_body(w, *edit);
        return status;
    }
    if (const auto* edit = std::get_if<model::ParticleEffectEditBody>(&resource.body)) {
        write_particle_effect_edit_body(w, *edit);
        return status;
    }
    // The reflection-probe set: its placements' floats as they are, so a set read back compares
    // bit-equal to the one saved (a stock-derived set must still equal stock_probe_set after a reload).
    if (const auto* probes = std::get_if<model::ProbeSetBody>(&resource.body)) {
        write_array(w, probes->placements);
        return status;
    }
    const auto* opaque = std::get_if<model::OpaqueBody>(&resource.body);
    if (opaque == nullptr) {
        status.add(blocking("PRJ.BODY.UNWRITABLE",
                            "The map was not saved: it holds a '" + kind_name(resource.kind)
                                + "' item this version of the editor can't save yet, and saving without it would lose it. "
                                  "The previous save is untouched; "
                                  "copy details and report it.",
                            kind_name(resource.kind)));
        return status;
    }
    // ★★ THE LAYOUT SPEC IS WRITTEN AS ITS NAME, NEVER AS ITS SpecId (defect D-33).
    //    A SpecId is the roster row's ORDINAL. Inserting, sorting, removing or regenerating a type
    //    renumbers it, and a file that stored the old number now names a DIFFERENT layout — in a
    //    file the user trusts completely and cannot inspect. The SR- name is the roster's own
    //    primary key, is fixed for the life of the type, and is legible in a hex dump. Holding the
    //    ordinal steady by appending is a CONVENTION one agent keeps; this is a mechanism.
    //    A body with no layout (kNoSpec: carried bytes such as a reward copy's row) is written with an
    //    empty name, the journal's convention (project.cpp write_spec), and reads back as kNoSpec.
    const std::string_view spec = codecs::spec_display_name(opaque->layout);
    if (spec.empty() && opaque->layout != codecs::kNoSpec) {
        status.add(blocking("PRJ.BODY.UNNAMED_SPEC",
                            "a '" + kind_name(resource.kind)
                                + "' item in this map is of a kind this version can't record by name (id "
                                + std::to_string(static_cast<u32>(opaque->layout))
                                + "), so the map was not saved: "
                                  "a later version would read it as something else. The previous save is untouched; "
                                  "copy details and report it.",
                            kind_name(resource.kind)));
        return status;
    }
    w.str(spec);
    w.u32v(static_cast<u32>(opaque->fields.size()));
    for (const model::OpaqueRawField& field : opaque->fields) {
        w.u32v(static_cast<u32>(field.id));
        w.u8v(static_cast<u8>(field.kind));
        w.blob(field.bytes);
    }
    return status;
}

// The smallest an OpaqueRawField can be on disk: u32 id + u8 kind + u64 length.
constexpr std::size_t kMinRawField = 13;

// ★ AN UNRESOLVABLE SPEC IS A FINDING, NOT A DEFAULT. It is reported by NAME so the user learns
//   which type this build is missing, rather than loading a document whose bodies are attributed to
//   whichever rows happen to sit at those ordinals. Same law as the empty level name, the
//   pre-settings schema and the unresolvable parent: cannot resolve ⇒ will not load.
enum class BodyRead { Ok, Truncated, UnknownSpec };

// Every triangle has its corners and every part its triangles: the face tools go by these numbers unchecked.
bool holds_together(const model::MeshBody& mesh) {
    const std::size_t corners = mesh.positions.size();
    for (const std::size_t values : {mesh.normals.size(), mesh.tangents.size(), mesh.uv0.size(), mesh.uv1_lightmap.size(), mesh.colors_rgba8.size()})
        if (values != 0 && values != corners) return false;
    return std::ranges::all_of(mesh.indices, [&](u32 corner) { return corner < corners; })
           && std::ranges::all_of(mesh.submeshes, [&](const model::MeshSubmesh& part) { return u64{part.first_index} + part.index_count <= mesh.indices.size(); });
}

// Each of these names becomes part of a path, and the map may be somebody else's.
bool names_stay_names(const ProjectSettings& settings, const std::string& export_name) {
    for (const std::string* name : {&settings.level_name, &export_name})
        if (!name->empty() && !is_plain_file_name(*name)) return false;
    return std::ranges::all_of(std::array{&settings.parent_level_name, &settings.host_level_name, &settings.replaces_sublevel, &settings.host_copy_suffix},
                               [](const std::optional<std::string>* name) { return !*name || (*name)->empty() || is_plain_file_name(**name); });
}

BodyRead read_body(ByteReader& r, model::ModelFragment& out, std::string& spec_out,
                   model::ResourceKind resource_kind, std::vector<u64>& submesh_materials) {
    // Dispatched on the resource KIND, which is already on disk immediately before this. The two
    // body shapes are not self-describing and must not be guessed apart by trial parse.
    if (resource_kind == model::ResourceKind::PostProcessSettings) {
        model::PostProcessBody look;
        look.raw = r.blob();
        look.layout = codecs::kNoSpec;
        if (!r.ok()) return BodyRead::Truncated;
        out = std::move(look);
        return BodyRead::Ok;
    }
    if (resource_kind == model::ResourceKind::ReflectionProbeSet) {
        model::ProbeSetBody probes;
        if (!read_array(r, probes.placements)) return BodyRead::Truncated;
        out = std::move(probes);
        return BodyRead::Ok;
    }
    model::OpaqueBody body;
    spec_out = r.str();
    if (!r.ok()) return BodyRead::Truncated;
    if (spec_out == kMeshBodySpec || spec_out == kMeshBodySpec2 || spec_out == kMeshBodySpec3
        || spec_out == kMeshBodySpec4) {
        model::MeshBody mesh;
        if (!read_array(r, mesh.positions) || !read_array(r, mesh.normals)
            || !read_array(r, mesh.tangents) || !read_array(r, mesh.uv0)
            || !read_array(r, mesh.uv1_lightmap) || !read_array(r, mesh.colors_rgba8)
            || !read_array(r, mesh.indices)) {
            return BodyRead::Truncated;
        }
        const u32 count = r.u32v();
        if (!r.plausible(count, 16)) return BodyRead::Truncated;
        submesh_materials.clear();
        for (u32 i = 0; i < count; ++i) {
            model::MeshSubmesh sm;
            sm.first_index = r.u32v();
            sm.index_count = r.u32v();
            submesh_materials.push_back(r.u64v());
            mesh.submeshes.push_back(sm);
        }
        if (spec_out != kMeshBodySpec) {
            if (r.boolv()) {
                mesh.split_root = ResourceId{0};   // resolved by name with the submesh materials
                submesh_materials.push_back(r.u64v());
            }
            mesh.geometry_cut = r.boolv();
        }
        if (spec_out == kMeshBodySpec3 || spec_out == kMeshBodySpec4) {
            const u32 bands = r.u32v();
            if (!r.plausible(bands, 16)) return BodyRead::Truncated;
            for (u32 i = 0; i < bands; ++i) {
                submesh_materials.push_back(r.u64v());   // resolved by name, after split_root
                model::MeshLodBand band;
                band.from_m = std::bit_cast<f32>(r.u32v());
                band.to_m = std::bit_cast<f32>(r.u32v());
                band.near_hash = r.u64v();
                if (spec_out == kMeshBodySpec4) {
                    const u32 follows = r.u32v();
                    if (!r.plausible(follows, 4)) return BodyRead::Truncated;
                    band.near_submesh.resize(follows);
                    for (u32& f : band.near_submesh) f = r.u32v();
                }
                mesh.lod_tiers.push_back(band);
            }
        }
        if (!r.ok() || !holds_together(mesh)) return BodyRead::Truncated;
        out = std::move(mesh);
        return BodyRead::Ok;
    }
    if (spec_out == kTextureBodySpec) {
        model::TextureBody texture;
        texture.dxgi_format = r.u32v();
        texture.streaming_disabled = r.boolv();
        const u32 count = r.u32v();
        if (!r.plausible(count, 12)) return BodyRead::Truncated;
        for (u32 i = 0; i < count; ++i) {
            model::TextureMip mip;
            mip.width = r.u32v();
            mip.height = r.u32v();
            mip.blocks = r.blob();
            texture.mips.push_back(std::move(mip));
        }
        if (!r.ok() || !codecs::levels_are_whole(texture)) return BodyRead::Truncated;
        out = std::move(texture);
        return BodyRead::Ok;
    }
    if (spec_out == kMaterialBodySpec || spec_out == kMaterialBodySpec2 || spec_out == kMaterialBodySpec3 || spec_out == kMaterialBodySpec4) {
        model::MaterialBody material;
        material.blendmode = r.u16v();
        material.mattype = r.u16v();
        material.flags = r.u32v();
        std::vector<Vec4> colour;
        if (!read_array(r, colour) || colour.size() != 1) return BodyRead::Truncated;
        material.bakecolor = colour[0];
        const u32 count = r.u32v();
        if (!r.plausible(count, 16)) return BodyRead::Truncated;
        submesh_materials.clear();   // here: each binding's texture name, resolved after load
        for (u32 i = 0; i < count; ++i) {
            model::TextureBinding b;
            b.input_name = static_cast<Symbol64>(r.u64v());
            submesh_materials.push_back(r.u64v());
            material.bindings.push_back(b);
        }
        const u32 scalars = r.u32v();
        if (!r.plausible(scalars, 12)) return BodyRead::Truncated;
        for (u32 i = 0; i < scalars; ++i) {
            const auto name = static_cast<Symbol64>(r.u64v());
            std::vector<f32> value;
            if (!read_array(r, value) || value.size() != 1) return BodyRead::Truncated;
            material.scalar_params.emplace_back(name, value[0]);
        }
        if (spec_out != kMaterialBodySpec) {
            if (!read_params(r, material.params)) return BodyRead::Truncated;
            if (r.boolv()) material.converted_from = static_cast<Symbol64>(r.u64v());
            material.converted_from_sha = read_sha(r);
        }
        if ((spec_out == kMaterialBodySpec3 || spec_out == kMaterialBodySpec4) && !read_symbol_pairs(r, material.stock_textures)) {
            return BodyRead::Truncated;
        }
        if (spec_out == kMaterialBodySpec4) {
            if (r.boolv()) material.label = r.str();
            const u32 edited = r.u32v();
            if (!r.plausible(edited, 4)) return BodyRead::Truncated;
            for (u32 i = 0; i < edited; ++i) material.user_edited.push_back(model::edited_socket(r.str()));
            const u8 look = r.u8v();
            if (look > static_cast<u8>(model::BodyLook::StockLook)) return BodyRead::Truncated;
            material.look = static_cast<model::BodyLook>(look);
        } else {
            material.look = model::legacy_body_look(material);
        }
        if (!r.ok()) return BodyRead::Truncated;
        out = std::move(material);
        return BodyRead::Ok;
    }
    if (spec_out == kMaterialEditSpec || spec_out == kMaterialEditSpec2 || spec_out == kMaterialEditSpec3 || spec_out == kMaterialEditSpec4) {
        model::MaterialEditBody edit;
        if (!read_material_edit_body(r, edit, submesh_materials, spec_out)) return BodyRead::Truncated;
        out = std::move(edit);
        return BodyRead::Ok;
    }
    if (spec_out == kParticleEffectEditSpec) {
        model::ParticleEffectEditBody edit;
        if (!read_particle_effect_edit_body(r, edit)) return BodyRead::Truncated;
        out = std::move(edit);
        return BodyRead::Ok;
    }
    if (spec_out == kModelEditSpec || spec_out == kModelEditSpec2 || spec_out == kModelEditSpec3) {
        model::ModelEditBody edit;
        if (!read_model_edit_body(r, edit, spec_out)) return BodyRead::Truncated;
        out = std::move(edit);
        return BodyRead::Ok;
    }
    const std::optional<SpecId> layout = spec_out.empty() ? std::optional(codecs::kNoSpec) : codecs::spec_id_of_name(spec_out);
    if (!layout.has_value()) return BodyRead::UnknownSpec;
    body.layout = *layout;
    const u32 count = r.u32v();
    if (!r.plausible(count, kMinRawField)) return BodyRead::Truncated;
    body.fields.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        model::OpaqueRawField field;
        field.id = static_cast<FieldId>(r.u32v());
        const u8 kind = r.u8v();
        if (!r.ok() || kind > static_cast<u8>(registry::ValueKind::Ref)) return BodyRead::Truncated;
        field.kind = static_cast<registry::ValueKind>(kind);
        field.bytes = r.blob();
        if (!r.ok()) return BodyRead::Truncated;
        body.fields.push_back(std::move(field));
    }
    out = std::move(body);
    return r.ok() ? BodyRead::Ok : BodyRead::Truncated;
}

}  // namespace

void write_snapshot_value(ByteWriter& w, const model::FieldValue& value) { write_value(w, value); }
bool read_snapshot_value(ByteReader& r, model::FieldValue& out) { return read_value(r, out); }

Status write_resource_body(ByteWriter& w, const model::Resource& resource, const std::unordered_map<u32, u64>& names) {
    return write_body(w, resource, names);
}

bool read_resource_body(ByteReader& r, model::ResourceKind kind, model::ModelFragment& out, std::vector<u64>& refs) {
    std::string spec;
    return read_body(r, out, spec, kind, refs) == BodyRead::Ok;
}

std::vector<ResourceId> body_refs(const model::ModelFragment& body) {
    std::vector<ResourceId> ids;
    if (const auto* mesh = std::get_if<model::MeshBody>(&body)) {
        for (const model::MeshSubmesh& sm : mesh->submeshes) ids.push_back(sm.material);
        if (mesh->split_root) ids.push_back(*mesh->split_root);
        for (const model::MeshLodBand& band : mesh->lod_tiers) ids.push_back(band.mesh);
    } else if (const auto* material = std::get_if<model::MaterialBody>(&body)) {
        for (const model::TextureBinding& b : material->bindings) ids.push_back(b.texture);
    } else if (const auto* edit = std::get_if<model::MaterialEditBody>(&body)) {
        for (const model::TextureBinding& b : edit->textures) ids.push_back(b.texture);
    }
    return ids;
}

void set_body_refs(model::ModelFragment& body, std::span<const ResourceId> ids) {
    std::size_t next = 0;
    const auto take = [&](ResourceId& slot) {
        if (next < ids.size()) slot = ids[next++];
    };
    if (auto* mesh = std::get_if<model::MeshBody>(&body)) {
        for (model::MeshSubmesh& sm : mesh->submeshes) take(sm.material);
        if (mesh->split_root) take(*mesh->split_root);
        for (model::MeshLodBand& band : mesh->lod_tiers) take(band.mesh);
    } else if (auto* material = std::get_if<model::MaterialBody>(&body)) {
        for (model::TextureBinding& b : material->bindings) take(b.texture);
    } else if (auto* edit = std::get_if<model::MaterialEditBody>(&body)) {
        for (model::TextureBinding& b : edit->textures) take(b.texture);
    }
}

Result<std::vector<u8>> write_snapshot(const model::Document& doc, const ProjectSettings& settings) {
    ByteWriter w;

    // The identity, as NAMES. A LevelToken cannot be written down; a name re-mints (D-29).
    w.str(settings.level_name);
    w.boolv(settings.parent_level_name.has_value());
    w.str(settings.parent_level_name.value_or(std::string{}));
    w.u16v(doc.schema_version.major);
    w.u16v(doc.schema_version.minor);

    const std::vector<const model::Actor*> actors = model::actors_in_canonical_order(doc);
    std::map<u32, u32> index_of;
    for (std::size_t i = 0; i < actors.size(); ++i) {
        index_of[static_cast<u32>(actors[i]->id)] = static_cast<u32>(i);
    }

    w.u32v(static_cast<u32>(actors.size()));
    for (const model::Actor* actor : actors) {
        w.u64v(static_cast<u64>(actor->nodeid));
        w.str(actor->name);
        if (actor->parent.has_value()) {
            const auto it = index_of.find(static_cast<u32>(*actor->parent));
            if (it == index_of.end()) {
                return Result<std::vector<u8>>(std::vector<Diagnostic>{
                    blocking("PRJ.ACTOR.DANGLING_PARENT",
                             "The map was not saved: this object is attached to an object that is no longer in the map. "
                             "Choose another object, or none, under Moves with in Details, then save again.",
                             actor->name)});
            }
            w.boolv(true);
            w.u32v(it->second);
        } else {
            w.boolv(false);
        }
        const Trs& t = actor->transform;
        w.f32v(t.rot.x);
        w.f32v(t.rot.y);
        w.f32v(t.rot.z);
        w.f32v(t.rot.w);
        w.f32v(t.pos.x);
        w.f32v(t.pos.y);
        w.f32v(t.pos.z);
        w.f32v(t.scale.x);
        w.f32v(t.scale.y);
        w.f32v(t.scale.z);
        w.boolv(actor->visible);

        const auto components = model::components_in_canonical_order(*actor);
        w.u32v(static_cast<u32>(components.size()));
        for (const model::ComponentInstance* comp : components) {
            w.u64v(static_cast<u64>(comp->system));
            w.u64v(static_cast<u64>(comp->instance_name));
            const auto fields = model::fields_in_canonical_order(*comp);
            w.u32v(static_cast<u32>(fields.size()));
            for (const auto& field : fields) {
                w.u32v(static_cast<u32>(field.first));
                write_value(w, *field.second);
            }
        }
    }

    const std::vector<const model::Resource*> resources = model::resources_in_canonical_order(doc);
    std::unordered_map<u32, u64> resource_names;
    for (const model::Resource* resource : resources) {
        resource_names.emplace(static_cast<u32>(resource->id), static_cast<u64>(resource->name));
    }
    w.u32v(static_cast<u32>(resources.size()));
    for (const model::Resource* resource : resources) {
        w.u8v(static_cast<u8>(resource->kind));
        w.u64v(static_cast<u64>(resource->name));
        const Status body = write_body(w, *resource, resource_names);
        if (!body.ok()) {
            return Result<std::vector<u8>>(
                std::vector<Diagnostic>(body.diagnostics().begin(), body.diagnostics().end()));
        }
    }

    const model::GamemodeConfig& gm = doc.gamemode;
    w.u32v(static_cast<u32>(gm.target_identities.size()));
    for (Symbol64 id : gm.target_identities) w.u64v(static_cast<u64>(id));
    w.boolv(gm.arena.has_value());
    if (gm.arena) {
        w.boolv(gm.arena->disc);
        w.u32v(gm.arena->goal_count);
    }
    w.boolv(gm.combat.has_value());
    if (gm.combat) w.u8v(static_cast<u8>(gm.combat->mode));
    w.boolv(gm.ai.has_value());
    if (gm.ai) {
        w.boolv(gm.ai->bots_expected);
        w.boolv(gm.ai->nav_intent.has_value());
        w.u32v(gm.ai->nav_intent ? static_cast<u32>(*gm.ai->nav_intent) : 0u);
    }
    w.u32v(static_cast<u32>(gm.scripted_rules.size()));
    for (model::ScriptGraphRef ref : gm.scripted_rules) w.u32v(static_cast<u32>(ref));

    w.u8v(doc.level.own_post_effects ? kLevelFactsPostEffectsTag : kLevelFactsGametypeTag);
    write_level_facts(w, doc.level, doc.level.own_post_effects);
    w.str(doc.export_name);

    w.u8v(kLightsTag);
    w.u32v(static_cast<u32>(doc.lights.size()));
    for (const model::SceneLight& light : doc.lights) {
        w.u32v(static_cast<u32>(light.id));
        w.str(light.name);
        w.boolv(light.attached_to.has_value());
        if (light.attached_to) {
            const auto owner = index_of.find(static_cast<u32>(*light.attached_to));
            if (owner == index_of.end()) {
                return Result<std::vector<u8>>(std::vector<Diagnostic>{
                    blocking("PRJ.LIGHTS.OWNER", "The map was not saved: the light '" + light.name + "' is attached to an object that is no longer in the map. Attach it to another object, or to none, then save again.",
                             light.name)});
            }
            w.u32v(owner->second);
        }
        for (f32 v : {light.pose.rot.x, light.pose.rot.y, light.pose.rot.z, light.pose.rot.w, light.pose.pos.x,
                      light.pose.pos.y, light.pose.pos.z, light.pose.scale.x, light.pose.scale.y, light.pose.scale.z})
            w.f32v(v);
        w.boolv(light.baked);
        w.blob(light.row);
    }

    w.u8v(kSceneCarriageTag);
    std::vector<u32> carriers;
    for (std::size_t i = 0; i < actors.size(); ++i) {
        if (!actors[i]->scene_rows.empty() || actors[i]->scene_node) carriers.push_back(static_cast<u32>(i));
    }
    w.u32v(static_cast<u32>(carriers.size()));
    for (u32 i : carriers) {
        w.u32v(i);
        write_scene_rows(w, actors[i]->scene_rows);
        write_scene_node(w, actors[i]->scene_node);
    }
    if (std::any_of(carriers.begin(), carriers.end(), [&](u32 i) { return has_shape_order(actors[i]->scene_node); })) {
        w.u8v(kShapeOrderTag);
        for (u32 i : carriers) write_shape_order(w, actors[i]->scene_node);
    }
    if (std::any_of(carriers.begin(), carriers.end(), [&](u32 i) { return has_shape_claim(actors[i]->scene_node); })) {
        w.u8v(kShapeClaimTag);
        for (u32 i : carriers) write_shape_claim(w, actors[i]->scene_node);
    }
    if (!doc.script_const_edits.empty()) {
        w.u8v(kScriptConstTag);
        w.u32v(static_cast<u32>(doc.script_const_edits.size()));
        for (const model::ScriptConstEdit& e : doc.script_const_edits) write_script_const(w, e);
    }
    if (!doc.canvas_edits.empty()) {
        w.u8v(kCanvasEditTag);
        w.u32v(static_cast<u32>(doc.canvas_edits.size()));
        for (const model::CanvasFieldEdit& e : doc.canvas_edits) write_canvas_edit(w, e);
    }
    if (!doc.stock_graph_edits.empty()) {
        w.u8v(kStockGraphTag);
        w.u32v(static_cast<u32>(doc.stock_graph_edits.size()));
        for (const model::StockGraphEdits& row : doc.stock_graph_edits) {
            w.u64v(row.asset);
            journal::write_stock_graph_ops(w, row.ops);
        }
    }
    if (settings.host_level_name || settings.replaces_sublevel) {
        w.u8v(kHostTag);
        w.str(settings.host_level_name.value_or(std::string{}));
        w.str(settings.replaces_sublevel.value_or(std::string{}));
    }
    if (settings.host_copy_suffix) {
        w.u8v(kHostCopyTag);
        w.str(*settings.host_copy_suffix);
    }
    if (settings.play_launch_args) {
        w.u8v(kLaunchArgsTag);
        w.str(*settings.play_launch_args);
    }
    if (!doc.hidden_backdrop.empty()) {
        w.u8v(kHiddenBackdropTag);
        journal::write_backdrop_pieces(w, doc.hidden_backdrop);
    }
    if (!doc.backdrop_materials.empty()) {
        w.u8v(kBackdropMaterialsTag);
        journal::write_backdrop_materials(w, doc.backdrop_materials);
    }
    if (!doc.backdrop_source.level.empty()) {
        w.u8v(kBackdropSourceTag);
        journal::write_backdrop_source(w, doc.backdrop_source);
    }
    if (!doc.kept_bakes.empty()) {
        w.u8v(kKeptBakesTag);
        journal::write_kept_bakes(w, doc.kept_bakes);
    }
    if (!doc.deleted_backdrop.empty()) {
        w.u8v(kDeletedBackdropTag);
        journal::write_backdrop_pieces(w, doc.deleted_backdrop);
    }
    if (!doc.vis_zones.empty()) {
        w.u8v(kVisZonesTag);
        ByteWriter section;
        journal::write_vis_zones(section, doc.vis_zones);
        w.blob(section.bytes());
    }
    if (!doc.vis_rules.empty()) {
        w.u8v(kVisRulesTag);
        ByteWriter section;
        journal::write_vis_rules(section, doc.vis_rules);
        w.blob(section.bytes());
    }
    if (!doc.quest_overrides.empty()) {
        w.u8v(kQuestOverridesTag);
        ByteWriter section;
        journal::write_quest_overrides(section, doc.quest_overrides);
        w.blob(section.bytes());
    }
    if (settings.export_targets || settings.quest_export) {
        w.u8v(kQuestExportTag);
        ByteWriter section;
        write_quest_export(section, settings);
        w.blob(section.bytes());
    }
    if (!doc.derived_marks.empty()) {
        w.u8v(kDerivedMarksTag);
        ByteWriter section;
        journal::write_derived_marks(section, doc.derived_marks);
        w.blob(section.bytes());
    }
    if (!doc.feature_origins.empty()) {
        w.u8v(kFeatureOriginsTag);
        ByteWriter section;
        journal::write_feature_origins(section, doc.feature_origins);
        w.blob(section.bytes());
    }
    if (!doc.damaged_feature_origins.empty() && journal::origin_mutant() != journal::OriginMutant::DamageLaundered) {
        w.u8v(kDamagedFeatureOriginsTag);
        ByteWriter section;
        section.u32v(static_cast<u32>(doc.damaged_feature_origins.size()));
        for (const std::vector<u8>& body : doc.damaged_feature_origins) section.blob(body);
        w.blob(section.bytes());
    }

    return Result<std::vector<u8>>(w.take());
}

// ─────────────────────────────────────────────────────────────────────────────
// Reading
// ─────────────────────────────────────────────────────────────────────────────
//
// ★ THE DOCUMENT IS REBUILT THROUGH `DocumentEditor` — the same single write path an import uses,
//   not a struct assignment. So a project file cannot install a Document the model's own laws would
//   have rejected: a duplicate nodeid, a within-system duplicate instance name, a parent cycle. The
//   file is untrusted input and the editor is where the laws live, so the file goes through it.

constexpr std::size_t kNamedParentLoops = 8;

// A loop of parent links is the one broken law a file is healed of instead of refused for: each loop loses the link
// of its lowest-id member (the object VAL.PARENT.CYCLE names), which then sits at the top of the Hierarchy.
// Transforms are world-space, so nothing moves. Returns each loop's actor indices, the detached member first.
static std::vector<std::vector<u32>> detach_parent_loops(std::vector<std::pair<u32, u32>>& links, std::span<const ActorId> ids) {
    constexpr u32 kNone = ~u32{0};
    const auto    made = [&](u32 index) { return static_cast<u32>(ids[index]) != 0; };
    std::vector<u32> parent_of(ids.size(), kNone);
    for (const auto& [child, parent] : links) {
        if (made(child) && made(parent)) parent_of[child] = parent;
    }
    enum : u8 { Unseen, OnPath, Done };
    std::vector<u8>               state(ids.size(), Unseen);
    std::vector<std::vector<u32>> loops;
    std::vector<u32>              path;
    for (u32 start = 0; start < ids.size(); ++start) {
        path.clear();
        u32 at = start;
        for (; at != kNone && state[at] == Unseen; at = parent_of[at]) {
            state[at] = OnPath;
            path.push_back(at);
        }
        if (at != kNone && state[at] == OnPath) {
            std::vector<u32> loop(std::ranges::find(path, at), path.end());
            std::ranges::rotate(loop, std::ranges::min_element(loop, {}, [&](u32 index) { return static_cast<u32>(ids[index]); }));
            parent_of[loop.front()] = kNone;
            loops.push_back(std::move(loop));
        }
        for (const u32 index : path) state[index] = Done;
    }
    if (!loops.empty()) {
        std::erase_if(links, [&](const auto& link) { return made(link.first) && made(link.second) && parent_of[link.first] == kNone; });
    }
    return loops;
}

Result<Snapshot> read_snapshot(std::span<const u8> bytes) {
    ByteReader r(bytes);
    Snapshot   out;

    out.settings.level_name = r.str();
    const bool has_parent = r.boolv();
    const std::string parent = r.str();
    if (has_parent) out.settings.parent_level_name = parent;
    out.doc.schema_version.major = r.u16v();
    out.doc.schema_version.minor = r.u16v();

    model::CommandStack stack(out.doc);
    model::DocumentEditor& editor = stack.editor();

    const u32 actor_count = r.u32v();
    // The smallest an actor can be on disk: nodeid + empty name + no-parent flag + TRS + visible.
    if (!r.plausible(actor_count, 8 + 4 + 1 + 40 + 1 + 4)) {
        return Result<Snapshot>(std::vector<Diagnostic>{
            blocking("PRJ.SNAPSHOT.TRUNCATED",
                     "This map file is damaged: it lists " + std::to_string(actor_count)
                         + " objects but ends before them, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.",
                     {})});
    }

    std::vector<ActorId>                 ids(actor_count, ActorId{0});
    std::size_t                          unmappable_components = 0;
    std::vector<std::string>             refused_vis_sections;
    bool                                 refused_quest_section = false;
    std::vector<std::vector<u8>>         damaged_origins;
    std::string                          damaged_origins_named;
    bool                                 refused_quest_export = false;
    std::vector<std::pair<u32, u32>>     parent_links;   // child index -> parent index
    for (u32 i = 0; i < actor_count; ++i) {
        const auto  nodeid = static_cast<ActorNameHash>(r.u64v());
        const std::string name = r.str();
        const bool  parented = r.boolv();
        const u32   parent_index = parented ? r.u32v() : 0u;
        Trs t;
        t.rot.x = r.f32v();
        t.rot.y = r.f32v();
        t.rot.z = r.f32v();
        t.rot.w = r.f32v();
        t.pos.x = r.f32v();
        t.pos.y = r.f32v();
        t.pos.z = r.f32v();
        t.scale.x = r.f32v();
        t.scale.y = r.f32v();
        t.scale.z = r.f32v();
        const bool visible = r.boolv();
        if (!r.ok()) break;

        const ActorId id = editor.create_actor(nodeid);
        ids[i] = id;
        if (static_cast<u32>(id) == 0) continue;   // the editor rejected it; it reported why
        if (!name.empty()) editor.set_actor_name(id, name);
        editor.set_actor_transform(id, t);
        editor.set_actor_visible(id, visible);
        if (parented) {
            if (parent_index >= actor_count) {
                return Result<Snapshot>(std::vector<Diagnostic>{
                    blocking("PRJ.ACTOR.BAD_PARENT_INDEX",
                             "This map file is damaged: an object is attached to an object the file does not hold, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.",
                             name)});
            }
            parent_links.emplace_back(i, parent_index);
        }

        const u32 component_count = r.u32v();
        if (!r.plausible(component_count, 8 + 8 + 4)) break;
        for (u32 c = 0; c < component_count; ++c) {
            const auto system = static_cast<CsNameHash>(r.u64v());
            const auto instance = static_cast<Symbol64>(r.u64v());
            const u32  field_count = r.u32v();
            if (!r.plausible(field_count, 5)) break;
            model::ComponentInstance comp;
            comp.system = system;
            comp.instance_name = instance;
            comp.fields.reserve(field_count);
            for (u32 f = 0; f < field_count; ++f) {
                const auto field_id = static_cast<FieldId>(r.u32v());
                model::FieldValue value;
                if (!read_value(r, value)) break;
                comp.fields.emplace_back(field_id, std::move(value));
            }
            if (codecs::upgrade_retired_fields(comp) == codecs::FieldUpgrade::Unmappable) ++unmappable_components;
            editor.create_component(id, system, instance);
            for (auto& [field_id, value] : comp.fields) editor.set_field(id, system, instance, field_id, std::move(value));
        }
    }

    // Parents are linked in a second pass: a child may precede its parent in canonical order, and
    // set_actor_parent runs the cycle check that makes a corrupt file a diagnostic, not a hang.
    const std::vector<std::vector<u32>> parent_loops =
        perf::mutant("parent_cycle_refuse") ? std::vector<std::vector<u32>>{} : detach_parent_loops(parent_links, ids);
    for (const auto& link : parent_links) {
        if (static_cast<u32>(ids[link.first]) == 0 || static_cast<u32>(ids[link.second]) == 0) continue;
        editor.set_actor_parent(ids[link.first], ids[link.second]);
    }

    const u32 resource_count = r.u32v();
    if (!r.plausible(resource_count, 1 + 8 + 8)) {
        return Result<Snapshot>(std::vector<Diagnostic>{
            blocking("PRJ.SNAPSHOT.TRUNCATED",
                     "This map file is damaged: it ends before its contents do, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.", {})});
    }
    std::unordered_map<u64, ResourceId>                  id_of_name;
    std::vector<std::pair<ResourceId, std::vector<u64>>> named_refs;
    std::vector<u64>                                     submesh_materials;
    for (u32 i = 0; i < resource_count; ++i) {
        submesh_materials.clear();
        const u8 kind = r.u8v();
        if (!r.ok() || kind > static_cast<u8>(model::ResourceKind::ParticleEffectEdit)) {
            return Result<Snapshot>(std::vector<Diagnostic>{
                blocking("PRJ.RESOURCE.BAD_KIND",
                         "This map holds an item of a kind this version of the editor does not know, probably because a newer version saved it, so it was not opened. Open it with the newer version of EchoConstruct.", {})});
        }
        const auto name = static_cast<ResourceNameHash>(r.u64v());
        model::ModelFragment body;
        std::string          spec;
        const BodyRead       read =
            read_body(r, body, spec, static_cast<model::ResourceKind>(kind), submesh_materials);
        if (read == BodyRead::UnknownSpec) {
            return Result<Snapshot>(std::vector<Diagnostic>{
                blocking("PRJ.BODY.UNKNOWN_SPEC",
                         "This map holds an item of a kind this version of the editor does not know ('" + spec
                             + "'), probably because a newer version saved it. "
                               "Reading it as something else could damage the map, so it was not opened. "
                               "Open it with the newer version of EchoConstruct.",
                         spec)});
        }
        if (read != BodyRead::Ok) {
            return Result<Snapshot>(std::vector<Diagnostic>{
                blocking("PRJ.SNAPSHOT.TRUNCATED", "This map file is damaged, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.", {})});
        }
        const ResourceId id = editor.create_resource(static_cast<model::ResourceKind>(kind), name);
        if (static_cast<u32>(id) == 0) continue;
        id_of_name.emplace(static_cast<u64>(name), id);
        if (!submesh_materials.empty()) named_refs.emplace_back(id, submesh_materials);
        editor.set_resource_body(id, std::move(body));
    }
    // A referenced resource may load after the body naming it, so names resolve once every resource exists.
    // An unresolved name stays ResourceId 0.
    for (const auto& [body_id, names] : named_refs) {
        const model::Resource* resource = model::find_resource(out.doc, body_id);
        if (resource == nullptr) continue;
        std::vector<ResourceId> resolved;
        resolved.reserve(names.size());
        for (u64 name : names) {
            const auto found = name == 0 ? id_of_name.end() : id_of_name.find(name);
            resolved.push_back(found == id_of_name.end() ? ResourceId{0} : found->second);
        }
        model::ModelFragment body = resource->body;
        set_body_refs(body, resolved);
        // An import cut in place once recorded itself as its own split_root; it is the root, so it has none.
        if (auto* mesh = std::get_if<model::MeshBody>(&body); mesh != nullptr && mesh->split_root == body_id) mesh->split_root.reset();
        editor.set_resource_body(body_id, std::move(body));
    }
    // An older editor could remove a model and leave the copies made from it, which no export took.
    const std::vector<model::CopyOriginal> repaired_copies = model::orphaned_copies(out.doc.resources);
    for (const model::CopyOriginal& copy : repaired_copies) {
        model::ModelFragment body = model::find_resource(out.doc, copy.mesh)->body;
        std::get<model::MeshBody>(body).split_root = copy.original;
        editor.set_resource_body(copy.mesh, std::move(body));
    }

    model::GamemodeConfig gm;
    const u32 identity_count = r.u32v();
    if (r.plausible(identity_count, 8)) {
        for (u32 i = 0; i < identity_count; ++i) gm.target_identities.push_back(static_cast<Symbol64>(r.u64v()));
    }
    if (r.boolv()) {
        model::ArenaConfig arena;
        arena.disc = r.boolv();
        arena.goal_count = r.u32v();
        gm.arena = arena;
    }
    if (r.boolv()) {
        model::CombatConfig combat;
        const u8 mode = r.u8v();
        if (mode <= static_cast<u8>(model::CombatConfig::Mode::Payload)) {
            combat.mode = static_cast<model::CombatConfig::Mode>(mode);
        }
        gm.combat = combat;
    }
    if (r.boolv()) {
        model::AiConfig ai;
        ai.bots_expected = r.boolv();
        const bool has_nav = r.boolv();
        const u32  nav = r.u32v();
        if (has_nav) ai.nav_intent = static_cast<ResourceId>(nav);
        gm.ai = ai;
    }
    const u32 rule_count = r.u32v();
    if (r.plausible(rule_count, 4)) {
        for (u32 i = 0; i < rule_count; ++i) gm.scripted_rules.push_back(static_cast<model::ScriptGraphRef>(r.u32v()));
    }
    editor.set_gamemode(std::move(gm));

    // Schema 3.1: the level facts and the export name. A 3.0 snapshot ends at the game mode, and the shell
    // folds that project's sidecars in instead.
    if (r.ok() && !r.exhausted()) {
        model::LevelFacts facts;
        const u8 tag = r.u8v();
        const bool with_gametype = tag == kLevelFactsGametypeTag || tag == kLevelFactsPostEffectsTag;
        if ((tag == kLevelFactsTag || with_gametype) && read_level_facts(r, facts, with_gametype, tag == kLevelFactsPostEffectsTag)) {
            std::string export_name = r.str();
            editor.set_level_facts(std::move(facts));
            editor.set_export_name(std::move(export_name));
        } else {
            return Result<Snapshot>(std::vector<Diagnostic>{
                blocking("PRJ.SNAPSHOT.LEVEL_FACTS", "This map file is damaged: its level settings can't be read, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.", {})});
        }
    }

    u8 section_tag = r.ok() && !r.exhausted() ? r.u8v() : 0;

    // Schema 3.4: the lights, in row order, through the editor (an id of 0 or a repeated id is a law the file broke).
    if (section_tag == kLightsTag) {
        const auto bad = [](std::string why) {
            return Result<Snapshot>(std::vector<Diagnostic>{
                blocking("PRJ.SNAPSHOT.LIGHTS", "This map file is damaged: its lights can't be read, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map. Details: " + why, {})});
        };
        const u32 count = r.u32v();
        if (!r.plausible(count, kMinLightBytes)) return bad("it declares more lights than its bytes hold");
        for (u32 i = 0; i < count; ++i) {
            const auto id = static_cast<LightId>(r.u32v());
            std::string name = r.str();
            std::optional<ActorId> owner;
            if (r.boolv()) {
                const u32 index = r.u32v();
                if (!r.ok() || index >= ids.size() || ids[index] == ActorId{0}) return bad("a light follows no actor");
                owner = ids[index];
            }
            Trs pose;
            for (f32* v : {&pose.rot.x, &pose.rot.y, &pose.rot.z, &pose.rot.w, &pose.pos.x, &pose.pos.y, &pose.pos.z,
                           &pose.scale.x, &pose.scale.y, &pose.scale.z})
                *v = r.f32v();
            const bool baked = r.boolv();
            const std::vector<u8> row = r.blob();
            if (!r.ok() || row.size() != model::kSceneLightRowBytes) return bad("a light's row is not 360 bytes");
            if (editor.light(id) != nullptr) return bad("two lights share id " + std::to_string(static_cast<u32>(id)));
            editor.restore_light(id, i);
            if (editor.light(id) == nullptr) return bad("light " + std::to_string(i) + " has id 0");
            std::array<u8, model::kSceneLightRowBytes> row_bytes{};
            std::copy(row.begin(), row.end(), row_bytes.begin());
            editor.set_light_name(id, std::move(name));
            editor.set_light_attachment(id, owner);
            editor.set_light_pose(id, pose);
            editor.set_light_baked(id, baked);
            editor.set_light_row(id, row_bytes);
        }
        out.lights_section = true;
        section_tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
    }

    // Schema 3.2: each actor's scene carriage, by canonical actor index. A 3.1 snapshot ends above and is
    // migrated at open (plan §4.2a G9).
    if (section_tag != 0) {
        const auto bad = [] {
            return Result<Snapshot>(std::vector<Diagnostic>{
                blocking("PRJ.SNAPSHOT.SCENE_NODES", "This map file is damaged: its scene can't be read, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.", {})});
        };
        if (section_tag != kSceneCarriageTag) return bad();
        const u32 carrier_count = r.u32v();
        if (!r.plausible(carrier_count, 4 + 4 + 1)) return bad();
        std::vector<bool> seen(ids.size(), false);
        std::vector<std::pair<u32, std::optional<model::SceneNode>>> carried;
        carried.reserve(carrier_count);
        for (u32 n = 0; n < carrier_count; ++n) {
            const u32 index = r.u32v();
            std::vector<model::ScenePropRow> rows;
            std::optional<model::SceneNode>  node;
            if (!r.ok() || index >= ids.size() || seen[index] || !read_scene_rows(r, rows) || !read_scene_node(r, node)) {
                return bad();
            }
            seen[index] = true;
            if (!rows.empty()) editor.set_actor_scene_rows(ids[index], std::move(rows));
            carried.emplace_back(index, std::move(node));
        }
        u8 tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        if (tag == kShapeOrderTag) {
            for (auto& [index, node] : carried) {
                if (!read_shape_order(r, node)) return bad();
            }
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        if (tag == kShapeClaimTag) {
            for (auto& [index, node] : carried) {
                if (!read_shape_claim(r, node)) return bad();
            }
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        if (tag == kScriptConstTag) {
            const u32 count = r.u32v();
            if (!r.ok() || count == 0 || !r.plausible(count, 32)) return bad();
            for (u32 i = 0; i < count; ++i) {
                model::ScriptConstEdit e;
                if (!read_script_const(r, e)) return bad();
                editor.set_script_const_edit(std::move(e));
            }
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        if (tag == kCanvasEditTag) {
            const u32 count = r.u32v();
            if (!r.ok() || count == 0 || !r.plausible(count, 24)) return bad();
            for (u32 i = 0; i < count; ++i) {
                model::CanvasFieldEdit e;
                bool                   element_read = true;
                if (!read_canvas_edit(r, e, element_read)) {
                    if (element_read) return bad();
                    Diagnostic d = blocking("PRJ.SNAPSHOT.CANVAS_ELEMENT",
                                            "This map file is damaged: one of its screen changes names a screen part in a form the "
                                            "editor never writes, so it can't be opened. Open its autosave if one is offered, or a "
                                            "backup copy of the map.", {});
                    d.subject_id = e.asset;
                    d.subject_kind = foundation::IdKind::Asset;
                    return Result<Snapshot>(std::vector<Diagnostic>{std::move(d)});
                }
                editor.set_canvas_edit(std::move(e));
            }
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        std::vector<model::StockGraphEdits> stock_graph;
        if (tag == kStockGraphTag) {
            const u32 rows = r.u32v();
            if (!r.plausible(rows, 8 + 4)) return bad();
            for (u32 i = 0; i < rows; ++i) {
                model::StockGraphEdits row;
                row.asset = r.u64v();
                if (!journal::read_stock_graph_ops(r, row.ops) || row.ops.empty() ||
                    (!stock_graph.empty() && stock_graph.back().asset >= row.asset))
                    return bad();
                stock_graph.push_back(std::move(row));
            }
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        if (tag == kHostTag) {
            std::string host = r.str();
            std::string replaces = r.str();
            if (host.empty()) return bad();
            out.settings.host_level_name = std::move(host);
            if (!replaces.empty()) out.settings.replaces_sublevel = std::move(replaces);
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        if (tag == kHostCopyTag) {
            std::string suffix = r.str();
            if (suffix.empty() || !out.settings.host_level_name) return bad();
            out.settings.host_copy_suffix = std::move(suffix);
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        if (tag == kLaunchArgsTag) {
            out.settings.play_launch_args = r.str();
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        std::vector<model::BackdropPiece> hidden_backdrop;
        if (tag == kHiddenBackdropTag) {
            if (!journal::read_backdrop_pieces(r, hidden_backdrop) || hidden_backdrop.empty()) return bad();
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        std::vector<model::BackdropMaterial> backdrop_materials;
        if (tag == kBackdropMaterialsTag) {
            if (!journal::read_backdrop_materials(r, backdrop_materials) || backdrop_materials.empty()) return bad();
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        model::BackdropSource backdrop_source;
        if (tag == kBackdropSourceTag) {
            if (!journal::read_backdrop_source(r, backdrop_source) || backdrop_source.level.empty()) return bad();
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        std::vector<ActorNameHash> kept_bakes;
        if (tag == kKeptBakesTag) {
            if (!journal::read_kept_bakes(r, kept_bakes) || kept_bakes.empty()) return bad();
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        std::vector<model::BackdropPiece> deleted_backdrop;
        if (tag == kDeletedBackdropTag) {
            if (!journal::read_backdrop_pieces(r, deleted_backdrop) || deleted_backdrop.empty()) return bad();
            tag = r.ok() && !r.exhausted() ? r.u8v() : 0;
        }
        model::VisZoneModel vis_zones;
        if (tag == kVisZonesTag) {
            const std::vector<u8> body = r.blob();
            if (!r.ok()) return bad();
            ByteReader section(body);
            if (!journal::read_vis_zones(section, vis_zones) || !section.exhausted() || vis_zones.empty()) {
                vis_zones = {};
                refused_vis_sections.push_back("visibility zones");
            }
            tag = !r.exhausted() ? r.u8v() : 0;
        }
        std::vector<model::VisObjectRule> vis_rules;
        if (tag == kVisRulesTag) {
            const std::vector<u8> body = r.blob();
            if (!r.ok()) return bad();
            ByteReader section(body);
            if (!journal::read_vis_rules(section, vis_rules) || !section.exhausted() || vis_rules.empty()) {
                vis_rules.clear();
                refused_vis_sections.push_back("visibility rules");
            }
            tag = !r.exhausted() ? r.u8v() : 0;
        }
        model::QuestOverrides quest_overrides;
        bool                  quest_refused = false;
        if (tag == kQuestOverridesTag) {
            const std::vector<u8> body = r.blob();
            if (!r.ok()) return bad();
            ByteReader section(body);
            if (!journal::read_quest_overrides(section, quest_overrides) || !section.exhausted() || quest_overrides.empty()) {
                quest_overrides = {};
                quest_refused = true;
            }
            tag = !r.exhausted() ? r.u8v() : 0;
        }
        if (tag == kQuestExportTag) {
            const std::vector<u8> body = r.blob();
            if (!r.ok()) return bad();
            ByteReader section(body);
            refused_quest_export = !read_quest_export(section, out.settings);
            tag = !r.exhausted() ? r.u8v() : 0;
        }
        std::vector<model::DerivedMark> derived_marks;
        if (tag == kDerivedMarksTag) {
            const std::vector<u8> body = r.blob();
            if (!r.ok()) return bad();
            ByteReader section(body);
            if (!journal::read_derived_marks(section, derived_marks) || !section.exhausted() || derived_marks.empty()) return bad();
            tag = !r.exhausted() ? r.u8v() : 0;
        }
        std::vector<model::FeatureOrigin> feature_origins;
        if (tag == kFeatureOriginsTag) {
            std::vector<u8> body = r.blob();
            if (!r.ok()) return bad();
            ByteReader section(body);
            if (!journal::read_feature_origins(section, feature_origins) || !section.exhausted() || feature_origins.empty()) {
                damaged_origins_named = damaged_origin_names(out.doc, feature_origins);
                feature_origins.clear();
                damaged_origins.push_back(std::move(body));
            }
            tag = !r.exhausted() ? r.u8v() : 0;
        }
        if (tag == kDamagedFeatureOriginsTag) {
            const std::vector<u8> body = r.blob();
            if (!r.ok()) return bad();
            ByteReader section(body);
            const u32 count = section.u32v();
            std::vector<std::vector<u8>> kept;
            if (section.plausible(count, 4)) {
                for (u32 i = 0; i < count && section.ok(); ++i) kept.push_back(section.blob());
            }
            if (count > 0 && kept.size() == count && section.ok() && section.exhausted()) {
                for (std::vector<u8>& one : kept) damaged_origins.push_back(std::move(one));
            } else {
                damaged_origins.push_back(body);   // not this writer's shape: kept whole, and still damaged
            }
            tag = !r.exhausted() ? r.u8v() : 0;
        }
        if (tag != 0 || !r.ok()) return bad();
        for (model::StockGraphEdits& row : stock_graph) editor.set_stock_graph_edits(row.asset, std::move(row.ops));
        if (!hidden_backdrop.empty()) editor.set_hidden_backdrop(std::move(hidden_backdrop));
        if (!backdrop_materials.empty()) editor.set_backdrop_materials(std::move(backdrop_materials));
        if (!backdrop_source.level.empty()) editor.set_backdrop_source(std::move(backdrop_source));
        if (!kept_bakes.empty()) editor.set_kept_bakes(std::move(kept_bakes));
        if (!deleted_backdrop.empty()) editor.set_deleted_backdrop(std::move(deleted_backdrop));
        if (!vis_zones.empty()) editor.set_vis_zones(std::move(vis_zones));
        if (!vis_rules.empty()) editor.set_vis_rules_delta(vis_rules, {});
        if (!quest_overrides.empty()) editor.set_quest_overrides(std::move(quest_overrides));
        if (!derived_marks.empty()) editor.set_derived_marks(std::move(derived_marks));
        if (!feature_origins.empty() && journal::origin_mutant() != journal::OriginMutant::ReopenDrops) {
            editor.set_feature_origins(std::move(feature_origins));
        }
        if (!damaged_origins.empty()) editor.set_damaged_feature_origins(damaged_origins);
        if (quest_refused) refused_quest_section = true;
        for (auto& [index, node] : carried) {
            if (node) editor.set_actor_scene_node(ids[index], std::move(node));
        }
        out.scene_section = true;
    }

    if (!names_stay_names(out.settings, out.doc.export_name)) {
        return Result<Snapshot>(std::vector<Diagnostic>{
            blocking("PRJ.LEVEL_NAME", "This map names itself or a game level in a way that could lead to another folder or another computer, so it was not opened.", {})});
    }

    // The diagnostics are copied out BEFORE the snapshot is moved: `stack` holds a reference to
    // `out.doc`, and reading through it after the move would be reading a moved-from object.
    const std::vector<Diagnostic> rejections(stack.diagnostics().begin(), stack.diagnostics().end());

    std::vector<Diagnostic> loop_warnings;
    for (const std::vector<u32>& loop : parent_loops) {
        if (loop_warnings.size() == kNamedParentLoops) {
            loop_warnings.push_back(Diagnostic{Severity::Warning, "PRJ.PARENT.CYCLE_HEALED",
                                               std::to_string(parent_loops.size() - kNamedParentLoops)
                                                   + " more loops of attached objects were opened the same way.", {}, {}});
            break;
        }
        const auto label = [&](u32 index) {
            const model::Actor* actor = model::find_actor(out.doc, ids[index]);
            return actor == nullptr || actor->name.empty() ? std::string("an unnamed object") : "\"" + readable_actor_name(actor->name) + "\"";
        };
        const std::size_t named = std::min<std::size_t>(loop.size(), 4);
        std::string members;
        for (std::size_t i = 0; i < named; ++i) {
            const bool last = i + 1 == loop.size();
            members += (i == 0 ? "" : last ? " and " : ", ") + label(loop[i]);
        }
        if (named < loop.size()) members += " and " + std::to_string(loop.size() - named) + " more";
        const model::Actor* detached = model::find_actor(out.doc, ids[loop.front()]);
        loop_warnings.push_back(Diagnostic{
            Severity::Warning, "PRJ.PARENT.CYCLE_HEALED",
            "This map's file has " + members
                + (loop.size() == 1 ? " attached to itself" : " attached to each other in a loop") + ", which the Scene list can't show. "
                + label(loop.front()) + " stands on its own now so the map could open; nothing moved in the world. "
                  "The file is unchanged until you save.",
            detached != nullptr ? detached->name : std::string(), {}});
    }

    Result<Snapshot> result(std::move(out));
    for (Diagnostic& d : loop_warnings) result.add(std::move(d));
    if (!repaired_copies.empty()) {
        result.add(Diagnostic{Severity::Info, "PRJ.MESH.COPIES_REPAIRED",
                              "Repaired " + std::to_string(repaired_copies.size()) + (repaired_copies.size() == 1 ? " copied object" : " copied objects")
                                  + " whose original was removed, so the map can be exported.",
                              {}, {}});
    }
    if (refused_quest_export) {
        result.add(Diagnostic{Severity::Warning, "PRJ.QUEST_EXPORT.REFUSED",
                              "The project's export targets and Quest export settings were not valid and were left out; "
                              "it exports for PC and Quest with the default Quest settings until you set them again.", {}, {}});
    }
    if (refused_quest_section) {
        result.add(Diagnostic{Severity::Warning, "PRJ.QUEST.REFUSED",
                              "This map's Quest settings were not valid and were left out; a Quest export decides "
                              "everything automatically until you set them again.", {}, {}});
    }
    if (!damaged_origins.empty()) {
        result.add(Diagnostic{Severity::Warning, "PRJ.ORIGINS.REFUSED",
                              "This map's record of which features made its objects is damaged and was left out"
                                  + (damaged_origins_named.empty() ? std::string()
                                                                   : " (before the damage it named " + damaged_origins_named + ")")
                                  + ", so those objects show as ordinary objects. The map still exports, and saving keeps "
                                    "the damaged record in the file. To rebuild "
                                    "it, use Settings > Advanced > Repair the notes on objects (it can be undone), or open a backup copy "
                                    "saved before the damage.",
                              {}, {}});
    }
    for (const std::string& section : refused_vis_sections) {
        result.add(Diagnostic{Severity::Warning, "PRJ.VIS.REFUSED",
                              "The project's " + section + " were not valid and were left out; the level loads "
                              "with none, so everything draws as it did before they were set. Set them again.", {}, {}});
    }
    if (unmappable_components > 0) {
        result.add(Diagnostic{Severity::Warning, "PRJ.FIELDS.RETIRED",
                              std::to_string(unmappable_components)
                                  + " object part(s) hold settings saved by an older version that this version can't convert, "
                                    "so they were kept exactly as saved. Export can't write them: "
                                    "set those settings again, or import the level again from the game.",
                              {}, {}});
    }
    if (!r.ok()) {
        result.add(blocking("PRJ.SNAPSHOT.TRUNCATED",
                            "This map file ends in the middle of its contents: it is damaged or was saved by a newer version. "
                            "Open it with the newer version, or open its autosave or a backup copy of the map.",
                            {}));
    } else if (!r.exhausted()) {
        result.add(blocking("PRJ.SNAPSHOT.TRAILING",
                            std::to_string(r.remaining())
                                + " unexpected bytes follow the end of this map's contents, so the file is damaged or was saved by a newer version. "
                                  "It was not opened. Open it with the newer version, "
                                  "or open its autosave or a backup copy of the map.",
                            {}));
    }
    // A rejection raised by the editor is a law the file broke. It is Blocking and it is reported:
    // a partially-loaded project that looks fine is worse than one that refuses to open.
    for (const Diagnostic& d : rejections) result.add(d);
    return result;
}

void set_matedit_label_mutant(bool drop) { g_drop_matedit_label = drop; }
void set_matbody_annotation_mutant(bool drop) { g_drop_matbody_annotation = drop; }

}  // namespace echo::persist
