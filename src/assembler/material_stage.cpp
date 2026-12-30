#include <echo/assembler/material_stage.hpp>
#include <echo/assembler/mesh_stage.hpp>

#include <echo/assembler/package.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/movable_rows.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/validate.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <optional>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace echo {
namespace assembler_detail {
bool g_stale_mutant_refuse = false;   // must-fail (--mattex6-mutant stale-refuse): an edit made on older game files refuses the export, as before
bool g_converted_movable_rows_dropped = false;   // must-fail (fw_materials --mutant converted-movable-dropped): a converted material skips its stock movables' rows
}

namespace {

constexpr std::string_view kMaterialType = "CGMaterialResourceWin10";
constexpr std::string_view kTextureType = "cgtextureresourceWin10";
constexpr std::string_view kTextureGpuType = "cgtextureresourceWin10gpu";

u64 type_hash(std::string_view type_name) { return static_cast<u64>(rad_hash(type_name)); }

std::string hex16(u64 v) {
    char text[20];
    std::snprintf(text, sizeof text, "%016llX", static_cast<unsigned long long>(v));
    return text;
}

using Rows = std::vector<std::pair<u64, u32>>;

// The movable shaderset row's family, taken from the stock material the source model draws with it: the catalog
// (material_families) is measured over static-instance draws only, so it has no entry for the movable row.
struct MovableFamily {
    std::vector<u32>                 properties;
    std::vector<u32>                 flag_values;
    std::vector<std::pair<u64, u64>> handles;
    std::vector<std::pair<u64, u64>> bindings;
    codecs::MaterialFamily           family;
};

std::optional<MovableFamily> stock_movable_family(const StockFileFetch& stock, const LitMovableSource& source) {
    std::vector<u8> header;
    std::vector<u8> blob;
    if (!stock(type_hash("CGInstancedModelResourceWin10"), source.model, header)) return std::nullopt;
    const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header);
    if (!facts.has_value()) return std::nullopt;
    const codecs::ModelLoadFacts& f = facts.value();
    const std::pair<u64, u32> row{source.row.shaderset, source.row.element};
    for (std::size_t i = 0; i < f.shaderset_rows.size() && i < f.shaderset_materials.size(); ++i) {
        if (f.shaderset_rows[i] != row || f.shaderset_materials[i] >= f.materials.size()) continue;
        if (!stock(type_hash(kMaterialType), f.materials[f.shaderset_materials[i]], blob)) continue;
        codecs::MaterialReader reader;
        std::string error;
        if (!reader.decode(blob, error)) continue;
        const codecs::MaterialResource& m = reader.resource();
        MovableFamily out;
        out.properties = m.properties;
        out.flag_values = {m.flags & ~codecs::kMaterialOverridesTextures};
        for (const auto& [name, h] : m.prop_handles)
            out.handles.emplace_back(name, u64{h.offset} | (u64{h.size} << 32) | (u64{h.colorspace} << 48));
        out.bindings = m.texture_bindings;
        return out;
    }
    return std::nullopt;
}

// The spans point into the vectors, so the family is wired once the value sits where it stays.
void wire(MovableFamily& f, std::pair<u64, u32> row) {
    f.family.shaderset = row.first;
    f.family.element = row.second;
    f.family.stock_materials = 1;
    f.family.flags = f.flag_values.front();
    f.family.flag_values = f.flag_values;
    f.family.min_property_bytes = static_cast<u32>(f.properties.size() * 4);
    f.family.properties = f.properties;
    f.family.handles = f.handles;
    f.family.bindings = f.bindings;
}

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

