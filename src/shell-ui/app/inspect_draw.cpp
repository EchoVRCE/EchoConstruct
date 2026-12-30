#include <ui/audio_parts.hpp>
#include <ui/audition.hpp>
#include <ui/controller.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/inspect_widgets.hpp>
#include <ui/names.hpp>
#include <ui/object_ref.hpp>
#include <ui/object_ref_picker.hpp>
#include <ui/shell_layout.hpp>
#include <ui/enum_names.hpp>
#include <ui/views.hpp>
#include <imgui.h>
#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <limits>
#include <numbers>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::ui::inspect {

namespace {

using Edit = WidgetEdit;

constexpr const char* kMixedFormat = "Mixed";
constexpr std::string_view kLockedReason = "This object is locked. Unlock it to edit.";

std::string_view label_of(const FieldSpec& spec) { return spec.label.empty() ? spec.field : spec.label; }

constexpr f32 kDegreesPerRadian = 180.f / std::numbers::pi_v<f32>;

void scale_angles(model::FieldValue& value, f32 factor) {
    if (f32* f = std::get_if<f32>(&value.v)) {
        *f *= factor;
    } else if (Vec3* v = std::get_if<Vec3>(&value.v)) {
        *v = Vec3{v->x * factor, v->y * factor, v->z * factor};
    }
}

void text(std::string_view s) { ::echo::shell::kit::TextUnformatted(::echo::shell::kit::text(s.data(), s.data() + s.size())); }

void push_id(std::string_view id) { ImGui::PushID(id.data(), id.data() + id.size()); }

void hover_tip(std::string_view tooltip, std::string_view note, std::string_view field_name) {
    if (tooltip.empty() && note.empty() && field_name.empty()) return;
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.f);
    if (!tooltip.empty()) text(tooltip);
    if (!note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.75f, 0.3f, 1.f));
        text(note);
        ImGui::PopStyleColor();
    }
    if (!field_name.empty()) ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("Field: %.*s", static_cast<int>(field_name.size()), field_name.data()));
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

// What the row's widget repeats on hover, so the tooltip shows over the label and the control alike.
struct RowTip { std::string_view tooltip, note, field; };
RowTip g_row;

void label_cell(std::string_view label, RowTip tip, bool dim) {
    const float start = ImGui::GetCursorPosX();
    const float column = std::max(96.f, ImGui::GetContentRegionAvail().x * 0.38f);
    ImGui::AlignTextToFramePadding();
    if (dim) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    text(label);
    if (dim) ImGui::PopStyleColor();
    g_row = tip;
    hover_tip(tip.tooltip, tip.note, tip.field);
    ImGui::SameLine(start + column);
}

void value_width(std::string_view unit, float extra = 0.f) {
    const float unit_width = unit.empty() ? 0.f : ImGui::CalcTextSize(unit.data(), unit.data() + unit.size()).x
                                                      + ImGui::GetStyle().ItemSpacing.x;
    const float reserve = unit_width + extra;
    ImGui::SetNextItemWidth(reserve > 0.f ? -reserve : -FLT_MIN);
}

void unit_after(std::string_view unit) {
    if (unit.empty()) return;
    ImGui::SameLine();
    ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%.*s", static_cast<int>(unit.size()), unit.data()));
}

void widget_tip() { hover_tip(g_row.tooltip, g_row.note, g_row.field); }

Edit result(bool changed, bool released, bool discrete) {
    if (discrete || released) return Edit::Committed;
    return changed ? Edit::Changed : Edit::None;
}

u64 as_u64(const auto& x) { return static_cast<u64>(x); }

const model::FieldValue* field_of(const model::ComponentInstance& instance, FieldId id) {
    for (const auto& [fid, value] : instance.fields) {
        if (fid == id) return &value;
    }
    return nullptr;
}

// ── Colours ──────────────────────────────────────────────────────────────────────────────────────

Edit colour_row(std::string_view label, std::span<f32> c, ColourSpace space, bool hdr, RowTip tip, bool disabled, bool mixed) {
    label_cell(label, tip, false);
    HdrColour h = split_hdr(Vec3{c[0], c[1], c[2]}, space);
    const bool alpha = c.size() > 3 && c[3] >= 0.f;   // a negative alpha is the engine's "unset" marker: kept as is
    float rgba[4] = {h.srgb.x, h.srgb.y, h.srgb.z, alpha ? c[3] : 1.f};
    ImGuiColorEditFlags flags = ImGuiColorEditFlags_Float | ImGuiColorEditFlags_DisplayRGB;
    if (!alpha) flags |= ImGuiColorEditFlags_NoAlpha;
    if (alpha) flags |= ImGuiColorEditFlags_AlphaBar;
    const float intensity_width = hdr ? ImGui::GetFontSize() * 4.5f + ImGui::GetStyle().ItemSpacing.x : 0.f;
    ::echo::shell::kit::BeginDisabled(disabled, "why.field.read_only");
    if (mixed) flags |= ImGuiColorEditFlags_NoInputs;
    value_width({}, intensity_width);
    bool changed = alpha ? ::echo::shell::kit::ColorEdit4(::echo::shell::kit::label("##colour"), rgba, flags) : ::echo::shell::kit::ColorEdit3(::echo::shell::kit::label("##colour"), rgba, flags);
    bool released = ImGui::IsItemDeactivatedAfterEdit();
    widget_tip();
    if (mixed) {
        ImGui::SameLine();
        ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", kMixedFormat));
    }
    if (hdr) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (::echo::shell::kit::DragFloat(::echo::shell::kit::label("##intensity"), &h.intensity, 0.01f, 0.f, FLT_MAX, ::echo::shell::kit::opt_text(mixed ? kMixedFormat : "x%.2f"))) {
            h.intensity = std::max(h.intensity, 0.f);
            changed = true;
        }
        released |= ImGui::IsItemDeactivatedAfterEdit();
        hover_tip("Intensity: multiplies the colour; above 1 is brighter than white.", {}, {});
    }
    ::echo::shell::kit::EndDisabled();
    if (disabled) return Edit::None;
    if (changed) {
        h.srgb = Vec3{rgba[0], rgba[1], rgba[2]};
        const Vec3 stored = join_hdr(h, space);
        c[0] = stored.x;
        c[1] = stored.y;
        c[2] = stored.z;
        if (alpha) c[3] = rgba[3];
    }
    return result(changed, released, false);
}

u8 to_byte(f32 v) { return static_cast<u8>(std::clamp(std::lround(v * 255.f), 0l, 255l)); }

// ── Pickers ──────────────────────────────────────────────────────────────────────────────────────

bool contains_folded(std::string_view hay, const char* needle) {
    const std::size_t n = std::strlen(needle);
    if (n == 0) return true;
    const auto fold = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
    return std::search(hay.begin(), hay.end(), needle, needle + n,
                       [&](char a, char b) { return fold(a) == fold(b); }) != hay.end();
}

std::string symbol_preview(const Scope* scope, u64 value, u64 none, Widget widget) {
    return symbol_value_label(scope != nullptr ? &scope->names() : nullptr, value, none, widget == Widget::SoundSymbol);
}

// The picker row whose "Pick" button started the viewport pick; only it takes the picked actor.
ImGuiID g_pick_row = 0;

struct DrawnSpot {
    ScreenSpot centre;
    int        frame = -1;
};
using DrawnSpots = std::map<std::string, DrawnSpot, std::less<>>;
DrawnSpots g_pick_buttons;     // by field name
DrawnSpots g_advanced_toggles;  // by card title
DrawnSpots g_section_headers;   // by begin_section id

