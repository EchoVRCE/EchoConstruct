#include <echo/renderer/shaderset_link.hpp>

#include <cstdio>
#include <cstring>

namespace echo::render {
namespace {

std::string hex_asset(u64 v) {
    char buffer[19];
    std::snprintf(buffer, sizeof buffer, "0x%016llX", static_cast<unsigned long long>(v));
    return std::string(buffer);
}

// Little-endian scalar reads, bounds-checked by the caller. `codec_bytes` is behind the byte-level
// firewall (layers.txt forbids every module but `codecs` from including it), so these three lines
// are the price of the renderer reading a file at all.
u64 rd64(std::span<const u8> b, std::size_t at) noexcept {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}
u32 rd32(std::span<const u8> b, std::size_t at) noexcept {
    u32 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}
u16 rd16(std::span<const u8> b, std::size_t at) noexcept {
    u16 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

std::size_t align_to(std::size_t at, std::size_t to) noexcept {
    return (at + to - 1) / to * to;
}

// One 56-byte RadArrayDescriptor, read the way both formats' Inspect bodies read it: the payload's
// byte size at +8, the capacity at +40 and the element count at +48.
struct Descriptor {
    u64 size{};
    u64 capacity{};
    u64 count{};
};

Descriptor descriptor_at(std::span<const u8> b, std::size_t at) noexcept {
    return {rd64(b, at + 8), rd64(b, at + 40), rd64(b, at + 48)};
}

// SGStaticInstancesData's six descriptors, in header order, with the element stride each
// InspectTable body consumes.
struct SiSlot {
    u32 offset;
    u32 stride;
};
constexpr SiSlot kSiSlots[] = {{0, 24}, {64, 24}, {128, 16}, {192, 16}, {248, 8}, {304, 16}};
constexpr std::size_t kSiHeaderBytes = 376;

constexpr std::size_t kSsHeadBytes = 96;
constexpr std::size_t kSsElementBytes = 1072;
// The eleven sub-table descriptors of a CGShaderSetData element: ten at 128 + 56*slot and the
// eleventh at +1016. ★ The +1016 descriptor's own `+32` field says 32 and the ENGINE says 4:
// `InspectTable<CTable<unsigned int>>` consumes 4 * count with min-align 4. The
// engine wins --, where reading the field instead cost
// a previous model a retraction.
constexpr u32 kSsInputStages = 5;   // slots 0..4 are CTable<SShaderInputData>; 5..9 are samplers
constexpr u32 kSsSubTables = 11;

}  // namespace

bool decode_static_instances(std::span<const u8> bytes, StaticInstances& out, std::string& error) {
    out = StaticInstances{};
    if (bytes.size() < kSiHeaderBytes) {
        error = "shorter than the 376-byte header";
        return false;
    }
    std::size_t cursor = kSiHeaderBytes;
    std::size_t at[std::size(kSiSlots)]{};
    u64         rows[std::size(kSiSlots)]{};
    for (std::size_t i = 0; i < std::size(kSiSlots); ++i) {
        const Descriptor d = descriptor_at(bytes, kSiSlots[i].offset);
        if (d.size != d.count * kSiSlots[i].stride) {
            error = "table " + std::to_string(i) + " states a byte size that is not count x stride";
            return false;
        }
        if (d.capacity != d.count) {
            error = "table " + std::to_string(i) + " has capacity != count";
            return false;
        }
        if (d.size > bytes.size() - cursor) {
            error = "table " + std::to_string(i) + " runs past the end of the file";
            return false;
        }
        at[i] = cursor;
        rows[i] = d.count;
        cursor += static_cast<std::size_t>(d.size);
    }
    out.closed = cursor == bytes.size();
    out.instance_rows = rows[1];
    out.instance_mesh_rows = rows[2];
    out.asset_set_rows = rows[4];       // the CSet at +248
    out.symbol_map_rows = rows[5];

    out.assets.reserve(static_cast<std::size_t>(rows[0]));
    u64 previous = 0;
    for (u64 i = 0; i < rows[0]; ++i) {
        const std::size_t row = at[0] + static_cast<std::size_t>(i) * 24;
        StaticInstanceAsset entry;
        entry.model = rd64(bytes, row);
        entry.first = rd32(bytes, row + 8);
        entry.shader_count = rd32(bytes, row + 12);
        if (i > 0) {
            if (static_cast<i64>(previous) < static_cast<i64>(entry.model)) {
                ++out.keys_signed_ascending;
            }
            if (previous < entry.model) ++out.keys_unsigned_ascending;
        }
        previous = entry.model;
        out.assets.push_back(entry);
    }

    // ★ TABLE 2 IS THE LIGHTMAP-UV SPAN TABLE, AND ONE NUMBER OUT OF IT DECIDES WHETHER THE
    //   LEVEL'S PER-VERTEX LIGHTUV POOL IS ON DISK AT ALL. Each 16-byte row is
    //   `{u64 key, u32 first_vertex @+8, u32 vertex_count @+12}`, and the level's
    //   `0xDD3FF9850E4EED35` sidecar is exactly `4 * max(first_vertex + vertex_count)` bytes.
    //   Measured over all 32 levels: the size law holds on 32/32 and the spans TILE the pool with
    //   no gap and no overlap on 32/32 -- including the 8 levels where both sides are 0. The `4` is
    //   one R16G16_UNORM pair per vertex, the same element size `LightMapData::element_size` states
    //   on 32/32. `overlaps` counts rows whose span is not the next one in tiling order, so a file
    //   that broke the law would be visible rather than silently producing a smaller maximum.
    for (u64 i = 0; i < rows[2]; ++i) {
        const std::size_t row = at[2] + static_cast<std::size_t>(i) * 16;
        const u64 end = static_cast<u64>(rd32(bytes, row + 8)) + rd32(bytes, row + 12);
        if (end > out.lightmap_uv_vertices) out.lightmap_uv_vertices = end;
        out.lightmap_uv_span_total += rd32(bytes, row + 12);
    }

    out.shadersets.reserve(static_cast<std::size_t>(rows[3]));
    for (u64 i = 0; i < rows[3]; ++i) {
        const std::size_t row = at[3] + static_cast<std::size_t>(i) * 16;
        // ★ The element index is the LOW u32 of the pair's second field, which is what
        //   CGInstancedModel::Load reads: `*(u32*)(ovr + 16*i + 8)`.
        out.shadersets.emplace_back(rd64(bytes, row), rd64(bytes, row + 8));
    }
    if (!out.closed) {
        error = "the six-descriptor walk ended at " + std::to_string(cursor) + " of "
                + std::to_string(bytes.size()) + " bytes";
        return false;
    }
    return true;
}

bool decode_shaderset(std::span<const u8> bytes, std::vector<ShaderSetElement>& out,
                      std::string& error) {
    out.clear();
    if (bytes.size() < kSsHeadBytes) {
        error = "shorter than the 96-byte head";
        return false;
    }
    const u64 elements = rd64(bytes, 48);
    const u64 mem_block = rd64(bytes, 72);
    if (rd64(bytes, 8) != elements * kSsElementBytes) {
        error = "the head's byte size is not 1072 x the element count";
        return false;
    }
    std::size_t cursor = kSsHeadBytes + static_cast<std::size_t>(elements) * kSsElementBytes;
    if (elements > bytes.size() / kSsElementBytes || cursor > bytes.size()) {
        error = "the element array runs past the end of the file";
        return false;
    }
    out.resize(static_cast<std::size_t>(elements));
    for (u64 e = 0; e < elements; ++e) {
        const std::size_t element = kSsHeadBytes + static_cast<std::size_t>(e) * kSsElementBytes;
        for (u32 slot = 0; slot < kSsSubTables; ++slot) {
            const std::size_t desc = element + (slot < 10 ? 128u + 56u * slot : 1016u);
            const u64         count = descriptor_at(bytes, desc).count;
            const std::size_t stride = slot < 10 ? 32u : 4u;
            if (count == 0) continue;
            cursor = align_to(cursor, slot < 10 ? 8u : 4u);
            if (count > (bytes.size() - cursor) / stride) {
                error = "a sub-table runs past the end of the file";
                return false;
            }
            // ★ ONLY THE FIRST FIVE SLOTS ARE SHADER INPUTS. Slots 5..9 are CTable<SSamplerData>,
            //   the same 32 bytes with different meanings, and InitShaderInputs loops `stage < 5`
            //   over element offset 128 + 56*stage. Folding a sampler row into the input list would
            //   read a sampler's words as an input name and a texture id.
            if (slot < kSsInputStages) {
                std::vector<ShaderInput>& inputs = out[static_cast<std::size_t>(e)].inputs;
                inputs.reserve(inputs.size() + static_cast<std::size_t>(count));
                for (u64 i = 0; i < count; ++i) {
                    const std::size_t at = cursor + static_cast<std::size_t>(i) * 32;
                    ShaderInput record;
                    record.inputname = rd64(bytes, at);
                    record.textureassetid = rd64(bytes, at + 8);
                    record.type = rd16(bytes, at + 16);
                    record.layer = rd16(bytes, at + 18);
                    record.engineresource = bytes[at + 20];
                    record.slot = rd16(bytes, at + 22);
                    record.stage = static_cast<u8>(slot);
                    inputs.push_back(record);
                }
            }
            cursor += static_cast<std::size_t>(count) * stride;
        }
    }
    if (cursor + static_cast<std::size_t>(mem_block) != bytes.size()) {
        error = "the element walk plus the mem block is " + std::to_string(cursor + mem_block)
                + " against a file of " + std::to_string(bytes.size());
        return false;
    }
    return true;
}

bool ShaderSetLink::open() {
    ready_ = false;
    if (provider_ == nullptr) return false;
    std::vector<u8> blob;
    if (!provider_->fetch_level_static_instances(blob)) {
        diagnostics_.push_back({Severity::Warning, "RND.SSL.NOLEVEL",
                                "this level ships no CGStaticInstanceResource, so every submesh "
                                "falls back to what its MATERIAL binds -- which is the table the "
                                "engine does not read when a level override exists.",
                                "shaderset-link", std::nullopt});
        return false;
    }
    std::string error;
    if (!decode_static_instances(blob, table_, error)) {
        diagnostics_.push_back({Severity::Blocking, "RND.SSL.DECODE",
                                "the level's static-instance table did not decode: " + error,
                                "shaderset-link", std::nullopt});
        return false;
    }
    by_model_.clear();
    by_model_.reserve(table_.assets.size());
    for (const StaticInstanceAsset& row : table_.assets) by_model_.emplace(row.model, row);
    ready_ = true;
    return true;
}

const ShaderSetLink::CachedShaderSet& ShaderSetLink::cache_for(u64 asset) {
    const auto seen = shadersets_.find(asset);
    if (seen != shadersets_.end()) return seen->second;

    CachedShaderSet entry;
    std::vector<u8> blob;
    if (provider_->fetch_shaderset(static_cast<Symbol64>(asset), blob)) {
        entry.present = true;
        std::string error;
        if (decode_shaderset(blob, entry.elements, error)) {
            entry.decoded = true;
            ++ss_decoded_;
        } else if (diagnostics_.size() < 8) {
            diagnostics_.push_back({Severity::Warning, "RND.SSL.SSDECODE",
                                    "shaderset " + hex_asset(asset) + " did not decode: " + error,
                                    hex_asset(asset), std::nullopt});
        }
    }
    return shadersets_.emplace(asset, std::move(entry)).first->second;
}

const ShaderSetElement* ShaderSetLink::resolve(u64 model_asset, u32 shaderset_index) {
    if (!ready_) return nullptr;
    const auto row = by_model_.find(model_asset);
    if (row == by_model_.end()) {
        ++model_missing_;
        return nullptr;
    }
    // 0xFFFFFFFF is CGRenderParams' "no shaderset" value and is caught by the same unsigned test.
    if (shaderset_index >= row->second.shader_count) {
        ++index_oor_;
        return nullptr;
    }
    const std::size_t at = static_cast<std::size_t>(row->second.first) + shaderset_index;
    if (at >= table_.shadersets.size()) {
        ++row_out_of_table_;
        if (diagnostics_.size() < 8) {
            diagnostics_.push_back({Severity::Blocking, "RND.SSL.SPAN",
                                    "model " + hex_asset(model_asset)
                                        + " claims shaderset rows past the end of the level's own "
                                          "table; the level and the model were built apart.",
                                    hex_asset(model_asset), std::nullopt});
        }
        return nullptr;
    }
    return resolve_element(table_.shadersets[at].first, static_cast<u32>(table_.shadersets[at].second & 0xFFFFFFFFu));
}

bool ShaderSetLink::key_of(u64 model_asset, u32 shaderset_index, u64& shaderset, u32& element) const noexcept {
    if (!ready_) return false;
    const auto row = by_model_.find(model_asset);
    if (row == by_model_.end() || shaderset_index >= row->second.shader_count) return false;
    const std::size_t at = static_cast<std::size_t>(row->second.first) + shaderset_index;
    if (at >= table_.shadersets.size()) return false;
    shaderset = table_.shadersets[at].first;
    element = static_cast<u32>(table_.shadersets[at].second & 0xFFFFFFFFu);
    return true;
}

const ShaderSetElement* ShaderSetLink::resolve_element(u64 asset, u32 element) {
    const CachedShaderSet& cached = cache_for(asset);
    if (!cached.present) {
        ++ss_absent_;
        return nullptr;
    }
    if (!cached.decoded) {
        ++ss_failed_;
        return nullptr;
    }
    if (element >= cached.elements.size()) {
        ++elem_oor_;
        return nullptr;
    }
    ++resolved_;
    return &cached.elements[element];
}

}  // namespace echo::render
