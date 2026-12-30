#pragma once
// F11 v2.1 P3 (MATERIALS_DESIGN §5.4): presets derived from the capability index. A preset is (wanted bits, pass,
// values); its (base, pass) is a real stock entry that carries every wanted bit, so a preset never offers a look the
// game will not draw (P-1). No ImGui: the New Material dialog, the Surface and the agent call this.
#include <ui/material_capability.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

enum class PresetId : u8 { Standard, Painted, Metal, Plastic, Glowing, LightPanel, CutOut, DecalCutOut, SeeThrough, Glass };

struct PresetValue { const char* socket; f32 value; };
struct MaterialPreset {
    PresetId     id{};
    const char*  name{};    // "Light panel"
    const char*  token{};   // "light_panel": the agent's spelling
    const char*  hint{};
    u32          want{};
    MaterialPass pass{};
    std::span<const PresetValue> values;
};
std::span<const MaterialPreset> material_presets() noexcept;
const MaterialPreset* find_preset(std::string_view name_or_token) noexcept;

// The stock entry a new material from this preset starts on: this level's first, else the catalog's
// (MAT.CUSTOM.CROSS_LEVEL); none is MAT.CUSTOM.NO_PRESET, with `why`. A null index offers nothing yet.
struct PresetOffer {
    const MaterialPreset* preset{};
    std::optional<CapEntry> entry;
    std::string why;    // unavailable: the sentence the greyed button shows
    std::string note;   // available from another level only
};
std::vector<PresetOffer> preset_offers(const MaterialCapabilityIndex*);
inline bool g_mutant_preset_ignores_want = false;   // must-fail: the entry is picked by pass alone

// A new material from the preset, its values written: one undo entry, or nothing written.
Result<ResourceId> create_from_preset(EditorController&, const MaterialPreset&, std::string label);

// What applying the preset to an existing material does: write the values, and rebase first only when the material
// lacks a wanted bit or the pass (`rebase` then holds the dry run's target and its carried and dropped sockets).
struct PresetPlan { std::optional<Suggestion> rebase; std::string why; bool possible{}; };
PresetPlan plan_preset(const EditorController&, ResourceId, const MaterialPreset&);
// Applies `plan_preset`'s plan: one undo entry. A rebase the caller has not confirmed (`rebase_ok`) is refused with
// MAT.PRESET.REBASE and the dry run's sentence.
Status apply_preset(EditorController&, ResourceId, const MaterialPreset&, bool rebase_ok);

}  // namespace echo::ui
