#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include "ui_kit.hpp"

#include "add_popup.hpp"
#include "panels.hpp"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <imgui_internal.h>

#include "theme.hpp"
#include "typed_edit.hpp"
#include <ui/names.hpp>
#include <echo/foundation/work_counters.hpp>
#include "user_intent.hpp"

namespace echo::shell::kit {
namespace {

float px(float units) { return std::round(units * ui_scale()); }

ImFont* pick(ImFont* font) { return font != nullptr ? font : ImGui::GetFont(); }

const ui::NameTable& empty_names() {
    static const ui::NameTable names;
    return names;
}

// The kit's text gate (FWR-44): every string a kit widget draws or sizes passes here, so an id inside carrier text
// reads as its real name. Text without an id token is drawn in place, with no copy.
const ui::NameTable& gate_names(const ui::DisplayRefs& refs) { return refs.names != nullptr ? *refs.names : empty_names(); }

// What a kit text sink draws. Under the ux2-kit-raw must-fail it is the caller's text as it came, as a sink that
// skipped the gate would draw it.
struct KitText {
    ui::UserText shown;
    const char*  raw;
    const char*  c_str() const { return perf::mutant("ux2-kit-raw") ? raw : shown.c_str(); }
};

KitText kit_text(const char* text) {
    const ui::DisplayRefs refs = ui::display_refs();
    return {ui::user_text(text, gate_names(refs), refs.document), text};
}

template <class Use>
auto with_kit_text(const char* text, const char* end, Use use) {
    if (text == nullptr || perf::mutant("ux2-kit-raw")) return use(text, end);
    const std::string_view range =
        end != nullptr ? std::string_view(text, static_cast<std::size_t>(end - text)) : std::string_view(text);
    if (!ui::has_id_token(range)) return use(text, end);
    const ui::DisplayRefs refs  = ui::display_refs();
    const ui::UserText    shown = ui::user_text(range, gate_names(refs), refs.document);
    return use(shown.c_str(), shown.c_str() + shown.view().size());
}

// A label ImGui also hashes into the widget's id (ui::UserLabel): the drawn part is gated, the id part never drawn.
struct KitLabel {
    ui::UserLabel label;
    const char*   raw;
    const char*   imgui() const { return perf::mutant("ux2-kit-raw") ? raw : label.imgui(); }
    std::string_view shown() const {
        if (!perf::mutant("ux2-kit-raw") || raw == nullptr) return label.shown();
        return std::string_view(raw, static_cast<std::size_t>(ImGui::FindRenderedTextEnd(raw) - raw));
    }
};

KitLabel kit_label(const char* label) {
    const ui::DisplayRefs refs = ui::display_refs();
    return {ui::user_label(label, gate_names(refs), refs.document), label};
}

struct WhyDisabled {
    const char* key;       // shown on hover of the scope
    bool        grouped;   // the scope greys its controls, so it is one group whose hover shows the key
    const char* reason;    // the caller's computed why, shown in place of the key's text
};
thread_local std::vector<WhyDisabled> t_why_disabled;   // BeginDisabled's scopes, innermost last
int         g_why_tip_frame = -1;                        // the frame an inner greyed scope already showed its tip
const char* g_last_why_tip  = nullptr;
std::string g_last_why_reason;   // owns the computed why last shown, for probe::last_why_disabled_tip

ImVec2 measure(ImFont* font, const char* text, const char* end = nullptr) {
    return with_kit_text(text, end, [&](const char* from, const char* to) {
        return font->CalcTextSizeA(font->FontSize, FLT_MAX, 0.f, from, to);
    });
}

void draw_text(ImFont* font, ImVec2 pos, ImU32 colour, const char* text, const char* end = nullptr) {
    with_kit_text(text, end, [&](const char* from, const char* to) {
        ImGui::GetWindowDrawList()->AddText(font, font->FontSize, ImVec2(std::round(pos.x), std::round(pos.y)), colour, from, to);
    });
}

const tok::TonePair& chip_pair(Tone tone) {
    switch (tone) {
        case Tone::Ok: return tok::chip_ok;
        case Tone::Warn: return tok::chip_warn;
        case Tone::Error: return tok::chip_error;
        case Tone::Accent:
        case Tone::Info: return tok::chip_accent;
        case Tone::Neutral: break;
    }
    return tok::chip_neutral;
}

const tok::TonePair& banner_pair(Tone tone) {
    switch (tone) {
        case Tone::Warn: return tok::banner_warn;
        case Tone::Error: return tok::banner_error;
        default: return tok::banner_info;
    }
}

ImU32 solid(Tone tone) {
    switch (tone) {
        case Tone::Ok: return tok::ok;
        case Tone::Warn: return tok::warn;
        case Tone::Error: return tok::error;
        case Tone::Accent: return tok::accent;
        case Tone::Info: return tok::info;
        case Tone::Neutral: break;
    }
    return tok::text_disabled;
}

const char* banner_icon(Tone tone) {
    switch (tone) {
        case Tone::Warn: return ICON_LC_TRIANGLE_ALERT;
        case Tone::Error: return ICON_LC_CIRCLE_ALERT;
        default: return ICON_LC_INFO;
    }
}

const char*  g_last_disabled_tooltip = nullptr;
probe::Mutant g_mutant = probe::Mutant::None;

ImU32 accent() { return g_mutant == probe::Mutant::Accent ? tok::warn : tok::accent; }

// A control's tooltip: its ui_text key, plus the reason when it is disabled.
void control_tooltip(const char* tip_key, const char* disabled_reason) {
    if (disabled_reason == nullptr) {
        if (tip_key != nullptr) item_tooltip(tip_key);
        return;
    }
    const char* tip = tip_key != nullptr ? ui_text(tip_key) : nullptr;
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) return;
    g_last_disabled_tooltip = disabled_reason;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.f);
    if (tip != nullptr) ImGui::TextUnformatted(kit_text(tip).c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, tok::chip_warn.fg);
    ImGui::TextUnformatted(ICON_LC_CIRCLE_ALERT);
    ImGui::SameLine(0.f, px(4));
    ImGui::TextUnformatted(kit_text(disabled_reason).c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

#ifdef IMGUI_ENABLE_TEST_ENGINE
char g_field_label[64] = {};  // the last FieldLabel's text, for a Toggle whose id has no visible part

const char* toggle_label(const char* id, const char* visible_end) { return visible_end != id ? id : g_field_label; }
#else
const char* toggle_label(const char* id, const char*) { return id; }
#endif

// Adds a pressable item at `bb` and reports `label` to the UI recorder; `disabled` items take no input but still
// show their tooltip.
bool press(const ImRect& bb, ImGuiID id, const char* label, bool disabled, bool* hovered, bool* held, ImGuiButtonFlags flags = 0) {
    *hovered = *held = false;
    if (!ImGui::ItemAdd(bb, id, nullptr, disabled ? ImGuiItemFlags_Disabled : ImGuiItemFlags_None)) return false;
#ifdef IMGUI_ENABLE_TEST_ENGINE
    ImGuiContext& g = *GImGui;
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, 0);
#else
    (void)label;
#endif
    if (disabled) return false;
    return ImGui::ButtonBehavior(bb, id, hovered, held, flags);
}

void rect(const ImRect& bb, ImU32 fill, ImU32 outline, float rounding) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (fill != 0) dl->AddRectFilled(bb.Min, bb.Max, fill, rounding);
    if (outline != 0) dl->AddRect(bb.Min, bb.Max, outline, rounding);
}

struct Look {
    ImU32 fill, outline, text;
};

Look button_look(Kind kind, bool disabled, bool hovered, bool held) {
    if (disabled) return {tok::bg_raised, tok::border, tok::text_disabled};
    switch (kind) {
        case Kind::Primary:
            return {held ? tok::accent_pressed : hovered ? tok::accent_hover : accent(), 0, tok::on_accent};
        case Kind::Tertiary: return {hovered ? tok::bg_hover : 0u, 0, hovered ? tok::accent_hover : tok::link};
        case Kind::Danger:
            return {held ? tok::banner_error.bg : tok::chip_error.bg, hovered ? tok::chip_error.fg : tok::border_strong,
                    tok::chip_error.fg};
        case Kind::Secondary: break;
    }
    return {held ? tok::bg_active : hovered ? tok::bg_hover : tok::bg_raised, hovered ? tok::text_faint : tok::border_strong,
            tok::text};
}

// A chip drawn at `pos` without an item of its own (card headers, tool summaries).
ImVec2 chip_extent(const char* text) {
    ImFont* font = pick(fonts().status);
    return ImVec2(measure(font, text).x + px(16), px(size::chip_h));
}

void draw_chip(ImVec2 pos, const char* text, const tok::TonePair& pair, ImU32 fill_override = 0) {
    ImFont*      font = pick(fonts().status);
    const ImVec2 extent = chip_extent(text);
    rect(ImRect(pos, pos + extent), fill_override != 0 ? fill_override : pair.bg, 0, px(size::r_chip));
    draw_text(font, ImVec2(pos.x + px(8), pos.y + (extent.y - font->FontSize) * 0.5f), pair.fg, text);
}

