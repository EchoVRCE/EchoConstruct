#include <lucide_icons.h>
// Cards for the most common components without one: dynamic models, team membership, networked physics, hand
// touch impulses, dialogue points, the rules-file list, network bit names, sensor targets, the network bookkeeping components whose every field is runtime state, triggers, tags,
// model swappers, the spectator camera, player navigation, prop input, the kill ticker, input, network variables, pooled
// actors, network ghost detail, reward items and lists. The raw rows stay under Show advanced.
#include "media_editors.hpp"
#include "editor_kit.hpp"
#include "../add_popup.hpp"
#include "../panels.hpp"
#include <ui/event_xref.hpp>
#include <ui/gated_insert.hpp>
#include <ui/door_opening.hpp>
#include <ui/mover_path.hpp>
#include <ui/prefabs.hpp>
#include <ui/quest_badges.hpp>
#include <ui/game_rules.hpp>
#include <ui/file_edits.hpp>
#include <ui/fix_registry.hpp>
#include <ui/preflight.hpp>
#include <ui/controller.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/names.hpp>
#include <ui/object_names.hpp>

#include <imgui.h>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/document-model/game_rules.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/spec-registry/registry.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect {
using namespace editor_kit;
namespace {

template <const std::string_view* Fields, std::size_t N>
void level_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    media::level_values(scope.document(), scope.names(), std::span<const std::string_view>(Fields, N), out);
}
constexpr std::string_view kModelAssetFields[] = {"init.modelasset"};
constexpr std::string_view kModelTransformFields[] = {"init.transformname"};
constexpr SymbolSource     model_transforms = level_symbols<kModelTransformFields, std::size(kModelTransformFields)>;

u64 row_symbol(const model::ComponentInstance& row, std::string_view field) {
    const std::optional<FieldId> id = field_id(row.system, field);
    if (!id) return 0;
    for (const auto& [fid, value] : row.fields) {
        if (fid != *id) continue;
        if (const Symbol64* s = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*s);
        if (const u64* w = std::get_if<u64>(&value.v)) return *w;
    }
    return 0;
}

// The game loads a model's skeleton with it and poses the actor's animation on it: the arena's Team Object (skinned)
// swapped to a rigid model failed to load (EDITORUX6, launch 2), while a rigid screen swapped to the same model loaded.
// So a row is offered only the level's models built on the same skeleton as its own, or rigid ones when it is rigid.
constexpr std::string_view kAnimatedModelNote =
    "This object is animated, so for now it can only use models built on its skeleton (the ones listed). Its materials can "
    "be changed in Details > Look.";

void model_assets(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    media::level_values(scope.document(), scope.names(), kModelAssetFields, out);
    const model::ComponentInstance* row = scope.edited_component();
    if (row == nullptr) return;
    const u64 own = row_symbol(*row, kModelAssetFields[0]);
    const u64 skeleton = scope.model_skeleton(own);
    std::erase_if(out, [&](const SymbolItem& item) { return scope.model_skeleton(item.value) != skeleton; });
    scope.add_other_level_models(own, out);
    if (skeleton != 0 && !perf::mutant("model_note_dropped")) out.push_back({0, std::string(kAnimatedModelNote), {}, true});
}

// The card's "Model: <name> [Change...]" row. The picker's list is built once per open, tab switch or model change,
// not per frame: All levels walks the whole catalog.
enum class ModelTab : u8 { ThisLevel, AllLevels, Imported };
constexpr const char* kModelTabNames[] = {"This level", "All levels", "Imported"};

struct ModelPicker {
    ModelTab                tab = ModelTab::ThisLevel;
    u64                     built_for = 0;
    bool                    stale = true;
    char                    search[64] = {};
    bool                    built_static = false;
    std::vector<SymbolItem> items;
};
ModelPicker g_model_picker;

bool contains_folded_text(std::string_view text, std::string_view needle) {
    if (needle.empty()) return true;
    return !std::ranges::search(text, needle, [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            }).empty();
}

constexpr std::string_view kStaticAssetField = "asset";

// The models this level's static props draw; a static row takes any rigid model.
void static_level_models(const Scope& scope, CsNameHash system, std::vector<SymbolItem>& out) {
    std::vector<u64> models;
    for (const model::Actor& actor : scope.document().actors) {
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != system) continue;
            if (const u64 m = row_symbol(c, kStaticAssetField); m != 0) models.push_back(m);
        }
    }
    std::ranges::sort(models);
    models.erase(std::ranges::unique(models).begin(), models.end());
    for (const u64 m : models) out.push_back({m, display_symbol(scope.names(), m), "Drawn by static props in this level."});
    std::ranges::sort(out, {}, &SymbolItem::label);
}

// The game sizes and lights a static prop from its model's rows in this level. For a model this level has no rows
// for, swap_static_model writes them from the level that draws it and gives the prop its own, in the same undo step.
void carried_models_swap(std::vector<SymbolItem>& out) {
    for (SymbolItem& item : out) {
        if (item.note) continue;
        item.tooltip += " If this level has no rows for it, choosing it brings them from that level, as references to the "
                        "game's own files, and this prop gets rows of its own. No other prop is added.";
    }
}

void model_choices(const Scope& scope, ModelTab tab, u64 own, const model::ComponentInstance& row, bool static_row,
                   std::vector<SymbolItem>& out) {
    out.clear();
    const u64 skeleton = scope.model_skeleton(own);
    if (tab == ModelTab::Imported) {
        for (const model::Resource& r : scope.document().resources) {
            if (r.kind != model::ResourceKind::Mesh || !std::holds_alternative<model::MeshBody>(r.body)) continue;
            const u64 key = static_cast<u64>(r.name);
            if (scope.model_skeleton(key) != skeleton) continue;
            out.push_back({key, display_symbol(scope.names(), key), "A model imported into this project."});
        }
        // An import a static prop here already draws has its asset row (its first placement wrote it), so a swap to
        // it exports as one more placement of the import; one placed nowhere has no row yet.
        if (static_row) {
            std::vector<SymbolItem> drawn;
            static_level_models(scope, row.system, drawn);
            for (SymbolItem& item : out) {
                if (std::ranges::any_of(drawn, [&](const SymbolItem& d) { return d.value == item.value; })) continue;
                item.note = true;
                item.tooltip = "Place this model once from Library > Mine; any static prop can then change to it.";
            }
        }
        if (out.empty()) {
            out.push_back({0, skeleton != 0 ? "This object is animated, so for now it can only use models built on its skeleton" : "No imported models yet",
                           "Import a model from Library > Mine to list it here.", true});
        }
        return;
    }
    if (static_row) static_level_models(scope, row.system, out);
    else media::level_values(scope.document(), scope.names(), kModelAssetFields, out);
    std::erase_if(out, [&](const SymbolItem& item) { return scope.model_skeleton(item.value) != skeleton; });
    if (tab == ModelTab::ThisLevel) return;
    const std::size_t this_level = out.size();
    scope.add_other_level_models(own, out);
    out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(this_level));
    if (static_row) carried_models_swap(out);
    if (out.empty()) {
        out.push_back({0, "Other levels are not indexed yet", "The Library is still reading the game's levels. Try again in a moment.", true});
    }
}