// The material resources the Document's movable meshes draw.
std::unordered_set<u32> materials_of_movables(const model::Document& doc) {
    const std::unordered_set<u64> drawn = dynamic_models(doc);
    std::unordered_set<u32> materials;
    for (const model::Resource& r : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (mesh == nullptr || !drawn.contains(static_cast<u64>(r.name))) continue;
        for (const model::MeshSubmesh& sm : mesh->submeshes) materials.insert(static_cast<u32>(sm.material));
        for (const model::MeshLodBand& band : mesh->lod_tiers) {
            const model::Resource* held = model::find_resource(doc, band.mesh);
            const auto* level = held != nullptr ? std::get_if<model::MeshBody>(&held->body) : nullptr;
            if (level == nullptr) continue;
            for (const model::MeshSubmesh& sm : level->submeshes) materials.insert(static_cast<u32>(sm.material));
        }
    }
    return materials;
}

class EmitMaterialResources final : public AssemblerStage {
public:
    std::string_view name() const override { return "EmitMaterialResources"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return false; }

    void emit(AssembleCtx& ctx) const override {
        const model::Document& doc = ctx.doc();
        const SpecId layout = codecs::spec_id_of_name("SR-FMT-CGMATERIALRESOURCEWIN10").value_or(codecs::kNoSpec);

        for (const model::ValidationIssue& issue : model::material_issues(doc)) {
            ctx.report({issue.severity, issue.code, issue.message + " " + issue.fix, {}, {}});
        }
        const std::vector<u64> unrowed = codecs::unrowed_placed_models(doc);
        for (const model::Resource* res : model::resources_in_canonical_order(doc)) {
            if (res->kind != model::ResourceKind::ModelEdit) continue;
            if (std::binary_search(unrowed.begin(), unrowed.end(), static_cast<u64>(res->name))) {
                ctx.report(blocking("MAT.UNIQUE.NO_ROW",
                                    "a prop draws its own copy of a model that the level's static-instance table has no row for, "
                                    "so the game could not load it; undo the per-prop change and make the prop unique again",
                                    hex16(static_cast<u64>(res->name))));
            }
        }
        emit_bodies(ctx, layout);
        emit_edits(ctx, layout);
    }

private:
    void emit_bodies(AssembleCtx& ctx, SpecId layout) const {
        const model::Document& doc = ctx.doc();
        std::optional<std::unordered_map<u64, Rows>> stock_rows;
        std::optional<std::unordered_map<u64, Rows>> stock_movable;
        const std::optional<LitMovableSource> movable_source = movable_shaderset_source(ctx);
        const std::optional<std::pair<u64, u32>> movable_row =
            movable_source ? std::optional<std::pair<u64, u32>>({movable_source->row.shaderset, movable_source->row.element}) : std::nullopt;
        const std::unordered_set<u32> movable_drawn = movable_row ? materials_of_movables(doc) : std::unordered_set<u32>{};
        std::optional<MovableFamily> movable_family;
        if (movable_row && !movable_drawn.empty() && codecs::material_family(movable_row->first, movable_row->second) == nullptr) {
            movable_family = stock_movable_family(*stock_files(ctx), *movable_source);
            if (movable_family) wire(*movable_family, *movable_row);
        }
        for (const model::Resource* res : model::resources_in_canonical_order(doc)) {
            if (res->kind != model::ResourceKind::Material) continue;
            const auto* body = std::get_if<model::MaterialBody>(&res->body);
            const std::string subject = std::to_string(static_cast<u64>(res->name));
            if (body == nullptr) {
                ctx.report(blocking("ASM.MAT.BODY", "a resource declared as a material does not hold a MaterialBody", subject));
                continue;
            }
            std::vector<std::pair<u64, u64>> bindings;
            bool complete = true;
            for (const model::TextureBinding& b : body->bindings) {
                const model::Resource* texture = model::find_resource(doc, b.texture);
                if (texture == nullptr || texture->kind != model::ResourceKind::Texture) {
                    ctx.report(blocking("ASM.MAT.TEXTURE",
                                        "the material binds a shader input to a texture the Document does not hold",
                                        subject));
                    complete = false;
                    continue;
                }
                bindings.emplace_back(static_cast<u64>(b.input_name), static_cast<u64>(texture->name));
            }
            if (!complete) continue;
            for (const auto& [input, texture] : body->stock_textures) bindings.emplace_back(static_cast<u64>(input), static_cast<u64>(texture));
            // A material nothing draws keeps no constants; the export checks every drawn one.
            Rows rows = codecs::document_material_rows(doc, res->id);
            // A movable's model draws with a movable row (EmitMeshResources); without that row's constants and textures the
            // game's movable Render job reads a material it never got.
            if (movable_drawn.contains(static_cast<u32>(res->id))) {
                const MovableWear wear = movable_wear(doc, stock_files(ctx), *res);
                model::MaterialBody moving = *body;
                const codecs::MaterialFamily* f = nullptr;
                if (wear.host) {
                    f = codecs::material_family(wear.row.shaderset, wear.row.element);
                    moving.mattype = wear.host->material_type;
                    moving.blendmode = wear.host->blend_mode;
                } else {
                    f = codecs::material_family(movable_row->first, movable_row->second);
                    if (f == nullptr && movable_family) f = &movable_family->family;
                }
                if (f == nullptr) {
                    ctx.report(blocking("ASM.MAT.FAMILY", "the material is drawn on a movable object with shaders whose settings are unknown", subject));
                    continue;
                }
                Status params = codecs::authored_params_status(moving, bindings, f);
                for (const Diagnostic& d : params.diagnostics()) ctx.report(d);
                if (!params.ok()) continue;
                const std::vector<u8> bytes = codecs::author_material(moving, bindings, f);
                ctx.pkg().add(emits_[0], wear.material, layout, bytes);
                if (wear.material == res->name) continue;
            }
            // A converted stock material (route 4) keeps its stock key, so the level's stock models draw it.
            if (rows.empty() && body->converted_from && stock_files(ctx) != nullptr) {
                if (!stock_rows) stock_rows = codecs::stock_model_rows(doc, *stock_files(ctx));
                if (const auto it = stock_rows->find(static_cast<u64>(res->name)); it != stock_rows->end()) rows = it->second;
            }
            // FWR-185: a stock movable drawing it binds its own model file's row, on every level; ASM.MAT.ROWS below refuses a
            // layout that clashes with a static prop's row.
            if (body->converted_from && stock_files(ctx) != nullptr && !assembler_detail::g_converted_movable_rows_dropped) {
                if (!stock_movable) stock_movable = codecs::stock_movable_rows(doc, *stock_files(ctx));
                if (const auto it = stock_movable->find(static_cast<u64>(res->name)); it != stock_movable->end())
                    for (const auto& row : it->second)
                        if (std::find(rows.begin(), rows.end(), row) == rows.end()) rows.push_back(row);
            }
            const codecs::MaterialFamily* family = nullptr;
            for (const auto& [shaderset, element] : rows) {
                const codecs::MaterialFamily* f = codecs::material_family(shaderset, element);
                if (f == nullptr) {
                    char row[48];
                    std::snprintf(row, sizeof row, "%016llX/%u", static_cast<unsigned long long>(shaderset), element);
                    ctx.report(blocking("ASM.MAT.FAMILY",
                                        std::string("the material is drawn with shaderset row ") + row +
                                            ", which no stock material is drawn with, so its shader constants cannot be derived",
                                        subject));
                    complete = false;
                } else if (family != nullptr && (f->properties.size() != family->properties.size()
                                                 || !std::equal(f->handles.begin(), f->handles.end(), family->handles.begin(), family->handles.end()))) {
                    ctx.report(blocking("ASM.MAT.ROWS",
                                        "the material is drawn with two shaderset rows whose stock constants differ in layout, and one "
                                        "material file cannot carry both",
                                        subject));
                    complete = false;
                } else if (family == nullptr) {
                    family = f;
                }
            }
            if (!complete) continue;
            if (Status params = codecs::authored_params_status(*body, bindings, family); !params.ok()) {
                for (const Diagnostic& d : params.diagnostics()) ctx.report(d);
                continue;
            }
            std::vector<u8> bytes = codecs::author_material(*body, bindings, family);
            ctx.pkg().add(emits_[0], res->name, layout, bytes);
        }
    }