void remember_last_item(DrawnSpots& spots, std::string_view key) {
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 max = ImGui::GetItemRectMax();
    const DrawnSpot drawn{{(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f}, ImGui::GetFrameCount()};
    if (const auto it = spots.find(key); it != spots.end()) it->second = drawn;
    else spots.emplace(std::string(key), drawn);
}

// One open picker at a time, so one cache: the source runs once each time a picker opens.
struct PickerCache {
    ImGuiID                 owner = 0;
    int                     frame = -1;
    std::vector<SymbolItem> items;
    char                    search[64] = {};
    char                    new_name[64] = {};
    std::string             new_refusal;   // why the last "New..." minted nothing
};
PickerCache g_picker;

// Each picker's closed label, by widget id: the name is looked up again only when the value or the document changes.
struct PickerPreview {
    struct Key {
        u64                    value = 0;
        u64                    none = 0;
        const model::Document* doc = nullptr;
        u64                    edit_revision = 0;
        u64                    generation = 0;
        Widget                 widget{};
        bool operator==(const Key&) const = default;
    };
    Key         key;
    bool        filled = false;
    std::string text;
};
std::unordered_map<ImGuiID, PickerPreview> g_picker_previews;

// The preview control beside a sound picker (design 3.11 item 3, through ui/audition.hpp). While no player
// is installed it reads "No preview", saying why.
void audition_button(u32 event) {
    const audition::Status status = audition::status(event);
    const bool playing = status.state == audition::State::Playing;
    const bool ready = playing || status.state == audition::State::Ready;
    ImGui::PushID("audition");
    if (!ready) {
        ::echo::shell::kit::BeginDisabled(true, "why.preview.none");
        shell::kit::Button("No preview", shell::kit::Kind::Tertiary, shell::kit::Size::Sm);
        ::echo::shell::kit::EndDisabled();
        if (!status.reason.empty()) ::echo::shell::kit::SetItemTooltip([&] { return ::echo::shell::kit::format("%s", status.reason.c_str()); });
    } else if (shell::kit::IconButton(ui::shown_text(playing ? "Stop" : "Play"), playing ? ICON_LC_SQUARE : ICON_LC_PLAY,
                                      playing ? "audition.stop.tip" : "audition.play.tip", playing)) {
        if (playing) audition::stop();
        else audition::play(event);
    }
    ImGui::PopID();
}

Edit picker(const FieldSpec& spec, u64& value, Scope* scope, bool disabled) {
    bool chosen = false;
    ::echo::shell::kit::BeginDisabled(disabled || spec.source == nullptr, "why.field.no_choices");
    value_width(spec.unit);
    const u64 none = none_value(spec);
    PickerPreview& preview = g_picker_previews[ImGui::GetID("##picker")];
    const PickerPreview::Key key{value, none, scope != nullptr ? &scope->document() : nullptr,
                                 scope != nullptr ? scope->controller().edit_revision() : 0,
                                 scope != nullptr ? scope->controller().document_generation() : 0, spec.widget};
    if (!preview.filled || preview.key != key) {
        preview.key = key;
        preview.filled = true;
        preview.text = symbol_preview(scope, value, none, spec.widget);
        if (preview.text == kUnnamedValueLabel && spec.source != nullptr && scope != nullptr) {
            // The list can name what the name table cannot (a project file's name): the closed picker says the same.
            std::vector<SymbolItem> items;
            spec.source(*scope, spec.source_filter, items);
            const auto listed = std::ranges::find_if(items, [&](const SymbolItem& item) { return !item.note && item.value == value; });
            if (listed != items.end()) preview.text = listed->label;
        }
    }
    if (::echo::shell::kit::BeginCombo(::echo::shell::kit::label("##picker"), ::echo::shell::kit::opt_text(preview.text.c_str()), ImGuiComboFlags_HeightLarge)) {
        const ImGuiID id = ImGui::GetID("##picker");
        if (ImGui::IsWindowAppearing()) {
            g_picker.search[0] = '\0';
            g_picker.new_name[0] = '\0';
            g_picker.new_refusal.clear();
            ImGui::SetKeyboardFocusHere();
        }
        if (g_picker.owner != id || ImGui::IsWindowAppearing()) {
            g_picker.owner = id;
            g_picker.frame = ImGui::GetFrameCount();
            g_picker.items.clear();
            if (spec.source != nullptr && scope != nullptr) spec.source(*scope, spec.source_filter, g_picker.items);
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        ::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("##search"), "Search", g_picker.search, sizeof g_picker.search);
        if (::echo::shell::kit::Selectable(::echo::shell::kit::label("None"), value == none)) {
            value = none;
            chosen = true;
        }
        for (const SymbolItem& item : g_picker.items) {
            if (!contains_folded(item.label, g_picker.search)) continue;
            if (item.note) {
                ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", item.label.c_str()));
                hover_tip(item.tooltip, {}, {});
                continue;
            }
            ImGui::PushID(static_cast<int>(item.value ^ (item.value >> 32)));
            if (::echo::shell::kit::Selectable(::echo::shell::kit::label(item.label.c_str()), item.value == value)) {
                value = item.value;
                chosen = true;
            }
            hover_tip(item.tooltip, {}, {});
            ImGui::PopID();
        }
        if (spec.allow_new && spec.mint != nullptr && scope != nullptr) {
            ImGui::Separator();
            ImGui::SetNextItemWidth(-ImGui::CalcTextSize("New...").x - ImGui::GetStyle().FramePadding.x * 4.f);
            if (::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("##new"), "New name", g_picker.new_name, sizeof g_picker.new_name)) g_picker.new_refusal.clear();
            ImGui::SameLine();
            ::echo::shell::kit::BeginDisabled(g_picker.new_name[0] == '\0', "why.name.empty");
            if (shell::kit::Button("New...", shell::kit::Kind::Secondary, shell::kit::Size::Sm)) {
                if (const u64 minted = spec.mint(*scope, g_picker.new_name, g_picker.new_refusal); minted != 0) {
                    value = minted;
                    chosen = true;
                }
            }
            ::echo::shell::kit::EndDisabled();
            if (!g_picker.new_refusal.empty()) ::echo::shell::kit::TextColored(shell::to_vec4(shell::tok::error), ::echo::shell::kit::format("%s", g_picker.new_refusal.c_str()));
        }
        ImGui::EndCombo();
    }
    widget_tip();
    ::echo::shell::kit::EndDisabled();
    if (spec.widget == Widget::SoundSymbol) {
        ImGui::SameLine();
        audition_button(static_cast<u32>(value));
    }
    return disabled ? Edit::None : result(chosen, false, chosen);
}

// The open object list: one at a time, so one cache. Its rows are filtered again only when the search, the offered
// set or the index changes, so a steady frame over thousands of objects draws only the visible rows.
struct ObjectList {
    ImGuiID                 owner = 0;
    const ObjectRefIndex*   refs = nullptr;
    u64                     generation = ~u64{0};
    std::string             searched;
    bool                    any = true;
    std::unordered_set<u64> offered;
    std::vector<u32>        shown;
    char                    search[96] = {};
};
ObjectList g_objects;

bool offers(const Scope& scope, const ObjectRefPicker& args, u64 nodeid) {
    if (args.source == nullptr) return true;
    std::vector<SymbolItem> items;
    args.source(scope, args.source_filter, items);
    return std::ranges::any_of(items, [&](const SymbolItem& item) { return !item.note && item.value == nodeid; });
}

float button_width(const char* label) {
    const ImGuiStyle& style = ImGui::GetStyle();
    return ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.f + style.ItemSpacing.x;
}

// An ActorRef field: by_nodeid, it stores the target's nodeid (kNoActor for none); otherwise the editor's ActorId.
Edit object_ref_field(const FieldSpec& spec, u64& value, Scope& scope, bool disabled, bool by_nodeid) {
    const model::Document& doc = scope.document();
    const u64              none = by_nodeid ? kNoActor : none_value(spec);
    u64                    current = 0;
    if (value != none && value != 0) {
        if (by_nodeid) current = value;
        else if (const model::Actor* a = model::find_actor(doc, static_cast<ActorId>(static_cast<u32>(value)))) current = static_cast<u64>(a->nodeid);
        else current = kNoActor;   // no actor carries it: reads as a missing object
    }
    const float unit_room = spec.unit.empty() ? 0.f
                                              : ImGui::CalcTextSize(spec.unit.data(), spec.unit.data() + spec.unit.size()).x
                                                    + ImGui::GetStyle().ItemSpacing.x;
    const std::optional<u64> chosen = object_ref_picker(scope, {.current = current, .source = spec.source, .source_filter = spec.source_filter,
                                                                .disabled = disabled, .trailing = unit_room, .spot = spec.field});
    widget_tip();
    if (!chosen || disabled) return Edit::None;
    if (*chosen == 0) {
        value = none;
    } else if (by_nodeid) {
        value = *chosen;
    } else {
        const model::Actor* a = model::find_actor_by_nodeid(doc, ActorNameHash{*chosen});
        if (a == nullptr) return Edit::None;
        value = static_cast<u32>(a->id);
    }
    return result(true, false, true);
}

}  // namespace

const ObjectRefIndex& level_refs(const Scope& scope) {
    const model::Document& doc = scope.document();
    if (object_refs().describes(doc)) return object_refs();
    static ObjectRefIndex own;
    static u64            own_revision = ~u64{0};
    static u64            own_generation = ~u64{0};
    EditorController&     c = scope.controller();
    if (!own.describes(doc) || own_revision != c.edit_revision() || own_generation != c.document_generation()) {
        ActorOutline outline;
        outline.rebuild_for(c);
        own.rebuild(doc, outline);
        own_revision = c.edit_revision();
        own_generation = c.document_generation();
    }
    return own;
}

