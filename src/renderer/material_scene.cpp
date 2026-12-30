#include <echo/codecs/shader_input_vocabulary.hpp>
#include <echo/renderer/material_scene.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/texture_resource.hpp>

namespace echo::render {

namespace {
// ECHO_NO_SHADER_PROGRAMS (A/B image, sanity and frame-time checks with one binary): set, every shader program is
// off; "all", dyson's backdrop programs too. An off batch keeps the generic shading.
enum class ProgramsSwitch { On, ShaderOff, AllOff };
ProgramsSwitch programs_switch() {
    static const ProgramsSwitch value = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_NO_SHADER_PROGRAMS") != 0 || env == nullptr) return ProgramsSwitch::On;
        const bool all = std::string(env) == "all";
        std::free(env);
        return all ? ProgramsSwitch::AllOff : ProgramsSwitch::ShaderOff;
    }();
    return value;
}

// ECHO_SP_UNPORTED (material_law's glass must-fail): a comma-separated list of PS hashes whose ports are ignored, so
// those batches take the generic path they took before they were ported.
bool program_unported(const ShaderProgram& program) {
    static const std::string list = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_SP_UNPORTED") != 0 || env == nullptr) return std::string{};
        std::string value = "," + std::string(env) + ",";
        std::free(env);
        return value;
    }();
    return !list.empty() && list.find("," + std::string(program.ps) + ",") != std::string::npos;
}

// ECHO_TEXTURE_MUTANT=refuse-arrays restores the old texture-array refusal (shader_program_tests' must-fail).
bool arrays_refused_mutant() {
    static const bool on = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_TEXTURE_MUTANT") != 0 || env == nullptr) return false;
        const bool refuse = std::string(env) == "refuse-arrays";
        std::free(env);
        return refuse;
    }();
    return on;
}

// ECHO_PARAM_MUTANT=cap256 packs at most 256 dwords per pass, the old fixed block (shader_program_tests' must-fail).
bool param_cap_mutant() {
    static const bool on = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_PARAM_MUTANT") != 0 || env == nullptr) return false;
        const bool cap = std::string(env) == "cap256";
        std::free(env);
        return cap;
    }();
    return on;
}
}  // namespace
namespace {

std::string hex_asset(u64 v) {
    char buffer[19];
    std::snprintf(buffer, sizeof buffer, "0x%016llX", static_cast<unsigned long long>(v));
    return std::string(buffer);
}

// A derived model binds its root's shaderset run until the level table holds a run of its own.
u64 level_table_model(const ShaderSetLink& link, const MeshBatch& batch) {
    u64 shaderset = 0;
    u32 element = 0;
    if (batch.root_model == 0 || link.key_of(batch.model_asset, batch.shaderset_index, shaderset, element)) return batch.model_asset;
    return batch.root_model;
}

// ★ A model the level table places no run for (a CInstanceModelCR model) binds its own file's
//   `meshshadersets` row, which every draw's shaderset index addresses (MESH.LOAD.DRAW_SHADERSET).
bool binds_own_row(const ShaderSetLink& link, const MeshBatch& batch, u64 table_model) {
    return batch.own_shaderset != 0 && !link.places(table_model);
}

bool model_batch_key(const ShaderSetLink& link, const MeshBatch& batch, u64 table_model, u64& shaderset, u32& element) {
    if (!binds_own_row(link, batch, table_model)) return link.key_of(table_model, batch.shaderset_index, shaderset, element);
    shaderset = batch.own_shaderset;
    element = batch.own_element;
    return true;
}

// The shader-input and property names this renderer knows how to spell, hashed once. Every one of
// them is HASH-EXACT against a recovered vocabulary; an unrecovered key is never given a plausible
// label and never guessed at.
struct Keys {
    u64 layer0_base;    // our notes -- the STATIC WORLD family
    u64 shading_base;   // our notes -- the CHARACTER family
    u64 layer0_uvset;
    u64 baseuvset;
};

const Keys& keys() {
    static const Keys k{static_cast<u64>(rad_hash("layer0_basecolor_map")),
                        static_cast<u64>(rad_hash("shading_basecolormap")),
                        static_cast<u64>(rad_hash("layer0.uvset")),
                        static_cast<u64>(rad_hash("baseuvset"))};
    return k;
}


// One of an element's inputs, already bound the way InitShaderInputs binds it.
struct Candidate {
    u64       asset{};
    u64       key{};    // the input NAME hash -- published as a hash when it has no preimage
    u16       layer{};  // SShaderInputData+18; the agreement with the `layerN_` names is COUNTED
    u16       slot{};   // +22, the descriptor-table index -- the shader's own declaration order
    u32       order{};  // position in the element's input list, for a stable answer when slots tie
    InputRole role{};   // classified once, where the name is read
};

// ★ LAYER FIRST, ALWAYS, AND IT IS THE RECORD'S FIELD RATHER THAN THE NAME'S INDEX. A preview with
//   one opaque pass shows the BASE layer, and `layer` is where the engine reads it -- nothing in
//   `CGShaderSetInstance::InitShaderInputs` parses a name.
//   ★ THE TWO ARE NOT THE SAME NUMBER, WHICH THIS FILE USED TO CLAIM THEY WERE. 308 of the 4,980
//     `layerN_` records corpus-wide carry `layer == 0` under a name whose index is 1, 2 or 3; the
//     reverse never happens. Sorting by the field is still the engine-faithful choice, but the
//     justification "the field agrees with the name" was false and is now COUNTED
//     (`inputs_layer_field_zeroed`) instead of asserted in a comment.
//   SLOT is the tie-break inside a layer and is the only thing `prefer_last_slot` inverts:
//   it is the shader's declaration order, which is an INFERENCE about where a base colour sits, so
//   the opposite reading is rendered and committed rather than reasoned about.
bool prefer(const Candidate& a, const Candidate& b, bool last_slot) noexcept {
    if (a.layer != b.layer) return a.layer < b.layer;
    if (a.slot != b.slot) return last_slot ? a.slot > b.slot : a.slot < b.slot;
    return last_slot ? a.order > b.order : a.order < b.order;
}

// ★ A UV-SET PROPERTY IS AN INTEGER, NOT A FLOAT. `layer0.uvset` holds the raw word 0 or 1; read as
//   a float the 1 prints as 1.401e-45, which is the bit pattern and not the value. The codec hands
//   the blob back as floats because most properties are floats, so the four bytes are taken back
//   verbatim here rather than converted.
//
// ★ THIS IS ALSO WHERE THE MATERIAL-PROPERTY COLOUR SPACE WOULD BITE AND DOES NOT. `colorspace == 1`
//   means the stored floats are ALREADY LINEAR (the engine converts on the way in from the tool and
//   back on the way out), so a renderer that "converts to linear" a second time draws every
//   coloured material too dark. The two properties read here carry `colorspace == 0` on every
//   material the corpus ships and are indices rather than colours, so nothing is converted either
//   way -- and `MaterialEntry::properties_tool_srgb` publishes how many properties of the OPPOSITE
//   kind the material holds, so the census is visible instead of assumed.
bool read_index_property(const codecs::MaterialResource& material, u64 name, u8& out,
                         u16& colorspace) {
    const codecs::MatPropHandle* handle = material.find_property(name);
    if (handle == nullptr) return false;
    colorspace = handle->colorspace;
    const std::vector<float> raw = material.property_floats(*handle);
    if (raw.empty()) return false;
    u32 bits = 0;
    std::memcpy(&bits, &raw[0], sizeof bits);
    if (bits > 7u) return false;   // a UV set index that no vertex format could carry
    out = static_cast<u8>(bits);
    return true;
}

f32 read_float_property(const codecs::MaterialResource& material, u64 name) {
    const codecs::MatPropHandle* handle = material.find_property(name);
    if (handle == nullptr) return 0.f;
    const std::vector<float> raw = material.property_floats(*handle);
    return raw.empty() ? 0.f : raw[0];
}

// One (level, source bytes) pair on the way to the GPU.
struct LevelSource {
    u32              width{};
    u32              height{};
    u64              bytes{};
    const u8*        data{};
    std::vector<u8>  owned;   // populated for a streamed level, empty for a resident one
};

}  // namespace