// Draws "Model: <name> [Change...]" and its picker; the model picked, when it differs from `own`.
std::optional<u64> pick_model(EditContext& edit, u64 own, bool static_row, bool can_change, const char* note) {
    char shown[160];
    const std::string_view name = own == 0 ? std::string_view{} : edit.names().lookup(own);
    if (own == 0) std::snprintf(shown, sizeof shown, "None");
    else if (!name.empty())
        std::snprintf(shown, sizeof shown, "%s%.*s", edit.names().unconfirmed(own) ? "~" : "", static_cast<int>(name.size()), name.data());
    else std::snprintf(shown, sizeof shown, "%s", display_symbol(edit.names(), own).c_str());
    ImGui::AlignTextToFramePadding();
    ::echo::shell::kit::TextUnformatted("Model:");
    ImGui::SameLine();
    ::echo::shell::kit::TextUnformatted(::echo::shell::kit::text(shown));
    ImGui::SameLine();
    ::echo::shell::kit::BeginDisabled(edit.locked() || !can_change, "why.model.cannot_change");
    const bool change_clicked = kit::Button("Change...", kit::Kind::Secondary, kit::Size::Sm);
    if (shell::click_rect_recording()) shell::record_click_rect("inspector.change_model");
    if (change_clicked) {
        g_model_picker.stale = true;
        g_model_picker.search[0] = '\0';
        ImGui::OpenPopup("##change_model");
    }
    ::echo::shell::kit::EndDisabled();
    if (!ImGui::BeginPopup("##change_model")) return std::nullopt;
    if (g_model_picker.built_for != own || g_model_picker.built_static != static_row) g_model_picker.stale = true;
    if (ImGui::BeginTabBar("##model_tabs")) {
        for (int t = 0; t < static_cast<int>(std::size(kModelTabNames)); ++t) {
            if (!::echo::shell::kit::BeginTabItem(::echo::shell::kit::label(kModelTabNames[t]))) continue;
            if (g_model_picker.tab != static_cast<ModelTab>(t)) {
                g_model_picker.tab = static_cast<ModelTab>(t);
                g_model_picker.stale = true;
            }
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    if (g_model_picker.stale) {
        model_choices(edit, g_model_picker.tab, own, edit.component(), static_row, g_model_picker.items);
        g_model_picker.built_for = own;
        g_model_picker.built_static = static_row;
        g_model_picker.stale = false;
    }
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    const float width = ImGui::GetFontSize() * 26.f;
    ImGui::SetNextItemWidth(width);
    ::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("##search"), "Search", g_model_picker.search, sizeof g_model_picker.search);
    std::optional<u64> chosen;
    ImGui::BeginChild("##models", ImVec2(width, ImGui::GetFontSize() * 18.f), ImGuiChildFlags_None);
    bool any_shown = false;
    for (const SymbolItem& item : g_model_picker.items) {
        if (!contains_folded_text(item.label, g_model_picker.search)) continue;
        any_shown = true;
        if (item.note) {
            ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", item.label.c_str()));
            if (!item.tooltip.empty() && ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", item.tooltip.c_str()));
            continue;
        }
        ImGui::PushID(static_cast<int>(item.value ^ (item.value >> 32)));
        if (::echo::shell::kit::Selectable(::echo::shell::kit::label(item.label.c_str()), item.value == own)) chosen = item.value;
        if (!item.tooltip.empty() && ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", item.tooltip.c_str()));
        ImGui::PopID();
    }
    if (!any_shown) {
        if (g_model_picker.items.empty()) ::echo::shell::kit::EmptyState(ICON_LC_PACKAGE, "No models to choose",
            ::echo::ui::shown_text(("Import a model in " + std::string(::echo::ui::editor_kit::panel_title("Assets")) + " first, and it shows here.").c_str()));
        else ::echo::shell::kit::EmptyState(ICON_LC_SEARCH, "No model matches", "Try another word.");
    }
    ImGui::EndChild();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
    ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", note));
    ImGui::PopTextWrapPos();
    if (chosen) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    if (chosen == own) return std::nullopt;
    return chosen;
}

// Material swaps belong to the model they were made on (a slot is keyed by that model's material entry), so the new
// model draws its own materials and the old model's swaps stay with the other actors still drawing it.
void model_body(EditContext&) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ::echo::shell::kit::TextWrapped("A new model draws its own materials; material swaps made on the old model stay with it.");
    ImGui::PopStyleColor();
}

}  // namespace

// ── Static model (CStaticInstanceModelCR). The swap goes through author_swap_static_model, never a bare field write:
// the prop's lightmap rows and stock collision were built for the old model.
namespace {

void mover_event_combo(const Scope& scope, const char* label, u64& event, const char* unset);

// What runs the object's platform rows, re-read only when the graphs, the document or the object change.
const std::vector<MoverDriver>& drivers_of(EditorController& c, ActorId actor) {
    static ActorId                  cached_actor{};
    static u64                      cached_graphs = ~0ull, cached_document = ~0ull;
    static std::vector<MoverDriver> drivers;
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const u64 graphs = store != nullptr ? store->revision() : 0;
    if (cached_actor != actor || cached_graphs != graphs || cached_document != c.document_generation()) {
        cached_actor    = actor;
        cached_graphs   = graphs;
        cached_document = c.document_generation();
        drivers = store != nullptr ? mover_drivers(c.document(), *store, c.session().export_map_name(), actor) : std::vector<MoverDriver>{};
    }
    return drivers;
}

// Each driver graph's own triggers, edited in that graph (no second graph).
void driver_rows(ActorContext& ctx, const std::vector<MoverDriver>& drivers, std::string& refusal) {
    if (drivers.size() == 1) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Script graph '%s' runs this mover. Its triggers:", drivers.front().graph.c_str()));
    else ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Controlled by %d scripts. Each one's triggers:", static_cast<int>(drivers.size())));
    for (const MoverDriver& d : drivers) {
        ImGui::PushID(d.graph.c_str());
        if (drivers.size() > 1) kit::SubHeading(ui::shown_text(d.graph.c_str()));
        if (d.triggers.empty()) ::echo::shell::kit::TextDisabled("No event reaches its open or close.");
        for (const MoverTrigger& t : d.triggers) {
            ImGui::PushID(static_cast<int>(t.node));
            ImGui::PushID(static_cast<int>(t.listener));
            const char* role = t.opens ? "Open on" : "Close on";
            if (t.event == 0) {
                ::echo::shell::kit::LabelText(::echo::shell::kit::label(role), ::echo::shell::kit::format("%.*s (node %u)", static_cast<int>(t.type.size()), t.type.data(), t.node));
            } else {
                u64 event = t.event;
                mover_event_combo(ctx, role, event, nullptr);
                if (event != t.event) {
                    const Status s = retarget_mover_trigger(ctx.controller(), editor_event_registry(), d.graph, t.node, event,
                                                            t.opens ? "Mover open event" : "Mover close event", t.listener);
                    refusal = s.ok() || s.diagnostics().empty() ? std::string() : s.diagnostics().front().message;
                }
            }
            ImGui::PopID();
            ImGui::PopID();
        }
        if (!d.triggers.empty()) {
            ::echo::shell::kit::LabelText(::echo::shell::kit::label("Collision off while open"), ::echo::shell::kit::format("%s", d.collision_off_while_open ? "Yes" : "No"));
            if (ImGui::IsItemHovered()) {
                ::echo::shell::kit::SetTooltip(::echo::shell::kit::format(d.collision_off_while_open
                                      ? "The graph turns the object's collision off for the open and back on at the close (a door)."
                                      : "The graph never turns the object's collision off: it stays solid while open (a lift or platform). "
                                        "For a door, add EnableCollision off before the open and on after the close."));
            }
        }
        if (kit::Button("Open graph", kit::Kind::Tertiary, kit::Size::Sm)) {
            ctx.navigate({inspect::NavTarget::Kind::GraphNode, d.asset, d.triggers.empty() ? 0u : d.triggers.front().node});
        }
        ImGui::PopID();
    }
}

// An event picker over the editor's events. The list is built when the popup opens, never on a closed frame.
void mover_event_combo(const Scope& scope, const char* label, u64& event, const char* unset) {
    const script::EventRef* held    = event != 0 ? editor_event_registry().find(event) : nullptr;
    const char*             preview = event == 0 ? unset : held != nullptr ? event_label(*held).c_str() : "(an event this level lacks)";
    if (!::echo::shell::kit::BeginCombo(::echo::shell::kit::gated_label(label), ::echo::shell::kit::opt_text(preview), ImGuiComboFlags_HeightLarge)) {
        if (held != nullptr && ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", held->name.c_str()));
        return;
    }
    static std::vector<SymbolItem> items;
    static char                    filter[64];
    if (ImGui::IsWindowAppearing()) {
        event_symbols(scope, 0xFFFFFFFFu, items);
        filter[0] = '\0';
        ImGui::SetKeyboardFocusHere();
    }
    ::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("##filter"), "Filter", filter, sizeof filter);
    if (unset != nullptr && ::echo::shell::kit::Selectable(::echo::shell::kit::label(unset), event == 0)) event = 0;
    if (items.empty()) kit::EmptyState(nullptr, nullptr, "This level has no events to pick from.");
    for (std::size_t i = 0; i < items.size(); ++i) {
        const SymbolItem& item = items[i];
        if (!mover_event_matches(item.label, filter)) continue;
        ImGui::PushID(static_cast<int>(i));
        if (::echo::shell::kit::Selectable(::echo::shell::kit::label(item.label.c_str()), item.value == event)) event = item.value;
        if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", item.tooltip.c_str()));
        ImGui::PopID();
    }
    ImGui::EndCombo();
}

// What the Movement card shows of the selected mover, re-read only when the object or the document changes.
struct MovementView {
    ActorId                   actor{};
    u64                       document = ~0ull, edits = ~0ull;   // the generation alone misses an in-place row edit
    std::optional<MoverShape> shape;
    bool                      body{};
    bool                      stock_rows{};   // platform rows the editor did not build (a stock catapult's): its level runs them
    std::optional<model::RowsLeftBehind> behind;
    char                      what[160]{};
    u64                       graphs = ~0ull;
    std::optional<DoorOpening> opening;   // as stored; `typed` is what its fields hold until they are left
    DoorOpening               typed;
};

constexpr const char* kOpensWhen[] = {"When somebody comes near", "When the round starts", "When another object says so"};

// What opens the object, in plain words. Every change is one undo step.
void opening_rows(ActorContext& ctx, MovementView& v, std::string& refusal) {
    DoorOpening& want = v.typed;
    bool         changed = false;
    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    if (::echo::shell::kit::BeginCombo(::echo::shell::kit::label("Opens"),
                                       ::echo::shell::kit::opt_text(v.opening ? kOpensWhen[static_cast<int>(v.opening->opens)] : "Nothing opens it yet"))) {
        for (const DoorOpens opens : {DoorOpens::Near, DoorOpens::RoundStart, DoorOpens::ByObject}) {
            const bool held = v.opening && v.opening->opens == opens;
            if (!::echo::shell::kit::Selectable(::echo::shell::kit::label(kOpensWhen[static_cast<int>(opens)]), held) || held) continue;
            want.opens = opens;
            changed = true;
        }
        ImGui::EndCombo();
    }
    const auto number = [&](const char* label, f32& value, f32 low, f32 high, const char* tip) {
        ::echo::shell::kit::InputFloat(::echo::shell::kit::label(label), &value, 0.5f, 1.0f, "%.1f");
        const bool left = ImGui::IsItemDeactivatedAfterEdit();
        if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", tip));
        if (!left) return;
        value = std::clamp(value, low, high);
        changed = true;
    };
    if (v.opening && !changed) {
        if (want.opens == DoorOpens::Near) {
            number("How near (m)", want.distance, 0.5f, 100.0f, "From the middle of the door to each side of its zone. The zone is a trigger zone in the map: drag or stretch it like any other.");
            number("Stays open (s)", want.stays_open, 0.0f, 3600.0f, "Counted from when the last player has left the zone.");
            if (!v.opening->zone) {
                ::echo::shell::kit::TextWrapped("Its zone was deleted, so it stays shut.");
                changed |= kit::Button("Make the zone again", kit::Kind::Secondary, kit::Size::Sm);
            }
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ::echo::shell::kit::TextWrapped("To open for all players at once it needs a server that runs the map's own rules. On any other, it opens only in the game of the player who comes near.");
            ImGui::PopStyleColor();
        } else if (want.opens == DoorOpens::RoundStart) {
            number("Seconds after the start", want.wait, 0.1f, 3600.0f, "Players leave their start places after about 10 seconds. It shuts again before the next round.");
        } else {
            const u64 open_on = want.open_on, close_on = want.close_on;
            mover_event_combo(ctx, "Opens on", want.open_on, "Pick an event");
            mover_event_combo(ctx, "Closes on", want.close_on, "Pick an event");
            changed |= open_on != want.open_on || close_on != want.close_on;
            number("Closes after (s)", want.stays_open, 0.0f, 3600.0f, "It closes by itself after this time. 0: it waits for the event that closes it.");
        }
    }
    ::echo::shell::kit::EndDisabled();
    if (!changed) return;
    const Status s = set_door_opening(ctx.controller(), editor_event_registry(), ctx.actor().id, want, "Change what opens the door");
    refusal = s.ok() || s.diagnostics().empty() ? std::string() : s.diagnostics().front().message;
    v.document = ~0ull;   // read again, also after a refusal
}

void describe(MovementView& v) {
    const MoverShape& s = *v.shape;
    const bool slides = s.offset.x != 0.0f || s.offset.y != 0.0f || s.offset.z != 0.0f;
    const bool turns  = s.turn.x != 0.0f || s.turn.y != 0.0f || s.turn.z != 0.0f;
    const f32  metres = std::sqrt(s.offset.x * s.offset.x + s.offset.y * s.offset.y + s.offset.z * s.offset.z);
    if (slides && turns) {
        std::snprintf(v.what, sizeof v.what, "Slides %.2f m and turns (%.0f, %.0f, %.0f) degrees in %.2f s, and back.", metres, s.turn.x,
                      s.turn.y, s.turn.z, s.duration);
    } else if (turns) {
        std::snprintf(v.what, sizeof v.what, "Turns (%.0f, %.0f, %.0f) degrees in place in %.2f s, and back.", s.turn.x, s.turn.y, s.turn.z,
                      s.duration);
    } else {
        std::snprintf(v.what, sizeof v.what, "Slides %.2f m in %.2f s, and back.", metres, s.duration);
    }
}

// W2-PATH: the Movement card of a path mover and its points in the viewport share this: the plan as edited, re-read
// when the object or the document changes, and the viewport edit the card applies on its next draw.
struct PathEditState {
    ActorId     actor{};
    u64         document = ~0ull, edits = ~0ull;
    PathPlan    plan;
    bool        read{};
    int         drawn_frame = -10;
    const char* pending = nullptr;   // undo label of a viewport edit waiting for the card
    std::string note;                // the last refusal, or the merge notice
    char        what[200]{};
};

PathEditState& path_edit() {
    static PathEditState state;
    return state;
}

void describe_path(PathEditState& e) {
    const PathPlan& p = e.plan;
    f32 total = 0.0f;
    for (const f32 t : p.seconds) total += t;
    const char* then = p.loop == PathLoop::Once ? "and stops" : p.loop == PathLoop::BackAndForth ? "then back, again and again" : "then round again";
    const int   ways = p.loop == PathLoop::BackAndForth ? 2 : 1;
    const bool  clocked = path_slack(p.loop, ways * p.seconds.size(), static_cast<f32>(ways) * total) > 0.0f;
    const char* together = !clocked ? "" : " In a match it can wait before it sets off, so that everybody sees it in the same place.";
    std::snprintf(e.what, sizeof e.what, "Visits %d points in %.1f s, %s. It pauses %.2f s at each point.%s", static_cast<int>(p.points.size()),
                  total, then, kPathLegGuard, together);
}

// The legs into and out of point i become one leg timed as both; the last point of an open path loses its leg in.
void remove_point(PathPlan& p, std::size_t i) {
    if (i == 0 || i >= p.points.size()) return;
    if (i < path_leg_count(p) && i < p.seconds.size()) {
        p.seconds[i - 1] += p.seconds[i];
        p.seconds.erase(p.seconds.begin() + static_cast<std::ptrdiff_t>(i));
    } else if (i - 1 < p.seconds.size()) {
        p.seconds.erase(p.seconds.begin() + static_cast<std::ptrdiff_t>(i - 1));
    }
    p.points.erase(p.points.begin() + static_cast<std::ptrdiff_t>(i));
}

// A point 2 m on past the last one, along the last leg.
void add_point(PathPlan& p) {
    if (p.points.empty()) return;
    const Vec3 last = p.points.back();
    Vec3       way{1.0f, 0.0f, 0.0f};
    if (p.points.size() >= 2) {
        const Vec3 prev = p.points[p.points.size() - 2];
        const Vec3 d{last.x - prev.x, last.y - prev.y, last.z - prev.z};
        const f32  len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        if (len > 0.0f) way = {d.x / len, d.y / len, d.z / len};
    }
    if (p.loop == PathLoop::Loop && !p.seconds.empty()) p.seconds.pop_back();   // the closing leg is re-timed from the new point
    p.points.push_back({last.x + 2.0f * way.x, last.y + 2.0f * way.y, last.z + 2.0f * way.z});
    fit_leg_times(p);
}

// A point halfway along the leg out of point i, the leg's time split between the halves; past the end, add_point.
void insert_point(PathPlan& p, std::size_t i) {
    const std::size_t n = p.points.size();
    if (i >= path_leg_count(p) || i >= p.seconds.size()) {
        add_point(p);
        return;
    }
    const Vec3 a = p.points[i], b = p.points[(i + 1) % n];
    p.seconds[i] *= 0.5f;
    p.seconds.insert(p.seconds.begin() + static_cast<std::ptrdiff_t>(i + 1), p.seconds[i]);
    p.points.insert(p.points.begin() + static_cast<std::ptrdiff_t>(i + 1), Vec3{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f});
}

void apply_path(ActorContext& ctx, PathEditState& e, const char* label) {
    const Status made = make_path_mover(ctx.controller(), editor_event_registry(), e.actor, e.plan, label);
    e.note     = made.diagnostics().empty() ? std::string() : made.diagnostics().front().message;
    e.document = ~0ull;   // re-read the rows: a refusal leaves them as they were
}

// The Movement card of a path mover. Every committed edit (a field, a button, a viewport drag) is one undo step.
const char* quest_line(QuestVerdict verdict) {
    switch (verdict) {
        case QuestVerdict::Converted: return "On Quest: converted.";
        case QuestVerdict::StandIn: return "On Quest: a stand-in.";
        case QuestVerdict::Dropped: return "On Quest: dropped.";
        case QuestVerdict::None: break;
    }
    return nullptr;
}

void show_moving_button(ActorId id) {
    const bool shown = g_shown_path == id;
    if (kit::Button(shown ? ui::UserText("Stop") : ui::UserText("Show it moving"), kit::Kind::Secondary, kit::Size::Sm)) g_show_path_request = id;
    if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Moves it in the view once, at the speed it has in the game. The map stays as it is.");
}

void path_section(ActorContext& ctx) {
    static const CsNameHash kPhysics = codecs::system_of_type("CPhysicsCRWin10");
    PathEditState&      e     = path_edit();
    const model::Actor& actor = ctx.actor();
    EditorController&   c     = ctx.controller();
    e.drawn_frame = ImGui::GetFrameCount();
    if (e.pending != nullptr && e.actor == actor.id && !ctx.locked()) apply_path(ctx, e, std::exchange(e.pending, nullptr));
    e.pending = nullptr;
    if (e.actor != actor.id || e.document != c.document_generation() || e.edits != c.edit_revision()) {
        if (e.actor != actor.id) e.note.clear();
        e.actor    = actor.id;
        e.document = c.document_generation();
        e.edits    = c.edit_revision();
        std::optional<PathShape> shape = path_shape(c.document(), c.session().graphs().get(), c.session().export_map_name(), actor);
        e.read = shape.has_value();
        if (shape) {
            e.plan = std::move(shape->plan);
            describe_path(e);
        }
    }
    if (g_mover_drive_request && *g_mover_drive_request == ctx.targets().front()) {
        g_mover_drive_request.reset();
        ImGui::SetScrollHereY(0.2f);
    }
    if (!e.read) {
        ::echo::shell::kit::TextWrapped("Its path rows do not read back: a row lacks its points or its speed. Make it move, Path builds them again.");
        return;
    }
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", e.what));
    show_moving_button(actor.id);
    const bool body = std::ranges::any_of(actor.components, [](const model::ComponentInstance& row) { return row.system == kPhysics; });
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format(body ? "Collision: its physics body moves with it." : "Collision: it has no physics body of its own, so players pass through it."));
    if (const char* quest = quest_line(quest_verdict(actor.id))) {
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s%s", quest, quest_verdicts_stale(c.document()) ? " (as of the last Quest check)" : ""));
    }
    const char* label = nullptr;
    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    const std::size_t legs = path_leg_count(e.plan);
    for (std::size_t i = 0; i < e.plan.points.size() && label == nullptr; ++i) {
        ImGui::PushID(static_cast<int>(i));
        ImGui::AlignTextToFramePadding();
        ::echo::shell::kit::Text(::echo::shell::kit::format("Point %d", static_cast<int>(i + 1)));
        ImGui::SameLine();
        if (i == 0) {
            ::echo::shell::kit::TextDisabled("where it rests: move the object to move it");
        } else {
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.6f);
            ::echo::shell::kit::InputFloat3(::echo::shell::kit::label("##point"), &e.plan.points[i].x, "%.2f");
            if (ImGui::IsItemDeactivatedAfterEdit()) label = "Move path point";
            ImGui::SameLine();
            ::echo::shell::kit::BeginDisabled(e.plan.points.size() <= 2, "why.path.min_points");
            if (kit::Button("Remove point", kit::Kind::Tertiary, kit::Size::Sm)) {
                remove_point(e.plan, i);
                label = "Remove path point";
            }
            ::echo::shell::kit::EndDisabled();
        }
        if (label == nullptr && i < legs && i < e.plan.seconds.size()) {
            ImGui::SetNextItemWidth(::echo::shell::px(110.0f));
            ::echo::shell::kit::InputFloat(::echo::shell::kit::label("##leg"), &e.plan.seconds[i], 0.0f, 0.0f, "%.2f s");
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                e.plan.seconds[i] = std::clamp(e.plan.seconds[i], kPathMinSeconds, kPathMaxSeconds);
                label = "Path leg time";
            }
            ImGui::SameLine();
            ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("to point %d", static_cast<int>((i + 1) % e.plan.points.size() + 1)));
        }
        ImGui::PopID();
    }
    ::echo::shell::kit::BeginDisabled(e.plan.points.size() >= kPathMaxPoints, "why.path.max_points");
    if (kit::Button("Add point", kit::Kind::Secondary, kit::Size::Sm) && label == nullptr) {
        add_point(e.plan);
        label = "Add path point";
    }
    ::echo::shell::kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ::echo::shell::kit::SetTooltip("Adds a point 2 m past the last one; drag it in the viewport. With a point picked there, Delete removes it "
                          "and Duplicate adds one halfway to the next.");
    }
    int repeat = static_cast<int>(e.plan.loop);
    static const ui::UserText kRepeats[] = {"Once", "Back and forth", "Loop"};
    if (::echo::shell::kit::Combo(::echo::shell::kit::label("Repeat"), &repeat, kRepeats) && label == nullptr) {
        e.plan.loop = static_cast<PathLoop>(repeat);
        fit_leg_times(e.plan);
        label = "Path repeat";
    }
    u64 start = e.plan.start_on;
    mover_event_combo(ctx, "Start on", start, "Round start");
    if (start != e.plan.start_on && label == nullptr) {
        e.plan.start_on = start;
        label = "Path start event";
    }
    ::echo::shell::kit::EndDisabled();
    if (label != nullptr) apply_path(ctx, e, label);
    if (!e.note.empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", e.note.c_str()));
}

