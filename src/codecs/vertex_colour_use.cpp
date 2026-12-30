// Spike X1. The ISG1 read mask cannot answer "does this PS read COLOR": dxc leaves it
// 0 on every input of every stock shader. The PSV0 part's input-to-output dependency table can, so None and
// unlit Emissive come from it. Albedo versus emission in a lit PS needs the DXIL itself; that verdict is
// generated per shader (tools/colour_use) and found here by the DXBC container digest.
#include <echo/codecs/vertex_colour_use.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace echo::codecs {
namespace {

constexpr std::size_t kHeadBytes = 96;
constexpr std::size_t kElementBytes = 1072;
constexpr u32 kVertexStage = 0;
constexpr u32 kPixelStage = 4;
constexpr u8 kPsvKindTarget = 16;
constexpr u8 kPsvPixelShader = 0;

struct ColourUseRow {
    u64       digest_lo;
    u64       digest_hi;
    ColourUse use;
};

constexpr ColourUseRow kLitColourShaders[] = {
#include "vertex_colour_use_table.inc"
};

constexpr bool rows_sorted() {
    for (std::size_t i = 1; i < std::size(kLitColourShaders); ++i) {
        const ColourUseRow& a = kLitColourShaders[i - 1];
        const ColourUseRow& b = kLitColourShaders[i];
        if (a.digest_lo > b.digest_lo || (a.digest_lo == b.digest_lo && a.digest_hi >= b.digest_hi)) return false;
    }
    return true;
}
static_assert(rows_sorted(), "vertex_colour_use_table.inc must be sorted and unique: regenerate it");

template <class T>
std::optional<T> read(std::span<const u8> bytes, std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < sizeof(T)) return std::nullopt;
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

std::optional<std::span<const u8>> slice(std::span<const u8> bytes, u64 offset, u64 size) {
    if (offset > bytes.size() || bytes.size() - offset < size) return std::nullopt;
    return bytes.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
}

// A NUL-terminated string inside `bytes` starting at `offset`.
std::optional<std::string_view> c_string(std::span<const u8> bytes, std::size_t offset) {
    if (offset >= bytes.size()) return std::nullopt;
    const auto* begin = reinterpret_cast<const char*>(bytes.data() + offset);
    const void* nul = std::memchr(begin, 0, bytes.size() - offset);
    if (nul == nullptr) return std::nullopt;
    return std::string_view(begin, static_cast<const char*>(nul) - begin);
}

struct Stage {
    bool                present{};
    std::span<const u8> container;
};

// One stage's DXBC container of a CGShaderSet element (our notes§3).
std::optional<Stage> shaderset_stage(std::span<const u8> shaderset, u32 element, u32 stage, std::string& error) {
    const auto count = read<u64>(shaderset, 48);
    const auto mem_size = read<u64>(shaderset, 72);
    if (!count || !mem_size || *mem_size > shaderset.size() ||
        *count > (shaderset.size() - kHeadBytes) / kElementBytes) {
        error = "the shaderset's head is not a CGShaderSet head (" + std::to_string(shaderset.size()) + " bytes)";
        return std::nullopt;
    }
    if (element >= *count) {
        error = "element " + std::to_string(element) + " is past the shaderset's " + std::to_string(*count) + " elements";
        return std::nullopt;
    }
    const std::size_t base = kHeadBytes + kElementBytes * element;
    const u32 offset = *read<u32>(shaderset, base + 4 * stage);
    const u32 size = *read<u32>(shaderset, base + 20 + 4 * stage);
    if (size == 0) return Stage{};
    const std::span<const u8> mem = shaderset.subspan(shaderset.size() - static_cast<std::size_t>(*mem_size));
    const auto container = slice(mem, offset, size);
    if (!container) {
        error = "stage " + std::to_string(stage) + " of element " + std::to_string(element) + " runs past the bytecode block";
        return std::nullopt;
    }
    return Stage{true, *container};
}

std::optional<std::span<const u8>> dxbc_part(std::span<const u8> container, std::string_view fourcc) {
    if (container.size() < 32 || std::memcmp(container.data(), "DXBC", 4) != 0 || *read<u32>(container, 24) != container.size())
        return std::nullopt;
    const u32 parts = *read<u32>(container, 28);
    for (u32 i = 0; i < parts; ++i) {
        const auto offset = read<u32>(container, 32 + 4 * std::size_t{i});
        if (!offset) return std::nullopt;
        const auto size = read<u32>(container, std::size_t{*offset} + 4);
        if (!size) return std::nullopt;
        if (std::memcmp(container.data() + *offset, fourcc.data(), 4) == 0) return slice(container, u64{*offset} + 8, *size);
    }
    return std::nullopt;
}

// ISG1: u32 count, u32 first-element offset, then 32-byte elements.
struct SignatureElement {
    std::string_view name;
    u32              index{};
    u32              system_value{};
    u32              component_type{};
    u8               mask{};
};

std::optional<std::vector<SignatureElement>> signature(std::span<const u8> chunk) {
    const auto count = read<u32>(chunk, 0);
    const auto first = read<u32>(chunk, 4);
    if (!count || !first || *first > chunk.size() || (chunk.size() - *first) / 32 < *count) return std::nullopt;
    std::vector<SignatureElement> out;
    out.reserve(*count);
    for (u32 i = 0; i < *count; ++i) {
        const std::size_t at = *first + 32 * std::size_t{i};
        const auto name = c_string(chunk, *read<u32>(chunk, at + 4));
        if (!name) return std::nullopt;
        out.push_back({*name, *read<u32>(chunk, at + 8), *read<u32>(chunk, at + 12), *read<u32>(chunk, at + 16),
                       chunk[at + 24]});
    }
    return out;
}

// PSV0 (DxilPipelineStateValidation.h): runtime info, resources, a string table, a semantic-index table,
// signature elements, then per stream a table giving, for each input component, the output components it
// reaches. Only what row_colour_use needs is kept: each element's components and stream 0's table.
struct PsvElement {
    bool             input{};
    std::string_view name;
    u32              index{};
    u8               kind{};
    u32              first_component{};   // row * 4 + start column
    u8               columns{};
};

struct PsvDependencies {
    u8                       shader_kind{};
    std::vector<PsvElement>  elements;
    u32                      words_per_input{};
    std::span<const u8>      table;   // u32 words, input-component-major