InputRole classify_shader_input(u64 name) noexcept { return codecs::classify_shader_input_name(name).role; }

u32 shader_input_vocabulary_size() noexcept { return codecs::shader_input_vocabulary_size(); }

u32 shader_input_vocabulary_collisions() noexcept { return codecs::shader_input_vocabulary_collisions(); }

u32 shader_input_max_layer() noexcept { return codecs::kShaderInputMaxLayer; }

const MaterialEntry& MaterialCatalogue::lookup(Symbol64 name) {
    const u64  key = static_cast<u64>(name);
    const auto found = entries_.find(key);
    if (found != entries_.end()) return found->second;

    ++requested_;
    MaterialEntry entry;
    std::vector<u8> blob;
    if (provider_ == nullptr || !provider_->fetch(name, blob)) {
        ++missing_;
        return entries_.emplace(key, entry).first->second;
    }
    codecs::MaterialReader reader;
    std::string            error;
    if (!reader.decode(blob, error)) {
        ++failed_;
        if (diagnostics_.size() < 8) {
            diagnostics_.push_back({Severity::Warning, "RND.MAT.DECODE",
                                    "material " + hex_asset(key) + " did not decode: " + error,
                                    hex_asset(key), std::nullopt});
        }
        return entries_.emplace(key, entry).first->second;
    }
    ++decoded_;

    const codecs::MaterialResource& res =
        resources_.emplace(key, reader.resource()).first->second;
    entry.present = true;
    entry.material_type = res.material_type;
    entry.blend_mode = res.blend_mode;
    entry.overrides_textures = res.overrides_textures();
    entry.bindings = static_cast<u32>(res.texture_bindings.size());
    entry.properties = static_cast<u32>(res.prop_handles.size());
    for (const auto& handle : res.prop_handles) {
        if (handle.second.tool_srgb()) ++entry.properties_tool_srgb;
    }
    tool_srgb_props_ += entry.properties_tool_srgb;
    if (!entry.overrides_textures) ++no_override_;

    // ★ TWO FAMILIES, TRIED IN ORDER, AND THE ORDER IS PROVABLY IRRELEVANT: no material in the
    //   1,713-file bucket binds both keys (measured: layer0-only 508, shading-only 710, both 0).
    // 0xFFFF..FF is SShaderInputData's "unbound" sentinel, not an asset id, so it is filtered here
    // rather than handed to a provider that would simply not find it.
    const u64* layer0 = res.find_texture(keys().layer0_base);
    const u64* shading = layer0 != nullptr ? nullptr : res.find_texture(keys().shading_base);
    u16        colorspace = 0;
    if (layer0 != nullptr && *layer0 != ~u64{0}) {
        entry.base_colour = *layer0;
        entry.via_layer0 = true;
        entry.uv_set_property =
            read_index_property(res, keys().layer0_uvset, entry.base_uv_set, colorspace) ? 1u : 0u;
    } else if (shading != nullptr && *shading != ~u64{0}) {
        entry.base_colour = *shading;
        entry.via_shading = true;
        entry.uv_set_property =
            read_index_property(res, keys().baseuvset, entry.base_uv_set, colorspace) ? 2u : 0u;
    }
    entry.uv_set_colorspace = colorspace;
    if (entry.base_colour != 0) ++with_base_;
    else ++without_base_;
    if (entry.base_uv_set != 0) ++uv_non_zero_;

    return entries_.emplace(key, entry).first->second;
}

ChangedAssets MaterialCatalogue::forget_changed(std::span<const ResourceId> resources, bool all) {
    if (provider_ == nullptr) return {};
    ChangedAssets changed = provider_->changed_assets(resources, all);
    for (const u64 material : changed.materials) {
        entries_.erase(material);
        resources_.erase(material);
    }
    return changed;
}

const codecs::MaterialResource* MaterialCatalogue::resource(Symbol64 name) {
    lookup(name);   // decodes once, whoever asks first
    const auto found = resources_.find(static_cast<u64>(name));
    return found == resources_.end() ? nullptr : &found->second;
}

namespace {

const TextureUpload* find_upload(std::span<const TextureUpload> held, u64 asset) {
    const auto at = std::ranges::find(held, asset, &TextureUpload::asset);
    return at != held.end() && asset != 0 ? &*at : nullptr;   // 0: a dropped upload
}

// One texture asset loaded once per build into `out.textures`: the maps of build_material_scene and the
// decals' textures (load_textures).
struct TextureLoader {
    const MaterialSources& sources;
    MaterialScene&         out;
    std::span<const TextureUpload> held;
    // Resolved once per texture asset; kNoTexture means "named and NOT loadable", which is a
    // different answer from "not named" and is drawn differently.
    std::unordered_map<u64, u32> resolved;
    codecs::TextureReader        reader;
    TextureBlobs                 blobs;


    void refuse(u64 asset, const char* why) {
        ++out.textures_refused;
        if (out.diagnostics.size() < 12) {
            out.diagnostics.push_back({Severity::Warning, "RND.TEX.REFUSED",
                                       "texture " + hex_asset(asset) + " was refused: " + why
                                           + ". The submeshes that name it are drawn with the "
                                             "missing-texture flag rather than with a substitute.",
                                       hex_asset(asset), std::nullopt});
        }
    }

    // A Texture2D site cannot read an array texture's views, so the array is unbound there (the missing-texture
    // flag) rather than drawn as its first slice. An array site reads a 2-D texture as its one slice, as the stock
    // gTex2DArrayTable reads do.
    u32 load(u64 asset, bool array_site = false) {
        const u32 slot = load_any(asset);
        if (slot == MaterialScene::kNoTexture || array_site || out.textures[slot].slices == 1) return slot;
        ++out.array_textures_at_2d_sites;
        return MaterialScene::kNoTexture;
    }

