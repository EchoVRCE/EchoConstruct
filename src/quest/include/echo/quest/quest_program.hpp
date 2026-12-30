#pragma once
// QSH C3: one Quest fragment module -> SPIRV-Cross HLSL (SM 5.1, the D3 cbuffer repack, the 6.1 registers) -> the
// generated qps_main(QVSOut) wrapper -> FXC ps_5_1 -> the layout check against C1.

#include <echo/quest/quest_compiler.hpp>
#include <echo/quest/spv_reflect.hpp>

#include <atomic>
#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::quest {

inline constexpr u32 kQuestBindPlanVersion = 2;
inline constexpr u32 kQuestTranslatorVersion = 1;    // bump on any change to C1 packing, remap, or wrapper generation
inline constexpr std::string_view kSpirvCrossTag = "vulkan-sdk-1.4.357.0";

inline constexpr u32 kCbSpace = 20, kTexSpace = 21, kBufSpace = 22, kSamplerSpace = 23;
inline constexpr u32 kMaxTextureSlots = 48;

struct BindPlan {
    u32 version = kQuestBindPlanVersion;
    struct CB  { u8 slot; std::string name; std::vector<spv::Leaf> leaves; u32 size; u64 layout_hash; };
    struct Tex { u8 reg; u64 name_key; std::string name; u32 spv_binding; u8 dim; bool arrayed; bool engine_named; bool read; };
    struct Buf { u8 reg; std::string block_struct; u32 record_size; };
    std::vector<CB> cbs; std::vector<Tex> textures; std::vector<Buf> buffers;
    u32 sampler_mask = 0;                          // bit k: static sampler k of 6.1
    std::vector<std::string> synthesized_inputs;   // QVSOut fields read that E_quest synthesizes
    bool writes_target1 = false;                   // informational: Target1 is dropped (6.3)
};

struct QuestProgram { std::array<u8, 32> key{}; std::vector<u8> dxbc; BindPlan plan; std::vector<Diagnostic> notes; f32 compile_ms = 0; };

// No cache; the compile queue wraps it. Asserts the C5 guard on entry.
Result<QuestProgram> build_quest_program(std::span<const u32> fs_module, IQuestCompiler&);

// Pure: the wrapped HLSL FXC compiles, or the refusal. `plan` (optional) receives the bind plan.
Result<std::string> generate_hlsl(std::span<const u32> fs_module, const spv::Reflection&, BindPlan* plan = nullptr);

std::string_view quest_vs_out_text();   // src/quest/shaders/quest_vs_out.hlsli, embedded at build time

// Mutation seams for the must-fail runs; every one is false in a shipped build.
struct QshTestSeams {
    std::atomic<bool> skip_repack{false};          // V2/V3: the Vulkan offsets go to SPIRV-Cross untouched
    std::atomic<bool> key_ignores_identity{false}; // V4
    std::atomic<bool> queue_borrows_module{false}; // V10: the job keeps a span, not the owning Module
    std::atomic<bool> shutdown_skips_join{false};  // V11
};
QshTestSeams& qsh_test_seams() noexcept;

}  // namespace echo::quest