std::optional<u64> object_ref_picker(Scope& scope, const ObjectRefPicker& args) {
    const ObjectRefIndex& refs = level_refs(scope);
    const ObjectRef*      held = args.current != 0 ? refs.by_nodeid(args.current) : nullptr;
    const bool            elsewhere = args.current != 0 && held == nullptr && !args.elsewhere.empty();
    const std::string     preview = elsewhere ? std::string(args.elsewhere) : object_value_label(args.current, held);
    const float           buttons = button_width("Show") + button_width("Picking") + (args.allow_none ? button_width("Clear") : 0.f);
    std::optional<u64>    chosen;

    ::echo::shell::kit::BeginDisabled(args.disabled, "why.field.read_only");
    ImGui::SetNextItemWidth(args.width > 0.f ? args.width : -(buttons + args.trailing));
    const ImGuiID list_id = ImGui::GetID("##object");
    if (::echo::shell::kit::BeginCombo(::echo::shell::kit::label("##object"), ::echo::shell::kit::opt_text(preview.c_str()), ImGuiComboFlags_HeightLarge)) {
        ObjectList& list = g_objects;
        const bool  appearing = ImGui::IsWindowAppearing();
        if (appearing) {
            list.search[0] = '\0';
            ImGui::SetKeyboardFocusHere();
        }
        if (appearing || list.owner != list_id) {
            list.owner = list_id;
            list.refs = nullptr;
            list.any = args.source == nullptr;
            list.offered.clear();
            if (args.source != nullptr) {
                std::vector<SymbolItem> items;
                args.source(scope, args.source_filter, items);
                for (const SymbolItem& item : items)
                    if (!item.note) list.offered.insert(item.value);
            }
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        ::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("##search"), "Search objects", list.search, sizeof list.search);
        if (list.refs != &refs || list.generation != refs.generation() || list.searched != list.search) {
            list.refs = &refs;
            list.generation = refs.generation();
            list.searched = list.search;
            refs.search(list.search, list.shown);
            if (!list.any) std::erase_if(list.shown, [&](u32 i) { return !list.offered.contains(refs.refs()[i].nodeid); });
        }
        if (args.allow_none && ::echo::shell::kit::Selectable(::echo::shell::kit::label("None"), args.current == 0)) chosen = 0;
        std::optional<ActorId> hovered;
        ImGuiListClipper       clipper;
        clipper.Begin(static_cast<int>(list.shown.size()));
        while (clipper.Step()) {
            for (int at = clipper.DisplayStart; at < clipper.DisplayEnd; ++at) {
                const ObjectRef& ref = refs.refs()[list.shown[static_cast<std::size_t>(at)]];
                ImGui::PushID(at);
                if (::echo::shell::kit::Selectable(::echo::shell::kit::label(ref.label.c_str()), ref.nodeid == args.current)) {
                    chosen = ref.nodeid;
                    show_object(ref.actor);
                }
                if (ImGui::IsItemHovered()) hovered = ref.actor;
                ImGui::PopID();
            }
        }
        if (list.shown.empty()) ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("No object matches \"%s\"", list.search));
        hover_object(hovered);
        ImGui::EndCombo();
    }
    ::echo::shell::kit::EndDisabled();

    ImGui::SameLine();
    ::echo::shell::kit::BeginDisabled(held == nullptr, "why.reference.none_to_show");
    if (shell::kit::Button("Show", shell::kit::Kind::Secondary, shell::kit::Size::Sm) && held != nullptr) {
        show_object(held->actor);
        if (ImGui::GetIO().KeyCtrl) scope.navigate({NavTarget::Kind::Actor, static_cast<u64>(held->actor)});
    }
    hover_tip("Show it in the viewport. Ctrl+click also selects it, so its move handle places it.", {}, {});
    ::echo::shell::kit::EndDisabled();

    ImGui::SameLine();
    ::echo::shell::kit::BeginDisabled(args.disabled, "why.field.read_only");
    const ImGuiID row = ImGui::GetID("##pick");
    const bool    waiting = g_pick_row == row && picking();
    const bool    clicked = waiting ? shell::kit::Button("Picking", shell::kit::Kind::Secondary, shell::kit::Size::Sm)
                                    : shell::kit::Button("Pick", shell::kit::Kind::Secondary, shell::kit::Size::Sm);
    if (!args.spot.empty()) remember_last_item(g_pick_buttons, args.spot);
    ActorId picked{};
    if (clicked) {
        if (waiting) {
            cancel_pick();
            g_pick_row = 0;
        } else {
            scope.pick_actor(picked);
            g_pick_row = row;
        }
    } else if (g_pick_row == row) {
        if (scope.pick_actor(picked)) {
            g_pick_row = 0;
            if (const ObjectRef* ref = refs.by_actor(picked); ref != nullptr && offers(scope, args, ref->nodeid)) chosen = ref->nodeid;
        } else if (!picking()) {
            g_pick_row = 0;
        }
    }
    hover_tip("Pick in the viewport: click an object in the viewport or the Scene. Esc or a second click cancels. Only an "
              "object the list offers is taken.", {}, {});
    if (args.allow_none) {
        ImGui::SameLine();
        ::echo::shell::kit::BeginDisabled(args.current == 0, "why.reference.none_to_clear");
        if (shell::kit::Button("Clear", shell::kit::Kind::Secondary, shell::kit::Size::Sm)) chosen = 0;
        hover_tip("Clear the reference: it then points at no object (None).", {}, {});
        ::echo::shell::kit::EndDisabled();
    }
    ::echo::shell::kit::EndDisabled();
    return args.disabled ? std::nullopt : chosen;
}