    bool depends(u32 input_component, u32 output_component) const {
        const auto word = read<u32>(table, 4 * (std::size_t{input_component} * words_per_input + output_component / 32));
        return word && ((*word >> (output_component % 32)) & 1u);
    }
};

std::optional<PsvDependencies> psv_dependencies(std::span<const u8> chunk) {
    std::size_t at = 0;
    auto next_u32 = [&]() -> std::optional<u32> {
        const auto v = read<u32>(chunk, at);
        at += 4;
        return v;
    };
    const auto info_size = next_u32();
    if (!info_size || *info_size < 36 || !slice(chunk, at, *info_size)) return std::nullopt;   // v1 adds the signatures
    const std::size_t info = at;
    at += *info_size;
    PsvDependencies out;
    out.shader_kind = chunk[info + 24];
    const bool uses_view_id = chunk[info + 25] != 0;
    const u32 input_count = chunk[info + 28], output_count = chunk[info + 29], patch_count = chunk[info + 30];
    const u32 input_vectors = chunk[info + 31];
    std::array<u32, 4> output_vectors{chunk[info + 32], chunk[info + 33], chunk[info + 34], chunk[info + 35]};

    const auto resources = next_u32();
    if (!resources) return std::nullopt;
    if (*resources != 0) {
        const auto record = next_u32();
        if (!record) return std::nullopt;
        at += std::size_t{*record} * *resources;
    }
    const auto string_bytes = next_u32();
    if (!string_bytes) return std::nullopt;
    const auto strings = slice(chunk, at, *string_bytes);
    if (!strings) return std::nullopt;
    at += *string_bytes;
    const auto index_count = next_u32();
    if (!index_count) return std::nullopt;
    const auto indexes = slice(chunk, at, u64{*index_count} * 4);
    if (!indexes) return std::nullopt;
    at += std::size_t{*index_count} * 4;

    const u32 element_count = input_count + output_count + patch_count;
    if (element_count != 0) {
        const auto record = next_u32();
        if (!record || *record < 16) return std::nullopt;
        for (u32 i = 0; i < element_count; ++i, at += *record) {
            const auto bytes = slice(chunk, at, *record);
            if (!bytes) return std::nullopt;
            const auto name = c_string(*strings, *read<u32>(*bytes, 0));
            const u32 index_at = *read<u32>(*bytes, 4);
            const u8 rows = (*bytes)[8], start_row = (*bytes)[9], cols_and_start = (*bytes)[10], kind = (*bytes)[11];
            if (!name) return std::nullopt;
            for (u32 r = 0; r < rows; ++r) {
                const auto semantic_index = read<u32>(*indexes, 4 * (std::size_t{index_at} + r));
                if (!semantic_index) return std::nullopt;
                out.elements.push_back({i < input_count, *name, *semantic_index, kind,
                                        (start_row + r) * 4u + ((cols_and_start >> 4) & 3u),
                                        static_cast<u8>(cols_and_start & 0xF)});
            }
        }
    }
    auto mask_words = [](u32 vectors) { return (vectors * 4 + 31) / 32; };
    if (uses_view_id)
        for (u32 vectors : output_vectors) at += 4 * std::size_t{mask_words(vectors)};
    if (input_vectors != 0 && output_vectors[0] != 0) {
        out.words_per_input = mask_words(output_vectors[0]);
        const auto table = slice(chunk, at, u64{input_vectors} * 4 * out.words_per_input * 4);
        if (!table) return std::nullopt;
        out.table = *table;
    }
    return out;
}

const PsvElement* find_element(const PsvDependencies& psv, bool input, std::string_view name, u32 index) {
    for (const PsvElement& e : psv.elements)
        if (e.input == input && e.name == name && e.index == index) return &e;
    return nullptr;
}

bool reaches(const PsvDependencies& psv, const PsvElement* input, const PsvElement& target) {
    if (input == nullptr) return false;
    const u32 visible = std::min<u32>(target.columns, 3);   // rgb; alpha is coverage, not colour
    for (u32 i = 0; i < input->columns; ++i)
        for (u32 o = 0; o < visible; ++o)
            if (psv.depends(input->first_component + i, target.first_component + o)) return true;
    return false;
}

ColourUse lit_shader_use(std::span<const u8> container) {
    const ColourUseRow key{*read<u64>(container, 4), *read<u64>(container, 12), ColourUse::Unknown};
    const auto* end = std::end(kLitColourShaders);
    const auto* row = std::lower_bound(std::begin(kLitColourShaders), end, key, [](const ColourUseRow& a, const ColourUseRow& b) {
        return a.digest_lo != b.digest_lo ? a.digest_lo < b.digest_lo : a.digest_hi < b.digest_hi;
    });
    return row != end && row->digest_lo == key.digest_lo && row->digest_hi == key.digest_hi ? row->use : ColourUse::Unknown;
}

Result<std::vector<VertexInputElement>> refuse(std::string code, std::string message) {
    return std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), "vs_input_signature", {}}};
}

