#pragma once
// QUEST-QS1, family F6 (QUEST_PLAN rev 3 §3.2, §4.3). A PC material whose every draw row's shaderset ships on
// Quest keeps its row and is rewritten by the Q6 writer: (a), no entry. Otherwise it becomes the nearest Quest-capable
// stock material (QS.MAT.NEAREST): one drawn only with Quest rows, solid, cut out or see-through alike, whose vertex shader
// reads only what every draw provides, carrying the most of the material's look. Its pass, blend and sides stay the PC
// material's as far as Quest has them. With no such material it
// takes the most common Quest opaque row with a base colour map and a tint (QS.MAT.FALLBACK). Either (b) carries the
// texture maps and tint by role and names the maps the new row has no slot for. F6 has no (c): a fallback exists.
//
// Route 4's family table (material_family.hpp) cannot serve as the capability: none of its rows' shadersets ships on
// Quest. The Quest-capable rows are built at run time from the stock materials that draw only with Quest shadersets.
//
// The other F6 types (shadersets and standalone shaders) are stock-carried: Quest references its own copy, and a
// PC-only shaderset is drawn by no material once its materials are retargeted, so the Q5 closure leaves it out.
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <echo/codecs/material_convert.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/draw_rows.hpp>
#include <echo/quest/material_quest.hpp>
#include <echo/quest/rules.hpp>

namespace echo::quest {

// One PC stock material and every draw that uses it.
struct StockMaterialUse {
    u64                                     material{};
    std::span<const u8>                     bytes;
    std::span<const codecs::DrawVertexLayout> draws;
};

// A stock material drawn only with Quest shadersets: a template a converted material can become.
struct QuestMaterialCandidate {
    u64                     material{};
    codecs::ShadersetRowKey row{};            // its first draw's row
    std::vector<codecs::ShadersetRowKey> rows;   // every row it draws with
    std::vector<codecs::ShadersetRowKey> sibling_rows;   // those of the materials with the same constants, which can draw it too
    std::vector<u64>        shadersets;       // every shaderset it draws with
    u16                     convert_class{};  // convert_class_bit(material_type, blend_mode)
    u16                     material_type{}, blend_mode{};
    std::map<u64, codecs::MatPropHandle> properties;
    std::vector<u64>        inputs;           // its texture binding inputs
    bool                    tint{};
    std::vector<u8>         bytes;
};

class QuestMaterialCapability {
public:
    QuestMaterialCapability(std::unordered_set<u64> quest_shadersets, std::span<const StockMaterialUse> stock);

    // The same capability with one shaderset removed (the held-out oracle).
    QuestMaterialCapability without(u64 shaderset) const;

    bool has_shaderset(u64 shaderset) const noexcept { return shadersets_.contains(shaderset); }
    std::span<const QuestMaterialCandidate> candidates() const noexcept { return candidates_; }
    std::size_t row_materials(const codecs::ShadersetRowKey&) const noexcept;   // candidates drawing with the row

    // The opaque main-pass candidate with a base colour map and a tint on the row most candidates draw with.
    const QuestMaterialCandidate* fallback() const noexcept;

private:
    QuestMaterialCapability() = default;
    void index();