bool path_points_visible() {
    const PathEditState& e = path_edit();
    return ImGui::GetCurrentContext() != nullptr && e.read && e.drawn_frame + 1 >= ImGui::GetFrameCount();
}

// The selected path mover's points and legs in the viewport, while its Movement card is open. A drag, Delete or
// Duplicate edits the card's plan, and the card applies it as one undo step on its next draw.
void path_points(OverlayHandleContext& h) {
    constexpr u32 kPointIds = 0x5041'0000u, kLineIds = 0x5041'1000u, kColour = 0x66BB6AFFu;
    PathEditState& e = path_edit();
    if (e.pending != nullptr || std::ranges::find(h.selection(), e.actor) == h.selection().end()) return;
    const std::size_t n = e.plan.points.size();
    for (std::size_t i = 0; i < path_leg_count(e.plan); ++i) {
        Vec3 a = e.plan.points[i], b = e.plan.points[(i + 1) % n];
        (void)h.line(kLineIds + static_cast<u32>(i), a, b, {.colour_rgba = kColour, .dashed = true, .locked = true, .owner = e.actor});
    }
    for (std::size_t i = 0; i < n; ++i) {
        char label[24];
        std::snprintf(label, sizeof label, "Path point %d", static_cast<int>(i + 1));
        Vec3 at = e.plan.points[i];
        const HandleState state = h.point(kPointIds + static_cast<u32>(i), at, {.colour_rgba = kColour, .label = label, .locked = i == 0, .owner = e.actor});
        if (i == 0) continue;
        if (state == HandleState::Dragging) e.plan.points[i] = at;
        if (state == HandleState::Released) {
            e.plan.points[i] = at;
            e.pending = "Move path point";
            return;
        }
        if (state == HandleState::Cancelled) e.document = ~0ull;
        const HandleAction act = h.action(kPointIds + static_cast<u32>(i));
        if (act == HandleAction::Delete && n > 2) {
            remove_point(e.plan, i);
            e.pending = "Remove path point";
            return;
        }
        if (act == HandleAction::Duplicate && n < kPathMaxPoints) {
            insert_point(e.plan, i);
            e.pending = "Add path point";
            return;
        }
    }
}

constexpr std::string_view kReaimLabel = "Make it move from where it stands";

bool editor_built_row(const model::ComponentInstance& row) {
    return row.instance_name == kMoverOpen || row.instance_name == kMoverClose || is_path_leg(row.instance_name);
}

void left_behind_line(ActorContext& ctx, const model::RowsLeftBehind& behind) {
    const f32 dx = behind.at.x - behind.home.x, dy = behind.at.y - behind.home.y, dz = behind.at.z - behind.home.z;
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.25f, 1.0f));
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Its moving rows still start %.2f m away, at %.2f, %.2f, %.2f, where it stood before it was moved. In game it "
                       "jumps back there when it starts moving.",
                       std::sqrt(dx * dx + dy * dy + dz * dz), behind.home.x, behind.home.y, behind.home.z));
    ImGui::PopStyleColor();
    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    if (kit::Button(ui::shown_text(kReaimLabel.data()), kit::Kind::Secondary, kit::Size::Sm)) {
        (void)reaim_platform_rows(ctx.controller(), ctx.targets(), std::string(kReaimLabel));
    }
    ::echo::shell::kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ::echo::shell::kit::SetTooltip("Moves every row's start and end to where the object stands now, keeping their length and direction (one undo step).");
    }
}

// A stock platform's own rows, which its level's scripts run: where each one starts and ends.
void stock_rows_section(const model::Actor& actor) {
    ::echo::shell::kit::TextWrapped("The level's own scripts run these rows. Moving the object carries them with it.");
    for (std::size_t i = 0; i < actor.components.size(); ++i) {
        const model::ComponentInstance& row = actor.components[i];
        const model::PlatformPointFields* points = model::platform_point_fields_of(row.system);
        if (points == nullptr) continue;
        const auto value = [&](FieldId field) -> const Vec3* {
            const auto at = std::ranges::find(row.fields, field, &std::pair<FieldId, model::FieldValue>::first);
            return at != row.fields.end() ? std::get_if<Vec3>(&at->second.v) : nullptr;
        };
        const Vec3* from = value(points->begin);
        const Vec3* to   = value(points->end);
        if (from == nullptr || to == nullptr) continue;
        const auto same = std::count_if(actor.components.begin(), actor.components.begin() + static_cast<std::ptrdiff_t>(i),
                                        [&](const model::ComponentInstance& other) { return other.system == row.system; });
        const ComponentEditor* editor = editor_for(row.system);
        const std::string_view title  = editor != nullptr ? editor->title : std::string_view("Moving platform");
        if (same > 0) ::echo::shell::kit::Text(::echo::shell::kit::format("%.*s #%d", static_cast<int>(title.size()), title.data(), static_cast<int>(same + 1)));
        else ::echo::shell::kit::Text(::echo::shell::kit::format("%.*s", static_cast<int>(title.size()), title.data()));
        ImGui::Indent();
        ::echo::shell::kit::Text(::echo::shell::kit::format("From %.2f, %.2f, %.2f to %.2f, %.2f, %.2f", from->x, from->y, from->z, to->x, to->y, to->z));
        ImGui::Unindent();
    }
}

// One card for everything that moves the object: what it does, the events that run it, its collision, and the
// settings that rebuild its rows in place (its graph is kept). It claims the platform rows it reads, so their raw
// Moving platform cards do not draw beside it.
void movement_section(ActorContext& ctx) {
    static const CsNameHash kPhysics = codecs::system_of_type("CPhysicsCRWin10");
    static MovementView     view;
    static Vec3             offset{0.0f, 3.0f, 0.0f};
    static Vec3             turn{};
    static f32              duration = 2.0f;
    static MoverEvents      drive;
    static std::string      refusal;
    ++g_mover_section_draws;
    if (g_mutant_mover_section_allocates) refusal = std::string(64, 'x');
    const model::Actor& actor = ctx.actor();
    EditorController& c = ctx.controller();
    const u64 graphs = c.session().graphs() != nullptr ? c.session().graphs()->revision() : 0;
    if (view.actor != actor.id || view.document != c.document_generation() || view.edits != c.edit_revision() || view.graphs != graphs) {
        if (view.actor != actor.id) refusal.clear();
        view.graphs     = graphs;
        view.opening    = door_opening(c, actor.id);
        view.typed      = view.opening.value_or(DoorOpening{});
        view.actor      = actor.id;
        view.document   = c.document_generation();
        view.edits      = c.edit_revision();
        view.shape      = mover_shape(actor);
        view.body       = std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return c.system == kPhysics; });
        view.stock_rows = std::ranges::any_of(actor.components, [](const model::ComponentInstance& row) {
            return model::platform_point_fields_of(row.system) != nullptr && !editor_built_row(row);
        });
        view.behind     = model::platform_rows_left_behind(actor, c.import_pose(static_cast<u64>(actor.nodeid)));
        view.what[0]  = '\0';
        if (view.shape) {
            describe(view);
            offset   = view.shape->offset;
            turn     = view.shape->turn;
            duration = view.shape->duration;
        }
    }
    if (view.behind) left_behind_line(ctx, *view.behind);
    if (is_path_mover(actor)) {
        path_section(ctx);
        return;
    }
    if (view.stock_rows && !view.shape) {
        stock_rows_section(actor);
        return;
    }
    const bool requested = g_mover_drive_request && *g_mover_drive_request == ctx.targets().front();
    if (requested) {
        g_mover_drive_request.reset();
        ImGui::SetScrollHereY(0.2f);
    }
    if (view.shape) {
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", view.what));
        if (view.shape->turn.x == 0.0f && view.shape->turn.y == 0.0f && view.shape->turn.z == 0.0f) show_moving_button(actor.id);
    }
    const std::vector<MoverDriver>& drivers = drivers_of(ctx.controller(), actor.id);
    const bool                      plain = view.shape && ctx.targets().size() == 1 && (view.opening || drivers.empty());
    if (plain) opening_rows(ctx, view, refusal);
    if (view.shape && (!plain || ::echo::shell::kit::TreeNode(::echo::shell::kit::label("More##opening")))) {
        ::echo::shell::kit::LabelText(::echo::shell::kit::label("Start"), ::echo::shell::kit::format("%.2f, %.2f, %.2f", view.shape->start.x, view.shape->start.y, view.shape->start.z));
        ::echo::shell::kit::LabelText(::echo::shell::kit::label("End"), ::echo::shell::kit::format("%.2f, %.2f, %.2f", view.shape->end.x, view.shape->end.y, view.shape->end.z));
        if (!drivers.empty()) driver_rows(ctx, drivers, refusal);
        if (plain) ImGui::TreePop();
    }
    if (!view.shape && !drivers.empty()) driver_rows(ctx, drivers, refusal);
    if (drivers.empty() && !plain) ::echo::shell::kit::TextWrapped("Nothing runs it yet. Pick Open on (and Close on) and the same step builds the graph that does; "
                            "building again replaces its rows.");
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format(view.body ? "Collision: its physics body moves with it."
                                 : "Collision: it has no physics body of its own, so players pass through it."));
    kit::SubHeading("Change it");
    ::echo::shell::kit::InputFloat3(::echo::shell::kit::label("Slide offset (m)"), &offset.x, "%.2f");
    ::echo::shell::kit::InputFloat3(::echo::shell::kit::label("Turn (degrees)"), &turn.x, "%.0f");
    if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Degrees around each axis on the open, and back on the close. 0 90 0 is a quarter turn.");
    ::echo::shell::kit::InputFloat(::echo::shell::kit::label("Duration (s)"), &duration, 0.1f, 1.0f, "%.2f");
    if (drivers.empty() && !plain) {
        if (requested) ImGui::SetKeyboardFocusHere();
        mover_event_combo(ctx, "Open on", drive.open_on, "None");
        mover_event_combo(ctx, "Close on", drive.close_on, drive.open_on != 0 ? "Default (round restart)" : "None");
        ::echo::shell::kit::InputFloat(::echo::shell::kit::label("Auto close (s)"), &drive.auto_close, 0.5f, 1.0f, "%.1f");
        if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Seconds after the open before it closes on its own; 0 = it stays open.");
        ::echo::shell::kit::Checkbox(::echo::shell::kit::label("Collision off while open"), &drive.collision_off_while_open);
        if (ImGui::IsItemHovered()) {
            ::echo::shell::kit::SetTooltip("For a door: the game never moves an object's collision, so it is turned off for the open and on after the "
                              "close. Leave it off for a lift or platform, which must stay solid.");
        }
    }
    if (drivers.empty() && !plain && !drives_mover(drive)) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ::echo::shell::kit::TextWrapped("No events picked: only the rows are built, and the object does not move until a graph runs them "
                           "(pick Open on here, or Scripts, From starter, Animated mover).");
        ImGui::PopStyleColor();
    }
    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    if (kit::Button(ui::shown_text(view.shape ? "Apply changes" : "Make it move"), kit::Kind::Secondary, kit::Size::Sm)) {
        BatchScope step(ctx.controller(), "Movement", false);
        Status made = make_driven_mover(ctx.controller(), editor_event_registry(), ctx.targets(), offset, duration,
                                        drivers.empty() && !plain ? drive : MoverEvents{}, "Movement", nullptr, turn);
        // The script waits for the slide's own time, so it is written again.
        if (made.ok() && plain && view.opening && view.opening->opens == DoorOpens::Near)
            made = write_door_opening(ctx.controller(), editor_event_registry(), actor.id, *view.opening, "Movement");
        if (made.ok()) step.commit();
        refusal = made.ok() || made.diagnostics().empty() ? std::string() : made.diagnostics().front().message;
    }
    ::echo::shell::kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ::echo::shell::kit::SetTooltip("Every selected object's rows are rebuilt from these settings, and with Open on its graph is added on the level "
                          "host (one undo step). The graph that already runs it is kept.");
    }
    if (!refusal.empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", refusal.c_str()));
}

bool shows_movement(const model::Actor& a) { return g_mutant_prefab_card_everywhere || is_mover(a); }

bool movement_claims(const model::ComponentInstance& row) {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    return !g_mutant_movement_claims_nothing && row.system == kPlatform &&
           (row.instance_name == kMoverOpen || row.instance_name == kMoverClose || is_path_leg(row.instance_name));
}

const ActorSectionRegistration kMovementSection{
    {.title = "Movement", .applies = shows_movement, .draw = movement_section, .order = 160, .claims = movement_claims}};

// The game's own doors look ready to use and are not.
bool shows_still_door(const model::Actor& a) {
    if (is_mover(a) || !importers::static_model_of(a)) return false;
    std::string name = ui::shown_object_name(a);
    std::ranges::transform(name, name.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return name.find("door") != std::string::npos && name.find("frame") == std::string::npos;
}

void still_door_section(ActorContext&) {
    ::echo::shell::kit::TextWrapped("It doesn't open by itself. For a door that does, take the Sliding door from the Library, under Gameplay.");
}

const ActorSectionRegistration kStillDoorSection{{.title = "Door", .applies = shows_still_door, .draw = still_door_section, .order = 161}};
const HandleOverlayRegistration       kPathPoints{{"Mover path", path_points_visible, path_points}};

Status reaim_rows_fix(EditorController& c, const PreflightFinding& f) {
    if (f.actors.empty()) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "UI.FIX.NO_OBJECT",
                                             "This problem names no object to fix. Select the object and try again.", f.code, {}}});
    }
    return reaim_platform_rows(c, f.actors, std::string(kReaimLabel));
}
// Safe only from the imported pose: the rows are carried by the object's own move and nothing is deleted; one undo puts them back.
const FixHandlerRegistration kReaimRows{PreflightFix::ReaimPlatformRows, reaim_rows_fix, FixSafety::Safe};
const KnownFixRegistration   kLeftBehind{"VAL.MOVER.LEFT_BEHIND", PreflightFix::ReaimPlatformRows, kReaimLabel};
// From a guessed rest row the result can be wrong, so it is offered per object and never runs under Fix all safe.
const FixHandlerRegistration kReaimRowsGuess{PreflightFix::ReaimPlatformRowsGuess, reaim_rows_fix, FixSafety::Unsafe};
const KnownFixRegistration   kLeftBehindUnsure{"VAL.MOVER.LEFT_BEHIND_UNSURE", PreflightFix::ReaimPlatformRowsGuess, kReaimLabel};

}  // namespace