// Small icon-only control; the tooltip is mandatory (`tip_key`, else the label text).
// Inside BeginDisabled. Dear ImGui dims only what it draws itself.
bool greyed() { return (ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0; }

bool icon_button(ImGuiID id, ImVec2 pos, const char* icon, bool on, const char* tip_key, const char* tip,
                 const char* tip_end) {
    const float  side = px(24);
    const ImRect bb(pos, pos + ImVec2(side, side));
    bool         hovered = false, held = false;
    const bool   pressed = press(bb, id, tip, false, &hovered, &held);
    rect(bb, held || on ? tok::bg_active : hovered ? tok::bg_hover : 0u, 0, px(5));
    ImFont*      font = pick(fonts().ui);
    const ImVec2 glyph = measure(font, icon);
    draw_text(font, bb.Min + (ImVec2(side, side) - glyph) * 0.5f, greyed() ? tok::text_disabled : on || hovered ? tok::text : tok::text_dim, icon);
    ImGui::RenderNavCursor(bb, id);
    if (tip_key != nullptr) {
        item_tooltip(tip_key);
    } else if (tip != nullptr && tip != tip_end && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        with_kit_text(tip, tip_end, [](const char* from, const char* to) {
            ImGui::SetTooltip("%.*s", static_cast<int>(to - from), from);
        });
    }
    return pressed;
}

// ---- toolbar state: last frame's widths, so the overflow is known before the items are drawn
constexpr int kMaxToolbars = 16;
constexpr int kMaxTools = 64;

struct ToolbarState {
    ImGuiID id{};
    float   width[kMaxTools]{};
    bool    pinned[kMaxTools]{};
    bool    overflow[kMaxTools]{};
    int     count{};
    int     overflow_count{};
};

ToolbarState  g_toolbars[kMaxToolbars];
ToolbarState* g_toolbar = nullptr;
int           g_tool_index = 0;
int           g_strip_tools = 0;   // tools the strip has placed this frame
int           g_tool_group_index = -1;   // the open tool group's slot while the strip draws it, else -1
bool          g_toolbar_more_pass = false;
ImGuiID       g_toolbar_more_id = 0;
bool          g_tool_menu_is_menu[4]{};
int           g_tool_menu_depth = 0;

ToolbarState& toolbar_state(ImGuiID id) {
    for (ToolbarState& t : g_toolbars) {
        if (t.id == id) return t;
    }
    for (ToolbarState& t : g_toolbars) {
        if (t.id == 0) {
            t.id = id;
            return t;
        }
    }
    IM_ASSERT(false && "more than kMaxToolbars kit toolbars");
    return g_toolbars[kMaxToolbars - 1];
}

ImGuiID more_popup_id(ImGuiID toolbar) { return ImHashStr("##toolbar_more", 0, toolbar); }

float tool_gap() { return px(6); }

float more_width() {
    ImFont* font = pick(fonts().ui);
    return px(20) + measure(font, "More").x + px(6) + measure(font, ICON_LC_CHEVRON_DOWN).x;
}

// The index of the next toolbar item, and whether it is drawn in this pass.
enum class ToolPass : std::uint8_t { Strip, Menu, Skip };

ToolPass next_tool(int* index) {
    if (g_toolbar == nullptr) return ToolPass::Strip;
    *index = g_tool_index++;
    // A slot is pinned only while a pinned group holds it: another mode reuses the index for an unpinned tool.
    if (*index < kMaxTools) g_toolbar->pinned[*index] = false;
    const bool overflowed = *index < kMaxTools && g_toolbar->overflow[*index];
    if (g_toolbar_more_pass) return overflowed ? ToolPass::Menu : ToolPass::Skip;
    return overflowed ? ToolPass::Skip : ToolPass::Strip;
}

// Every strip tool but the first follows the one before it on the strip's row.
void strip_same_line(float gap) {
    if (g_toolbar != nullptr && g_strip_tools++ > 0) ImGui::SameLine(0.f, gap);
}

void record_tool_width(int index, float width) {
    if (g_toolbar != nullptr && index >= 0 && index < kMaxTools) g_toolbar->width[index] = width;
}

struct ToolText {
    const char* label;
    const char* label_end;
    const char* icon;
    const char* chip;
    bool        chevron;
};

float tool_width(const ToolText& t) {
    ImFont* font = pick(fonts().ui);
    float   w = px(20) + measure(font, t.label, t.label_end).x;
    if (t.icon != nullptr) w += measure(font, t.icon).x + px(6);
    if (t.chip != nullptr) w += chip_extent(t.chip).x + px(6);
    if (t.chevron) w += measure(font, ICON_LC_CHEVRON_DOWN).x + px(6);
    return w;
}

// One tool in the strip; true when pressed.
bool draw_tool(ImGuiID id, const ToolText& t, Tool kind, bool open, const char* tip_key, const char* disabled_reason) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    const float  w = tool_width(t);
    const float  h = px(size::tool_h);
    const ImVec2 pos = window->DC.CursorPos;
    const ImRect bb(pos, pos + ImVec2(w, h));
    ImGui::ItemSize(bb);
    bool       hovered = false, held = false;
    const bool disabled = disabled_reason != nullptr;
    const bool pressed = press(bb, id, t.label, disabled, &hovered, &held);
    ImU32      fill = held ? tok::bg_active : hovered || open ? tok::bg_hover : 0u;
    ImU32      ring = 0;
    ImU32      text = disabled ? tok::text_disabled : hovered ? tok::text : tok::text_2;
    if (kind == Tool::On && !disabled) {
        fill = tok::bg_selected;
        ring = tok::selected_ring;
        text = tok::text;
    } else if (kind == Tool::Primary && !disabled) {
        fill = held ? tok::accent_pressed : hovered ? tok::accent_hover : accent();
        text = tok::on_accent;
    }
    rect(bb, fill, ring, px(size::r_button));
    ImFont* font = pick(kind == Tool::Primary ? fonts().title : fonts().ui);
    float   x = bb.Min.x + px(10);
    const float y = bb.Min.y + (h - font->FontSize) * 0.5f;
    if (t.icon != nullptr) {
        draw_text(font, ImVec2(x, y), text, t.icon);
        x += measure(font, t.icon).x + px(6);
    }
    draw_text(font, ImVec2(x, y), text, t.label, t.label_end);
    x += measure(font, t.label, t.label_end).x;
    if (t.chip != nullptr) {
        x += px(6);
        draw_chip(ImVec2(x, bb.Min.y + (h - px(size::chip_h)) * 0.5f), t.chip, tok::chip_neutral);
        x += chip_extent(t.chip).x;
    }
    if (t.chevron) draw_text(font, ImVec2(x + px(6), y), tok::text_dim, ICON_LC_CHEVRON_DOWN);
    ImGui::RenderNavCursor(bb, id);
    control_tooltip(tip_key, disabled_reason);
    return pressed;
}

// ---- segmented control
struct SegmentedState {
    ImGuiID id{};
    ImVec2  start{};
    float   x{};
    float   height{};
    float   segment_h{};
    bool    first{};
    bool    active{};
};
SegmentedState g_seg;

// ---- cards and footers: open state per card type, persisted as "EchoCards"
ImGuiStorage g_card_state;   // key -> 1 closed, 2 open (0 = never seen)
bool         g_force_open = false;
bool         g_show_advanced_everywhere = false;
std::string  g_help_anchor;
int          g_help_frame = -1;

struct CardFrame {
    ImGuiID key{};
    ImGuiID menu_popup{};
    bool    open{};
};
constexpr int kMaxCardDepth = 8;
CardFrame     g_cards[kMaxCardDepth];
int           g_card_depth = 0;


struct BannerFrame {
    ImGuiID key{};
};
BannerFrame g_banners[4];
int         g_banner_depth = 0;

bool stored_open(ImGuiID key, bool default_open) {
    int state = g_card_state.GetInt(key, 0);
    if (state == 0) {
        state = default_open ? 2 : 1;
        g_card_state.SetInt(key, state);
        ImGui::MarkIniSettingsDirty();
    }
    return state == 2;
}

void store_open(ImGuiID key, bool open) {
    g_card_state.SetInt(key, open ? 2 : 1);
    ImGui::MarkIniSettingsDirty();
}

// A full-width footer row ("▸ Advanced (3)") with a divider on top; true when open.
bool footer(const char* id, const char* text, int count, bool force) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiID parent = g_card_depth > 0 ? g_cards[g_card_depth - 1].key : window->ID;
    const ImGuiID key = ImHashStr(id, 0, parent);
    bool          open = force || stored_open(key, false);
    const float   h = px(30);
    const ImVec2  pos = window->DC.CursorPos;
    const bool    in_card = g_card_depth > 0;
    const float   left = in_card ? window->Pos.x : pos.x;
    const float   right = in_card ? window->Pos.x + window->Size.x : pos.x + ImGui::GetContentRegionAvail().x;
    const ImRect  bb(ImVec2(left, pos.y), ImVec2(right, pos.y + h));
    ImGui::ItemSize(ImVec2(right - pos.x, h));
    const ImGuiID item = window->GetID(id);
    bool          hovered = false, held = false;
    if (press(bb, item, text, false, &hovered, &held) && !force) {
        open = !open;
        store_open(key, open);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) dl->AddRectFilled(bb.Min, bb.Max, tok::bg_hover);
    dl->AddLine(bb.Min, ImVec2(bb.Max.x, bb.Min.y), tok::border);
    ImFont*     font = pick(fonts().status);
    const ImU32 colour = open || hovered ? tok::text : tok::text_dim;
    const float y = bb.Min.y + (h - font->FontSize) * 0.5f;
    float       x = bb.Min.x + px(10);
    const char* chevron = open ? ICON_LC_CHEVRON_DOWN : ICON_LC_CHEVRON_RIGHT;
    draw_text(font, ImVec2(x, y), colour, chevron);
    x += measure(font, chevron).x + px(6);
    draw_text(font, ImVec2(x, y), colour, text);
    x += measure(font, text).x + px(6);
    if (count >= 0) {
        char number[16];
        std::snprintf(number, sizeof number, "%d", count);
        draw_chip(ImVec2(x, bb.Min.y + (h - px(size::chip_h)) * 0.5f), number, tok::chip_neutral);
    }
    ImGui::RenderNavCursor(bb, item);
    return open;
}

}  // namespace

// ---- buttons

namespace {
ImFont* button_font(Kind kind, Size size) {
    return pick(kind == Kind::Primary ? fonts().title : size == Size::Sm ? fonts().status : fonts().ui);
}
float button_pad(Size size) { return px(size == Size::Md ? 12.f : 9.f); }
}  // namespace

float ButtonWidth(const char* label, Kind kind, Size size) {
    return measure(button_font(kind, size), label, ImGui::FindRenderedTextEnd(label)).x + button_pad(size) * 2.f;
}

void SameLineIfFits(float width) {
    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->DC.CursorPosPrevLine.x + ImGui::GetStyle().ItemSpacing.x + width <= window->WorkRect.Max.x) ImGui::SameLine();
}

UserIntent ActionMenuItem(const ui::UserText& label, const ui::UserText& why_disabled) {
    if (!ImGui::MenuItem(kit_label(label.c_str()).imgui(), nullptr, false, why_disabled.is_null())) return UserIntent();
    return UserIntent(SolveOrigin::Menu, intent_frame());
}

