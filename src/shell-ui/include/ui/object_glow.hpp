#pragma once
// GOALFLASH-R GF-2: what an object's materials take from a set-material-property node, by name. Feeds the Goal flash
// starter's object picker ("objects with an emissive tint"), its flash rows, and ec_read material.params.

#include <echo/codecs/shader_param_names.hpp>
#include <echo_contracts.hpp>

#include <array>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::ui {

class EditorController;

// data/materials/emissive_params.tsv beside the editor, loaded once; empty words when unreadable (logged).
const codecs::EmissiveRule& emissive_rule();

struct ObjectMaterialParams {
    u64                              material{};
    std::string                      material_name;   // material_display_name: never a key
    std::vector<codecs::ShaderParam> params;
};
// One entry per material the object draws, in first-draw order.
std::vector<ObjectMaterialParams> object_shader_params(const EditorController&, ActorId);

// An emissive colour parameter (3 or 4 floats): what Set Material Property Color can blink.
bool is_emissive_tint(const codecs::ShaderParam&);

// GOALFLASH-V3 §4.4: how a script reaches an object, from its model component's type (data/scripts/glow_paths.tsv).
// The values are script::ModelPath's (target_sets.hpp), so the starter's rows callback casts one to the other.
enum class ModelPath : u8 { None = 0, Model = 1, InstanceModel = 2, Twin = 3 };
std::string_view model_path_word(ModelPath) noexcept;   // "model", "instance_model", "none", "twin": glow_paths.tsv's words

// data/scripts/glow_paths.tsv: component type -> path, in file order (the first type an actor carries decides).
struct GlowPathRule {
    std::vector<std::pair<u64, ModelPath>> types;   // CsNameHash of the type, its path
};
Result<GlowPathRule> load_glow_paths(const std::filesystem::path& tsv);
const GlowPathRule& glow_paths();   // beside the editor, loaded once; empty (every actor None) when unreadable (logged)

// data/materials/flash_proof.tsv: what has been seen to work, per path and parameter. Display only: it picks the
// picker's sections and their default ticks, and never changes what a row sets.
enum class Proof : u8 { Seen, Stock, Unverified, Unreachable, Unsupported };   // Unsupported: no script node can change it in game (ruling §16)
struct ProofRow {
    std::string path;        // a glow_paths word, "light" or "tint"
    std::string parameter;   // a parameter name, or "*"
    Proof       verdict{};
    std::string section;     // the picker section's name
    std::string says;        // what follows its count
};
struct FlashProofTable {
    std::vector<ProofRow> rows;
    // The row for `parameter` on `path`, else the path's "*" row; nullptr when the table has neither.
    const ProofRow* of(std::string_view path, std::string_view parameter) const;
};
Result<FlashProofTable> load_flash_proof(const std::filesystem::path& tsv);
const FlashProofTable& flash_proof();

struct GlowingObject {
    ActorId                  actor{};
    std::vector<std::string> tints;   // its materials' emissive tint parameters, by name, each once
    bool                     lit{};   // one of those materials glows now (codecs::glows_now)
    ModelPath                path{};
    std::vector<std::string> flash;   // the parameters Goal flash sets on it, by name, each once
    bool                     first{}; // one of them is a flash_first colour (emissive_params.tsv)
};
// The objects among `candidates` drawing a material with an emissive tint or a flash parameter, in candidate order.
std::vector<GlowingObject> glowing_objects(const EditorController&, std::span<const ActorId> candidates);

// One row per (object, drawn material, flash parameter) for the objects whose path is not None, in `objects` order then
// first-draw order. `restore` is that material's authored value of the parameter, its edit applied, LINEAR.
struct FlashRow {
    ActorId            actor{};
    u64                material{};
    u64                parameter{};
    ModelPath          path{};
    std::array<f32, 4> restore{};
    Proof              proof{};
};
std::vector<FlashRow> flash_rows(const EditorController&, std::span<const ActorId> objects);

// The picker's sections over `objects`: one per flash_proof row its objects land on, objects that glow by the law but
// are dark now in one "dark" section. Order: proven sections, unverified ones, unreachable ones, then the dark one.
struct FlashSection {
    std::string      title;        // "Goal lasers: 28 (the stock goal effect does this)": names and counts only
    Proof            proof{};
    bool             tickable{};   // false: listed for honesty, no checkbox
    bool             ticked{};     // its objects' default
    bool             dark{};
    std::vector<u32> objects;      // indices into `objects`
};
inline constexpr std::string_view kUnverifiedHeading = "Not tried in the game yet";
inline constexpr std::string_view kUnverifiedWhy =
    "The engine accepts these, but no change has been seen on screen yet; they add nodes that may do nothing.";
std::vector<FlashSection> flash_sections(std::span<const GlowingObject> objects, std::string_view dark_name);
// "Room lights: ..." from flash_proof.tsv's light row; empty when the table has none.
std::string room_lights_line();

}  // namespace echo::ui