    static std::optional<LitMovableSource> movable_shaderset_source(AssembleCtx& ctx) {
        const StockFileFetch* stock = stock_files(ctx);
        if (stock == nullptr) return std::nullopt;
        const model::Document& doc = ctx.doc();
        const std::unordered_set<u64> drawn = dynamic_models(doc);
        std::unordered_set<u64> document_meshes;
        bool any_movable_import = false;
        for (const model::Resource& r : doc.resources) {
            if (r.kind != model::ResourceKind::Mesh) continue;
            document_meshes.insert(static_cast<u64>(r.name));
            any_movable_import = any_movable_import || drawn.contains(static_cast<u64>(r.name));
        }
        if (!any_movable_import) return std::nullopt;
        return lit_movable_source(*stock, drawn, document_meshes);
    }

    void emit_edits(AssembleCtx& ctx, SpecId layout) const {
        const model::Document& doc = ctx.doc();
        u64 tinted_bytes = 0;
        std::size_t tinted_count = 0;
        const std::unordered_set<u32> movable_drawn = materials_of_movables(doc);
        for (const model::Resource* res : model::resources_in_canonical_order(doc)) {
            if (res->kind != model::ResourceKind::MaterialEdit) continue;
            const auto* edit = std::get_if<model::MaterialEditBody>(&res->body);
            if (edit == nullptr) {
                ctx.report(blocking("ASM.MAT.BODY", "a resource declared as a material edit does not hold a MaterialEditBody",
                                    hex16(static_cast<u64>(res->name))));
                continue;
            }
            std::optional<std::vector<u8>> bytes = lower_edit(ctx, *res, *edit);
            if (!bytes) continue;
            ctx.pkg().add(emits_[0], res->name, layout, *bytes);
            if (movable_drawn.contains(static_cast<u32>(res->id))) {
                const MovableWear wear = movable_wear(doc, stock_files(ctx), *res);
                if (!wear.twin.empty()) ctx.pkg().add(emits_[0], wear.material, layout, wear.twin);
            }
            for (const model::TextureTint& tint : edit->texture_tints) {
                for (const model::TextureBinding& b : edit->textures) {
                    if (b.input_name != tint.input) continue;
                    const model::Resource* texture = model::find_resource(doc, b.texture);
                    const auto* body = texture != nullptr ? std::get_if<model::TextureBody>(&texture->body) : nullptr;
                    if (body == nullptr) continue;
                    for (const model::TextureMip& mip : body->mips) tinted_bytes += mip.blocks.size();
                    ++tinted_count;
                }
            }
        }
        if (tinted_count != 0) {
            char text[160];
            std::snprintf(text, sizeof text, "%zu tinted texture%s use%s %.1f MB of video memory: each is fully resident in game.",
                          tinted_count, tinted_count == 1 ? "" : "s", tinted_count == 1 ? "s" : "",
                          static_cast<double>(tinted_bytes) / (1024.0 * 1024.0));
            ctx.report({Severity::Info, "MAT.TINT.VRAM", text, {}, {}});
        }
    }

