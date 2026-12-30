// encode_lighting (BAKE design 4.3.5, BK5c): the fitted lightmap bytes -> the files an export ships.
// GI BC6H_UF16, AO0/AO1 BC5, DirOcc/PunOcc BC4, each a 1024^2 texture array of one mip under a
// map-scoped id, and the CGLightMap whose lit page (the level's own, BakeInputs::stock) names them. The volume
// half (P2) is encode_volumes' (volume_artifacts.cpp).

#include <echo/bakes/bake.hpp>
#include <echo/bakes/lightmap_merge.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::bakes {
namespace {

constexpr u32 kSetSize = 1024;
constexpr u64 kSetTexels = u64{kSetSize} * kSetSize;
constexpr u32 kElementSize = 4;   // 635/635 stock light maps
constexpr u32 kDxgiBc4Unorm = 80, kDxgiBc5Unorm = 83, kDxgiBc6hUf16 = 95;

ResourceTypeHash type_named(std::string_view name) { return static_cast<ResourceTypeHash>(rad_hash(name)); }

std::string hex(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

Diagnostic refused(std::string what) {
    return {Severity::Blocking, "BAKE.FAILED", "The lighting could not be encoded: " + what + ".", "lighting", {}};
}

struct Encoded { std::vector<u8> blocks; u32 slices{}; };

// One array texture: its resource and GPU files, under `name`.
Status add_texture(LightingArtifacts& out, ArtifactRole role, Symbol64 name, u32 format, const Encoded& e) {
    Result<codecs::TextureResource> built = codecs::texture_array_resource(format, kSetSize, kSetSize, e.slices, 1, e.blocks);
    if (!built.has_value()) return Status(std::vector<Diagnostic>(built.diagnostics().begin(), built.diagnostics().end()));
    ArtifactFile resource{role, type_named("cgtextureresourceWin10"), name, "cgtextureresourceWin10", {}};
    ArtifactFile gpu{role, type_named("cgtextureresourceWin10gpu"), name, "cgtextureresourceWin10gpu", {}};
    std::string error;
    if (!codecs::author_texture(built.value(), resource.bytes, gpu.bytes, error)) return Status({refused(error)});
    out.load_list_add.push_back({resource.type, name});
    out.files.push_back(std::move(resource));
    out.files.push_back(std::move(gpu));
    return {};
}

template <class Encode>
Status encode_slices(std::span<const u64> slice_starts, u64 slice_elems, const auto& source, Encode&& encode, Encoded& out) {
    out.slices = static_cast<u32>(slice_starts.size());
    std::vector<u8> blocks;
    for (const u64 start : slice_starts) {
        Status done = encode(std::span(source).subspan(start * slice_elems, slice_elems), blocks);
        if (!done.ok()) return done;
        out.blocks.insert(out.blocks.end(), blocks.begin(), blocks.end());
    }
    return {};
}

// A draw reads its model's page at its own shader's k, so each lit prop's GI-reading materials must
// match the k of the set its chart is in.
std::optional<std::string> wrong_slices_for_set(const BakeInputs& in, const ChartPlan& plan, std::span<const u8> set_slices) {
    for (u32 i = 0; i < in.instances.size() && i < plan.instances.size(); ++i) {
        const BakeInstance& inst = in.instances[i];
        const i16 set = plan.instances[i].set;
        if ((inst.flags & kReceiver) == 0 || set < 0 || static_cast<u32>(set) >= set_slices.size()) continue;
        const u8 written = set_slices[static_cast<u32>(set)];
        for (u32 r = inst.first_ref; r < inst.first_ref + inst.ref_count && r < in.refs.size(); ++r) {
            if (in.refs[r].mesh >= in.meshes.size()) continue;
            for (const MaterialRange& range : in.meshes[in.refs[r].mesh].ranges) {
                const u8 k = range.material < in.materials.size() ? in.materials[range.material].gi_slices : 0;
                if (k != 0 && k != written) {
                    return "the level's shaders read the GI lightmap as " + std::to_string(k) + " slices per set on model " +
                           hex(inst.model) + ", but the bake wrote its set " + std::to_string(set) + " as " + std::to_string(written);
                }
            }
        }
    }
    return std::nullopt;
}

// bake_bind_project_select_drops_gpu plants ECHO_BAKE_MUTANT=kept-page-drops-gpu: a page kept from the base
// ships its texture resources without their GPU payloads, as before BAKESEL.
bool kept_page_drops_gpu_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || !value) return false;
        const bool on = std::string_view(value) == "kept-page-drops-gpu";
        std::free(value);
        return on;
    }();
    return planted;
}

}  // namespace

