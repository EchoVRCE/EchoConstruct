#include "script_component_editor.hpp"
#include "editor_kit.hpp"

#include <ui/event_xref.hpp>
#include <ui/inspect_widgets.hpp>
#include <ui/object_ref_picker.hpp>
#include <ui/finding_text.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/place_tools.hpp>
#include <echo/scripting/script_schema.hpp>
#include <imgui.h>
#include "../../../../third_party/lucide/lucide_icons.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <optional>
#include <type_traits>
#include <unordered_set>
#include "../kit_imgui.hpp"

namespace echo::ui::script_card {
using namespace editor_kit;
namespace {

using script::ParamUsage;
using script::ScriptParam;
using script::ScriptParamValue;
using script::ScriptInstanceView;

bool is_unnamed(std::string_view label) { return label.empty() || label.starts_with("unnamed ") || label.starts_with("0x"); }

RowKind kind_of(const ScriptParam& p) {
    switch (p.value.index()) {
    case 0:  return RowKind::Number;
    case 1:  return RowKind::Pair;
    case 2:  return RowKind::Vector;
    case 3:  return p.usage == ParamUsage::Color ? RowKind::Colour : RowKind::Quad;
    case 4:  return RowKind::Integer;
    case 5:  return p.usage == ParamUsage::EventListen || p.usage == ParamUsage::EventSend ? RowKind::Event : RowKind::Name;
    case 6:  return RowKind::Toggle;
    case 7:  return RowKind::Text;
    default: return RowKind::Link;
    }
}

std::string_view noun_of(RowKind k) {
    switch (k) {
    case RowKind::Number:  return "number";
    case RowKind::Pair:    return "pair of numbers";
    case RowKind::Vector:  return "vector";
    case RowKind::Quad:    return "four numbers";
    case RowKind::Colour:  return "colour";
    case RowKind::Integer: return "whole number";
    case RowKind::Toggle:  return "switch";
    case RowKind::Event:   return "event";
    case RowKind::Name:    return "name";
    case RowKind::Text:    return "text";
    case RowKind::Link:    return "link";
    }
    return "value";
}

std::string tooltip_of(const ScriptParam& p, RowKind k) {
    switch (p.usage) {
    case ParamUsage::EventListen: return "The event this script waits for. None leaves it unset.";
    case ParamUsage::EventSend:   return "The event this script sends. None leaves it unset.";
    case ParamUsage::Position:    return "A position in the level that the script uses.";
    case ParamUsage::Rotation:    return "A rotation the script reads.";
    case ParamUsage::Color:       return "A colour the script applies.";
    case ParamUsage::ActorTarget: return "The object this script acts on.";
    case ParamUsage::TextUi:      return "Text the script shows on screen.";
    default: break;
    }
    switch (k) {
    case RowKind::Toggle:  return "An on/off switch this script reads.";
    case RowKind::Integer: return "A whole number this script reads.";
    case RowKind::Name:    return "A named value this script reads.";
    case RowKind::Text:    return "Text this script reads, up to 63 plain characters.";
    case RowKind::Link:    return "A link to another object or script node.";
    case RowKind::Number:  return "A number this script reads.";
    default:               return "Numbers this script reads, one per box.";
    }
}

bool schema_has(u64 asset, const ScriptParam& p) {
    const std::shared_ptr<const script::ScriptSchema> schema = script::schema_for(asset);
    return schema != nullptr && schema->whole && !p.unused;
}

std::string refusal_text(const auto& result) {
    if (result.diagnostics().empty()) return "The edit was refused.";
    return result.diagnostics().front().message;
}

std::string submit(inspect::Scope& scope, Result<persist::AuthoredCommand> made, std::string_view label) {
    if (!made.has_value()) return refusal_text(made);
    const Status done = scope.submit(std::move(made.value()), label);
    return done.ok() ? std::string() : refusal_text(done);
}

// â”€â”€ Drawing â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

// A drag spans frames while the stored value stays put, so the value being dragged is held here until release.
struct LiveEdit {
    ImGuiID          id = 0;
    ScriptParamValue value;
};
LiveEdit g_live;

struct CardError {
    u64         card = 0;
    std::string message;
};
CardError g_error;

u64 card_key(const ScriptInstanceView& v) { return (static_cast<u64>(v.host) << 32) ^ static_cast<u64>(v.instance); }

std::optional<ScriptInstanceView> current_view(const inspect::EditContext& ctx) {
    const std::vector<ScriptInstanceView> views = script::script_instances(ctx.document(), ctx.actor().id);
    const ScriptInstanceView* v = view_for(views, ctx.component().instance_name);
    return v != nullptr ? std::optional<ScriptInstanceView>(*v) : std::nullopt;
}

// Everything the card draws that is derived from the document, so a steady frame allocates nothing.
struct CachedCard {
    const model::Document*            doc{};
    u64                               revision{};
    u64                               lifts{};
    ActorId                           actor{};
    Symbol64                          instance{};
    std::optional<ScriptInstanceView> view;
    CardModel                         model;
    char                              unnamed_heading[48]{};
};
std::vector<CachedCard> g_cards;
bool                    g_uncached = false;

CachedCard build_card(const inspect::EditContext& ctx, u64 revision, u64 lifts) {
    CachedCard card{&ctx.document(), revision, lifts, ctx.actor().id, ctx.component().instance_name};
    card.view = current_view(ctx);
    if (!card.view) return card;
    card.model = card_model(ctx.document(), *card.view);
    std::snprintf(card.unnamed_heading, sizeof card.unnamed_heading, "Unnamed parameters (%zu)###unnamed", card.model.unnamed.size());
    return card;
}

// Keyed by document, edit revision, finished lifts (a graph becomes available) and card; entries for any other
// key are dropped, so the cache holds only the shown object's cards.
const CachedCard& cached_card(const inspect::EditContext& ctx) {
    const model::Document* doc = &ctx.document();
    const u64              revision = ctx.controller().edit_revision();
    const u64              lifts = stock_lift_generation();
    const ActorId          actor = ctx.actor().id;
    const Symbol64         instance = ctx.component().instance_name;
    if (g_uncached) g_cards.clear();
    std::erase_if(g_cards, [&](const CachedCard& c) { return c.doc != doc || c.revision != revision || c.lifts != lifts || !(c.actor == actor); });
    for (const CachedCard& c : g_cards)
        if (c.instance == instance) return c;
    return g_cards.emplace_back(build_card(ctx, revision, lifts));
}

void control_width(float trailing) { ImGui::SetNextItemWidth(-(trailing > 0.f ? trailing + ImGui::GetStyle().ItemSpacing.x : FLT_MIN)); }

struct NumberFormat {
    char text[24];
};
NumberFormat unit_format(const CardRow& row, const char* base) {
    NumberFormat f;
    std::snprintf(f.text, sizeof f.text, "%s%s%s", base, row.unit.empty() ? "" : " ", row.unit.c_str());
    return f;
}

const char* link_text(const ScriptParamValue& value) {
    return std::holds_alternative<script::ConnectionValue>(value) ? "A script node" : "An asset element";
}

// A link to an object (a teleport's destination) draws through the shared object picker. None and Clear write
// actor_name 0, the schema default an unset link already holds. True on the frame a choice is made.
bool draw_actor_link(inspect::EditContext& ctx, script::ActorRefValue& ref, float trailing) {
    const std::optional<u64> chosen = inspect::object_ref_picker(ctx, {.current = ref.actor_name, .trailing = trailing});
    if (!chosen || *chosen == ref.actor_name) return false;
    ref.actor_name = *chosen;
    return true;
}

// One row; returns the value to commit on the frame the edit finishes.
std::optional<ScriptParamValue> draw_row(inspect::EditContext& ctx, const CardRow& row, const ScriptParam& p,
                                         float trailing) {
    const bool disabled = !row.disabled_reason.empty();
    if (row.kind == RowKind::Event || row.kind == RowKind::Name) {
        inspect::FieldSpec spec;
        spec.field = row.field;
        spec.label = row.label;
        spec.tooltip = row.tooltip;
        spec.widget = row.kind == RowKind::Event ? inspect::Widget::Event : inspect::Widget::Symbol;
        spec.disabled_reason = row.disabled_reason;
        spec.override_state = row.is_default ? 1 : 0;
        if (row.kind == RowKind::Event) {
            spec.source = event_symbols;
            spec.mint = mint_event;
            spec.allow_new = p.usage == ParamUsage::EventSend;
        }
        const u64 stored = std::get<u64>(p.value);
        model::FieldValue shown;
        shown.v = row.kind == RowKind::Event && stored == kNoEvent ? u64{0} : stored;
        if (!ctx.value_widget(spec, shown)) return std::nullopt;
        const u64 picked = std::get<u64>(shown.v);
        return ScriptParamValue(row.kind == RowKind::Event && picked == 0 ? kNoEvent : picked);
    }

    const ImGuiID id = ImGui::GetID("##v");
    ScriptParamValue value = g_live.id == id ? g_live.value : p.value;
    bool changed = false;
    bool finished = false;
    if (row.kind == RowKind::Colour) {
        auto& c = std::get<std::array<f32, 4>>(value);
        const inspect::WidgetEdit edit = inspect::colour_edit(row.label, std::span<f32>(c.data(), 4), inspect::ColourSpace::Linear,
                                                              false, row.tooltip, disabled);
        changed = edit != inspect::WidgetEdit::None;
        finished = edit == inspect::WidgetEdit::Committed;
    } else {
        inspect::row_label(row.label, row.tooltip, row.field, row.disabled_reason);
        ::echo::shell::kit::BeginDisabled(disabled, "why.field.read_only");
        control_width(trailing);
        std::visit([&](auto& x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, f32>) {
                changed = ::echo::shell::kit::DragFloat(::echo::shell::kit::label("##v"), &x, 0.05f, 0.f, 0.f, ::echo::shell::kit::opt_text(unit_format(row, "%.3f").text));
            } else if constexpr (std::is_same_v<T, std::array<f32, 2>>) {
                changed = ::echo::shell::kit::DragFloat2(::echo::shell::kit::label("##v"), x.data(), 0.05f, 0.f, 0.f, ::echo::shell::kit::opt_text(unit_format(row, "%.3f").text));
            } else if constexpr (std::is_same_v<T, std::array<f32, 3>>) {
                changed = ::echo::shell::kit::DragFloat3(::echo::shell::kit::label("##v"), x.data(), 0.05f, 0.f, 0.f, ::echo::shell::kit::opt_text(unit_format(row, "%.2f").text));
            } else if constexpr (std::is_same_v<T, std::array<f32, 4>>) {
                changed = ::echo::shell::kit::DragFloat4(::echo::shell::kit::label("##v"), x.data(), 0.05f, 0.f, 0.f, ::echo::shell::kit::opt_text(unit_format(row, "%.3f").text));
            } else if constexpr (std::is_same_v<T, i64>) {
                changed = ::echo::shell::kit::DragScalar(::echo::shell::kit::label("##v"), ImGuiDataType_S64, &x, 0.2f);
            } else if constexpr (std::is_same_v<T, bool>) {
                changed = finished = ::echo::shell::kit::Checkbox(::echo::shell::kit::label("##v"), &x);
            } else if constexpr (std::is_same_v<T, std::string>) {
                char buffer[64] = {};
                x.copy(buffer, std::min<std::size_t>(x.size(), sizeof buffer - 1));
                if (::echo::shell::kit::InputText(::echo::shell::kit::label("##v"), buffer, sizeof buffer)) {
                    x.assign(buffer);
                    std::erase_if(x, [](char ch) { return static_cast<unsigned char>(ch) < 0x20 || static_cast<unsigned char>(ch) > 0x7E; });
                    changed = true;
                }
            } else if constexpr (std::is_same_v<T, script::ActorRefValue>) {
                changed = finished = draw_actor_link(ctx, x, trailing);
            } else {
                ImGui::AlignTextToFramePadding();
                ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", link_text(value)));
            }
        }, value);
        if (!finished) finished = ImGui::IsItemDeactivatedAfterEdit();
        ::echo::shell::kit::EndDisabled();
    }
    if (finished) {
        if (g_live.id == id) g_live.id = 0;
        return value;
    }
    if (changed) g_live = {id, value};
    else if (g_live.id == id && !ImGui::IsItemActive()) g_live.id = 0;
    return std::nullopt;
}

void draw_rows(inspect::EditContext& ctx, const CachedCard& card, std::span<const CardRow> rows) {
    const ScriptInstanceView& view = *card.view;
    const float button = ImGui::GetFrameHeight();
    for (const CardRow& row : rows) {
        const ScriptParam& p = view.params[row.param];
        ImGui::PushID(static_cast<int>(row.param));
        const bool has_button = row.is_default || row.can_revert;
        std::string error;
        if (const std::optional<ScriptParamValue> next = draw_row(ctx, row, p, has_button ? button : 0.f);
            next && !(*next == p.value)) {
            error = commit_param(ctx, view, p, *next);
        }
        if (has_button) {
            ImGui::SameLine();
            if (row.is_default) {
                if (kit::Button("+", kit::Kind::Secondary, kit::Size::Sm)) error = add_param(ctx, view, p);
                ::echo::shell::kit::SetItemTooltip("Set this value on this object, starting from the script's default.");
            } else {
                if (kit::Button("x", kit::Kind::Secondary, kit::Size::Sm)) error = revert_param(ctx, view, p);
                ::echo::shell::kit::SetItemTooltip("Go back to the script's default value.");
            }
        }
        if (!error.empty()) g_error = {card_key(view), error};
        ImGui::PopID();
    }
}

std::string card_title(const inspect::EditContext& ctx) {
    const std::optional<ScriptInstanceView> view = current_view(ctx);
    return view ? script_display_name(ctx.document(), view->host, view->instance) : std::string("Script");
}

void draw_card(inspect::EditContext& ctx) {
    const CachedCard& card = cached_card(ctx);
    if (!card.view) {
        ::echo::shell::kit::TextDisabled("This script is switched off for this map, so it has no values to set.");
        return;
    }
    const ScriptInstanceView* view = &*card.view;
    const CardModel& model = card.model;
    if (model.graph_available) {
        if (kit::Button("Open graph")) ctx.navigate({inspect::NavTarget::Kind::ScriptAsset, view->asset});
        ::echo::shell::kit::SetItemTooltip("Open this script's logic as a graph in Library > Scripts.");
    } else {
        request_stock_lift(view->asset);
        ::echo::shell::kit::TextDisabled("This script's logic can't be opened as a graph yet.");
    }
    if (!view->starts_enabled) ::echo::shell::kit::TextDisabled("Starts switched off.");
    if (model.named.empty() && model.unnamed.empty()) kit::EmptyState(nullptr, nullptr, "This script has no values to set.");
    draw_rows(ctx, card, model.named);
    if (!model.unnamed.empty()) {
        const bool open = ::echo::shell::kit::TreeNodeEx(::echo::shell::kit::label(card.unnamed_heading), ImGuiTreeNodeFlags_SpanAvailWidth);
        ::echo::shell::kit::SetItemTooltip("Values this script reads whose names were not recovered. Change them with care.");
        if (open) {
            draw_rows(ctx, card, model.unnamed);
            ImGui::TreePop();
        }
    }
    if (g_error.card == card_key(*view) && !g_error.message.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.75f, 0.3f, 1.f));
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", g_error.message.c_str()));
        ImGui::PopStyleColor();
    }
}