    // The bytes the editor previews for this edit: its stock base lowered by the same function, refused when the
    // base or a tinted texture's base is not the file the edit was made against (R13).
    static std::optional<std::vector<u8>> lower_edit(AssembleCtx& ctx, const model::Resource& res, const model::MaterialEditBody& edit) {
        const std::string subject = hex16(static_cast<u64>(res.name));
        const StockFileFetch* stock = stock_files(ctx);
        if (stock == nullptr) {
            ctx.report(blocking("MAT.NO_GAME_FILES",
                                "material " + subject + " was edited, and this export was given no game files to apply the edit to", subject));
            return std::nullopt;
        }
        const u64 base_key = static_cast<u64>(edit.base);
        std::vector<u8> base;
        if (!(*stock)(type_hash(kMaterialType), base_key, base)) {
            ctx.report(blocking("MAT.BASE_MISSING",
                                "material " + subject + " edits the game's material " + hex16(base_key) + ", which the game files do not hold",
                                subject));
            return std::nullopt;
        }
        bool current = true;
        // The edit is a list of changed settings: it lowers onto the game's current material, and lowering refuses a
        // setting that is no longer there.
        if (bakes::material_base_sha(base) != edit.base_sha) {
            if (assembler_detail::g_stale_mutant_refuse) {
                ctx.report(blocking("MAT.STALE_BASE",
                                    "material " + subject + " was edited against a different version of the game's material " + hex16(base_key) +
                                        ". Re-apply the edit to the current game files.",
                                    subject));
                current = false;
            } else {
                // Plain nouns: the stage has no name table, so the export names them (ui::name_material_notices).
                Diagnostic carried = blocking("MAT.BASE.CARRIED",
                                              "this material was edited on an older version of the game's material; your changes were "
                                              "applied to its current version",
                                              subject);
                carried.severity = Severity::Info;
                ctx.report(std::move(carried));
            }
        }
        for (const model::TextureTint& tint : edit.texture_tints) {
            const u64 texture = static_cast<u64>(tint.base_texture);
            std::vector<u8> header;
            std::vector<u8> gpu;
            if (!(*stock)(type_hash(kTextureType), texture, header)) {
                ctx.report(blocking("TEX.TINT.BASE_MISSING",
                                    "material " + subject + " tints the game's texture " + hex16(texture) + ", which the game files do not hold",
                                    subject));
                current = false;
                continue;
            }
            if (!(*stock)(type_hash(kTextureGpuType), texture, gpu)) gpu.clear();   // a texture with no resident mips has none
            if (bakes::texture_base_sha(header, gpu) != tint.base_sha) {
                ctx.report(blocking("TEX.TINT.STALE_BASE",
                                    "this material tints a game texture that a game update changed. The editor makes the tint again from "
                                    "the new version when the project is open (a notice says when); export after that notice. The "
                                    "export itself changes nothing.",
                                    subject));
                current = false;
            }
        }
        if (!current) return std::nullopt;
        Result<std::vector<u8>> lowered = bakes::lower_document_material_edit(ctx.doc(), edit, base);
        for (const Diagnostic& d : lowered.diagnostics()) ctx.report(d);
        if (!lowered.has_value()) return std::nullopt;
        return std::move(lowered.value());
    }