namespace {

bool is_colour(Widget w) { return w == Widget::ColourRgb || w == Widget::ColourRgba || w == Widget::ColourHdr; }

bool is_picker(Widget w) {
    return w == Widget::Symbol || w == Widget::Event || w == Widget::ResourceRef || w == Widget::ActorRef
        || w == Widget::SoundSymbol;
}

// ── One row ──────────────────────────────────────────────────────────────────────────────────────

struct EulerEdit { ImGuiID id = 0; Vec3 degrees{}; };
EulerEdit g_euler;   // kept while a rotation drag is live so angles never jump between equivalent eulers

bool g_shared_fields = false;

// A row over several objects: which numbers differ goes in, and what the user did comes out.
struct SharedRow {
    u32                                     mixed_lanes = 0;
    std::function<void(model::FieldValue&)> change;   // of one object's value as shown; empty when the row wasn't a shared field
    bool                                    cancelled = false;
};

// The value from before a drag, which the shared fields go on being shown.
struct Pull {
    ImGuiID           id = 0;
    model::FieldValue before;
};
Pull g_pull;

template <class T>
T whole_number(double x) {
    constexpr double lo = std::numeric_limits<T>::lowest(), hi = std::numeric_limits<T>::max();
    return static_cast<T>(std::clamp(std::round(x), lo, hi));
}

std::string stored_text(const std::vector<u8>& bytes) { return {bytes.begin(), std::find(bytes.begin(), bytes.end(), u8{0})}; }

// Why the typed text can't go into the field; empty when it can.
std::string text_refusal(const FieldSpec& spec, std::string_view typed, std::size_t room) {
    if (spec.ascii_only && std::ranges::any_of(typed, [](char c) { return static_cast<unsigned char>(c) > 0x7E || static_cast<unsigned char>(c) < 0x20; })) {
        return "Use plain English letters, numbers and signs.";
    }
    return typed.size() > room ? "That is too long: at most " + std::to_string(room) + " characters." : std::string();
}

// One field of the shared set over `before`. False when this kind of value has none and keeps its own widget.
bool shared_field(const FieldSpec& spec, const model::FieldValue& before, std::string_view unit, u32 mixed_lanes,
                  std::function<void(model::FieldValue&)>& change) {
    namespace shell = ::echo::shell;
    const auto       label = shell::kit::label("##v");
    const std::string unit_text(unit == "deg" ? std::string_view("\xC2\xB0") : unit);
    shell::NumberSpec number{.unit = unit_text.c_str()};
    if (spec.min < spec.max) {
        number.min = spec.min;
        number.max = spec.max;
    }
    shell::NumberEdit edit;
    const auto one = [&](double x) { return mixed_lanes != 0 ? std::nullopt : std::optional<double>(x); };
    const auto axis_shown = [&](int i, f32 x) { return (mixed_lanes >> i & 1u) != 0 ? std::nullopt : std::optional<double>(x); };
    return std::visit([&](const auto& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, f32>) {
            if (spec.widget == Widget::Slider && spec.min < spec.max && !spec.log_scale) shell::slider_field(label, one(x), number, edit);
            else shell::number_field(label, one(x), number, edit);
            change = [edit](model::FieldValue& v) {
                if (f32* f = std::get_if<f32>(&v.v)) *f = static_cast<f32>(edit.on(*f));
            };
            return true;
        } else if constexpr (std::is_same_v<T, u32> || std::is_same_v<T, i32>) {
            if constexpr (std::is_same_v<T, u32>) {
                if (spec.widget == Widget::Bool) {
                    bool on = x != 0;
                    shell::switch_field(label, mixed_lanes != 0 ? std::nullopt : std::optional<bool>(on), on);
                    change = [on](model::FieldValue& v) { v.v = u32{on ? 1u : 0u}; };
                    return true;
                }
            }
            if (spec.widget != Widget::Int && spec.widget != Widget::Auto && spec.widget != Widget::Slider) return false;
            number.decimals = 0;
            number.min = std::max(number.min <= number.max ? number.min : -1e18, static_cast<double>(std::numeric_limits<T>::lowest()));
            number.max = spec.min < spec.max ? number.max : static_cast<double>(std::numeric_limits<T>::max());
            shell::number_field(label, one(x), number, edit);
            change = [edit](model::FieldValue& v) {
                if (T* n = std::get_if<T>(&v.v)) *n = whole_number<T>(edit.on(*n));
            };
            return true;
        } else if constexpr (std::is_same_v<T, Vec3>) {
            if (spec.widget == Widget::Vec2) return false;
            const f32 scale = spec.widget == Widget::Scale ? 2.f : 1.f;   // stored as half size
            int       axis = 0;
            shell::xyz_field(label, {axis_shown(0, x.x * scale), axis_shown(1, x.y * scale), axis_shown(2, x.z * scale)}, number, axis, edit);
            change = [edit, axis, scale, unit_length = spec.widget == Widget::Direction](model::FieldValue& v) {
                Vec3* own = std::get_if<Vec3>(&v.v);
                if (own == nullptr) return;
                f32& lane = (&own->x)[axis];
                lane = static_cast<f32>(edit.on(double{lane} * scale) / scale);
                const f32 length = unit_length ? std::sqrt(own->x * own->x + own->y * own->y + own->z * own->z) : 0.f;
                if (length > 1e-6f) *own = Vec3{own->x / length, own->y / length, own->z / length};
            };
            return true;
        } else if constexpr (std::is_same_v<T, Quat>) {
            if (spec.widget == Widget::Vec4) return false;
            const Vec3 degrees = euler_degrees_of(x);
            int        axis = 0;
            number.min = 1;
            number.max = 0;
            number.decimals = 1;
            shell::xyz_field(label, {axis_shown(0, degrees.x), axis_shown(1, degrees.y), axis_shown(2, degrees.z)}, number, axis, edit);
            change = [edit, axis](model::FieldValue& v) {
                Quat* own = std::get_if<Quat>(&v.v);
                if (own == nullptr) return;
                Vec3 turned = euler_degrees_of(*own);
                f32& lane = (&turned.x)[axis];
                lane = static_cast<f32>(edit.on(lane));
                *own = quat_from_euler_degrees(turned);
            };
            return true;
        } else if constexpr (std::is_same_v<T, std::vector<u8>>) {
            if (spec.widget != Widget::Text || x.empty()) return false;
            const std::size_t room = std::min<std::size_t>(spec.max_len != 0 ? spec.max_len : 255, x.size() - 1);
            std::string       typed = mixed_lanes != 0 ? std::string() : stored_text(x);
            if (shell::text_field(label, typed, shell::kit::opt_text(mixed_lanes != 0 ? "Mixed" : nullptr))) {
                if (const std::string why = text_refusal(spec, typed, room); !why.empty()) {
                    shell::refuse_field(why);
                    return true;
                }
                change = [typed](model::FieldValue& v) {
                    auto* own = std::get_if<std::vector<u8>>(&v.v);
                    if (own == nullptr || typed.size() >= own->size()) return;
                    std::ranges::fill(*own, u8{0});
                    std::ranges::copy(typed, own->begin());
                };
            }
            return true;
        } else {
            return false;
        }
    }, before.v);
}

