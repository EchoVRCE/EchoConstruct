#include <echo/renderer/baked_lighting.hpp>

#include <cstring>

namespace echo::render {
namespace {

u32 rd32(std::span<const u8> b, std::size_t at) noexcept {
    u32 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}
u64 rd64(std::span<const u8> b, std::size_t at) noexcept {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

constexpr std::string_view kSlotNames[kLightMapSlotCount] = {
    "k_ambient_lightmaps",
    "k_ambient_lightmap_ao0",
    "k_ambient_lightmap_ao1",
    "k_dirlight_occlusion_map",
    "k_punctual_occlusion_map",
};

constexpr std::size_t kPageBytes   = 40;
constexpr std::size_t kHeaderBytes = 12;
constexpr std::size_t kTailBytes   = 16;

}  // namespace

bool LightMapPage::empty() const noexcept {
    for (u32 i = 0; i < kLightMapSlotCount; ++i) {
        if (slot[i] != kLightMapSlotAbsent) return false;
    }
    return true;
}

std::string_view light_map_slot_input_name(LightMapSlot s) noexcept {
    return kSlotNames[static_cast<u32>(s)];
}

Symbol64 light_map_slot_input_hash(LightMapSlot s) noexcept {
    return rad_hash(light_map_slot_input_name(s));
}

bool decode_light_map_resource(std::span<const u8> bytes, LightMapData& out, std::string& error) {
    out = LightMapData{};

    if (bytes.size() < kHeaderBytes + kTailBytes) {
        error = "CGLightMapData is at least 28 bytes; this blob is " + std::to_string(bytes.size());
        return false;
    }

    const u32 bindings_count = rd32(bytes, 0);
    if (bindings_count != 0) {
        // The `meshinstancebindings` table is empty on 635/635 stock files, so its 32-byte element
        // has no test vector anywhere. Skipping 32*count on a guess shifts every page silently.
        error = "meshinstancebindings count is " + std::to_string(bindings_count) +
                "; its element layout has no test vector in the corpus and is not decoded";
        return false;
    }

    const u32 page_count = rd32(bytes, 8);
    const std::size_t expected = kHeaderBytes + kPageBytes * page_count + kTailBytes;
    if (bytes.size() != expected) {
        error = "page count " + std::to_string(page_count) + " implies " +
                std::to_string(expected) + " bytes; the file is " + std::to_string(bytes.size());
        return false;
    }

    out.pages.resize(page_count);
    for (u32 p = 0; p < page_count; ++p) {
        for (u32 s = 0; s < kLightMapSlotCount; ++s) {
            out.pages[p].slot[s] = rd64(bytes, kHeaderBytes + kPageBytes * p + 8 * s);
        }
    }

    const std::size_t tail = kHeaderBytes + kPageBytes * page_count;
    out.gpu_data_size  = rd64(bytes, tail);
    out.element_size   = rd32(bytes, tail + 8);
    out.light_uv_count = rd32(bytes, tail + 12);

    error.clear();
    return true;
}

std::vector<LightMapBinding> resolve_page_bindings(const LightMapPage& page) {
    std::vector<LightMapBinding> rows;
    rows.reserve(kLightMapSlotCount);
    for (u32 i = 0; i < kLightMapSlotCount; ++i) {
        const auto s = static_cast<LightMapSlot>(i);
        rows.push_back({s, light_map_slot_input_name(s), light_map_slot_input_hash(s),
                        page.texture(s), page.wants_engine_default(s)});
    }
    return rows;
}

bool decode_texture_shape(std::span<const u8> bytes, LightMapTextureShape& out,
                          std::string& error) {
    if (bytes.size() < kTextureShapeMinBytes) {
        error = "a texture resource header is at least 224 bytes; this blob is " +
                std::to_string(bytes.size());
        return false;
    }
    out.full_width  = rd32(bytes, 196);
    out.full_height = rd32(bytes, 200);
    out.total_mips  = rd32(bytes, 204);
    out.array_size  = rd32(bytes, 208);
    out.dxgi_format = rd32(bytes, 216);
    out.is_srgb     = rd32(bytes, 220);
    error.clear();
    return true;
}

bool gi_texture_is_linear_hdr(const LightMapTextureShape& shape) noexcept {
    return shape.dxgi_format == kDxgiBc6hUf16 && shape.total_mips == 1 && shape.is_srgb == 0;
}

u32 slices_per_lightmap_set(u32 gi_array_size, u32 ao_array_size) noexcept {
    if (ao_array_size == 0 || gi_array_size == 0) return 0;
    if (gi_array_size % ao_array_size != 0) return 0;
    return gi_array_size / ao_array_size;
}

bool BakedLighting::open(Symbol64 scene) {
    ready_ = false;
    bindings_.clear();
    diagnostics_.clear();
    slices_per_set_ = pages_total_ = pages_empty_ = default_slots_ = 0;
    gi_checked_ = gi_linear_hdr_ = 0;

    std::vector<u8> bytes;
    if (!provider_ || !provider_->fetch_light_maps(scene, bytes)) {
        diagnostics_.push_back({Severity::Info, "RENDER.BAKE.ABSENT",
                                "the scene ships no CGLightMapResource; every baked slot falls to "
                                "the engine default, which this project has not located",
                                "CGLightMapResource", std::nullopt});
        return false;
    }

    std::string error;
    if (!decode_light_map_resource(bytes, data_, error)) {
        diagnostics_.push_back({Severity::Blocking, "RENDER.BAKE.MALFORMED", error,
                                "CGLightMapResource", std::nullopt});
        return false;
    }

    pages_total_ = static_cast<u32>(data_.pages.size());
    bindings_.reserve(data_.pages.size());
    for (const auto& page : data_.pages) {
        if (page.empty()) ++pages_empty_;
        auto rows = resolve_page_bindings(page);
        for (const auto& row : rows) {
            if (row.engine_default) ++default_slots_;
        }
        bindings_.push_back(std::move(rows));

        // The slice ratio needs both array sizes, so it needs both textures' headers. A page that
        // is missing either simply does not contribute -- it is not a reason to assume 4.
        const u64 gi = page.texture(LightMapSlot::Gi);
        const u64 ao = page.texture(LightMapSlot::Ao0);
        if (gi == kLightMapSlotAbsent || ao == kLightMapSlotAbsent) continue;

        LightMapTextureShape gi_shape, ao_shape;
        std::vector<u8> blob;
        if (!provider_->fetch_texture_shape(static_cast<Symbol64>(gi), blob) ||
            !decode_texture_shape(blob, gi_shape, error)) {
            continue;
        }
        ++gi_checked_;
        if (gi_texture_is_linear_hdr(gi_shape)) {
            ++gi_linear_hdr_;
        } else {
            diagnostics_.push_back(
                {Severity::Blocking, "RENDER.BAKE.GI_FORMAT",
                 "a GI lightmap is not BC6H_UF16 / 1 mip / is_srgb 0; refusing rather than "
                 "clamping or decoding it into agreement",
                 std::string(light_map_slot_input_name(LightMapSlot::Gi)), std::nullopt});
        }

        if (!provider_->fetch_texture_shape(static_cast<Symbol64>(ao), blob) ||
            !decode_texture_shape(blob, ao_shape, error)) {
            continue;
        }
        const u32 k = slices_per_lightmap_set(gi_shape.array_size, ao_shape.array_size);
        if (k != 0) slices_per_set_ = k;
    }

    ready_ = true;
    return true;
}

}  // namespace echo::render