void static_model_body(EditContext& edit) {
    const u64 own = row_symbol(edit.component(), kStaticAssetField);
    const std::optional<u64> chosen =
        pick_model(edit, own, true, own != 0,
                   "The prop is placed again from the new model: its lighting is out of date until the next bake (until then it "
                   "borrows another prop's lighting of that model, or the export asks for a bake), its size (bounds) and collision come from the "
                   "new model, and material swaps made on the old model stay with it. A model from another level that this "
                   "level has no rows for gets them from that level, and the prop borrows the lighting of the baked prop "
                   "nearest it until the next bake.");
    // The change's notices (rows carried from another level, lighting) or its refusal, shown under the row until the
    // next edit, undo or redo.
    static ActorId     noted_actor{};
    static u64         noted_revision = ~0ull;
    static std::string notes;
    const ActorId      actor = edit.actor().id;   // a carried prop grows the actor list, so the reference is not kept
    if (chosen) {
        const Status changed = edit.change_static_model(*chosen, "Change model");
        notes.clear();
        for (const Diagnostic& d : changed.diagnostics()) notes += (notes.empty() ? "" : "\n") + d.message;
        noted_actor = actor;
        noted_revision = edit.controller().edit_revision();
    }
    if (!notes.empty() && noted_actor == actor && noted_revision == edit.controller().edit_revision()) {
        ImGui::PushTextWrapPos(0.f);
        ::echo::shell::kit::TextUnformatted(::echo::shell::kit::text(notes.c_str()));
        ImGui::PopTextWrapPos();
    }
}

namespace {

// ── Dynamic model (CModelCR). Stock rows never use the attachment slots (attach model and name are none, mode 0
// on all 4,541 rows), so those stay raw-only under Show advanced.
FieldSpec kModelFields[] = {   // not const: --cards-mutant model-advanced folds the picker back
    {.field = "init.modelasset", .label = "Model",
     .tooltip = "Model this component draws. The list holds the models moving props in this level draw, then those of "
                "other levels (the export lists their files), and only those built on this model's skeleton: an animated model can "
                "take only a model with the same skeleton, and a rigid model only another rigid one (a skinned prop "
                "swapped to a rigid model made its level fail to load).",
     .widget = Widget::ResourceRef, .source = model_assets},
    {.field = "init.transformname", .label = "Drawn at", .tooltip = "The named point the model is drawn at.",
     .widget = Widget::Symbol, .source = model_transforms},
    {.field = "init.maxattachments", .label = "Attachment slots",
     .tooltip = "How many models can attach to this one at run time (stock: 16 on almost every row, 32 on a few).",
     .widget = Widget::Int, .min = 0.f, .max = 256.f, .speed = 1.f, .advanced = true},
};
constexpr std::string_view kModelHidden[] = {"props_pad28"};

// ── Team membership (CTeamCR, CR15TeamCR): both words are masks over team bits. Stock pairs: a Blue member (1)
// can't be targeted by Blue or the third bit (5), an Orange member (2) by Orange or the third bit (6); 0 is neither.
constexpr EnumItem kTeamBits[] = {
    {0x1u, "Blue", "Team index 0."},
    {0x2u, "Orange", "Team index 1."},
    {0x4u, "Third team", "A third team bit. Stock Blue and Orange members are untargetable by it."},
};
constexpr FieldSpec kTeamFields[] = {
    {.field = "teammembership", .label = "Member of", .tooltip = "The teams this object belongs to. None: it belongs to no team.",
     .widget = Widget::Flags, .items = kTeamBits},
    {.field = "untargetableteams", .label = "Can't be targeted by",
     .tooltip = "Teams whose weapons and turrets ignore this object. Stock team members list their own team, so there is "
                "no friendly fire.",
     .widget = Widget::Flags, .items = kTeamBits},
};
constexpr std::string_view kPad28[] = {"props_pad28"};

// ── Components that hold only runtime bookkeeping (the record is SProperties alone): a description, no fields.
// component_flags is never editable from a card (INSPECT.HIDDEN_EDITABLE), so it stays a raw row too.
void network_id_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Gives this object a network identity so every player's game agrees on it. The id and the pool size "
                       "are assigned by the game; Show advanced lists them.");
}
void network_actor_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("A networked object the game can keep a pool of. The pool size and ids are assigned by the game; "
                       "Show advanced lists them.");
}
void disc_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Marks this object as a disc. The component holds only runtime fields; Show advanced lists them.");
}

// ── Networked physics (CR15NetPhysicsCR). The bits are the engine inspector's names; mode is 0 on all 93 stock rows,
// so it stays a raw row.
constexpr FieldSpec kNetPhysicsFields[] = {
    {.field = "component_flags", .label = "Transferable",
     .tooltip = "Control of the object's physics can pass between players (on 47 of 93 stock rows).", .widget = Widget::Bool,
     .flag_bit = 0x10},
    {.field = "component_flags", .label = "Time offset",
     .tooltip = "Runs the object's networked physics at the time offset goal (on 42 of 93 stock rows).", .widget = Widget::Bool,
     .flag_bit = 0x20},
    {.field = "component_flags", .label = "Smoothing", .tooltip = "Smooths the object's networked motion (on 2 of 93 stock rows).",
     .widget = Widget::Bool, .flag_bit = 0x40},
    {.field = "timeoffsetgoal", .label = "Time offset goal",
     .tooltip = "How far the object's physics runs from the network time when Time offset is on (stock: 0 on 51 rows, -0.05 s on "
                "35, -0.044 s on 5, -0.15 s on 2).",
     .widget = Widget::Float, .min = -1.f, .max = 1.f, .speed = 0.001f, .unit = "s"},
};

// ── Hand touch impulse (CR15ImpulseToHandTouchTypeCR): a header-only record whose one named bit is
// UseWorldSpaceGhostHands.
constexpr FieldSpec kImpulseToHandFields[] = {
    {.field = "component_flags", .label = "World-space ghost hands",
     .tooltip = "Touch impulses use the ghost hands' world-space positions (engine flag UseWorldSpaceGhostHands; off on every "
                "stock row).",
     .widget = Widget::Bool, .flag_bit = 0x10},
};

// ── Dialogue point (CR15DialoguePOICR). The ranges are stored squared; the rows show metres. The requirement's
// three values are the only ones on the 45 stock rows.
void volume_requirements(const Scope&, u32, std::vector<SymbolItem>& out) {
    out = {
        {0x41D2CE33092A031Bull, "Inside", "The player must be inside the point's volumes (38 of 45 stock rows)."},
        {0x2FD89A8B4D7D538Full, "Outside", "The player must be outside the point's volumes (1 stock row)."},
        {0xC8C33E48347C10B5ull, "None", "The volumes don't matter (6 stock rows)."},
    };
}
constexpr FieldSpec range_spec(std::string_view field, std::string_view label, std::string_view tooltip) {
    return {.field = field, .label = label, .tooltip = tooltip, .widget = Widget::Float, .min = 0.f, .max = 10000.f, .speed = 0.05f,
            .unit = "m", .squared = true};
}
constexpr FieldSpec kDialogueFields[] = {
    range_spec("minrangesq", "Minimum distance", "The player must be at least this far from the point (stock 0 to 3 m)."),
    range_spec("maxrangesq", "Maximum distance", "The player must be within this distance of the point (stock 3 to 50 m, 10 km on two rows)."),
    range_spec("farrangesq", "Far distance", "The point's outer distance band (stock 3 to 100 m, 10 km on two rows)."),
    {.field = "volumerequirement", .label = "Volume requirement",
     .tooltip = "Where the player must be relative to the point's volumes (Show advanced lists the boxes and spheres).",
     .widget = Widget::Symbol, .source = volume_requirements},
};
constexpr std::string_view kDialogueHidden[] = {"props_pad28", "poi_pad172"};

// The point's id: up to 128 ASCII bytes stored as 16 little-endian words, idtext_32 .. idtext_152.
std::string dialogue_id(const EditContext& edit) {
    std::string id;
    for (int offset = 32; offset <= 152; offset += 8) {
        const model::FieldValue* v = edit.value("idtext_" + std::to_string(offset));
        const u64* word = v != nullptr ? std::get_if<u64>(&v->v) : nullptr;
        if (word == nullptr) break;
        for (int byte = 0; byte < 8; ++byte) {
            const char c = static_cast<char>((*word >> (8 * byte)) & 0xFFu);
            if (c == '\0') return id;
            id.push_back(c);
        }
    }
    return id;
}
void dialogue_body(EditContext& edit) {
    const std::string id = dialogue_id(edit);
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Dialogue: %s", id.empty() ? "(none)" : id.c_str()));
}

// ── Rules files (CR15NetBalanceSettingsCR): the CJsonResource files the level's rules scripts read, by name. The
// picker offers the names the level already lists and the shared arena rules; an unknown name would leave the
// scripts on their defaults without a word, so there is no free typing.
std::string symbol_label(const NameTable& names, u64 name) {
    const std::string_view known = names.lookup(name);
    if (!known.empty()) return std::string(known);
    return display_symbol(names, name);
}
void rules_files(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    const std::vector<u64> listed = read_balance_list(scope.document());
    const u64              arena_rules = static_cast<u64>(rad_hash(model::rules::kArenaRulesName));
    out.clear();
    for (const u64 name : listed) {
        if (name == 0 || std::ranges::any_of(out, [&](const SymbolItem& item) { return item.value == name; })) continue;
        out.push_back({name, symbol_label(scope.names(), name), "Listed by this level."});
    }
    if (std::ranges::none_of(out, [&](const SymbolItem& item) { return item.value == arena_rules; })) {
        out.push_back({arena_rules, std::string(model::rules::kArenaRulesName), "The arena rules every arena level shares."});
    }
}
void rules_file_row_label(const EditContext& edit, u32 row, std::string& out) {
    const model::FieldValue* v = edit.value(RowRef{"names", row}, "name");
    const Symbol64*          name = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
    char text[24];
    std::snprintf(text, sizeof text, "File %u", row + 1);
    out.assign(text);
    if (name == nullptr || static_cast<u64>(*name) == 0) return;
    out += ": ";
    if (const std::string_view known = edit.names().lookup(static_cast<u64>(*name)); !known.empty()) {
        out += known;
    } else {
        out += display_symbol(edit.names(), static_cast<u64>(*name));
    }
}
constexpr FieldSpec kRulesFileColumns[] = {
    {.field = "name", .label = "File",
     .tooltip = "A rules file by name. The list holds the files this level already reads and the shared arena rules.",
     .widget = Widget::Symbol, .source = rules_files},
};
constexpr ListSpec kRulesFileLists[] = {
    {.table = "names", .label = "Rules files", .item_label = "File", .columns = kRulesFileColumns, .row_label = rules_file_row_label},
};
void rules_files_body(EditContext& edit) {
    ::echo::shell::kit::TextWrapped("The rules files this level's game scripts read. Level edits what the files hold; an exported "
                       "map ships its own copy of its map settings.");
    const u32 rows = edit.row_count("names");
    if (rows == 0) kit::EmptyState(nullptr, "No rules files", "This level's game scripts read no rules files.");
    for (u32 row = 0; row < rows; ++row) {
        const model::FieldValue* v = edit.value(RowRef{"names", row}, "name");
        const Symbol64*          name = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
        if (name == nullptr || static_cast<u64>(*name) == 0) continue;
        ImGui::PushID(static_cast<int>(row));
        if (kit::Button("Edit file", kit::Kind::Secondary, kit::Size::Sm)) request_file_edit(static_cast<u64>(*name));
        if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Opens the file's text in Game files.");
        ImGui::SameLine();
        const std::string_view known = edit.names().lookup(static_cast<u64>(*name));
        if (known.empty()) {
            ::echo::shell::kit::TextUnformatted(::echo::shell::kit::text(display_symbol(edit.names(), static_cast<u64>(*name)).c_str()));
        } else {
            ::echo::shell::kit::Text(::echo::shell::kit::format("%.*s", static_cast<int>(known.size()), known.data()));
        }
        ImGui::PopID();
    }
}

// ── Network bits (CR15NetBitFieldCR): the names of the bits this actor shares over the network. Other components and
// scripts refer to a bit by its name, so the card lists the names and leaves renaming to the raw rows.
void net_bits_body(EditContext& edit) {
    const u32 rows = edit.row_count("names");
    if (rows == 0) {
        kit::EmptyState(nullptr, "No named bits", "This object shares no named bits over the network.");
        return;
    }
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Named bits this object shares over the network (%u). Show advanced lists the raw rows.", rows));
    for (u32 row = 0; row < rows; ++row) {
        const model::FieldValue* v = edit.value(RowRef{"names", row}, "value");
        const Symbol64*          name = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
        const std::string        label = name != nullptr ? symbol_label(edit.names(), static_cast<u64>(*name)) : std::string("-");
        ::echo::shell::kit::BulletText(::echo::shell::kit::format("%s", label.c_str()));
    }
}
void sensor_target_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Marks this object as a target the game's sensors can detect. The component holds only runtime fields; "
                       "Show advanced lists them.");
}
void region_member_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Makes this object a member of a detail region: the region hides it by camera position. The component "
                       "holds only runtime fields; Show advanced lists them.");
}
void static_region_target_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Lets a detail region switch this object's static geometry by camera position. The component holds only "
                       "runtime fields; Show advanced lists them.");
}
void debug_draw_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("A developer debug-draw marker. The component holds only runtime fields; Show advanced lists them.");
}
void dynamic_cover_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Registers this object as dynamic cover in a combat level (one per stock combat level). The component "
                       "holds only runtime fields; Show advanced lists them.");
}

// ── Trigger (CR15TriggerCR): reads the controller triggers of two actors. All 5 stock rows (the combat levels) point at
// the same two actors and use 0.7, so the actor pair sits under Advanced.
constexpr FieldSpec kTriggerFields[] = {
    {.field = "inputthreshold", .label = "Press threshold",
     .tooltip = "How far the controller trigger must be pulled to count as pressed, from 0 (resting) to 1 (fully pulled). "
                "Stock: 0.7 on all 5 rows.",
     .widget = Widget::Slider, .min = 0.f, .max = 1.f},
    {.field = "lefttriggeractor.nodeid", .label = "Left trigger object",
     .tooltip = "The object whose left trigger is read. The same object on all 5 stock rows.", .widget = Widget::ActorRef,
     .advanced = true},
    {.field = "righttriggeractor.nodeid", .label = "Right trigger object",
     .tooltip = "The object whose right trigger is read. The same object on all 5 stock rows.", .widget = Widget::ActorRef,
     .advanced = true},
};
constexpr std::string_view kTriggerHidden[] = {"props_pad28", "pad68", "lefttriggeractor.pad12", "righttriggeractor.pad12"};