const inspect::ComponentEditor kScriptEditor{
    .type_name = "CScriptCR",
    .title = "Script",
    .icon = ICON_LC_FILE_CODE,
    .draw = draw_card,
    .order = 20,
    .title_of = card_title,
};
const inspect::ComponentEditorRegistration kScriptRegistration{kScriptEditor};

}  // namespace

std::string script_title(u64 asset) {
    // A script known only by its symbol ("mnu_player_logic") reads as that symbol in words; the card's title tooltip
    // keeps the raw name.
    std::string title = script_display_name(asset);
    const std::string symbol = shown_symbol(asset);
    const std::size_t at = title.find(symbol);
    if (at != std::string::npos && !symbol.starts_with("0x") && symbol.find('_') != std::string::npos)
        title.replace(at, symbol.size(), friendly_label(symbol));
    return title;
}

void set_uncached(bool on) {
    g_uncached = on;
    g_cards.clear();
}

CardModel card_model(const model::Document& doc, const ScriptInstanceView& view) {
    CardModel model;
    model.title = script_display_name(doc, view.host, view.instance);
    const StockLifts lifts = stock_lift_results();
    const auto lift = lifts.find(view.asset);
    model.graph_available = lift != lifts.end() && lift->second->complete();
    for (std::size_t i = 0; i < view.params.size(); ++i) {
        const ScriptParam& p = view.params[i];
        CardRow row;
        row.param = i;
        row.kind = kind_of(p);
        row.tooltip = tooltip_of(p, row.kind);
        row.unit = p.usage == ParamUsage::Position ? "m" : "";
        row.is_default = p.source == ScriptParam::Source::SchemaDefault;
        row.can_revert = !row.is_default && p.authorable && schema_has(view.asset, p);
        if (!p.authorable) row.disabled_reason = p.why_not.empty() ? "This value can't be edited yet." : p.why_not;
        else if (row.is_default) row.disabled_reason = "Uses the script's default. Press + to set a value on this object.";
        else if (row.kind == RowKind::Name) row.disabled_reason = "Named values other than events can't be picked here yet.";
        else if (row.kind == RowKind::Link && !std::holds_alternative<script::ActorRefValue>(p.value)) row.disabled_reason = "Links are shown here and edited under Advanced.";
        if (is_unnamed(p.label)) {
            row.label = "Unnamed " + std::string(noun_of(row.kind)) + " " + std::to_string(model.unnamed.size() + 1);
            row.tooltip += " Its id reads as " + kit::IdName(p.name) + ".";
            model.unnamed.push_back(std::move(row));
        } else {
            row.label = friendly_label(p.label);
            row.field = p.label;
            if (view.asset == kSpawnOrbScript && p.label == "L0") {
                row.label = "Destination";
                row.tooltip = "Where a player using this orb arrives. Select it to move it with its handle.";
            }
            model.named.push_back(std::move(row));
        }
    }
    return model;
}

