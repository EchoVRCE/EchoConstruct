#include "material_drop.hpp"
#include "material_surface.hpp"

#include <echo/document-model/document.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/controller.hpp>
#include <ui/object_names.hpp>
#include <ui/material_api.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

// material_drop_tests compiles this file in with the Shell half left out (as material_editor_tests does its view).
#ifndef ECHO_MATERIAL_DROP_CORE_ONLY
#include <imgui_internal.h>

#include <echo/renderer/live_scene.hpp>
#include <ui/transform_gesture.hpp>

#include "frame_hooks.hpp"
#include "gizmo_overlay.hpp"
#include "object_picture.hpp"
#include "shell.hpp"
#include "viewport_tools.hpp"
#include "kit_imgui.hpp"
#endif

namespace echo::shell {
namespace {

using Slot = ui::EditorController::PropMaterialSlot;

DropMutant g_drop_mutant = DropMutant::None;

constexpr const char* kHasItAlready = "That part has this material already.";

Status drop_refused(std::string code, std::string message) {
    return Status({Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

std::string first_message(const Status& s) {
    for (const Diagnostic& d : s.diagnostics()) {
        if (d.severity == Severity::Blocking) return d.message.empty() ? d.code : d.message;
    }
    return "The material was not changed.";
}

// A material's shown name: its Document label, else its game name, else the game material it copies.
std::string material_name(const ui::EditorController& c, std::span<const ui::MaterialSummary> documents, u64 key, u64 copies) {
    for (const ui::MaterialSummary& m : documents) {
        if (m.key != key) continue;
        if (!m.label.empty()) return m.label;
        if (const std::string_view base = c.session().names().lookup(m.base); !base.empty()) return "Copy of " + ui::plain_object_name(base);
    }
    for (const u64 k : {key, copies}) {
        if (const std::string_view name = c.session().names().lookup(k); !name.empty()) return std::string(name);
    }
    return "Unnamed material";
}

// A part of a model several props draw changes on this one alone (make unique), as the card's
// "only the selected" does; a model only this prop draws, or an import's slot, changes in place.
codecs::EditScope drop_scope(const ui::EditorController& c, ActorId actor, const Slot& slot) {
    if (slot.imported) return codecs::EditScope::Everywhere;
    const model::Actor*      dropped = model::find_actor(c.document(), actor);
    const std::optional<u64> drawn   = dropped != nullptr ? importers::static_model_of(*dropped) : std::nullopt;
    if (!drawn) return codecs::EditScope::Everywhere;
    const bool shared = std::ranges::any_of(c.document().actors, [&](const model::Actor& a) {
        return a.id != actor && importers::static_model_of(a) == drawn;
    });
    return shared ? codecs::EditScope::OnlySelected : codecs::EditScope::Everywhere;
}

bool is_material_payload(const ImGuiPayload& p) {
    return p.IsDataType(kMaterialPayload) || p.IsDataType(kStockMaterialPayload) || p.IsDataType(kCustomMaterialPayload);
}

}  // namespace

void set_drop_mutant(DropMutant mutant) noexcept { g_drop_mutant = mutant; }

std::optional<DroppedMaterial> dropped_material(const ui::EditorController& c, std::optional<ResourceId> id) {
    const model::Resource* r = id ? model::find_resource(c.document(), *id) : nullptr;
    if (r == nullptr || (r->kind != model::ResourceKind::Material && r->kind != model::ResourceKind::MaterialEdit)) return std::nullopt;
    return DroppedMaterial{static_cast<u64>(r->name), id};
}

std::optional<DroppedMaterial> dropped_material(const ui::EditorController& c, const ImGuiPayload& p) {
    if (!is_material_payload(p)) return std::nullopt;
    if ((p.IsDataType(kMaterialPayload) || p.IsDataType(kCustomMaterialPayload)) && p.DataSize == sizeof(ResourceId)) {
        ResourceId id{};
        std::memcpy(&id, p.Data, sizeof id);
        return dropped_material(c, id);
    }
    if (p.IsDataType(kStockMaterialPayload) && p.DataSize == sizeof(u64)) {
        u64 key{};
        std::memcpy(&key, p.Data, sizeof key);
        if (key != 0) return DroppedMaterial{key, std::nullopt};
    }
    return std::nullopt;
}

const ImGuiPayload* accept_part_drop() {
    for (const char* type : {kCustomMaterialPayload, kTilePayload})
        if (const ImGuiPayload* dropped = ImGui::AcceptDragDropPayload(type)) return dropped;
    return nullptr;
}

std::vector<DropChoice> drop_choices(const ui::EditorController& c, ActorId actor) {
    const std::vector<Slot> slots = c.prop_material_slots(actor);
    std::vector<DropChoice> out;
    if (slots.empty()) return out;
    const std::vector<ui::MaterialSummary> documents = ui::project_materials(c);
    out.reserve(slots.size());
    for (u32 i = 0; i < slots.size(); ++i) {
        DropChoice choice;
        choice.slot          = i;
        choice.slot_name     = g_drop_mutant == DropMutant::IndexLabels ? "Part " + std::to_string(i + 1)
                                                                         : material_name(c, documents, slots[i].root, slots[i].named);
        choice.material_name = material_name(c, documents, slots[i].material, slots[i].named);
        out.push_back(std::move(choice));
    }
    return out;
}

Status assign_dropped(ui::EditorController& c, ActorId actor, u32 slot, const DroppedMaterial& material) {
    const std::vector<Slot> slots = c.prop_material_slots(actor);
    if (slot >= slots.size()) return drop_refused("UI.DROP.NO_PART", "That part is no longer on the object.");
    if (slots[slot].material == material.key) return {};
    const codecs::EditScope scope = drop_scope(c, actor, slots[slot]);
    if (material.resource) {
        ui::AssignTarget target;
        target.prop = actor;
        target.slot = slot;
        return ui::assign_material(c, std::span(&target, 1), *material.resource, scope);
    }
    const std::array<ActorId, 1> ids{actor};
    if (g_drop_mutant != DropMutant::AlsoFirstPart || slot == 0) return c.swap_prop_material(ids, slot, material.key, scope);
    const bool opened = !c.material_edit_open();
    if (opened) c.begin_material_edit();
    Status assigned = c.swap_prop_material(ids, slot, material.key, scope);
    if (assigned.ok()) assigned = c.swap_prop_material(ids, 0, material.key, scope);
    if (opened) c.end_material_edit();
    return assigned;
}

DropOutcome drop_material(ui::EditorController& c, ActorId actor, const DroppedMaterial& material, std::optional<u32> hit_slot) {
    const std::vector<Slot> slots = c.prop_material_slots(actor);
    if (slots.empty()) return {DropOutcome::Kind::Refused, {}, "This object has no material to change. Drop on a prop."};
    if (slots.size() == 1) hit_slot = 0;
    if (!hit_slot || *hit_slot >= slots.size()) return {DropOutcome::Kind::ChoosePart, drop_choices(c, actor), {}};
    if (slots[*hit_slot].material == material.key) return {DropOutcome::Kind::Unchanged, {}, kHasItAlready};
    const Status assigned = assign_dropped(c, actor, *hit_slot, material);
    if (!assigned.ok()) return {DropOutcome::Kind::Refused, {}, first_message(assigned)};
    return {DropOutcome::Kind::Assigned, {}, {}};
}

#ifndef ECHO_MATERIAL_DROP_CORE_ONLY
namespace {

constexpr const char* kChooser = "Which part?##material_drop";

struct PendingDrop {
    ActorId                 actor{};
    DroppedMaterial         material;
    std::vector<DropChoice> choices;
    bool                    open_requested{};
};
PendingDrop g_pending;

// The slot the hit triangle's draw belongs to, when exactly one slot draws that shaderset row. An import's slots count
// its submeshes instead.
std::optional<u32> slot_of_hit(Shell& s, const render::PickHit& hit) {
    if (hit.mesh_row == render::MeshBatch::kNoMeshRow || hit.placement == 0xFFFFFFFFu) return std::nullopt;
    u32 row = render::MeshBatch::kNoShaderSet;
    const std::optional<ResourceId> import = ui::import_mesh_of(s.controller, hit.actor);
    if (import) {
        const Result<std::vector<ui::PartFaces>> part = ui::import_parts_of(s.controller, *import, std::span(&hit.triangle, 1));
        if (!part.has_value()) return std::nullopt;
        row = part.value().front().part;
    } else {
        for (const render::MeshBatch& b : s.renderer->live_scene().group_batches(hit.placement)) {
            if (b.mesh_row == hit.mesh_row && hit.triangle >= b.row_triangle_base && hit.triangle < b.row_triangle_base + b.index_count / 3) {
                row = b.shaderset_index;
                break;
            }
        }
        if (row == render::MeshBatch::kNoShaderSet) return std::nullopt;
    }
    const std::vector<Slot> slots = s.controller.prop_material_slots(hit.actor);
    std::optional<u32> found;
    for (u32 i = 0; i < slots.size(); ++i) {
        if (slots[i].imported != import.has_value() || std::ranges::find(slots[i].rows, row) == slots[i].rows.end()) continue;
        if (found) return std::nullopt;
        found = i;
    }
    return found;
}

}  // namespace

void drop_material_at(Shell& s, const std::optional<DroppedMaterial>& material, ImVec2 viewport_pixel) {
    if (!material) return toast(s, LogLevel::Warning, "That material is no longer in this project.");
    const std::optional<ObjectHit> hit = object_at(s, viewport_pixel);
    if (!hit) return toast(s, LogLevel::Info, "Drop on an object.");
    if (hit->actor == ActorId{}) return toast(s, LogLevel::Info, "That is in another level, read-only. Drop on an object of this level.");
    drop_material_on(s, *hit, *material);
}

std::optional<ObjectHit> object_at(Shell& s, ImVec2 viewport_pixel) {
    if (!s.renderer) return std::nullopt;
    const ViewportView& v = s.viewport;
    const std::optional<render::PickHit> hit =
        ui::pick_hit(*s.renderer, v.camera, viewport_pixel.x, viewport_pixel.y, v.texture_width, v.texture_height,
                     [&s](ActorId id) { return pick_blocked(s, id) || gizmo_pick_skipped(id); });
    if (!hit) return std::nullopt;
    return ObjectHit{hit->actor, hit->actor != ActorId{} ? slot_of_hit(s, *hit) : std::nullopt};
}

void drop_material_on(Shell& s, const ObjectHit& on, const DroppedMaterial& dropped) {
    const model::Resource* resource = dropped.resource ? model::find_resource(s.controller.document(), *dropped.resource) : nullptr;
    const DroppedMaterial  material{resource != nullptr ? static_cast<u64>(resource->name) : dropped.key, dropped.resource};
    // An imported model's own material stays with that model; its picture can go on any object.
    if (!wears(s, on.actor, material.key)) {
        if (std::optional<PictureSource> picture = picture_of_material(s, material.key)) return put_picture_on(s, {on.actor}, on.part, std::move(*picture));
    }
    DropOutcome outcome = drop_material(s.controller, on.actor, material, on.part);
    if (outcome.kind == DropOutcome::Kind::ChoosePart) {
        g_pending = {on.actor, material, std::move(outcome.choices), true};
    } else if (outcome.kind == DropOutcome::Kind::Refused) {
        toast(s, LogLevel::Warning, outcome.message);
    } else if (outcome.kind == DropOutcome::Kind::Unchanged) {
        toast(s, LogLevel::Info, outcome.message);
    }
}

bool accept_material_drop_target(Shell& s, ImVec2 viewport_pixel) {
    for (const char* type : {kMaterialPayload, kStockMaterialPayload, kCustomMaterialPayload}) {
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(type)) {
            drop_material_at(s, dropped_material(s.controller, *p), viewport_pixel);
            return true;
        }
    }
    return false;
}

void draw_material_drop_popup(Shell& s) {
    if (const ImGuiPayload* dragged = ImGui::GetDragDropPayload();
        dragged != nullptr && is_material_payload(*dragged) && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ImGui::ClearDragDrop();
    }
    if (g_pending.open_requested) {
        ImGui::OpenPopup(kChooser);
        g_pending.open_requested = false;
    }
    if (!ImGui::BeginPopup(kChooser)) return;
    kit::TextDisabled("Which part?");
    ImGui::Separator();
    for (const DropChoice& choice : g_pending.choices) {
        ImGui::PushID(static_cast<int>(choice.slot));
        if (kit::Selectable(kit::label(choice.slot_name.c_str()))) {
            const std::vector<Slot> parts = s.controller.prop_material_slots(g_pending.actor);
            const bool   has_it = choice.slot < parts.size() && parts[choice.slot].material == g_pending.material.key;
            const Status assigned = assign_dropped(s.controller, g_pending.actor, choice.slot, g_pending.material);
            if (!assigned.ok()) toast(s, LogLevel::Warning, first_message(assigned));
            else if (has_it) toast(s, LogLevel::Info, kHasItAlready);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        kit::TextDisabled(kit::format("now %s", choice.material_name.c_str()));
        ImGui::PopID();
    }
    ImGui::EndPopup();
}
#endif

}  // namespace echo::shell