// ── Tags (CTagCR, CR15TagCR): names the game finds an actor by. Stock rows carry the game mode (arena, combat,
// Payload), tutorial, or one of three unnamed tags. A tag nothing looks up does nothing, so the picker offers the
// named stock tags and the tags this level already uses, with no free typing.
constexpr std::string_view kTagTypes[] = {"CTagCRWin10", "CR15TagCRWin10"};
constexpr std::string_view kStockTags[] = {"arena", "combat", "Payload", "tutorial"};
void level_tags(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    out.clear();
    const auto add = [&](u64 tag, std::string tooltip) {
        if (tag == 0 || std::ranges::any_of(out, [&](const SymbolItem& item) { return item.value == tag; })) return;
        out.push_back({tag, symbol_label(scope.names(), tag), std::move(tooltip)});
    };
    for (std::string_view type : kTagTypes) {
        const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(type));
        if (layout == nullptr) continue;
        const CsNameHash                     system = registry::system_key_of(*layout);
        const Result<model::NestedFieldRef> leaf = model::NestedAccess::resolve(system, "tags", "value");
        if (!leaf.has_value()) continue;
        for (const model::Actor& actor : scope.document().actors) {
            for (const model::ComponentInstance& component : actor.components) {
                if (component.system != system) continue;
                for (const model::FieldValue* value : model::NestedAccess::read(component, leaf.value())) {
                    if (const Symbol64* tag = std::get_if<Symbol64>(&value->v)) add(static_cast<u64>(*tag), "Used in this level.");
                }
            }
        }
    }
    for (std::string_view name : kStockTags) add(static_cast<u64>(rad_hash(name)), "A tag stock levels use.");
}
// "+ Add Tag" on an empty list (4 of 18 stock CTagCR rows hold none) starts from the first tag the picker offers.
void first_offered_tag(const Scope& scope, model::NestedRow& row) {
    std::vector<SymbolItem> offered;
    level_tags(scope, ~0u, offered);
    model::FieldValue tag;
    tag.kind = registry::ValueKind::Sym;
    tag.v = Symbol64{offered.front().value};
    row.leaves = {{"value", tag}};
}
void tag_row_label(const EditContext& edit, u32 row, std::string& out) {
    const model::FieldValue* v = edit.value(RowRef{"tags", row}, "value");
    const Symbol64*          tag = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
    out = "Tag " + std::to_string(row + 1);
    if (tag != nullptr && static_cast<u64>(*tag) != 0) out += ": " + symbol_label(edit.names(), static_cast<u64>(*tag));
}
constexpr FieldSpec kTagColumns[] = {
    {.field = "value", .label = "Tag",
     .tooltip = "A name the game finds this object by. The list holds the stock tags and the ones this level already uses.",
     .widget = Widget::Symbol, .source = level_tags},
};
constexpr ListSpec kTagLists[] = {
    {.table = "tags", .label = "Tags", .item_label = "Tag", .columns = kTagColumns,
     .init_row = first_offered_tag, .row_label = tag_row_label},
};
void tags_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Names the game finds this object by. Stock levels tag one object with the game mode (arena, combat, "
                       "Payload) or tutorial.");
}

// ── Model swapper (CModelSwapperCR, CR15NetPlayerModelSwapperCR): the player's bracers and backpack, on the global
// and lobby levels. complod and modellod name a detail component by its instance name (~0: none): on the same actor on
// mpl_lobby_b2, while the global level's player swapper names one its actor lacks, so the row's own value stays offered.
template <const std::string_view* Type, const std::string_view* Field>
void own_components(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    out.clear();
    const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(*Type));
    if (layout == nullptr) return;
    const CsNameHash system = registry::system_key_of(*layout);
    for (const model::ComponentInstance& component : scope.actor().components) {
        if (component.system != system) continue;
        const u64 name = static_cast<u64>(component.instance_name);
        out.push_back({name, symbol_label(scope.names(), name), "A component on this object."});
    }
    const model::ComponentInstance* row = scope.edited_component();
    const u64                       own = row != nullptr ? row_symbol(*row, *Field) : 0;
    if (own != 0 && own != ~0ull &&std::ranges::none_of(out, [&](const SymbolItem& item) { return item.value == own; })) {
        out.push_back({own, symbol_label(scope.names(), own), "The level's own value; no component of this name is on this object."});
    }
}
constexpr std::string_view kComponentLodType = "CComponentLODCRWin10";
constexpr std::string_view kModelLodType = "CModelLODCRWin10";
constexpr std::string_view kComplodField = "complod";
constexpr std::string_view kModellodField = "modellod";

constexpr std::string_view kSwapperTypes[] = {"CModelSwapperCRWin10", "CR15NetPlayerModelSwapperCRWin10"};
constexpr std::string_view kStockMaterialParams[] = {"emissive_tint"};
void material_params(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    out.clear();
    const auto add = [&](u64 name, std::string tooltip) {
        if (name == 0 || std::ranges::any_of(out, [&](const SymbolItem& item) { return item.value == name; })) return;
        out.push_back({name, symbol_label(scope.names(), name), std::move(tooltip)});
    };
    for (std::string_view type : kSwapperTypes) {
        const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(type));
        if (layout == nullptr) continue;
        const CsNameHash system = registry::system_key_of(*layout);
        for (std::string_view table : {std::string_view("matreals"), std::string_view("matcolors")}) {
            const Result<model::NestedFieldRef> leaf = model::NestedAccess::resolve(system, table, "value");
            if (!leaf.has_value()) continue;
            for (const model::Actor& actor : scope.document().actors) {
                for (const model::ComponentInstance& component : actor.components) {
                    if (component.system != system) continue;
                    for (const model::FieldValue* value : model::NestedAccess::read(component, leaf.value())) {
                        if (const Symbol64* name = std::get_if<Symbol64>(&value->v)) add(static_cast<u64>(*name), "Used in this level.");
                    }
                }
            }
        }
    }
    for (std::string_view name : kStockMaterialParams) add(static_cast<u64>(rad_hash(name)), "A parameter stock swappers use.");
}
// "+ Add Parameter" on an empty list starts from the first name the picker offers.
void first_material_param(const Scope& scope, model::NestedRow& row) {
    std::vector<SymbolItem> offered;
    material_params(scope, ~0u, offered);
    model::FieldValue name;
    name.kind = registry::ValueKind::Sym;
    name.v = Symbol64{offered.front().value};
    row.leaves = {{"value", name}};
}
template <const std::string_view* Table>
void material_param_row_label(const EditContext& edit, u32 row, std::string& out) {
    const model::FieldValue* v = edit.value(RowRef{*Table, row}, "value");
    const Symbol64*          name = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
    out = "Parameter " + std::to_string(row + 1);
    if (name != nullptr && static_cast<u64>(*name) != 0) out += ": " + symbol_label(edit.names(), static_cast<u64>(*name));
}
constexpr std::string_view kMatRealsTable = "matreals";
constexpr std::string_view kMatColorsTable = "matcolors";
constexpr FieldSpec kSwapperFields[] = {
    {.field = "complod", .label = "Detail by part",
     .tooltip = "The component detail set (a CComponentLOD on this object, by name) the swapped model follows. Stock: named "
                "on the global level's bracers, none on the lobby's.",
     .widget = Widget::Symbol, .source = own_components<&kComponentLodType, &kComplodField>, .none_all_ones = true},
    {.field = "modellod", .label = "Model detail",
     .tooltip = "The model detail set (a CModelLOD on this object, by name) the swapped model follows. Stock: only the global "
                "level's player swapper names one.",
     .widget = Widget::Symbol, .source = own_components<&kModelLodType, &kModellodField>, .none_all_ones = true},
    {.field = "maxallocationsize", .label = "Allocation limit",
     .tooltip = "The swapper's allocation limit. Stock: 20 on every model swapper, 75 or 100 on the player swapper.",
     .widget = Widget::Int64, .min = 1.f, .max = 1000.f, .speed = 1.f, .advanced = true},
};
constexpr FieldSpec kMaterialParamColumns[] = {
    {.field = "value", .label = "Parameter",
     .tooltip = "A material parameter by name. The list holds the names this level's swappers use and emissive_tint.",
     .widget = Widget::Symbol, .source = material_params},
};
constexpr ListSpec kSwapperLists[] = {
    {.table = "matreals", .label = "Material numbers", .item_label = "Parameter", .columns = kMaterialParamColumns,
     .init_row = first_material_param, .row_label = material_param_row_label<&kMatRealsTable>},
    {.table = "matcolors", .label = "Material colours", .item_label = "Parameter", .columns = kMaterialParamColumns,
     .init_row = first_material_param, .row_label = material_param_row_label<&kMatColorsTable>},
};
void swapper_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Lets the game swap this component's model at run time (stock: the player's bracers and backpack). The "
                       "lists name the material parameters, numbers and colours, that the swapper sets on the model.");
}

// ── Spectator camera (CR15NetSpectatorCameraCR): the spectator's controls, cameras and pan camera points. No engine
// source names a camera's leaves: the labels below are what the stock values show (classb_codec.py, SR15NetCamera).
constexpr FieldSpec kPanCameraColumns[] = {
    {.field = "Position", .label = "Position", .tooltip = "Where the spectator's pan camera stands at this point.",
     .widget = Widget::Position, .min = -1000.f, .max = 1000.f, .speed = 0.01f, .unit = "m"},
    {.field = "Orientation", .label = "Rotation", .tooltip = "Which way the pan camera faces at this point.",
     .widget = Widget::Rotation, .unit = "deg"},
    {.field = "Scale", .label = "Scale", .tooltip = "The point's scale. Stock: 1 on mpl_arena_a's first point.", .widget = Widget::Float, .min = 0.01f,
     .max = 100.f, .speed = 0.01f, .unit = "x"},
};
constexpr FieldSpec kNetCameraColumns[] = {
    {.field = "netcam_24", .label = "Position", .tooltip = "Where this spectator camera stands.", .widget = Widget::Position,
     .min = -1000.f, .max = 1000.f, .speed = 0.01f, .unit = "m"},
    {.field = "netcam_8", .label = "Rotation", .tooltip = "Which way this spectator camera faces.", .widget = Widget::Rotation,
     .unit = "deg"},
    {.field = "netcam_96", .label = "Field of view",
     .tooltip = "The camera's field of view. Stock: 84 on 32 of the 34 cameras, 0 on the other two.",
     .widget = Widget::Float, .min = 0.f, .max = 170.f, .speed = 0.1f, .unit = "deg"},
};
// "Camera 2: blue_birdseye"; ~0 is the stock's unnamed first camera.
void net_camera_row_label(const EditContext& edit, u32 row, std::string& out) {
    const model::FieldValue* v = edit.value(RowRef{"cameras", row}, "netcam_0");
    const Symbol64*          name = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
    out = "Camera " + std::to_string(row + 1);
    if (name != nullptr && static_cast<u64>(*name) != ~0ull) out += ": " + symbol_label(edit.names(), static_cast<u64>(*name));
}
constexpr ListSpec kSpectatorLists[] = {
    {.table = "cameras", .label = "Cameras", .item_label = "Camera", .columns = kNetCameraColumns, .min_rows = 1,
     .row_label = net_camera_row_label},
    {.table = "pancameratransforms", .label = "Pan camera points", .item_label = "Point", .columns = kPanCameraColumns,
     .min_rows = 1},
};
void controls_tree(EditContext& ctx) {
    const u32 actions = ctx.row_count("inputs");
    if (actions == 0) {
        kit::EmptyState(nullptr, nullptr, "This component binds no input actions.");
        return;
    }
    const bool open = ::echo::shell::kit::TreeNode(::echo::shell::kit::Id("controls"), ::echo::shell::kit::format("Controls (%u actions)", actions));
    if (ImGui::IsItemHovered()) {
        ::echo::shell::kit::SetTooltip("Each input action and the device controls bound to it. Read only: the bindings stay as stock.");
    }
    if (!open) return;
    for (u32 row = 0; row < actions; ++row) ::echo::shell::kit::BulletText(::echo::shell::kit::format("%s", input_action_label(ctx, row).c_str()));
    ImGui::TreePop();
}

void spectator_body(EditContext& ctx) {
    ::echo::shell::kit::TextWrapped("The spectator's controls, the cameras it switches between and its pan camera points. A camera's "
                       "name, scale and the integer after its field of view stay as stock (Show advanced lists them).");
    controls_tree(ctx);
}

// ── Player navigation (CR15PlayerNavCR): the player's movement on the global levels (2 rows on r14_glb_global_mp, 1 on
// the tutorial; every row holds the same values). Three of its seven events are named by echo-symbols; the other four
// and the four sounds are hashes nothing names.
// The map's events, plus the row's own event when the map's event list lacks it: no event table names these fields,
// so the stock event has no sender there, and the picker must still offer what the row holds.
template <const std::string_view* Field>
void events_with_own(const Scope& scope, u32 filter, std::vector<SymbolItem>& out) {
    event_symbols(scope, filter, out);
    const model::ComponentInstance* row = scope.edited_component();
    const u64                       own = row != nullptr ? row_symbol(*row, *Field) : kNoEvent;
    if (own != 0 && own != kNoEvent && std::ranges::none_of(out, [&](const SymbolItem& item) { return item.value == own; })) {
        out.push_back({own, symbol_label(scope.names(), own), "This row's own event."});
    }
}
template <const std::string_view* Field>
constexpr FieldSpec event_field(std::string_view label, std::string_view tooltip, bool advanced = false) {
    return FieldSpec{.field = *Field, .label = label, .tooltip = tooltip, .widget = Widget::Event, .source = events_with_own<Field>,
                     .allow_new = true, .mint = mint_event, .group = "Events", .advanced = advanced};
}
// One constant per field: a pointer into an array is not a valid template argument.
constexpr std::string_view kNavEvent88 = "eventnames.killplayer";
constexpr std::string_view kNavEvent96 = "eventnames.playerreviving";
constexpr std::string_view kNavEvent104 = "eventnames.touchedinactivecyst";
constexpr std::string_view kNavEvent112 = "eventnames.touchedinactivecreep";
constexpr std::string_view kNavEvent120 = "eventnames.touchedactivecyst";
constexpr std::string_view kNavEvent128 = "eventnames.touchedactivecreep";
constexpr std::string_view kNavEvent136 = "eventnames.cannotboost";
constexpr std::string_view kPressedEvent = "pressedevent";
constexpr std::string_view kReleasedEvent = "releasedevent";
constexpr std::string_view kNavSoundTip = "A 32-bit sound id the movement plays, under the engine's name for it. Read only: "
                                          "nothing in the editor names these ids yet.";