std::vector<std::string> lint_card(const CardModel& model) {
    std::vector<std::string> problems;
    const auto raw_text = [](std::string_view s) {
        return s.find('_') != std::string_view::npos || s.find("0x") != std::string_view::npos || s.find('[') != std::string_view::npos;
    };
    if (model.title.empty() || raw_text(model.title)) problems.push_back("card title '" + model.title + "' is empty or raw");
    const auto check = [&](const CardRow& row) {
        const std::string at = "row '" + row.label + "'";
        if (row.label.empty()) problems.push_back(at + ": empty label");
        if (raw_text(row.label)) problems.push_back(at + ": label shows a raw name, hex or index");
        if (!row.label.empty() && !std::isupper(static_cast<unsigned char>(row.label[0]))) problems.push_back(at + ": label is not sentence case");
        if (row.tooltip.empty()) problems.push_back(at + ": no tooltip");
        if (row.kind == RowKind::Vector && row.unit.empty() && row.tooltip.find("position") != std::string::npos) {
            problems.push_back(at + ": a position without a unit");
        }
    };
    for (const CardRow& row : model.named) check(row);
    for (const CardRow& row : model.unnamed) check(row);
    return problems;
}

const ScriptInstanceView* view_for(std::span<const ScriptInstanceView> views, Symbol64 instance) {
    const auto it = std::find_if(views.begin(), views.end(), [&](const ScriptInstanceView& v) { return v.instance == instance; });
    return it != views.end() ? &*it : nullptr;
}

std::vector<ActorId> script_hosts(const model::Document& doc, u64 asset) {
    std::vector<ActorId>        hosts;
    std::unordered_set<u32>     seen;
    for (const ScriptInstanceView& v : script::script_instances_of(doc, asset)) {
        if (seen.insert(static_cast<u32>(v.host)).second) hosts.push_back(v.host);
    }
    return hosts;
}

std::string commit_param(inspect::Scope& scope, const ScriptInstanceView& view, const ScriptParam& p, const ScriptParamValue& value) {
    return submit(scope, script::author_set_param(scope.document(), view.host, view.instance, script::key_of(p), value), "Edit script value");
}

std::string add_param(inspect::Scope& scope, const ScriptInstanceView& view, const ScriptParam& p) {
    return submit(scope, script::author_add_param(scope.document(), view.host, view.instance, script::key_of(p), p.value), "Set script value");
}

std::string revert_param(inspect::Scope& scope, const ScriptInstanceView& view, const ScriptParam& p) {
    return submit(scope, script::author_remove_param(scope.document(), view.host, view.instance, script::key_of(p)), "Revert script value");
}

}  // namespace echo::ui::script_card
