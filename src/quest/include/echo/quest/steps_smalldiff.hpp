#pragma once
// QUEST-Q8: the small-diff kinds (F8 baked lighting, F11 physics, F12 UI). Each named rule reproduces a difference
// that RAD's Quest twins show and that the PC bytes determine. A row a rule cannot place exactly keeps its PC bytes
// and is reported as QS.KEEP_PC_ROW; a rule never guesses.
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>

namespace echo::quest {

enum class SmallDiffKind : u8 { LightMap, ReflectionProbe, Physics, UiCanvas };

// The CPU resource types whose Quest twins differ from PC; every other F8/F11/F12 type is layout-identical.
std::optional<SmallDiffKind> small_diff_kind(u64 win10_type) noexcept;
std::string_view             small_diff_type_name(SmallDiffKind) noexcept;   // "CGLightMapResource"
u64                          small_diff_type_hash(SmallDiffKind) noexcept;   // the Win10 hash

inline constexpr std::string_view kRuleLightMapAoCleared = "lightmap.ao-slots-cleared";
inline constexpr std::string_view kRuleProbeEmptyFormat = "probe.empty-set-format";
inline constexpr std::string_view kRuleCanvasRootMask = "canvas.root-mask-bit0";

// The ETextureFormat RAD's Quest probe resources carry where PC carries BC6H UF (59).
inline constexpr u32 kQuestProbeTextureFormat = 87;
// Stock Quest cubes hold radiance as colour x alpha x 6. Read off the stock cubes: 630 even blocks of mpl_lobby_b2 that
// show the same on PC give 6.00 in every channel. No shader of the Quest game samples the cubes, so none states it.
inline constexpr float kQuestProbeRange = 6.0f;

struct SmallDiffResult {
    bool            kept{};   // QS.KEEP_PC_ROW: bytes are the PC bytes, reason says why
    std::vector<u8> bytes;    // the Quest form
    std::string     rule;     // the named rule that changed the bytes; empty when nothing changed
    std::string     reason;
};

// Pure: the Quest form of one PC row of `kind`.
SmallDiffResult quest_small_diff(SmallDiffKind, std::span<const u8> pc);

// QI3, the import direction: the PC form of one Quest row of `kind`. `kept` is QI.KEEP_QUEST_ROW: the bytes are the
// Quest bytes and reason says which inverse is ambiguous. A probe set holding probes needs its cubes as well, so it
// is always kept here; pc_probe_set converts it.
SmallDiffResult pc_small_diff(SmallDiffKind, std::span<const u8> quest);

inline constexpr std::string_view kRuleCanvasRootMaskRestored = "canvas.root-mask-bit0-restored";
inline constexpr std::string_view kRuleProbeFormatRestored = "probe.bc6h-format-restored";
inline constexpr std::string_view kRuleProbeCubesTranscoded = "probe.astc-cubes-to-bc6h";

struct PcProbeSet {
    std::vector<u8> resource, sidecar;   // sidecar empty for a set with no probes
    std::string     rule;
};
// Quest probe cubes are ASTC 8x8 UNORM (word 87), 256^2 x 9 mips a face, faces back to back as the PC sidecar
// orders them. Each face is decoded to its radiance (kQuestProbeRange) and re-encoded as BC6H UF16, and the metadata
// takes the PC format, cube stride and size.
Result<PcProbeSet> pc_probe_set(std::span<const u8> quest_resource, std::span<const u8> quest_sidecar);
inline constexpr u32 kQuestProbeFaceBytes = 21'888;   // ASTC 8x8 blocks of 256^2 .. 1^2

struct Footprint;   // texture_quest_encode.hpp
// One probe face (256^2 x 9 mips) in an ASTC footprint, or uncompressed at 4 bytes a texel.
u32 quest_probe_face_bytes(Footprint fp);

// One rule per family (F8, F11 or F12); refuses any other family.
std::unique_ptr<StepRule> make_small_diff_rule(Family, std::string subject);

// Runs run_steps for the group's family, then adds the (a) entry of each row a named rule converted.
Status run_small_diff_steps(EmitGroup&, const EmitContext&, ConversionReport&, std::string_view subject);

}  // namespace echo::quest