// `system`: the component the row edits; its (type, field) rows name an Int field's values. {} for none.
Edit draw_widget(const FieldSpec& spec, model::FieldValue& value, Scope* scope, bool disabled, bool mixed,
                 std::string_view note, CsNameHash system = {}, SharedRow* row = nullptr) {
    if (spec.widget == Widget::Hidden) return Edit::None;
    const bool locked = scope != nullptr && scope->locked();
    disabled = disabled || locked || spec.read_only || spec.widget == Widget::ReadOnly || !spec.disabled_reason.empty();
    char        notes_buf[1024];
    std::size_t notes_len = 0;
    const auto add_note = [&](std::string_view n) {
        const int written = std::snprintf(notes_buf + notes_len, sizeof notes_buf - notes_len, "%s%.*s", notes_len == 0 ? "" : "\n",
                                          static_cast<int>(n.size()), n.data());
        if (written > 0) notes_len = std::min(sizeof notes_buf - 1, notes_len + static_cast<std::size_t>(written));
    };
    add_note(note);
    std::span<const EnumValue> named;
    std::optional<i64>         number;
    if (spec.widget == Widget::Int || spec.widget == Widget::Auto) {
        if (const u32* u = std::get_if<u32>(&value.v)) number = *u;
        else if (const i32* i = std::get_if<i32>(&value.v)) number = *i;
        if (number) named = component_field_names(enum_names(), system, spec.field);
    }
    if (!named.empty() && !mixed && std::ranges::none_of(named, [&](const EnumValue& v) { return v.value == *number; })) {
        add_note("The game's maps never use this value. It stays until you choose another.");
    }
    if (!spec.disabled_reason.empty()) add_note(spec.disabled_reason);
    else if (locked) add_note(kLockedReason);
    if (spec.override_state == 1) add_note("Default value; changing it adds an override.");
    const bool bounded = spec.min < spec.max;
    if (const f32* f = std::get_if<f32>(&value.v); f != nullptr && bounded && (*f < spec.min || *f > spec.max)) {
        add_note("Outside the usual range; kept as is until you edit it.");
    }
    if (spec.widget == Widget::Scale) add_note("Shown as full size; stored as half size.");
    const RowTip tip{spec.tooltip, std::string_view(notes_buf, notes_len), spec.field};
    if (is_colour(spec.widget)) {
        Edit edit = Edit::None;
        bool drawn = false;
        push_id(spec.field);
        if (Vec3* v = std::get_if<Vec3>(&value.v)) {
            edit = colour_row(label_of(spec), std::span<f32>(&v->x, 3), spec.colour_space, spec.widget == Widget::ColourHdr,
                              tip, disabled, mixed);
            drawn = true;
        } else if (u32* raw = std::get_if<u32>(&value.v); raw != nullptr && spec.colour_packing == ColourPacking::Rgba8) {
            const bool rgba = spec.widget == Widget::ColourRgba;
            f32 c[4] = {(*raw & 0xFF) / 255.f, ((*raw >> 8) & 0xFF) / 255.f, ((*raw >> 16) & 0xFF) / 255.f,
                        ((*raw >> 24) & 0xFF) / 255.f};
            edit = colour_row(label_of(spec), std::span<f32>(c, rgba ? 4 : 3), spec.colour_space, false, tip, disabled, mixed);
            if (edit != Edit::None) {
                const u32 alpha = rgba ? u32{to_byte(c[3])} << 24 : *raw & 0xFF000000u;
                *raw = alpha | to_byte(c[0]) | (u32{to_byte(c[1])} << 8) | (u32{to_byte(c[2])} << 16);
            }
            drawn = true;
        }
        ImGui::PopID();
        if (drawn) return disabled ? Edit::None : edit;
    }
    const std::string_view unit = std::holds_alternative<Quat>(value.v) && spec.unit.empty() ? std::string_view("deg") : spec.unit;
    label_cell(label_of(spec), tip, spec.override_state == 1);
    g_row.note = {};   // the label's tooltip carried the notes; the control repeats only the description
    push_id(spec.field);
    const float speed = spec.speed > 0.f ? spec.speed : bounded ? (spec.max - spec.min) / 200.f : 0.01f;
    const char* f_format = mixed ? kMixedFormat : "%.3f";
    const ImGuiSliderFlags slider_flags = spec.log_scale ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None;
    bool changed = false, released = false, discrete = false;
    Edit edit = Edit::None;
    bool done = false;   // the branch drew its own row tail (colours, pickers)
    ::echo::shell::kit::BeginDisabled(disabled, "why.field.read_only");
    if (g_shared_fields && named.empty()) {
        const ImGuiID           id = ImGui::GetID("##v");
        const model::FieldValue before = g_pull.id == id ? g_pull.before : value;
        std::function<void(model::FieldValue&)> change;
        ImGui::BeginGroup();
        const bool drawn = shared_field(spec, before, unit, row != nullptr ? row->mixed_lanes : mixed ? ~0u : 0u, change);
        ImGui::EndGroup();
        if (drawn) {
            using ::echo::shell::FieldState;
            const FieldState state = ::echo::shell::field_state();
            widget_tip();
            ::echo::shell::kit::EndDisabled();
            ImGui::PopID();
            if (state == FieldState::Preview) g_pull = {id, before};
            else if (g_pull.id == id) g_pull = {};
            if (disabled || state == FieldState::Idle) return Edit::None;
            value = before;
            if (state == FieldState::Cancelled) {
                if (row != nullptr) row->cancelled = true;
                return row != nullptr ? Edit::None : Edit::Changed;   // back to the old value
            }
            if (!change) return Edit::None;   // the field refused the text
            change(value);
            if (row != nullptr) row->change = std::move(change);
            return state == FieldState::Final ? Edit::Committed : Edit::Changed;
        }
    }
    std::visit([&](auto& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, f32>) {
            value_width(unit);
            if (spec.widget == Widget::Slider && bounded) {
                changed = ::echo::shell::kit::SliderFloat(::echo::shell::kit::label("##v"), &x, spec.min, spec.max, ::echo::shell::kit::opt_text(f_format), slider_flags);
            } else {
                changed = ::echo::shell::kit::DragFloat(::echo::shell::kit::label("##v"), &x, speed, spec.min, spec.max, ::echo::shell::kit::opt_text(f_format), slider_flags);
            }
        } else if constexpr (std::is_same_v<T, u32> || std::is_same_v<T, ResourceId>) {
            u32 raw = static_cast<u32>(x);
            if (spec.widget == Widget::Bool) {
                bool on = raw != 0;
                discrete = changed = ::echo::shell::kit::Checkbox(::echo::shell::kit::label(mixed ? "Mixed##v" : "##v"), &on);
                if (changed) raw = on ? 1u : 0u;
            } else if (spec.widget == Widget::Enum) {
                const EnumItem* current = nullptr;
                for (const EnumItem& item : spec.items) {
                    if (item.value == raw) current = &item;
                }
                char preview[128];
                if (mixed) std::snprintf(preview, sizeof preview, "%s", kMixedFormat);
                else if (current != nullptr)
                    std::snprintf(preview, sizeof preview, "%.*s", static_cast<int>(current->label.size()), current->label.data());
                else std::snprintf(preview, sizeof preview, "Other (%u)", raw);
                value_width(unit);
                if (::echo::shell::kit::BeginCombo(::echo::shell::kit::label("##v"), ::echo::shell::kit::opt_text(preview))) {
                    if (spec.items.empty()) ::echo::shell::kit::EmptyState(nullptr, nullptr, "This setting has no choices to pick from.");
                    for (const EnumItem& item : spec.items) {
                        const std::string item_label(item.label);
                        if (::echo::shell::kit::Selectable(::echo::shell::kit::label(item_label.c_str()), current == &item)) {
                            raw = item.value;
                            discrete = changed = true;
                        }
                        hover_tip(item.tooltip, {}, {});
                    }
                    ImGui::EndCombo();
                }
            } else if (spec.widget == Widget::Flags) {
                char preview[256] = {};
                std::size_t used = 0;
                for (const EnumItem& item : spec.items) {
                    if ((raw & item.value) == item.value && item.value != 0 && used < sizeof preview) {
                        const int n = std::snprintf(preview + used, sizeof preview - used, "%s%.*s", used == 0 ? "" : ", ",
                                                    static_cast<int>(item.label.size()), item.label.data());
                        used = n < 0 ? sizeof preview : std::min(sizeof preview, used + static_cast<std::size_t>(n));
                    }
                }
                if (mixed) std::snprintf(preview, sizeof preview, "%s", kMixedFormat);
                else if (used == 0) std::snprintf(preview, sizeof preview, "None");
                value_width(unit);
                if (::echo::shell::kit::BeginCombo(::echo::shell::kit::label("##v"), ::echo::shell::kit::opt_text(preview))) {
                    if (spec.items.empty()) ::echo::shell::kit::EmptyState(nullptr, nullptr, "This setting has no choices to pick from.");
                    for (const EnumItem& item : spec.items) {
                        const std::string item_label(item.label);
                        if (::echo::shell::kit::CheckboxFlags(::echo::shell::kit::label(item_label.c_str()), &raw, item.value)) discrete = changed = true;
                        hover_tip(item.tooltip, {}, {});
                    }
                    ImGui::EndCombo();
                }
            } else if (is_picker(spec.widget)) {
                u64 wide = raw;
                edit = spec.widget == Widget::ActorRef && scope != nullptr ? object_ref_field(spec, wide, *scope, disabled, false)
                                                                           : picker(spec, wide, scope, disabled);
                if (edit != Edit::None) raw = static_cast<u32>(wide);
                done = true;
            } else if (!named.empty()) {
                value_width(unit);
                if (const std::optional<i64> chosen = enum_combo(named, raw, mixed); chosen && std::in_range<u32>(*chosen)) {
                    raw = static_cast<u32>(*chosen);
                    discrete = changed = true;
                }
            } else {
                value_width(unit);
                const u32 lo = bounded ? static_cast<u32>(std::max(spec.min, 0.f)) : 0u;
                const u32 hi = bounded ? static_cast<u32>(std::max(spec.max, 0.f)) : 0u;
                changed = ::echo::shell::kit::DragScalar(::echo::shell::kit::label("##v"), ImGuiDataType_U32, &raw, std::max(speed, 0.2f), bounded ? &lo : nullptr,
                                            bounded ? &hi : nullptr, ::echo::shell::kit::opt_text(mixed ? kMixedFormat : "%u"));
            }
            x = static_cast<T>(raw);
        } else if constexpr (std::is_same_v<T, i32>) {
            value_width(unit);
            if (!named.empty()) {
                if (const std::optional<i64> chosen = enum_combo(named, x, mixed); chosen && std::in_range<i32>(*chosen)) {
                    x = static_cast<i32>(*chosen);
                    discrete = changed = true;
                }
            } else {
                const i32 lo = static_cast<i32>(spec.min), hi = static_cast<i32>(spec.max);
                changed = ::echo::shell::kit::DragScalar(::echo::shell::kit::label("##v"), ImGuiDataType_S32, &x, std::max(speed, 0.2f), bounded ? &lo : nullptr,
                                            bounded ? &hi : nullptr, ::echo::shell::kit::opt_text(mixed ? kMixedFormat : "%d"));
            }
        } else if constexpr (std::is_same_v<T, u64> || std::is_same_v<T, Symbol64>) {
            u64 raw = as_u64(x);
            if (is_picker(spec.widget) || (spec.widget == Widget::Auto && value.kind == registry::ValueKind::Sym)) {
                edit = spec.widget == Widget::ActorRef && scope != nullptr ? object_ref_field(spec, raw, *scope, disabled, true)
                                                                           : picker(spec, raw, scope, disabled);
                done = true;
            } else {
                value_width(unit);
                changed = ::echo::shell::kit::DragScalar(::echo::shell::kit::label("##v"), ImGuiDataType_U64, &raw, 1.f, nullptr, nullptr,
                                            ::echo::shell::kit::opt_text(mixed ? kMixedFormat : "%llu"));
            }
            x = static_cast<T>(raw);
        } else if constexpr (std::is_same_v<T, Vec3>) {
            {
                const f32 shown_scale = spec.widget == Widget::Scale ? 2.f : 1.f;
                Vec3 shown{x.x * shown_scale, x.y * shown_scale, x.z * shown_scale};
                value_width(unit);
                changed = spec.widget == Widget::Vec2 ? ::echo::shell::kit::DragFloat2(::echo::shell::kit::label("##v"), &shown.x, speed, spec.min, spec.max, ::echo::shell::kit::opt_text(f_format))
                                                      : ::echo::shell::kit::DragFloat3(::echo::shell::kit::label("##v"), &shown.x, speed, spec.min, spec.max, ::echo::shell::kit::opt_text(f_format));
                if (changed) x = Vec3{shown.x / shown_scale, shown.y / shown_scale, shown.z / shown_scale};
                if (spec.widget == Widget::Direction && ImGui::IsItemDeactivatedAfterEdit()) {
                    const f32 length = std::sqrt(x.x * x.x + x.y * x.y + x.z * x.z);
                    if (length > 1e-6f) x = Vec3{x.x / length, x.y / length, x.z / length};
                }
            }
        } else if constexpr (std::is_same_v<T, Quat>) {
            if (spec.widget == Widget::Vec4) {
                value_width(unit);
                changed = ::echo::shell::kit::DragFloat4(::echo::shell::kit::label("##v"), &x.x, speed, spec.min, spec.max, ::echo::shell::kit::opt_text(f_format));
            } else {
                const ImGuiID id = ImGui::GetID("##v");
                Vec3 degrees = g_euler.id == id ? g_euler.degrees : euler_degrees_of(x);
                value_width(unit);
                changed = ::echo::shell::kit::DragFloat3(::echo::shell::kit::label("##v"), &degrees.x, spec.speed > 0.f ? spec.speed : 0.5f, 0.f, 0.f,
                                            ::echo::shell::kit::opt_text(mixed ? kMixedFormat : "%.1f"));
                if (changed) x = quat_from_euler_degrees(degrees);
                if (ImGui::IsItemActive()) g_euler = {id, degrees};
                else if (g_euler.id == id) g_euler = {};
            }
        } else if constexpr (std::is_same_v<T, std::vector<u8>>) {
            if (spec.widget == Widget::Text) {
                char buffer[256] = {};
                const std::size_t limit = std::min<std::size_t>(spec.max_len != 0 ? spec.max_len : 255, 255);
                const std::size_t length = std::min(limit, static_cast<std::size_t>(
                                                               std::find(x.begin(), x.end(), u8{0}) - x.begin()));
                std::memcpy(buffer, x.data(), length);
                                value_width(unit);
                changed = ::echo::shell::kit::InputText(::echo::shell::kit::label("##v"), buffer, limit + 1);
                if (changed) {
                    std::size_t n = std::strlen(buffer);
                    if (spec.ascii_only) {
                        n = static_cast<std::size_t>(std::find_if(buffer, buffer + n, [](char c) {
                                return static_cast<unsigned char>(c) > 0x7E || static_cast<unsigned char>(c) < 0x20;
                            }) - buffer);
                    }
                    std::fill(x.begin(), x.end(), u8{0});
                    std::copy(buffer, buffer + std::min(n, x.size() > 0 ? x.size() - 1 : 0), x.begin());
                }
            } else {
                ImGui::AlignTextToFramePadding();
                ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%zu bytes (under Advanced)", x.size()));
            }
        } else {
            ImGui::AlignTextToFramePadding();
            ::echo::shell::kit::TextDisabled("Edited under Advanced");
        }
    }, value.v);
    if (!done) {
        released = ImGui::IsItemDeactivatedAfterEdit();
        widget_tip();
        unit_after(unit);
        edit = result(changed, released, discrete);
    }
    ::echo::shell::kit::EndDisabled();
    ImGui::PopID();
    return disabled ? Edit::None : edit;
}