    ResourceTypeHash emits_[1] = {static_cast<ResourceTypeHash>(type_hash(kMaterialType))};
};

}  // namespace

std::unique_ptr<AssemblerStage> make_material_stage() { return std::make_unique<EmitMaterialResources>(); }

std::vector<std::pair<u64, u64>> movable_material_files(const model::Document& doc, const StockFileFetch& stock) {
    const u64 material_type = type_hash(kMaterialType), texture_type = type_hash(kTextureType);
    const std::unordered_set<u32> drawn = materials_of_movables(doc);
    std::vector<std::pair<u64, u64>> files;
    std::vector<u8> bytes;
    std::string error;
    for (const model::Resource& res : doc.resources) {
        if (!drawn.contains(static_cast<u32>(res.id)) || (res.kind != model::ResourceKind::Material && res.kind != model::ResourceKind::MaterialEdit)) continue;
        const MovableWear wear = movable_wear(doc, &stock, res);
        if (wear.material == res.name) continue;
        files.emplace_back(material_type, static_cast<u64>(wear.material));
        const auto* edit = std::get_if<model::MaterialEditBody>(&res.body);
        codecs::MaterialReader twin, base;
        if (edit == nullptr || !twin.decode(wear.twin, error) || !stock(material_type, static_cast<u64>(edit->base), bytes) || !base.decode(bytes, error)) continue;
        for (const auto& [input, texture] : twin.resource().texture_bindings) {
            const bool in_base = std::ranges::any_of(base.resource().texture_bindings, [&](const auto& b) { return b.second == texture; });
            if (!in_base && stock(texture_type, texture, bytes)) files.emplace_back(texture_type, texture);
        }
    }
    std::ranges::sort(files);
    files.erase(std::unique(files.begin(), files.end()), files.end());
    return files;
}

}  // namespace echo
