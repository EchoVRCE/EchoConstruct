#include "sound_zones_card.hpp"
#include "object_templates.hpp"
#include <array>
#include <ui/cosmetic_display.hpp>
#include <ui/names.hpp>
#include <ui/object_names.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/inspect_widgets.hpp>
#include <ui/object_ref_picker.hpp>
#include <unordered_map>
#include <memory>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <echo/codecs/surface_grab.hpp>
#include <echo/bakes/colour_sources.hpp>
#include <echo/bakes/script_colour_pick.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/matbvh_resource.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/document-model/physics_tunables.hpp>
#include <echo/renderer/look_constants.hpp>
#include <echo/renderer/material_scene.hpp>

#include <imgui_internal.h>

#include <ui/light_defaults.hpp>
#include <ui/light_groups.hpp>
#include <ui/sun_reach.hpp>

#include "viewport_tools.hpp"
#include "collision_overlay_ui.hpp"
#include "commands.hpp"
#include "gizmo_overlay.hpp"
#include "hierarchy_state.hpp"
#include "light_overlay.hpp"
#include "maps_window.hpp"
#include "panels.hpp"
#include "prefab_ui.hpp"
#include "volumetric_light_ui.hpp"
#include "component_suggestions.hpp"
#include "alloc_counter.hpp"
#include "inspector_bodies.hpp"
#include "inspector_cards.hpp"
#include "inspector_selections.hpp"
#include "feedback_probe.hpp"
#include "frame_hooks.hpp"
#include "guide_panel.hpp"
#include "quest_report_panel.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include <ui/unbaked_imports.hpp>
#include <ui/add_component_list.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/persistence/kept_bakes.hpp>

namespace echo::shell {
namespace {

struct InspectorState {
    u32                                        actor{ui::HierarchyModel::kInvalid};
    u64                                        revision{~0ull};
    std::vector<ui::InspectorRow>              identity;
    std::vector<std::vector<ui::InspectorRow>> components;   // by index into Actor::components
    char                                       name[128]{};
    std::string                                name_seed;   // the shown name the box opened with
    Vec3                                       euler{};      // kept while editing so angles never jump
    bool                                       editing{};    // a transform drag from this panel is live
    Trs                                        edit;
    std::optional<persist::HostStatus>         host;
    int                                        physics_knob{-1};   // the physics value being dragged
    float                                      physics_value{};
    std::optional<codecs::CollisionIndex>      collision;   // null when the level's collision data cannot be read
    std::array<u64, 2>                         collision_of{~u64{0}, 0};   // the document and the state of its resources it was read from
    std::string                                kind;        // the header's kind chip and its tooltip key
    std::string                                kind_tip;
    const char*                                host_label{};
    const char*                                host_tip{};
    std::string                                made_of;
    std::string                                look_material;   // the Look card's material line: the first slot's name, "and N more"
    std::vector<u32>                           owned_lights;
    ui::CosmeticDisplays                       cosmetic;
    std::vector<ui::CosmeticDisplayLine>       cosmetic_lines;
};

enum class Mutant : u8 { None, Flat, NoLookLink };
Mutant g_mutant = Mutant::None;
bool   g_summary_uncached = false;   // --inspector-mutant no-summary-cache
u64    g_summary_calls = 0;
int    g_summaries_shown = 0;   // chips drawn in the current Inspector frame
std::string              g_watched_body;   // card id whose custom body the selftest counts; empty: none
int                      g_body_draws = 0;
bool                     g_body_alloc = false;   // --inspector-mutant body-alloc
std::vector<std::string> g_body_alloc_sink;

// The card ids drawn this frame, for the selftest; ids point at literals or at g_component_cards' strings.
// Only top-level cards count: a card drawn inside a group card is part of that one card.
constexpr int kMaxDrawnCards = 64;
const char*   g_drawn_cards[kMaxDrawnCards]{};
const char*   g_drawn_titles[kMaxDrawnCards]{};
int           g_drawn_count = 0;
const char*   g_last_drawn[kMaxDrawnCards]{};
const char*   g_last_titles[kMaxDrawnCards]{};
int           g_last_count = 0;
int           g_card_depth = 0;

inspector_probe::GroupMutant g_group_mutant = inspector_probe::GroupMutant::None;

// Every Inspector section is a kit card; the guard ends it on every return path.
class CardScope {
public:
    CardScope(const char* id, const char* title, const kit::CardOpts& opts = {}) {
        if (g_card_depth == 0 && g_drawn_count < kMaxDrawnCards) {
            g_drawn_titles[g_drawn_count] = title;
            g_drawn_cards[g_drawn_count++] = id;
        }
        if (g_mutant == Mutant::Flat) {
            kit::TextUnformatted(kit::text(title));
            return;
        }
        carded_ = true;
        ++g_card_depth;
        // From the cursor, before the card: after it the last item may be the ⋯ button, or nothing when the card is
        // out of sight. x = 70 lands on the title, clear of the chips and ⋯.
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ui::inspect::remember_section_header(id, at.x + px(70), at.y + px(kit::size::card_header_h) * 0.5f);
        open_ = kit::BeginCard(ui::shown_text(id), ui::shown_text(title), opts);
    }
    ~CardScope() {
        if (!carded_) return;
        kit::EndCard();
        --g_card_depth;
    }
    CardScope(const CardScope&) = delete;
    CardScope& operator=(const CardScope&) = delete;

    explicit operator bool() const { return open_; }
    bool carded() const { return carded_; }

private:
    bool open_ = true;
    bool carded_ = false;
};

// The Colour section: the sources colour_sources names, and a picker edit waiting for its gesture to end.
struct PendingColour {
    std::vector<ActorId> ids;
    bakes::ColourSource  source;
    std::size_t          row{};
    float                rgb[3]{};        // a prop's own colour: the picker's sRGB
    std::array<f32, 4>   linear{};        // a script colour: the linear colour the gesture has reached
    std::array<f32, 4>   slider_hue{};    // a script colour: the colour the Brightness slider scales
};
std::vector<bakes::ColourSource> g_colour_sources;
std::optional<PendingColour>     g_pending_colour;

InspectorState g_inspector;

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity != Severity::Info) log(s, d.severity == Severity::Warning ? LogLevel::Warning : LogLevel::Error, d.message);
    }
}

const ui::CosmeticDisplays& cosmetic_displays(Shell& s);

void refresh(Shell& s, const model::Actor& actor) {
    g_inspector.actor = s.selected;
    g_inspector.revision = s.shown_revision();
    const std::array<u64, 2> resources{s.controller.document_generation(), s.controller.scene_revision()};
    if (g_inspector.collision_of != resources) {
        Result<codecs::CollisionIndex> collision = codecs::CollisionIndex::build(s.session().document());
        g_inspector.collision = collision.has_value() ? std::optional<codecs::CollisionIndex>(std::move(collision.value()))
                                                      : std::nullopt;
        g_inspector.collision_of = resources;
    }
    g_inspector.identity = ui::inspect_actor(actor, s.session().names());
    g_inspector.host = persist::gameplay_host_status(s.session().document(), actor);
    g_inspector.components.clear();
    for (const model::ComponentInstance& comp : actor.components) {
        g_inspector.components.push_back(ui::inspect_component(comp, s.session().names()));
    }
    g_colour_sources = bakes::colour_sources(s.session().document(), actor.id, [&s](u64 shaderset, std::vector<u8>& out) {
        return s.controller.shaderset_bytes(shaderset, out);
    });
    const ui::OutlineEntry& row = s.outline[s.selected];
    std::snprintf(g_inspector.name, sizeof g_inspector.name, "%s", row.renamed ? row.label.c_str() : "");
    g_inspector.name_seed = g_inspector.name;
    if (!g_inspector.editing) g_inspector.euler = ui::euler_degrees_of(actor.transform.rot);

    const ui::OutlineEntry& entry = s.outline[s.selected];
    g_inspector.kind = ui::actor_kind_name(entry.kind);
    if (entry.mesh_group != 0) g_inspector.kind += "  \xC2\xB7  " + std::string(ui_text("hierarchy.mesh_group")) + " " + std::to_string(entry.mesh_group);
    g_inspector.kind_tip = "kind." + std::string(ui::actor_kind_key(entry.kind));
    g_inspector.host_label = g_inspector.host_tip = nullptr;
    if (const std::optional<persist::HostStatus>& host = g_inspector.host) {
        g_inspector.host_tip = host->disc ? (host->wired      ? "inspector.host.game_disc"
                                             : host->required ? "inspector.host.level_disc"
                                                              : "inspector.host.extra_disc")
                                          : (host->required ? "inspector.host.required" : "inspector.host.copy");
        g_inspector.host_label = ui_text(std::string(g_inspector.host_tip) + ".label");
    }
    g_inspector.made_of.clear();
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system == codecs::actor_extras_system()) continue;
        if (!g_inspector.made_of.empty()) g_inspector.made_of += ", ";
        g_inspector.made_of += ui::component_display_name(comp);
    }
    g_inspector.look_material.clear();
    if (const std::vector<ui::EditorController::PropMaterialSlot> slots = s.controller.prop_material_slots(actor.id); !slots.empty()) {
        g_inspector.look_material = ui::plain_stored_name(ui::display_symbol(s.session().names(), slots.front().named), s.session().names());
        if (slots.size() > 1) g_inspector.look_material += " and " + std::to_string(slots.size() - 1) + " more";
    }
    g_inspector.owned_lights = ui::owned_light_rows(s.session().document(), actor.id);
    const u64 nodeid = static_cast<u64>(actor.nodeid);
    g_inspector.cosmetic = ui::displays_with_picks(cosmetic_displays(s), nodeid, ui::slot_edits_of(actor), ui::customization_edits_of(actor));
    g_inspector.cosmetic_lines = ui::cosmetic_display_lines(g_inspector.cosmetic, nodeid,
                                                            [&s](u64 hash) { return ui::display_symbol(s.session().names(), &s.controller.document(), hash); });
}

void field_label(const char* text, std::string_view tooltip_key = {}) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_dim), kit::format("%s", text));
    if (!tooltip_key.empty()) item_tooltip(tooltip_key);
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
}

// Where a drag in the map holds the object now. The document has its new place only once the drag ends.
std::optional<Trs> held_pose(Shell& s, const model::Actor& actor) {
    static const ui::EditorController* watched = nullptr;
    static ActorId                     shown;
    static std::optional<Trs>          held;
    if (std::exchange(shown, actor.id) != actor.id || !s.controller.previewing(actor.id)) held.reset();
    if (std::exchange(watched, &s.controller) != &s.controller) {
        s.controller.on_preview([](ActorId id, const Trs& at) {
            if (id == shown) held = at;
        });
    }
    return held;
}

// Position, rotation and scale edit through the same preview-then-commit path as the gizmo, so a
// parent's children follow it (A13) and one drag is one undo step.
void transform_row(Shell& s, const model::Actor& actor, const char* label, int which, std::string_view key) {
    const std::optional<Trs> held = g_inspector.editing ? g_inspector.edit : held_pose(s, actor);
    const Trs&               shown = held ? *held : actor.transform;
    const Vec3               angles = held && !g_inspector.editing ? ui::euler_degrees_of(shown.rot) : g_inspector.euler;
    Vec3                     value = which == 0 ? shown.pos : which == 1 ? angles : shown.scale;
    const float speed = which == 0 ? 0.05f : which == 1 ? 0.5f : 0.01f;
    field_label(label, key);
    ImGui::PushID(which);
    const bool changed = [&] {
        const MonoFont mono;
        return kit::DragFloat3(kit::label("##v"), &value.x, speed, 0.f, 0.f, kit::opt_text(which == 1 ? "%.1f" : "%.3f"));
    }();
    ImGui::PopID();
    if (changed) {
        if (!g_inspector.editing) {
            s.controller.begin_transform_preview(std::span<const ActorId>(&actor.id, 1));
            g_inspector.edit = actor.transform;
            g_inspector.editing = true;
        }
        if (which == 0) g_inspector.edit.pos = value;
        if (which == 1) {
            g_inspector.euler = value;
            g_inspector.edit.rot = ui::quat_from_euler_degrees(value);
        }
        if (which == 2) g_inspector.edit.scale = value;
        s.controller.preview_transform(actor.id, g_inspector.edit);
    }
    if (g_inspector.editing && ImGui::IsItemDeactivated()) {
        g_inspector.editing = false;
        report(s, s.controller.commit_transform());
    }
}

void section_header(const char* text) {
    ImGui::Spacing();
    kit::SubHeading(ui::shown_text(text));
}

bool begin_fields(const char* id) {
    return ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX);
}

void setup_columns() {
    kit::TableSetupColumn(kit::label("Field"), ImGuiTableColumnFlags_WidthStretch, 0.34f);
    kit::TableSetupColumn(kit::label("Value"), ImGuiTableColumnFlags_WidthStretch, 0.66f);
}

void draw_name(Shell& s, const model::Actor& actor, bool locked) {
    ImGui::SetNextItemWidth(-FLT_MIN);
    // Locked: read-only rather than disabled, so the name can still be selected and copied.
    if (locked) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    // A stock object has no name of its own: the box shows the one the Scene list gives it.
    const bool typed = kit::CommitText(kit::label("##name"), g_inspector.name, sizeof g_inspector.name,
                                       kit::opt_text(s.outline[s.selected].label.c_str()),
                                       locked ? ImGuiInputTextFlags_ReadOnly : ImGuiInputTextFlags_None);
    if (locked) ImGui::PopStyleColor();
    item_tooltip("inspector.name");
    // An untouched minted copy shows its real name; leaving it as it was must not rewrite its identity.
    if (typed && !locked && g_inspector.name_seed != g_inspector.name) report(s, s.controller.rename_actor(actor.id, g_inspector.name));

    kit::Chip(ui::shown_text(g_inspector.kind.c_str()));
    item_tooltip(g_inspector.kind_tip);
    if (g_inspector.host_label != nullptr) {
        ImGui::SameLine();
        kit::Chip(ui::shown_text(g_inspector.host_label), g_inspector.host->required ? kit::Tone::Warn : kit::Tone::Info);
        item_tooltip(g_inspector.host_tip);
    }
    if (actor_hidden(s, actor.id)) {
        ImGui::SameLine();
        kit::Chip(ICON_LC_EYE_OFF " Hidden", kit::Tone::Warn);
    }
    if (locked) {
        ImGui::SameLine();
        kit::Chip(ICON_LC_LOCK " Locked", kit::Tone::Warn);
    }
    const std::size_t selected = s.controller.selection().size();
    if (selected > 1) {
        ImGui::SameLine();
        kit::ChipF(kit::Tone::Info, "%zu %s", selected, ui_text("inspector.multi"));
    }
}

// The Hierarchy card, folded into one header line (INS-08): "Parent: X · N children".
void draw_hierarchy_line(Shell& s, const model::Actor& actor) {
    const ui::HierarchyModel& tree = s.session().hierarchy();
    const u32 parent = actor.parent ? tree.index_of(*actor.parent) : ui::HierarchyModel::kInvalid;
    const std::size_t children = tree.children(s.selected).size();
    char              children_text[48];
    std::snprintf(children_text, sizeof children_text, "\xC2\xB7 %zu %s", children, children == 1 ? "child" : "children");
    const float children_w = ImGui::CalcTextSize(children_text).x;
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_dim), "Parent:");
    item_tooltip("inspector.parent");
    ImGui::SameLine();
    if (parent != ui::HierarchyModel::kInvalid) {
        const char*  name = s.outline[parent].label.c_str();
        const float  room = ImGui::GetContentRegionAvail().x - children_w - ImGui::GetStyle().ItemSpacing.x * 2.f;
        const ImVec2 text = ImGui::CalcTextSize(name);
        if (kit::Selectable(kit::label(s.outline[parent].label.c_str()), false, ImGuiSelectableFlags_None, ImVec2(std::clamp(text.x, 1.f, std::max(room, px(40))), text.y))) select_actor(s, parent);
        if (text.x > room) kit::SetItemTooltip([&] { return kit::format("%s", name); });
    } else {
        kit::TextDisabled(kit::format("%s", ui_text("inspector.parent.none")));
    }
    ImGui::SameLine();
    kit::TextColored(to_vec4(tok::text_dim), kit::format("%s", children_text));
}

void draw_components_summary() {
    if (g_inspector.made_of.empty()) {
        kit::TextColored(to_vec4(tok::text_dim), kit::format("%s", ui_text("inspector.components.none")));
    } else {
        copyable_wrapped("##components", g_inspector.made_of, tok::text_dim);
    }
}

void draw_value_row(Shell& s, const model::Actor& actor, const ui::InspectorRow& row, int component, bool locked) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(row.named ? tok::text_dim : tok::text_disabled), kit::format("%s", row.label.c_str()));
    ImGui::TableSetColumnIndex(1);
    const MonoFont mono;
    if (row.editable && !locked) {
        char text[256];
        std::snprintf(text, sizeof text, "%s", row.value.c_str());
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::PushID(static_cast<int>(row.field));
        if (kit::CommitText(kit::label("##value"), text, sizeof text)) {
            report(s, s.controller.commit_inspector_text(row, text, actor.id, component));
        }
        ImGui::PopID();
        item_tooltip("inspector.field.edit");
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::PushID(static_cast<int>(row.field));
        copyable_text("##value", row.value);
        ImGui::PopID();
    }
}

// One open friendly card per (actor, component), kept across frames so a drag's staged values survive.
ui::inspect::EditContextHost& card_for(Shell& s, std::span<const ActorId> targets, int component_index, bool locked) {
    struct Card {
        std::vector<ActorId>                          targets;
        int                                           component_index;
        bool                                          locked;
        std::unique_ptr<ui::inspect::EditContextHost> host;
    };
    static std::vector<Card> cards;
    std::erase_if(cards, [&](const Card& c) {
        return !std::ranges::equal(c.targets, targets) || (c.component_index == component_index && c.locked != locked);
    });
    for (Card& c : cards) {
        if (c.component_index == component_index) return *c.host;
    }
    cards.push_back({{targets.begin(), targets.end()}, component_index, locked,
                     std::make_unique<ui::inspect::EditContextHost>(s.controller, targets, component_index, locked)});
    return *cards.back().host;
}

// The same for the actor sections: one context per (targets, section), so a frame builds none.
ui::inspect::ActorContextHost& section_context_for(Shell& s, std::span<const ActorId> targets, const ui::inspect::ActorSection* section,
                                                   bool locked) {
    struct Section {
        std::vector<ActorId>                           targets;
        const ui::inspect::ActorSection*               section;
        bool                                           locked;
        std::unique_ptr<ui::inspect::ActorContextHost> host;
    };
    static std::vector<Section> hosts;
    std::erase_if(hosts, [&](const Section& h) { return !std::ranges::equal(h.targets, targets) || (h.section == section && h.locked != locked); });
    for (Section& h : hosts) {
        if (h.section == section) return *h.host;
    }
    hosts.push_back({{targets.begin(), targets.end()}, section, locked, std::make_unique<ui::inspect::ActorContextHost>(s.controller, targets, locked)});
    return *hosts.back().host;
}