constexpr FieldSpec kPlayerNavFields[] = {
    event_field<&kNavEvent88>("Death event", "Posted when the player dies. Stock: event_glb_player_death."),
    event_field<&kNavEvent96>("Reviving event", "Posted while the player is being revived. Stock: event_glb_player_reviving."),
    event_field<&kNavEvent136>("Cannot boost event", "Posted when the player tries to boost and cannot. Stock: event_glb_player_cannot_boost."),
    event_field<&kNavEvent104>("Touched inactive cyst event",
                               "Posted when the player touches an inactive cyst (engine name touchedinactivecyst). Stock: a hash "
                               "echo-symbols does not name, the same on all 3 rows.", true),
    event_field<&kNavEvent112>("Touched inactive creep event",
                               "Posted when the player touches inactive creep (engine name touchedinactivecreep). Stock: a hash "
                               "echo-symbols does not name, the same on all 3 rows.", true),
    event_field<&kNavEvent120>("Touched active cyst event",
                               "Posted when the player touches an active cyst (engine name touchedactivecyst). Stock: a hash "
                               "echo-symbols does not name, the same on all 3 rows.", true),
    event_field<&kNavEvent128>("Touched active creep event",
                               "Posted when the player touches active creep (engine name touchedactivecreep). Stock: a hash "
                               "echo-symbols does not name, the same on all 3 rows.", true),
    {.field = "initialxf.Position", .label = "Start position", .tooltip = "Where the movement starts. Stock: the origin.",
     .widget = Widget::Position, .min = -1000.f, .max = 1000.f, .speed = 0.01f, .unit = "m", .advanced = true},
    {.field = "initialxf.Orientation", .label = "Start rotation", .tooltip = "Which way the movement starts facing. Stock: no rotation.",
     .widget = Widget::Rotation, .unit = "deg", .advanced = true},
    {.field = "initialxf.Scale", .label = "Start scale", .tooltip = "The start transform's scale. Stock: 1.", .widget = Widget::Float,
     .min = 0.01f, .max = 100.f, .speed = 0.01f, .unit = "x", .advanced = true},
    {.field = "soundnames.rotationspeed", .label = "Rotation speed sound", .tooltip = kNavSoundTip, .widget = Widget::ReadOnly, .group = "Sounds",
     .advanced = true},
    {.field = "soundnames.playerspeed", .label = "Player speed sound", .tooltip = kNavSoundTip, .widget = Widget::ReadOnly, .group = "Sounds",
     .advanced = true},
    {.field = "soundnames.boost", .label = "Boost sound", .tooltip = kNavSoundTip, .widget = Widget::ReadOnly, .group = "Sounds",
     .advanced = true},
    {.field = "soundnames.brake", .label = "Brake sound", .tooltip = kNavSoundTip, .widget = Widget::ReadOnly, .group = "Sounds",
     .advanced = true},
    {.field = "soundnames.thrusterinput", .label = "Thruster input sound", .tooltip = kNavSoundTip, .widget = Widget::ReadOnly, .group = "Sounds",
     .advanced = true},
    {.field = "soundnames.thrusterdirection", .label = "Thruster direction sound", .tooltip = kNavSoundTip, .widget = Widget::ReadOnly, .group = "Sounds",
     .advanced = true},
    {.field = "soundnames.breathingloop", .label = "Breathing loop sound", .tooltip = kNavSoundTip, .widget = Widget::ReadOnly, .group = "Sounds",
     .advanced = true},
    {.field = "soundnames.collision", .label = "Collision sound", .tooltip = kNavSoundTip, .widget = Widget::ReadOnly, .group = "Sounds",
     .advanced = true},
};
void player_nav_body(EditContext& ctx) {
    ::echo::shell::kit::TextWrapped("The player's movement on the global levels. Its events tell scripts when the player dies, is being "
                       "revived or cannot boost. Show advanced lists the cyst and creep events, the start transform and the eight sounds (read only).");
    controls_tree(ctx);
}

// ── Prop input (CR15PropInputCR): a held prop that reads the hand's controls and posts an event on press and on
// release. One stock row (mpl_lobby_b2), which posts evt_trigger_pressed and evt_trigger_released.
constexpr FieldSpec kPropInputFields[] = {
    event_field<&kPressedEvent>("Pressed event", "Posted when the prop's control is pressed. Stock: evt_trigger_pressed."),
    event_field<&kReleasedEvent>("Released event", "Posted when it is released. Stock: evt_trigger_released."),
    {.field = "useindex", .label = "Pressed with index finger", .tooltip = "The index-finger trigger presses the prop. Stock: on.",
     .widget = Widget::Bool, .group = "Controls"},
    {.field = "usethumb", .label = "Thumb", .tooltip = "The thumb presses the prop. Stock: on.", .widget = Widget::Bool,
     .group = "Controls"},
    {.field = "usehand", .label = "Grip", .tooltip = "The hand's grip presses the prop. Stock: on.", .widget = Widget::Bool,
     .group = "Controls"},
};
constexpr std::string_view kPropInputHidden[] = {"props_pad28",          "props_pad412",        "lefthandinput.pad180",
                                                 "righthandinput.pad180", "initdata.left.pad68", "initdata.right.pad140"};
void prop_input_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("A held prop that reads the hand's controls. The hand masks and blenders are unnamed hashes; Show "
                       "advanced lists them.");
}

void kill_ticker_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Keeps the kill ticker of a combat level (one per stock combat level). The component holds only "
                       "runtime fields; Show advanced lists them.");
}

void input_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Lets this object read controller input (ncaInput). The component holds only runtime fields; Show "
                       "advanced lists them.");
}
// ── Pooled actor (CR15NetPooledActorCR): one row per level, on the level's pool owner. Its one field is
// numcustomparams, a 64-bit integer.
constexpr FieldSpec kPooledActorFields[] = {
    {.field = "numcustomparams", .label = "Custom values",
     .tooltip = "How many custom parameters each pooled object carries (engine name numcustomparams). Stock: 3 on the arena, "
                "tutorial and global levels, 1 on the combat levels.",
     .widget = Widget::Int64, .min = 0.f, .max = 64.f, .speed = 1.f},
};
void pooled_actor_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Network pooling for this object (R15NetPooledActor): how many custom parameters each pooled copy "
                       "carries.");
}

// ── Network ghost detail (CR15NetGhostLODCR): 2,817 stock rows, one per networked actor. 35 rows, on the lobby and
// global levels, fill the `custom` list. Each entry names one of the actor's components by its component-space type
// (rad_hash of the engine system's name: instancemodel, ncaModel, ncaSound, CanvasUI, R14NetVoipReceiver) and by its
// instance name. Two r14_glb_global_mp entries name an R14NetVoipReceiver their actor lacks, so the list's own values
// stay offered.
std::string ghost_type_label(const NameTable& names, u64 key) {
    const std::span<const codecs::ComponentSpaceKey> keys = codecs::component_space_keys();
    const auto known = std::ranges::find(keys, key, &codecs::ComponentSpaceKey::key);
    return known != keys.end() ? std::string(known->cs_name) : symbol_label(names, key);
}
std::vector<u64> ghost_list_values(const Scope& scope, std::string_view leaf_name) {
    std::vector<u64>                own_values;
    const model::ComponentInstance* own = scope.edited_component();
    if (own == nullptr) return own_values;
    const Result<model::NestedFieldRef> leaf = model::NestedAccess::resolve(own->system, "custom", leaf_name);
    if (!leaf.has_value()) return own_values;
    for (const model::FieldValue* value : model::NestedAccess::read(*own, leaf.value())) {
        if (const Symbol64* name = std::get_if<Symbol64>(&value->v)) own_values.push_back(static_cast<u64>(*name));
    }
    return own_values;
}
// The actor's other components that a component space can name, in the actor's order.
template <class Visit>
void for_each_ghost_target(const Scope& scope, Visit&& visit) {
    const model::ComponentInstance* own = scope.edited_component();
    for (const model::ComponentInstance& component : scope.actor().components) {
        if (own != nullptr && component.system == own->system) continue;
        if (const codecs::ComponentSpaceKey* key = codecs::component_space_key(component.system)) visit(component, *key);
    }
}
void ghost_component_types(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    out.clear();
    for_each_ghost_target(scope, [&](const model::ComponentInstance&, const codecs::ComponentSpaceKey& key) {
        if (std::ranges::any_of(out, [&](const SymbolItem& item) { return item.value == key.key; })) return;
        std::string_view type = key.type_name;
        if (type.ends_with("Win10")) type.remove_suffix(5);
        out.push_back({key.key, std::string(key.cs_name), "A component type on this object (" + std::string(type) + ")."});
    });
    for (const u64 listed : ghost_list_values(scope, "componenttype")) {
        if (std::ranges::any_of(out, [&](const SymbolItem& item) { return item.value == listed; })) continue;
        out.push_back({listed, ghost_type_label(scope.names(), listed), "Named by this list; no component of this type is on this object."});
    }
}
void ghost_components(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    out.clear();
    std::vector<std::string> types;
    for_each_ghost_target(scope, [&](const model::ComponentInstance& component, const codecs::ComponentSpaceKey& key) {
        const u64  name = static_cast<u64>(component.instance_name);
        const auto same = std::ranges::find(out, name, &SymbolItem::value);
        if (same != out.end()) {
            types[same - out.begin()] += ", " + std::string(key.cs_name);
            return;
        }
        out.push_back({name, symbol_label(scope.names(), name) + " (" + std::string(key.cs_name) + ")", {}});
        types.push_back(std::string(key.cs_name));
    });
    for (std::size_t i = 0; i < out.size(); ++i) out[i].tooltip = "A component on this object, of type " + types[i] + ".";
    for (const u64 listed : ghost_list_values(scope, "component")) {
        if (std::ranges::any_of(out, [&](const SymbolItem& item) { return item.value == listed; })) continue;
        out.push_back({listed, symbol_label(scope.names(), listed), "Named by this list; no component of this name is on this object."});
    }
}
// "+ Add Entry" starts from the actor's first other component, type and name together.
void first_ghost_target(const Scope& scope, model::NestedRow& row) {
    row.leaves.clear();
    for_each_ghost_target(scope, [&](const model::ComponentInstance& component, const codecs::ComponentSpaceKey& key) {
        if (!row.leaves.empty()) return;
        model::FieldValue type;
        type.kind = registry::ValueKind::Sym;
        type.v = Symbol64{key.key};
        model::FieldValue name;
        name.kind = registry::ValueKind::Sym;
        name.v = Symbol64{static_cast<u64>(component.instance_name)};
        row.leaves = {{"componenttype", type}, {"component", name}};
    });
}
void ghost_entry_label(const EditContext& edit, u32 row, std::string& out) {
    const model::FieldValue* type = edit.value(RowRef{"custom", row}, "componenttype");
    const model::FieldValue* name = edit.value(RowRef{"custom", row}, "component");
    const Symbol64*          type_key = type != nullptr ? std::get_if<Symbol64>(&type->v) : nullptr;
    const Symbol64*          instance = name != nullptr ? std::get_if<Symbol64>(&name->v) : nullptr;
    out = "Entry " + std::to_string(row + 1);
    if (type_key != nullptr && instance != nullptr) {
        out += ": " + symbol_label(edit.names(), static_cast<u64>(*instance)) + " (" + ghost_type_label(edit.names(), static_cast<u64>(*type_key)) + ")";
    }
}
constexpr FieldSpec kGhostEntryColumns[] = {
    {.field = "componenttype", .label = "Component type",
     .tooltip = "The type of the named component, by its engine system name. Stock entries use instancemodel, ncaModel, "
                "ncaSound, CanvasUI and R14NetVoipReceiver.",
     .widget = Widget::Symbol, .source = ghost_component_types},
    {.field = "component", .label = "Component",
     .tooltip = "The component on this object, by instance name. Pick one whose type matches the entry's type.",
     .widget = Widget::Symbol, .source = ghost_components},
};
constexpr ListSpec kGhostLodLists[] = {
    {.table = "custom", .label = "Custom entries", .item_label = "Entry", .columns = kGhostEntryColumns,
     .init_row = first_ghost_target, .row_label = ghost_entry_label},
};
void ghost_lod_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Network detail for this object's ghosts, the copies other players' games run (R15NetGhostLOD). The "
                       "custom entries name components of this object by type and name. Stock fills the list on 35 of 2,817 "
                       "rows, on the lobby and global levels (instance models, models, a sound, a name-tag screen, the "
                       "voice receiver), and leaves it empty everywhere else.");
}

void net_var_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("A networked variable the game keeps in sync for this object (R15NetVar). The component holds only "
                       "runtime fields; Show advanced lists them.");
}