std::string applies_note(const Spread& s) {
    if (s.total < 2) return {};
    return "Applies to " + std::to_string(s.applies) + " of " + std::to_string(s.total) + " selected"
         + (s.mixed_lanes != 0 ? "; the values differ." : ".");
}

// `own` with only what the user changed: `was` became `now`, both as shown, and `next` is `now` as stored.
model::FieldValue with_change(const FieldSpec& spec, model::FieldValue own, const model::FieldValue& was, const model::FieldValue& now,
                              const model::FieldValue& next) {
    if (own.v.index() != next.v.index() || was.v.index() != now.v.index()) return next;
    const auto lanes = [&](auto& to, int count) {
        using T = std::decay_t<decltype(to)>;
        const f32* before = &std::get<T>(was.v).x;
        const f32* after = &std::get<T>(now.v).x;
        for (int i = 0; i < count; ++i) {
            if (before[i] != after[i]) (&to.x)[i] = (&std::get<T>(next.v).x)[i];
        }
        return own;
    };
    if (Vec3* v = std::get_if<Vec3>(&own.v); v != nullptr && !is_colour(spec.widget) && spec.widget != Widget::Direction) return lanes(*v, 3);
    if (Quat* q = std::get_if<Quat>(&own.v); q != nullptr && spec.widget == Widget::Vec4) return lanes(*q, 4);
    if (u32* word = std::get_if<u32>(&own.v)) {
        u32 changed = ~0u;
        if (spec.widget == Widget::Flags) changed = std::get<u32>(was.v) ^ std::get<u32>(now.v);
        else if (is_colour(spec.widget) && spec.widget != Widget::ColourRgba) changed = 0x00FFFFFFu;   // each keeps its own alpha
        *word = (*word & ~changed) | (std::get<u32>(next.v) & changed);
        return own;
    }
    return next;
}

bool draw_row_leaf(EditContext& ctx, RowRef ref, const FieldSpec& spec, std::string_view commit_label) {
    const model::FieldValue* stored = ctx.value(ref, spec.field);
    if (stored == nullptr) return false;
    model::FieldValue edited = *stored;
    SharedRow row;
    const Edit edit = draw_widget(spec, edited, &ctx, false, false, {}, ctx.component().system, &row);
    if (row.cancelled) ctx.cancel();
    if (edit == Edit::None) return false;
    ctx.stage(ref, spec.field, std::move(edited));
    return edit == Edit::Committed && ctx.commit(commit_label).ok();
}

bool set_key(model::FieldValue& v, u64 key) {
    return std::visit([&](auto& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
            x = static_cast<T>(key);
            return true;
        } else {
            return false;
        }
    }, v.v);
}

model::FieldValue* leaf_named(model::NestedRow& row, std::string_view leaf) {
    for (auto& [name, value] : row.leaves) {
        if (name == leaf) return &value;
    }
    return nullptr;
}

// A colour stored as separate float leaves (r in `field`, g/b/a in channel_fields): all channels in one commit.
bool split_colour(EditContext& ctx, const FieldSpec& spec) {
    const auto&      host = static_cast<const EditContextHost&>(ctx);   // every context is built by a host
    const CsNameHash system = ctx.component().system;
    bool             mixed = false;
    std::array<std::optional<FieldId>, 4> ids{field_id(system, spec.field)};
    f32 c[4] = {0.f, 0.f, 0.f, -1.f};
    std::size_t channels = 1;
    for (std::size_t i = 0; i < 4; ++i) {
        const std::string_view name = i == 0 ? spec.field : spec.channel_fields[i - 1];
        if (name.empty()) break;
        ids[i] = field_id(system, name);
        const model::FieldValue* v = ctx.value(name);
        const f32* f = v != nullptr ? std::get_if<f32>(&v->v) : nullptr;
        if (!ids[i] || f == nullptr) return false;
        c[i] = *f;
        mixed |= host.spread(*ids[i]).mixed_lanes != 0;
        channels = i + 1;
    }
    if (channels < 3) return false;
    const bool disabled = ctx.locked() || spec.read_only || !spec.disabled_reason.empty();
    push_id(spec.field);
    const RowTip tip{spec.tooltip, ctx.locked() ? kLockedReason : spec.disabled_reason, spec.field};
    const Edit edit = colour_row(label_of(spec), std::span<f32>(c, channels), spec.colour_space,
                                 spec.widget == Widget::ColourHdr, tip, disabled, mixed);
    ImGui::PopID();
    if (edit == Edit::None) return false;
    const model::FieldValue* alpha = channels == 4 ? field_of(ctx.component(), *ids[3]) : nullptr;
    if (alpha != nullptr && std::get<f32>(alpha->v) == c[3]) channels = 3;   // each keeps its own alpha
    for (std::size_t i = 0; i < channels; ++i) ctx.stage(*ids[i], model::FieldValue{registry::ValueKind::F32, c[i]});
    return edit == Edit::Committed && ctx.commit(label_of(spec)).ok();
}

}  // namespace

// ── Public widgets ───────────────────────────────────────────────────────────────────────────────

f32 srgb_from_linear(f32 x) noexcept {
    return x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1.f / 2.4f) - 0.055f;
}

f32 linear_from_srgb(f32 x) noexcept {
    return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
}

HdrColour split_hdr(Vec3 stored, ColourSpace space) noexcept {
    const f32 peak = std::max({stored.x, stored.y, stored.z});
    const f32 intensity = peak > 1.f ? peak : 1.f;
    Vec3 unit{stored.x / intensity, stored.y / intensity, stored.z / intensity};
    if (space == ColourSpace::Linear) unit = Vec3{srgb_from_linear(unit.x), srgb_from_linear(unit.y), srgb_from_linear(unit.z)};
    return {unit, intensity};
}