// Primary first, then the rest of the selection: friendly cards edit every target with the same component.
bool targets_match(std::span<const ActorId> targets, ActorId lead, std::span<const ActorId> selection) {
    if (targets.empty() || targets.front() != lead) return false;
    std::size_t at = 1;
    for (const ActorId id : selection) {
        if (id == lead) continue;
        if (at == targets.size() || targets[at] != id) return false;
        ++at;
    }
    return at == targets.size();
}

void fill_targets(std::vector<ActorId>& targets, ActorId lead, std::span<const ActorId> selection) {
    targets.assign(1, lead);
    for (const ActorId id : selection) {
        if (id != lead) targets.push_back(id);
    }
}

// Unity-style Add Component / Remove Component. Refusals come back from the controller in plain language.
struct ComponentChange {
    char        filter[64] = {};
    bool        open_add = false;
    bool        focus_filter = false;
    bool        was_searching = false;
    std::optional<std::string>            sections_filter;   // the search the sections were built for; reset per open
    std::vector<ui::AddComponentSection>  sections;
    std::string refusal;           // "Cannot change components": an error banner until dismissed
    std::string removed_toast;     // the last removal's toast text ("Removed <component>."), for the selftest
    std::string removed_label;     // its undo label: the toast's Undo runs only while that step is on top
};
ComponentChange g_component_change;

// Copy values / Paste values: one component's stored values, pasted onto a component of the same type.
struct CopiedValues {
    std::optional<model::ComponentInstance> values;
    std::string                             other_type;   // the refusal shown for every other type
};
CopiedValues g_copied;

std::string lowered(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

void refuse_with(const Status& status) {
    g_component_change.refusal = "That did not change anything.";
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity == Severity::Blocking) {
            g_component_change.refusal = d.message;
            break;
        }
    }
}

void undo_removal_if_on_top(Shell& s, const std::string& label) {
    if (s.controller.undo_label() != label) {
        toast(s, LogLevel::Warning, "Not undone: other edits came after the removal. Undo steps back through them.");
        return;
    }
    run_command(s, Command::Undo);
}

// A card stands for the same part of every selected object: the nth of its type. Locked objects are left out.
struct SameCard {
    ActorId actor{};
    int     index{};
};
std::vector<SameCard> same_cards(Shell& s, const model::Actor& actor, int index) {
    std::vector<SameCard> out{{actor.id, index}};
    if (index < 0 || static_cast<std::size_t>(index) >= actor.components.size()) return out;
    const CsNameHash system = actor.components[static_cast<std::size_t>(index)].system;
    const auto       nth = std::count_if(actor.components.begin(), actor.components.begin() + index, [&](const auto& c) { return c.system == system; });
    for (const ActorId id : s.controller.selection().actors()) {
        const model::Actor* other = id == actor.id || actor_locked(s, id) ? nullptr : s.session().commands().editor().actor(id);
        if (other == nullptr) continue;
        auto before = nth;
        for (std::size_t i = 0; i < other->components.size(); ++i) {
            if (other->components[i].system != system || before-- != 0) continue;
            out.push_back({id, static_cast<int>(i)});
            break;
        }
    }
    return out;
}

// Runs `change` on each of them as one undo step and returns how many it changed. The banner says why one refused.
std::size_t change_same_cards(Shell& s, const model::Actor& actor, int index, const std::string& label,
                              const std::function<Status(const model::Actor&, int)>& change) {
    const std::vector<SameCard>   cards = same_cards(s, actor, index);
    std::optional<ui::BatchScope> step;
    if (cards.size() > 1) step.emplace(s.controller, label, false);
    std::size_t           changed = 0;
    std::optional<Status> refused;
    for (const SameCard& card : cards) {
        const model::Actor* now = s.session().commands().editor().actor(card.actor);
        if (now == nullptr) continue;
        const Status status = change(*now, card.index);
        report(s, status);
        if (status.ok()) ++changed;
        else if (!refused) refused = status;
    }
    if (step) step->commit();
    if (refused) {
        refuse_with(*refused);
        if (cards.size() > 1) g_component_change.refusal = std::to_string(cards.size() - changed) + " of " + std::to_string(cards.size()) + " objects did not change. " + g_component_change.refusal;
    }
    return changed;
}

bool remove_component_now(Shell& s, const model::Actor& actor, int index, const std::string& title) {
    const std::string label = "Remove " + title;
    const std::size_t removed = change_same_cards(s, actor, index, label, [&](const model::Actor& on, int at) { return s.controller.remove_component(on.id, at, label); });
    if (removed == 0) return false;
    ComponentChange& c = g_component_change;
    c.removed_toast = "Removed " + title + (removed == 1 ? std::string(".") : " from " + std::to_string(removed) + " objects.");
    c.removed_label = label;
    toast(s, LogLevel::Success, c.removed_toast,
          {"Undo", [label = std::move(label)](Shell& shell) { undo_removal_if_on_top(shell, label); }});
    return true;
}

// Reset to defaults: the values a fresh Add Component gives, over this row; its slot and bitmap bit stay.
const char* reset_refusal_for(const model::Actor& actor, int index, bool locked) {
    if (locked) return "This object is locked.";
    if (index < 0 || static_cast<std::size_t>(index) >= actor.components.size()) return "That component is gone.";
    return nullptr;
}

bool has_defaults(const model::Actor& actor, int index) {
    return index >= 0 && static_cast<std::size_t>(index) < actor.components.size()
           && codecs::cr_emitter_for_system(actor.components[static_cast<std::size_t>(index)].system) != nullptr;
}

bool reset_to_defaults(Shell& s, const model::Actor& actor, int index, const std::string& title, bool locked) {
    if (reset_refusal_for(actor, index, locked) != nullptr || !has_defaults(actor, index)) return false;
    const std::string label = "Reset " + title + " to defaults";
    return change_same_cards(s, actor, index, label, [&](const model::Actor& on, int row) {
        model::ComponentInstance next = on.components[static_cast<std::size_t>(row)];
        for (auto& [field, value] : codecs::default_record_fields(*codecs::cr_emitter_for_system(next.system))) {
            const auto at = std::ranges::find_if(next.fields, [&](const auto& f) { return f.first == field; });
            if (at != next.fields.end()) at->second = std::move(value);
            else next.fields.emplace_back(field, std::move(value));
        }
        return s.controller.replace_component(on.id, row, std::move(next), label);
    }) != 0;
}

// Select users: the other objects with a field naming this row (as the remove check's referrers), cached while the
// card's menu is open, so an open menu does not rescan the level every frame.
struct ComponentUsers {
    ActorId              actor{};
    u64                  revision{~0ull};
    int                  index{-1};
    std::vector<ActorId> users;
};
ComponentUsers g_component_users;

const std::vector<ActorId>& users_of(Shell& s, const model::Actor& actor, int index) {
    ComponentUsers& u = g_component_users;
    if (u.actor == actor.id && u.revision == s.doc_revision && u.index == index) return u.users;
    u = {actor.id, s.doc_revision, index, {}};
    if (index < 0 || static_cast<std::size_t>(index) >= actor.components.size()) return u.users;
    const Symbol64 name = actor.components[static_cast<std::size_t>(index)].instance_name;
    for (const model::Actor& other : s.session().document().actors) {
        if (other.id == actor.id) continue;
        const bool refers = std::ranges::any_of(other.components, [&](const model::ComponentInstance& c) {
            return std::ranges::any_of(c.fields, [&](const auto& f) {
                const Symbol64* held = std::get_if<Symbol64>(&f.second.v);
                return held != nullptr && *held == name;
            });
        });
        if (refers) u.users.push_back(other.id);
    }
    return u.users;
}

// Open in Guide: the first guide section whose text names the card's title, else the one about the Inspector.
void open_in_guide(std::string_view title) {
    const GuideDoc& doc = guide_document();
    const auto section_mentioning = [&](std::string_view needle) -> std::string {
        const std::string wanted = lowered(needle);
        for (std::size_t k = 0; k < doc.sections.size(); ++k) {
            const std::size_t end = k + 1 < doc.sections.size() ? doc.sections[k + 1] : doc.blocks.size();
            std::string text = lowered(doc.blocks[doc.sections[k]].heading);
            for (std::size_t b = doc.sections[k] + 1; b < end; ++b) {
                for (const GuideWord& word : doc.blocks[b].words) {
                    text += ' ';
                    text += lowered(word.text);
                }
            }
            if (text.find(wanted) != std::string::npos) return doc.blocks[doc.sections[k]].heading;
        }
        return {};
    };
    std::string heading = section_mentioning(title);
    if (heading.empty()) heading = section_mentioning("Inspector");
    show_guide_section(heading);
}

bool copy_values_of(const model::Actor& actor, int index, const std::string& title) {
    if (index < 0 || static_cast<std::size_t>(index) >= actor.components.size()) return false;
    g_copied.values = actor.components[static_cast<std::size_t>(index)];
    g_copied.other_type = "The copied values are from " + title + ".";
    return true;
}

const char* paste_refusal_for(const model::Actor& actor, int index, bool locked) {
    if (locked) return "This object is locked.";
    if (!g_copied.values) return "Copy values from a component first.";
    if (index < 0 || static_cast<std::size_t>(index) >= actor.components.size()) return "That component is gone.";
    if (actor.components[static_cast<std::size_t>(index)].system != g_copied.values->system) return g_copied.other_type.c_str();
    return nullptr;
}

bool paste_values_into(Shell& s, const model::Actor& actor, int index, const std::string& title, bool locked) {
    if (paste_refusal_for(actor, index, locked) != nullptr) return false;
    const std::string label = "Paste values into " + title;
    return change_same_cards(s, actor, index, label, [&](const model::Actor& on, int row) {
        model::ComponentInstance next = *g_copied.values;
        next.instance_name = on.components[static_cast<std::size_t>(row)].instance_name;
        return s.controller.replace_component(on.id, row, std::move(next), label);
    }) != 0;
}

// The banner above the cards: a refused component change. A removal's Undo is on its toast.
void draw_component_banners() {
    ComponentChange& c = g_component_change;
    if (!c.refusal.empty()) {
        kit::BeginBanner(kit::Tone::Error, ui::shown_text(c.refusal.c_str()));
        if (kit::IconButton("Dismiss", ICON_LC_X)) c.refusal.clear();
        kit::EndBanner();
    }
}

