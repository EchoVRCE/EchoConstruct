#include <echo/quest/quest_shaderset.hpp>

#include <algorithm>
#include <cstring>

namespace echo::quest {
namespace {

constexpr std::size_t kHeadBytes = 96;
constexpr std::size_t kElementBytes = 1072;
constexpr u32 kSubTables = 11;       // slots 0..4 SShaderInputData, 5..9 SSamplerData (32 B), 10 u32 rows
constexpr u32 kInputSlots = 5;
constexpr std::size_t kStageOffsets = 80;
constexpr std::size_t kStageSizes = 100;
constexpr u32 kAbsent = ~0u;
constexpr u32 kSpvMagic = 0x07230203u;

template <class T>
T rd(std::span<const u8> b, std::size_t at) noexcept {
    T v;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

std::size_t align_to(std::size_t at, std::size_t to) noexcept { return (at + to - 1) / to * to; }

std::vector<Diagnostic> refuse(std::string why) {
    return {{Severity::Blocking, "QSH.SPV.DECODE", "shaderset refused: " + why, "quest_shaderset", std::nullopt}};
}

}  // namespace

bool reads_input(std::span<const ShaderInput> element, std::string_view name) {
    return std::ranges::find(element, static_cast<u64>(rad_hash(name)), &ShaderInput::inputname) != element.end();
}

bool reads_instance_buffers(std::span<const ShaderInput> element) { return reads_input(element, "k_instancedata"); }

Result<std::vector<std::vector<ShaderInput>>> decode_shaderset_inputs(std::span<const u8> b) {
    if (b.size() < kHeadBytes) return refuse("shorter than the 96-byte head");
    const u64 count = rd<u64>(b, 48);
    const u64 mem_block = rd<u64>(b, 72);
    if (count > b.size() / kElementBytes || rd<u64>(b, 8) != count * kElementBytes)
        return refuse("the head's byte size is not 1072 x the element count");

    std::vector<std::vector<ShaderInput>> elements(static_cast<std::size_t>(count));
    std::size_t cursor = kHeadBytes + static_cast<std::size_t>(count) * kElementBytes;
    for (std::size_t e = 0; e < elements.size(); ++e) {
        const std::size_t element = kHeadBytes + e * kElementBytes;
        std::vector<ShaderInput>& inputs = elements[e];
        for (u32 slot = 0; slot < kSubTables; ++slot) {
            const u64 rows = rd<u64>(b, element + (slot < 10 ? 128u + 56u * slot : 1016u) + 48);
            if (rows == 0) continue;
            const std::size_t stride = slot < 10 ? 32 : 4;
            cursor = align_to(cursor, slot < 10 ? 8 : 4);
            if (cursor > b.size() || rows > (b.size() - cursor) / stride)
                return refuse("element " + std::to_string(e) + " sub-table " + std::to_string(slot) + " runs past the end of the body");
            if (slot < kInputSlots) {
                inputs.reserve(inputs.size() + static_cast<std::size_t>(rows));
                for (u64 i = 0; i < rows; ++i) {
                    const std::size_t at = cursor + static_cast<std::size_t>(i) * 32;
                    inputs.push_back({rd<u64>(b, at), rd<u64>(b, at + 8), rd<u16>(b, at + 16), rd<u16>(b, at + 18),
                                      b[at + 20], rd<u16>(b, at + 22), static_cast<u8>(slot)});
                }
            }
            cursor += static_cast<std::size_t>(rows) * stride;
        }
    }
    if (cursor > b.size() || b.size() - cursor != mem_block)
        return refuse("the element walk plus the mem block is " + std::to_string(cursor + mem_block) + " against a body of " +
                      std::to_string(b.size()));
    return elements;
}

Result<QuestShaderSet> decode_quest_shaderset(std::vector<u8> data, std::vector<u8> gpu) {
    const std::span<const u8> b(data);
    Result<std::vector<std::vector<ShaderInput>>> inputs = decode_shaderset_inputs(b);
    if (!inputs.ok()) return std::vector<Diagnostic>(inputs.diagnostics().begin(), inputs.diagnostics().end());
    if (rd<u64>(b, 56) != gpu.size())
        return refuse("the head's GPU size " + std::to_string(rd<u64>(b, 56)) + " is not the stream's " +
                      std::to_string(gpu.size()));

    QuestShaderSet set;
    set.elements.resize(inputs.value().size());
    for (std::size_t e = 0; e < set.elements.size(); ++e) {
        const std::size_t element = kHeadBytes + e * kElementBytes;
        const std::string where = "element " + std::to_string(e);
        QuestElement& out = set.elements[e];
        out.inputs = std::move(inputs.value()[e]);
        for (std::size_t s = 0; s < kStageCount; ++s) {
            const u32 offset = rd<u32>(b, element + kStageOffsets + 4 * s);
            const u32 size = rd<u32>(b, element + kStageSizes + 4 * s);
            const std::string stage = where + " stage " + std::to_string(s);
            if (offset == kAbsent) {
                if (size != 0) return refuse(stage + " is absent but sized " + std::to_string(size));
                continue;
            }
            if (offset % 4 != 0 || size % 4 != 0 || size < 20)
                return refuse(stage + " span @" + std::to_string(offset) + "+" + std::to_string(size) + " is not word-aligned SPIR-V");
            if (offset > gpu.size() || size > gpu.size() - offset)
                return refuse(stage + " span @" + std::to_string(offset) + "+" + std::to_string(size) + " runs past the GPU stream");
            if (rd<u32>(gpu, offset) != kSpvMagic) return refuse(stage + " span @" + std::to_string(offset) + " does not start with the SPIR-V magic");
            // offset is a multiple of 4 and the vector's storage is new-aligned, so the words are aligned.
            out.stage_module[s] = {reinterpret_cast<const u32*>(gpu.data() + offset), size / 4};
        }
    }
    set.data = std::move(data);
    set.gpu = std::move(gpu);   // a move keeps the buffer, so the spans stay valid
    return set;
}

}  // namespace echo::quest