// ── Reward item (CR15NetRewardItemCR): the game's cosmetics catalog, 941 rows on one actor of r14_glb_global_root and
// nowhere else. The server decides what a player owns, so the card only names each row: its id, display name and
// description (ASCII stored as 8 little-endian words each), type and rarity. Show advanced keeps the raw rows.
// word_at(offset) is the stored u64 at that byte offset of the 64-byte text, or nullptr.
template <class WordAt>
std::string ascii_from_words(WordAt&& word_at) {
    std::string text;
    for (int offset = 0; offset < 64; offset += 8) {
        const model::FieldValue* v = word_at(offset);
        const u64*               word = v != nullptr ? std::get_if<u64>(&v->v) : nullptr;
        if (word == nullptr) break;
        for (int byte = 0; byte < 8; ++byte) {
            const char c = static_cast<char>((*word >> (8 * byte)) & 0xFFu);
            if (c == '\0') return text;
            text.push_back(c);
        }
    }
    return text;
}
std::string inline_text(const EditContext& edit, std::string_view stem, int first_offset) {
    return ascii_from_words([&](int offset) { return edit.value(std::string(stem) + std::to_string(first_offset + offset)); });
}
constexpr FieldSpec kRewardItemFields[] = {
    {.field = "type", .label = "Type",
     .tooltip = "What kind of cosmetic the item is (stock: booster, bracer, chassis, Decal, Emote, tag, pattern, medal and 10 more).",
     .widget = Widget::ReadOnly},
    {.field = "rarity", .label = "Rarity", .tooltip = "Stock: common, fine, superb, epic, legendary, mythic or default.",
     .widget = Widget::ReadOnly},
};
void reward_item_body(EditContext& edit) {
    const std::string id = inline_text(edit, "id_text_", 40);
    const std::string shown = inline_text(edit, "displayname_", 168);
    const std::string about = inline_text(edit, "description_", 232);
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Item: %s", id.empty() ? "(none)" : id.c_str()));
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Display name: %s", shown.empty() ? "(none)" : shown.c_str()));
    if (!about.empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Description: %s", about.c_str()));
    ::echo::shell::kit::TextWrapped("One row of the game's cosmetics catalog (the global root level holds all 941). The server decides "
                       "what a player owns, so the card is read only; Show advanced lists the raw rows.");
}

// ── List (CListCR): a named list the level's scripts fill and read (73 stock rows on 8 levels). listtype picks which of
// the seven tables holds the items; stock uses int, SYMBOL, REAL2, REAL3 and ACTOR. maxsize is 16 on most rows (20, 25
// and 64 on a few). The card edits the size and the items of the type's own table; the symbol and actor items are
// names nothing in the editor resolves yet, so they stay read only.
void list_item_label(std::string_view stem, u32 row, std::string& out) { out = std::string(stem) + " " + std::to_string(row + 1); }
constexpr FieldSpec kListIntColumns[] = {
    {.field = "value", .label = "Value", .tooltip = "A whole number. Stock int lists start at -1 or 0.", .widget = Widget::Int64},
};
constexpr FieldSpec kListSymbolColumns[] = {
    {.field = "value", .label = "Value", .tooltip = "A name (64-bit hash) the scripts compare. Read only.", .widget = Widget::ReadOnly},
};
constexpr FieldSpec kListReal2Columns[] = {
    {.field = "value.x", .label = "X", .tooltip = "The item's first number.", .widget = Widget::Float, .min = -100000.f, .max = 100000.f,
     .speed = 0.01f},
    {.field = "value.y", .label = "Y", .tooltip = "The item's second number.", .widget = Widget::Float, .min = -100000.f, .max = 100000.f,
     .speed = 0.01f},
};
constexpr FieldSpec kListReal3Columns[] = {
    {.field = "value", .label = "Value", .tooltip = "Three numbers (a position or direction the scripts read).", .widget = Widget::Vec3,
     .min = -100000.f, .max = 100000.f, .speed = 0.01f},
};
constexpr FieldSpec kListActorColumns[] = {
    {.field = "name", .label = "Actor", .tooltip = "An object connection by node name. Read only.", .widget = Widget::ReadOnly},
};
struct ListKind {
    std::string_view type_name;
    ListSpec         list;
};
const ListKind kListKinds[] = {
    {"int", {.table = "ints", .label = "Items", .item_label = "Item", .columns = kListIntColumns, .reorderable = true,
             .row_label = [](const EditContext&, u32 row, std::string& out) { list_item_label("Item", row, out); }}},
    {"SYMBOL", {.table = "symbols", .label = "Items", .item_label = "Item", .columns = kListSymbolColumns,
                .row_label = [](const EditContext&, u32 row, std::string& out) { list_item_label("Item", row, out); }}},
    {"REAL2", {.table = "real2s", .label = "Items", .item_label = "Item", .columns = kListReal2Columns, .reorderable = true,
               .row_label = [](const EditContext&, u32 row, std::string& out) { list_item_label("Item", row, out); }}},
    {"REAL3", {.table = "real3s", .label = "Items", .item_label = "Item", .columns = kListReal3Columns, .reorderable = true,
               .row_label = [](const EditContext&, u32 row, std::string& out) { list_item_label("Item", row, out); }}},
    {"ACTOR", {.table = "actorlist", .label = "Items", .item_label = "Item", .columns = kListActorColumns,
               .row_label = [](const EditContext&, u32 row, std::string& out) { list_item_label("Item", row, out); }}},
};
constexpr FieldSpec kListFields[] = {
    {.field = "maxsize", .label = "Maximum size",
     .tooltip = "The most items the list holds (engine name maxsize). Stock: 16 on most lists, 20, 25 or 64 on a few.",
     .widget = Widget::Int64, .min = 1.f, .max = 4096.f, .speed = 1.f},
    {.field = "listtype", .label = "Item type", .tooltip = "Which kind of item the list holds: int, SYMBOL, REAL2, REAL3 or ACTOR in stock. "
                                                          "Read only: the items live in a different table per type.",
     .widget = Widget::ReadOnly},
};
void list_body(EditContext& edit) {
    const u64 type = row_symbol(edit.component(), "listtype");
    for (const ListKind& kind : kListKinds) {
        if (static_cast<u64>(rad_hash(kind.type_name)) != type) continue;
        edit.list(kind.list);
        return;
    }
    ::echo::shell::kit::TextWrapped("The editor has no item table for this list type; Show advanced lists the raw rows.");
}

}  // namespace

std::string next_free_name(std::string_view wanted, const std::function<bool(u64)>& taken) {
    std::string name(wanted);
    for (int n = 2; taken(static_cast<u64>(rad_hash(name))); ++n) name = std::string(wanted) + "_" + std::to_string(n);
    return name;
}

namespace {

// On the stack: the bodies print these every frame.
struct SymbolText {
    char        text[128];
    const char* c_str() const { return text; }
};

SymbolText symbol_text(const NameTable& names, const model::FieldValue* v) {
    SymbolText out;
    u64        raw = 0;
    if (const Symbol64* s = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr) raw = static_cast<u64>(*s);
    else if (const u64* w = v != nullptr ? std::get_if<u64>(&v->v) : nullptr) raw = *w;
    else {
        std::snprintf(out.text, sizeof out.text, "?");
        return out;
    }
    if (const std::string_view known = names.lookup(raw); !known.empty())
        std::snprintf(out.text, sizeof out.text, "%.*s", static_cast<int>(known.size()), known.data());
    else std::snprintf(out.text, sizeof out.text, "%s", display_symbol(names, raw).c_str());
    return out;
}

void holo_bit_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("A networked holo bit (R15NetHoloBit; mpl_arena_a and mpl_tutorial_arena hold 26 each). The component "
                       "holds only runtime fields; Show advanced lists them.");
}

// ── JSON settings (CJsonConfigCR): one JSON settings asset per row, 22 stock rows. r14_glb_global_mp holds 20 on one
// actor (mp_arena_ai_difficulty, mp_equipment, mp_weapon_settings ...), the global root and tutorial levels one each.
// The asset itself stays read only; its text opens in the File Editor panel.
constexpr FieldSpec kJsonConfigFields[] = {
    {.field = "asset", .label = "Settings file",
     .tooltip = "The settings file this loads. The list above has every file this map can use.",
     .widget = Widget::Symbol, .advanced = true},
};
void json_config_body(EditContext& edit) {
    if (g_json_config_picker != nullptr) g_json_config_picker(edit.targets());
    else ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("File: %s", symbol_text(edit.names(), edit.value("asset")).c_str()));
    ::echo::shell::kit::TextWrapped("A file of game settings, such as the bots' skill, equipment or weapons.");
    const model::FieldValue* v = edit.value("asset");
    const Symbol64*          asset = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
    if (asset == nullptr || static_cast<u64>(*asset) == 0) return;
    if (kit::Button("Edit file", kit::Kind::Secondary, kit::Size::Sm)) request_file_edit(static_cast<u64>(*asset));
    if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Opens the file's text in Game files.");
}

// ── Blackboard (CBlackboardCR): named values a level's scripts and AI read, 20 stock rows on 4 levels. Each entry is a
// key symbol and a value: r14_glb_global_mp's one blackboard holds the AI bots' tuning (78 numbers such as
// shotaccuracy, and the symbol rset = aggressive); the menu levels and mpl_lobby_b2 hold UI flags and texts. Entries are
// edited in place by key. Add entry names a new key (a taken name gets the next free one) and the row is written when
// its first value is set; Remove drops a row.
struct BlackboardTable {
    std::string_view table, key, value, heading, tooltip;
    Widget           widget;
};
constexpr BlackboardTable kBlackboardTables[] = {
    {"reals", "SBlackboardReal_0", "SBlackboardReal_8", "Numbers", "A number the scripts or AI read by this name.", Widget::Float},
    {"ints", "SBlackboardInt_0", "SBlackboardInt_8", "Whole numbers", "A whole number the scripts read by this name (stock: 0 or -1).",
     Widget::Int64},
    {"flags", "SBlackboardFlag_0", "SBlackboardFlag_8", "Switches", "On or off, read by the scripts under this name.", Widget::Bool},
    {"symbols", "SBlackboardSymbol_0", "SBlackboardSymbol_8", "Names",
     "A name (64-bit hash) the scripts compare. Read only: the editor cannot list the names a script accepts.", Widget::ReadOnly},
};
// keyed() inserts a row for a key it cannot find, so a row whose key does not read is skipped, never drawn as key 0.
std::optional<u64> blackboard_key(const EditContext& edit, RowRef row, std::string_view key_leaf) {
    const model::FieldValue* v = edit.value(row, key_leaf);
    const Symbol64*          key = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
    return key != nullptr ? std::optional(static_cast<u64>(*key)) : std::nullopt;
}
// A new entry waiting for its first value; keyed() writes its row on that commit.
struct PendingEntry {
    ActorId          actor{};
    int              component = -1;
    std::string_view table;
    u64              key = 0;
    std::string      name;
};

void blackboard_body(EditContext& edit) {
    static PendingEntry pending;
    static char         new_name[64] = {};
    ::echo::shell::kit::TextWrapped("Named values the level's scripts and AI read, by name. A script reads an entry only under the name it "
                       "asks for.");
    if (pending.actor != edit.actor().id || pending.component != edit.component_index()) pending = {};
    for (const BlackboardTable& t : kBlackboardTables) {
        const u32 rows = edit.row_count(t.table);
        char heading[64];
        std::snprintf(heading, sizeof heading, "%.*s (%u)", static_cast<int>(t.heading.size()), t.heading.data(), rows);
        kit::SubHeading(ui::shown_text(heading));
        if (rows == 0) kit::EmptyState(nullptr, nullptr, "Nothing is stored in this table yet.");
        ImGui::PushID(t.table.data(), t.table.data() + t.table.size());
        const FieldSpec base{.field = t.value, .tooltip = t.tooltip, .widget = t.widget, .min = -100000.f, .max = 100000.f,
                             .speed = t.widget == Widget::Float ? 0.01f : 1.f};
        for (u32 r = 0; r < rows; ++r) {
            const RowRef             row{t.table, r};
            const std::optional<u64> key = blackboard_key(edit, row, t.key);
            if (!key) continue;
            const SymbolText label = symbol_text(edit.names(), edit.value(row, t.key));
            FieldSpec        spec = base;
            spec.label = label.c_str();
            ImGui::PushID(static_cast<int>(r));
            edit.keyed(t.table, t.key, *key, t.value, spec);
            ImGui::SameLine();
            ::echo::shell::kit::BeginDisabled(edit.locked(), "why.object.locked");
            const bool remove = kit::Button("Remove", kit::Kind::Tertiary, kit::Size::Sm);
            ::echo::shell::kit::EndDisabled();
            ImGui::PopID();
            if (remove) {
                (void)edit.erase_row(row, "Remove blackboard entry");
                break;
            }
        }
        if (pending.table == t.table && edit.find_row(t.table, t.key, pending.key)) pending = {};
        if (pending.table == t.table) {
            FieldSpec spec = base;
            spec.label = pending.name;
            spec.tooltip = "Set its first value to add the entry.";
            edit.keyed(t.table, t.key, pending.key, t.value, spec);
        }
        const bool  can_add = t.widget != Widget::ReadOnly;
        const char* why_not = can_add ? (edit.locked() ? "The map cannot be edited right now." : nullptr)
                                      : "A name entry holds a name a script compares, and the editor cannot list the names a script accepts.";
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.f);
        ::echo::shell::kit::BeginDisabled(why_not != nullptr, "why.table.new_entry_refused");
        ::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("##new_name"), "New entry name", new_name, sizeof new_name);
        ImGui::SameLine();
        const bool add = kit::Button("Add entry", kit::Kind::Secondary, kit::Size::Sm) && new_name[0] != '\0';
        ::echo::shell::kit::EndDisabled();
        if (why_not != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", why_not));
        if (add) {
            const std::string name = next_free_name(new_name, [&](u64 key) { return edit.find_row(t.table, t.key, key).has_value(); });
            pending = {edit.actor().id, edit.component_index(), t.table, static_cast<u64>(rad_hash(name)), name};
            new_name[0] = '\0';
        }
        ImGui::PopID();
    }
    const u32 texts = edit.row_count("strings");
    if (texts == 0) return;
    kit::SubHeading("Texts");
    for (u32 r = 0; r < texts; ++r) {
        const RowRef      row{"strings", r};
        const std::string text = ascii_from_words([&](int offset) { return edit.value(row, "SBlackboardString_" + std::to_string(8 + offset)); });
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s: %s", symbol_text(edit.names(), edit.value(row, "SBlackboardString_0")).c_str(), text.empty() ? "(empty)" : text.c_str()));
    }
}

// ── Placement and culling bookkeeping (EDITORUX18 census: the most common types that had no card). The export writes
// CTransformCR's init pose from the actor's Transform section and carries a moved actor's bounds with it
// (PlacementPoses::derive_record), so the pose stays out of the card and the bounds stay editable.
constexpr FieldSpec kPlacementFields[] = {
    {.field = "staticactor", .label = "Static",
     .tooltip = "Engine flag staticactor: the game treats the object as one that never moves at run time.", .widget = Widget::Bool},
};
constexpr std::string_view kPlacementHidden[] = {"props_pad28", "pad48", "parentxf_pad"};
void placement_body(EditContext& edit) {
    ::echo::shell::kit::TextWrapped("Position, rotation and scale are edited in the Transform section; the export writes them here.");
    const model::FieldValue* parent = edit.value("parentxf_nodeid");
    const Symbol64*          parent_name = parent != nullptr ? std::get_if<Symbol64>(&parent->v) : nullptr;
    if (parent_name != nullptr && static_cast<u64>(*parent_name) != 0 && static_cast<u64>(*parent_name) != ~0ull) {
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Parent transform: %s", symbol_text(edit.names(), parent).c_str()));
    }
}

constexpr FieldSpec kBoundingSphereFields[] = {
    {.field = "centerx", .label = "Centre X", .tooltip = "World X of the sphere the renderer culls this object by.",
     .widget = Widget::Float, .speed = 0.05f, .unit = "m"},
    {.field = "centery", .label = "Centre Y", .tooltip = "World Y of the sphere the renderer culls this object by.",
     .widget = Widget::Float, .speed = 0.05f, .unit = "m"},
    {.field = "centerz", .label = "Centre Z", .tooltip = "World Z of the sphere the renderer culls this object by.",
     .widget = Widget::Float, .speed = 0.05f, .unit = "m"},
    {.field = "radius", .label = "Radius",
     .tooltip = "Radius of the culling sphere. Too small and the object pops out of view while still on screen.",
     .widget = Widget::Float, .min = 0.f, .max = 10000.f, .speed = 0.05f, .unit = "m"},
};
void bounding_sphere_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("The sphere the renderer tests against the view. Moving the object carries it along on export.");
}

constexpr FieldSpec kBoundsBoxFields[] = {
    {.field = "box.b", .label = "Lowest corner", .tooltip = "World-space minimum corner of the object's bounding box.",
     .widget = Widget::Vec3, .speed = 0.05f, .unit = "m"},
    {.field = "box.t", .label = "Highest corner", .tooltip = "World-space maximum corner of the object's bounding box.",
     .widget = Widget::Vec3, .speed = 0.05f, .unit = "m"},
};
void bounds_box_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("The world-space box the level uses for this object's geometry. Moving the object carries it along on export.");
}