// `ready_made`: a platform comes with a path that works. Object data adds the bare component.
void draw_add_component(Shell& s, const model::Actor& actor, bool locked, const char* label = ICON_LC_PLUS "  Add Component", bool ready_made = false) {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    ComponentChange& c = g_component_change;
    ImGui::Spacing();
    if (kit::Button(ui::shown_text(label), kit::Kind::Secondary, kit::Size::Md, nullptr,
                    ui::shown_text(locked ? "This object is locked." : nullptr))) {
        c.open_add = true;
        c.filter[0] = '\0';
        c.sections_filter.reset();
        c.was_searching = false;
    }
    if (!locked) kit::SetItemTooltip("Make this object do something: play a sound, be a button, run a script.");
    if (c.open_add) {
        ImGui::OpenPopup("##add_component");
        c.focus_filter = true;
        c.open_add = false;
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(px(260), px(120)), ImVec2(px(420), px(360)));
    if (ImGui::BeginPopup("##add_component")) {
        if (c.focus_filter) {
            ImGui::SetKeyboardFocusHere();
            c.focus_filter = false;
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        kit::InputTextWithHint(kit::label("##component_filter"), "Search", c.filter, sizeof c.filter);
        const std::string needle = lowered(c.filter);
        const bool searching = !needle.empty();
        if (c.sections_filter != needle) {
            c.sections = ui::add_component_sections(needle);
            c.sections_filter = needle;
        }
        ImGui::BeginChild("##component_list", ImVec2(0, px(260)));
        bool any = false;
        if (const std::string_view hint = ui::behaviour_hint(needle); !hint.empty()) {
            any = true;
            ImGui::PushTextWrapPos(0.f);
            kit::TextUnformatted(kit::format("%.*s", static_cast<int>(hint.size()), hint.data()));
            ImGui::PopTextWrapPos();
        }
        for (const ui::AddComponentSection& section : c.sections) {
            any = any || !section.items.empty();
            if (section.engine_parts) {
                // Closed on open; forced open while a search runs, and closed again once it is cleared.
                const bool forced = searching || c.was_searching;
                ImGui::SetNextItemOpen(section.starts_open, forced ? ImGuiCond_Always : ImGuiCond_Appearing);
                char header[64];
                std::snprintf(header, sizeof header, "%s (%zu)###engine_parts", section.title.c_str(), section.items.size());
                const bool open = kit::CollapsingHeader(ui::shown_text(header));
                kit::SetItemTooltip([&] { return kit::format("%.*s", static_cast<int>(ui::kEnginePartsWhy.size()), ui::kEnginePartsWhy.data()); });
                if (!open) continue;
                if (!searching) draw_suggested_components(s, actor, [](Shell& sh, const Status& status) { if (!status.ok()) refuse_with(status); report(sh, status); });
            } else {
                kit::SubHeading(ui::shown_text(section.title.c_str()));
            }
            for (const ui::AddableComponent* item : section.items) {
                if (persist::add_component_duplicates(s.controller.document(), actor, item->system)) {
                    kit::Selectable(kit::label(item->name.c_str()), false, kit::EnabledIf{false, "why.list.component_present"});
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
                        kit::SetTooltip(kit::format("This object already has a %s component.", item->name.c_str()));
                    continue;
                }
                ImGui::PushID(item);
                const bool picked = kit::Selectable(kit::label(item->name.c_str()));
                if (section.engine_parts && searching) {
                    ImGui::SameLine();
                    kit::Chip("Advanced");
                }
                ImGui::PopID();
                if (picked && ready_made && item->system == kPlatform) {
                    make_path(s, actor.id);
                    ImGui::CloseCurrentPopup();
                } else if (picked) {
                    const Status status = add_component_with_required(s, actor.id, item->system, "Add " + item->name);
                    if (!status.ok()) refuse_with(status);
                    report(s, status);
                    ImGui::CloseCurrentPopup();
                }
            }
        }
        c.was_searching = searching;
        if (!any) kit::TextDisabled(kit::format("Nothing here matches \"%s\".", c.filter));
        ImGui::EndChild();
        ImGui::EndPopup();
    }
}

// s2.4: one card per component with a friendly editor (in editor order), then automatic cards for Auto types,
// then the registered actor sections. Cards past the fourth start collapsed; open state is kept per type.
// The list, titles and ids are built when the selection or the document changes, never in a steady frame.
struct ComponentCard {
    int                                 index;
    const ui::inspect::ComponentEditor* editor;
    std::string                         icon;
    std::string                         title;
    std::string                         id;   // "<type>#<nth>": persisted open state, section_header_spot
    char                                summary[64]{};
    u64                                 summary_revision{~0ull};
    const ui::inspect::CardGroup*       group{};   // drawn inside this group's card; nullptr: a card of its own
};
// W2-INSPECT: one card per concept (UX-A 3.3). A group card draws its members' cards inside it, unchanged, so
// every row, menu and open state stays where it was. A head is the hand-written body the group absorbed (the
// Physics, Collision and Culling cards).
enum class GroupHead : u8 { None, Physics, Collision, Culling };
enum class GroupSlot : u8 { Behaviour, Physics, End };
struct GroupCard {
    const ui::inspect::CardGroup* group;
    std::string                   id;   // "group#<name>"
    std::string                   title;
    GroupHead                     head{};   // None when the head does not apply to this actor
    std::vector<int>              members;  // indices into ComponentCards::cards, in card order
};
struct SectionCard {
    const ui::inspect::ActorSection* section;
    std::string                      icon;
    std::string                      id;
    std::string                      title;
};
struct ComponentCards {
    ActorId                    actor{};
    u64                        revision{~0ull};
    int                        only_row{-2};
    bool                       locked{};
    std::vector<ActorId>       targets;
    std::vector<ComponentCard> cards;
    std::vector<GroupCard>     groups;
    std::vector<SectionCard>   sections;
    std::string                advanced_only;
    int                        advanced_only_count{};
};
ComponentCards g_component_cards;

GroupHead head_of(std::string_view group) {
    if (group == "Physics") return GroupHead::Physics;
    if (group == "Collision") return GroupHead::Collision;
    if (group == "Visibility & detail") return GroupHead::Culling;
    return GroupHead::None;
}

// The Collision and Culling cards were drawn for every object; Physics only for an object with a body.
bool head_applies(GroupHead head, const model::Actor& actor) {
    return head == GroupHead::Physics ? model::physics::has_body(actor) : head != GroupHead::None;
}

GroupSlot slot_of(std::string_view group) {
    if (group == "Physics" || group == "Collision") return GroupSlot::Physics;
    if (group == "Visibility & detail" || group == "Advanced") return GroupSlot::End;
    return GroupSlot::Behaviour;
}

const char* group_icon(std::string_view group) {
    if (group == "Physics") return ICON_LC_ATOM;
    if (group == "Collision") return ICON_LC_BRICK_WALL;
    if (group == "Interaction") return ICON_LC_HAND;
    if (group == "Volume") return ICON_LC_BOX;
    if (group == "Weapon") return ICON_LC_CROSSHAIR;
    if (group == "Team") return ICON_LC_USERS;
    if (group == "Tags & data") return ICON_LC_TAGS;
    if (group == "Visibility & detail") return ICON_LC_SCAN_EYE;
    return ICON_LC_SETTINGS;
}

// A group draws as one card when it folds, has a head, or holds two or more cards; a lone member of an open group
// keeps its own card. Cards with no friendly editor (auto cards) fold under Advanced.
void group_cards(ComponentCards& c, const model::Actor& actor) {
    const std::span<const ui::inspect::CardGroup> table = ui::inspect::card_groups();
    const auto advanced = std::ranges::find_if(table, [](const ui::inspect::CardGroup& g) { return g.name == "Advanced"; });
    std::vector<GroupCard> buckets;
    buckets.reserve(table.size());
    for (const ui::inspect::CardGroup& group : table) {
        const GroupHead head = head_of(group.name);
        buckets.push_back({&group, "group#" + std::string(group.name), std::string(group.name),
                           head_applies(head, actor) ? head : GroupHead::None, {}});
    }
    if (g_group_mutant != inspector_probe::GroupMutant::NoGroups) {
        for (std::size_t i = 0; i < c.cards.size(); ++i) {
            const ComponentCard& card = c.cards[i];
            const ui::inspect::CardGroup* of = ui::inspect::card_group_of(actor.components[card.index].system);
            if (of == nullptr && card.editor == nullptr && advanced != table.end()) of = &*advanced;
            if (of != nullptr) buckets[static_cast<std::size_t>(of - table.data())].members.push_back(static_cast<int>(i));
        }
    }
    for (GroupCard& g : buckets) {
        if (!(g.group->folded || g.head != GroupHead::None || g.members.size() >= 2)) continue;
        if (g.members.empty() && g.head == GroupHead::None) continue;
        for (int m : g.members) c.cards[static_cast<std::size_t>(m)].group = g.group;
        if (g_group_mutant == inspector_probe::GroupMutant::DropFoldedMembers && g.group->folded) g.members.clear();
        c.groups.push_back(std::move(g));
    }
}

void draw_component_card(Shell&, const model::Actor&, ComponentCard&, bool locked, bool default_open);
void draw_group_card(Shell&, const model::Actor&, bool locked, GroupCard&);
void draw_physics_body(Shell&, const model::Actor&, bool locked, bool plain = false);
void draw_collision_body(Shell&, const model::Actor&, bool locked, bool plain = false);

const ComponentCard* card_at(int component_index) {
    for (const ComponentCard& card : g_component_cards.cards)
        if (card.index == component_index) return &card;
    return nullptr;
}

void build_component_cards(Shell& s, const model::Actor& actor, bool locked, int only_row) {
    ComponentCards& c = g_component_cards;
    c.actor = actor.id;
    c.revision = s.doc_revision;
    c.only_row = only_row;
    c.locked = locked;
    c.cards.clear();
    c.groups.clear();
    c.sections.clear();
    c.advanced_only.clear();
    c.advanced_only_count = 0;
    struct Entry {
        int                                 index;
        const ui::inspect::ComponentEditor* editor;
    };
    std::vector<const ui::inspect::ActorSection*> applying;
    if (only_row < 0) {
        for (const ui::inspect::ActorSection& section : ui::inspect::actor_sections())
            if (section.draw != nullptr && (section.applies == nullptr || section.applies(actor))
                && (section.applies_with == nullptr || section.applies_with(s.controller, actor)))
                applying.push_back(&section);
    }
    const auto claimed = [&](const model::ComponentInstance& comp) {
        return std::ranges::any_of(applying, [&](const ui::inspect::ActorSection* section) { return section->claims != nullptr && section->claims(comp); });
    };
    std::vector<Entry> entries;
    for (std::size_t i = 0; i < actor.components.size(); ++i) {
        const model::ComponentInstance& comp = actor.components[i];
        if (only_row >= 0 && static_cast<int>(i) != only_row) continue;
        if (comp.system == codecs::actor_extras_system() || claimed(comp)) continue;
        if (const ui::inspect::ComponentEditor* editor = ui::inspect::editor_for(comp.system)) {
            entries.push_back({static_cast<int>(i), editor});
        } else if (!ui::inspect::auto_fields(comp.system).empty()) {
            entries.push_back({static_cast<int>(i), nullptr});
        } else {
            if (!c.advanced_only.empty()) c.advanced_only += ", ";
            c.advanced_only += ui::component_display_name(comp);
            ++c.advanced_only_count;
        }
    }
    const auto order = [](const Entry& e) { return e.editor != nullptr ? e.editor->order : 1000; };
    std::stable_sort(entries.begin(), entries.end(), [&](const Entry& a, const Entry& b) { return order(a) < order(b); });
    std::unordered_map<u64, int> seen;   // nth card of a type, so several rows of one type keep separate open states
    for (const Entry& entry : entries) {
        const model::ComponentInstance& comp = actor.components[entry.index];
        const int nth = seen[static_cast<u64>(comp.system)]++;
        ui::inspect::EditContextHost& card = card_for(s, c.targets, entry.index, locked);
        if (!card.sync()) continue;
        ComponentCard out{entry.index, entry.editor, {}, {}, {}};
        out.title = entry.editor == nullptr           ? ui::component_display_name(comp)
                  : entry.editor->title_of != nullptr ? entry.editor->title_of(card)
                                                      : std::string(entry.editor->title);
        if (g_group_mutant != inspector_probe::GroupMutant::DropTitleOverrides)
            if (const std::optional<std::string_view> title = ui::inspect::card_title_override(comp.system)) out.title = *title;
        if (entry.editor != nullptr) out.icon = entry.editor->icon;
        out.id = (entry.editor != nullptr ? std::string(entry.editor->type_name) : ui::component_display_name(comp)) + "#"
               + std::to_string(nth);
        c.cards.push_back(std::move(out));
    }
    for (const ui::inspect::ActorSection* section : applying)
        c.sections.push_back({section, std::string(section->icon), "section#" + std::string(section->title), std::string(section->title)});
}

void draw_card_menu(Shell& s, const model::Actor& actor, const ComponentCard& card, bool locked) {
    if (!kit::BeginCardMenu()) return;
    if (has_defaults(actor, card.index)) {
        const char* reset_refusal = reset_refusal_for(actor, card.index, locked);
        if (kit::MenuItem("Reset to defaults", nullptr, false, kit::enabled_unless(ui::shown_text(reset_refusal)), kit::Tone::Neutral, ui::shown_text(reset_refusal)))
            reset_to_defaults(s, actor, card.index, card.title, locked);
    }
    if (kit::MenuItem("Copy values")) copy_values_of(actor, card.index, card.title);
    const char* refusal = paste_refusal_for(actor, card.index, locked);
    if (kit::MenuItem("Paste values", nullptr, false, kit::enabled_unless(ui::shown_text(refusal)), kit::Tone::Neutral, ui::shown_text(refusal)))
        paste_values_into(s, actor, card.index, card.title, locked);
    const std::vector<ActorId>& users = users_of(s, actor, card.index);
    if (kit::MenuItem("Select what uses this", nullptr, false, kit::EnabledIf{!users.empty(), "why.menu.no_users"}, kit::Tone::Neutral,
                      ui::shown_text(users.empty() ? "Nothing else in the map uses this." : nullptr)))
        s.controller.select(users, ui::SelectMode::Replace);
    if (kit::MenuItem("Open in Guide")) open_in_guide(card.title);
    ImGui::Separator();
    if (kit::MenuItem("Remove", nullptr, false, kit::EnabledIf{!locked, "why.menu.locked"}, kit::Tone::Error, ui::shown_text(locked ? "This object is locked." : nullptr)))
        remove_component_now(s, actor, card.index, card.title);
    kit::EndCardMenu();
}

// Only for a collapsed card on screen, and once per document revision: the chip text lives in the card itself.
bool collapsed_on_screen(const char* card_id, bool default_open) {
    const int state = kit::probe::card_state(card_id);
    if (state == 1 || (state < 0 && default_open)) return false;
    return ImGui::IsRectVisible(ImVec2(ImGui::GetContentRegionAvail().x, px(kit::size::card_header_h)));
}

const char* summary_text(Shell& s, ComponentCard& entry);

const char* card_summary(Shell& s, ComponentCard& entry, bool default_open) {
    if (entry.editor == nullptr || entry.editor->summary == nullptr || !collapsed_on_screen(entry.id.c_str(), default_open)) return nullptr;
    return summary_text(s, entry);
}

// A collapsed group shows its first member's chip.
const char* group_summary(Shell& s, GroupCard& g) {
    if (!collapsed_on_screen(g.id.c_str(), !g.group->folded)) return nullptr;
    for (int m : g.members)
        if (const char* chip = summary_text(s, g_component_cards.cards[static_cast<std::size_t>(m)])) return chip;
    return nullptr;
}

const char* summary_text(Shell& s, ComponentCard& entry) {
    if (entry.editor == nullptr || entry.editor->summary == nullptr) return nullptr;
    if (entry.summary_revision != s.doc_revision || g_summary_uncached) {
        ui::inspect::EditContextHost& host = card_for(s, g_component_cards.targets, entry.index, g_component_cards.locked);
        entry.summary[0] = 0;
        if (host.sync()) entry.editor->summary(host, entry.summary, sizeof entry.summary);
        entry.summary_revision = s.doc_revision;
        ++g_summary_calls;
    }
    if (entry.summary[0] == 0) return nullptr;
    ++g_summaries_shown;
    return entry.summary;
}

struct WatchedCard {
    std::string   id;
    std::uint64_t allocations{};
    int           draws{};
};
WatchedCard g_watched_card;

void sync_component_cards(Shell& s, const model::Actor& actor, bool locked, int only_row) {
    ComponentCards& c = g_component_cards;
    const std::span<const ActorId> selection = only_row >= 0 ? std::span<const ActorId>() : s.controller.selection().actors();
    if (c.actor != actor.id || c.revision != s.doc_revision || c.only_row != only_row || c.locked != locked
        || !targets_match(c.targets, actor.id, selection)) {
        fill_targets(c.targets, actor.id, selection);
        build_component_cards(s, actor, locked, only_row);
        if (only_row < 0) group_cards(c, actor);
    }
}

// only_row >= 0 draws that one row's card and nothing actor-wide: the Inspector of a part pick.
void draw_component_cards(Shell& s, const model::Actor& actor, bool locked, int only_row = -1) {
    sync_component_cards(s, actor, locked, only_row);
    ComponentCards& c = g_component_cards;
    const auto draw_section = [&](const SectionCard& entry) {
        const CardScope card(entry.id.c_str(), entry.title.c_str(),
                             {.icon = ui::shown_text(entry.icon.empty() ? nullptr : entry.icon.c_str()), .default_open = true});
        if (!card) return;
        ImGui::PushID(entry.id.c_str());
        ui::inspect::ActorContextHost& context = section_context_for(s, c.targets, entry.section, locked);
        if (context.sync()) entry.section->draw(context);
        ImGui::PopID();
    };
    // Sections of order 1 or less lead the object (design 3.5: what it needs sits on top).
    if (only_row < 0) {
        refresh_needs_section(s, c.targets);
        for (const SectionCard& entry : c.sections)
            if (entry.section->order <= 1) draw_section(entry);
    }
    int shown = 0;
    for (ComponentCard& entry : c.cards) {
        if (entry.group == nullptr) {
            draw_component_card(s, actor, entry, locked, shown++ < 4);
            continue;
        }
        const int at = static_cast<int>(&entry - c.cards.data());
        for (GroupCard& g : c.groups)
            if (g.group == entry.group && slot_of(g.group->name) == GroupSlot::Behaviour && !g.members.empty() && g.members.front() == at)
                draw_group_card(s, actor, locked, g);
    }
    if (only_row >= 0) return;
    for (const SectionCard& entry : c.sections)
        if (entry.section->order > 1) draw_section(entry);
}

void draw_card_groups(Shell& s, const model::Actor& actor, bool locked, GroupSlot slot) {
    ComponentCards& c = g_component_cards;
    if (c.actor != actor.id || c.only_row >= 0) return;
    for (GroupCard& g : c.groups)
        if (slot_of(g.group->name) == slot) draw_group_card(s, actor, locked, g);
}

void ensure_event_registry(Shell& s) {
    static int refreshed_frame = -1;
    if (refreshed_frame == ImGui::GetFrameCount()) return;
    refresh_event_registry(s);
    refreshed_frame = ImGui::GetFrameCount();
}

void draw_component_rows(Shell&, ComponentCard&, bool locked);

void draw_component_card(Shell& s, const model::Actor& actor, ComponentCard& entry, bool locked, bool default_open) {
    const char* chip = card_summary(s, entry, default_open);
    const CardScope card(entry.id.c_str(), entry.title.c_str(),
                         {.icon = ui::shown_text(entry.icon.empty() ? nullptr : entry.icon.c_str()), .summary = ui::shown_text(chip), .more_menu = true,
                          .default_open = default_open});
    if (card.carded()) draw_card_menu(s, actor, entry, locked);
    if (card) draw_component_rows(s, entry, locked);
}

// The card's rows, without its frame.
void draw_component_rows(Shell& s, ComponentCard& entry, bool locked) {
    ui::inspect::EditContextHost& host = card_for(s, g_component_cards.targets, entry.index, locked);
    if (!host.sync()) return;
    ensure_event_registry(s);
    ImGui::PushID(entry.id.c_str());
    if (entry.editor != nullptr) {
        const std::uint64_t before = alloc_count_peek();
        ui::inspect::draw_card(host, *entry.editor);
        if (!g_watched_card.id.empty() && entry.id == g_watched_card.id) {
            g_watched_card.allocations += alloc_count_peek() - before;
            ++g_watched_card.draws;
        }
        if (entry.editor->draw != nullptr && !host.stale() && !g_watched_body.empty() && entry.id == g_watched_body) {
            ++g_body_draws;
            if (g_body_alloc) g_body_alloc_sink.emplace_back(64, 'x');
        }
    }
    if (const std::optional<ui::inspect::NavTarget> nav = host.take_navigation()) follow_navigation(s, *nav);
    else ui::inspect::draw_auto_card(host);
    ImGui::PopID();
}

void draw_group_head(Shell& s, const model::Actor& actor, bool locked, GroupHead head) {
    switch (head) {
    case GroupHead::Physics: draw_physics_body(s, actor, locked); break;
    case GroupHead::Collision: draw_collision_body(s, actor, locked); break;
    case GroupHead::Culling: draw_visibility_rule_section(s, actor, locked); break;
    case GroupHead::None: break;
    }
}

void draw_group_card(Shell& s, const model::Actor& actor, bool locked, GroupCard& g) {
    ComponentCards& c = g_component_cards;
    const bool   disc = g.head == GroupHead::Physics && model::physics::is_disc(actor);
    const char*  chip = group_summary(s, g);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const CardScope card(g.id.c_str(), g.title.c_str(),
                         {.icon = ui::shown_text(group_icon(g.group->name)), .summary = ui::shown_text(chip),
                          .status = g.head == GroupHead::Physics ? kit::Tone::Accent : kit::Tone::Neutral,
                          .status_text = disc ? ui::UserText("Disc") : nullptr, .default_open = !g.group->folded});
    if (!card) {
        // A member's header is this one while the group is closed: a click there opens the group, then the member.
        for (int m : g.members)
            ui::inspect::remember_section_header(c.cards[static_cast<std::size_t>(m)].id, at.x + px(70),
                                                 at.y + px(kit::size::card_header_h) * 0.5f);
        return;
    }
    draw_group_head(s, actor, locked, g.head);
    for (int m : g.members) draw_component_card(s, actor, c.cards[static_cast<std::size_t>(m)], locked, true);
}

void draw_also_on() {
    if (g_component_cards.advanced_only.empty()) return;
    ImGui::PushTextWrapPos(0.f);
    kit::TextColored(to_vec4(tok::text_disabled), kit::format("Also on this object (under Raw data): %s", g_component_cards.advanced_only.c_str()));
    ImGui::PopTextWrapPos();
}

// The Made of card, folded into a footer line (INS-10): the components with no card, then every component.
void draw_hidden_components() {
    if (!kit::TreeNodeEx(kit::Id("##hidden_components"), ImGuiTreeNodeFlags_None, kit::format("Show hidden components (%d)",
                           g_component_cards.advanced_only_count)))
        return;
    draw_also_on();
    draw_components_summary();
    ImGui::TreePop();
}

// --inspect-mutant no-groups: the cards W2-INSPECT folded away, drawn as they were.
void draw_old_footer_cards(Shell& s, const model::Actor& actor) {
    if (const CardScope card("insp.hierarchy", "Hierarchy", {.icon = ICON_LC_LIST_TREE, .default_open = true}); card)
        draw_hierarchy_line(s, actor);
    if (const CardScope card("insp.made_of", "Made of", {.icon = ICON_LC_PUZZLE, .default_open = true}); card)
        draw_components_summary();
    if (const CardScope card("insp.export", "Export", {.icon = ICON_LC_FILE_OUTPUT, .default_open = true}); card)
        draw_export_mesh_controls(s);
}

void draw_advanced(Shell& s, const model::Actor& actor, bool locked) {
    const ui::OutlineEntry& entry = s.outline[s.selected];
    kit::SubHeading(ICON_LC_FINGERPRINT "  Identity");
    if (begin_fields("##identity")) {
        setup_columns();
        for (const ui::InspectorRow& row : g_inspector.identity) {
            if (row.advanced) draw_value_row(s, actor, row, -1, true);
        }
        field_label("Object id");
        copyable_text("##actor_id", std::to_string(static_cast<u32>(actor.id)));
        field_label("Name from", "inspector.name_source");
        kit::TextUnformatted(kit::text(ui_text(entry.renamed ? "inspector.source.renamed"
                                       : entry.recovered ? "inspector.source.recovered"
                                                         : "inspector.source.generated")));
        if (const u64 asset = ui::actor_model_asset(actor); asset != 0) {
            field_label("Model asset");
            const MonoFont mono;
            copyable_text("##model_asset", ui::display_symbol(s.session().names(), asset));
        }
        ImGui::EndTable();
    }

    kit::SubHeading(ICON_LC_PUZZLE "  Components");
    for (std::size_t i = 0; i < actor.components.size() && i < g_inspector.components.size(); ++i) {
        const model::ComponentInstance& comp = actor.components[i];
        ImGui::PushID(static_cast<int>(i));
        const ui::inspect::ComponentEditor* editor = ui::inspect::editor_for(comp.system);
        const std::string title = editor != nullptr ? std::string(editor->title) : ui::component_display_name(comp);
        if (kit::TreeNodeEx(kit::label(title.c_str()), ImGuiTreeNodeFlags_SpanAvailWidth)) {
            const ui::LayoutBadge badge = ui::layout_badge(comp);
            if (!badge.spec.empty()) {
                kit::TextColored(to_vec4(tok::text_dim), kit::format("%s  %s%s", badge.type_name.c_str(), badge.spec.c_str(),
                                   badge.locked ? "  (layout locked)" : ""));
            }
            if (begin_fields("##fields")) {
                setup_columns();
                for (std::size_t r = 1; r < g_inspector.components[i].size(); ++r) {   // row 0 is the header
                    const ui::InspectorRow& row = g_inspector.components[i][r];
                    // Fields a friendly card edits, and values the game generates, are shown here read-only.
                    const bool covered = ui::inspect::is_covered(comp, row.field)
                                      || (row.named && ui::inspect::is_runtime_only(comp.system, row.label));
                    kit::BeginDisabled(covered, "why.field.covered");
                    draw_value_row(s, actor, row, static_cast<int>(i), locked || covered);
                    kit::EndDisabled();
                }
                ImGui::EndTable();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
}

namespace physics = model::physics;

// A drag previews locally and commits once on release, so one drag is one undo step on every
// selected actor.
void physics_value_row(Shell& s, std::span<const ActorId> ids, std::span<const model::Actor* const> actors,
                       const physics::KnobSpec& spec, bool enabled) {
    std::optional<f32> first;
    bool               mixed = false;
    for (const model::Actor* a : actors) {
        const std::optional<f32> v = physics::knob_value(*a, spec.knob);
        if (!v) continue;
        if (first && *first != *v) mixed = true;
        if (!first) first = v;
    }
    if (!first) return;

    field_label(spec.label.data());
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s", spec.tooltip.data()));
    ImGui::PushID(static_cast<int>(spec.knob));
    const ui::PhysicsStock& stock = s.controller.physics_stock();
    bool differs = false;
    for (const model::Actor* a : actors) {
        const std::optional<f32> now = physics::knob_value(*a, spec.knob);
        const std::optional<f32> was = stock.value(a->nodeid, spec.knob);
        differs = differs || (now && was && *now != *was);
    }
    const float reset_width = differs ? ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x : 0.f;
    ImGui::SetNextItemWidth(-reset_width - FLT_MIN);
    kit::BeginDisabled(!enabled, "why.field.read_only");
    const int knob = static_cast<int>(spec.knob);
    if (spec.flag_bit != 0) {
        bool on = !mixed && *first != 0.f;   // a click on a mixed switch turns every object on
        ImGui::PushItemFlag(ImGuiItemFlags_MixedValue, mixed);
        if (kit::Checkbox(kit::label("##on"), &on)) report(s, s.controller.set_physics(ids, spec.knob, on ? 1.f : 0.f));
        ImGui::PopItemFlag();
    } else if (!enabled && spec.knob == physics::Knob::Mass) {
        // The stored mass is a placeholder while no override is on; the body's own mass applies.
        ImGui::AlignTextToFramePadding();
        kit::TextColored(to_vec4(tok::text_dim), "From the model's physics body");
    } else {
        const bool dragging = g_inspector.physics_knob == knob;
        float shown = dragging ? g_inspector.physics_value : *first;
        const float speed = spec.max <= 1.f ? 0.01f : spec.knob == physics::Knob::Mass ? 0.05f : 1.f;
        // An exclusive minimum starts one displayed step above it, so a drag never lands on a refused value.
        const float lo = spec.min_exclusive ? spec.min + spec.step : spec.min;
        const float hi = std::isfinite(spec.max) ? spec.max : FLT_MAX;
        {
            const MonoFont mono;
            kit::DragFloat(kit::label("##v"), &shown, speed, lo, hi, kit::opt_text(mixed && !dragging ? "(mixed)" : spec.format),
                             ImGuiSliderFlags_AlwaysClamp);
        }
        if (ImGui::IsItemActive()) {
            g_inspector.physics_knob = knob;
            g_inspector.physics_value = shown;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            report(s, s.controller.set_physics(ids, spec.knob, shown));
            g_inspector.physics_knob = -1;
        } else if (dragging && !ImGui::IsItemActive()) {
            g_inspector.physics_knob = -1;
        }
    }
    kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip(kit::format("%s", spec.tooltip.data()));
    }
    if (differs) {
        ImGui::SameLine();
        if (kit::IconButton("Reset to the stock value", ICON_LC_ROTATE_CCW)) report(s, s.controller.reset_physics(ids, spec.knob));
    }
    ImGui::PopID();
}

void yes_no_row(const char* label, bool yes, const char* tooltip) {
    field_label(label);
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(yes ? "Yes" : "No"));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s", tooltip));
}

void grabbable_row(Shell& s, std::span<const ActorId> ids, const model::Actor& actor) {
    field_label("Grabbable");
    bool grabbable = physics::is_grabbable(actor);
    const bool networked = physics::is_networked(actor);
    kit::BeginDisabled(!networked, "why.grab.not_networked");
    if (kit::Checkbox(kit::label("##grabbable"), &grabbable)) report(s, s.controller.set_grabbable(ids, grabbable));
    kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip(kit::format("%s", networked ? "Hands can pick it up and throw it. Turning this off removes the grab "
                                            "components; turning it on copies them from a grabbable object."
                                          : "Only an object shared with every player (Networked) can be grabbed."));
    }
}

// The head of the Physics card group: the object's body, then its physics components' own cards.
void draw_physics_body(Shell& s, const model::Actor& actor, bool locked, bool plain) {
    const bool disc = physics::is_disc(actor);
    // Kept across frames so a steady frame reuses their capacity; the Inspector's actor leads.
    static std::vector<ActorId>             ids;
    static std::vector<const model::Actor*> actors;
    ids.assign(1, actor.id);
    actors.assign(1, &actor);
    for (ActorId id : s.controller.selection().actors()) {
        const model::Actor* a = s.session().commands().editor().actor(id);
        if (a != nullptr && id != actor.id && physics::has_body(*a)) {
            ids.push_back(id);
            actors.push_back(a);
        }
    }

    if (disc) {
        kit::TextColored(to_vec4(tok::accent), ICON_LC_DISC_3 " Disc");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
            kit::SetTooltip("A disc: it carries the Frisbee component. Its bounce, grip and idle reset are "
                              "below; where it starts is its Position in Transform.");
        }
    }
    if (ids.size() > 1) kit::TextColored(to_vec4(tok::info), kit::format("Editing %zu physics objects", ids.size()));

    kit::BeginDisabled(locked, "why.object.locked");
    if (begin_fields("##physics")) {
        setup_columns();
        if (!plain) grabbable_row(s, ids, actor);
        if (!plain) yes_no_row("Networked", physics::is_networked(actor),
                   "Its motion is shared with every player in a match (it has a net-physics component). "
                   "Read-only.");
        for (const physics::KnobSpec& spec : physics::knob_specs()) {
            const bool takes_effect = std::any_of(actors.begin(), actors.end(), [&](const model::Actor* a) {
                return physics::gate_open(*a, spec.knob);
            });
            physics_value_row(s, ids, actors, spec, takes_effect);
        }
        if (disc) {
            field_label("Start position");
            ImGui::AlignTextToFramePadding();
            kit::TextColored(to_vec4(tok::text_dim), "Position, in Transform above");
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                kit::SetTooltip("The disc starts each round where it is placed. The respawn offsets and the "
                                  "grab range are game-wide rules, not part of this object.");
            }
        }
        ImGui::EndTable();
    }

    if (!plain && kit::TreeNode(kit::label("Advanced (raw)"))) {
        ImGui::PushTextWrapPos(0.f);
        kit::TextColored(to_vec4(tok::text_dim), kit::format("%s",
                           "Every stored physics value of this object. Names come from the game's code and most "
                           "are not yet confirmed in game. Edits here apply to this object only."));
        ImGui::PopTextWrapPos();
        for (std::size_t i = 0; i < actor.components.size() && i < g_inspector.components.size(); ++i) {
            const model::ComponentInstance& comp = actor.components[i];
            if (!physics::is_physics_system(comp.system)) continue;
            ImGui::PushID(static_cast<int>(i));
            kit::TextColored(to_vec4(tok::text_dim), kit::format("%s", ui::component_display_name(comp).c_str()));
            if (begin_fields("##raw")) {
                setup_columns();
                for (std::size_t r = 1; r < g_inspector.components[i].size(); ++r) {
                    draw_value_row(s, actor, g_inspector.components[i][r], static_cast<int>(i), locked);
                }
                ImGui::EndTable();
            }
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
    kit::EndDisabled();
}

struct CollisionPresetText {
    codecs::CollisionPreset preset;
    const char*             label;
    const char*             tooltip;
};

// The props line every solid preset shares: the engine's pair check never lets a body
// touch a fixed level surface unless that body's own flags have bit16, and the common prop words lack it.
#define ECHO_PROPS_NOTE                                                                                        \
    "Most loose props pass through every fixed wall and floor, whatever is picked here. The disc does not."

// our notes has the evidence for every word.
constexpr CollisionPresetText kCollisionPresets[] = {
    {codecs::CollisionPreset::BlockAll, "Solid (blocks everything)",
     "Players and the disc are stopped. Bullets, cameras and AI sight hit it, and hands can grab it.\n"
     ECHO_PROPS_NOTE},
    {codecs::CollisionPreset::None, "No collision",
     "Players, the disc, props, bullets and hands all pass through: its collision is left out of the level."},
    {codecs::CollisionPreset::PlayersPass, "Players pass, the rest stops",
     "Players fly through it; the disc bounces off. Bullets, cameras and hands still hit it.\n"
     "Like some walls of the game's lobby.\n" ECHO_PROPS_NOTE},
    {codecs::CollisionPreset::DiscOnly, "Disc only (like the arena's shields)",
     "Only the disc collides with it. Players, hands and bullets pass.\n"
     "On a server bullets stop here too.\n" ECHO_PROPS_NOTE},
    {codecs::CollisionPreset::BlueTeamPasses, "Only the blue team passes",
     "Stops the disc and the orange team, like the barrier at the blue tubes in the arena. Hands, bullets and "
     "players without a team pass.\nOn a server bullets stop here too.\n" ECHO_PROPS_NOTE},
    {codecs::CollisionPreset::OrangeTeamPasses, "Only the orange team passes",
     "Stops the disc and the blue team, like the barrier at the orange tubes in the arena. Hands, bullets and "
     "players without a team pass.\nOn a server bullets stop here too.\n" ECHO_PROPS_NOTE},
    {codecs::CollisionPreset::ShotsOnly, "Bullets only",
     "Stops bullets; players and the disc pass, like the bullet barriers in combat. On an object that never moves, "
     "hands can hold it too: the game can't tell the two apart there."},
    {codecs::CollisionPreset::TeamedPlayersOnly, "Players only (disc passes)",
     "Players on a team (blue or orange) are stopped; the disc passes. A player with no team, such as a "
     "spectator, also passes.\n"
     "The game's own arena uses this for the walls of its launch tubes.\n"
     ECHO_PROPS_NOTE},
    {codecs::CollisionPreset::OverlapGrabbable, "Walk-through, still grabbable",
     "Players, the disc and props pass through it. Hands can still grab it, and bullets, cameras and AI sight "
     "still hit it: the game checks grabs and bullets the same way."},
    {codecs::CollisionPreset::SolidBulletsPass, "Solid, not grabbable",
     "What Make not grabbable sets on a solid surface. Players and the "
     "disc are stopped and can push off it. Bullets, cameras, AI sight and hand grabs pass through it.\n"
     "Nobody has tried yet in the game whether bullets really pass.\n"
     ECHO_PROPS_NOTE},
};

constexpr const char* kCustomLabel = "Custom (type the words)";
constexpr const char* kCustomTooltip =
    "Type the body's flags word, type mask and exclusion mask yourself, in hex. Starts from the current "
    "words.\nExclusion bit 31 set = collide ONLY with the listed types; clear = ignore the listed types. "
    "Type bits: 0 and 2 player, 1 disc and loose props, 6 doors, 11 orange team, 12 blue team, 14 hands, 15 bullets, 19 no team.\n"
    "Bit 19 of the flags also puts it in the raycast tree (grabs, bullets). A word no shipped level uses is "
    "exported with a warning.";

struct CollisionShapeText {
    codecs::CollisionShape shape;
    const char*            label;
    const char*            tooltip;
};

constexpr CollisionShapeText kCollisionShapes[] = {
    {codecs::CollisionShape::Exact, "Exact (every face)",
     "Every face of the model collides, exactly as drawn. The closest fit, and the most triangles."},
    {codecs::CollisionShape::ConvexHull, "Tight wrap",
     "One convex shell around the whole model, like shrink-wrap: very few triangles, but hollows, doorways and "
     "overhangs are filled in. A flat model keeps its faces."},
    {codecs::CollisionShape::Simplified, "Simplified",
     "The model's faces with nearby corners merged (about 5 cm apart on small props, up to 50 cm on big ones): "
     "keeps hollows and openings with far fewer triangles. Thin details can disappear."},
};

const char* shape_label(codecs::CollisionShape shape) {
    for (const CollisionShapeText& t : kCollisionShapes) {
        if (t.shape == shape) return t.label;
    }
    return kCollisionShapes[0].label;
}

const CollisionPresetText* preset_text(codecs::CollisionPreset preset) {
    for (const CollisionPresetText& p : kCollisionPresets) {
        if (p.preset == preset) return &p;
    }
    return nullptr;
}

std::string preset_label(codecs::CollisionPreset preset) {
    if (preset == codecs::CollisionPreset::Custom) return "Custom";
    const CollisionPresetText* text = preset_text(preset);
    return text != nullptr ? text->label : "Custom";
}

struct NamedBit {
    int         bit;
    const char* name;
};

constexpr NamedBit kBodyFlagBits[] = {{12, "solid to bodies"}, {19, "hit by rays (grabs, bullets) and kept in the raycast tree"}};

std::string bit_list(u32 word) {
    if (word == 0) return "no bits";
    std::string out       = std::has_single_bit(word) ? "bit" : "bits";
    const char* separator = " ";
    for (int bit = 0; bit < 32; ++bit) {
        if ((word >> bit & 1u) == 0) continue;
        out += separator + std::to_string(bit);
        separator = ", ";
    }
    return out;
}

std::string filter_text(const codecs::BodyFilter& f) {
    std::string out = "flags " + bit_list(f.flags);
    if (f.type_mask != 0) out += " / type " + bit_list(f.type_mask);
    if (f.exclusion != 0) out += " / exclusion " + bit_list(f.exclusion);
    return out;
}

// What one object's collision is now, in the words the panel shows.
struct CollisionShown {
    std::string                            setting;   // the Collision combo's text
    std::optional<codecs::CollisionPreset> chosen;    // the preset picked on it; nothing when as shipped
    std::vector<codecs::BodyFilter>        filters;   // what the export writes; empty when it writes no solver body
};

CollisionShown shown_collision(const codecs::ActorCollision& c) {
    if (const std::optional<codecs::CollisionPresetSpec> spec = codecs::chosen_collision_spec(*c.component)) {
        CollisionShown out{preset_label(spec->preset), spec->preset, {}};
        if (spec->solver) out.filters.push_back(spec->filter);
        return out;
    }
    const codecs::CollisionPresetSpec& block = *codecs::collision_preset_spec(static_cast<u32>(codecs::CollisionPreset::BlockAll));
    if (c.source == codecs::CollisionSource::Imported || c.source == codecs::CollisionSource::Carried
        || c.source == codecs::CollisionSource::Derived) {
        return {preset_label(codecs::CollisionPreset::BlockAll), std::nullopt, {block.filter}};
    }
    // A stock prop before any edit: its triangles stay in the level's own bodies, in the CBVH.
    if (c.shipped.size() == 1) {
        if (const codecs::CollisionPresetSpec* same = codecs::preset_with_filter(c.shipped[0])) {
            return {"As shipped: " + preset_label(same->preset), std::nullopt, c.shipped};
        }
    }
    return {"As shipped: Custom", std::nullopt, c.shipped};
}

// The words the Custom fields start from: what the object exports now.
codecs::BodyFilter custom_start(const CollisionShown& shown) {
    if (shown.filters.size() == 1) return shown.filters[0];
    return codecs::collision_preset_spec(static_cast<u32>(codecs::CollisionPreset::BlockAll))->filter;
}

std::string surface_label(u64 symbol) {
    for (const codecs::SurfaceType& t : codecs::stock_surface_types()) {
        if (t.symbol == symbol) return t.name.empty() ? "Default (unset)" : std::string(t.name);
    }
    return kit::IdName(symbol);
}

// One word of the Custom words as its 32 bits, as many boxes a line as fit; true on the frame the user flips one.
bool custom_word_row(const char* label, const char* id, u32& word, const char* tooltip, const char* stock_note,
                     std::span<const NamedBit> named = {}) {
    field_label(label);
    bool        flipped = false;
    const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
    const float box = ImGui::GetFrameHeight() + gap + ImGui::CalcTextSize("00").x;
    const int   fit = static_cast<int>((ImGui::GetContentRegionAvail().x + gap) / (box + gap));
    const int   per_line = fit >= 8 ? 8 : fit >= 4 ? 4 : 2;
    ImGui::PushID(id);
    ImGui::BeginGroup();
    for (int bit = 0; bit < 32; ++bit) {
        if (bit % per_line != 0) ImGui::SameLine(0, box + gap - ImGui::GetItemRectSize().x);
        ImGui::PushID(bit);
        bool on = (word >> bit & 1u) != 0;
        if (kit::Checkbox(kit::label(std::to_string(bit).c_str()), &on)) {
            word ^= 1u << bit;
            flipped = true;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
            const auto known = std::find_if(named.begin(), named.end(), [&](const NamedBit& n) { return n.bit == bit; });
            kit::SetTooltip(kit::format("Bit %d%s%s.\n\n%s", bit, known != named.end() ? ": " : "", known != named.end() ? known->name : "", tooltip));
        }
        ImGui::PopID();
    }
    ImGui::EndGroup();
    ImGui::PopID();
    if (stock_note != nullptr) kit::TextDisabled(kit::format("%s", stock_note));
    return flipped;
}

// One switch per group the game tells apart. A named choice sets them all at once.
void matrix_rows(Shell& s, std::span<const ActorId> ids, const CollisionShown& shown) {
    codecs::CollisionMatrix stops;
    if (!shown.filters.empty()) stops = codecs::collision_matrix(codecs::custom_collision_spec(shown.filters[0]));
    struct Row { const char* label; bool codecs::CollisionMatrix::*group; const char* tip; };
    static constexpr Row kRows[] = {
        {"Blue players", &codecs::CollisionMatrix::blue_team, "Players on the blue team."},
        {"Orange players", &codecs::CollisionMatrix::orange_team, "Players on the orange team."},
        {"Players without a team", &codecs::CollisionMatrix::no_team, "Players in a lobby, or watching a match."},
        {"The disc", &codecs::CollisionMatrix::disc, "Discs and loose props. The game treats them alike."},
        {"Hands and bullets", &codecs::CollisionMatrix::hands_and_shots,
         "Hands can hold it, and bullets and cameras hit it. The game looks up both the same way, so they can't be set apart."},
    };
    for (const Row& row : kRows) {
        ImGui::PushID(row.label);
        field_label(&row == kRows ? "What it stops" : "");
        bool on = stops.*row.group;
        if (kit::Checkbox(kit::label("##stops"), &on)) {
            stops.*row.group = on;
            const codecs::CollisionPresetSpec spec = codecs::collision_spec_of(stops);
            report(s, spec.preset == codecs::CollisionPreset::Custom ? s.controller.set_collision_custom(ids, spec.filter) : s.controller.set_collision(ids, spec.preset));
        }
        bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
        ImGui::SameLine();
        kit::TextUnformatted(kit::format("%s", row.label));
        hovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
        if (hovered) kit::SetTooltip(kit::format("%s", row.tip));
        ImGui::PopID();
    }
}

// The Collision card's derived rows, rebuilt only when the document, the collision index or the selection change.
struct CollisionView {
    const model::Document*                doc = nullptr;
    u64                                   edit_revision = 0;
    u64                                   generation = 0;
    u64                                   doc_revision = 0;
    ActorId                               actor{};
    std::vector<ActorId>                  picked;
    std::vector<ActorId>                  ids;
    std::vector<codecs::ActorCollision>   owned;
    std::size_t                           without_shape = 0;
    bool                                  physics_body = false;
    CollisionShown                        lead;
    bool                                  mixed_setting = false, mixed_surface = false, every_surface = true;
    u64                                   triangles = 0, bodies = 0;
    std::size_t                           derived = 0, visible_faces = 0;
    std::optional<codecs::CollisionShape> lead_shape;
    bool                                  mixed_shape = false;
    std::string                           current;
    std::string                           word_text;
    std::string                           surface_shown;
    std::optional<codecs::GrabClass>      grab;   // Mixed when the objects differ
    std::vector<codecs::CollisionPreset>  stops;  // per id, as Details offers it: Custom for a setting of its own
    bool                                  all_grabbable = true;
};
CollisionView g_collision_view;

// Several presets stop the same things: how hands hold a solid surface has its own switch.
codecs::CollisionPreset stops_of(const CollisionShown& shown) {
    using enum codecs::CollisionPreset;
    std::optional<codecs::CollisionPreset> preset = shown.chosen;
    if ((!preset || *preset == Custom) && shown.filters.size() == 1) {
        codecs::BodyFilter held = shown.filters[0];
        const codecs::CollisionPresetSpec* same = codecs::preset_with_filter(held);
        held.flags |= codecs::kChannelBitQueryVisible;
        if (same == nullptr) same = codecs::preset_with_filter(held);
        if (same != nullptr) preset = same->preset;
    }
    if (!preset) return Custom;
    return *preset == SolidBulletsPass ? BlockAll : *preset;
}

const CollisionView& collision_view(Shell& s, const model::Actor& actor, const codecs::CollisionIndex& index) {
    CollisionView&                 v = g_collision_view;
    const model::Document&         doc = s.controller.document();
    const std::span<const ActorId> picked = s.controller.selection().actors();
    if (v.doc == &doc && v.edit_revision == s.controller.edit_revision() && v.generation == s.controller.document_generation()
        && v.doc_revision == s.doc_revision && v.actor == actor.id && std::ranges::equal(v.picked, picked)) {
        return v;
    }
    v = CollisionView{};
    v.doc = &doc;
    v.edit_revision = s.controller.edit_revision();
    v.generation = s.controller.document_generation();
    v.doc_revision = s.doc_revision;
    v.actor = actor.id;
    v.picked.assign(picked.begin(), picked.end());
    const auto consider = [&](const model::Actor& a) {
        codecs::ActorCollision c = index.of(a);
        if (c.source == codecs::CollisionSource::None) {
            ++v.without_shape;
            return;
        }
        v.ids.push_back(a.id);
        v.owned.push_back(std::move(c));
    };
    consider(actor);
    for (ActorId id : picked) {
        const model::Actor* a = s.session().commands().editor().actor(id);
        if (a != nullptr && id != actor.id) consider(*a);
    }
    if (v.owned.empty()) {
        v.physics_body = physics::has_body(actor);
        return v;
    }

    v.lead = shown_collision(v.owned.front());
    std::vector<codecs::BodyFilter> filters;
    for (const codecs::ActorCollision& c : v.owned) {
        v.derived += c.source == codecs::CollisionSource::Derived;
        v.visible_faces += c.source == codecs::CollisionSource::Derived && c.visible_faces;
        const CollisionShown shown = shown_collision(c);
        v.stops.push_back(stops_of(shown));
        v.mixed_setting = v.mixed_setting || shown.setting != v.lead.setting || shown.filters != v.lead.filters;
        for (const codecs::BodyFilter& f : shown.filters) {
            if (std::find(filters.begin(), filters.end(), f) == filters.end()) filters.push_back(f);
        }
        const std::optional<codecs::GrabClass> grab = codecs::actor_grab_class(c);
        v.all_grabbable = v.all_grabbable && grab == codecs::GrabClass::Grabbable;
        v.grab = !v.grab || v.grab == grab ? grab : std::optional{codecs::GrabClass::Mixed};
        v.triangles += c.triangles;
        v.bodies += c.bodies;
        v.every_surface = v.every_surface && c.surface.has_value();
        v.mixed_surface = v.mixed_surface || c.surface != v.owned.front().surface;

        const bool generated = c.source == codecs::CollisionSource::Imported || c.source == codecs::CollisionSource::Carried;
        if (!generated || c.component == nullptr) continue;
        const codecs::CollisionShape shape = codecs::chosen_collision_shape(*c.component);
        v.mixed_shape = v.mixed_shape || (v.lead_shape && *v.lead_shape != shape);
        if (!v.lead_shape) v.lead_shape = shape;
    }
    std::sort(filters.begin(), filters.end());
    v.current = v.mixed_setting ? std::string("Mixed") : v.lead.setting;
    for (const codecs::BodyFilter& f : filters) v.word_text += (v.word_text.empty() ? "" : "; ") + filter_text(f);
    if (v.word_text.empty()) v.word_text = "none (no solver shape)";
    if (filters.size() > 1) v.word_text = "Mixed: " + v.word_text;
    if (v.every_surface) v.surface_shown = v.mixed_surface ? "Mixed" : surface_label(*v.owned.front().surface);
    return v;
}

const char* grab_text(std::optional<codecs::GrabClass> grab) {
    if (!grab) return "No collision";
    switch (*grab) {
        case codecs::GrabClass::Grabbable:   return "Grabbable";
        case codecs::GrabClass::PushOnly:    return "Push off only";
        case codecs::GrabClass::PassThrough: return "Hands pass through";
        case codecs::GrabClass::Mixed:       return "Mixed";
    }
    return "Mixed";
}

// Make grabbable / Make not grabbable: the stock twin of the object's collision word (codecs::plan_grab_edit).
void grab_row(Shell& s, std::span<const ActorId> ids, const CollisionView& view) {
    field_label("Hands");
    kit::TextUnformatted(kit::text(grab_text(view.grab)));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        kit::SetTooltip("Grabbable: hands can hold it and push off. Push off only: players stop against it and can push "
                          "off, but hands slide. Hands pass through: neither.\nView options > What can be grabbed shows the whole level.");
    }
    ImGui::SameLine();
    if (view.all_grabbable) {
        if (kit::Button("Make not grabbable", kit::Kind::Secondary, kit::Size::Sm)) report(s, s.controller.set_surface_grabbable(ids, false));
    } else {
        if (kit::Button("Make grabbable", kit::Kind::Secondary, kit::Size::Sm)) report(s, s.controller.set_surface_grabbable(ids, true));
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        kit::SetTooltip("Switches the collision to the stock word that differs only in grabbing: Solid <-> Solid, not "
                          "grabbable; Walk-through, still grabbable <-> walk-through, not grabbable. One undo step.");
    }
}