UserIntent ActionButton(const ui::UserText& label, const ui::UserText& why_disabled) {
    if (!Button(label, Kind::Secondary, Size::Sm, nullptr, why_disabled)) return UserIntent();
    return UserIntent(SolveOrigin::LightPanel, intent_frame());
}

void ReserveScrollbar() {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->ScrollbarY) return;
    window->WorkRect.Max.x -= ImGui::GetStyle().ScrollbarSize;
    window->ContentRegionRect.Max.x -= ImGui::GetStyle().ScrollbarSize;
}

namespace {

// A button put after something with SameLine starts a new line where the edge of a panel would cut it off.
void start_line_if_cut_off(float width) {
    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (!window->DC.IsSameLine || window->DC.IsSetPos || (window->ChildFlags & ImGuiChildFlags_AutoResizeX) != 0) return;
    if ((window->Flags & (ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_HorizontalScrollbar)) != 0) return;
    if (window->DC.CursorPos.x + width > window->WorkRect.Max.x + 1.f) ImGui::NewLine();
}

}  // namespace

bool Button(const ui::UserText& label_text, Kind kind, Size size, const ui::UserText& tip_key_text, const ui::UserText& disabled_reason_text) {
    const char* tip_key = tip_key_text.c_str();
    const char* label = label_text.c_str();
    const char* disabled_reason = disabled_reason_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiID id = window->GetID(label);
    const char*   end = ImGui::FindRenderedTextEnd(label);
    ImFont*       font = button_font(kind, size);
    const ImVec2  text = measure(font, label, end);
    const float   h = px(size == Size::Md ? size::button_h : size::button_sm_h);
    const float   pad = button_pad(size);
    start_line_if_cut_off(text.x + pad * 2.f);
    const ImVec2  pos = window->DC.CursorPos;
    const ImRect  bb(pos, pos + ImVec2(text.x + pad * 2.f, h));
    ImGui::ItemSize(bb, (h - font->FontSize) * 0.5f);
    bool       hovered = false, held = false;
    const bool disabled = disabled_reason != nullptr;
    const bool pressed = press(bb, id, label, disabled, &hovered, &held);
    const Look look = button_look(kind, disabled || greyed(), hovered, held);
    rect(bb, look.fill, look.outline, px(size::r_button));
    const ImVec2 at(bb.Min.x + pad, bb.Min.y + (h - font->FontSize) * 0.5f);
    draw_text(font, at, look.text, label, end);
    if (kind == Kind::Tertiary && hovered) {
        const float y = std::round(at.y + font->FontSize);
        ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x, y), ImVec2(at.x + text.x, y), look.text);
    }
    ImGui::RenderNavCursor(bb, id);
    control_tooltip(tip_key, disabled_reason);
    return pressed;
}

bool IconButton(const ui::UserText& label_text, const ui::UserText& icon_text, const ui::UserText& tip_key_text, bool on) {
    const char* icon = icon_text.c_str();
    const char* tip_key = tip_key_text.c_str();
    const char* label = label_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const float  side = px(24);
    start_line_if_cut_off(side);
    const ImVec2 pos = window->DC.CursorPos;
    ImGui::ItemSize(ImVec2(side, side), (side - pick(fonts().ui)->FontSize) * 0.5f);
    return icon_button(window->GetID(label), pos, icon, on, tip_key, label, ImGui::FindRenderedTextEnd(label));
}

void DisabledReason(const ui::UserText& reason_text) {
    const char* reason = reason_text.c_str();
    if (reason == nullptr) return;
    ImGui::PushFont(pick(fonts().status));
    ImGui::PushStyleColor(ImGuiCol_Text, tok::chip_warn.fg);
    ImGui::TextUnformatted(ICON_LC_CIRCLE_ALERT);
    ImGui::SameLine(0.f, px(4));
    ImGui::PushTextWrapPos(0.f);
    ImGui::TextUnformatted(kit_text(reason).c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

// ---- toolbars

void BeginToolbar(const ui::UserText& id_text) {
    const char* id = id_text.c_str();
    const ImGuiID key = ImGui::GetID(id);
    ToolbarState& state = toolbar_state(key);
    g_tool_index = 0;
    g_strip_tools = 0;
    g_toolbar = &state;
    if (g_toolbar_more_pass && g_toolbar_more_id == key) return;
    g_toolbar_more_pass = false;

    ImGui::PushStyleColor(ImGuiCol_ChildBg, tok::bg_toolbar);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(12), (px(size::toolbar_h) - px(size::tool_h)) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.f);
    ImGui::BeginChild(id, ImVec2(0.f, px(size::toolbar_h)), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    const float avail = ImGui::GetContentRegionAvail().x;
    float       total = 0.f;
    for (int i = 0; i < state.count; ++i) total += state.width[i] + (i > 0 ? tool_gap() : 0.f);
    std::fill_n(state.overflow, kMaxTools, false);
    state.overflow_count = 0;
    if (state.count > 0 && total > avail) {
        // The last unpinned tools move to More until the rest fit; pinned groups keep their place on the strip.
        const float budget = avail - more_width() - tool_gap();
        for (int i = state.count - 1; i >= 0 && total > budget; --i) {
            if (state.pinned[i]) continue;
            state.overflow[i] = true;
            ++state.overflow_count;
            total -= state.width[i] + (i > 0 ? tool_gap() : 0.f);
        }
    }
}

void EndToolbar() {
    ToolbarState* state = g_toolbar;
    g_toolbar = nullptr;
    if (state == nullptr) return;
    if (g_toolbar_more_pass && g_toolbar_more_id == state->id) return;
    state->count = std::min(g_tool_index, kMaxTools);
    if (state->overflow_count > 0) {
        if (g_strip_tools > 0) ImGui::SameLine(0.f, tool_gap());
        const ToolText more{"More", nullptr, nullptr, nullptr, true};
        if (draw_tool(ImGui::GetID("##toolbar_more"), more, Tool::Plain, false, nullptr, nullptr))
            ImGui::OpenPopupEx(more_popup_id(state->id));
    }
    ImGui::EndChild();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y - 1.f),
                                        ImVec2(ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y - 1.f), tok::border);
}

bool BeginToolbarMore(const ui::UserText& id_text) {
    const char* id = id_text.c_str();
    const ImGuiID key = ImGui::GetID(id);
    if (!ImGui::BeginPopupEx(more_popup_id(key), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar |
                                                     ImGuiWindowFlags_NoSavedSettings))
        return false;
    g_toolbar_more_pass = true;
    g_toolbar_more_id = key;
    return true;
}

void EndToolbarMore() {
    g_toolbar_more_pass = false;
    g_toolbar_more_id = 0;
    ImGui::EndPopup();
}

bool ToolButton(const ui::UserText& label_text, const ui::UserText& icon_text, const ui::UserText& tip_key_text, Tool kind, const ui::UserText& disabled_reason_text) {
    const char* icon = icon_text.c_str();
    const char* tip_key = tip_key_text.c_str();
    const char* label = label_text.c_str();
    const char* disabled_reason = disabled_reason_text.c_str();
    if (ImGui::GetCurrentWindow()->SkipItems) return false;
    int            index = -1;
    const ToolPass pass = next_tool(&index);
    const ToolText text{label, ImGui::FindRenderedTextEnd(label), icon, nullptr, false};
    record_tool_width(index, tool_width(text));
    if (pass == ToolPass::Skip) return false;
    if (pass == ToolPass::Menu) {
        const bool pressed = ImGui::MenuItemEx(kit_label(label).imgui(), icon, nullptr, kind == Tool::On, disabled_reason == nullptr);
        control_tooltip(tip_key, disabled_reason);
        return pressed;
    }
    strip_same_line(tool_gap());
    return draw_tool(ImGui::GetID(label), text, kind, false, tip_key, disabled_reason);
}

bool BeginToolMenu(const ui::UserText& label_text, const ui::UserText& icon_text, const ui::UserText& summary_chip_text) {
    const char* icon = icon_text.c_str();
    const char* label = label_text.c_str();
    const char* summary_chip = summary_chip_text.c_str();
    if (ImGui::GetCurrentWindow()->SkipItems || g_tool_menu_depth >= 4) return false;
    int            index = -1;
    const ToolPass pass = next_tool(&index);
    const ToolText text{label, ImGui::FindRenderedTextEnd(label), icon, summary_chip, true};
    record_tool_width(index, tool_width(text));
    if (pass == ToolPass::Skip) return false;
    if (pass == ToolPass::Menu) {
        if (!ImGui::BeginMenuEx(kit_label(label).imgui(), icon)) return false;
        g_tool_menu_is_menu[g_tool_menu_depth++] = true;
        return true;
    }
    strip_same_line(tool_gap());
    const ImGuiID id = ImGui::GetID(label);
    const ImGuiID popup = ImHashStr("##tool_menu", 0, id);
    const bool    open = ImGui::IsPopupOpen(popup, ImGuiPopupFlags_None);
    if (draw_tool(id, text, Tool::Plain, open, nullptr, nullptr)) ImGui::OpenPopupEx(popup);
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + px(4)));
    if (!ImGui::BeginPopupEx(popup, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar |
                                        ImGuiWindowFlags_NoSavedSettings))
        return false;
    g_tool_menu_is_menu[g_tool_menu_depth++] = false;
    return true;
}

void EndToolMenu() {
    if (g_tool_menu_depth == 0) return;
    if (g_tool_menu_is_menu[--g_tool_menu_depth]) {
        ImGui::EndMenu();
    } else {
        ImGui::EndPopup();
    }
}

void ToolDivider() {
    if (ImGui::GetCurrentWindow()->SkipItems) return;
    int            index = -1;
    const ToolPass pass = next_tool(&index);
    record_tool_width(index, px(9));
    if (pass == ToolPass::Skip) return;
    if (pass == ToolPass::Menu) {
        ImGui::Separator();
        return;
    }
    strip_same_line(tool_gap());
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    const ImVec2 pos = window->DC.CursorPos;
    const float  h = px(size::tool_h);
    ImGui::ItemSize(ImVec2(px(9), h));
    const float x = std::round(pos.x + px(4));
    window->DrawList->AddLine(ImVec2(x, pos.y + (h - px(20)) * 0.5f), ImVec2(x, pos.y + (h + px(20)) * 0.5f), tok::border_field);
}