std::optional<std::string> missing_page_texture(const LightingArtifacts& lighting) {
    const ArtifactFile* table = nullptr;
    for (const ArtifactFile& f : lighting.files)
        if (f.role == ArtifactRole::LightMapResource) table = &f;
    if (table == nullptr) return std::nullopt;
    Result<codecs::LightMapResource> map = codecs::read_light_map_resource(table->bytes);
    if (!map.has_value()) return "its CGLightMapResource does not decode";
    const auto holds = [&](u64 name, std::string_view type_name) {
        return std::ranges::any_of(lighting.files, [&](const ArtifactFile& f) {
            return static_cast<u64>(f.name) == name && f.type_name == type_name;
        });
    };
    const auto listed = [&](u64 name) {
        return std::ranges::any_of(lighting.load_list_add, [&](const ResourceRef& r) { return static_cast<u64>(r.name) == name; });
    };
    static constexpr const char* kSlotNames[codecs::kLightMapPageSlots] = {"GI", "ao0", "ao1", "dirocc", "punocc"};
    for (std::size_t p = 0; p < map.value().pages.size(); ++p) {
        for (u32 i = 0; i < codecs::kLightMapPageSlots; ++i) {
            const u64 name = map.value().pages[p][i];
            if (name == codecs::kLightMapNoTexture || name == 0) continue;
            const std::string which = "the " + std::string(kSlotNames[i]) + " texture " + hex(name) + " of lightmap page " + std::to_string(p);
            if (!holds(name, "cgtextureresourceWin10")) return which + " has no texture resource in the bake";
            if (!holds(name, "cgtextureresourceWin10gpu")) return which + " has no GPU payload in the bake";
            if (!listed(name)) return which + " is not on the bake's load list";
        }
    }
    return std::nullopt;
}