void draw_collision_body(Shell& s, const model::Actor& actor, bool locked, bool plain) {
    if (!g_inspector.collision) {
        kit::TextColored(to_vec4(tok::warn), "The level's collision data could not be read.");
        return;
    }
    const CollisionView&                       view = collision_view(s, actor, *g_inspector.collision);
    const std::vector<ActorId>&                ids = view.ids;
    const std::vector<codecs::ActorCollision>& owned = view.owned;
    const std::size_t                          without_shape = view.without_shape;

    if (owned.empty()) {
        if (without_shape > 1) {
            kit::TextWrapped(kit::format("None of the %zu selected objects has a collision shape.", without_shape));
        } else if (view.physics_body) {
            kit::TextWrapped("This object moves, so its collision comes with its model.");
        } else {
            kit::TextWrapped("This object has no collision shape: players, the disc and props pass through it.");
        }
        return;
    }

    const CollisionShown& lead = view.lead;
    const bool            mixed_setting = view.mixed_setting, mixed_surface = view.mixed_surface, every_surface = view.every_surface;
    const u64             triangles = view.triangles, bodies = view.bodies;
    const std::size_t     derived = view.derived, visible_faces = view.visible_faces;

    if (owned.size() > 1) kit::TextColored(to_vec4(tok::info), kit::format("Editing the collision of %zu objects", owned.size()));
    if (without_shape > 0) {
        kit::TextColored(to_vec4(tok::info), kit::format("%zu selected object%s no collision shape and %s not changed", without_shape,
                           without_shape == 1 ? " has" : "s have", without_shape == 1 ? "is" : "are"));
    }
    kit::BeginDisabled(locked, "why.object.locked");
    if (begin_fields("##collision")) {
        setup_columns();
        if (!plain) field_label("Collision");
        if (plain) {
        } else if (kit::BeginCombo(kit::label("##collision_preset"), kit::opt_text(view.current.c_str()))) {
            for (const CollisionPresetText& p : kCollisionPresets) {
                if (!codecs::collision_preset_spec(static_cast<u32>(p.preset))->offered) continue;
                if (kit::Selectable(kit::label(p.label), !mixed_setting && lead.chosen == p.preset)) {
                    report(s, s.controller.set_collision(ids, p.preset));
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s", p.tooltip));
            }
            ImGui::Separator();
            if (kit::Selectable(kit::label(kCustomLabel), !mixed_setting && lead.chosen == codecs::CollisionPreset::Custom)) {
                report(s, s.controller.set_collision_custom(ids, custom_start(lead)));
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s", kCustomTooltip));
            ImGui::EndCombo();
        } else if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
            const CollisionPresetText* text = lead.chosen ? preset_text(*lead.chosen) : nullptr;
            kit::SetTooltip(kit::format("%s\n\nApplies to every collision shape the selected object%s. Undo restores the previous "
                              "setting; \"As shipped\" is what the original level had.",
                              text != nullptr ? text->tooltip : "", owned.size() > 1 ? "s own" : " owns"));
        }

        const bool own_words = !mixed_setting && lead.chosen == codecs::CollisionPreset::Custom && lead.filters.size() == 1;
        if (plain && !own_words) {
            if (lead.filters.size() <= 1) matrix_rows(s, ids, lead);
            field_label("Raw words");
            if (kit::Button("Set it bit by bit...", kit::Kind::Secondary, kit::Size::Sm, "ux2.collision_words")) report(s, s.controller.set_collision_custom(ids, custom_start(lead)));
        }
        if (own_words) {
            matrix_rows(s, ids, lead);
            codecs::BodyFilter edited = lead.filters[0];
            bool flipped = custom_word_row("Flags", "##collision_flags", edited.flags,
                                           "The body flags word. Bit 12 = solid to bodies, bit 19 = hit by rays "
                                           "(grabs, bullets) and kept in the raycast tree.",
                                           codecs::is_shipped_level_channel(edited.flags) ? "stock word" : "not a stock word", kBodyFlagBits);
            flipped |= custom_word_row("Type mask", "##collision_type", edited.type_mask,
                                       "What kind of body this one is, checked against other bodies' exclusion masks. "
                                       "Stock level walls use 0.",
                                       nullptr);
            flipped |= custom_word_row("Exclusion", "##collision_exclusion", edited.exclusion, kCustomTooltip,
                                       codecs::is_shipped_level_exclusion(edited.exclusion) ? "stock mask" : "not a stock mask");
            if (flipped) report(s, s.controller.set_collision_custom(ids, edited));
        }

        if (!plain) grab_row(s, ids, view);

        const std::optional<codecs::CollisionShape>& lead_shape = view.lead_shape;
        const bool                                   mixed_shape = view.mixed_shape;
        if (lead_shape) {
            field_label("Collision mesh");
            if (kit::BeginCombo(kit::label("##collision_shape"), kit::opt_text(mixed_shape ? "Mixed" : shape_label(*lead_shape)))) {
                for (const CollisionShapeText& t : kCollisionShapes) {
                    if (kit::Selectable(kit::label(t.label), !mixed_shape && *lead_shape == t.shape)) {
                        report(s, s.controller.set_collision_shape(ids, t.shape));
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s", t.tooltip));
                }
                ImGui::EndCombo();
            } else if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                kit::SetTooltip("How the collision is built from the model's faces when the map is exported. Exact uses "
                                  "every face; Tight wrap and Simplified are coarser and much cheaper. The triangle count "
                                  "below is the model's own.");
            }
        }

        if (!plain || own_words) {
            field_label("Words");
            kit::TextWrapped(kit::format("%s", view.word_text.c_str()));
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                kit::SetTooltip("The flags word, and the type and exclusion masks when not 0, that the export writes into "
                                  "the level's collision file (.kfclvl). \"As shipped: Custom\" means the level shipped "
                                  "words none of the presets uses; they are kept exactly until you pick a preset.");
            }
        }

        if (derived > 0 && !plain) {
            field_label("Shape");
            const char* shape = visible_faces == derived ? "Matches its visible faces"
                              : visible_faces == 0       ? "Stock collision, cut at the split"
                                                         : "Mixed";
            kit::TextWrapped(kit::format("%s", shape));
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                kit::SetTooltip("A split part keeps the level's own collision where it lies wholly over the part, and is "
                                  "rebuilt from the part's own faces where the cut crosses it. \"Matches its visible faces\" "
                                  "uses every face the part draws instead. It is chosen when the part is split.");
            }
        }

        field_label("Shapes");
        if (plain) {
            kit::Text(kit::format("%llu triangles", static_cast<unsigned long long>(triangles)));
        } else if (bodies > 0) {
            kit::Text(kit::format("%llu triangles in %llu level bod%s", static_cast<unsigned long long>(triangles),
                        static_cast<unsigned long long>(bodies), bodies == 1 ? "y" : "ies"));
        } else {
            kit::Text(kit::format("%llu triangles, built from the model", static_cast<unsigned long long>(triangles)));
        }

        if (every_surface) {
            field_label("Surface type");
            if (kit::BeginCombo(kit::label("##collision_surface"), kit::opt_text(view.surface_shown.c_str()))) {
                for (const codecs::SurfaceType& t : codecs::stock_surface_types()) {
                    const std::string label = surface_label(t.symbol);
                    if (kit::Selectable(kit::gated_label(label.c_str()), !mixed_surface && t.symbol == *owned.front().surface)) {
                        report(s, s.controller.set_collision_surface(ids, t.symbol));
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                kit::SetTooltip("The spark and sound when something hits it.");
            }
        }
        ImGui::EndTable();
    }
    if (!plain) kit::TextDisabled("Props pass through level surfaces (hover)");
    if (!plain && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip(kit::format("%s\nTo stop a prop, the prop itself has to change. The editor can't do that yet.", ECHO_PROPS_NOTE));
    }
    kit::EndDisabled();
}

// §7.2: one light in plain words. With several lights selected, an edit sets that field on each of them.
struct LightInspector {
    LightId     light{};
    char        name[128]{};
    char        owner_filter[64]{};
    bool        posing{};   // a position or rotation drag from this panel is live
    Trs         pose;       // world, while posing
    Vec3        euler{};
    std::string bake_words;   // the Used for line, rebuilt only when its words change
    int         bake_words_key{-1};
};
LightInspector g_light;

const model::SceneLight* light_of(const Shell& s, LightId id) {
    for (const model::SceneLight& light : s.controller.document().lights) {
        if (light.id == id) return &light;
    }
    return nullptr;
}

// A drag left unfinished (the light was deselected or deleted): its preview goes back to the stored pose.
void abandon_light_drag(Shell& s) {
    if (!g_light.posing) return;
    g_light.posing = false;
    if (const model::SceneLight* light = light_of(s, g_light.light)) {
        const Result<Trs> world = model::light_world_pose(s.session().document(), *light);
        if (world.has_value()) s.controller.preview_light_pose(light->id, world.value());
    }
}

const char* kind_title(LightKind kind, bool sun) {
    if (kind == LightKind::Spot) return ICON_LC_FLASHLIGHT "  Spot light";
    if (kind == LightKind::Directional) return sun ? ICON_LC_SUN "  Sun" : ICON_LC_SUN_MEDIUM "  Directional light";
    return ICON_LC_LIGHTBULB "  Point light";
}

// One undo entry per drag: pressing the control starts a gesture, releasing it ends it, and the frames between
// coalesce. A press that already moved the value (a slider jumps to the click) started its gesture in
// edit_lights, before that edit; ending it here would split the drag in two.
void gesture_edges(Shell& s) {
    if ((ImGui::IsItemActivated() && !ImGui::IsItemEdited()) || ImGui::IsItemDeactivated()) s.controller.end_light_edit();
}

// The level's fog density, shown on a fog light because it is what that light lights up.
void fog_density_row(Shell& s) {
    field_label("Fog density");
    draw_fog_density(s);
}

}  // namespace

