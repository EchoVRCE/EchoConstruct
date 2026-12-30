#pragma once
#include <imgui.h>

#include <optional>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui {
class EditorController;
}

namespace echo::shell {

struct Shell;

inline constexpr const char* kMaterialPayload = "EC_MATERIAL";  // ImGui payload: ResourceId (u32), set by material tiles
// A game material has no ResourceId until the map holds it, so its rows carry the stock key instead.
inline constexpr const char* kStockMaterialPayload = "EC_STOCK_MATERIAL";   // ImGui payload: u64 game material key
inline constexpr const char* kTilePayload = "EC_LIBRARY_TILE";   // ImGui payload: a Library tile's key; library_part.cpp has the tile
void draw_material_drop_popup(Shell&);   // "Which part?" chooser; W4-MENUS calls it once per frame beside the other popups
// The whole target in one call, for the viewport's BeginDragDropTarget block: accepts every material payload
// (this file's two and material_list's kCustomMaterialPayload) and hands a delivery to drop_material_at.
// `viewport_pixel` is the cursor in the viewport image's pixels, as the click pick takes it.
bool accept_material_drop_target(Shell&, ImVec2 viewport_pixel);

// The Shell-free half, which import6_tests drives.
struct DroppedMaterial {
    u64                       key{};        // what a slot draws once it takes this material
    std::optional<ResourceId> resource;     // a Document material; none: the game material `key`
};
// None: the map no longer holds that material.
std::optional<DroppedMaterial> dropped_material(const ui::EditorController&, std::optional<ResourceId>);
std::optional<DroppedMaterial> dropped_material(const ui::EditorController&, const ImGuiPayload&);

// Inside the BeginDragDropTarget of a part's material: the card or Library tile let go there. None: nothing was.
const ImGuiPayload* accept_part_drop();

struct ObjectHit {
    ActorId            actor{};   // none: it is in another level
    std::optional<u32> part;      // of prop_material_slots, when one part alone is there
};
std::optional<ObjectHit> object_at(Shell&, ImVec2 viewport_pixel);   // what a click there would pick
// The object and part under the pixel get the material, or a message says why not. For a drag and for a click alike.
void drop_material_at(Shell&, const std::optional<DroppedMaterial>&, ImVec2 viewport_pixel);
// An imported model's material dropped on something else gives its picture. Asks for the part when it is not known.
void drop_material_on(Shell&, const ObjectHit&, const DroppedMaterial&);

struct DropChoice {
    u32         slot{};
    std::string slot_name;       // the game material the slot was made with
    std::string material_name;   // what it draws now
};
std::vector<DropChoice> drop_choices(const ui::EditorController&, ActorId);

struct DropOutcome {
    enum class Kind : u8 { Assigned, Unchanged, ChoosePart, Refused };
    Kind                    kind{Kind::Refused};
    std::vector<DropChoice> choices;   // ChoosePart: one per slot
    std::string             message;   // Refused: the reason, as the toast shows it
};
// `hit_slot`: the part under the cursor, when the pick names one. Assigns, or asks which part; one undo entry.
DropOutcome drop_material(ui::EditorController&, ActorId, const DroppedMaterial&, std::optional<u32> hit_slot);
Status      assign_dropped(ui::EditorController&, ActorId, u32 slot, const DroppedMaterial&);

// AlsoFirstPart: a drop on a later part lands on the first part too (material_drop's chosen-part must-fail).
enum class DropMutant : u8 { None, IndexLabels, AlsoFirstPart };
void set_drop_mutant(DropMutant) noexcept;

}  // namespace echo::shell