Vec3 join_hdr(const HdrColour& c, ColourSpace space) noexcept {
    Vec3 unit = c.srgb;
    if (space == ColourSpace::Linear) unit = Vec3{linear_from_srgb(unit.x), linear_from_srgb(unit.y), linear_from_srgb(unit.z)};
    return Vec3{unit.x * c.intensity, unit.y * c.intensity, unit.z * c.intensity};
}

void remember_section_header(std::string_view id, float x, float y) {
    const DrawnSpot drawn{{x, y}, ImGui::GetFrameCount()};
    if (const auto it = g_section_headers.find(id); it != g_section_headers.end()) it->second = drawn;
    else g_section_headers.emplace(std::string(id), drawn);
}

void row_label(std::string_view label, std::string_view tooltip, std::string_view field_name, std::string_view note) {
    label_cell(label, RowTip{tooltip, note, field_name}, false);
}

void set_shared_fields(bool on) { g_shared_fields = on; }

bool shared_fields() { return g_shared_fields; }

WidgetEdit draw_value(const FieldSpec& spec, model::FieldValue& value, bool disabled, bool mixed) {
    return draw_widget(spec, value, nullptr, disabled, mixed, {});
}

WidgetEdit colour_edit(std::string_view label, std::span<f32> channels, ColourSpace space, bool hdr,
                       std::string_view tooltip, bool disabled) {
    if (channels.size() < 3) return Edit::None;
    push_id(label);
    const Edit edit = colour_row(label, channels, space, hdr, RowTip{tooltip, {}, {}}, disabled, false);
    ImGui::PopID();
    return edit;
}

// ── Contexts ─────────────────────────────────────────────────────────────────────────────────────

model::FieldValue shown_value(const FieldSpec& spec, model::FieldValue value) {
    if (spec.radians) scale_angles(value, kDegreesPerRadian);
    if (f32* f = spec.squared ? std::get_if<f32>(&value.v) : nullptr) *f = std::sqrt(std::max(*f, 0.f));
    return value;
}

model::FieldValue stored_value(const FieldSpec& spec, model::FieldValue value) {
    if (spec.radians) scale_angles(value, 1.f / kDegreesPerRadian);
    if (f32* f = spec.squared ? std::get_if<f32>(&value.v) : nullptr) *f = *f * *f;
    return value;
}

bool Scope::value_widget(const FieldSpec& spec, model::FieldValue& value, bool* reverted) {
    if (reverted != nullptr) *reverted = false;
    value = shown_value(spec, std::move(value));
    bool committed = draw_widget(spec, value, this, false, false, {}) == Edit::Committed;
    value = stored_value(spec, std::move(value));
    if (spec.override_state == 2 && reverted != nullptr && !locked()) {
        ImGui::SameLine();
        push_id(spec.field);
        if (shell::kit::Button("x", shell::kit::Kind::Tertiary, shell::kit::Size::Sm)) {
            *reverted = true;
            committed = true;
        }
        hover_tip("Revert to the default value.", {}, {});
        ImGui::PopID();
    }
    return committed;
}

bool EditContext::field(const FieldSpec& spec) {
    if (spec.widget == Widget::Hidden) return false;
    if (is_colour(spec.widget) && !spec.channel_fields[0].empty()) return split_colour(*this, spec);
    const std::optional<FieldId> id = field_id(component().system, spec.field);
    const model::FieldValue*     stored = value(spec.field);
    if (!id || stored == nullptr) return false;
    auto&     host = static_cast<EditContextHost&>(*this);   // every context is built by a host
    SharedRow row;
    if (spec.flag_bit != 0) {
        const u32* word = std::get_if<u32>(&stored->v);
        if (word == nullptr) return false;
        model::FieldValue shown{stored->kind, u32{(*word & spec.flag_bit) != 0 ? 1u : 0u}};
        FieldSpec check = spec;
        check.widget = Widget::Bool;
        const Spread spread = host.spread(*id, spec.flag_bit);
        row.mixed_lanes = spread.mixed_lanes;
        ImGui::PushID(static_cast<int>(spec.flag_bit));   // the bits of one word share the field's name
        const Edit edit = draw_widget(check, shown, this, false, spread.mixed_lanes != 0, applies_note(spread), {}, &row);
        ImGui::PopID();
        if (edit == Edit::None) return false;
        stage_bit(*id, spec.flag_bit, std::get<u32>(shown.v) != 0);
        return edit == Edit::Committed && commit(label_of(spec)).ok();
    }
    model::FieldValue edited = shown_value(spec, *stored);
    const Spread spread = host.spread(*id);
    row.mixed_lanes = spread.mixed_lanes;
    const Edit edit = draw_widget(spec, edited, this, false, spread.mixed_lanes != 0, applies_note(spread), component().system, &row);
    if (row.cancelled) cancel();
    if (edit == Edit::None) return false;
    const model::FieldValue* own = field_of(component(), *id);
    if (own == nullptr) return false;
    if (row.change) {
        host.stage_each(*id, [&](model::FieldValue& value) {
            const model::FieldValue was = shown_value(spec, value);
            model::FieldValue       now = was;
            row.change(now);
            value = with_change(spec, std::move(value), was, now, stored_value(spec, now));
        });
    } else {
        const model::FieldValue was = shown_value(spec, *own);
        const model::FieldValue next = stored_value(spec, edited);
        host.stage_each(*id, [&](model::FieldValue& value) { value = with_change(spec, std::move(value), was, edited, next); });
    }
    return edit == Edit::Committed && commit(label_of(spec)).ok();
}