    u32 load_any(u64 asset) {
        const auto seen = resolved.find(asset);
        if (seen != resolved.end()) return seen->second;
        u32 slot = MaterialScene::kNoTexture;
        ++out.textures_requested;
        if (const TextureUpload* have = find_upload(held, asset)) {
            slot = static_cast<u32>(out.textures.size());
            TextureUpload& known = out.textures.emplace_back();
            known.asset = asset;
            known.dxgi_format = have->dxgi_format;
            known.slices = have->slices;
            resolved.emplace(asset, slot);
            return slot;
        }

        blobs.resource.clear();
        blobs.sidecar.clear();
        if (sources.textures == nullptr
            || !sources.textures->fetch(static_cast<Symbol64>(asset), blobs)) {
            ++out.textures_absent;
            resolved.emplace(asset, slot);
            return slot;
        }
        std::string error;
        if (!reader.decode(blobs.resource, blobs.sidecar, error)) {
            ++out.textures_failed;
            if (out.diagnostics.size() < 12) {
                out.diagnostics.push_back({Severity::Warning, "RND.TEX.DECODE",
                                           "texture " + hex_asset(asset) + " did not decode: "
                                               + error,
                                           hex_asset(asset), std::nullopt});
            }
            resolved.emplace(asset, slot);
            return slot;
        }

        const codecs::TextureResource& tex = reader.resource();
        // ★ REFUSED RATHER THAN GUESSED AT. A volume texture is a different D3D resource shape
        //   and a different SRV; uploading its first slice as a 2-D texture would draw something
        //   plausible. None of the 351 base-colour textures the world binds is one (measured 0).
        //   An array uploads as a Texture2DArray of its resident chain: the packfile layout of an
        //   array's streamed level is not decoded, so its streamed levels are never fetched.
        const u32 slices = std::max(1u, tex.array_size);
        if (tex.is_volume != 0 || tex.dds.is_volume()) { refuse(asset, "it is a volume texture"); }
        else if (slices > 1 && arrays_refused_mutant()) { refuse(asset, "it is a texture array"); }
        else if (std::max(1u, tex.dds.array_size) != slices) {
            refuse(asset, "the DDS array size and the resource record disagree");
        }
        else if (tex.res_mips == 0 || tex.total_mips == 0) { refuse(asset, "it declares no mips"); }
        else if (tex.dds.mip_count != tex.res_mips) {
            refuse(asset, "the DDS mip count and the resident-stream record disagree");
        } else if (tex.images.size() < u64{tex.res_mips} * slices) {
            refuse(asset, "the payload holds fewer images than the record claims");
        } else {
            const u32 streamed_levels = tex.total_mips - tex.res_mips;
            const bool stream = sources.stream_mips && streamed_levels > 0 && slices == 1;

            // ★★ THE MIP MAPPING, AND ITS NEGATIVE CONTROL, PER IMAGE. Payload image `j` is D3D
            //    level `total_mips - res_mips + j`; the rival reading makes it level
            //    `res_mips - 1 - j`. Each image's own stated size is compared against both.
            bool forward = true;
            for (u32 j = 0; j < tex.res_mips; ++j) {
                const codecs::TextureImage& image = tex.images[j];
                const u32 level = streamed_levels + j;
                const u32 rival = tex.res_mips - 1u - j;
                ++out.mip_images_checked;
                const bool fwd = image.width == std::max(1u, tex.full_width >> level)
                                 && image.height == std::max(1u, tex.full_height >> level);
                const bool rev = image.width == std::max(1u, tex.full_width >> rival)
                                 && image.height == std::max(1u, tex.full_height >> rival);
                if (fwd) ++out.mip_images_forward_ok;
                if (rev) ++out.mip_images_reversed_ok;
                if (!fwd) forward = false;
            }
            if (!forward) {
                refuse(asset, "a resident image's size does not match the level it must be");
            } else {
                std::vector<LevelSource> levels;
                levels.reserve(stream ? tex.total_mips : tex.res_mips);
                bool ok = true;
                // Counted locally and folded in only if the texture survives: a refused texture
                // that had already fetched two of its four levels must not appear in the published
                // totals as if those levels were on the GPU.
                u32 streamed_taken = 0;
                u32 resident_taken = 0;
                u32 negative_ids = 0;
                std::vector<StreamedLevel> streamable;

                if (stream) {
                    for (u32 level = 0; level < streamed_levels && ok; ++level) {
                        const u32 slot_index = tex.slot_for_level(level);
                        LevelSource src;
                        src.width = std::max(1u, tex.full_width >> level);
                        src.height = std::max(1u, tex.full_height >> level);
                        src.bytes = codecs::dxgi_image_bytes(tex.dxgi_format, src.width, src.height);
                        // ★★ `< 0` WOULD BE WRONG HERE AND IT COST TEN OF THIS LEVEL'S TWENTY-FIVE
                        //    BASE COLOURS BEFORE IT WAS CAUGHT. The array is `int64_t` and its
                        //    "not streamed" sentinel is -1, but the entries are rad_hash asset ids
                        //    and roughly half of those have the top bit set -- so a `< 0` test
                        //    refuses every packfile whose id happens to sort negative. The sentinel
                        //    is compared for EXACTLY, and whether a level is streamed at all is
                        //    `level_is_streamed`'s question, not this array's.
                        //    `MaterialScene::levels_streamed_signed_negative` counts the ones the
                        //    wrong test would have thrown away, so a regression cannot be silent.
                        if (slot_index >= codecs::TextureResource::kMaxMips
                            || !tex.level_is_streamed(level)
                            || tex.streamed_mip_asset[slot_index] == -1) {
                            refuse(asset, "a level is not resident and names no packfile");
                            ok = false;
                            break;
                        }
                        if (tex.streamed_mip_asset[slot_index] < 0) ++negative_ids;
                        // The resource states this level's byte count twice -- once as
                        // mip_size[slot] and once through the format's footprint. They must agree
                        // before a file is opened, or the length check below proves nothing.
                        if (tex.mip_size[slot_index] != src.bytes) {
                            refuse(asset, "a streamed level's stated size and its format footprint "
                                          "disagree");
                            ok = false;
                            break;
                        }
                        const u64 packfile = static_cast<u64>(tex.streamed_mip_asset[slot_index]);
                        if (!sources.full_chain) {
                            streamable.push_back({packfile, src.width, src.height, src.bytes});
                            continue;
                        }
                        if (!sources.textures->fetch_packfile(static_cast<Symbol64>(packfile),
                                                              src.owned)) {
                            ++out.packfiles_missing;
                            refuse(asset, "a streamed level's packfile is not in the corpus");
                            ok = false;
                            break;
                        }
                        if (src.owned.size() != src.bytes) {
                            ++out.packfiles_wrong_size;
                            refuse(asset, "a streamed level's packfile is not the length the "
                                          "resource states");
                            ok = false;
                            break;
                        }
                        src.data = src.owned.data();
                        levels.push_back(std::move(src));
                        ++streamed_taken;
                    }
                }

                // The payload's images are slice-major, level-minor: D3D subresource order.
                for (u32 j = 0; j < tex.res_mips * slices && ok; ++j) {
                    const codecs::TextureImage& image = tex.images[j];
                    const u8* bytes = tex.image_data(j);
                    if (bytes == nullptr) {
                        refuse(asset, "a resident image lies outside the payload");
                        ok = false;
                        break;
                    }
                    LevelSource src;
                    src.width = image.width;
                    src.height = image.height;
                    src.bytes = image.bytes;
                    src.data = bytes;
                    levels.push_back(std::move(src));
                    ++resident_taken;
                }

                if (ok && !levels.empty()) {
                    TextureUpload upload;
                    upload.asset = asset;
                    upload.dxgi_format = tex.dxgi_format;   // ★ UNCHANGED. See the header.
                    upload.width = levels.front().width;
                    upload.height = levels.front().height;
                    upload.full_width = tex.full_width;
                    upload.full_height = tex.full_height;
                    upload.total_mips = tex.total_mips;
                    upload.resident_mips = tex.res_mips;
                    upload.streamed = stream && sources.full_chain;
                    // The engine streams only what ships its 8 smallest mips inline (CGTextureCache's
                    // object task skips a texture with fewer resident); every streamed one in the
                    // bucket does.
                    if (tex.res_mips >= kEngineShippedMipCount && tex.gpu_stream == 0) {
                        upload.streamable = std::move(streamable);
                    }
                    upload.srgb = codecs::dxgi_format_is_srgb(tex.dxgi_format);
                    upload.slices = slices;
                    upload.levels.reserve(levels.size());
                    u64 total = 0;
                    for (const LevelSource& src : levels) total += src.bytes;
                    upload.texels.resize(static_cast<std::size_t>(total));
                    u64 at = 0;
                    for (const LevelSource& src : levels) {
                        std::memcpy(upload.texels.data() + at, src.data,
                                    static_cast<std::size_t>(src.bytes));
                        upload.levels.push_back({src.width, src.height, at, src.bytes});
                        at += src.bytes;
                    }
                    out.texel_bytes += total;
                    // The resident comparison is texel bytes against texel bytes; the payload's
                    // 148-byte DDS header is not uploaded and does not belong in either side.
                    for (u32 j = 0; j < tex.res_mips * slices; ++j) {
                        out.texel_bytes_resident += tex.images[j].bytes;
                    }
                    out.levels_streamed += streamed_taken;
                    out.levels_streamable += static_cast<u32>(upload.streamable.size());
                    out.levels_resident += resident_taken;
                    out.levels_streamed_signed_negative += negative_ids;
                    if (stream) ++out.textures_streamed;
                    if (tex.res_mips < tex.total_mips) ++out.textures_partial;
                    if (slices > 1) ++out.textures_array;
                    ++out.textures_loaded;
                    slot = static_cast<u32>(out.textures.size());
                    out.textures.push_back(std::move(upload));
                }
            }
        }
        resolved.emplace(asset, slot);
        return slot;
    }
};

}  // namespace

MaterialScene build_material_scene(const MeshScene& mesh, const MaterialSources& sources) { return build_material_scene(mesh, sources, {}); }

