#pragma once
// MATED P1 (frozen by seam S0): a material graph as friendly sections and controls, plus which of its base's
// uvtransform groups the shader tiles. No ImGui.
#include <ui/material_api.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace echo::ui {
inline constexpr std::size_t kNoSocket = static_cast<std::size_t>(-1);
enum class SectionId : u8 { Base, Surface, Bumps, Glow, Rim, Layers, Flow, SeeThrough, Team, Tiling, Paint, Advanced };
enum class ControlKind : u8 { Colour, HdrColour, Slider, Angle, Switch, Map, UvSet, Info };
struct ParamLabel {
    std::string pattern;            // dotted cbuffer path or input name; "{N}" is a layer digit 0-3
    std::string label, unit, help;  // "{N}" in label: "" for layer 0, "Layer <N+1> " otherwise
    SectionId   section{};
    ControlKind kind{};
    f32  min{}, max{1.f};
    bool soft_max{}, log_scale{};
};
struct ParamLabels {
    std::vector<ParamLabel> rows;
    std::vector<std::pair<u64, std::pair<u32, u8>>> by_hash;   // rad_hash of the expanded name -> (row, layer), sorted
};
Result<ParamLabels> load_param_labels(const std::filesystem::path& tsv);
const ParamLabels&  param_labels();   // data/materials/param_labels.tsv, loaded once; empty when unreadable (logged)
// One uvtransform group the base compiles (its .enabled is 1): the sockets of its fields.
struct UvGroup {
    std::string prefix;   // "layer0.uvtransform"
    std::string label;    // "Colour, bump and surface maps"
    std::array<std::size_t, 5> sockets{kNoSocket, kNoSocket, kNoSocket, kNoSocket, kNoSocket};   // uscale vscale uoffset voffset scrollspeed
    std::string scroll_axis;   // "U", "V" or "" (unknown)
    bool previewed{};          // the editor's preview samples through it (layer0.uvtransform, or the row's ported program)
};
struct TilingFacts {
    std::vector<UvGroup> groups;   // groups whose .enabled is 1 in the material's blob, layer0.uvtransform first
    bool material_side() const noexcept { return !groups.empty(); }
};
struct Control {
    std::size_t socket{kNoSocket};
    std::string label, help, unit;
    SectionId   section{};
    ControlKind kind{};
    u8   layer{};
    f32  min{}, max{1.f};
    bool soft_max{}, log_scale{};
    bool enabled{};       // Socket::enabled; a Switch is never enabled for writing
    std::string why;      // Socket::why, or the switch's "set by the base" sentence
    bool known{};         // false: an Advanced "Unknown setting" row
};
struct Section {
    SectionId id{};
    std::string label, why;
    std::vector<std::size_t> controls;   // into MaterialSchema::controls, table order
    bool drawable{}, in_use{};
};
struct MaterialSchema {
    std::vector<Section> sections;   // SectionId order; empty sections left out except Paint and Tiling
    std::vector<Control> controls;   // every socket exactly once, plus Info rows (socket == kNoSocket)
    TilingFacts tiling;
};
// Built once per (material, document revision) by the editor, never per frame; during a value gesture the editor
// keeps the schema and updates only the dragged control's value.
MaterialSchema material_schema(const MaterialGraph&, const ParamLabels& = param_labels());
TilingFacts    tiling_facts(const MaterialGraph&);
inline bool g_mutant_schema_drops_unlabelled = false;   // must-fail: unmatched sockets get no row
inline bool g_mutant_schema_switch_editable  = false;   // must-fail: a switch is drawn enabled
inline bool g_mutant_tiling_ignores_enabled  = false;   // must-fail: a group counts without .enabled == 1
}  // namespace echo::ui