bool BeginToolGroup(const ui::UserText& id_text, bool pinned) {
    const char* id = id_text.c_str();
    if (ImGui::GetCurrentWindow()->SkipItems) return false;
    int            index = -1;
    const ToolPass pass = next_tool(&index);
    if (g_toolbar != nullptr && index >= 0 && index < kMaxTools) g_toolbar->pinned[index] = pinned;
    if (pass == ToolPass::Skip) return false;
    // Only the strip measures the group; skipped and More passes keep its last strip width.
    g_tool_group_index = pass == ToolPass::Strip ? index : -1;
    if (pass == ToolPass::Strip) strip_same_line(tool_gap());
    ImGui::PushID(id);
    ImGui::BeginGroup();
    return true;
}

void EndToolGroup() {
    ImGui::EndGroup();
    ImGui::PopID();
    record_tool_width(g_tool_group_index, ImGui::GetItemRectSize().x);
    g_tool_group_index = -1;
}

void ToolSpring() {
    if (ImGui::GetCurrentWindow()->SkipItems) return;
    int            index = -1;
    const ToolPass pass = next_tool(&index);
    record_tool_width(index, 0.f);
    if (pass != ToolPass::Strip || g_toolbar == nullptr) return;
    float     rest = 0.f;
    for (int i = index + 1; i < std::min(g_toolbar->count, kMaxTools); ++i)
        if (!g_toolbar->overflow[i]) rest += g_toolbar->width[i] + tool_gap();
    if (g_toolbar->overflow_count > 0) rest += more_width() + tool_gap();
    strip_same_line(0.f);
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    const float  right = window->WorkRect.Max.x;
    const float  x = std::max(window->DC.CursorPos.x, right - rest + tool_gap());
    ImGui::ItemSize(ImVec2(x - window->DC.CursorPos.x - tool_gap(), px(size::tool_h)));
}

// ---- count pills (Badge, and a segment's badge)

namespace {

struct CountPill {
    char    number[16];
    ImFont* font;
    ImVec2  text;
    ImVec2  extent;
};

CountPill count_pill(int count, float h) {
    CountPill pill{};
    std::snprintf(pill.number, sizeof pill.number, "%d", count);
    pill.font = pick(fonts().caption);
    pill.text = measure(pill.font, pill.number);
    pill.extent = ImVec2(std::max(h, pill.text.x + px(10)), h);
    return pill;
}

void draw_count_pill(const CountPill& pill, ImVec2 pos, Tone tone) {
    rect(ImRect(pos, pos + pill.extent), solid(tone), 0, pill.extent.y * 0.5f);
    draw_text(pill.font, pos + (pill.extent - pill.text) * 0.5f, tok::bg_base, pill.number);
}

}  // namespace

// ---- segmented control

bool BeginSegmented(const ui::UserText& id_text, Size size) {
    const char* id = id_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    g_seg = {};
    g_seg.id = window->GetID(id);
    g_seg.start = window->DC.CursorPos;
    g_seg.height = size == Size::Md ? px(size::button_h) : px(size::field_h);
    g_seg.segment_h = g_seg.height - px(4);
    g_seg.x = g_seg.start.x + px(2);
    g_seg.first = true;
    g_seg.active = true;
    const float last_width = window->StateStorage.GetFloat(g_seg.id, 0.f);
    if (last_width > 0.f)
        rect(ImRect(g_seg.start, g_seg.start + ImVec2(last_width, g_seg.height)), tok::bg_field, tok::border_field, px(7));
    ImGui::PushID(id);
    return true;
}

bool SegmentButton(const ui::UserText& label_text, bool selected, const ui::UserText& disabled_reason_text, int badge) {
    const char* label = label_text.c_str();
    const char* disabled_reason = disabled_reason_text.c_str();
    if (!g_seg.active) {
        static bool told = false;
        if (!std::exchange(told, true)) std::fprintf(stderr, "SegmentButton \"%s\" outside BeginSegmented and EndSegmented: it is not drawn\n", label);
        IM_ASSERT(g_seg.active && "SegmentButton outside BeginSegmented and EndSegmented is not drawn");
        return false;
    }
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    ImFont*      font = pick(fonts().status);
    const char*  end = ImGui::FindRenderedTextEnd(label);
    const float  text_w = measure(font, label, end).x;
    CountPill    pill{};
    if (badge > 0) pill = count_pill(badge, px(16));
    const float w = text_w + (badge > 0 ? pill.extent.x + px(6) : 0.f) + px(20);
    if (!g_seg.first) g_seg.x += px(2);
    g_seg.first = false;
    const ImVec2  pos(g_seg.x, g_seg.start.y + px(2));
    const ImRect  bb(pos, pos + ImVec2(w, g_seg.segment_h));
    g_seg.x += w;
    const ImGuiID id = window->GetID(label);
    bool          hovered = false, held = false;
    const bool    disabled = disabled_reason != nullptr;
    const bool    pressed = press(bb, id, label, disabled, &hovered, &held);
    const ImU32   fill = selected ? tok::bg_active : held ? tok::bg_active : hovered ? tok::bg_hover : 0u;
    rect(bb, fill, 0, px(5));
    const ImU32 colour = disabled ? tok::text_disabled : selected || hovered ? tok::text : tok::text_2;
    draw_text(font, ImVec2(bb.Min.x + px(10), bb.Min.y + (g_seg.segment_h - font->FontSize) * 0.5f), colour, label, end);
    if (badge > 0) {
        draw_count_pill(pill, ImVec2(bb.Min.x + px(16) + text_w, bb.Min.y + (g_seg.segment_h - pill.extent.y) * 0.5f), Tone::Error);
    }
    ImGui::RenderNavCursor(bb, id);
    control_tooltip(nullptr, disabled_reason);
    return pressed;
}

float SegmentWidth(const ui::UserText& label) {
    return measure(pick(fonts().status), label.c_str(), ImGui::FindRenderedTextEnd(label.c_str())).x + px(20) + px(2);
}

void EndSegmented() {
    if (!g_seg.active) return;
    ImGui::PopID();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    const float  width = g_seg.x + px(2) - g_seg.start.x;
    window->StateStorage.SetFloat(g_seg.id, width);
    window->DC.CursorPos = g_seg.start;
    ImGui::ItemSize(ImVec2(width, g_seg.height), (g_seg.height - pick(fonts().status)->FontSize) * 0.5f);
    g_seg.active = false;
}

bool Toggle(const ui::UserText& id_text, bool* value, const ui::UserText& disabled_reason_text) {
    const char* id = id_text.c_str();
    const char* disabled_reason = disabled_reason_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiID item = window->GetID(id);
    const char*   end = ImGui::FindRenderedTextEnd(id);
    const float   frame_h = ImGui::GetFrameHeight();
    const ImVec2  track(px(30), px(18));
    ImFont*       font = ImGui::GetFont();
    const float   label_w = end != id ? measure(font, id, end).x + px(8) : 0.f;
    const ImVec2  pos = window->DC.CursorPos;
    const ImRect  bb(pos, pos + ImVec2(track.x + label_w, frame_h));
    ImGui::ItemSize(bb, ImGui::GetStyle().FramePadding.y);
    bool       hovered = false, held = false;
    const bool disabled = disabled_reason != nullptr;
    const bool pressed = press(bb, item, toggle_label(id, end), disabled, &hovered, &held);
    if (pressed) *value = !*value;
    const bool   on = *value;
    const ImVec2 t0(pos.x, pos.y + (frame_h - track.y) * 0.5f);
    ImU32        fill = on ? accent() : tok::toggle_off;
    if (disabled) fill = tok::bg_raised;
    else if (hovered && !on) fill = tok::border_open;
    rect(ImRect(t0, t0 + track), fill, 0, track.y * 0.5f);
    const float knob_r = px(6);
    const float knob_x = on ? t0.x + track.x - px(3) - knob_r : t0.x + px(3) + knob_r;
    window->DrawList->AddCircleFilled(ImVec2(knob_x, t0.y + track.y * 0.5f), knob_r,
                                      disabled ? tok::text_disabled : on ? tok::on_accent : tok::knob_off);
    if (label_w > 0.f)
        draw_text(font, ImVec2(t0.x + track.x + px(8), pos.y + ImGui::GetStyle().FramePadding.y),
                  disabled ? tok::text_disabled : tok::text, id, end);
    ImGui::RenderNavCursor(bb, item);
    control_tooltip(nullptr, disabled_reason);
    if (pressed) ImGui::MarkItemEdited(item);
    return pressed;
}

bool RadioButton(const ui::UserText& label_text, bool active) {
    const char* label = label_text.c_str();
    ImGui::PushStyleColor(ImGuiCol_FrameBg, tok::box_off);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, tok::box_hover);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, tok::box_hover);
    ImGui::PushStyleColor(ImGuiCol_CheckMark, accent());
    const bool pressed = ImGui::RadioButton(kit_label(label).imgui(), active);
    ImGui::PopStyleColor(4);
    return pressed;
}

bool RadioButton(const ui::UserText& label_text, int* value, int button_value) {
    const bool pressed = RadioButton(label_text, *value == button_value);
    if (pressed) *value = button_value;
    return pressed;
}

// ---- menus

bool MenuItem(const ui::UserText& label_text, const ui::UserText& shortcut_text, bool selected, const EnabledIf& enabled, Tone tone, const ui::UserText& trailing_hint_text) {
    const char* label = label_text.c_str();
    const char* shortcut = shortcut_text.c_str();
    const char* trailing_hint = trailing_hint_text.c_str();
    char        right[96];
    const char* right_text = shortcut;
    if (trailing_hint != nullptr) {
        if (shortcut != nullptr) {
            std::snprintf(right, sizeof right, "%s  %s", trailing_hint, shortcut);
            right_text = right;
        } else {
            right_text = trailing_hint;
        }
    }
    const bool toned = tone != Tone::Neutral && enabled.on;
    if (toned) ImGui::PushStyleColor(ImGuiCol_Text, chip_pair(tone).fg);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, tok::bg_selected);
    const KitText shown_right = kit_text(right_text);
    if (!enabled.on) detail::begin_greyed(enabled);
    const bool    pressed = ImGui::MenuItem(kit_label(label).imgui(), right_text != nullptr ? shown_right.c_str() : nullptr,
                                            selected);
    if (!enabled.on) EndDisabled();
    ImGui::PopStyleColor(toned ? 2 : 1);
    return pressed;
}

