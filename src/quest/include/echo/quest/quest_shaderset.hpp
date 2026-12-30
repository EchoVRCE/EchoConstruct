#pragma once
// QSH C2: the Android shaderset body (CGShaderSetResourceAndroid) and its GPU stream (0x0594EE663256AAD3).
// Pure decode; the bytes come through QuestShaderSetProvider. Refusal: QSH.SPV.DECODE.
//
// The body uses the Win10 element layout (U1, verified by P2 over the corpus): a 96-byte head, 1072-byte elements
// with the eleven sub-table descriptors at +128 + 56*slot and +1016, the sub-tables, then the mem block. Each
// element names its five stage modules in the GPU stream: byte offsets at +80 (u32[5], ~0 = absent) and byte sizes
// at +100 (u32[5]), VS..PS.

#include <echo_contracts.hpp>

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::quest {

// SShaderInputData, field for field as render::ShaderInput (the quest layer may not include the renderer).
struct ShaderInput {
    u64 inputname{};        // +0   CSymbol64 of the binding name
    u64 textureassetid{};   // +8   the set's default texture; ~0 == unbound
    u16 type{};             // +16
    u16 layer{};            // +18
    u8  engineresource{};   // +20  0 == a material may override it by name
    u16 slot{};             // +22  descriptor binding index
    u8  stage{};            // 0 = VS .. 4 = PS
};

bool reads_input(std::span<const ShaderInput> element, std::string_view name);
bool reads_instance_buffers(std::span<const ShaderInput> element);   // as every shader of placed models does, and no other

inline constexpr std::size_t kStageCount = 5;
inline constexpr std::size_t kStagePS = 4;

struct QuestElement {
    std::array<std::span<const u32>, kStageCount> stage_module;   // views into QuestShaderSet::gpu; empty = absent
    std::vector<ShaderInput> inputs;
};

// Move-only: the element spans point into `gpu`, which a move keeps and a copy would not.
struct QuestShaderSet {
    std::vector<u8> data, gpu;
    std::vector<QuestElement> elements;

    QuestShaderSet() = default;
    QuestShaderSet(QuestShaderSet&&) noexcept = default;
    QuestShaderSet& operator=(QuestShaderSet&&) noexcept = default;
    QuestShaderSet(const QuestShaderSet&) = delete;
    QuestShaderSet& operator=(const QuestShaderSet&) = delete;
};

Result<QuestShaderSet> decode_quest_shaderset(std::vector<u8> data, std::vector<u8> gpu);

// The inputs of each element, from a PC or a Quest body: the two share this part of their layout.
Result<std::vector<std::vector<ShaderInput>>> decode_shaderset_inputs(std::span<const u8> body);

struct QuestShaderSetProvider {
    virtual ~QuestShaderSetProvider() = default;
    virtual bool fetch(Symbol64 set, std::vector<u8>& data, std::vector<u8>& gpu) = 0;   // body + GPU stream
    virtual void list_quest_only(std::vector<Symbol64>& out) = 0;                         // sets with no Win10 twin, ascending
};

}  // namespace echo::quest
