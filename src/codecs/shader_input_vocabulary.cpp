#include <echo/codecs/shader_input_vocabulary.hpp>

#include <string>
#include <unordered_map>

namespace echo::codecs {
namespace {

// ★★ THE SHADER-INPUT VOCABULARY, CONSTRUCTED FROM THE GRAMMAR RATHER THAN LISTED BY HAND.
//
//    WHAT THIS REPLACED AND WHY. Two hand-written arrays -- six base-colour names and fourteen
//    others -- decided every role here. They were incomplete in four separate families in exactly
//    the same shape: `layer1_blend_mask` was listed and `layer2_` was not; `layer0/1/2_emissive_map`
//    were all listed and `layer3_` was not. Seven recovered non-base names were bound on the level
//    path and in neither list. Adding those seven would have left `layer4_`, `layer5_` and the next
//    family open, because a hand-kept list of a REGULAR family drifts by construction.
//
//    ★ SO THE NAMES ARE GENERATED: family x qualifier x role token x layer index. A new role token
//      covers every layer index at once and a new layer index covers every role at once. The
//      hand-maintained thing is a dozen role words, not a cross product of eighty names.
//
//    ★★ EVERY GENERATED NAME IS STILL HASH-EXACT, AND THAT IS THE POINT. `rad_hash` of a
//       constructed string is compared against `SShaderInputData.inputname` verbatim. A name that
//       matches nothing simply never fires; a name that matches IS the recovered preimage, because
//       a chance 64-bit hit over the 52,457 constructed candidates tried against the corpus's 148
//       distinct input names has probability about 4e-13. The classification is by NAME IDENTITY,
//       never by the texture's format: an `_SRGB` format means "colour map", and emissive, opacity
//       and detail-albedo maps are all colour maps that are not the surface albedo.
//
//    WHERE THE GRAMMAR COMES FROM. our notes pins the record and its
//    `layer` field (0..3 over all 46,531 records corpus-wide). The construction sweep that derived
//    the tokens below, and its output over every one of the 3,692 shipped shadersets, are committed
//    as `tests/evidence/derive_input_vocabulary.py` and `tests/evidence/input_vocabulary.txt`:
//    118 of the 148 distinct input names are recovered this way, and 51 of the 55 that carry a
//    default texture. The remaining 4 bound names are a hash and nothing else, and this file
//    counts them (`inputs_unrecovered_name`) instead of pretending otherwise.
//
//    ★ A QUALIFIED ROLE IS NEVER THE SURFACE. `detail_` and `secondary_` are generated as a
//      separate dimension, and a qualified name is NOT a base colour whatever its role word is --
//      a detail albedo is multiplied over the surface, it is not the surface. `layer0_detail_albedo_map`
//      is the dangerous member of that class: it is bound on 29 records, an sRGB-plausible role,
//      and the arrays this replaces had no detail-albedo entry at all.
struct RoleToken {
    const char* token;
    bool        base_colour;
    bool        emissive = false;   // the surface's own glow when unqualified
};

// Each token is a role word this project can spell, with the corpus census the construction sweep
// measured for it (records / of which bound to a texture, summed over its layer indices).
constexpr RoleToken kRoleTokens[] = {
    {"basecolor_map", true},     //   770 rec /   0 bound -- declared everywhere, bound NOWHERE
    {"albedo_map", true},        //   221 /  221
    {"normal_map", false},       //   216 /  216
    {"normalmap_map", false},    //   322 /   0
    {"specular_map", false},     //   821 /  87
    {"emissive_map", false, true},  // 1,343 / 785 -- sRGB on 40 of layer0's 65 textures
    {"opacity_map", false},      //   214 /  17 -- sRGB on 4 of 4
    {"alpha_map", false},        //     7 /   7
    {"blend_mask", false},       //   436 / 436
    {"ao_map", false},           //     2 /   2, all of them under the `detail_` qualifier
    {"flow_map", false},         //     1 /   1
    {"pattern_map", false},      //     4 /   0, and only in the bare family
    // ★★ THE COMPOSITE FAMILY -- THE ENGINE'S SECOND MATERIAL VOCABULARY, AND THE ONE THE WORLD
    //    ACTUALLY USES. `layerN_composite_{diffuse,normals,specular,components}` is declared in
    //    675 elements against `layer0_albedo_map`'s 169 bound records, and it was invisible to
    //    every list this project has ever written because it spells the roles `diffuse` and
    //    `normals` (plural) with no `_map` suffix at all. The two vocabularies are mutually
    //    exclusive inside an element: no element declaring the composite set declares
    //    `layer0_albedo_map`, `layer0_basecolor_map`, `layer0_normal_map` or `layer0_blend_mask`.
    //    ★ AND THIS IS THE CASE THE FORMAT TEST STRUCTURALLY CANNOT DECIDE, measured: over the 117
    //      textures each of them binds, `composite_diffuse` is sRGB on 117 of 117 (BC1_UNORM_SRGB
    //      109, BC3_UNORM_SRGB 8) and `composite_specular` is sRGB on 117 of 117 (BC3_UNORM_SRGB).
    //      Same elements, same materials, both colour maps -- so "pick the sRGB one" was a coin
    //      flip between the surface and its specular, and it lost on 112 of mpl_combat_dyson's
    //      batches. `composite_normals` is BC5_UNORM on 117 of 117 and `composite_components`
    //      BC1_UNORM on 117 of 117, which is the cross-file agreement that pins the roles.
    {"composite_diffuse", true},      // 1,477 rec / 1,477 bound over layers 0,1,2
    {"composite_specular", false},    //   999 /   999
    {"composite_normals", false},     // 1,000 / 1,000
    {"composite_components", false},  // 1,000 / 1,000
    {"rim_map", false},          //   261 /  261 over layers 0..3, and sRGB on 7 of layer0's 8
    {"flowmap_map", false},      //    90 /   90 over layers 0..3
};

// The surface is the unqualified role; everything else layers over it.
constexpr const char* kQualifiers[] = {"", "detail_", "secondary_"};

// ★ THE CHARACTER FAMILY WRITES ITS ROLE AS ONE WORD AND TAKES NO LAYER INDEX, so it is a grammar
//   of its own rather than a special case of the one above. All four are hash-exact; none is bound
//   on the level path, and `shading_basecolormap` is listed because the same picker serves the
//   material-only control.
constexpr RoleToken kShadingRoles[] = {
    {"basecolormap", true},  {"normalmap", false},
    {"specmap", false},      {"clothmap", false},
    {"heightaomap", false},
};

// ★★ THE ENGINE-SUPPLIED FAMILY IS THE ONE PLACE A LIST IS THE RIGHT ANSWER, and it is complete
//    rather than hand-picked: these are every `k_*` name in the recovered pool
//    (`recon/shaderset_link/namepool.json`), verbatim, all 146. The family has no grammar to derive
//    -- `k_dof_bokeh` and `k_fog_ramp` are not a cross product of anything -- and the rule the list
//    approximates is the `k_` prefix, which cannot be tested against a hash.
//    ★ It is NOT redundant with the record's own `engineresource` field, which was measured for
//      exactly this: 97 `k_*` records carry `engineresource == 0` and every one of them is BOUND to
//      a texture (`k_lens_dirt_map` 96, `k_color_map` 1). A lens-dirt map is a colour map; without
//      these names the format test could take one as a surface albedo.
constexpr const char* kEngineNames[] = {
    "k_alt_fx_map", "k_ambient_lightmap_ao0", "k_ambient_lightmap_ao1", "k_ambient_lightmaps",
    "k_ambient_occlusion", "k_ambient_spec_boxes", "k_ambient_spec_cubemaps", "k_ao_volumes",
    "k_back_buffer", "k_bloom_downscale", "k_bloom_map", "k_bloom_src", "k_bloom_threshold",
    "k_bloom_upscale", "k_blur_map", "k_bone_cache_curr", "k_bone_cache_prev", "k_bone_cache_vect",
    "k_cascade_depth_map", "k_clustered_lights", "k_color_grading_dbg_map", "k_creep_map",
    "k_curve_tex", "k_cutting_decal_map", "k_cutting_instance_buffer", "k_cutting_normal_map",
    "k_cutting_scorch_map", "k_decal_buffer", "k_decal_clr_texture_atlas", "k_decal_clusters",
    "k_decal_cmp_texture_atlas", "k_decal_nml_texture_atlas", "k_default_depth",
    "k_diffuse_scatter_map", "k_dirlight_occlusion_map", "k_dirlight_shadow_volume",
    "k_dither_fade_pattern_map", "k_dof", "k_dof_blur_h", "k_dof_blur_v", "k_dof_bokeh",
    "k_dof_downscale", "k_dof_downscale_far", "k_dof_downscale_near", "k_dof_flood_fill_far",
    "k_dof_flood_fill_near", "k_dof_gather_far", "k_dof_gather_near", "k_dof_near_mask",
    "k_dof_near_mask_temp", "k_dof_src", "k_dof_temp", "k_dummy_ui_target", "k_exposure_buffer",
    "k_fg_blur_map2_8", "k_fg_blur_map_2", "k_fg_blur_map_4", "k_fg_blur_map_8",
    "k_flare_input_map", "k_flare_map", "k_flare_splat_map", "k_flare_threshold_map",
    "k_flare_tmp_map", "k_flare_tmp_result_map", "k_fog_data", "k_fog_g0_data", "k_fog_g20_data",
    "k_fog_ramp", "k_fsfx_map", "k_fsfx_texture_0", "k_fsfx_texture_1", "k_fsfx_texture_2",
    "k_fsfx_texture_3", "k_gobo_texture", "k_gui_font_map", "k_hi_res_bloom_blur", "k_highres_map",
    "k_highres_map2", "k_instancedata", "k_instancelightuvoffsets", "k_instancelightuvs",
    "k_instcustomdata", "k_instdynamicgi", "k_instlodfadeamounts", "k_instlodfadeoffsets",
    "k_instprevtransforms", "k_iris_light_map", "k_irradiance_0", "k_irradiance_1",
    "k_irradiance_2", "k_irradiance_3", "k_irradiance_diffuse", "k_jitter_texture_1d_4",
    "k_jitter_texture_1d_8", "k_lens_dirt_map", "k_level_dir_lights", "k_light_clusters",
    "k_light_shadow_volume", "k_low_res_ao", "k_low_res_opaque_depth", "k_lowres_color",
    "k_lowres_color0", "k_lowres_color1", "k_lowres_depth", "k_lowres_depth0", "k_lowres_depth1",
    "k_lowres_transparents", "k_luminance_reduction_target0", "k_luminance_reduction_target1",
    "k_luminance_reduction_target2", "k_luminance_reduction_target3", "k_main_pass_map",
    "k_motion_blur", "k_motion_blur_downscale", "k_non_msaa_depth", "k_outline_edge_target",
    "k_outline_target", "k_prev_frame_map0", "k_prev_frame_map1", "k_prev_frame_map2",
    "k_prev_frame_map3", "k_prev_frame_map4", "k_prev_frame_map5", "k_punctual_occlusion_map",
    "k_refraction_map", "k_resolve_map", "k_shadow_depth_map0", "k_shadow_map",
    "k_shadow_map_cascade", "k_skin_sh_scatter_map", "k_solid_transparent_depth",
    "k_temp_cascade_evsm_texture", "k_temp_evsm_texture", "k_temp_evsm_texture2", "k_tone_mapped",
    "k_velocity_map", "k_velocity_tile_map_16", "k_velocity_tile_map_2", "k_velocity_tile_map_32",
    "k_velocity_tile_map_4", "k_velocity_tile_map_8", "k_velocity_tiles", "k_viewport_target",
    "k_visibleindices", "k_vr_depth_target", "k_vtx_normals_map",
    // ★ NOT FROM THE POOL. `k_color_map` is bound in the corpus and no recovered name pool holds
    //   it; the construction sweep found it (`k_` + `color` + `_map`) and the probe table in
    //   `tests/preview_main.cpp` caught its absence from this list on the first run.
    "k_color_map"};

struct Vocabulary {
    // ★ A HASH MAP, WITH NO ORDER ANYWHERE IN IT. These keys are rad_hash ids and about half of
    //   them sort negative as int64; a sorted table searched with the wrong comparator is how this
    //   project lost ten of one level's twenty-five base colours. There is nothing here to sort.
    std::unordered_map<u64, ShaderInputName> by_name;
    u32 generated{};
    u32 collisions{};
};

const Vocabulary& vocabulary() {
    static const Vocabulary built = [] {
        Vocabulary v;
        std::string text;
        const auto record_name = [&v, &text](ShaderInputRole role, u16 layer, bool indexed, bool emissive = false) {
            ++v.generated;
            const ShaderInputName entry{role, layer, indexed, emissive};
            const u64             hash = static_cast<u64>(rad_hash(text));
            const auto            found = v.by_name.find(hash);
            // Two constructions of the same string are fine and expected; two DIFFERENT names on
            // one hash would silently give one of them the other's role, so that is the collision
            // this counts. `shader_input_vocabulary_collisions` publishes it and the harness
            // asserts it is zero.
            if (found == v.by_name.end()) v.by_name.emplace(hash, entry);
            else if (!(found->second == entry)) ++v.collisions;
        };

        for (const char* qualifier : kQualifiers) {
            for (const RoleToken& role : kRoleTokens) {
                const ShaderInputRole classified =
                    (qualifier[0] == '\0' && role.base_colour) ? ShaderInputRole::BaseColour
                                                               : ShaderInputRole::NotBaseColour;
                const bool emissive = qualifier[0] == '\0' && role.emissive;
                for (u32 layer = 0; layer <= kShaderInputMaxLayer; ++layer) {
                    text = "layer";
                    text += std::to_string(layer);
                    text += '_';
                    text += qualifier;
                    text += role.token;
                    record_name(classified, static_cast<u16>(layer), true, emissive);
                }
                // The same roles also appear with no family prefix at all: `emissive_map` names 285
                // records and `pattern_map` 4, neither carrying a layer index.
                text = qualifier;
                text += role.token;
                record_name(classified, 0, false, emissive);
            }
        }
        for (const RoleToken& role : kShadingRoles) {
            text = "shading_";
            text += role.token;
            record_name(role.base_colour ? ShaderInputRole::BaseColour : ShaderInputRole::NotBaseColour, 0, false);
        }
        for (const char* name : kEngineNames) {
            text = name;
            record_name(ShaderInputRole::NotBaseColour, 0, false);
        }
        return v;
    }();
    return built;
}

}  // namespace

ShaderInputName classify_shader_input_name(u64 name) noexcept {
    const Vocabulary& v = vocabulary();
    const auto        found = v.by_name.find(name);
    return found == v.by_name.end() ? ShaderInputName{} : found->second;
}

u32 shader_input_vocabulary_size() noexcept { return static_cast<u32>(vocabulary().by_name.size()); }

u32 shader_input_vocabulary_collisions() noexcept { return vocabulary().collisions; }

}  // namespace echo::codecs