// ---- cards

bool BeginCard(const ui::UserText& card_id_text, const ui::UserText& title_text, const CardOpts& opts) {
    const char* card_id = card_id_text.c_str();
    const char* title = title_text.c_str();
    const ImGuiID key = ImHashStr(card_id);
    bool          open = !opts.collapsible || g_force_open || stored_open(key, opts.default_open);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, tok::bg_card);
    ImGui::PushStyleColor(ImGuiCol_Border, open ? tok::border_open : tok::border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(size::r_card));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(10), 0.f));
    ImGui::BeginChild(card_id, ImVec2(0.f, 0.f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);

    ImGuiWindow* window = ImGui::GetCurrentWindow();
    CardFrame&   frame = g_cards[std::min(g_card_depth, kMaxCardDepth - 1)];
    g_card_depth = std::min(g_card_depth + 1, kMaxCardDepth);
    frame.key = key;
    frame.menu_popup = ImHashStr("##card_menu", 0, key);
    frame.open = open;
    if (window->SkipItems) return open;

    const float   h = px(size::card_header_h);
    const ImVec2  start = window->DC.CursorPos;
    const ImRect  header(ImVec2(window->Pos.x, start.y), ImVec2(window->Pos.x + window->Size.x, start.y + h));
    const ImGuiID header_id = window->GetID("##card_header");
    ImGui::ItemSize(ImVec2(header.GetWidth() - px(20), h));
    ImGui::SetNextItemAllowOverlap();
    bool hovered = false, held = false;
    if (press(header, header_id, title, !opts.collapsible || g_force_open, &hovered, &held)) {
        open = !open;
        frame.open = open;
        store_open(key, open);
    }
    if (hovered) {
        window->DrawList->AddRectFilled(header.Min + ImVec2(1.f, 1.f), header.Max - ImVec2(1.f, open ? 0.f : 1.f), tok::bg_hover,
                                        px(size::r_card), open ? ImDrawFlags_RoundCornersTop : ImDrawFlags_RoundCornersAll);
    }

    ImFont*     ui = pick(fonts().ui);
    ImFont*     title_font = pick(fonts().title);
    const float mid = header.Min.y + h * 0.5f;
    float       x = header.Min.x + px(10);
    if (opts.step > 0) {
        char number[8];
        std::snprintf(number, sizeof number, "%d", opts.step);
        const float r = px(9);
        window->DrawList->AddCircleFilled(ImVec2(x + r, mid), r, chip_pair(opts.status).bg);
        const ImVec2 n = measure(pick(fonts().caption), number);
        draw_text(pick(fonts().caption), ImVec2(x + r - n.x * 0.5f, mid - n.y * 0.5f), chip_pair(opts.status).fg, number);
        x += r * 2.f + px(8);
    }
    if (opts.collapsible) {
        const char* chevron = open ? ICON_LC_CHEVRON_DOWN : ICON_LC_CHEVRON_RIGHT;
        draw_text(ui, ImVec2(x, mid - ui->FontSize * 0.5f), tok::text_dim, chevron);
        x += measure(ui, chevron).x + px(8);
    }
    if (!opts.icon.is_null()) {
        draw_text(ui, ImVec2(x, mid - ui->FontSize * 0.5f), tok::text_dim, opts.icon.c_str());
        x += measure(ui, opts.icon.c_str()).x + px(6);
    }
    draw_text(title_font, ImVec2(x, mid - title_font->FontSize * 0.5f), tok::text, title);
    x += measure(title_font, title).x + px(8);

    float right = header.Max.x - px(8);
    if (opts.more_menu) {
        right -= px(24);
        if (icon_button(window->GetID("##card_more"), ImVec2(right, mid - px(12)), ICON_LC_ELLIPSIS,
                        ImGui::IsPopupOpen(frame.menu_popup, ImGuiPopupFlags_None), "kit.card_more", nullptr, nullptr))
            ImGui::OpenPopupEx(frame.menu_popup);
        right -= px(2);
    }
    if (!opts.help_key.is_null()) {
        right -= px(24);
        if (icon_button(window->GetID("##card_help"), ImVec2(right, mid - px(12)), ICON_LC_CIRCLE_HELP, false, "kit.card_help",
                        nullptr, nullptr)) {
            g_help_anchor = opts.help_key.str();
            g_help_frame = ImGui::GetFrameCount();
        }
        right -= px(2);
    }
    const auto right_chip = [&](const char* text, Tone tone) {
        const float w = chip_extent(text).x;
        if (right - w - px(6) < x) return;   // no room: the title keeps its space, the chip waits
        right -= w + px(6);
        draw_chip(ImVec2(right + px(6), mid - px(size::chip_h) * 0.5f), text, chip_pair(tone));
    };
    if (!opts.status_text.is_null()) right_chip(opts.status_text.c_str(), opts.status);
    if (!opts.summary.is_null() && !open) right_chip(opts.summary.c_str(), opts.summary_tone);
    ImGui::RenderNavCursor(header, header_id);

    window->DC.CursorPos = ImVec2(start.x, header.Max.y + ImGui::GetStyle().ItemSpacing.y * (open ? 0.34f : 0.f));
    return open;
}

bool BeginCardMenu() {
    if (g_card_depth == 0) return false;
    return ImGui::BeginPopupEx(g_cards[g_card_depth - 1].menu_popup,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
}

void EndCardMenu() { ImGui::EndPopup(); }

bool CollapsingHeader(const ui::UserText& label_text, ImGuiTreeNodeFlags flags) {
    const char* label = label_text.c_str();
    ImGui::PushStyleColor(ImGuiCol_Header, tok::bg_card);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, tok::bg_hover);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, tok::bg_active);
    const bool open = ImGui::CollapsingHeader(kit_label(label).imgui(), flags);
    ImGui::PopStyleColor(3);
    return open;
}

void EndCard() {
    if (g_card_depth == 0) return;
    const CardFrame& frame = g_cards[--g_card_depth];
    if (frame.open && !ImGui::GetCurrentWindow()->SkipItems) ImGui::Dummy(ImVec2(0.f, px(4)));
    ImGui::EndChild();
}

const char* help_requested() { return g_help_frame == ImGui::GetFrameCount() ? g_help_anchor.c_str() : nullptr; }

void GroupLabel(const ui::UserText& text_text) {
    const char* text = text_text.c_str();
    char        upper[96];
    std::size_t n = 0;
    for (; text[n] != '\0' && n + 1 < sizeof upper; ++n)
        upper[n] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[n])));
    upper[n] = '\0';
    ImGui::Dummy(ImVec2(0.f, px(2)));
    ImGui::PushFont(pick(fonts().caption));
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_faint);
    ImGui::TextUnformatted(kit_text(upper).c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

void SubHeading(const ui::UserText& text_text) {
    const char* text = text_text.c_str();
    ImGui::PushFont(pick(fonts().status));
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    ImGui::SeparatorText(kit_text(text).c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

void BeginBanner(Tone tone, const ui::UserText& text_text) {
    const char* text = text_text.c_str();
    const tok::TonePair& pair = banner_pair(tone);
    const ImGuiID        key = ImGui::GetID(text);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, pair.bg);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(6));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(10), px(8)));
    ImGui::BeginChild(key, ImVec2(0.f, 0.f), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
    g_banners[std::min(g_banner_depth, 3)].key = key;
    g_banner_depth = std::min(g_banner_depth + 1, 4);

    const float buttons_w = ImGui::GetStateStorage()->GetFloat(key, 0.f);
    const float avail = ImGui::GetContentRegionAvail().x;
    ImGui::PushFont(pick(fonts().status));
    ImGui::PushStyleColor(ImGuiCol_Text, pair.fg);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(banner_icon(tone));
    ImGui::SameLine(0.f, px(6));
    const float text_x = ImGui::GetCursorPosX();
    const float row_room = avail - (text_x - ImGui::GetCursorStartPos().x);
    const float beside_buttons = row_room - buttons_w - px(8);
    const bool  buttons_below = buttons_w > 0.f && beside_buttons < px(100);   // a narrow panel, or a large scale
    ImGui::PushTextWrapPos(text_x + (buttons_below ? row_room : std::max(beside_buttons, px(60))));
    ImGui::TextUnformatted(kit_text(text).c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (!buttons_below) {
        ImGui::SameLine(0.f, 0.f);
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetCursorStartPos().x + avail - buttons_w));
        ImGui::SetCursorPosY(ImGui::GetCursorStartPos().y);
    }
    ImGui::BeginGroup();
}

void EndBanner() {
    if (g_banner_depth == 0) return;
    const ImGuiID key = g_banners[--g_banner_depth].key;
    ImGui::EndGroup();
    ImGui::GetStateStorage()->SetFloat(key, ImGui::GetItemRectSize().x);
    ImGui::EndChild();
}

bool AdvancedFooter(const ui::UserText& id_text, int hidden_count) {
    const char* id = id_text.c_str();
    return footer(id, "Advanced", hidden_count, g_show_advanced_everywhere || g_force_open);
}

bool RawFooter(const ui::UserText& id) { return footer(id.c_str(), "Raw data", -1, g_force_open); }

void set_show_advanced_everywhere(bool on) { g_show_advanced_everywhere = on; }

// ---- field tables

bool BeginFields(const ui::UserText& id_text, float label_w) {
    const char* id = id_text.c_str();
    const float avail = ImGui::GetContentRegionAvail().x;
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(px(5), px(3)));
    const bool shown = ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings);
    ImGui::PopStyleVar();
    if (shown) {
        // In a panel too narrow for the scale the value keeps at least half the row.
        ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, std::min(label_w > 0.f ? label_w : px(size::label_col), avail * 0.5f));
        ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
    }
    return shown;
}

void EndFields() {
    ImGui::EndTable();
}