MaterialScene build_material_scene(const MeshScene& mesh, const MaterialSources& sources, std::span<const TextureUpload> held) {
    const auto    started = std::chrono::steady_clock::now();
    MaterialScene out;
    if (sources.textures != nullptr) out.packfile_source = sources.textures->packfile_reader();
    out.batches = static_cast<u32>(mesh.batches.size());
    out.batch_texture.assign(mesh.batches.size(), MaterialScene::kNoTexture);
    out.batch_mode.assign(mesh.batches.size(), ShadeMode::Flat);
    out.batch_source.assign(mesh.batches.size(), BaseColourSource::None);
    out.batch_law.assign(mesh.batches.size(), codecs::MaterialLawParams{});
    out.batch_layers.assign(mesh.batches.size(), codecs::MaterialLayerLaws{});
    out.batch_emissive_texture.assign(mesh.batches.size(), MaterialScene::kNoTexture);
    out.batch_pass.assign(mesh.batches.size(), BatchPass{});
    const u64 emissive_key = static_cast<u64>(rad_hash("layer0_emissive_map"));
    const u64 rim_key = static_cast<u64>(rad_hash("layer0_rimlighting_map"));
    const u64 rim1_key = static_cast<u64>(rad_hash("layer1_rimlighting_map"));
    const u64 blend_mask1_key = static_cast<u64>(rad_hash("layer1_layerblend_blendmask"));
    const u64 blend_mask2_key = static_cast<u64>(rad_hash("layer2_layerblend_blendmask"));
    const std::array<std::array<u64, 3>, 2> glow_keys{{
        {rim1_key, static_cast<u64>(rad_hash("layer1_rimlighting_map2")), static_cast<u64>(rad_hash("layer1_flowmap_map"))},
        {static_cast<u64>(rad_hash("layer2_rimlighting_map")), static_cast<u64>(rad_hash("layer2_rimlighting_map2")),
         static_cast<u64>(rad_hash("layer2_flowmap_map"))},
    }};
    constexpr std::array<std::array<u32, 3>, 2> glow_slots{{
        {kPassMapGlow1, kPassMapGlow1Map2, kPassMapFlow1},
        {kPassMapGlow2, kPassMapGlow2Map2, kPassMapFlow2},
    }};
    const u64 normal0_key = static_cast<u64>(rad_hash("layer0_normalmap_map"));
    const u64 specular0_key = static_cast<u64>(rad_hash("layer0_specular_map"));
    const u64 backdrop_atlas_key = static_cast<u64>(rad_hash("layer0_albedo_map"));
    const u64 backdrop_noise_key = static_cast<u64>(rad_hash("layer2_blend_mask"));
    const std::array<u64, 3> lit_backdrop_keys{static_cast<u64>(rad_hash("layer0_albedo_map")),
                                               static_cast<u64>(rad_hash("layer1_flowmap_map")),
                                               static_cast<u64>(rad_hash("layer1_blend_mask"))};
    const std::array<u64, 2> backdrop_offset_keys{static_cast<u64>(rad_hash("layer0_albedo_map_uoffset")),
                                                  static_cast<u64>(rad_hash("layer0_flipbook_offset"))};

    TextureLoader loader{sources, out, held};
    const auto load = [&](u64 asset) { return loader.load(asset); };

    // ★ THE FORMAT PROBE. Choosing a base colour among inputs whose NAMES have no recovered
    //   preimage means asking the texture what it is: an `_SRGB` DXGI format holds sRGB-encoded
    //   bytes and nothing but a colour map is stored that way. The verdict is cached per asset, and
    //   the number of probes is published because a probe is a file read for a texture that may
    //   never be uploaded.
    //
    //   ★★ THE FORMAT IS THE AUTHORITY, NOT THE FLAG. The resource states its colour space
    //      twice -- the DXGI format at +216 and an `is_srgb` word at +220 -- and they agree on
    //      12,275/12,275. `dxgi_format_is_srgb` is asked because that is the same function the SRV
    //      path uses, and the disagreements with +220 are COUNTED, so "they agree" stays a
    //      measurement here rather than an inherited claim.
    std::unordered_map<u64, u8> srgb_verdict;   // 0 unknown/absent, 1 linear, 2 sRGB
    codecs::TextureReader       prober;
    TextureBlobs                probe_blobs;
    // Set only while the role-refusal measurement is probing, so its cost lands in its own counter
    // and the product path's probe budget still measures the product path.
    bool measuring = false;
    const auto is_srgb = [&](u64 asset) -> bool {
        const auto seen = srgb_verdict.find(asset);
        if (seen != srgb_verdict.end()) return seen->second == 2;
        u8 verdict = 0;
        if (measuring) ++out.textures_probed_measuring;
        else ++out.textures_probed;
        probe_blobs.resource.clear();
        probe_blobs.sidecar.clear();
        if (const TextureUpload* have = find_upload(held, asset)) {
            verdict = codecs::dxgi_format_is_srgb(have->dxgi_format) ? 2u : 1u;
        } else if (sources.textures != nullptr
            && sources.textures->fetch(static_cast<Symbol64>(asset), probe_blobs)) {
            std::string error;
            if (prober.decode(probe_blobs.resource, probe_blobs.sidecar, error)) {
                const codecs::TextureResource& tex = prober.resource();
                const bool by_format = codecs::dxgi_format_is_srgb(tex.dxgi_format);
                if (by_format != tex.srgb()) ++out.srgb_format_flag_disagrees;
                verdict = by_format ? 2u : 1u;
            }
        }
        srgb_verdict.emplace(asset, verdict);
        return verdict == 2;
    };

    // ★★ THE ENGINE'S OWN BINDING RULE, EXECUTED PER INPUT.
    //    `CGShaderSetInstance::InitShaderInputs`:
    //        tex = record.textureassetid                    // the shaderset's DEFAULT, verbatim
    //        if (material.flags & 0x200 && record.engineresource == 0)
    //            hit = material's +336 map[record.inputname]; if (hit) tex = hit
    //    There is no fallback branch and no "missing texture" case: with bit 9 clear the shaderset
    //    IS the source of truth, which is why 366 stock materials need no override map at all.
    std::vector<Candidate>                  bound;
    std::unordered_map<u64, InputNameCensus> census;
    const auto pick_base = [&](const ShaderSetElement& element,
                               const codecs::MaterialResource* material,
                               Candidate& out_pick) -> BaseColourSource {
        bound.clear();
        Candidate named{};
        bool      have_named = false;
        u32       order = 0;
        for (const ShaderInput& input : element.inputs) {
            ++out.inputs_examined;
            u64  asset = input.textureassetid;
            bool overridden = false;
            if (material != nullptr && input.engineresource == 0) {
                // find_texture applies the bit-9 gate itself and returns null when it is clear.
                const u64* hit = material->find_texture(input.inputname);
                if (hit != nullptr) {
                    asset = *hit;
                    overridden = true;
                }
            }
            const u32 at = order++;
            if (asset == 0 || asset == ~u64{0}) continue;
            if (overridden) ++out.inputs_bound_override;
            else ++out.inputs_bound_default;

            const codecs::ShaderInputName entry = codecs::classify_shader_input_name(input.inputname);
            InputNameCensus&      row = census[input.inputname];
            row.key = input.inputname;
            row.role = entry.role;
            ++row.inputs_bound;
            if (entry.role == InputRole::Unrecovered) {
                ++out.inputs_unrecovered_name;
                if (input.layer > codecs::kShaderInputMaxLayer) ++out.inputs_layer_above_vocabulary;
            } else if (entry.layer_indexed) {
                // The name says which layer it is; the record says so too, and neither knows the
                // other. Zero under a non-zero name is a measured third of a percent of records
                // and is counted apart from a real conflict -- see the header.
                if (input.layer == entry.layer) ++out.inputs_layer_field_agrees;
                else if (input.layer == 0) ++out.inputs_layer_field_zeroed;
                else ++out.inputs_layer_field_conflicts;
            }

            const Candidate candidate{asset,      input.inputname, input.layer,
                                      input.slot, at,              entry.role};
            if (entry.role == InputRole::BaseColour) {
                if (!have_named || prefer(candidate, named, false)) {
                    named = candidate;
                    have_named = true;
                }
            }
            bound.push_back(candidate);
        }
        if (have_named) {
            out_pick = named;
            return BaseColourSource::ShaderSetNamed;
        }
        // Only now is a file opened to ask what a texture IS -- a named key never costs a probe.
        // ★ AND ONLY AN UNRECOVERED NAME EVER REACHES THE PROBE. A recovered name that is not a
        //   base colour is refused here whatever its format, because the format cannot tell an
        //   emissive map from an albedo and the name can.
        Candidate role{};
        bool      have_role = false;
        u32       colours = 0;
        for (const Candidate& candidate : bound) {
            if (candidate.role == InputRole::NotBaseColour) {
                ++out.inputs_excluded_by_role;
                ++census[candidate.key].inputs_excluded;
                continue;
            }
            if (!is_srgb(candidate.asset)) continue;
            ++colours;
            if (!have_role || prefer(candidate, role, sources.prefer_last_slot)) {
                role = candidate;
                have_role = true;
            }
        }
        // ★★ WHAT THE ROLE GUARD REFUSED, MEASURED WHERE THE DECISION IS MADE. The same loop with
        //    the role exclusion removed is what a format test alone would have taken; a batch the
        //    blind pass finds and this one does not is a batch whose coverage the guard costs, and
        //    the NAME it would have taken is recorded so the loss can be read by role rather than
        //    as a total. Off unless asked: every candidate probed here is a texture the guard
        //    exists to leave shut. See MaterialScene::batches_base_lost_to_role.
        if (sources.measure_role_refusals) {
            Candidate blind{};
            bool      have_blind = false;
            measuring = true;
            for (const Candidate& candidate : bound) {
                if (!is_srgb(candidate.asset)) continue;
                if (!have_blind || prefer(candidate, blind, sources.prefer_last_slot)) {
                    blind = candidate;
                    have_blind = true;
                }
            }
            measuring = false;
            if (have_blind && !have_role) {
                ++out.batches_base_lost_to_role;
                InputNameCensus& lost_row = census[blind.key];
                lost_row.key = blind.key;
                ++lost_row.batches_lost;
            } else if (have_blind && have_role && blind.key != role.key) {
                ++out.batches_base_pick_moved_by_role;
            }
        }

        if (!have_role) return BaseColourSource::None;
        if (colours > 1) ++out.batches_srgb_tie;
        out_pick = role;
        return BaseColourSource::ShaderSetSrgbRole;
    };

    std::vector<const ShaderSetElement*> batch_element(mesh.batches.size(), nullptr);
    for (std::size_t i = 0; i < mesh.batches.size(); ++i) {
        const MeshBatch& batch = mesh.batches[i];
        const u64        triangles = batch.index_count / 3u;
        if (sources.materials == nullptr || batch.material == 0) {
            ++out.batches_no_material;
            out.triangles_flat += triangles;
            ++out.batches_flat;
            continue;
        }
        const MaterialEntry& entry =
            sources.materials->lookup(static_cast<Symbol64>(batch.material));

        // ★ THE LEVEL'S TABLE FIRST, AND WHEN IT ANSWERS IT ANSWERS ALONE. A batch the level
        //   places binds exactly what its element declares; falling back to the material's own
        //   `layer0_basecolor_map` would put a texture on a surface the engine would not, which is
        //   a plausible-looking wrong picture rather than a visible gap.
        const ShaderSetElement* element = nullptr;
        const u64               table_model = sources.link != nullptr ? level_table_model(*sources.link, batch) : 0;
        if (sources.link != nullptr && batch.model_asset != 0) {
            element = binds_own_row(*sources.link, batch, table_model)
                          ? sources.link->resolve_element(batch.own_shaderset, batch.own_element)
                          : sources.link->resolve(table_model, batch.shaderset_index);
        } else if (sources.link != nullptr && batch.shaderset != 0) {
            element = sources.link->resolve_element(batch.shaderset, batch.shaderset_index);
        }
        u64              base = 0;
        u64              base_key = 0;
        BaseColourSource source = BaseColourSource::None;
        batch_element[i] = element;
        if (element != nullptr) {
            ++out.batches_linked;
            Candidate pick;
            source = pick_base(
                *element, sources.materials->resource(static_cast<Symbol64>(batch.material)), pick);
            base = pick.asset;
            base_key = pick.key;
        } else {
            ++out.batches_unlinked;
            if (entry.present && entry.base_colour != 0) {
                base = entry.base_colour;
                base_key = entry.via_layer0 ? keys().layer0_base : keys().shading_base;
                source = BaseColourSource::MaterialOnly;
            }
        }

        // The law is read before the base-colour exits below: an unlit emissive surface binds no
        // base colour at all. Its map resolves by the same InitShaderInputs rule as the base colour.
        if (const codecs::MaterialResource* material =
                sources.materials->resource(static_cast<Symbol64>(batch.material))) {
            const codecs::MaterialLawParams law = codecs::material_law_params(*material);
            out.batch_law[i] = law;
            out.batch_layers[i] = codecs::material_layer_laws(*material);
            out.batch_pass[i] = {material->material_type, material->blend_mode,
                                 codecs::material_blend_params(*material), codecs::material_specular_params(*material)};
            out.batch_pass[i].has_material = true;
            out.batch_pass[i].two_sided = (material->flags & 1u) != 0u;
            if (element != nullptr && !element_takes_live_lights(*element)) {
                out.batch_pass[i].no_live_lights = true;
                ++out.batches_no_live_lights;
            }
            if (codecs::material_type_is_transparent(material->material_type)) ++out.batches_transparent;
            // The InitShaderInputs rule: the element's default, overridden by the material's binding
            // when the input is not an engine resource. Without an element, the material's binding.
            const auto resolve_input = [&](const ShaderInput& input, bool array_site = false) -> u32 {
                u64 asset = input.textureassetid;
                if (input.engineresource == 0) {
                    if (const u64* hit = material->find_texture(input.inputname)) asset = *hit;
                }
                return asset == 0 || asset == ~u64{0} ? MaterialScene::kNoTexture : loader.load(asset, array_site);
            };
            const auto resolve_map = [&](u64 input_key) -> u32 {
                u64 asset = 0;
                if (element != nullptr) {
                    for (const ShaderInput& input : element->inputs) {
                        if (input.inputname == input_key) return resolve_input(input);
                    }
                } else if (const u64* hit = material->find_texture(input_key)) {
                    asset = *hit;
                }
                return asset == 0 || asset == ~u64{0} ? MaterialScene::kNoTexture : load(asset);
            };
            BatchPass& pass = out.batch_pass[i];
            if (batch.environment && material->class_symbol == ~u64{0}) {
                if (const BackdropShader* shader = backdrop_shader(batch.shaderset)) {
                    pass.backdrop = shader;
                    pass.backdrop_offset = read_float_property(
                        *material, shader->offset_is_flipbook ? backdrop_offset_keys[1] : backdrop_offset_keys[0]);
                    pass.maps[kPassMapBackdropAtlas] = resolve_map(backdrop_atlas_key);
                    if (shader->weights == 2) pass.maps[kPassMapBackdropNoise] = resolve_map(backdrop_noise_key);
                    if (pass.maps[kPassMapBackdropAtlas] != MaterialScene::kNoTexture) ++out.batches_backdrop;
                } else if (lit_backdrop_shader(batch.shaderset)) {
                    pass.lit_backdrop = true;
                    pass.maps[kPassMapLitBase] = resolve_map(lit_backdrop_keys[0]);
                    pass.maps[kPassMapLitFlow] = resolve_map(lit_backdrop_keys[1]);
                    pass.maps[kPassMapLitMask] = resolve_map(lit_backdrop_keys[2]);
                    if (pass.maps[kPassMapLitBase] != MaterialScene::kNoTexture && pass.maps[kPassMapLitFlow] != MaterialScene::kNoTexture
                        && pass.maps[kPassMapLitMask] != MaterialScene::kNoTexture)
                        ++out.batches_lit_backdrop;
                } else if (const BackdropProgram* program = backdrop_program(batch.shaderset); program != nullptr && program->drawn && programs_switch() != ProgramsSwitch::AllOff) {
                    pass.program = program;
                    pass.program_params.assign(program_param_dwords(*program), 0.f);
                    for (u32 k = 0; k < program->param_count; ++k) {
                        const BackdropProgramParam& param = program->params[k];
                        const codecs::MatPropHandle* handle = material->find_property(static_cast<u64>(rad_hash(param.property)));
                        const std::vector<float> raw = handle != nullptr ? material->property_floats(*handle) : std::vector<float>{};
                        pass.program_params[param.dword] = param.component < raw.size() ? raw[param.component] : 0.f;
                    }
                    bool loaded = element != nullptr;
                    for (u32 k = 0; k < program->slot_count; ++k) {
                        // The PS's descriptor-table slot is its SGShaderInputs declaration order (ShaderInput::slot).
                        u32 map = MaterialScene::kNoTexture;
                        if (element != nullptr) {
                            for (const ShaderInput& input : element->inputs) {
                                if (input.stage == 4 && input.slot == program->slots[k]) {
                                    map = resolve_input(input);
                                    break;
                                }
                            }
                        }
                        pass.maps[kPassMapProgram0 + k] = map;
                        loaded = loaded && map != MaterialScene::kNoTexture;
                    }
                    if (loaded) ++out.batches_program;
                }
            }
            u64 key_set = batch.shaderset;
            u32 key_element = batch.shaderset_index;
            const bool keyed = batch.model_asset != 0
                                   ? sources.link != nullptr && model_batch_key(*sources.link, batch, table_model, key_set, key_element)
                                   : batch.shaderset != 0;
            if (keyed && element != nullptr) {
                pass.key_set = key_set;
                pass.key_element = key_element;
                if (codecs::row_gi_slices(key_set, key_element) == 0) {
                    pass.no_baked_gi = true;
                    ++out.batches_no_baked_gi;
                }
            }
            const ShaderProgram* shader_prog = programs_switch() == ProgramsSwitch::On && keyed && element != nullptr && pass.backdrop == nullptr && !pass.lit_backdrop && pass.program == nullptr
                                                   ? shader_program(key_set, key_element)
                                                   : nullptr;
            if (shader_prog != nullptr && program_unported(*shader_prog)) shader_prog = nullptr;
            if (shader_prog != nullptr) {
                bool loaded = true;
                for (u32 k = 0; k < shader_prog->slot_count; ++k) {
                    u32 map = MaterialScene::kNoTexture;
                    for (const ShaderInput& input : element->inputs) {
                        if (input.stage == 4 && input.slot == shader_prog->slots[k]) {
                            map = resolve_input(input, ((shader_prog->array_slots >> k) & 1u) != 0);
                            break;
                        }
                    }
                    pass.maps[kPassMapProgram0 + k] = map;
                    loaded = loaded && map != MaterialScene::kNoTexture;
                }
                if (loaded) {
                    pass.shader_program = shader_prog;
                    pass.program_params.assign(program_param_dwords(*shader_prog), 0.f);
                    for (u32 k = 0; k < shader_prog->param_count; ++k) {
                        const BackdropProgramParam& param = shader_prog->params[k];
                        const codecs::MatPropHandle* handle = material->find_property(static_cast<u64>(rad_hash(param.property)));
                        const std::vector<float> raw = handle != nullptr ? material->property_floats(*handle) : std::vector<float>{};
                        pass.program_params[param.dword] = param.component < raw.size() ? raw[param.component] : 0.f;
                    }
                    ++out.batches_shader_program;
                } else {
                    for (u32 k = 0; k < shader_prog->slot_count; ++k) pass.maps[kPassMapProgram0 + k] = kNoPassMap;
                    ++out.batches_shader_program_unbound;
                }
            }
            if (pass.shader_program == nullptr) pass.layer0_uv = codecs::material_layer_uv(*material, 0);
            if (const StockTransmittance* stock = keyed && element != nullptr && pass.shader_program == nullptr && pass.backdrop == nullptr
                                                      && !pass.lit_backdrop && pass.program == nullptr
                                                      ? stock_transmittance(key_set, key_element)
                                                      : nullptr) {
                const auto map_at = [&](u32 slot) {
                    for (const ShaderInput& input : element->inputs)
                        if (input.stage == 4 && input.slot == slot) return resolve_input(input);
                    return MaterialScene::kNoTexture;
                };
                const u32 map = map_at(stock->map_slot), normal = map_at(stock->normal_slot);
                if (map != MaterialScene::kNoTexture && normal != MaterialScene::kNoTexture) {
                    pass.maps[kPassMapProgram0] = map;
                    pass.maps[kPassMapProgram0 + 1] = normal;
                    pass.stock_transmittance = stock;
                    ++out.batches_stock_transmittance;
                }
            }
            if (const FxShader* shader = fx_shader(batch.shaderset, batch.shaderset_index); shader != nullptr && pass.shader_program == nullptr) {
                const auto prop = [&](const std::string& name, std::size_t k = 0) {
                    const codecs::MatPropHandle* handle = material->find_property(static_cast<u64>(rad_hash(name.c_str())));
                    if (handle == nullptr) return 0.f;
                    const std::vector<float> raw = material->property_floats(*handle);
                    return k < raw.size() ? raw[k] : 0.f;
                };
                const auto uv = [&](const std::string& t) {
                    return std::array<f32, 4>{prop(t + ".uscale"), prop(t + ".vscale"), prop(t + ".uoffset"), prop(t + ".voffset")};
                };
                const std::string layer = shader->flow ? "layer1" : "layer0";
                FxParams& f = pass.fx_params;
                const f32 scale = prop(layer + ".emissive.intensity") * prop("emissivescale");
                for (std::size_t k = 0; k < 3; ++k) f.radiance[k] = prop(layer + ".emissive.tint", k) * scale;
                f.opacity = prop("opacityscale");
                f.uv = uv(layer + ".emissive.uvtransform");
                f.scroll_speed = prop(layer + ".emissive.uvtransform.scrollspeed");
                pass.maps[kPassMapFxEmissive] = resolve_map(static_cast<u64>(rad_hash((layer + "_emissive_map").c_str())));
                if (shader->flow) {
                    f.base_uv = uv("layer0.basecolor.uvtransform");
                    f.base_scroll_speed = prop("layer0.basecolor.uvtransform.scrollspeed");
                    f.flow_uv = uv("layer1.flowmap.uvtransform");
                    f.flow_scroll_speed = prop("layer1.flowmap.uvtransform.scrollspeed");
                    f.flow_speed = prop("layer1.flowmap.progressionspeed");
                    f.flow_offset = prop("layer1.flowmap.offset");
                    f.flow_scale = prop("layer1.flowmap.progressionscale");
                    f.weight_scale = prop("layer1.layerblend.blendweightscale");
                    f.weight_offset = prop("layer1.layerblend.blendweightoffset");
                    f.blend_fade = prop("layer1.layerblend.blendfade");
                    f.emissive_factor = prop("layer1.layerblend.emissiveblendfactor");
                    f.opacity_factor = prop("layer1.layerblend.opacityblendfactor");
                    pass.maps[kPassMapFlow1] = resolve_map(glow_keys[0][2]);
                    pass.maps[kPassMapFxBase] = resolve_map(static_cast<u64>(rad_hash("layer0_basecolor_map")));
                }
                if (pass.maps[kPassMapFxEmissive] != MaterialScene::kNoTexture) {
                    pass.fx = shader;
                    ++out.batches_fx;
                }
            }
            const codecs::MaterialRimParams rim = codecs::material_rim_params(*material, 0);
            if (rim.enabled) {
                pass.maps[kPassMapRim0] = resolve_map(rim_key);
                if (pass.maps[kPassMapRim0] != MaterialScene::kNoTexture) {
                    pass.rim = rim;
                    ++out.batches_rim;
                }
            }
            const codecs::MaterialLayerBlendParams blend1 = codecs::material_layer_blend_params(*material, 1);
            const codecs::MaterialLayerBlendParams blend2 = codecs::material_layer_blend_params(*material, 2);
            if (blend1.present) {
                pass.layer1_blend = blend1;
                pass.maps[kPassMapBlendMask1] = resolve_map(blend_mask1_key);
            }
            if (blend2.present) {
                pass.layer2_blend = blend2;
                pass.maps[kPassMapBlendMask2] = resolve_map(blend_mask2_key);
            }
            const codecs::MaterialRimParams rim1 = codecs::material_rim_params(*material, 1);
            if (rim1.enabled && pass.maps[kPassMapBlendMask1] != MaterialScene::kNoTexture) {
                pass.maps[kPassMapRim1] = resolve_map(rim1_key);
                if (pass.maps[kPassMapRim1] != MaterialScene::kNoTexture) {
                    pass.rim1 = rim1;
                    ++out.batches_rim1;
                }
            }
            if (source == BaseColourSource::None && element != nullptr) {
                bool any_map = false;
                for (u32 g = 0; g < 2; ++g) {
                    pass.glow[g] = codecs::material_rim_layer_params(*material, g + 1);
                    if (!pass.glow[g].rim.enabled) continue;
                    pass.glow_only = true;
                    pass.maps[glow_slots[g][0]] = resolve_map(glow_keys[g][0]);
                    if (pass.glow[g].map2) pass.maps[glow_slots[g][1]] = resolve_map(glow_keys[g][1]);
                    if (pass.glow[g].flow_scale != 0.f) pass.maps[glow_slots[g][2]] = resolve_map(glow_keys[g][2]);
                    any_map = any_map || pass.maps[glow_slots[g][0]] != MaterialScene::kNoTexture;
                }
                if (any_map) ++out.batches_glow;
            }
            if (pass.rim.enabled || pass.rim1.enabled) {
                pass.maps[kPassMapNormal0] = resolve_map(normal0_key);
                pass.normal_intensity = codecs::material_normal_intensity(*material, 0);
            }
            if (pass.specular.has_specular) pass.maps[kPassMapSpecular0] = resolve_map(specular0_key);
            if ((law.flags & codecs::kLawHasEmissive) != 0u) {
                ++out.batches_emissive;
                if ((law.flags & codecs::kLawVertexColour) != 0u) ++out.batches_emissive_vertex_colour;
                const u32 emissive_slot = resolve_map(emissive_key);
                out.batch_emissive_texture[i] = emissive_slot;
                if ((law.flags & codecs::kLawLayered) != 0u) {
                    const auto prop = [&](const std::string& name) {
                        const codecs::MatPropHandle* handle = material->find_property(static_cast<u64>(rad_hash(name.c_str())));
                        if (handle == nullptr) return 0.f;
                        const std::vector<float> raw = material->property_floats(*handle);
                        return raw.empty() ? 0.f : raw[0];
                    };
                    const auto transform = [&](const std::string& t, std::array<f32, 4>& uv, f32& scroll) {
                        if (prop(t + ".enabled") == 0.f) return;
                        uv = {prop(t + ".uscale"), prop(t + ".vscale"), prop(t + ".uoffset"), prop(t + ".voffset")};
                        scroll = prop(t + ".scrollspeed");
                    };
                    BatchPass::EmissiveLayerUv& l0 = pass.layer0_emissive;
                    transform("layer0.uvtransform", l0.uv, l0.scroll_speed);
                    if (prop("layer0.flowmap.enabled") != 0.f && prop("layer0.flowmap.enableprogression") == 0.f) {
                        pass.maps[kPassMapFlow0] = resolve_map(static_cast<u64>(rad_hash("layer0_flowmap_map")));
                        l0.flow_offset = prop("layer0.flowmap.offset");
                        transform("layer0.flowmap.uvtransform", l0.flow_uv, l0.flow_scroll_speed);
                    }
                    for (u32 k = 0; k < 3; ++k) {
                        const std::string layer = "layer" + std::to_string(k + 1);
                        BatchPass::EmissiveLayerUv& l = pass.emissive_layers[k];
                        pass.maps[kPassMapLayer1Emissive + k] = resolve_map(static_cast<u64>(rad_hash((layer + "_emissive_map").c_str())));
                        transform(layer + ".emissive.uvtransform", l.uv, l.scroll_speed);
                        // Only layers 1 and 2 have a flowmap input; with progression on it is the glow law's lerp instead.
                        if (k == 2 || prop(layer + ".flowmap.enabled") == 0.f || prop(layer + ".flowmap.enableprogression") != 0.f) continue;
                        const PassMap flow_slot = k == 0 ? kPassMapFlow1 : kPassMapFlow2;
                        if (pass.maps[flow_slot] == MaterialScene::kNoTexture) pass.maps[flow_slot] = resolve_map(glow_keys[k][2]);
                        l.flow_offset = prop(layer + ".flowmap.offset");
                        transform(layer + ".flowmap.uvtransform", l.flow_uv, l.flow_scroll_speed);
                    }
                    // The mask slots carry layer 0's height for the layers that blend by it. No stock lit layer 3 reads either.
                    for (u32 k = 0; k < 2; ++k) {
                        codecs::MaterialLayerBlendParams& blend = k == 0 ? pass.layer1_blend : pass.layer2_blend;
                        if ((out.batch_layers[i][k].flags & codecs::kLayerBaseHeight) == 0u || !codecs::material_base_height(*material, blend)) continue;
                        pass.maps[k == 0 ? kPassMapBlendMask1 : kPassMapBlendMask2] =
                            resolve_map(static_cast<u64>(rad_hash("layer0_height_occlusion_map")));
                    }
                }
                if (emissive_slot == MaterialScene::kNoTexture) ++out.batches_emissive_unmapped;
                else ++out.batches_emissive_mapped;
            }
        }

        if (source == BaseColourSource::None || base == 0) {
            if (element != nullptr && entry.present && entry.base_colour != 0) {
                ++out.batches_element_declares_none;
                out.triangles_element_declares_none += triangles;
            }
            out.triangles_flat += triangles;
            ++out.batches_flat;
            continue;
        }
        switch (source) {
            case BaseColourSource::ShaderSetNamed: ++out.batches_base_named; break;
            case BaseColourSource::ShaderSetSrgbRole: ++out.batches_base_srgb_role; break;
            case BaseColourSource::MaterialOnly: ++out.batches_base_material_only; break;
            case BaseColourSource::None: break;
        }
        // The material-only path never walked an element, so its key may not be in the census yet.
        InputNameCensus& key_row = census[base_key];
        key_row.key = base_key;
        key_row.role = codecs::classify_shader_input_name(base_key).role;
        ++key_row.batches_base;
        if (key_row.role == InputRole::Unrecovered) ++out.batches_base_unrecovered_name;
        out.batch_source[i] = source;

        const u32 slot = load(base);
        if (slot == MaterialScene::kNoTexture) {
            out.batch_mode[i] = ShadeMode::Missing;
            out.triangles_missing += triangles;
            ++out.batches_missing;
            continue;
        }
        out.batch_texture[i] = slot;
        out.batch_mode[i] = ShadeMode::Textured;
        out.triangles_textured += triangles;
        ++out.batches_textured;
    }

    // A texture can reach a batch through its material's bindings or, by the InitShaderInputs rule, as its
    // shaderset element's default for an input the material does not override.
    for (u32 b = 0; b < mesh.batches.size() && sources.materials != nullptr; ++b) {
        if (mesh.batches[b].material == 0) continue;
        const codecs::MaterialResource* material = sources.materials->resource(static_cast<Symbol64>(mesh.batches[b].material));
        const ShaderSetElement*         element = batch_element[b];
        if (material == nullptr && element == nullptr) continue;
        const MaterialScene::CanvasSlots slots = out.canvas_slots(b);
        const auto note_if_unsampled = [&](u64 texture) {
            if (texture == 0 || texture == ~u64{0}) return;
            if (std::none_of(slots.begin(), slots.end(), [&](u32 t) { return t < out.textures.size() && out.textures[t].asset == texture; }))
                out.unsampled_textures.emplace_back(texture, b);
        };
        if (material != nullptr)
            for (const auto& [input, texture] : material->texture_bindings) note_if_unsampled(texture);
        if (element != nullptr)
            for (const ShaderInput& input : element->inputs) {
                const u64* hit = material != nullptr && input.engineresource == 0 ? material->find_texture(input.inputname) : nullptr;
                note_if_unsampled(hit != nullptr ? *hit : input.textureassetid);
            }
    }
    std::sort(out.unsampled_textures.begin(), out.unsampled_textures.end());
    out.unsampled_textures.erase(std::unique(out.unsampled_textures.begin(), out.unsampled_textures.end()), out.unsampled_textures.end());

    // ★ The key is compared as UNSIGNED in both orderings below. These are rad_hash ids and about
    //   half of them sort negative as int64; ordering them signed here would be harmless but wrong
    //   for the same reason it is fatal in a binary search, and this project has paid for that
    //   reason twice.
    out.input_name_census.reserve(census.size());
    for (const auto& row : census) out.input_name_census.push_back(row.second);
    std::sort(out.input_name_census.begin(), out.input_name_census.end(),
              [](const InputNameCensus& a, const InputNameCensus& b) {
                  return a.inputs_bound != b.inputs_bound ? a.inputs_bound > b.inputs_bound
                                                          : a.key < b.key;
              });
    for (const InputNameCensus& row : out.input_name_census) {
        if (row.batches_base > 0) out.base_colour_keys.emplace_back(row.key, row.batches_base);
    }
    // Descending by batches, then by the key itself so a scene built twice publishes one order.
    std::sort(out.base_colour_keys.begin(), out.base_colour_keys.end(),
              [](const std::pair<u64, u32>& a, const std::pair<u64, u32>& b) {
                  return a.second != b.second ? a.second > b.second : a.first < b.first;
              });

    // ★★ THE UNRECOVERED NAME, MADE LOUD AT THE POINT IT DECIDES A PIXEL. A name this project
    //    cannot spell is not an error and is not rare -- 25 of the corpus's 55 bound input names
    //    are in that state -- but a batch that takes its base colour from one took it from the
    //    TEXTURE'S FORMAT, and an `_SRGB` format cannot tell an albedo from an emissive or a detail
    //    map. That is the defect this renderer has already shipped once. So the hashes are named
    //    with their batch counts rather than folded into a coverage percentage.
    if (out.batches_base_unrecovered_name > 0) {
        std::string keys;
        u32         named = 0;
        for (const InputNameCensus& row : out.input_name_census) {
            if (row.role != InputRole::Unrecovered || row.batches_base == 0) continue;
            if (named++ != 0) keys += ", ";
            keys += hex_asset(row.key) + " on " + std::to_string(row.batches_base) + " batches";
        }
        out.diagnostics.push_back(
            {Severity::Info, "RND.MAT.NAME.UNRECOVERED",
             std::to_string(out.batches_base_unrecovered_name)
                 + " batches take their base colour from a shader input whose name has no recovered "
                   "preimage, so the ROLE came from the texture's sRGB format and not from a name: "
                 + keys
                 + ". An sRGB format means colour map, not albedo -- an emissive or detail map "
                   "would be drawn as the surface here. Recovering one of these names, or refusing "
                   "it, is a decision somebody has to make; it is not made silently.",
             "material-scene", std::nullopt});
    }
    if (out.inputs_layer_above_vocabulary > 0) {
        out.diagnostics.push_back(
            {Severity::Info, "RND.MAT.NAME.LAYER",
             std::to_string(out.inputs_layer_above_vocabulary)
                 + " bound inputs declare a layer index above layer"
                 + std::to_string(codecs::kShaderInputMaxLayer)
                 + ", which is past the last index this renderer's input vocabulary constructs. "
                   "Their names cannot be classified by construction and they fall to the format "
                   "test; raise the generated span rather than leaving them to it.",
             "material-scene", std::nullopt});
    }

    // ★ THE SILENT-EMPTY TRIPWIRE, at the point the failure would occur. A level whose materials
    //   name base-colour textures and which ends up with none loaded is a defect, not an untextured
    //   level -- and it would look exactly like an unlit surface, which is the failure this preview
    //   exists to avoid.
    if (out.textures_requested > 0 && out.textures_loaded == 0) {
        out.diagnostics.push_back(
            {Severity::Blocking, "RND.TEX.EMPTY",
             "this level's materials name " + std::to_string(out.textures_requested)
                 + " base-colour textures and not one of them loaded. Every one of those surfaces "
                   "would draw untextured, which is indistinguishable from a level whose materials "
                   "bind nothing.",
             "material-scene", std::nullopt});
    }
    if (out.textures_loaded > 0 && out.texel_bytes == 0) {
        out.diagnostics.push_back({Severity::Blocking, "RND.TEX.NOTEXELS",
                                   "textures loaded but carry no texel bytes; every sample would "
                                   "read whatever the GPU resource was created with.",
                                   "material-scene", std::nullopt});
    }

    out.build_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return out;
}