bool EditContext::list(const ListSpec& spec) {
    auto& host = static_cast<EditContextHost&>(*this);   // every context is built by a host
    const std::string_view title_text = spec.label.empty() ? spec.table : spec.label;
    char title[96];
    std::snprintf(title, sizeof title, "%.*s", static_cast<int>(title_text.size()), title_text.data());
    const model::NestedTable* table = host.table_view(spec.table);
    if (table == nullptr) {
        ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s: this list can't be edited yet (see Advanced)", title));
        return false;
    }
    const u32 rows = static_cast<u32>(table->rows.size());
    char header[208];
    std::snprintf(header, sizeof header, "%s (%u)###%s", title, rows, title);
    ImGui::SetNextItemOpen(rows <= 4, ImGuiCond_Once);
    if (!::echo::shell::kit::TreeNodeEx(::echo::shell::kit::label(header), ImGuiTreeNodeFlags_SpanAvailWidth)) return false;
    if (targets().size() > 1) ::echo::shell::kit::TextDisabled("Changes here reach only the object picked last.");
    const std::string_view item = spec.item_label.empty() ? std::string_view("Row") : spec.item_label;
    const int item_len = static_cast<int>(item.size());
    bool committed = false;
    // Reused across frames and lists: a row_label callback fills it, and its capacity stays.
    static std::string row_name;
    char row_text[96];
    char tip[160];
    if (rows == 0) shell::kit::EmptyState(nullptr, nullptr, "This list has no rows yet.");
    for (u32 r = 0; r < rows && !host.stale(); ++r) {
        ImGui::PushID(static_cast<int>(r));
        const RowRef ref{spec.table, r};
        const char* row_label = row_text;
        if (spec.row_label != nullptr) {
            row_name.clear();
            spec.row_label(*this, r, row_name);
            row_label = row_name.c_str();
        } else {
            std::snprintf(row_text, sizeof row_text, "%.*s %u", item_len, item.data(), r + 1);
        }
        const bool open = ::echo::shell::kit::TreeNodeEx(::echo::shell::kit::label(row_label), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_AllowOverlap);
        const bool can_remove = rows > spec.min_rows && !locked();
        const bool can_duplicate = !locked() && (spec.max_rows == 0 || rows < spec.max_rows);
        if (can_remove || can_duplicate) {
            const ImGuiStyle& style = ImGui::GetStyle();
            const float duplicate_width = ImGui::CalcTextSize("Duplicate").x + style.FramePadding.x * 2.f + style.ItemSpacing.x;
            ImGui::SameLine(ImGui::GetContentRegionMax().x - (can_remove ? ImGui::GetFrameHeight() : 0.f)
                            - (can_duplicate ? duplicate_width : 0.f));
            if (can_duplicate) {
                if (shell::kit::Button("Duplicate", shell::kit::Kind::Tertiary, shell::kit::Size::Sm)) {
                    model::NestedRow copy = table->rows[r];
                    committed |= insert_row(RowRef{spec.table, r + 1}, std::move(copy), std::string("Duplicate ").append(item)).ok();
                }
                std::snprintf(tip, sizeof tip, "Add a copy of %.*s %u after it", item_len, item.data(), r + 1);
                hover_tip(tip, {}, {});
                if (can_remove) ImGui::SameLine();
            }
            if (can_remove) {
                if (shell::kit::Button("-", shell::kit::Kind::Tertiary, shell::kit::Size::Sm))
                    committed |= erase_row(ref, std::string("Remove ").append(item)).ok();
                std::snprintf(tip, sizeof tip, "Remove %.*s %u", item_len, item.data(), r + 1);
                hover_tip(tip, {}, {});
            }
        }
        if (open) {
            for (const FieldSpec& column : spec.columns) {
                if (host.stale()) break;
                committed |= draw_row_leaf(*this, ref, column, title);
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (!host.stale() && !locked() && (spec.max_rows == 0 || rows < spec.max_rows)) {
        const bool can_add = spec.init_row != nullptr || rows > 0;
        ::echo::shell::kit::BeginDisabled(!can_add, "why.list.cannot_add");
        std::snprintf(tip, sizeof tip, "+ Add %.*s", item_len, item.data());
        if (shell::kit::Button(ui::shown_text(tip))) {
            model::NestedRow row;
            if (spec.init_row != nullptr) spec.init_row(*this, row);
            else row = host.table_view(spec.table)->rows.back();
            committed |= insert_row(RowRef{spec.table, rows}, std::move(row), std::string("Add ").append(item)).ok();
        }
        if (!can_add) hover_tip("The list is empty and has no default row to add.", {}, {});
        ::echo::shell::kit::EndDisabled();
    }
    ImGui::TreePop();
    return committed;
}

bool EditContext::keyed(std::string_view table, std::string_view key_leaf, u64 key, std::string_view value_leaf,
                        const FieldSpec& spec, const RowRef* parent) {
    FieldSpec draw_spec = spec;
    draw_spec.field = value_leaf;
    char key_id[24];
    std::snprintf(key_id, sizeof key_id, "%llu", static_cast<unsigned long long>(key));
    ImGui::PushID(key_id);
    if (const std::optional<u32> row = find_row(table, key_leaf, key, parent)) {
        const RowRef ref{table, *row, parent};
        bool committed = draw_row_leaf(*this, ref, draw_spec, label_of(spec));
        if (spec.override_state == 2 && !locked() && !static_cast<EditContextHost&>(*this).stale()) {
            ImGui::SameLine();
            if (shell::kit::Button("x", shell::kit::Kind::Tertiary, shell::kit::Size::Sm)) committed |= erase_row(ref, "Revert " + std::string(label_of(spec))).ok();
            hover_tip("Revert to the default value.", {}, {});
        }
        ImGui::PopID();
        return committed;
    }
    // Absent row: the stored type's default is shown, and a row is added only when the user commits a value.
    auto& host = static_cast<EditContextHost&>(*this);
    const model::NestedTable* stored = host.table_view(table, parent);
    if (stored == nullptr || stored->rows.empty()) {
        ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%.*s: no row to copy a default from", static_cast<int>(label_of(spec).size()), label_of(spec).data()));
        ImGui::PopID();
        return false;
    }
    const u32          end = static_cast<u32>(stored->rows.size());
    model::NestedRow   row = stored->rows.back();
    model::FieldValue* key_value = leaf_named(row, key_leaf);
    model::FieldValue* default_value = leaf_named(row, value_leaf);
    if (key_value == nullptr || default_value == nullptr || !set_key(*key_value, key)) {
        ImGui::PopID();
        return false;
    }
    std::visit([](auto& x) { x = std::decay_t<decltype(x)>{}; }, default_value->v);
    draw_spec.override_state = 1;
    const Edit edit = draw_widget(draw_spec, *default_value, this, false, false, {});
    ImGui::PopID();
    if (edit != Edit::Committed) return false;
    return insert_row(RowRef{table, end, parent}, std::move(row), label_of(spec)).ok();
}

void draw_card(EditContextHost& card, const ComponentEditor& editor) {
    if (editor.header != nullptr) editor.header(card);
    // Main rows first, each group's rows together under one collapsed sub-heading, then the card's Advanced.
    const auto in_group = [](std::string_view group) { return [group](const FieldSpec& f) { return !f.advanced && f.group == group; }; };
    for (auto spec = editor.fields.begin(); spec != editor.fields.end(); ++spec) {
        if (card.stale()) return;
        if (spec->advanced) continue;
        const std::string_view group = spec->group;
        if (group.empty()) {
            card.field(*spec);
            continue;
        }
        if (std::any_of(editor.fields.begin(), spec, in_group(group))) continue;   // drawn with its group's first row
        ImGui::SetNextItemOpen(false, ImGuiCond_Once);
        if (!::echo::shell::kit::TreeNodeEx(::echo::shell::kit::Id(group.data()), ImGuiTreeNodeFlags_SpanAvailWidth, ::echo::shell::kit::format("%.*s", static_cast<int>(group.size()), group.data()))) continue;
        for (auto row = spec; row != editor.fields.end() && !card.stale(); ++row) {
            if (in_group(group)(*row)) card.field(*row);
        }
        ImGui::TreePop();
    }
    const bool any_advanced = std::any_of(editor.fields.begin(), editor.fields.end(), [](const FieldSpec& s) { return s.advanced; });
    if (any_advanced && !card.stale()) {
        ImGui::SetNextItemOpen(false, ImGuiCond_Once);
        const bool advanced_open = ::echo::shell::kit::TreeNodeEx(::echo::shell::kit::label("Advanced##card"), ImGuiTreeNodeFlags_SpanAvailWidth);
        remember_last_item(g_advanced_toggles, editor.title);
        if (advanced_open) {
            for (const FieldSpec& spec : editor.fields) {
                if (card.stale()) break;
                if (spec.advanced) card.field(spec);
            }
            ImGui::TreePop();
        }
    }
    for (const ListSpec& list : editor.lists) {
        if (card.stale()) return;
        card.list(list);
    }
    if (editor.draw != nullptr && !card.stale()) {
        if (card.targets().size() > 1) ::echo::shell::kit::TextDisabled("Changes below reach only the object picked last.");
        editor.draw(card);
    }
}

void draw_auto_card(EditContextHost& card) {
    for (const FieldSpec& spec : auto_fields(card.component().system)) {
        if (card.stale()) return;
        card.field(spec);
    }
}

// The label every object reference reads by (object_ref.hpp): never the editor's actor index.
std::string actor_label(const Scope& scope, const model::Actor& actor) {
    if (const ObjectRef* ref = level_refs(scope).by_actor(actor.id)) return ref->label;
    return object_ref_label(scope.document(), actor, scope.names());
}

void level_actors(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    out.clear();
    const std::span<const ObjectRef> refs = level_refs(scope).refs();
    out.reserve(refs.size());
    for (const ObjectRef& ref : refs) out.push_back({ref.nodeid, ref.label, {}});
}

std::string actor_ref_label(const Scope& scope, u64 nodeid) {
    if (nodeid == kNoActor) return "None";
    return object_value_label(nodeid, level_refs(scope).by_nodeid(nodeid));
}

}  // namespace echo::ui::inspect

namespace echo::ui {

std::optional<i64> enum_combo(std::span<const EnumValue> names, i64 current, bool mixed) {
    const EnumValue* held = nullptr;
    for (const EnumValue& v : names) {
        if (v.value == current) held = &v;
    }
    const std::string  preview = mixed ? std::string(inspect::kMixedFormat) : enum_value_label(names, current);
    std::optional<i64> chosen;
    const bool         open = ::echo::shell::kit::BeginCombo(::echo::shell::kit::label("##v"), ::echo::shell::kit::opt_text(preview.c_str()));
    if (!open && !mixed && held != nullptr && !held->named && ImGui::IsItemHovered()) {
        ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%.*s", static_cast<int>(kNoNameKnown.size()), kNoNameKnown.data()));
    }
    if (open) {
        for (std::size_t i = 0; i < names.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (::echo::shell::kit::Selectable(::echo::shell::kit::label(names[i].label.c_str()), &names[i] == held)) chosen = names[i].value;
            if (ImGui::IsItemHovered()) {
                if (names[i].named) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%lld", static_cast<long long>(names[i].value)));
                else ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%.*s", static_cast<int>(kNoNameKnown.size()), kNoNameKnown.data()));
            }
            ImGui::PopID();
        }
        ImGui::Separator();
        static int typed = 0;
        if (ImGui::IsWindowAppearing()) typed = static_cast<int>(current);
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("0000000000").x);
        ::echo::shell::kit::InputInt(::echo::shell::kit::label("Other"), &typed, 0);
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            chosen = typed;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndCombo();
    }
    return chosen;
}

}  // namespace echo::ui