void FieldLabel(const ui::UserText& label_text, const ui::UserText& tip_key_text) {
    const char* tip_key = tip_key_text.c_str();
    const char* label = label_text.c_str();
#ifdef IMGUI_ENABLE_TEST_ENGINE
    const char*       visible_end = ImGui::FindRenderedTextEnd(label);
    const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(visible_end - label), sizeof g_field_label - 1);
    std::memcpy(g_field_label, label, n);
    g_field_label[n] = '\0';
#endif
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::PushFont(pick(fonts().status));
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    const KitLabel         shown_label = kit_label(label);
    const std::string_view drawn       = shown_label.shown();
    ImGui::TextUnformatted(drawn.data(), drawn.data() + drawn.size());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (tip_key != nullptr) item_tooltip(tip_key);
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
}

void ReadOnlyValue(const ui::UserText& text_text, const ui::UserText& link_label_text, bool* link_pressed) {
    const char* text = text_text.c_str();
    const char* link_label = link_label_text.c_str();
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    ImGui::TextUnformatted(kit_text(text).c_str());
    ImGui::PopStyleColor();
    if (link_label == nullptr) return;
    ImGui::SameLine(0.f, px(4));
    const bool pressed = Button(link_label_text, Kind::Tertiary, Size::Sm);
    if (link_pressed != nullptr) *link_pressed = pressed;
}

// ---- small pieces

void Chip(const ui::UserText& text_text, Tone tone) {
    const char* text = text_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return;
    const ImVec2 extent = chip_extent(text);
    const ImVec2 pos = window->DC.CursorPos;
    ImGui::ItemSize(extent, (extent.y - pick(fonts().status)->FontSize) * 0.5f);
    if (!ImGui::ItemAdd(ImRect(pos, pos + extent), 0)) return;
    if (g_mutant == probe::Mutant::ChipAllocates) {
        static volatile std::size_t sink = 0;
        const std::string           copy(64, text[0] != '\0' ? text[0] : 'x');
        sink = copy.size();
    }
    draw_chip(pos, text, chip_pair(tone));
}

void detail::chip_formatted(Tone tone, const char* fmt, ...) {
    char    text[128];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    Chip(ui::shown_text(text), tone);
}

bool ChipLink(const ui::UserText& id_text, const ui::UserText& text_text) {
    const char* id = id_text.c_str();
    const char* text = text_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImVec2  extent = chip_extent(text);
    const ImVec2  pos = window->DC.CursorPos;
    const ImRect  bb(pos, pos + extent);
    const ImGuiID item = window->GetID(id);
    ImGui::ItemSize(extent, (extent.y - pick(fonts().status)->FontSize) * 0.5f);
    bool       hovered = false, held = false;
    const bool pressed = press(bb, item, text, false, &hovered, &held);
    draw_chip(pos, text, tok::chip_neutral, held ? tok::bg_active : hovered ? tok::border_strong : 0u);
    ImGui::RenderNavCursor(bb, item);
    return pressed;
}

void StatusDot(Tone tone) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return;
    const float  line = ImGui::GetTextLineHeight();
    const float  d = px(8);
    const ImVec2 pos = window->DC.CursorPos;
    ImGui::ItemSize(ImVec2(d, line));
    window->DrawList->AddCircleFilled(ImVec2(pos.x + d * 0.5f, pos.y + window->DC.CurrLineTextBaseOffset + line * 0.5f), d * 0.5f,
                                      solid(tone));
}

void Badge(int count, Tone tone) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return;
    const CountPill pill = count_pill(count, px(18));
    const ImVec2    pos = window->DC.CursorPos;
    ImGui::ItemSize(pill.extent, (pill.extent.y - pill.font->FontSize) * 0.5f);
    draw_count_pill(pill, pos, tone);
}

void EmptyState(const ui::UserText& icon_text, const ui::UserText& title_text, const ui::UserText& hint_text) {
    const char* icon = icon_text.c_str();
    const char* title = title_text.c_str();
    const char* hint = hint_text.c_str();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float  wrap = std::max(avail.x - ImGui::GetStyle().WindowPadding.x * 2.f, px(80));
    ImFont*      ui = pick(fonts().ui);
    ImFont*      title_font = pick(fonts().title);
    const float  line = ImGui::GetTextLineHeightWithSpacing();
    const ImVec2 title_size = title != nullptr ? title_font->CalcTextSizeA(title_font->FontSize, FLT_MAX, wrap, kit_text(title).c_str()) : ImVec2();
    const ImVec2 hint_size = hint != nullptr ? ImGui::CalcTextSize(kit_text(hint).c_str(), nullptr, false, wrap) : ImVec2();
    const float  total = (icon != nullptr ? line : 0.f) + (title != nullptr ? title_size.y + px(4) : 0.f) + hint_size.y;
    const ImVec2 start = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(start.x, start.y + std::max((avail.y - total) * 0.4f, 0.f)));

    const auto centred = [&](ImFont* font, const char* text, ImVec2 size, ImU32 colour) {
        ImGui::PushFont(font);
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::SetCursorPosX(start.x + std::max((avail.x - size.x) * 0.5f, 0.f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
        ImGui::TextUnformatted(kit_text(text).c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    };
    if (icon != nullptr) centred(ui, icon, ImGui::CalcTextSize(kit_text(icon).c_str()), tok::text_disabled);
    if (title != nullptr) centred(title_font, title, title_size, tok::text);
    if (hint != nullptr) centred(ui, hint, hint_size, tok::text_dim);
}

bool ListRow(const ui::UserText& id_text, const ui::UserText& label_text, const ListRowOpts& opts) {
    const char* id = id_text.c_str();
    const char* label = label_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiID item = window->GetID(id);
    const float   h = px(size::row_h);
    const ImVec2  pos = window->DC.CursorPos;
    const ImRect  bb(pos, ImVec2(pos.x + ImGui::GetContentRegionAvail().x, pos.y + h));
    ImGui::ItemSize(bb, (h - pick(fonts().status)->FontSize) * 0.5f);
    bool       hovered = false, held = false;
    const bool pressed = press(bb, item, label, false, &hovered, &held);
    rect(bb, opts.selected ? tok::bg_selected : hovered ? tok::bg_hover : 0u, 0, px(5));
    ImFont*     font = pick(fonts().status);
    const float y = bb.Min.y + (h - font->FontSize) * 0.5f;
    float       x = bb.Min.x + px(8) + px(18) * static_cast<float>(std::max(opts.indent, 0));
    const ImU32 colour = opts.selected ? tok::text : tok::text_2;
    if (opts.dot) {
        window->DrawList->AddCircleFilled(ImVec2(x + px(4), bb.Min.y + h * 0.5f), px(4), solid(opts.dot_tone));
        x += px(8) + px(8);
    }
    if (!opts.icon.is_null()) {
        draw_text(font, ImVec2(x, y), tok::text_dim, opts.icon.c_str());
        x += measure(font, opts.icon.c_str()).x + px(8);
    }
    float right = bb.Max.x - px(8);
    if (!opts.trailing.is_null()) {
        right -= measure(font, opts.trailing.c_str()).x;
        draw_text(font, ImVec2(right, y), tok::text_faint, opts.trailing.c_str());
        right -= px(8);
    }
    const char* end = ImGui::FindRenderedTextEnd(label);
    ImGui::PushFont(font);
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    with_kit_text(label, end, [&](const char* from, const char* to) {
        ImGui::RenderTextEllipsis(window->DrawList, ImVec2(x, y), ImVec2(right, bb.Max.y), right, right, from, to, nullptr);
    });
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::RenderNavCursor(bb, item);
    return pressed;
}

bool TileButton(const ui::UserText& label_text, ImTextureID thumb, const ui::UserText& name_text, bool selected) {
    const char* label = label_text.c_str();
    const char* name = name_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiID item = window->GetID(label);
    ImFont*       font = pick(fonts().status);
    const float   side = px(96);
    const ImVec2  pos = window->DC.CursorPos;
    const ImRect  bb(pos, pos + ImVec2(side, side + font->FontSize + px(8)));
    ImGui::ItemSize(bb);
    bool hovered = false, held = false;
    press(bb, item, label, false, &hovered, &held);
    const ImRect picture(pos, pos + ImVec2(side, side));
    rect(picture, tok::bg_raised, 0, px(6));
    if (thumb != ImTextureID{}) {
        window->DrawList->AddImageRounded(thumb, picture.Min + ImVec2(1.f, 1.f), picture.Max - ImVec2(1.f, 1.f), ImVec2(0, 0),
                                          ImVec2(1, 1), IM_COL32_WHITE, px(6));
    }
    if (selected) {
        window->DrawList->AddRect(picture.Min, picture.Max, tok::accent, px(6), 0, px(2));
    } else if (hovered) {
        window->DrawList->AddRect(picture.Min, picture.Max, tok::border_open, px(6));
    }
    const float  name_y = picture.Max.y + px(4);
    const ImVec2 name_size = measure(font, name);
    window->DrawList->PushClipRect(ImVec2(bb.Min.x, name_y), ImVec2(bb.Max.x, bb.Max.y), true);
    draw_text(font, ImVec2(bb.Min.x + std::max((side - name_size.x) * 0.5f, 0.f), name_y), selected ? tok::text : tok::text_2,
              name);
    window->DrawList->PopClipRect();
    ImGui::RenderNavCursor(bb, item);
    if (hovered && name_size.x > side) ImGui::SetItemTooltip("%s", kit_text(name).c_str());
    return hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
}

void PageHeading(const ui::UserText& text_text) {
    const char* text = text_text.c_str();
    ImGui::PushFont(pick(fonts().display));
    ImGui::TextUnformatted(kit_text(text).c_str());
    ImGui::PopFont();
}

bool NavItem(const ui::UserText& label_text, bool selected, const ui::UserText& trailing_chip_text, Tone dot) {
    const char* label = label_text.c_str();
    const char* trailing_chip = trailing_chip_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiID item = window->GetID(label);
    const float   h = px(30);
    const ImVec2  pos = window->DC.CursorPos;
    const ImRect  bb(pos, ImVec2(pos.x + ImGui::GetContentRegionAvail().x, pos.y + h));
    ImGui::ItemSize(bb);
    bool       hovered = false, held = false;
    const bool pressed = press(bb, item, label, false, &hovered, &held);
    rect(bb, selected ? tok::bg_active : hovered ? tok::bg_hover : 0u, 0, px(6));
    ImFont*     font = pick(fonts().ui);
    const float y = bb.Min.y + (h - font->FontSize) * 0.5f;
    float       x = bb.Min.x + px(10);
    if (dot != Tone::Neutral) {
        window->DrawList->AddCircleFilled(ImVec2(x + px(4), bb.Min.y + h * 0.5f), px(4), solid(dot));
        x += px(16);
    }
    draw_text(font, ImVec2(x, y), selected || hovered ? tok::text : tok::text_2, label, ImGui::FindRenderedTextEnd(label));
    if (trailing_chip != nullptr) {
        const float w = chip_extent(trailing_chip).x;
        draw_chip(ImVec2(bb.Max.x - px(8) - w, bb.Min.y + (h - px(size::chip_h)) * 0.5f), trailing_chip, tok::chip_neutral);
    }
    ImGui::RenderNavCursor(bb, item);
    return pressed;
}

bool SearchField(const ui::UserText& id_text, char* buf, std::size_t cap, const ui::UserText& hint_text, const ui::UserText& kbd_text) {
    const char* id = id_text.c_str();
    const char* hint = hint_text.c_str();
    const char* kbd = kbd_text.c_str();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const float  w = ImGui::CalcItemWidth();
    const float  h = ImGui::GetFrameHeight();
    const ImVec2 pos = window->DC.CursorPos;
    const ImRect bb(pos, pos + ImVec2(w, h));
    ImFont*      ui = pick(fonts().ui);
    const float  icon_w = measure(ui, ICON_LC_SEARCH).x;
    const bool   hovered = ImGui::IsMouseHoveringRect(bb.Min, bb.Max) && ImGui::IsWindowHovered();
    rect(bb, tok::bg_field, hovered ? tok::border_strong : tok::border_field, px(7));
    draw_text(ui, ImVec2(pos.x + px(8), pos.y + (h - ui->FontSize) * 0.5f), tok::text_faint, ICON_LC_SEARCH);

    ImFont*     kbd_font = pick(fonts().caption);
    const float kbd_w = kbd != nullptr ? measure(kbd_font, kbd).x + px(12) + px(6) : 0.f;
    const float inset = px(8) + icon_w + px(6);
    window->DC.CursorPos = ImVec2(pos.x + inset, pos.y);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, 0u);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.f, ImGui::GetStyle().FramePadding.y));
    ImGui::SetNextItemWidth(std::max(w - inset - kbd_w - px(8), px(20)));
    const bool changed = ImGui::InputTextWithHint(kit_label(id).imgui(), kit_text(hint).c_str(), buf, cap);
    const bool active = ImGui::IsItemActive();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
    if (kbd != nullptr && buf[0] == '\0' && !active) {
        const ImVec2 text = measure(kbd_font, kbd);
        const ImVec2 at(bb.Max.x - px(8) - text.x - px(12), pos.y + (h - text.y - px(4)) * 0.5f);
        rect(ImRect(at, at + ImVec2(text.x + px(12), text.y + px(4))), 0, tok::border_strong, px(4));
        draw_text(kbd_font, at + ImVec2(px(6), px(2)), tok::text_2, kbd);
    }
    window->DC.CursorPosPrevLine.x = bb.Max.x;   // what SameLine puts next to it starts after the box, not after the text in it
    return changed;
}