// It lives in the level's look, so every fog light shares it; the engine scales it by 0.02 per metre
// (look_constants.hpp shader_density).
void draw_fog_density(Shell& s) {
    const model::Resource* look = s.controller.look_resource();
    const auto* body = look == nullptr ? nullptr : std::get_if<model::PostProcessBody>(&look->body);
    render::LookConstants constants;
    std::string why;
    if (body == nullptr || !render::decode_look_constants(body->raw, constants, why)) {
        kit::TextDisabled(kit::format(body == nullptr ? "This level has no look, so no fog density." : "The level's look does not decode."));
        return;
    }
    float density = constants.fog.density;
    const float most = std::max(10.f, density);   // a stock value above the range is shown, not clamped
    if (kit::SliderFloat(kit::label("##fog_density"), &density, 0.f, most, "%.3f", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp)) {
        char text[32];
        std::snprintf(text, sizeof text, "%.9g", density);
        ui::InspectorRow row;
        row.kind = ui::RowKind::Look;
        row.label = std::string(ui::kLookFogDensity);
        report(s, s.controller.commit_inspector_text(row, text));
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        kit::SetTooltip("How thick the level's fog is, for every light with Light in the air. 0 is no fog; at 1 a fog light's "
                          "glow halves about every 35 m. Ctrl+click to type a value.");
}

namespace {

// Sets one field on every selected light it applies to, the shown light first, as one gesture.
template <class Edit>
void edit_lights(Shell& s, LightId shown, bool spot_only, Edit edit) {
    if (ImGui::IsItemActivated()) s.controller.end_light_edit();
    std::vector<LightId> ids{shown};
    for (LightId id : s.controller.selection().lights()) {
        if (id != shown) ids.push_back(id);
    }
    for (LightId id : ids) {
        const model::SceneLight* light = light_of(s, id);
        if (light == nullptr) continue;
        model::LightFields f = model::read_fields(*light);
        if (spot_only && f.kind != LightKind::Spot) continue;
        edit(f);
        report(s, s.controller.set_light_fields(id, f));
    }
}

// A click edit (a radio button, a checkbox) is its own undo entry.
template <class Edit>
void edit_lights_once(Shell& s, LightId shown, bool spot_only, Edit edit) {
    s.controller.end_light_edit();
    edit_lights(s, shown, spot_only, edit);
    s.controller.end_light_edit();
}

void light_pose_rows(Shell& s, const model::SceneLight& light) {
    const Result<Trs> world = model::light_world_pose(s.session().document(), light);
    if (!world.has_value()) {
        field_label("Position");
        kit::TextColored(to_vec4(tok::warn), "The object it follows is gone");
        return;
    }
    if (!g_light.posing) {
        g_light.pose = world.value();
        g_light.euler = ui::euler_degrees_of(world.value().rot);
    }
    for (int which = 0; which < 2; ++which) {
        field_label(which == 0 ? "Position" : "Rotation");
        Vec3 value = which == 0 ? g_light.pose.pos : g_light.euler;
        ImGui::PushID(which);
        const bool changed = [&] {
            const MonoFont mono;
            return kit::DragFloat3(kit::label("##pose"), &value.x, which == 0 ? 0.05f : 0.5f, 0.f, 0.f, kit::opt_text(which == 0 ? "%.3f" : "%.1f"));
        }();
        ImGui::PopID();
        if (changed) {
            g_light.posing = true;
            if (which == 0) {
                g_light.pose.pos = value;
            } else {
                g_light.euler = value;
                g_light.pose.rot = ui::quat_from_euler_degrees(value);
            }
            s.controller.preview_light_pose(light.id, g_light.pose);
        }
        if (g_light.posing && ImGui::IsItemDeactivated()) {
            g_light.posing = false;
            report(s, s.controller.set_light_pose(light.id, g_light.pose));
        }
    }
}

void light_owner_rows(Shell& s, const model::SceneLight& light) {
    const model::Document& doc = s.session().document();
    field_label("Attached to");
    if (light.attached_to) {
        const model::Actor* owner = model::find_actor(doc, *light.attached_to);
        const u32 index = owner ? s.session().hierarchy().index_of(owner->id) : ui::HierarchyModel::kInvalid;
        kit::TextUnformatted(kit::text(index < s.outline.size() ? s.outline[index].label.c_str() : "(an object no longer here)"));
        ImGui::SameLine();
        if (kit::Button("Detach", kit::Kind::Tertiary, kit::Size::Sm)) report(s, s.controller.attach_light(light.id, std::nullopt));
        return;
    }
    kit::InputTextWithHint(kit::label("##owner"), "none (type an object's name to attach)", g_light.owner_filter, sizeof g_light.owner_filter);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        kit::SetTooltip("An attached light moves with its object and keeps its place relative to it.");
    }
    const std::string_view filter = g_light.owner_filter;
    if (filter.empty()) return;
    const auto same_letter = [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    };
    std::size_t shown = 0;
    for (u32 i = 0; i < s.outline.size() && i < doc.actors.size() && shown < 12; ++i) {
        const std::string& label = s.outline[i].label;
        if (std::search(label.begin(), label.end(), filter.begin(), filter.end(), same_letter) == label.end()) continue;
        ++shown;
        ImGui::PushID(static_cast<int>(i));
        if (kit::Selectable(kit::gated_label(label.c_str()))) {
            report(s, s.controller.attach_light(light.id, doc.actors[i].id));
            g_light.owner_filter[0] = 0;
        }
        ImGui::PopID();
    }
    if (shown == 0) kit::TextDisabled("No object matches");
}

// The objects in a live point or spot light's reach whose game shader takes no point or spot light: in game the
// light shows on them only through the bake.
void live_light_blind_note(Shell& s, const model::SceneLight& light, const model::LightFields& f) {
    if (s.renderer == nullptr || f.kind == LightKind::Directional || model::use_of(light) == model::LightUse::BakedOnly) return;
    const Result<Trs> world = model::light_world_pose(s.session().document(), light);
    if (!world.has_value()) return;
    const std::size_t blind = render::placements_without_live_lights(s.renderer->live_scene().mesh(), s.renderer->material_scene(),
                                                                     world.value().pos, f.range).size();
    if (blind == 0) return;
    ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
    kit::TextWrapped(kit::format("In game this light does not shine live on %zu object%s in its reach: their game shader takes no point or "
                       "spot light. Only its finished light reaches them (its bounce, or all of it with 'Finished only').",
                       blind, blind == 1 ? "" : "s"));
    ImGui::PopStyleColor();
}

void light_use_rows(Shell& s, const model::SceneLight& light, const model::LightFields& f) {
    const model::LightUse use = model::use_of(light);
    field_label("Used for");
    static constexpr const char* kUses[] = {"Both", "Live only", "Finished only"};
    static constexpr const char* kSunAlwaysLive =
        "A sun's direct light is always live in the game. Its shadows and bounce are in the finished lighting, so 'Both' is the full sun.";
    kit::BeginSegmented("##light_use");
    for (int u = 0; u < 3; ++u) {
        const bool refused = u == static_cast<int>(model::LightUse::BakedOnly) && f.kind == LightKind::Directional;
        if (kit::SegmentButton(ui::shown_text(kUses[u]), static_cast<int>(use) == u, ui::shown_text(refused ? kSunAlwaysLive : nullptr))) {
            std::vector<LightId> ids{light.id};
            for (LightId id : s.controller.selection().lights()) {
                if (id != light.id) ids.push_back(id);
            }
            for (LightId id : ids) report(s, s.controller.set_light_use(id, static_cast<model::LightUse>(u)));
        }
    }
    kit::EndSegmented();
    const bool directional = f.kind == LightKind::Directional;
    const bool sun = directional && ui::primary_sun(s.controller.document()) == light.id;
    const int  words_key = static_cast<int>(use) | (directional ? 0x10 : 0) | (sun ? 0x20 : 0);
    if (g_light.bake_words_key != words_key) {
        g_light.bake_words = directional ? ui::directional_bake_words(use, sun) : ui::light_bake_words(use);
        g_light.bake_words_key = words_key;
    }
    const std::string& bake_words = g_light.bake_words;
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(1);
    ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::text_dim));
    kit::TextWrapped(kit::format("%s", bake_words.c_str()));
    ImGui::PopStyleColor();
}