Result<LightingArtifacts> encode_lighting(const RawLighting& raw, const RawVolumes& volumes, const BakeInputs& in,
                                          const ChartPlan& plan, codecs::BcEncoder& encoder, const LightingArtifacts* base) {
    using R = Result<LightingArtifacts>;
    const u32 sets = raw.set_count;
    const u32 stride = raw.slices_per_set;
    if (sets == 0 || sets != plan.set_count) return R(std::vector<Diagnostic>{refused("the bake and the chart plan disagree on the set count")});
    std::vector<u8> set_slices(sets, static_cast<u8>(stride));
    if (!raw.set_slices.empty()) {
        if (raw.set_slices.size() != sets) return R(std::vector<Diagnostic>{refused("the bake lists a GI slice count for the wrong number of sets")});
        set_slices = raw.set_slices;
    }
    const u8 level_k = gi_slices_of(level_gi_encoding(in));
    for (u32 set = 0; set < sets; ++set) {
        const u8 planned = set < plan.set_slices.size() ? plan.set_slices[set] : level_k;
        if ((set_slices[set] != 4 && set_slices[set] != 5) || set_slices[set] > stride || set_slices[set] != planned)
            return R(std::vector<Diagnostic>{refused("the GI slice count of set " + std::to_string(set) + " does not match the chart plan")});
    }
    if (const std::optional<std::string> wrong = wrong_slices_for_set(in, plan, set_slices))
        return R(std::vector<Diagnostic>{refused(*wrong)});
    if (raw.gi.size() != u64{sets} * stride * kSetTexels * 4 || raw.ao0.size() != sets * kSetTexels * 2
        || raw.ao1.size() != sets * kSetTexels * 2 || raw.dir_occ.size() != sets * kSetTexels
        || raw.pun_occ.size() != sets * kSetTexels)
        return R(std::vector<Diagnostic>{refused("the baked buffers have the wrong size")});

    LightingArtifacts out;
    out.key = raw.key;
    out.quality = in.quality;
    out.calibration = in.assignment.status;
    out.fit_error_ev = in.assignment.fit_error_ev;
    out.baker_version = in.baker_version;
    out.baker_build = in.baker_build;
    out.charts = plan;
    out.report = raw.report;

    // The level's lit page keeps its stock index and texture names; the page for the other k follows the
    // level's pages, its textures named by that k.
    struct Page { u32 index{}; std::string suffix; std::vector<u64> gi_slices, sets; };
    const u32 level_pages = std::max(in.stock.page_count, in.stock.lit_page + 1);
    std::vector<Page> pages(1);
    pages[0].index = in.stock.lit_page;
    const std::vector<SetPage> page_of_set = set_pages(plan);
    for (u32 set = 0; set < sets; ++set) {
        if (!page_of_set[set].level_page && pages.size() == 1) pages.push_back({level_pages, "_k" + std::to_string(set_slices[set]), {}, {}});
        Page& page = pages[page_of_set[set].level_page ? 0 : 1];
        page.sets.push_back(set);
        for (u32 j = 0; j < set_slices[set]; ++j) page.gi_slices.push_back(u64{set} * stride + j);
    }

    codecs::LightMapResource map;
    map.pages.assign(level_pages + (pages.size() > 1 ? 1 : 0),
                     {codecs::kLightMapNoTexture, codecs::kLightMapNoTexture, codecs::kLightMapNoTexture,
                      codecs::kLightMapNoTexture, codecs::kLightMapNoTexture});
    map.element_size = kElementSize;
    const codecs::BcQuality quality = in.preset.bc6h;
    const auto bc5 = [&](std::span<const u8> s, std::vector<u8>& b) { return encoder.bc5(s, kSetSize, kSetSize, b); };
    const auto bc4 = [&](std::span<const u8> s, std::vector<u8>& b) { return encoder.bc4(s, kSetSize, kSetSize, b); };
    const std::vector<SetPage> base_page_of_set = base ? set_pages(base->charts) : std::vector<SetPage>{};
    const auto base_slices = [&](u64 set) {
        return set < base->charts.set_slices.size() ? base->charts.set_slices[set] : base->charts.level_slices;
    };
    const auto from_base = [&](const Page& page) {
        if (base == nullptr || raw.from_base.size() != sets) return false;
        const bool level = &page == &pages.front();
        std::vector<u64> base_sets;
        for (u32 set = 0; set < base_page_of_set.size(); ++set)
            if (base_page_of_set[set].level_page == level) base_sets.push_back(set);
        if (base_sets != page.sets) return false;
        return std::ranges::all_of(page.sets, [&](u64 set) { return raw.from_base[set] != 0 && base_slices(set) == set_slices[set]; });
    };
    // A texture is two files under one name, its resource and its GPU payload; a kept page needs both.
    const auto base_file = [&](ArtifactRole role, Symbol64 name, std::string_view type_name) -> const ArtifactFile* {
        for (const ArtifactFile& f : base->files)
            if (f.role == role && f.name == name && f.type_name == type_name) return &f;
        return nullptr;
    };
    static constexpr ArtifactRole kPageRoles[codecs::kLightMapPageSlots] = {
        ArtifactRole::GiTexture, ArtifactRole::Ao0Texture, ArtifactRole::Ao1Texture, ArtifactRole::DirOccTexture,
        ArtifactRole::PunOccTexture};
    static constexpr const char* kPageLocals[codecs::kLightMapPageSlots] = {"lm_gi", "lm_ao0", "lm_ao1", "lm_dirocc", "lm_punocc"};
    for (const Page& page : pages) {
        if (page.sets.empty()) continue;
        Symbol64 names[codecs::kLightMapPageSlots]{};
        for (u32 i = 0; i < codecs::kLightMapPageSlots; ++i) {
            Result<keys::MapScopedKey> key = keys::map_scoped(in.map_name, kPageLocals[i] + page.suffix);
            if (!key.has_value()) return R(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
            names[i] = key.value().hash;
        }
        if (from_base(page)) {
            const ArtifactFile* kept[codecs::kLightMapPageSlots][2]{};
            bool whole = true;
            for (u32 i = 0; i < codecs::kLightMapPageSlots; ++i) {
                kept[i][0] = base_file(kPageRoles[i], names[i], "cgtextureresourceWin10");
                kept[i][1] = base_file(kPageRoles[i], names[i], "cgtextureresourceWin10gpu");
                whole = whole && kept[i][0] != nullptr && kept[i][1] != nullptr;
            }
            if (whole) {
                for (u32 i = 0; i < codecs::kLightMapPageSlots; ++i) {
                    out.files.push_back(*kept[i][0]);
                    if (!kept_page_drops_gpu_mutant()) out.files.push_back(*kept[i][1]);
                    out.load_list_add.push_back({kept[i][0]->type, names[i]});
                    map.pages[page.index][i] = static_cast<u64>(names[i]);
                }
                continue;
            }
        }
        Encoded gi, ao0, ao1, dir, pun;
        Status status = encode_slices(page.gi_slices, kSetTexels * 4, raw.gi, [&](std::span<const u16> s, std::vector<u8>& b) {
            return encoder.bc6h_uf16(s, kSetSize, kSetSize, quality, b);
        }, gi);
        if (status.ok()) status = encode_slices(page.sets, kSetTexels * 2, raw.ao0, bc5, ao0);
        if (status.ok()) status = encode_slices(page.sets, kSetTexels * 2, raw.ao1, bc5, ao1);
        if (status.ok()) status = encode_slices(page.sets, kSetTexels, raw.dir_occ, bc4, dir);
        if (status.ok()) status = encode_slices(page.sets, kSetTexels, raw.pun_occ, bc4, pun);
        if (!status.ok()) return R(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
        if (!raw.from_stock.empty()) {
            std::vector<u8>* encoded[codecs::kLightMapPageSlots] = {&gi.blocks, &ao0.blocks, &ao1.blocks, &dir.blocks, &pun.blocks};
            splice_stock_blocks(in.stock.page, raw.from_stock, page.sets, set_slices, encoded);
        }

        struct Slot { ArtifactRole role; const char* local; u32 format; const Encoded* data; };
        const Slot slots[codecs::kLightMapPageSlots] = {
            {ArtifactRole::GiTexture, "lm_gi", kDxgiBc6hUf16, &gi},       {ArtifactRole::Ao0Texture, "lm_ao0", kDxgiBc5Unorm, &ao0},
            {ArtifactRole::Ao1Texture, "lm_ao1", kDxgiBc5Unorm, &ao1},    {ArtifactRole::DirOccTexture, "lm_dirocc", kDxgiBc4Unorm, &dir},
            {ArtifactRole::PunOccTexture, "lm_punocc", kDxgiBc4Unorm, &pun},
        };
        for (u32 i = 0; i < codecs::kLightMapPageSlots; ++i) {
            const Symbol64 name = names[i];
            if (Status added = add_texture(out, slots[i].role, name, slots[i].format, *slots[i].data); !added.ok())
                return R(std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end()));
            map.pages[page.index][i] = static_cast<u64>(name);
        }
    }
    out.files.push_back({ArtifactRole::LightMapResource, type_named("CGLightMapResourceWin10"), kLevelOwnName,
                         "CGLightMapResourceWin10", codecs::encode_light_map_resource(map)});
    std::sort(out.files.begin(), out.files.end(), [](const ArtifactFile& a, const ArtifactFile& b) {
        return static_cast<u64>(a.type) != static_cast<u64>(b.type) ? static_cast<u64>(a.type) < static_cast<u64>(b.type)
                                                                    : static_cast<u64>(a.name) < static_cast<u64>(b.name);
    });

    // P2: with no baked volumes the level's stock volumes ship untouched (the irradiance block stays empty,
    // so placement does not splice it). encode_volumes re-sorts the files it appends to.
    if (!volumes.volumes.empty()) {
        if (Status v = encode_volumes(volumes, in, encoder, out); !v.ok())
            return R(std::vector<Diagnostic>(v.diagnostics().begin(), v.diagnostics().end()));
    }
    return out;
}

}  // namespace echo::bakes