bool TextInput(const ui::UserText& label_text, char* buf, std::size_t cap, const ui::UserText& hint_text, ImGuiInputTextFlags flags) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const KitLabel    label = kit_label(label_text.c_str());
    const std::string shown(label.shown());
    const char*       hint = hint_text.c_str();
    ImFont*      ui = pick(fonts().ui);
    const float  gap = ImGui::GetStyle().ItemInnerSpacing.x;
    const float  label_w = shown.empty() ? 0.f : measure(ui, shown.c_str()).x + gap;
    const float  w = std::max(ImGui::CalcItemWidth() - label_w, px(40));
    const float  h = ImGui::GetFrameHeight();
    const ImVec2 pos = window->DC.CursorPos;
    const ImRect bb(pos, pos + ImVec2(w, h));
    const bool   hovered = ImGui::IsMouseHoveringRect(bb.Min, bb.Max) && ImGui::IsWindowHovered();
    rect(bb, tok::bg_field, hovered ? tok::border_strong : tok::border_field, px(7));

    const float inset = px(8);
    window->DC.CursorPos = ImVec2(pos.x + inset, pos.y);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, 0u);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.f, ImGui::GetStyle().FramePadding.y));
    ImGui::SetNextItemWidth(std::max(w - 2.f * inset, px(20)));
    ImGui::PushID(label.imgui());
    const bool changed = hint != nullptr ? ImGui::InputTextWithHint("##text", kit_text(hint).c_str(), buf, cap, flags)
                                         : ImGui::InputText("##text", buf, cap, flags);
    ImGui::PopID();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
    if (!shown.empty()) draw_text(ui, ImVec2(bb.Max.x + gap, pos.y + (h - ui->FontSize) * 0.5f), tok::text_2, shown.c_str());
    return changed;
}

void register_card_settings() {
    if (ImGui::GetCurrentContext() == nullptr || ImGui::FindSettingsHandler("EchoCards") != nullptr) return;
    ImGuiSettingsHandler handler;
    handler.TypeName = "EchoCards";
    handler.TypeHash = ImHashStr("EchoCards");
    handler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char* name) -> void* {
        return std::strcmp(name, "Data") == 0 ? static_cast<void*>(&g_card_state) : nullptr;
    };
    handler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line) {
        unsigned key = 0;
        int      open = 0;
        if (sscanf_s(line, "0x%X=%d", &key, &open) == 2) g_card_state.SetInt(key, open != 0 ? 2 : 1);
    };
    handler.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* h, ImGuiTextBuffer* out) {
        out->appendf("[%s][Data]\n", h->TypeName);
        for (const ImGuiStoragePair& pair : g_card_state.Data) {
            if (pair.val_i != 0) out->appendf("0x%08X=%d\n", pair.key, pair.val_i == 2 ? 1 : 0);
        }
        out->append("\n");
    };
    ImGui::AddSettingsHandler(&handler);
}

std::string IdName(u64 id) {
    const ui::DisplayRefs refs = ui::display_refs();
    return ui::display_symbol(gate_names(refs), refs.document, id);
}

bool Combo(const ui::UserLabel& id_label, int* current_item, std::span<const ui::UserText> items,
           int popup_max_height_in_items) {
    const auto item_text = [](void* data, int index) { return static_cast<const ui::UserText*>(data)[index].c_str(); };
    return ImGui::Combo(id_label.imgui(), current_item, +item_text, const_cast<ui::UserText*>(items.data()),
                        static_cast<int>(items.size()), popup_max_height_in_items);
}

bool PanelMenuItem(const PanelSpec& panel, const EnabledIf& enabled) {
    std::string label = panel.icon != nullptr ? std::string(panel.icon) + "  " : std::string();
    label += panel.title != nullptr ? panel.title : panel.id;
    return MenuItem(ui::shown_text(label), nullptr, false, enabled);
}

bool Selectable(const ui::UserLabel& label, bool selected, const EnabledIf& enabled, SelectableFlags flags, const ImVec2& size) {
    if (enabled.on) return ImGui::Selectable(label.imgui(), selected, flags.bits(), size);
    detail::begin_greyed(enabled);
    ImGui::Selectable(label.imgui(), selected, flags.bits(), size);
    EndDisabled();
    return false;
}

namespace {
std::size_t g_refused_why_keys = 0;
}

std::size_t refused_why_keys() { return g_refused_why_keys; }

void BeginDisabled(bool disabled, const ui::UserText& why_tip_key_text) {
    const char* why_tip_key = why_tip_key_text.c_str();
    const bool  keyed = why_tip_key != nullptr && why_tip_key[0] != '\0';
    if (!keyed && !perf::mutant("ux2-empty-why-accepted")) ++g_refused_why_keys;
    IM_ASSERT(keyed);
    t_why_disabled.push_back({keyed ? why_tip_key : nullptr, disabled});
    ImGui::BeginDisabled(disabled);
    if (disabled) ImGui::BeginGroup();
}

namespace detail {
void begin_greyed(const EnabledIf& enabled) {
    if (enabled.why_off.empty()) return BeginDisabled(true, enabled.why_off_key);
    t_why_disabled.push_back({nullptr, true, enabled.why_off.c_str()});
    ImGui::BeginDisabled(true);
    ImGui::BeginGroup();
}
}  // namespace detail

void SetClipboard(const ClipboardData& data) { ImGui::SetClipboardText(data.text_.c_str()); }

// A menu row is lit half a spacing past its content, and EndGroup counts that as content: the menu would widen on every frame.
static void end_greyed_group() {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    const float  content_right = std::max(GImGui->GroupStack.back().BackupCursorMaxPos.x, window->DC.CursorMaxPos.x);
    ImGui::EndGroup();
    window->DC.CursorMaxPos.x = content_right;
}

// The greyed scope is the group just ended, so its hover covers every control inside, the kit's and raw ImGui's.
void EndDisabled() {
    IM_ASSERT(!t_why_disabled.empty());
    const WhyDisabled scope = t_why_disabled.empty() ? WhyDisabled{} : t_why_disabled.back();
    if (!t_why_disabled.empty()) t_why_disabled.pop_back();
    if (scope.grouped) end_greyed_group();
    ImGui::EndDisabled();
    if (!scope.grouped || (scope.key == nullptr && scope.reason == nullptr) || perf::mutant("ux2-why-tip-per-widget")) return;
    if (g_why_tip_frame == ImGui::GetFrameCount()) return;
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) return;
    g_why_tip_frame = ImGui::GetFrameCount();
    if (scope.reason == nullptr) {
        g_last_why_tip = scope.key;
        item_tooltip(scope.key);
        return;
    }
    g_last_why_reason = scope.reason;
    g_last_why_tip    = g_last_why_reason.c_str();
    ImGui::SetTooltip("%s", g_last_why_tip);
}