constexpr FieldSpec kTextureStreamingFields[] = {
    {.field = "assetname", .label = "Texture set",
     .tooltip = "The streamed texture set this object loads. Read only: it names textures the level's models already use.",
     .widget = Widget::ReadOnly},
};
void texture_streaming_body(EditContext& edit) {
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Texture set: %s", symbol_text(edit.names(), edit.value("assetname")).c_str()));
}

constexpr FieldSpec position_limit(std::string_view field, std::string_view label, std::string_view tooltip) {
    return {.field = field, .label = label, .tooltip = tooltip, .widget = Widget::Int64, .min = 0.f, .max = 100000.f, .speed = 1.f};
}
constexpr FieldSpec kPositionSelectionFields[] = {
    position_limit("maxrequests", "Requests", "How many position requests the AI can have open at once."),
    position_limit("maxrequestscoreentries", "Score entries", "How many scored candidate positions the requests can hold."),
    position_limit("maxrequestgenerators", "Generators", "How many candidate generators the requests can use."),
    position_limit("maxrequestscoringoperations", "Scoring operations", "How many scoring steps the requests can use."),
    position_limit("maxrestrictionvolumes", "Restriction volumes", "How many level volumes can restrict where positions are chosen."),
    position_limit("maxruntimerestrictionvolumes", "Run-time restriction volumes",
                   "How many restriction volumes can be added while the match runs."),
    position_limit("maxrestrictionvolumeintersections", "Volume intersections",
                   "How many restriction-volume overlaps the selection can track."),
};
void position_selection_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Capacity limits for the AI's position selection (where bots choose to stand). Raise one when a busy "
                       "AI match runs out.");
}

void view_cull_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Lets the renderer skip this object when it is outside the camera's view. The component holds only "
                       "runtime fields; Show advanced lists them.");
}
void occlusion_cull_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Lets the renderer skip this object when other geometry hides it. The component holds only runtime "
                       "fields; Show advanced lists them.");
}
void dynamic_region_target_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Lets a detail region switch this moving object's detail by camera position. The component holds only "
                       "runtime fields; Show advanced lists them.");
}
void resource_loader_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("A resource loader the engine runs for this object (17 stock rows on 7 levels). The component holds "
                       "only runtime fields; Show advanced lists them.");
}
void material_type_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("The level's surface material lookup (one per stock level). The component holds only runtime fields; "
                       "Show advanced lists them.");
}
void static_raycast_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Lets the game cast rays against the level's static geometry (one per stock level). The component "
                       "holds only runtime fields; Show advanced lists them.");
}
void path_planner_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("The AI bots' path planner (mpl_arena_a and r14_glb_global_mp). The component holds only runtime "
                       "fields; Show advanced lists them.");
}

// ── Model detail budget (CModelLODCR, 4 rows on r14_glb_global_mp): a budget category and, per detail entry, the polygon
// count it allows. The entry and budget names are engine symbols that other tables refer to, so they stay read only.
constexpr FieldSpec kModelLodFields[] = {
    {.field = "category", .label = "Category", .tooltip = "The budget category these detail entries belong to.", .widget = Widget::ReadOnly},
};
constexpr FieldSpec kModelLodEntryColumns[] = {
    {.field = "lodentry_at0", .label = "Entry", .tooltip = "The detail entry this polygon budget applies to.", .widget = Widget::ReadOnly},
    {.field = "polycount", .label = "Polygons", .tooltip = "How many polygons the entry may draw.", .widget = Widget::Int, .min = 0.f,
     .max = 10000000.f, .speed = 10.f},
};
void model_lod_entry_label(const EditContext& edit, u32 row, std::string& out) {
    char text[160];
    std::snprintf(text, sizeof text, "Entry %u: %s", row + 1, symbol_text(edit.names(), edit.value(RowRef{"lods", row}, "lodentry_at0")).c_str());
    out.assign(text);
}
constexpr ListSpec kModelLodLists[] = {
    {.table = "lods", .label = "Detail entries", .item_label = "Entry", .columns = kModelLodEntryColumns, .row_label = model_lod_entry_label},
};
void model_lod_body(EditContext& edit) {
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Polygon budgets for the models in category %s.", symbol_text(edit.names(), edit.value("category")).c_str()));
}

// Types whose tables hold engine ids with no known names: the card says what the component is and how much it holds.
void detail_region_body(EditContext& edit) {
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("A detail region: it switches its member objects' detail by camera position. It holds %u volume(s), %u "
                       "connected region(s) and %u external region(s) as engine ids; Show advanced lists them.",
                       edit.row_count("volumes"), edit.row_count("regions"), edit.row_count("externalregions")));
}
void actor_juggler_body(EditContext& edit) {
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Moves components between %u object(s) at run time (r14_glb_global_mp). The objects and the %u component "
                       "id(s) it transfers are engine links; Show advanced lists them.",
                       edit.row_count("actors"), edit.row_count("componentstotransfer")));
}
void rx_ai_body(EditContext& edit) {
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("The AI bots' reactions (%u) and behaviours (%u) (r14_glb_global_mp). Their entries are engine ids with "
                       "no known names; Show advanced lists them.",
                       edit.row_count("reactions"), edit.row_count("behaviors")));
}
void plugin_body(EditContext& edit) {
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("A plugin object with its own model (%s) and animation (r14_glb_global_mp and r14_glb_global_tutorial). Its "
                       "model and animation settings are the engine's; Show advanced lists them.",
                       symbol_text(edit.names(), edit.value("model.init.modelasset")).c_str()));
}

void summary_NetPhysicsFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kNetPhysicsFields, 2, buf, cap); }
void summary_TeamFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kTeamFields, 2, buf, cap); }
void summary_TriggerFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kTriggerFields, 2, buf, cap); }

const ComponentEditor kEditors[] = {
    {.type_name = "CModelCR", .title = "Model", .fields = kModelFields, .hidden = kModelHidden, .draw = model_body,
     .order = 59},
    {.type_name = "CTeamCR", .title = "Team", .fields = kTeamFields, .hidden = kPad28, .order = 80, .summary = summary_TeamFields},
    {.type_name = "CR15TeamCR", .title = "Team", .fields = kTeamFields, .hidden = kPad28, .order = 81, .summary = summary_TeamFields},
    {.type_name = "CR15NetIdCR", .title = "Network identity", .hidden = kPad28,
     .draw = network_id_body, .order = 190},
    {.type_name = "CR15NetActorCR", .title = "Network object", .hidden = kPad28,
     .draw = network_actor_body, .order = 191},
    {.type_name = "CR15FrisbeeCR", .title = "Disc", .hidden = kPad28, .draw = disc_body, .order = 82},
    {.type_name = "CR15NetPhysicsCR", .title = "Networked physics", .fields = kNetPhysicsFields, .hidden = kPad28, .order = 83, .summary = summary_NetPhysicsFields},
    {.type_name = "CR15ImpulseToHandTouchTypeCR", .title = "Hand touch impulse", .fields = kImpulseToHandFields, .hidden = kPad28,
     .order = 84},
    {.type_name = "CR15DialoguePOICR", .title = "Dialogue point", .fields = kDialogueFields, .hidden = kDialogueHidden,
     .draw = dialogue_body, .order = 85},
    {.type_name = "CR15NetBalanceSettingsCR", .title = "Rules files", .lists = kRulesFileLists, .hidden = kPad28,
     .draw = rules_files_body, .order = 86},
    {.type_name = "CR15NetBitFieldCR", .title = "Network bits", .hidden = kPad28, .draw = net_bits_body, .order = 192},
    {.type_name = "CR15NetSensorTargetCR", .title = "Sensor target", .hidden = kPad28, .draw = sensor_target_body, .order = 87},
    {.type_name = "CActorRegionLODCR", .title = "Detail region member", .hidden = kPad28, .draw = region_member_body, .order = 193},
    {.type_name = "CStaticLODRegionTargetCR", .title = "Detail region target", .hidden = kPad28,
     .draw = static_region_target_body, .order = 194},
    {.type_name = "CR15NetDebugDrawCR", .title = "Debug draw", .hidden = kPad28, .draw = debug_draw_body, .order = 195},
    {.type_name = "CR15NetDynamicCoverCR", .title = "Dynamic cover", .hidden = kPad28, .draw = dynamic_cover_body, .order = 88},
    {.type_name = "CR15TriggerCR", .title = "Trigger", .fields = kTriggerFields, .hidden = kTriggerHidden, .order = 89, .summary = summary_TriggerFields},
    {.type_name = "CTagCR", .title = "Tags", .lists = kTagLists, .hidden = kPad28, .draw = tags_body, .order = 90},
    {.type_name = "CR15TagCR", .title = "Tags", .lists = kTagLists, .hidden = kPad28, .draw = tags_body, .order = 91},
    {.type_name = "CModelSwapperCR", .title = "Model swapper", .fields = kSwapperFields, .lists = kSwapperLists,
     .hidden = kPad28, .draw = swapper_body, .order = 92},
    {.type_name = "CR15NetPlayerModelSwapperCR", .title = "Player model swapper", .fields = kSwapperFields,
     .lists = kSwapperLists, .hidden = kPad28, .draw = swapper_body, .order = 93},
    {.type_name = "CR15NetSpectatorCameraCR", .title = "Spectator camera", .lists = kSpectatorLists, .hidden = kPad28,
     .draw = spectator_body, .order = 94},
    {.type_name = "CR15PlayerNavCR", .title = "Player navigation", .fields = kPlayerNavFields, .hidden = kPad28,
     .draw = player_nav_body, .order = 95},
    {.type_name = "CR15PropInputCR", .title = "Prop input", .fields = kPropInputFields, .hidden = kPropInputHidden,
     .draw = prop_input_body, .order = 96},
    {.type_name = "CR15NetKillTickerCR", .title = "Kill ticker", .hidden = kPad28, .draw = kill_ticker_body, .order = 97},
    {.type_name = "CInputCR", .title = "Input", .hidden = kPad28, .draw = input_body, .order = 196},
    {.type_name = "CR15NetVarCR", .title = "Network variable", .hidden = kPad28, .draw = net_var_body, .order = 197},
    {.type_name = "CR15NetPooledActorCR", .title = "Pooled object", .fields = kPooledActorFields, .hidden = kPad28,
     .draw = pooled_actor_body, .order = 198},
    {.type_name = "CR15NetGhostLODCR", .title = "Network ghost detail", .lists = kGhostLodLists, .hidden = kPad28,
     .draw = ghost_lod_body, .order = 199},
    {.type_name = "CR15NetRewardItemCR", .title = "Reward item", .fields = kRewardItemFields, .hidden = kPad28,
     .draw = reward_item_body, .order = 200},
    {.type_name = "CListCR", .title = "List", .fields = kListFields, .hidden = kPad28, .draw = list_body, .order = 201},
    {.type_name = "CR15NetHoloBitCR", .title = "Holo bit", .hidden = kPad28, .draw = holo_bit_body, .order = 202},
    {.type_name = "CJsonConfigCR", .title = "JSON settings", .fields = kJsonConfigFields, .hidden = kPad28, .draw = json_config_body,
     .order = 203},
    {.type_name = "CBlackboardCR", .title = "Blackboard", .hidden = kPad28, .draw = blackboard_body, .order = 204},
    {.type_name = "CTransformCR", .title = "Placement", .fields = kPlacementFields, .hidden = kPlacementHidden, .draw = placement_body,
     .order = 205},
    {.type_name = "CBoundingSphereCR", .title = "Bounding sphere", .fields = kBoundingSphereFields, .hidden = kPad28,
     .draw = bounding_sphere_body, .order = 206},
    {.type_name = "CLevelAABBCR", .title = "Bounding box", .fields = kBoundsBoxFields, .hidden = kPad28, .draw = bounds_box_body,
     .order = 207},
    {.type_name = "CTextureStreamingCR", .title = "Texture streaming", .fields = kTextureStreamingFields, .hidden = kPad28,
     .draw = texture_streaming_body, .order = 208},
    {.type_name = "CPositionSelectionCR", .title = "AI position selection", .fields = kPositionSelectionFields, .hidden = kPad28,
     .draw = position_selection_body, .order = 209},
    {.type_name = "CFrustumCullCR", .title = "View culling", .hidden = kPad28, .draw = view_cull_body, .order = 210},
    {.type_name = "COcclusionCullCR", .title = "Occlusion culling", .hidden = kPad28, .draw = occlusion_cull_body, .order = 211},
    {.type_name = "CDynamicLODRegionTargetCR", .title = "Moving detail target", .hidden = kPad28, .draw = dynamic_region_target_body,
     .order = 212},
    {.type_name = "CResourceLoaderCR", .title = "Resource loader", .hidden = kPad28, .draw = resource_loader_body, .order = 213},
    {.type_name = "CMaterialTypeCR", .title = "Material types", .hidden = kPad28, .draw = material_type_body, .order = 214},
    {.type_name = "CStaticRaycastCR", .title = "Static raycast", .hidden = kPad28, .draw = static_raycast_body, .order = 215},
    {.type_name = "CSVOPathPlannerCR", .title = "AI path planner", .hidden = kPad28, .draw = path_planner_body, .order = 216},
    {.type_name = "CModelLODCR", .title = "Model detail budget", .fields = kModelLodFields, .lists = kModelLodLists, .hidden = kPad28,
     .draw = model_lod_body, .order = 217},
    {.type_name = "CLODRegionCR", .title = "Detail region", .hidden = kPad28, .draw = detail_region_body, .order = 218},
    {.type_name = "CActorJugglerCR", .title = "Object juggler", .hidden = kPad28, .draw = actor_juggler_body, .order = 219},
    {.type_name = "CRxAICR", .title = "AI reactions", .hidden = kPad28, .draw = rx_ai_body, .order = 220},
    {.type_name = "CPluginCR", .title = "Plugin", .hidden = kPad28, .draw = plugin_body, .order = 221},
};

template <std::size_t... I>
auto register_all(std::index_sequence<I...>) {
    return std::array<ComponentEditorRegistration, sizeof...(I)>{ComponentEditorRegistration{kEditors[I]}...};
}
const auto kRegistrations = register_all(std::make_index_sequence<std::size(kEditors)>{});

}  // namespace

// Controls rows (SInputActionData): the registry's leaves are positional, but echo-symbols names their values, so
// action_56 is the action, and a binding's binding_0 its device and binding_8 its control.
std::string input_action_label(const EditContext& ctx, u32 row) {
    const RowRef action{"inputs", row};
    std::string  label = symbol_text(ctx.names(), ctx.value(action, "action_56")).c_str();
    const u32    bindings = ctx.row_count("bindings", &action);
    for (u32 b = 0; b < bindings; ++b) {
        const RowRef binding{"bindings", b, &action};
        label += b == 0 ? ": " : ", ";
        label += symbol_text(ctx.names(), ctx.value(binding, "binding_0")).c_str();
        label += ' ';
        label += symbol_text(ctx.names(), ctx.value(binding, "binding_8")).c_str();
    }
    return label;
}

}  // namespace echo::ui::inspect