std::vector<u32> load_textures(std::span<const u64> assets, const MaterialSources& sources, MaterialScene& out,
                               bool array_sites) {
    TextureLoader    loader{sources, out};
    std::vector<u32> slots;
    slots.reserve(assets.size());
    for (const u64 asset : assets) slots.push_back(loader.load(asset, array_sites));
    return slots;
}

std::vector<u32> texture_swap_slots(std::span<const TextureUpload> held, std::span<const TextureUpload> incoming) {
    std::vector<u32> slots(incoming.size(), MaterialScene::kNoTexture);
    if (incoming.empty()) return slots;
    std::unordered_map<u64, u32> by_asset;
    by_asset.reserve(held.size());
    for (u32 t = 0; t < held.size(); ++t)
        if (held[t].asset != 0) by_asset.emplace(held[t].asset, t);
    for (std::size_t k = 0; k < incoming.size(); ++k) {
        const TextureUpload& next = incoming[k];
        const auto found = by_asset.find(next.asset);
        if (next.asset == 0 || next.streamed || found == by_asset.end()) continue;
        const TextureUpload& now = held[found->second];
        if (now.streamed || now.slices != next.slices) continue;
        const bool same = now.dxgi_format == next.dxgi_format && now.full_width == next.full_width && now.full_height == next.full_height
                          && now.total_mips == next.total_mips;
        if (!same) slots[k] = found->second;
    }
    return slots;
}