Result<FileBytes> read_file_bytes(const std::filesystem::path& path) {
    Result<std::vector<u8>> read = fs_bytes::read_all_bytes(path);
    if (!read.ok()) return Result<FileBytes>(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
    return Result<FileBytes>(FileBytes(std::move(read.value())));
}

void ByteView(const FileBytes& file) {
    constexpr std::size_t     kRowBytes = 16;
    constexpr char            kHex[] = "0123456789ABCDEF";
    const std::span<const u8> bytes = file.bytes();
    const std::size_t         rows = (bytes.size() + kRowBytes - 1) / kRowBytes;
    ImGui::PushID(bytes.data());
    PushFont(Font::Mono);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(std::min<std::size_t>(rows, INT_MAX)));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const std::size_t offset = static_cast<std::size_t>(row) * kRowBytes;
            const std::size_t count = std::min(kRowBytes, bytes.size() - offset);
            char              line[96];
            std::size_t       n = static_cast<std::size_t>(std::snprintf(line, sizeof line, "%08zX  ", offset));
            for (std::size_t i = 0; i < kRowBytes; ++i) {
                const bool has = i < count;
                line[n++] = has ? kHex[bytes[offset + i] >> 4] : ' ';
                line[n++] = has ? kHex[bytes[offset + i] & 0xF] : ' ';
                line[n++] = ' ';
            }
            line[n++] = ' ';
            for (std::size_t i = 0; i < count; ++i) {
                const u8 c = bytes[offset + i];
                line[n++] = c >= 0x20 && c < 0x7F ? static_cast<char>(c) : '.';
            }
            ImGui::TextUnformatted(line, line + n);
        }
    }
    clipper.End();
    PopFont();
    ImGui::PopID();
}

namespace probe {
const char* last_why_disabled_tip() { return g_last_why_tip; }

int card_state(const char* card_id) { return g_card_state.GetInt(ImHashStr(card_id), 0) - 1; }

void set_mutant(Mutant mutant) { g_mutant = mutant; }
}  // namespace probe

void PushFont(Font role) {
    const Fonts& f = fonts();
    ImFont* const by_role[] = {f.ui, f.title, f.status, f.caption, f.heading, f.display, f.mono};
    ImGui::PushFont(pick(by_role[static_cast<u8>(role)]));
}

void PopFont() { ImGui::PopFont(); }

// ---- typing (typed_edit.hpp)

namespace {

using TypedStore = double[4];   // the widest box: four doubles
constexpr std::size_t kMaxTypedBytes = sizeof(TypedStore);

struct TypedValue {
    ImGuiID     key{};      // the box; `active` is the component of it being typed in
    ImGuiID     active{};
    std::size_t bytes{};
    int         frame{};
    TypedStore  start{};
    TypedStore  typed{};
};
TypedValue g_typed;

struct TextBox {
    ImGuiID id{};
    ImRect  rect;
};
TextBox g_text_box;   // the kit box being typed in

ImVector<ImGuiInputEvent> g_held_events;   // the click or Ctrl+S that ends an edit, and what follows it
bool                      g_end_typing = false;
bool                      g_finish_asked = false;

// An InputText asks for text input each frame it is active; a drag on the same id does not.
bool typing_in_last_item() {
    const ImGuiContext& g = *GImGui;
    return g.WantTextInputNextFrame == 1 && g.InputTextState.ID == g.ActiveId && ImGui::IsItemActive();
}

bool typing_in_kit_box() {
    const ImGuiContext& g = *GImGui;
    return g.ActiveId != 0 && g.ActiveId == g_text_box.id && g.InputTextState.ID == g.ActiveId;
}

// The box just left holds what it held before, so IsItemDeactivatedAfterEdit must not report an edit.
void forget_edit() {
    ImGuiContext& g = *GImGui;
    g.ActiveIdPreviousFrameHasBeenEditedBefore = false;
    if (g.ActiveId == 0) g.ActiveIdHasBeenEditedBefore = false;
}

void start_typed(ImGuiID key, const void* value, std::size_t bytes) {
    g_typed.key = key;
    g_typed.active = GImGui->ActiveId;
    g_typed.bytes = bytes;
    g_typed.frame = ImGui::GetFrameCount();
    std::memcpy(g_typed.start, value, bytes);
    std::memcpy(g_typed.typed, value, bytes);
}

}  // namespace

std::size_t data_type_size(ImGuiDataType type) { return ImGui::DataTypeGetInfo(type)->Size; }

namespace detail {

TypedNumber::TypedNumber(const char* label, void* value, std::size_t bytes)
    : key_(ImGui::GetID(label)), value_(value), shown_(value), bytes_(bytes) {
    if (g_typed.key != key_) return;
    if (g_typed.bytes == bytes && g_typed.frame >= ImGui::GetFrameCount() - 1) shown_ = g_typed.typed;
    else g_typed = {};
}

bool TypedNumber::finish(bool changed) {
    if (ImGui::GetCurrentWindow()->SkipItems || bytes_ > kMaxTypedBytes) return changed;
    note_text_box();
    const bool typing = typing_in_last_item();
    if (typing && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && ImGui::IsItemHovered()) {
        GImGui->InputTextState.SelectAll();   // ImGui selects one word: only the 10 of 10.500
        GImGui->InputTextState.SelectedAllMouseLock = true;
    }
    if (shown_ != value_) {
        g_typed.frame = ImGui::GetFrameCount();
        if (typing && GImGui->ActiveId == g_typed.active) return false;
        changed = !ImGui::IsKeyPressed(ImGuiKey_Escape) && std::memcmp(g_typed.start, g_typed.typed, bytes_) != 0;
        if (changed) std::memcpy(value_, g_typed.typed, bytes_);
        else forget_edit();
        g_typed = {};
    }
    if (typing) start_typed(key_, value_, bytes_);
    return changed;
}

void note_text_box() {
    if (typing_in_last_item()) g_text_box = {GImGui->ActiveId, ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax())};
}

}  // namespace detail

bool CommitText(const ui::UserLabel& label, char* buf, std::size_t cap, OptText hint, ImGuiInputTextFlags flags) {
    text_box([&] { return ImGui::InputTextWithHint(label.imgui(), hint.c_str(), buf, cap, flags | ImGuiInputTextFlags_AutoSelectAll); });
    if (!ImGui::IsItemDeactivatedAfterEdit()) return false;
    if (!ImGui::IsKeyPressed(ImGuiKey_Escape)) return true;
    forget_edit();
    return false;
}

void before_new_frame() {
    g_end_typing = false;
    const bool finish = std::exchange(g_finish_asked, false);
    if (!typing_in_kit_box()) return;
    ImGuiContext& g = *GImGui;
    g_end_typing = finish;
    ImVec2 mouse = g.IO.MousePos;
    bool   ctrl = g.IO.KeyCtrl;
    bool   text_waiting = false;
    for (int i = 0; i < g.InputEventsQueue.Size; ++i) {
        const ImGuiInputEvent& e = g.InputEventsQueue[i];
        bool                   leaves = false;
        if (e.Type == ImGuiInputEventType_MousePos) mouse = ImVec2(e.MousePos.PosX, e.MousePos.PosY);
        if (e.Type == ImGuiInputEventType_MouseButton) leaves = e.MouseButton.Down && !g_text_box.rect.Contains(mouse);
        if (e.Type == ImGuiInputEventType_Text) text_waiting = true;
        if (e.Type == ImGuiInputEventType_Key) {
            if (e.Key.Key == ImGuiMod_Ctrl) ctrl = e.Key.Down;
            leaves = e.Key.Down && ctrl && e.Key.Key == ImGuiKey_S;
            text_waiting |= !leaves && e.Key.Down && e.Key.Key != ImGuiMod_Ctrl;
        }
        if (!leaves) continue;
        for (int held = i; held < g.InputEventsQueue.Size; ++held) g_held_events.push_back(g.InputEventsQueue[held]);
        g.InputEventsQueue.resize(i);
        g_end_typing = finish || !text_waiting; // the box still has to read what was typed before it: end the edit next frame
        return;
    }
}

void after_new_frame() {
    // After NewFrame, so the box still sees itself deactivated this frame.
    if (std::exchange(g_end_typing, false)) ImGui::ClearActiveID();
    for (const ImGuiInputEvent& e : g_held_events) GImGui->InputEventsQueue.push_back(e);
    g_held_events.resize(0);
}

bool finish_typing() {
    if (!typing_in_kit_box()) return false;
    g_finish_asked = true;
    return true;
}

void drop_typing() {
    ImGuiContext& g = *GImGui;
    if (!typing_in_kit_box() || g.ActiveIdWindow == nullptr || g.ActiveIdWindow->RootWindow != g.CurrentWindow->RootWindow) return;
    ImGui::ClearActiveID();
    g.InputTextDeactivatedState.ID = 0;
    g_typed = {};
    forget_edit();
}

}  // namespace echo::shell::kit

namespace echo::shell {

// The click registry lives with the kit so every target that links echo_editors (inspect_tests too) has it.

namespace {

struct RecordedRect {
    AddRowRect at;
    ImGuiID    window{};
    int        moved_frame{-1};  // the last frame it was first drawn or drawn somewhere else
};

struct ClickRects {
    bool                                             on{};
    std::map<std::string, RecordedRect, std::less<>> by_key;
};

ClickRects& click_rects() {
    static ClickRects r;
    return r;
}

}  // namespace

bool click_rect_recording() { return click_rects().on; }

void record_click_rect(std::string key) {
    ClickRects& r = click_rects();
    if (!r.on) return;
    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    const ImRect       clip = window->ClipRect;
    const ImVec2       lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    const AddRowRect   at{ImGui::GetFrameCount(), std::max(lo.x, clip.Min.x), std::max(lo.y, clip.Min.y), std::min(hi.x, clip.Max.x),
                          std::min(hi.y, clip.Max.y)};
    RecordedRect&      rec = r.by_key[std::move(key)];
    const bool still = rec.at.frame >= at.frame - 1 && rec.window == window->ID && rec.at.min_x == at.min_x && rec.at.min_y == at.min_y &&
                       rec.at.max_x == at.max_x && rec.at.max_y == at.max_y;
    if (!still) rec.moved_frame = at.frame;
    rec.at = at;
    rec.window = window->ID;
}

}  // namespace echo::shell