std::optional<MeshUsage> mesh_usage(std::string_view semantic) {
    if (semantic == "POSITION") return MeshUsage::Position;
    if (semantic == "COLOR") return MeshUsage::Color;
    if (semantic == "NORMAL") return MeshUsage::Normal;
    if (semantic == "TANGENT") return MeshUsage::Tangent;
    if (semantic == "TEXCOORD") return MeshUsage::TexCoord;
    if (semantic == "PREVPOSITION") return MeshUsage::PrevPosition;
    return std::nullopt;
}

// D3D_REGISTER_COMPONENT_TYPE: 32-, 16- and 64-bit uint / sint / float.
std::optional<InputFormatClass> format_class(u32 component_type) {
    switch (component_type) {
    case 1: case 4: case 7: return InputFormatClass::Uint;
    case 2: case 5: case 8: return InputFormatClass::Sint;
    case 3: case 6: case 9: return InputFormatClass::Float;
    default: return std::nullopt;
    }
}

}  // namespace

ColourUse row_colour_use(std::span<const u8> shaderset_bytes, u32 element) {
    std::string error;
    const auto ps = shaderset_stage(shaderset_bytes, element, kPixelStage, error);
    if (!ps) return ColourUse::Unknown;
    if (!ps->present) return ColourUse::None;
    const auto chunk = dxbc_part(ps->container, "PSV0");
    if (!chunk) return ColourUse::Unknown;
    const auto psv = psv_dependencies(*chunk);
    if (!psv || psv->shader_kind != kPsvPixelShader) return ColourUse::Unknown;

    const PsvElement* colour = find_element(*psv, true, "COLOR", 0);
    const PsvElement* target = nullptr;
    for (const PsvElement& e : psv->elements)
        if (!e.input && e.kind == kPsvKindTarget && e.index == 0) target = &e;
    if (colour == nullptr || target == nullptr) return ColourUse::None;
    if (psv->table.empty()) return ColourUse::Unknown;
    if (!reaches(*psv, colour, *target)) return ColourUse::None;

    const bool lit = reaches(*psv, find_element(*psv, true, "LIGHTUV", 0), *target) ||
                     reaches(*psv, find_element(*psv, true, "LPIDX", 0), *target);
    return lit ? lit_shader_use(ps->container) : ColourUse::Emissive;
}