ProgramParamRange append_program_params(const std::vector<f32>& params, std::vector<f32>& pool) {
    const std::size_t count = param_cap_mutant() ? std::min<std::size_t>(params.size(), 256) : params.size();
    const ProgramParamRange range{static_cast<u32>(pool.size()), static_cast<u32>(count)};
    pool.insert(pool.end(), params.begin(), params.begin() + static_cast<std::ptrdiff_t>(count));
    return range;
}

f32 read_program_param(const std::vector<f32>& pool, ProgramParamRange range, u32 byte_offset) {
    const u32 dword = byte_offset / 4u;
    return dword < range.count ? pool[range.first + dword] : 0.f;
}

bool element_takes_live_lights(const ShaderSetElement& element) noexcept {
    static const u64 clustered_lights = static_cast<u64>(rad_hash("k_clustered_lights"));
    return std::any_of(element.inputs.begin(), element.inputs.end(),
                       [](const ShaderInput& input) { return input.stage == 4 && input.inputname == clustered_lights; });
}

std::vector<u32> placements_without_live_lights(const MeshScene& mesh, const MaterialScene& materials, Vec3 centre,
                                                f32 radius) {
    std::vector<u32> out;
    if (materials.batch_pass.size() != mesh.batches.size()) return out;
    for (std::size_t b = 0; b < mesh.batches.size(); ++b) {
        if (!materials.batch_pass[b].no_live_lights) continue;
        const MeshBatch& batch = mesh.batches[b];
        const Aabb& box = batch.row_bounds;
        const f32 c[3] = {(box.lo.x + box.hi.x) * 0.5f, (box.lo.y + box.hi.y) * 0.5f, (box.lo.z + box.hi.z) * 0.5f};
        const f32 e[3] = {(box.hi.x - box.lo.x) * 0.5f, (box.hi.y - box.lo.y) * 0.5f, (box.hi.z - box.lo.z) * 0.5f};
        const f32 p[3] = {centre.x, centre.y, centre.z};
        const std::size_t end = std::min<std::size_t>(mesh.instances.size(), std::size_t{batch.first_instance} + batch.instance_count);
        for (std::size_t k = batch.first_instance; k < end; ++k) {
            const f32* w = mesh.instances[k].world;
            // The world box of the model-space box under the row-major 3x4 transform, then its distance to the centre.
            f32 d2 = 0.f;
            for (int r = 0; r < 3; ++r) {
                const f32 mid = w[r * 4] * c[0] + w[r * 4 + 1] * c[1] + w[r * 4 + 2] * c[2] + w[r * 4 + 3];
                const f32 half = std::fabs(w[r * 4]) * e[0] + std::fabs(w[r * 4 + 1]) * e[1] + std::fabs(w[r * 4 + 2]) * e[2];
                const f32 gap = std::fabs(p[r] - mid) - half;
                if (gap > 0.f) d2 += gap * gap;
            }
            if (d2 <= radius * radius) out.push_back(mesh.instances[k].pad);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace echo::render