void light_reach_rows(Shell& s, LightId id, const model::LightFields& f) {
    field_label("Reach");
    float range = f.range;
    if (kit::DragFloat(kit::label("##range"), &range, 0.05f, 0.05f, 1000.f, "%.2f m", ImGuiSliderFlags_AlwaysClamp)) {
        edit_lights(s, id, false, [&](model::LightFields& x) {
            if (x.kind == LightKind::Directional) return;
            if (x.fade_range == x.range) x.fade_range = range;   // the fade follows the reach until set apart
            x.range = range;
        });
    }
    gesture_edges(s);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("How far the light reaches.");

    field_label("Fade ends");
    float fade = f.fade_range;
    if (kit::DragFloat(kit::label("##fade"), &fade, 0.05f, 0.05f, 1000.f, "%.2f m", ImGuiSliderFlags_AlwaysClamp)) {
        edit_lights(s, id, false, [&](model::LightFields& x) {
            if (x.kind != LightKind::Directional) x.fade_range = fade;
        });
    }
    gesture_edges(s);

    field_label("Distance law");
    static constexpr const char* kLaws[] = {"Soft 1/d", "Natural 1/d\xC2\xB2", "Sharp 1/d\xC2\xB3"};
    kit::BeginSegmented("##distance_law");
    for (u32 law = 1; law <= 3; ++law) {
        if (kit::SegmentButton(ui::shown_text(kLaws[law - 1]), f.atten_exponent == law)) {
            edit_lights_once(s, id, false, [&](model::LightFields& x) {
                if (x.kind != LightKind::Directional) x.atten_exponent = law;
            });
        }
    }
    kit::EndSegmented();

    field_label("Starts at");
    float offset = f.offset_start;
    if (kit::DragFloat(kit::label("##offset"), &offset, 0.01f, 0.f, 100.f, "%.2f m", ImGuiSliderFlags_AlwaysClamp)) {
        edit_lights(s, id, false, [&](model::LightFields& x) {
            if (x.kind != LightKind::Directional) x.offset_start = offset;
        });
    }
    gesture_edges(s);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("Light begins this far from the lamp; hides the fixture.");
}