Result<std::vector<VertexInputElement>> vs_input_signature(std::span<const u8> shaderset_bytes, u32 element) {
    const std::string row = "shaderset element " + std::to_string(element);
    std::string error;
    const auto vs = shaderset_stage(shaderset_bytes, element, kVertexStage, error);
    if (!vs) return refuse("SHADERSET.MALFORMED", row + ": " + error + ". Re-extract the shaderset from the game data.");
    if (!vs->present) return refuse("SHADERSET.NO_VS", row + " has no vertex shader, so it cannot draw a mesh. Pick another row.");
    const auto chunk = dxbc_part(vs->container, "ISG1");
    const auto elements = chunk ? signature(*chunk) : std::nullopt;
    if (!elements)
        return refuse("SHADERSET.MALFORMED", row + ": the vertex shader's ISG1 input signature does not parse. Re-extract the shaderset.");

    std::vector<VertexInputElement> out;
    for (const SignatureElement& e : *elements) {
        if (e.system_value != 0) continue;   // SV_VertexID / SV_InstanceID come from the input assembler, not a vertex stream
        const auto usage = mesh_usage(e.name);
        if (!usage)
            return refuse("SHADERSET.VS_SEMANTIC", row + "'s vertex shader reads " + std::string(e.name) + std::to_string(e.index) +
                                                             ", which no mesh vertex element supplies. Pick a row whose vertex shader reads mesh streams only.");
        const auto format = format_class(e.component_type);
        if (!format || e.index > 0xFF || (e.mask & 0xF) == 0)
            return refuse("SHADERSET.VS_FORMAT", row + "'s vertex shader input " + std::string(e.name) + std::to_string(e.index) +
                                                           " has component type " + std::to_string(e.component_type) + " and mask " +
                                                           std::to_string(e.mask) + ", which this reader does not know. Pick another row.");
        // dxc writes 0 in ISG1's read mask for every input, so the declared mask is what the input layout must supply.
        out.push_back({*usage, static_cast<u8>(e.index), static_cast<u8>(std::bit_width(static_cast<unsigned>(e.mask & 0xF))), *format});
    }
    return out;
}

}  // namespace echo::codecs