    std::unordered_set<u64>             shadersets_;
    std::vector<QuestMaterialCandidate> candidates_;
    std::map<std::pair<u64, u32>, std::size_t> row_counts_;
    std::optional<std::size_t>          fallback_;
};

enum class MaterialOutcome : u8 { Same, Nearest, Fallback };

struct ShownPicture {
    u64 input{}, texture{};
    u64 pc_input{};   // whose picture it is; 0 for a neutral one
    u64 cut_by{};     // a glow of one colour that a mask cuts to shape: the mask's input, and `texture` is the mask
    std::array<f32, 3> glow{};   // that one colour
};
struct MaterialDecision {
    u64                               material{};
    MaterialOutcome                   outcome{MaterialOutcome::Same};
    codecs::ShadersetRowKey           original{};   // the first draw's row; {0,0} when nothing draws it
    codecs::ShadersetRowKey           target{};     // the row it draws with on Quest
    // Each PC row it draws with and the Quest row that takes over; a shader works only in the place it was built for.
    std::vector<std::pair<codecs::ShadersetRowKey, codecs::ShadersetRowKey>> rows;
    std::vector<u64>                  models;       // that draw it
    std::vector<ShownPicture>         pictures;     // one per input the stand-in shows
    std::vector<std::string>          lost_slots;   // "glow map (input 0x...)": a PC picture no slot shows, bumps apart
    bool                              loses_bumps{};   // so are its normal and surface maps
    std::vector<std::string>          plain_slots;  // a slot no PC picture fills, which a neutral one does
    std::vector<std::string>          differences;  // how else it looks unlike the PC material, for the report
    u16                               material_type{}, blend_mode{};   // written to the stand-in: the PC ones where its shader can
    u64                               template_material{};   // the Quest-capable stock material it becomes
    std::array<f32, 3>                glow_tint{1, 1, 1};   // the vertex colour its PC shader tints the glow with, which no Quest stand-in reads
    f32                               glow_strength{1.f};    // of a stand-in that adds its light where the PC material covers with it
    f32                               opacity{1.f};         // of a stand-in that covers by a number what the PC material shows by a picture
    u64                               scene_copy{};          // the copy that mesh lists (the level's own and a minimap's) draw with; 0: they share this one
};

// An object a script writes a material parameter on (a goal flash's listed objects), by the material it wears.
struct ScriptObjectRow {
    u64         material{};
    std::string name;
};

using TextureBinding = std::pair<u64, u64>;   // input name, texture

struct MaterialStepInputs {
    const QuestMaterialCapability* capability{};
    const QuestMaterialLayouts*    layouts{};   // Q6: the Quest shaderset reflection
    codecs::VsInputsOf             vs_inputs;   // the rows' VS input signatures (the shaderset files are shared)
    // Every draw of every model that uses the material, each with the row it draws with now; empty when nothing
    // draws it.
    std::function<std::span<const codecs::DrawVertexLayout>(u64 material)> draws_of;
    // The textures a PC row binds by itself, by input. Many PC materials name no texture and leave them all to the row,
    // which the Quest material then has to name. Unset: only the material's own textures are carried.
    std::function<std::span<const TextureBinding>(const codecs::ShadersetRowKey&)> row_textures;
    std::function<DrawSite(u64 shaderset)> site_of;   // the place a shaderset is built for; unset: one place for all
    std::function<bool(const codecs::ShadersetRowKey&, platform::Platform)> baked_light;   // does the row read the lightmap; unset: none does
    // Does the row's shader read the instance buffers? Only placed models have them, and all of those do: the Quest game
    // crashes on any other draw with such a shader. Unset, or nullopt for a shader that can't be read: anything goes.
    std::function<std::optional<bool>(const codecs::ShadersetRowKey&, platform::Platform)> instanced;
    // The draws of the level being exported, when draws_of has those of every stock level: they choose no stand-in, as the
    // map's other levels must choose the same one, but each of their rows gets a Quest row. Unset: draws_of.
    std::function<std::span<const codecs::DrawVertexLayout>(u64)> level_draws_of;
    // The pictures the Quest shader of a row shows, by input. A Quest material also names inputs its shader leaves out.
    // Unset: every input the material names.
    std::function<std::span<const u64>(const codecs::ShadersetRowKey&)> quest_pictures;
    // The vertex elements of a mesh Quest draws with the row, for a row vs_inputs cannot read (Quest alone has it).
    std::function<std::span<const codecs::MeshVertexElement>(const codecs::ShadersetRowKey&)> quest_elements;
    std::vector<MaterialDecision>* decisions{};   // out, one per material row, for the draw-row switch
    std::span<const ScriptObjectRow> script_objects;   // a fallback material names these as left out of the flash
    // Does the PC shader of a row read this input? A PC material can name a picture its shader never shows, and a Quest
    // shader would show it: a white glow, for one.
    // Only the pictures it does read are carried. Unset: all of them.
    std::function<bool(const codecs::ShadersetRowKey&, u64 input)> reads_picture;
    // Is this PC texture one colour all over? As a glow it shows nothing but its mask, so without one the whole surface glows.
    std::function<bool(u64 texture)> one_colour;
    // The mean light of this PC picture, nullopt when it can't be read. Unset: no glow counts as brighter than its surface.
    std::function<std::optional<std::array<f32, 3>>(u64 texture)> mean_colour;
};

// The Quest row for a PC row of a material Quest has too, which keeps its Quest bytes: one of `quest`, the rows the
// stock Quest levels draw it with, built for the same place. When there is none it borrows another material's, first one
// with the same constants.
struct QuestRowPick {
    codecs::ShadersetRowKey row;
    u64                     borrowed_from{};   // the other material; 0 for a row of its own
};
std::optional<QuestRowPick> quest_row_for(const DrawRow& pc, std::span<const DrawRow> quest, std::span<const u8> pc_bytes, const MaterialStepInputs&);

// The step one PC material takes and the row it lands on, without writing it.
Result<MaterialDecision> decide_material(u64 material, std::span<const u8> pc_bytes, const MaterialStepInputs&);

// Does a mesh list draw this PC row, and not a model? A level's own meshes and a minimap's are such lists.
bool drawn_by_mesh_list(const MaterialStepInputs&, const codecs::ShadersetRowKey& pc_row);

// The decision for the copy `scene_copy` names. Models and mesh lists need different shaders, and few Quest materials have both.
Result<MaterialDecision> decide_scene_copy(u64 material, std::span<const u8> pc_bytes, const MaterialStepInputs&);

// The decision for a copy of a material Quest has too, for these draws alone: Quest has no shader of its own for them.
Result<MaterialDecision> decide_place_copy(u64 material, std::span<const u8> pc_bytes, std::span<const codecs::DrawVertexLayout> draws, const MaterialStepInputs&);

// What the decision loses, in the report's words.
std::string pictures_text(const MaterialDecision&);

// The CGMaterialResourceAndroid bytes for a decision.
Result<std::vector<u8>> quest_material_bytes(std::span<const u8> pc_bytes, const MaterialDecision&, const MaterialStepInputs&);

std::unique_ptr<StepRule> make_material_rule(MaterialStepInputs, std::string subject);

Status run_material_steps(EmitGroup&, const EmitContext&, ConversionReport&, const MaterialStepInputs&, std::string_view subject);

}  // namespace echo::quest