void light_cone_rows(Shell& s, LightId id, const model::LightFields& f) {
    field_label("Cone");
    float outer = f.cone_outer_deg;
    if (kit::DragFloat(kit::label("##outer"), &outer, 0.25f, 1.f, 178.f, "%.1f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp)) {
        edit_lights(s, id, true, [&](model::LightFields& x) {
            x.cone_outer_deg = outer;
            x.cone_inner_deg = std::min(x.cone_inner_deg, outer);
        });
    }
    gesture_edges(s);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("The full width of the beam.");

    field_label("Soft edge");
    float inner = f.cone_inner_deg;
    if (kit::DragFloat(kit::label("##inner"), &inner, 0.25f, 0.f, f.cone_outer_deg, "%.1f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp)) {
        edit_lights(s, id, true, [&](model::LightFields& x) { x.cone_inner_deg = std::min(inner, x.cone_outer_deg); });
    }
    gesture_edges(s);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("Inside this angle the beam is full; it fades out to the cone's edge.");

    field_label("Edge falloff");
    float falloff = f.spot_falloff;
    if (kit::DragFloat(kit::label("##falloff"), &falloff, 0.01f, 0.f, 16.f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
        edit_lights(s, id, true, [&](model::LightFields& x) { x.spot_falloff = falloff; });
    }
    gesture_edges(s);
}

// The level's model placements a light mask leaves out: a placement is lit only where its LightMaskBitFlags
// meets the light's (every group where the row has no such field, as the bake reads it).
struct GroupReach {
    std::size_t statics{}, statics_missed{}, movables{}, movables_missed{};
};

GroupReach group_reach(const model::Document& doc, u32 light_mask) {
    const CsNameHash statics = codecs::system_of_type("CStaticInstanceModelCRWin10");
    const CsNameHash movables = codecs::system_of_type("CInstanceModelCRWin10");
    GroupReach reach;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        for (const model::ComponentInstance& c : actor->components) {
            const bool is_static = c.system == statics;
            if (!is_static && c.system != movables) continue;
            Result<model::FieldRef> ref = model::FieldAccess::resolve(c.system, "LightMaskBitFlags");
            const model::FieldValue* value = ref.ok() ? model::FieldAccess::read(c, ref.value()) : nullptr;
            const u32* own = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
            const bool missed = (light_mask & (own != nullptr ? *own : 0xFFFFu) & 0xFFFFu) == 0;
            (is_static ? reach.statics : reach.movables) += 1;
            (is_static ? reach.statics_missed : reach.movables_missed) += missed ? 1 : 0;
        }
    }
    return reach;
}

void warn_wrapped(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
    kit::TextWrapped(kit::format("%s", text));
    ImGui::PopStyleColor();
}

void light_group_rows(Shell& s, const model::SceneLight& light, const model::LightFields& f) {
    field_label("Light groups");
    u32 mask = f.light_mask;
    bool changed = false;
    for (const ui::inspect::EnumItem& group : ui::kLightGroupItems) {
        char label[64];
        std::snprintf(label, sizeof label, "%.*s", static_cast<int>(group.label.size()), group.label.data());
        changed |= kit::CheckboxFlags(kit::gated_label(label), &mask, group.value);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            kit::SetTooltip(kit::format("%.*s", static_cast<int>(group.tooltip.size()), group.tooltip.data()));
        }
    }
    if (changed) edit_lights_once(s, light.id, false, [&](model::LightFields& x) { x.light_mask = mask & 0xFFFFu; });
    if (f.kind != LightKind::Directional) return;

    if (!f.sun) {
        warn_wrapped("Not the level's sun: the game lights static props live with the sun alone, so this light "
                     "reaches movable models only.");
        return;
    }
    const model::Document& doc = s.session().document();
    const GroupReach reach = group_reach(doc, f.light_mask);
    char line[256];
    if (reach.statics_missed != 0) {
        std::snprintf(line, sizeof line, "Misses %zu of %zu static props: they carry no group this sun lights (they "
                      "are in Level props unless edited).", reach.statics_missed, reach.statics);
        warn_wrapped(line);
    }
    if (reach.movables_missed != 0) {
        std::snprintf(line, sizeof line, "Misses %zu of %zu movable models: they carry no group this sun lights (imported "
                      "ones are in Movable props).", reach.movables_missed, reach.movables);
        warn_wrapped(line);
    }
    const std::size_t new_missed = ui::new_statics_the_sun_misses(doc).size();
    if (new_missed != 0) {
        std::snprintf(line, sizeof line, "%s (%zu imported or copied static props.)", ui::kSunMissesNewObjects, new_missed);
        warn_wrapped(line);
    }
    const Result<codecs::SceneLightTable> lowered = codecs::lower_scene_lights(doc);
    if (lowered.has_value() && lowered.value().sun_slot && !lowered.value().sun_edited && reach.statics_missed < reach.statics) {
        warn_wrapped("As shipped, this sun lights only the static props whose stock data names it (on stock arenas, "
                     "one half). Change its light groups and the export gives it every static prop.");
    }
}

void light_advanced_rows(Shell& s, const model::SceneLight& light, const model::LightFields& f) {
    field_label("Light group bits");
    bool all = f.light_mask == 0xFFFFu;
    if (kit::Checkbox(kit::label("All"), &all)) {
        edit_lights_once(s, light.id, false, [&](model::LightFields& x) { x.light_mask = all ? 0xFFFFu : 0x1u; });
    }
    ImGui::SameLine();
    int mask = static_cast<int>(f.light_mask);
    ImGui::SetNextItemWidth(px(90));
    if (kit::InputInt(kit::label("##mask"), &mask, 0, 0, ImGuiInputTextFlags_CharsHexadecimal)) {
        const u32 bits = static_cast<u32>(mask) & 0xFFFFu;
        edit_lights_once(s, light.id, false, [&](model::LightFields& x) { x.light_mask = bits; });
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        kit::SetTooltip("Which surface groups this light reaches, as a 16-bit mask in hex; 0 lights nothing.");
    }
    field_label("Script id");
    copyable_text("##script_id", kit::IdName(model::light_engine_id(light)));
    field_label("Row");
    const auto& lights = s.session().document().lights;
    kit::Text(kit::format("%zu of %zu", static_cast<std::size_t>(&light - lights.data()) + 1, lights.size()));
}

void draw_light_card(Shell& s, const model::SceneLight& light, const model::LightFields& f);

void draw_light_inspector(Shell& s, LightId id) {
    const model::SceneLight* found = light_of(s, id);
    if (found == nullptr) return;
    const model::SceneLight& light = *found;
    const model::LightFields f = model::read_fields(light);
    if (g_light.light != id) {
        kit::drop_typing();
        abandon_light_drag(s);
        g_light = {};
        g_light.light = id;
    }
    if (ImGui::GetActiveID() != ImGui::GetID("##light_name")) std::snprintf(g_light.name, sizeof g_light.name, "%s", light.name.c_str());

    ImGui::SetNextItemWidth(-FLT_MIN);
    if (kit::CommitText(kit::label("##light_name"), g_light.name, sizeof g_light.name) && light.name != g_light.name) {
        report(s, s.controller.rename_light(id, g_light.name));
    }
    kit::Chip(ui::shown_text(kind_title(f.kind, f.sun)));
    const std::size_t selected = s.controller.selection().lights().size();
    if (selected > 1) {
        ImGui::SameLine();
        kit::ChipF(kit::Tone::Info, "%zu lights selected", selected);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("An edit sets that value on each.");
    }
    if (model::starts_off(light)) {
        kit::BeginBanner(kit::Tone::Warn, "Starts off: the game never turns this light on");
        kit::EndBanner();
    }
    live_light_blind_note(s, light, f);
    ImGui::Spacing();
    ImGui::Separator();

    ImGui::BeginChild("##light_body", ImVec2(0, 0), ImGuiChildFlags_None);
    kit::ReserveScrollbar();
    draw_light_card(s, light, f);
    ImGui::EndChild();
}

void draw_light_card(Shell& s, const model::SceneLight& light, const model::LightFields& f) {
    const LightId   id = light.id;
    const CardScope card("light.main", "Light", {.icon = ICON_LC_LIGHTBULB, .default_open = true});
    if (card && begin_fields("##light")) {
        setup_columns();
        light_use_rows(s, light, f);

        field_label("Type");
        static constexpr const char* kKinds[] = {"Point", "Spot", "Directional"};
        kit::BeginSegmented("##kind");
        for (int kind = 0; kind < 3; ++kind) {
            if (!kit::SegmentButton(ui::shown_text(kKinds[kind]), kind == static_cast<int>(f.kind)) || kind == static_cast<int>(f.kind)) continue;
            edit_lights_once(s, id, false, [&](model::LightFields& x) {
                x.kind = static_cast<LightKind>(kind);
                if (x.kind != LightKind::Directional) x.sun = false;
                if (x.kind != LightKind::Spot) x.live_shadow = false;
            });
        }
        kit::EndSegmented();

        field_label("Colour");
        const Rgb srgb = ui::linear_to_srgb(f.colour_linear);
        float rgb[3] = {srgb.r, srgb.g, srgb.b};
        if (kit::ColorEdit3(kit::label("##colour"), rgb, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR)) {
            const Rgb linear = ui::srgb_to_linear({std::max(rgb[0], 0.f), std::max(rgb[1], 0.f), std::max(rgb[2], 0.f)});
            edit_lights(s, id, false, [&](model::LightFields& x) { x.colour_linear = linear; });
        }
        gesture_edges(s);

        field_label("Brightness");
        float intensity = f.intensity;
        if (kit::SliderFloat(kit::label("##intensity"), &intensity, 0.01f, 10000.f, "%.2f", ImGuiSliderFlags_Logarithmic)) {
            edit_lights(s, id, false, [&](model::LightFields& x) { x.intensity = std::max(intensity, 0.f); });
        }
        light_click_targets().brightness_min = ImGui::GetItemRectMin();
        light_click_targets().brightness_max = ImGui::GetItemRectMax();
        gesture_edges(s);

        if (f.kind != LightKind::Directional) light_reach_rows(s, id, f);
        if (f.kind == LightKind::Spot) light_cone_rows(s, id, f);

        field_label("Shadows");
        bool baked_shadow = f.baked_shadow;
        if (kit::Checkbox(kit::label("Finished shadow"), &baked_shadow)) {
            edit_lights_once(s, id, false, [&](model::LightFields& x) { x.baked_shadow = baked_shadow; });
        }
        if (f.kind == LightKind::Spot) {
            ImGui::SameLine();
            bool live = f.live_shadow;
            if (kit::Checkbox(kit::label("Live shadow"), &live)) {
                edit_lights_once(s, id, true, [&](model::LightFields& x) { x.live_shadow = live; });
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip("The game draws at most 16 spots with live shadows.");
        }
        if (f.kind != LightKind::Directional) {
            field_label("Fog");
            bool fog = f.volumetric_fog;
            if (kit::Checkbox(kit::label("Light in the air"), &fog)) {
                edit_lights_once(s, id, false, [&](model::LightFields& x) { x.volumetric_fog = fog; });
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                kit::SetTooltip("In game this light lights up the level's fog inside its range (light flag 0x800), at the "
                                  "level's fog density. The preview does not draw that glow: the range outline goes dashed instead.");
            if (fog) fog_density_row(s);
        }
        field_label("Shaft");
        bool shaft = f.light_shaft;
        if (kit::Checkbox(kit::label("Light shaft"), &shaft)) {
            edit_lights_once(s, id, false, [&](model::LightFields& x) { x.light_shaft = shaft; });
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            kit::SetTooltip("In game this light casts a visible shaft of light through the air (light flag 0x200) when "
                              "the setting for light in the air is on. The preview does not draw it.");
        if (f.kind == LightKind::Directional) {
            field_label("Sun");
            bool sun = f.sun;
            if (kit::Checkbox(kit::label("This is the level's sun"), &sun)) {
                model::LightFields x = f;
                x.sun = sun;
                x.live_shadow = sun;
                s.controller.end_light_edit();
                report(s, s.controller.set_light_fields(id, x));
                s.controller.end_light_edit();
            }
        }

        ImGui::EndTable();
    }
    // Groups, pose and owner sit under Advanced; Preferences' "Always show advanced fields" opens it everywhere.
    if (card && kit::AdvancedFooter("light.advanced", -1) && begin_fields("##light_advanced")) {
        setup_columns();
        light_group_rows(s, light, f);
        light_pose_rows(s, light);
        light_owner_rows(s, light);
        light_advanced_rows(s, light, f);
        ImGui::EndTable();
    }
}

// One undo entry per picker gesture: the colour is written once the mouse is up and no field is being typed in.
void commit_pending_colour(Shell& s) {
    if (!g_pending_colour || ImGui::IsAnyItemActive() || ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
    const PendingColour pending = std::move(*g_pending_colour);
    g_pending_colour.reset();
    if (pending.source.kind == bakes::ColourSourceKind::ScriptTeam) {
        report(s, s.controller.set_colour_source(pending.ids, pending.source, {pending.linear[0], pending.linear[1], pending.linear[2], -1.f}));
        return;
    }
    report(s, s.controller.set_colour_source(pending.ids, pending.source, {pending.rgb[0], pending.rgb[1], pending.rgb[2], 1.f}));
}

bool colour_editable(const bakes::ColourSource& source, bool script_drives) {
    switch (source.kind) {
        case bakes::ColourSourceKind::ScriptTeam:     return source.script_var.has_value();
        case bakes::ColourSourceKind::InstanceColour: return !script_drives;
        case bakes::ColourSourceKind::VertexColour:   return true;
        default:                                      return false;
    }
}

void colour_source_row(Shell& s, const model::Actor& actor, std::size_t row, bool script_drives, bool locked) {
    const bakes::ColourSource& source = g_colour_sources[row];
    ImGui::PushID(static_cast<int>(row));
    kit::TextUnformatted(kit::text(source.label.c_str()));
    if (colour_editable(source, script_drives)) {
        const bool pending = g_pending_colour && g_pending_colour->row == row && g_pending_colour->ids.front() == actor.id;
        // A script colour is stored linear. The swatch is the colour the game shows and a pick stores exactly
        // that colour. Brightness is its largest linear channel: the slider scales the colour, hue kept, and a
        // pick sets it afresh, so nothing carries from one pick to the next.
        const bool script = source.kind == bakes::ColourSourceKind::ScriptTeam;
        const std::array<f32, 4> linear = pending ? g_pending_colour->linear : source.value;
        const std::array<f32, 3> shown = !script && pending ? std::array<f32, 3>{g_pending_colour->rgb[0], g_pending_colour->rgb[1], g_pending_colour->rgb[2]}
                                         : script ? bakes::script_colour_view(linear).display : bakes::picker_colour(source);
        float rgb[3] = {shown[0], shown[1], shown[2]};
        float brightness = bakes::script_colour_view(linear).brightness;
        // A stored value above 1 keeps its place on the slider; the slider itself does not create one.
        const float brightest = std::max(1.f, bakes::script_colour_view(source.value).brightness);
        kit::BeginDisabled(locked, "why.object.locked");
        const bool picked = kit::ColorEdit3(kit::label("##colour"), rgb, ImGuiColorEditFlags_Float);
        const bool slid = script && kit::SliderFloat(kit::label("Brightness"), &brightness, 0.f, brightest, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        if (picked || slid) {
            if (!pending) {
                std::vector<ActorId> ids{actor.id};
                for (ActorId id : s.controller.selection().actors())
                    if (id != actor.id) ids.push_back(id);
                g_pending_colour = PendingColour{std::move(ids), source, row, {}, source.value, source.value};
            }
            PendingColour& edit = *g_pending_colour;
            std::copy(rgb, rgb + 3, edit.rgb);
            if (picked) {
                const std::array<f32, 3> next = bakes::script_colour_of_pick({rgb[0], rgb[1], rgb[2]});
                edit.linear = edit.slider_hue = {next[0], next[1], next[2], source.value[3]};
            } else {
                // Scaled from the colour the drag started on, so a pass through 0 does not lose the hue.
                const std::array<f32, 3> next = bakes::script_colour_at_brightness(edit.slider_hue, brightness);
                edit.linear = {next[0], next[1], next[2], source.value[3]};
            }
        }
        kit::EndDisabled();
    }
    if (!source.note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        kit::TextWrapped(kit::format("%s", source.note.c_str()));
        ImGui::PopStyleColor();
    }
    ImGui::PopID();
}

void draw_colour_sources(Shell&, const model::Actor&, bool locked);

int g_look_link_frame = -1;   // the frame the Look card last drew its material line and Edit material... link

// The Material panel follows the selection, so opening it shows the selected prop's materials.
void open_material_panel() {
    if (g_mutant != Mutant::NoLookLink) show_panel("Material");
}

// The Look card: the prop's material and a link to the Material panel, then what colours this prop and where to
// change it (MATERIALS_SPLITTER §6.0). A team-coloured prop edits its team
// colour, never the material it shares and never its team, which may be its gameplay side.
void draw_look(Shell& s, const model::Actor& actor, bool locked) {
    if (g_colour_sources.empty() && g_inspector.look_material.empty()) return;
    const CardScope card("insp.look", "Look", {.icon = ICON_LC_PALETTE, .default_open = true});
    if (!card) return;
    if (!g_inspector.look_material.empty() && g_mutant != Mutant::NoLookLink) {
        ImGui::AlignTextToFramePadding();
        kit::TextColored(to_vec4(tok::text_dim), "Material");
        ImGui::SameLine();
        {
            const MonoFont mono;
            kit::TextUnformatted(kit::text(g_inspector.look_material.c_str()));
        }
        ImGui::SameLine();
        if (kit::Button("Edit material...", kit::Kind::Secondary, kit::Size::Sm)) open_material_panel();
        g_look_link_frame = ImGui::GetFrameCount();
    }
    draw_colour_sources(s, actor, locked);
}

void draw_colour_sources(Shell& s, const model::Actor& actor, bool locked) {
    if (g_colour_sources.empty()) return;
    const auto driving = std::find_if(g_colour_sources.begin(), g_colour_sources.end(), [](const bakes::ColourSource& c) { return c.drives; });
    kit::TextWrapped(kit::format("Colour comes from: %s", driving != g_colour_sources.end() ? driving->label.c_str() : "nothing that can be changed here"));
    const bool script_drives = driving != g_colour_sources.end() && driving->kind == bakes::ColourSourceKind::ScriptTeam;
    bool others = false;
    for (std::size_t i = 0; i < g_colour_sources.size(); ++i) {
        if (g_colour_sources[i].drives) colour_source_row(s, actor, i, script_drives, locked);
        else others = true;
    }
    if (others && kit::TreeNode(kit::label("Also affects the colour"))) {
        for (std::size_t i = 0; i < g_colour_sources.size(); ++i)
            if (!g_colour_sources[i].drives) colour_source_row(s, actor, i, script_drives, locked);
        ImGui::TreePop();
    }
}

void text_row(const char* label, const char* format, ...) IM_FMTARGS(2);
void text_row(const char* label, const char* format, ...) {
    field_label(label);
    ImGui::AlignTextToFramePadding();
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    copyable_text(label, text);
}

// UI_GIZMOS §7: the lights this object carries, read-only here; Edit selects one in the light inspector.
void draw_owned_lights(Shell& s, const model::Actor& actor) {
    if (g_inspector.owned_lights.empty()) return;
    const CardScope card("insp.owned_lights", "Owned lights", {.icon = ICON_LC_LIGHTBULB, .default_open = true});
    if (!card) return;
    const model::Document& doc = s.session().document();
    for (u32 row : g_inspector.owned_lights) {
        if (row >= doc.lights.size()) continue;
        const model::SceneLight& light = doc.lights[row];
        const model::LightFields f = model::read_fields(light);
        ImGui::PushID(static_cast<int>(row));
        kit::SubHeading(ui::shown_text(kind_title(f.kind, f.sun)));
        if (begin_fields("##owned_light")) {
            setup_columns();
            text_row("Name", "%s", light.name.c_str());
            field_label("Colour");
            const Rgb srgb = ui::linear_to_srgb(f.colour_linear);
            ImGui::ColorButton("##swatch", ImVec4(srgb.r, srgb.g, srgb.b, 1.f),
                               ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoDragDrop);
            text_row("Brightness", "%.3g", f.intensity);
            if (f.kind != LightKind::Directional) {
                text_row("Range", "%.2f m", f.range);
                text_row("Fade range", "%.2f m", f.fade_range);
            }
            if (f.kind == LightKind::Spot) text_row("Cone", "%.1f / %.1f deg", f.cone_inner_deg, f.cone_outer_deg);
            text_row("Shadows", "%s", f.live_shadow ? "Live and finished" : f.baked_shadow ? "Baked" : "None");
            if (f.kind == LightKind::Directional) text_row("Sun", "%s", f.sun ? "Yes" : "No");
            text_row("Row", "%u", row);
            ImGui::EndTable();
        }
        if (kit::Button(ICON_LC_PENCIL "  Edit light", kit::Kind::Secondary, kit::Size::Sm)) s.controller.select_light(light.id, false);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
            kit::SetTooltip(kit::format("Selects this light. It moves with %s.", ui::shown_object_name(actor).c_str()));
        }
        ImGui::PopID();
    }
}

// The carried display rows are decoded once per open level: the key is the locators and sizes of the two files,
// compared in place (the Inspector asks every frame).
const ui::CosmeticDisplays& cosmetic_displays(Shell& s) {
    struct KeyPart {
        std::string locator;
        u64         size;
    };
    static std::vector<KeyPart> key;
    static ui::CosmeticDisplays cached;
    const auto is_display = [](const model::CarriedFile& file) {
        return file.type_name == "CR15NetCustomizationCRWin10" || file.type_name == "CR15HeraldryCRWin10";
    };
    const std::vector<model::CarriedFile>& files = s.session().carried().files;
    std::size_t matched = 0;
    bool        same = true;
    for (const model::CarriedFile& file : files) {
        if (!is_display(file)) continue;
        same = same && matched < key.size() && key[matched].locator == file.locator && key[matched].size == static_cast<u64>(file.size);
        ++matched;
    }
    if (same && matched == key.size()) return cached;
    key.clear();
    for (const model::CarriedFile& file : files)
        if (is_display(file)) key.push_back({file.locator, static_cast<u64>(file.size)});
    cached = key.empty() ? ui::CosmeticDisplays{} : ui::read_cosmetic_displays(s.session().carried(), s.session().corpus());
    return cached;
}

// ui::display_symbol's text, on the stack.
struct SymbolLabel {
    char        text[160];
    const char* c_str() const { return text; }
};

SymbolLabel symbol_label(const ui::NameTable& names, const model::Document* doc, u64 hash, const char* prefix = "") {
    SymbolLabel out;
    std::snprintf(out.text, sizeof out.text, "%s%s", prefix, ui::display_symbol(names, doc, hash).c_str());
    return out;
}

// One combo per slot, over the game's items of that slot's kind; a pick is one undo step. The rest stays read only:
// the model and heraldry fields name the actor's own parts, and the +64/+68 roles are not established.
void draw_display_slots(Shell& s, const model::Actor& actor, const ui::CosmeticDisplays& mine) {
    const ui::NameTable&       names = s.session().names();
    const model::Document*     doc = &s.controller.document();
    const ui::CosmeticCatalog& catalog = ui::cosmetic_catalog(s.session().corpus());
    int                        shown_slots = 0;
    for (const codecs::CustomizationRow& row : mine.customization) {
        for (const codecs::CosmeticSlot& slot : row.slots) {
            ImGui::PushID(shown_slots++);   // two rows can name the same slot
            if (!kit::BeginCombo(kit::label(symbol_label(names, doc, slot.slot, "Shows in ").c_str()), kit::opt_text(symbol_label(names, doc, slot.default_item).c_str()))) {
                ImGui::PopID();
                continue;
            }
            int choice = 0;
            for (u64 item : ui::slot_item_choices(names, slot.slot, *doc, catalog)) {
                const bool selected = item == slot.default_item;
                ImGui::PushID(choice++);   // two items can share a name
                if (kit::Selectable(kit::label(ui::display_symbol(names, doc, item).c_str()), selected) && !selected)
                    report(s, ui::set_display_slot(s.controller, actor.id, slot.slot, item));
                if (selected) ImGui::SetItemDefaultFocus();
                ImGui::PopID();
            }
            ImGui::EndCombo();
            ImGui::PopID();
        }
    }
}

// F16 CUST: the row's model names and scalars. Each change is one undo step: a pick, or a number committed when its
// field loses focus.
void draw_display_customization(Shell& s, const model::Actor& actor, const ui::CosmeticDisplays& mine) {
    const ui::NameTable& names = s.session().names();
    const u64            nodeid = static_cast<u64>(actor.nodeid);
    const codecs::CustomizationRow* stock = nullptr;
    for (const codecs::CustomizationRow& row : cosmetic_displays(s).customization)
        if (stock == nullptr && row.head.actornodeid == nodeid) stock = &row;
    for (const codecs::CustomizationRow& row : mine.customization) {
        if (stock == nullptr) break;
        for (u32 f = 0; f <= static_cast<u32>(codecs::CustomizationField::BoosterModel); ++f) {
            const auto        field = static_cast<codecs::CustomizationField>(f);
            const u64         now = codecs::customization_field_bits(row, field);
            const auto        shown = [&names](u64 v) { return v == codecs::kNoSymbol ? std::string("none") : ui::display_symbol(names, v); };
            const std::string_view name = codecs::customization_field_name(field);
            char                   label[64];
            std::snprintf(label, sizeof label, "%.*s", static_cast<int>(name.size()), name.data());
            ImGui::PushID(static_cast<int>(f));
            if (!kit::BeginCombo(kit::gated_label(label), kit::opt_text(now == codecs::kNoSymbol ? "none" : symbol_label(names, &s.controller.document(), now).c_str()))) {
                ImGui::PopID();
                continue;
            }
            int row_id = 0;
            for (u64 choice : ui::customization_model_choices(actor, codecs::customization_field_bits(*stock, field))) {
                const bool selected = choice == now;
                ImGui::PushID(row_id++);
                if (kit::Selectable(kit::label(shown(choice).c_str()), selected) && !selected) report(s, ui::set_customization_field(s.controller, actor.id, field, choice));
                if (selected) ImGui::SetItemDefaultFocus();
                ImGui::PopID();
            }
            ImGui::EndCombo();
            ImGui::PopID();
        }
        int priority = row.priority;
        kit::InputInt(kit::label("priority"), &priority);
        if (ImGui::IsItemDeactivatedAfterEdit() && priority != row.priority)
            report(s, ui::set_customization_field(s.controller, actor.id, codecs::CustomizationField::Priority, codecs::priority_bits(priority)));
        float load_time = row.model_load_time;
        kit::InputFloat(kit::label("modelloadtime (s)"), &load_time, 0.05f, 0.5f, "%.2f");
        if (ImGui::IsItemDeactivatedAfterEdit() && load_time != row.model_load_time)
            report(s, ui::set_customization_field(s.controller, actor.id, codecs::CustomizationField::ModelLoadTime, codecs::load_time_bits(load_time)));
        kit::TextDisabled(kit::format("Slot defaults: %zu (picked above). Row head and table layout stay as stored.", row.slots.size()));
        break;
    }
}

void draw_cosmetic_display(Shell& s, const model::Actor& actor) {
    const std::vector<ui::CosmeticDisplayLine>& lines = g_inspector.cosmetic_lines;
    if (lines.empty()) return;
    const CardScope card("insp.cosmetic", "Cosmetic display", {.icon = ICON_LC_SHIRT, .default_open = true});
    if (!card) return;
    const ui::CosmeticDisplays& mine = g_inspector.cosmetic;
    const std::string* section = nullptr;
    bool               open = false;
    for (const ui::CosmeticDisplayLine& line : lines) {
        if (section == nullptr || line.section != *section) {
            if (open) ImGui::EndTable();
            section = &line.section;
            kit::SubHeading(ui::shown_text(line.section.c_str()));
            if (line.section == "Cosmetic display") {
                draw_display_slots(s, actor, mine);
                draw_display_customization(s, actor, mine);
            }
            kit::TextDisabled("What the game ships for this display, with the changes above.");
            char fields_id[96];
            std::snprintf(fields_id, sizeof fields_id, "##%s", line.section.c_str());
            open = begin_fields(fields_id);
            if (open) setup_columns();
        }
        if (open && !line.label.starts_with("Slot ")) text_row(line.label.c_str(), "%s", line.value.c_str());
    }
    if (open) ImGui::EndTable();
}

void draw_shape_group(const ui::SceneObjectRef& group) {
    const CardScope card("shape.card", "Shape group", {.icon = ICON_LC_SHAPES, .collapsible = false});
    ImGui::PushTextWrapPos(0.f);
    kit::TextColored(to_vec4(tok::text_dim), "Part of the level's scene: it cannot be moved or edited here yet.");
    ImGui::PopTextWrapPos();
    if (begin_fields("##shape_group")) {
        setup_columns();
        text_row("Key", "%s", kit::IdName(group.key).c_str());
        ImGui::EndTable();
    }
}

ImVec2 g_backdrop_toggle_spot{-1.f, -1.f};

// Copied once per document revision (backdrop_draws() returns a fresh vector), refetched while still empty.
const std::vector<render::LiveScene::BackdropDraw>& backdrop_draws(Shell& s) {
    static std::vector<render::LiveScene::BackdropDraw> draws;
    static u64                                          revision = ~0ull;
    if (revision != s.doc_revision || draws.empty()) {
        draws = s.renderer ? s.renderer->live_scene().backdrop_draws() : std::vector<render::LiveScene::BackdropDraw>{};
        revision = s.doc_revision;
    }
    return draws;
}

void draw_backdrop_card(Shell& s, const ui::SceneObjectRef& object) {
    const std::vector<render::LiveScene::BackdropDraw>& draws = backdrop_draws(s);
    if (object.index >= draws.size()) {
        empty_hint(ICON_LC_MOUSE_POINTER_CLICK, ui_text("inspector.empty"));
        return;
    }
    const render::LiveScene::BackdropDraw& draw = draws[object.index];
    const CardScope card("backdrop.card", "Level backdrop", {.icon = ICON_LC_MOUNTAIN, .collapsible = false});
    // The actions first: on a short Inspector the long notes below would push them out of sight.
    const std::vector<model::BackdropPiece>& hidden = s.controller.document().hidden_backdrop;
    const bool piece_hidden = std::ranges::binary_search(hidden, draw.piece);
    if (piece_hidden) kit::TextColored(to_vec4(tok::warn), ICON_LC_EYE_OFF "  Hidden: export leaves this piece out.");
    if (kit::Button(ui::shown_text(piece_hidden ? ICON_LC_EYE "  Show piece" : ICON_LC_EYE_OFF "  Hide piece"))) {
        set_backdrop_piece_hidden(s, draw.piece, !piece_hidden);
    }
    g_backdrop_toggle_spot = ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f, (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
    if (ImGui::IsItemHovered()) kit::SetTooltip("One undo step. A hidden piece is not drawn here or in the exported level.");
    ImGui::SameLine();
    char show_all[64];
    std::snprintf(show_all, sizeof show_all, "Show all pieces (%zu hidden)", hidden.size());
    if (kit::Button(ui::shown_text(show_all), kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(hidden.empty() ? "No piece is hidden." : nullptr)))
        show_every_backdrop_piece(s);
    // BACKDEL1: Delete takes every held piece (Hierarchy Shift/Ctrl, viewport box), else this one.
    const std::size_t held = std::max<std::size_t>(s.controller.selection().backdrop().size(), 1);
    char delete_label[64];
    if (held == 1) std::snprintf(delete_label, sizeof delete_label, "%s", ICON_LC_TRASH_2 "  Delete piece");
    else std::snprintf(delete_label, sizeof delete_label, ICON_LC_TRASH_2 "  Delete %zu pieces", held);
    if (kit::Button(ui::shown_text(delete_label), kit::Kind::Danger)) delete_selected_backdrop(s, draw.piece);
    if (ImGui::IsItemHovered()) {
        kit::SetTooltip("Removes the piece from the level: its draw and geometry leave the export. One undo step; "
                          "Map settings > Backdrop, sky and fog brings deleted pieces back.");
    }
    if (kit::Button("Frame")) {
        if (const std::optional<Aabb> box = s.renderer->live_scene().backdrop_bounds(object.index)) {
            ViewportView& v = s.viewport;
            const f32 aspect = v.want_height != 0 ? static_cast<f32>(v.want_width) / static_cast<f32>(v.want_height) : 16.f / 9.f;
            v.camera.frame(*box, aspect);
            const Vec3 centre{(box->lo.x + box->hi.x) * 0.5f, (box->lo.y + box->hi.y) * 0.5f, (box->lo.z + box->hi.z) * 0.5f};
            v.orbit_distance = std::max(render::vec3_length(render::vec3_sub(centre, v.camera.eye)), 0.5f);
            redraw_viewport(s);
        }
    }
    ImGui::SameLine();
    if (kit::Button("Hide level backdrop")) {
        set_backdrop_shown(s, false);
        s.controller.clear_selection();
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("Only here in the editor, to see behind it. The map keeps its backdrop. Window > View shows it again.");
    kit::SubHeading("The whole backdrop");
    draw_map_backdrop(s);
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.f);
    kit::TextColored(to_vec4(tok::text_dim),
                       "One piece of the level's own scene meshes: the strips, rings, panels and sky the game draws around the "
                       "play space. It is real geometry but belongs to no object, so it cannot be moved. A piece can be hidden "
                       "or drawn with another material; export carries both.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (begin_fields("##backdrop")) {
        setup_columns();
        text_row("Draw", "%u of %zu", object.index + 1, draws.size());
        if (!new_layout()) {
            field_label("Material");
            {
                const MonoFont mono;
                copyable_text("##material", ui::display_symbol(s.session().names(), draw.material));
            }
            text_row("Shader set", "%s", kit::IdName(draw.shaderset).c_str());
            text_row("Draw order", "%d", draw.sort_priority);
        }
        text_row("Triangles", "%u", draw.triangles);
        if (!new_layout()) text_row("Mesh row", "%u, from index %u", draw.piece.mesh_row, draw.piece.first_index);
        ImGui::EndTable();
    }
    ImGui::Spacing();
    backdrop_material_row(s, draw.piece, draw.material);
    ImGui::Spacing();
}

void draw_part_inspector(Shell& s, const ui::SceneObjectRef& part) {
    const model::Actor* actor = s.session().commands().editor().actor(static_cast<ActorId>(part.key));
    if (actor == nullptr || part.index >= actor->components.size()) {
        empty_hint(ICON_LC_MOUSE_POINTER_CLICK, ui_text("inspector.empty"));
        return;
    }
    const ActorId id = actor->id;
    copyable_text("##part_type", ui::component_display_name(actor->components[part.index]));
    kit::TextColored(to_vec4(tok::text_dim), "One part of a larger object (Alt-click a mesh part, or click its effect, sound or decal icon)");
    if (kit::Button("Select whole object", kit::Kind::Tertiary, kit::Size::Sm)) s.controller.select(std::span<const ActorId>(&id, 1), ui::SelectMode::Replace);
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::BeginChild("##part_body", ImVec2(0, 0), ImGuiChildFlags_None);
    kit::ReserveScrollbar();
    draw_component_cards(s, *actor, actor_locked(s, id), static_cast<int>(part.index));
    ImGui::EndChild();
}

void draw_keep_original_bake(Shell& s, const model::Actor& actor, bool locked);

void draw_bake_notes(Shell& s, const model::Actor& actor, bool locked) {
    const std::vector<ActorId>& unbaked = s.bake->status().unbaked_imports;
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    if (std::binary_search(unbaked.begin(), unbaked.end(), actor.id)) {
        kit::TextWrapped(kit::format("%.*s", static_cast<int>(ui::kUnbakedImportNote.size()), ui::kUnbakedImportNote.data()));
    } else if (const std::string_view note = ui::surface_state_text(ui::surface_state(s.bake->status(), actor.id)); !note.empty()) {
        kit::TextWrapped(kit::format("%.*s", static_cast<int>(note.size()), note.data()));
    }
    if (const std::optional<std::string> note = ui::unbaked_in_game_note(s.bake->bound().lighting.get(), static_cast<u64>(actor.nodeid))) {
        kit::TextWrapped(kit::format("%s", note->c_str()));
    }
    ImGui::PopStyleColor();
    draw_keep_original_bake(s, actor, locked);
}

// The "Keep original bake" pin (Document::kept_bakes): selective rebakes leave a pinned static's lighting as it is.
void draw_keep_original_bake(Shell& s, const model::Actor& actor, bool locked) {
    const bool is_static = std::any_of(actor.components.begin(), actor.components.end(), [](const model::ComponentInstance& c) {
        return c.system == codecs::static_instance_system();
    });
    if (!is_static) return;
    const model::Document& doc = s.session().document();
    std::vector<ActorNameHash> pins = doc.kept_bakes;
    const auto at = std::find(pins.begin(), pins.end(), actor.nodeid);
    bool keep = at != pins.end();
    kit::BeginDisabled(locked, "why.object.locked");
    if (kit::Checkbox(kit::label("Keep original lighting"), &keep)) {
        if (keep) pins.push_back(actor.nodeid);
        else pins.erase(at);
        const char* label = keep ? "Keep original lighting" : "Stop keeping original lighting";
        report(s, s.controller.submit_command(persist::author_set_kept_bakes(doc, std::move(pins), label), label));
    }
    kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip(kit::format("%s", "Finishing only some objects never changes this one: it keeps "
                                "its last finished lighting. Finishing the whole map still changes it."));
    }
}

struct AllocProbe {
    bool          armed{};
    std::uint64_t allocations{};
    int           frames{};
};
AllocProbe g_alloc_probe;

void draw_inspector_body(Shell& s) {
    const auto& actors = s.session().document().actors;
    if (s.session().is_open() && selected_probe(s)) {
        abandon_light_drag(s);
        const CardScope card("probe.card", "Reflection point", {.icon = ICON_LC_APERTURE, .collapsible = false});
        draw_probe_card(s);
        return;
    }
    if (s.session().is_open() && selected_volumetric_light(s) && volsel_mutant() != VolselMutant::NoCard) {
        abandon_light_drag(s);
        draw_volumetric_light_card(s);
        return;
    }
    if (s.session().is_open() && selected_collision(s)) {
        abandon_light_drag(s);
        const CardScope card("collision.card", "Collision shape", {.icon = ICON_LC_BRICK_WALL, .collapsible = false});
        draw_collision_card(s);
        return;
    }
    if (const std::optional<ui::SceneObjectRef> part = s.controller.scene_object();
        s.session().is_open() && part && part->type == ui::SceneObjectRef::Type::StaticStrip) {
        abandon_light_drag(s);
        draw_part_inspector(s, *part);
        return;
    }
    if (const std::optional<ui::SceneObjectRef> object = s.controller.scene_object();
        s.session().is_open() && object && object->type == ui::SceneObjectRef::Type::BackdropDraw) {
        abandon_light_drag(s);
        draw_backdrop_card(s, *object);
        return;
    }
    if (const std::optional<ui::SceneObjectRef> object = s.controller.scene_object();
        s.session().is_open() && object && object->type == ui::SceneObjectRef::Type::ShapeGroup) {
        abandon_light_drag(s);
        draw_shape_group(*object);
        return;
    }
    if (s.session().is_open() && s.selected == ui::HierarchyModel::kInvalid && !s.controller.selection().lights().empty()) {
        draw_light_inspector(s, s.controller.selection().lights().back());
        return;
    }
    abandon_light_drag(s);
    if (!s.session().is_open() || s.selected >= actors.size() || s.selected >= s.outline.size()) {
        g_inspector.editing = false;
        kit::EmptyState(ICON_LC_MOUSE_POINTER_CLICK, ui::shown_text(ui_text("inspector.empty")), nullptr);
        if (s.session().is_open()) draw_sound_zones_card(s);
        return;
    }
    const model::Actor& actor = actors[s.selected];
    if (g_inspector.actor != s.selected || g_inspector.revision != s.shown_revision()) {
        if (g_inspector.actor != s.selected) {
            kit::drop_typing();
            g_component_change.refusal.clear();
            if (g_inspector.editing) {
                g_inspector.editing = false;
                s.controller.cancel_transform_preview();
            }
        }
        refresh(s, actor);
    }
    const bool locked = actor_locked(s, actor.id);

    draw_name(s, actor, locked);
    kit::BeginDisabled(locked, "why.object.locked");
    if (begin_fields("##transform")) {
        setup_columns();
        transform_row(s, actor, "Position", 0, "inspector.position");
        transform_row(s, actor, "Rotation", 1, "inspector.rotation");
        transform_row(s, actor, "Scale", 2, "inspector.scale");
        ImGui::EndTable();
    }
    kit::EndDisabled();
    draw_hierarchy_line(s, actor);
    if (ui::sun_misses_new_static(s.session().document(), actor)) {
        kit::BeginBanner(kit::Tone::Warn, ui::shown_text(ui::kSunMissesNewObjects));
        kit::EndBanner();
    }
    draw_missing_component_warning(s, actor);
    draw_component_banners();
    ImGui::Spacing();
    ImGui::Separator();

    ImGui::BeginChild("##inspector_body", ImVec2(0, 0), ImGuiChildFlags_None);
    kit::ReserveScrollbar();
    kit::GroupLabel("BEHAVIOUR");
    draw_component_cards(s, actor, locked);
    draw_canvas_inspector(s, actor.id);
    draw_add_component(s, actor, locked);

    kit::GroupLabel("PHYSICS & COLLISION");
    draw_card_groups(s, actor, locked, GroupSlot::Physics);

    kit::GroupLabel("LOOK");
    draw_look(s, actor, locked);
    commit_pending_colour(s);
    draw_cosmetic_display(s, actor);
    if (s.bake) {
        const CardScope card("insp.baked_lighting", "Finished lighting", {.icon = ICON_LC_SUN, .default_open = true});
        if (card) draw_bake_notes(s, actor, locked);
    }

    kit::GroupLabel("MORE");
    draw_owned_lights(s, actor);
    draw_card_groups(s, actor, locked, GroupSlot::End);
    if (g_group_mutant == inspector_probe::GroupMutant::NoGroups) {
        draw_old_footer_cards(s, actor);
    } else {
        draw_hidden_components();
        // Export mesh... is also on the viewport's right-click menu; here it is a plain row in the body, not a card.
        draw_export_mesh_controls(s);
    }
    {
        const CardScope card("insp.quest", "Quest", {.icon = ICON_LC_HEADSET, .default_open = true});
        if (card) draw_inspector_quest_section(s, actor, locked);
    }

    ImGui::Spacing();
    if (kit::RawFooter("insp.raw")) draw_advanced(s, actor, locked);
    ImGui::EndChild();
}

void draw_inspector(Shell& s) {
    g_drawn_count = 0;
    g_summaries_shown = 0;
    if (g_alloc_probe.armed) alloc_count_begin();
    draw_inspector_body(s);
    if (g_alloc_probe.armed) {
        g_alloc_probe.allocations += alloc_count_end();
        ++g_alloc_probe.frames;
    }
    std::copy_n(g_drawn_cards, g_drawn_count, g_last_drawn);
    std::copy_n(g_drawn_titles, g_drawn_count, g_last_titles);
    g_last_count = g_drawn_count;
}

const PanelRegistration kInspectorPanel{{
    .id = "Inspector",
    .title = "Inspector",
    .icon = ICON_LC_SLIDERS_HORIZONTAL,
    .slot = DockSlot::Right,
    .order = 0,
    .body = draw_inspector,
}};

}  // namespace

namespace inspector_probe {

std::vector<std::pair<std::string, std::string>> group_members(std::string_view group) {
    std::vector<std::pair<std::string, std::string>> members;
    for (const GroupCard& g : g_component_cards.groups) {
        if (g.group->name != group) continue;
        for (int m : g.members) {
            const ComponentCard& card = g_component_cards.cards[static_cast<std::size_t>(m)];
            members.emplace_back(card.id, card.title);
        }
    }
    return members;
}

std::uint64_t allocations() { return g_alloc_probe.allocations; }

void set_mutant(Mutant mutant) {
    g_mutant = mutant == Mutant::Flat ? shell::Mutant::Flat : mutant == Mutant::NoLookLink ? shell::Mutant::NoLookLink : shell::Mutant::None;
}

const std::string& look_material() { return g_inspector.look_material; }

namespace {
const model::Actor* selected_actor(Shell& s) {
    const auto& actors = s.session().document().actors;
    return s.selected < actors.size() ? &actors[s.selected] : nullptr;
}
std::string title_of(int component_index) {
    const ComponentCard* card = card_at(component_index);
    return card != nullptr ? card->title : std::string("component");
}
}  // namespace

bool paste_values(Shell& s, int component_index) {
    const model::Actor* actor = selected_actor(s);
    return actor != nullptr && paste_values_into(s, *actor, component_index, title_of(component_index), actor_locked(s, actor->id));
}

bool remove_component(Shell& s, int component_index) {
    const model::Actor* actor = selected_actor(s);
    return actor != nullptr && remove_component_now(s, *actor, component_index, title_of(component_index));
}

bool reset_to_defaults(Shell& s, int component_index) {
    const model::Actor* actor = selected_actor(s);
    return actor != nullptr && shell::reset_to_defaults(s, *actor, component_index, title_of(component_index), actor_locked(s, actor->id));
}

std::size_t users(Shell& s, int component_index) {
    const model::Actor* actor = selected_actor(s);
    return actor != nullptr ? users_of(s, *actor, component_index).size() : 0;
}

}  // namespace inspector_probe

namespace inspector {
namespace {

ComponentCards& synced_cards(Shell& s, const model::Actor& actor, bool locked) {
    sync_component_cards(s, actor, locked, -1);
    return g_component_cards;
}

CardInfo info_of(const model::Actor& actor, const ComponentCard& card) {
    return {.type = card.editor != nullptr ? card.editor->type_name : std::string_view(),
            .system = actor.components[static_cast<std::size_t>(card.index)].system,
            .order = card.editor != nullptr ? card.editor->order : 1000};
}

const SectionCard* part_named(const ComponentCards& cards, std::string_view title) {
    const auto at = std::ranges::find(cards.sections, title, [](const SectionCard& c) { return c.section->title; });
    return at == cards.sections.end() ? nullptr : &*at;
}

}  // namespace

void sync(Shell& s, const model::Actor& actor) {
    if (g_inspector.actor == s.selected && g_inspector.revision == s.shown_revision()) return;
    if (g_inspector.actor != s.selected) g_component_change.refusal.clear();
    refresh(s, actor);
}

bool has_cards(Shell& s, const model::Actor& actor, bool locked, const CardFilter& wanted) {
    return std::ranges::any_of(synced_cards(s, actor, locked).cards, [&](const ComponentCard& card) { return wanted(info_of(actor, card)); });
}

void draw_cards(Shell& s, const model::Actor& actor, bool locked, const CardFilter& wanted, bool open_first) {
    for (ComponentCard& card : synced_cards(s, actor, locked).cards) {
        if (wanted(info_of(actor, card))) draw_component_card(s, actor, card, locked, open_first);
    }
}

void draw_card_rows(Shell& s, const model::Actor& actor, bool locked, const CardFilter& wanted) {
    for (ComponentCard& card : synced_cards(s, actor, locked).cards) {
        if (wanted(info_of(actor, card))) draw_component_rows(s, card, locked);
    }
}

void draw_card_messages() { draw_component_banners(); }

bool has_part(Shell& s, const model::Actor& actor, bool locked, std::string_view title) {
    return part_named(synced_cards(s, actor, locked), title) != nullptr;
}

void draw_part(Shell& s, const model::Actor& actor, bool locked, std::string_view title) {
    ComponentCards&    cards = synced_cards(s, actor, locked);
    const SectionCard* part = part_named(cards, title);
    if (part == nullptr) return;
    if (part->section->order <= 1) refresh_needs_section(s, cards.targets);
    ImGui::PushID(part->id.c_str());
    ui::inspect::ActorContextHost& context = section_context_for(s, cards.targets, part->section, locked);
    if (context.sync()) part->section->draw(context);
    ImGui::PopID();
}

void draw_physics_body(Shell& s, const model::Actor& actor, bool locked, bool plain) { shell::draw_physics_body(s, actor, locked, plain); }
void draw_collision_body(Shell& s, const model::Actor& actor, bool locked, bool plain) { shell::draw_collision_body(s, actor, locked, plain); }

SolidState solid_state(Shell& s, const model::Actor& actor) {
    if (!g_inspector.collision) return {};
    const CollisionView& view = collision_view(s, actor, *g_inspector.collision);
    SolidState           out{.objects = view.owned.size(), .ids = view.ids};
    if (view.owned.empty()) return out;
    out.stops = view.stops;
    if (view.grab != codecs::GrabClass::Mixed) out.climb = view.grab == codecs::GrabClass::Grabbable;
    return out;
}

void draw_add_component(Shell& s, const model::Actor& actor, bool locked, const char* label) { shell::draw_add_component(s, actor, locked, label, true); }
void draw_cosmetic_display(Shell& s, const model::Actor& actor) { shell::draw_cosmetic_display(s, actor); }
bool has_cosmetic_display() { return !g_inspector.cosmetic_lines.empty(); }
void draw_lighting_notes(Shell& s, const model::Actor& actor, bool locked) {
    if (s.bake) draw_bake_notes(s, actor, locked);
}
void draw_lights_on(Shell& s, const model::Actor& actor) { draw_owned_lights(s, actor); }
void draw_stored_values(Shell& s, const model::Actor& actor, bool locked) { draw_advanced(s, actor, locked); }

void draw_object_ref_row(Shell& s, const model::Actor& actor, bool locked, u64 current_nodeid, const std::function<void(u64)>& chosen) {
    static const ui::inspect::ActorSection kRow{.title = "Moves with"};
    ui::inspect::ActorContextHost&         context = section_context_for(s, std::span(&actor.id, 1), &kRow, locked);
    if (!context.sync()) return;
    if (const std::optional<u64> picked = ui::inspect::object_ref_picker(context, {.current = current_nodeid, .disabled = locked})) chosen(*picked);
    if (const std::optional<ui::inspect::NavTarget> nav = context.take_navigation()) follow_navigation(s, *nav);
}

bool has_own_colours() {
    return std::ranges::any_of(g_colour_sources, [](const bakes::ColourSource& c) {
        return c.kind == bakes::ColourSourceKind::ScriptTeam || c.kind == bakes::ColourSourceKind::InstanceColour || c.kind == bakes::ColourSourceKind::VertexColour;
    });
}

void draw_own_colours(Shell& s, const model::Actor& actor, bool locked) {
    draw_colour_sources(s, actor, locked);
    commit_pending_colour(s);
}

void draw_backdrop(Shell& s) {
    if (const std::optional<ui::SceneObjectRef> object = s.controller.scene_object()) draw_backdrop_card(s, *object);
}
void draw_object_piece(Shell& s) {
    if (const std::optional<ui::SceneObjectRef> object = s.controller.scene_object()) draw_part_inspector(s, *object);
}
void draw_shape_group(Shell& s) {
    if (const std::optional<ui::SceneObjectRef> object = s.controller.scene_object()) shell::draw_shape_group(*object);
}

}  // namespace inspector

}  // namespace echo::shell
