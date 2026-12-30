// The main window: title row, button bar and status row, and between them the dock space with the viewport as its middle.
// The full-page editors take the viewport's place.
#include <ui/shell_layout.hpp>

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <utility>

#include <imgui_internal.h>
#include <lucide_icons.h>
#include <ui/object_names.hpp>
#include <ui/vis_zone_gizmos.hpp>

#include "commands.hpp"
#include "kit_imgui.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "stage_timer.hpp"
#include "theme.hpp"
#include "tool_dock.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

// At 100%.
constexpr float kTitleHeight = 40, kBarHeight = 64, kStatusHeight = 26;
constexpr float kLibraryHeight = 226, kLightingWidth = 275, kLightingHeight = 48;
constexpr float kNarrowWindow = 1400;
constexpr float kLeastScene = 150, kLeastDetails = 220, kLeastLibrary = 90;
constexpr float kLeastPanel = 90;
constexpr ImVec2 kLeastCentre{340, 180};

using Draw = void (*)(Shell&);

struct Registry {
    std::array<Draw, kPartCount> parts{};
    std::vector<MapSection>      map_sections;
    bool                         map_sections_sorted{};
    std::vector<WorkspaceSpec>   workspaces;
    std::vector<std::string>     problems;
};
Registry& registry() {
    static Registry all;
    return all;
}
Draw part(Part which) { return registry().parts[static_cast<std::size_t>(which)]; }

// ---- What the ini file keeps

struct PanelSizes {   // 0 is the size for the window's width
    float scene{};
    float details{};
    float library{};
};
PanelSizes   g_old_sizes;      // at 100%, from a file written before the panels could dock
float        g_dock_scale{};   // the text scale the dock space's sizes are for
bool         g_reset_dock{};
ImGuiStorage g_sections;   // by id hash: 1 closed, 2 open

// ---- Pages

struct Page {
    const WorkspaceSpec* spec{};
    u64                  key{};
    std::string          title;
};
// The columns beside a page's centre, at 100%: [0] left, [1] details. 0 is the first width.
struct Columns {
    std::array<float, 2> width{};
    std::array<bool, 2>  folded{};
    std::array<bool, 2>  asked{};          // opened by hand where there is little room
    std::size_t          folds_first{0};   // when the centre gets too narrow
};

// All pages with one bar are in one host, because each kind has one editor behind it.
struct PageHost {
    std::vector<Page> pages;
    std::size_t       front{};    // pages[front - 1]. 0 is the map in the main screen; in a window only while it is empty
    bool              select{};   // the window's tab has yet to follow `front`
    bool              to_main{};  // its window closes, and its page in front goes on in the main screen
    Columns           columns;
};
PageHost                        g_main;
std::array<PageHost, kBarCount> g_windows;
std::optional<Page>             g_drawing;   // its columns, bar or dropdown run now

const Page* front_of(const PageHost& host) { return host.front == 0 || host.front > host.pages.size() ? nullptr : &host.pages[host.front - 1]; }
const Page* front_page() { return front_of(g_main); }

struct Drawing {
    explicit Drawing(const Page& page) { g_drawing = page; }
    ~Drawing() { g_drawing.reset(); }
};

std::size_t find_page(const PageHost& host, std::string_view id, u64 key) {   // as `front` counts; 0: not open
    for (std::size_t i = 0; i < host.pages.size(); ++i) {
        if (id == host.pages[i].spec->id && key == host.pages[i].key) return i + 1;
    }
    return 0;
}

void erase_page(PageHost& host, std::size_t page) {
    host.pages.erase(host.pages.begin() + static_cast<std::ptrdiff_t>(page - 1));
    if (host.front > page) --host.front;
    else if (host.front == page) host.front = &host == &g_main ? 0 : std::min(page, host.pages.size());
    host.select = true;
}

PageHost& host_of(Bar bar) {
    const std::string_view tool = layout_detail::tool_with_pages(bar);
    // A closing window keeps its pages until it is gone: a value typed in one still has to arrive.
    return !tool.empty() && tool_dock::still_drawn(tool) ? g_windows[static_cast<std::size_t>(bar)] : g_main;
}

// A window that opened takes its pages. One that closed gives them back as tabs, unasked: they may hold unsaved text.
void settle_pages() {
    for (std::size_t b = 0; b < kBarCount; ++b) {
        const Bar   bar = static_cast<Bar>(b);
        PageHost&   to = host_of(bar);
        PageHost&   from = &to == &g_main ? g_windows[b] : g_main;
        const Page* front = front_of(from);
        const std::optional<Page> shown = front != nullptr && front->spec->bar == bar ? std::optional(*front) : std::nullopt;
        for (std::size_t page = 1; page <= from.pages.size();) {
            if (from.pages[page - 1].spec->bar != bar) {
                ++page;
                continue;
            }
            to.pages.push_back(from.pages[page - 1]);
            erase_page(from, page);
        }
        if (&to == &g_main) {
            if (std::exchange(from.to_main, false) && shown) to.front = find_page(to, shown->spec->id, shown->key);
            continue;
        }
        if (shown) to.front = find_page(to, shown->spec->id, shown->key);
        if (to.front == 0) to.front = std::min<std::size_t>(1, to.pages.size());
        to.select |= shown.has_value();
    }
}

void refresh_pages(Shell& s) {
    settle_pages();
    const auto refresh = [&s](PageHost& host) {
        for (std::size_t page = host.pages.size(); page > 0; --page) {
            Page& p = host.pages[page - 1];
            p.title = p.spec->title != nullptr ? p.spec->title(s, p.key) : std::string(p.spec->id);
            if (p.title.empty()) erase_page(host, page);
        }
    };
    refresh(g_main);
    for (PageHost& host : g_windows) refresh(host);
}

// ---- Details

struct Request {
    std::string id;
    int         frame{};
};
std::optional<Request>     g_details_request;   // dropped when nothing takes it for a few frames
std::optional<std::string> g_library_request;
std::optional<DetailsTool> g_tool;
Draw                       g_guest = nullptr;   // show_in_details

void request_details(std::string_view id) {
    g_details_request.reset();
    if (!id.empty()) g_details_request = Request{std::string(id), ImGui::GetFrameCount()};
}

bool take_request(std::string_view id) {
    if (!g_details_request || g_details_request->id != id) return false;
    g_details_request.reset();
    return true;
}

bool anything_selected(Shell& s) {
    const ui::Selection& picked = s.controller.selection();
    // A visibility zone is picked beside the selection, not in it.
    return !picked.empty() || !picked.lights().empty() || picked.scene_object().has_value() || ui::selected_vis_zone().has_value();
}

void cancel_tool(Shell& s) {
    if (!g_tool) return;
    const DetailsTool tool = *std::exchange(g_tool, std::nullopt);
    if (tool.cancel != nullptr) tool.cancel(s);
}

void draw_tool(Shell& s) {
    const DetailsTool tool = *g_tool;
    // A box drawn earlier this frame, such as the search box, has already let go of the Enter or Esc it took.
    const bool        keys_free = ImGui::GetActiveID() == 0 && GImGui->ActiveIdPreviousFrame == 0 && !dialog_is_open()
                                  && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
    bool              apply = keys_free && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
    bool              cancel = keys_free && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    kit::PushFont(kit::Font::Heading);
    kit::TextUnformatted(ui::shown_text(tool.title));
    kit::PopFont();
    if (tool.draw != nullptr) tool.draw(s);
    ImGui::Spacing();
    const std::string  label = tool.apply_label != nullptr ? tool.apply_label(s) : "Apply";
    const ui::UserText shown = label.empty() ? ui::UserText("Apply") : ui::shown_text(label);
    ImGui::PushID("apply");
    apply |= kit::Button(shown, kit::Kind::Primary, kit::Size::Md, nullptr, label.empty() ? ui::UserText("Nothing to make yet.") : ui::UserText(nullptr));
    ImGui::PopID();
    ImGui::SameLine();
    cancel |= kit::Button("Cancel##tool");
    if (cancel) return cancel_tool(s);
    if (!apply || label.empty()) return;
    g_tool.reset();
    if (tool.apply != nullptr) tool.apply(s);
}

void draw_map_settings(Shell& s) {
    kit::TextUnformatted(ICON_LC_MAP);
    ImGui::SameLine(0.f, px(8));
    kit::PushFont(kit::Font::Title);
    kit::TextUnformatted("Map settings");
    kit::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextWrapped("Click something in the map to see its settings here.");
    ImGui::PopStyleColor();
    ImGui::Spacing();
    if (tool_is_open("map_settings")) {
        kit::TextWrapped("They are open in their own window.");
        if (kit::Button("Show the window")) open_tool(s, "map_settings");
        return;
    }
    for (const MapSection& section : layout_detail::map_sections()) {
        const std::string summary = section.summary != nullptr ? section.summary(s) : std::string();
        if (!begin_section(section.id, ui::shown_text(section.title), ui::shown_text(summary))) continue;
        if (section.body != nullptr) section.body(s);
        end_section();
    }
}

void draw_details(Shell& s) {
    if (g_details_request && ImGui::GetFrameCount() > g_details_request->frame + 5) g_details_request.reset();
    if (!s.session().is_open()) return;
    if (g_tool) return draw_tool(s);
    if (anything_selected(s)) {
        g_guest = nullptr;
        if (part(Part::Details) != nullptr) part(Part::Details)(s);
        return;
    }
    if (g_guest != nullptr) return g_guest(s);
    draw_map_settings(s);
}

// ---- Messages and banners

struct Message {
    std::string text;
    std::string button;
    Draw        run{};
    double      left{};   // seconds; it stands still while the mouse is on it
    bool        about_map{};   // said beside the map: it waits while the start page is open
    bool        seen_on_map{};   // it waits there while any window is open
    std::optional<std::pair<u64, u32>> shown_at{};   // the open map and its newest object when it was first drawn
    std::string other{};
    Draw        run_other{};
};
std::optional<Message> g_message;

struct Opened {
    std::string text;
    u64         map{};
    double      left{};   // seconds, as a message's
};
std::optional<Opened> g_opened;

struct Errors {
    std::vector<std::string> texts;   // each once, the last one's button beside them
    std::string              button;
    Draw                     run{};
};
constexpr std::size_t kErrorsShown = 3;
Errors g_errors;

struct Banner {
    std::string text;
    std::string leave_label;
    Draw        leave{};
    std::string other_label;
    Draw        other{};
};
Banner g_banner;

ImRect g_centre;   // where the viewport, or the page in front, was drawn

// The words and buttons of a note, at the cursor. The button that was pressed, null for none.
const std::string* note_content(const std::string& text, std::initializer_list<const std::string*> buttons, float most_w) {
    const std::string* pressed = nullptr;
    const ui::UserText words = ui::shown_text(text);
    float              buttons_w = 0;
    for (const std::string* button : buttons) {
        if (!button->empty()) buttons_w += kit::ButtonWidth(ui::shown_text(*button).c_str(), kit::Kind::Secondary, kit::Size::Sm) + px(10);
    }
    // Wrapped only when it must be: a wrap position alone would keep the window at its first width.
    const float text_w = std::min(ImGui::CalcTextSize(words.c_str()).x, most_w - buttons_w);
    ImGui::AlignTextToFramePadding();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + text_w + 1);
    kit::TextUnformatted(words);
    ImGui::PopTextWrapPos();
    for (const std::string* button : buttons) {
        if (button->empty()) continue;
        ImGui::SameLine(0.f, px(10));
        if (kit::Button(ui::shown_text(*button), kit::Kind::Secondary, kit::Size::Sm)) pressed = button;
    }
    return pressed;
}

// Where a note goes to cover no window that floats over the map: `y`, or the next free place below. `y` when there is none.
float clear_of_windows(ImVec2 size, float y) {
    // The layout itself and the notes can't be moved, and a docked window is a child of its host.
    constexpr ImGuiWindowFlags kNotFloating = ImGuiWindowFlags_ChildWindow | ImGuiWindowFlags_Popup | ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_NoMove;
    const ImVec2               at(g_centre.GetCenter().x - size.x * 0.5f, y);
    ImRect                     note(at, at + size);
    const auto                 covered = [&note](const ImGuiWindow* w) {
        return w->Active && !w->Hidden && (w->Flags & kNotFloating) == 0 && w->Rect().Overlaps(note);
    };
    const auto& windows = GImGui->Windows;
    for (auto w = std::find_if(windows.begin(), windows.end(), covered); w != windows.end(); w = std::find_if(windows.begin(), windows.end(), covered))
        note.TranslateY((*w)->Rect().Max.y + px(6) - note.Min.y);
    return note.Max.y <= g_centre.Max.y ? note.Min.y : y;
}

// A note over the top of the viewport. `y` moves below it. The button that was pressed, null for none.
const std::string* draw_note(const char* id, const std::string& text, std::initializer_list<const std::string*> buttons, ImU32 edge, float& y, bool* hovered) {
    const float        most_w = std::max(std::min(px(520), g_centre.GetWidth() - px(24)), px(120));
    const ImGuiWindow* before = ImGui::FindWindowByName(id);
    y = clear_of_windows(before != nullptr ? before->Size : ImVec2(most_w, px(36)), y);
    ImGui::SetNextWindowPos(ImVec2(g_centre.GetCenter().x, y), ImGuiCond_Always, ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(most_w, FLT_MAX));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(12), px(7)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(6));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, tok::bg_base);
    ImGui::PushStyleColor(ImGuiCol_Border, edge);
    // What is dropped on a note lands on the map behind it.
    const ImGuiWindowFlags under_drag = ImGui::GetDragDropPayload() != nullptr ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;
    const bool shown = ImGui::Begin(id, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking |
                                                     ImGuiWindowFlags_AlwaysAutoResize | under_drag);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    const std::string* pressed = nullptr;
    if (shown) {
        pressed = note_content(text, buttons, most_w - px(24));
        if (hovered != nullptr) *hovered = ImGui::IsWindowHovered();
        y += ImGui::GetWindowHeight() + px(6);
    }
    if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());   // no window hides it
    ImGui::End();
    return pressed;
}

const std::string kClose = "Close";

// `draw` puts one note on the screen: over the viewport, or at the top of the window in front.
template <class DrawNote>
void draw_errors(Shell& s, DrawNote&& draw) {
    if (g_errors.texts.empty()) return;
    const std::vector<std::string>& texts = g_errors.texts;
    const bool                      several = texts.size() > 1;
    std::string                     text = several ? std::to_string(texts.size()) + " things went wrong:" : texts.front();
    if (several) {
        const std::size_t left_out = texts.size() - std::min(texts.size(), kErrorsShown);
        for (std::size_t i = left_out; i < texts.size(); ++i) text += "\n- " + texts[i];
        if (left_out != 0) text += "\nThe log has the other " + std::to_string(left_out) + ".";
    }
    const std::string button = several ? "Open the log" : g_errors.button;
    const std::string* pressed = draw("##errors", text, {&button, &kClose}, tok::error, nullptr);
    if (pressed == nullptr) return;
    const Draw run = std::exchange(g_errors, {}).run;
    if (pressed == &kClose) return;
    if (several) open_tool(s, "log");
    else if (run != nullptr) run(s);
}

template <class DrawNote>
void draw_message(Shell& s, DrawNote&& draw) {
    if (!g_message || (g_message->about_map && window_is_open("maps"))) return;
    const auto& objects = s.session().document().actors;
    const u32   newest = objects.empty() ? 0 : static_cast<u32>(std::ranges::max_element(objects, {}, &model::Actor::id)->id);
    const u64   map = s.session().generation();
    if (!g_message->shown_at) g_message->shown_at = std::pair{map, newest};
    // It spoke of another map, or of what was done before the newest object.
    if (g_message->shown_at->first != map || newest > g_message->shown_at->second) return g_message.reset();
    static const std::string kNone;
    bool                     hovered = false;
    const std::string*       pressed = draw("##message", g_message->text, {&g_message->other, &g_message->button, g_message->button.empty() ? &kNone : &kClose}, tok::border_open, &hovered);
    if (!hovered) g_message->left -= ImGui::GetIO().DeltaTime;
    if (pressed == nullptr && g_message->left > 0) return;
    const Draw run = pressed == &g_message->button ? g_message->run : pressed == &g_message->other ? g_message->run_other : nullptr;
    g_message.reset();
    if (run != nullptr) run(s);
}

template <class DrawNote>
void draw_opened(Shell& s, DrawNote&& draw) {
    if (!g_opened) return;
    if (g_opened->map != s.session().generation()) return g_opened.reset();
    bool hovered = false;
    const bool closed = draw("##opened", g_opened->text, {&kClose}, tok::border_open, &hovered) != nullptr;
    if (!hovered) g_opened->left -= std::min(ImGui::GetIO().DeltaTime, 0.1f);   // the slow frames right after opening are no reading time
    if (closed || g_opened->left <= 0) g_opened.reset();
}

void draw_notes(Shell& s) {
    // Below the viewport's corner menus when they would meet.
    float y = g_centre.Min.y + px(g_centre.GetWidth() < px(1040) ? 44.f : 10.f);
    if (g_tool && g_tool->banner != nullptr) {
        const std::string text = g_tool->banner(s);
        if (!text.empty()) draw_note("##tool_banner", text, {}, tok::accent, y, nullptr);
    }
    if (!g_banner.text.empty() && g_main.front == 0) {
        if (const std::string* pressed = draw_note("##view_banner", g_banner.text, {&g_banner.other_label, &g_banner.leave_label}, tok::accent, y, nullptr)) {
            const Draw run = pressed == &g_banner.other_label ? g_banner.other : g_banner.leave;
            g_banner = {};
            if (run != nullptr) run(s);
        }
    }
    if (dialog_is_open()) return;   // draw_dialog_notes shows them in the window in front
    const auto over_view = [&y](const char* id, const std::string& text, std::initializer_list<const std::string*> buttons, ImU32 edge, bool* hovered) {
        return draw_note(id, text, buttons, edge, y, hovered);
    };
    draw_errors(s, over_view);
    draw_opened(s, over_view);
    if (g_message) g_message->seen_on_map = true;
    draw_message(s, over_view);
}

// ---- Drawing the frame

ImVec2 g_spacing;   // the theme's; the areas themselves touch

void begin_area(const char* id, ImVec2 size, ImU32 colour, ImVec2 padding, bool scrolls = true) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, colour);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.f);
    ImGui::BeginChild(id, size, ImGuiChildFlags_AlwaysUseWindowPadding, scrolls ? 0 : ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
    if (scrolls) kit::ReserveScrollbar();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, g_spacing);
}

void end_area() {
    ImGui::PopStyleVar();
    ImGui::EndChild();
}

// Drags the edge between two panels: `sign` is +1 when the panel lies before it. `drawn` is the panel's size now.
void splitter(const char* id, ImVec2 size, ImGuiAxis axis, float sign, float drawn, float& stored) {
    ImGui::InvisibleButton(id, size);
    const bool active = ImGui::IsItemActive();
    const bool lit = active || ImGui::IsItemHovered();
    if (lit) ImGui::SetMouseCursor(axis == ImGuiAxis_X ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeNS);
    ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), active ? tok::accent : lit ? tok::border_open : tok::border);
    const float moved = ImGui::GetIO().MouseDelta[axis];
    if (!active || moved == 0) return;
    stored = (drawn + moved * sign) / ui_scale();
    ImGui::MarkIniSettingsDirty();
}

float between(float value, float least, float most) { return std::max(std::min(value, most), std::min(least, most)); }

// The first sizes, in drawn pixels.
PanelSizes panel_sizes(float window_w, float body_h) {
    const bool narrow = window_w < px(kNarrowWindow);
    PanelSizes out;
    out.scene = between(g_old_sizes.scene > 0 ? px(g_old_sizes.scene) : narrow ? px(220) : between(window_w * 0.15f, px(240), px(320)), px(kLeastScene), window_w * 0.45f);
    out.details = between(px(g_old_sizes.details > 0 ? g_old_sizes.details : narrow ? 300.f : 330.f), px(kLeastDetails), window_w * 0.34f);
    out.library = between(px(g_old_sizes.library > 0 ? g_old_sizes.library : kLibraryHeight), px(kLeastLibrary), body_h * 0.45f);
    return out;
}

void draw_back_to_map(Shell& s) {
    const char*  label = ICON_LC_ARROW_LEFT "  Back to map";
    const ImVec2 size(ImGui::CalcTextSize(label).x + px(12), px(52));
    const bool   pressed = ImGui::InvisibleButton("##back", size);
    const ImVec2 at = ImGui::GetItemRectMin();
    const ImU32  colour = ImGui::IsItemHovered() ? tok::accent_hover : tok::accent;
    ImGui::RenderNavCursor(ImRect(at, ImGui::GetItemRectMax()), ImGui::GetItemID());
    ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + px(4), at.y + (size.y - ImGui::GetFontSize()) * 0.5f), colour, label);
    ImGui::SameLine(0.f, px(16));
    const float x = ImGui::GetCursorScreenPos().x - px(8);
    ImGui::GetWindowDrawList()->AddLine(ImVec2(x, at.y - px(4)), ImVec2(x, at.y + size.y + px(4)), tok::border);
    if (pressed) show_map(s);
}

void draw_bar_row(Shell& s, float w) {
    begin_area("bar", ImVec2(w, px(kBarHeight)), tok::bg_toolbar, ImVec2(px(8), px(6)), false);
    if (const Page* page = front_page()) {
        const Page    now = *page;
        const Drawing drawing(now);
        draw_back_to_map(s);
        if (const std::string_view tool = layout_detail::tool_with_pages(now.spec->bar); !tool.empty()) {
            own_window_button(s, tool);
            ImGui::SameLine(0.f, px(10));
        }
        draw_button_bar(s, now.spec->bar);
    } else {
        const Draw   lighting = part(Part::FinishLighting);
        const float  room = ImGui::GetContentRegionAvail().x;
        const float  lighting_w = lighting != nullptr ? std::round(std::min(px(kLightingWidth), room * 0.42f)) : 0;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        draw_button_bar(s, Bar::Map, room - lighting_w - px(8));
        if (lighting != nullptr) {
            ImGui::SetCursorScreenPos(ImVec2(at.x + room - lighting_w, at.y + px(2)));
            begin_area("lighting", ImVec2(lighting_w, px(kLightingHeight)), 0, ImVec2(0, 0), false);
            lighting(s);
            end_area();
        }
    }
    end_area();
    const ImVec2 corner = ImGui::GetItemRectMax();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(corner.x - w, corner.y - 1), ImVec2(corner.x, corner.y - 1), tok::border);
}

constexpr std::array<float, 2> kColumnWidth{240, 300};

// Beside a folded column the edge is wide enough for the column's name.
float edge_width(float column) { return px(column > 0 ? 14.f : 24.f); }

// In drawn pixels; 0 is folded.
std::array<float, 2> column_widths(const Columns& c, float w) {
    std::array<float, 2> out{};
    for (std::size_t i = 0; i < 2; ++i) out[i] = c.folded[i] ? 0 : std::round(std::min(px(c.width[i] > 0 ? c.width[i] : kColumnWidth[i]), w * 0.45f));
    const auto narrow = [&] { return w - out[0] - out[1] - edge_width(out[0]) - edge_width(out[1]) < px(320); };
    if (narrow() && out[0] > 0 && out[1] > 0) out[c.folds_first] = 0;
    for (const std::size_t i : {c.folds_first, 1 - c.folds_first}) {
        if (narrow() && !c.asked[i]) out[i] = 0;
    }
    return out;
}

// Reads from top to bottom; `at` is its top left corner.
void draw_text_down(ImDrawList* draw, ImVec2 at, ImU32 colour, const char* text) {
    const float right = std::round(at.x) + ImGui::GetTextLineHeight();
    const float top = std::round(at.y);
    const int   first = draw->VtxBuffer.Size;
    draw->PushClipRectFullScreen();   // the text is laid out flat first, and letters outside the clip are left out
    draw->AddText(ImVec2(0, 0), colour, text);
    draw->PopClipRect();
    for (int i = first; i < draw->VtxBuffer.Size; ++i) {
        ImVec2& p = draw->VtxBuffer[i].pos;
        p = ImVec2(right - p.y, top + p.x);
    }
}

// The edge of a page's column: a fold button at its top, below it the splitter. Folded, all of it is the button.
void column_edge(Columns& c, std::size_t i, float drawn, float h, const char* name) {
    const bool   open = drawn > 0;
    const float  w = edge_width(drawn);
    const float  button_h = open ? px(40) : h;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::PushID(static_cast<int>(i));
    ImGui::BeginGroup();
    if (ImGui::InvisibleButton("##fold", ImVec2(w, button_h))) {
        c.folded[i] = open;
        c.asked[i] = !open;
        if (!open) {
            c.folds_first = 1 - i;
            c.asked[1 - i] = false;
        }
        ImGui::MarkIniSettingsDirty();
    }
    const bool lit = ImGui::IsItemHovered();
    if (lit) kit::SetTooltip(open ? ui::UserText("Fold this column") : ui::UserText("Show this column"));
    const char*  icon = (i == 0) == open ? ICON_LC_CHEVRON_LEFT : ICON_LC_CHEVRON_RIGHT;
    const ImVec2 size = ImGui::CalcTextSize(icon);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + w, at.y + button_h), lit ? tok::bg_active : tok::bg_raised);
    draw->AddText(ImVec2(at.x + (w - size.x) * 0.5f, at.y + (px(40) - size.y) * 0.5f), lit ? tok::text : tok::text_dim, icon);
    if (!open && name != nullptr) draw_text_down(draw, ImVec2(at.x + (w - ImGui::GetTextLineHeight()) * 0.5f, at.y + px(40)), lit ? tok::text : tok::text_dim, name);
    if (open) splitter("##width", ImVec2(w, h - button_h), ImGuiAxis_X, i == 0 ? 1.f : -1.f, drawn, c.width[i]);
    ImGui::EndGroup();
    ImGui::PopID();
}

void draw_page(Shell& s, PageHost& host, const Page& page, float w, float h) {
    const Drawing              drawing(page);
    const std::array<float, 2> column = column_widths(host.columns, w);
    if (column[0] > 0) {
        begin_area("page_left", ImVec2(column[0], h), tok::bg_panel, ImVec2(px(10), px(6)));
        if (page.spec->left != nullptr) page.spec->left(s, page.key);
        end_area();
        ImGui::SameLine();
    }
    column_edge(host.columns, 0, column[0], h, page.spec->left_name);
    ImGui::SameLine();
    begin_area("page", ImVec2(std::max(w - column[0] - column[1] - edge_width(column[0]) - edge_width(column[1]), px(40)), h), tok::bg_base, ImVec2(0, 0), false);
    if (&host == &g_main) g_centre = ImGui::GetCurrentWindow()->Rect();
    if (page.spec->centre != nullptr) page.spec->centre(s, page.key);
    end_area();
    ImGui::SameLine();
    column_edge(host.columns, 1, column[1], h, page.spec->details_name);
    if (column[1] <= 0) return;
    ImGui::SameLine();
    begin_area("page_details", ImVec2(column[1], h), tok::bg_panel, ImVec2(px(12), px(12)));
    if (page.spec->details != nullptr) page.spec->details(s, page.key);
    end_area();
}

// ---- The dock space

ImGuiDockNode* middle_node() {
    const ImGuiDockNode* root = ImGui::DockBuilderGetNode(tool_dock::kBody);
    return root != nullptr ? root->CentralNode : nullptr;
}

void build_dock(ImVec2 size) {
    const PanelSizes panel = panel_sizes(size.x, size.y);
    tool_dock::adopt_old_dock();
    ImGui::DockBuilderRemoveNode(tool_dock::kBody);
    ImGui::DockBuilderAddNode(tool_dock::kBody, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(tool_dock::kBody, size);
    ImGuiID       middle = tool_dock::kBody;
    const ImGuiID left = ImGui::DockBuilderSplitNode(middle, ImGuiDir_Left, panel.scene / size.x, nullptr, &middle);
    const ImGuiID right = ImGui::DockBuilderSplitNode(middle, ImGuiDir_Right, panel.details / (size.x - panel.scene), nullptr, &middle);
    const ImGuiID below = ImGui::DockBuilderSplitNode(middle, ImGuiDir_Down, panel.library / size.y, nullptr, &middle);
    ImGui::DockBuilderDockWindow(tool_dock::window_name("scene"), left);
    ImGui::DockBuilderDockWindow(tool_dock::window_name("details"), right);
    ImGui::DockBuilderDockWindow(tool_dock::window_name("library"), below);
    ImGui::DockBuilderFinish(tool_dock::kBody);
    g_dock_scale = ui_scale();
    ImGui::MarkIniSettingsDirty();
}

void scale_sizes(ImGuiDockNode* node, float by) {
    if (node == nullptr) return;
    node->SizeRef = ImVec2(node->SizeRef.x * by, node->SizeRef.y * by);
    for (ImGuiDockNode* child : node->ChildNodes) scale_sizes(child, by);
}

// In a small window what stands round the map gives way before the map does. The sizes the user chose return after the frame.
class RoomForTheMap {
public:
    explicit RoomForTheMap(ImVec2 whole) {
        ImGuiDockNode* middle = middle_node();
        if (middle == nullptr) return;
        for (const ImGuiAxis axis : {ImGuiAxis_X, ImGuiAxis_Y}) {
            float taken = 0, spare = 0;
            each_beside(*middle, axis, [&](ImGuiDockNode& node) {
                taken += node.SizeRef[axis] + ImGui::GetStyle().DockingSeparatorSize;
                spare += std::max(node.SizeRef[axis] - px(kLeastPanel), 0.f);
            });
            const float missing = px(kLeastCentre[axis]) - (whole[axis] - taken);
            if (missing <= 0 || spare <= 0) continue;
            const float share = std::min(missing / spare, 1.f);
            each_beside(*middle, axis, [&](ImGuiDockNode& node) {
                const float wanted = node.SizeRef[axis];
                node.SizeRef[axis] = std::floor(wanted - std::max(wanted - px(kLeastPanel), 0.f) * share);
                narrowed_.push_back({node.ID, axis, wanted, node.SizeRef[axis]});
            });
        }
    }
    ~RoomForTheMap() {
        for (const Narrowed& n : narrowed_) {
            ImGuiDockNode* node = ImGui::DockBuilderGetNode(n.node);
            if (node != nullptr && node->SizeRef[n.axis] == n.given) node->SizeRef[n.axis] = n.wanted;   // else its edge was just dragged
        }
    }
    RoomForTheMap(const RoomForTheMap&) = delete;
    RoomForTheMap& operator=(const RoomForTheMap&) = delete;

private:
    struct Narrowed {
        ImGuiID   node;
        ImGuiAxis axis;
        float     wanted, given;
    };
    template <class Visit>
    static void each_beside(const ImGuiDockNode& middle, ImGuiAxis axis, Visit&& visit) {
        for (const ImGuiDockNode* node = &middle; node->ParentNode != nullptr; node = node->ParentNode) {
            const ImGuiDockNode& parent = *node->ParentNode;
            ImGuiDockNode*       other = parent.ChildNodes[parent.ChildNodes[0] == node ? 1 : 0];
            if (parent.SplitAxis == axis && other != nullptr && other->IsVisible) visit(*other);
        }
    }
    std::vector<Narrowed> narrowed_;
};

// The place it leaves for the map.
ImRect draw_dock_space(ImVec2 size) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    if (std::exchange(g_reset_dock, false) || ImGui::DockBuilderGetNode(tool_dock::kBody) == nullptr) build_dock(size);
    if (g_dock_scale > 0 && g_dock_scale != ui_scale()) scale_sizes(ImGui::DockBuilderGetNode(tool_dock::kBody), ui_scale() / g_dock_scale);
    g_dock_scale = ui_scale();
    if (const ImGuiDockNode* middle = middle_node()) tool_dock::fit_columns(*middle);
    {
        const RoomForTheMap room(size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(px(kLeastPanel), px(kLeastPanel)));   // where an edge stops when it is dragged
        ImGui::DockSpace(tool_dock::kBody, size, ImGuiDockNodeFlags_NoDockingOverCentralNode);
        ImGui::PopStyleVar();
    }
    if (const ImGuiDockNode* middle = middle_node()) return middle->Rect();
    g_reset_dock = true;   // a damaged file
    return {at, ImVec2(at.x + size.x, at.y + size.y)};
}

// Where Details stood at first, while it is closed: a click brings it back.
void draw_details_edge(Shell& s, float w, float h) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton("##show_details", ImVec2(w, h))) open_tool(s, "details");
    const bool lit = ImGui::IsItemHovered();
    if (lit) kit::SetTooltip("Show Details");
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), lit ? tok::bg_active : tok::bg_raised);
    draw_text_down(draw, ImVec2(at.x + (w - ImGui::GetTextLineHeight()) * 0.5f, at.y + px(12)), lit ? tok::text : tok::text_dim, ICON_LC_SLIDERS_HORIZONTAL "  Details");
}

void draw_body(Shell& s, const LayoutHooks& hooks, float w, float h) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float  edge = tool_dock::page_in_front() || tool_dock::still_drawn("details") ? 0 : px(24);
    const ImRect middle = draw_dock_space(ImVec2(w - edge, h));
    if (edge > 0) {
        ImGui::SetCursorScreenPos(ImVec2(at.x + w - edge, at.y));
        draw_details_edge(s, edge, h);
    }
    ImGui::SetCursorScreenPos(middle.Min);
    if (const Page* front = front_page()) {
        const Page page = *front;   // the page may close itself
        draw_page(s, g_main, page, middle.GetWidth(), middle.GetHeight());
    } else {
        begin_area("viewport", middle.GetSize(), tok::bg_base, ImVec2(0, 0), false);
        g_centre = ImGui::GetCurrentWindow()->Rect();
        if (hooks.viewport != nullptr) {
            StageTimer t{"map view"};
            hooks.viewport(s);
        }
        end_area();
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + h));
}

}  // namespace

// ---- Registering

PartRegistration::PartRegistration(Part which, void (*draw)(Shell&)) {
    Draw& slot = registry().parts[static_cast<std::size_t>(which)];
    if (slot != nullptr) registry().problems.push_back("part " + std::to_string(static_cast<int>(which)) + " is registered twice");
    else slot = draw;
}

MapSectionRegistration::MapSectionRegistration(const MapSection& section) {
    registry().map_sections.push_back(section);
    registry().map_sections_sorted = false;
}

WorkspaceRegistration::WorkspaceRegistration(const WorkspaceSpec& spec) { registry().workspaces.push_back(spec); }

std::vector<std::string> layout_problems() {
    const Registry&          all = registry();
    std::vector<std::string> out = all.problems;
    if (all.map_sections.size() > kMaxMapSections) out.push_back("Map settings has " + std::to_string(all.map_sections.size()) + " sections; at most 7");
    for (std::size_t i = 0; i < all.workspaces.size(); ++i) {
        if (all.workspaces[i].bar == Bar::Map) out.push_back(std::string("the page ") + all.workspaces[i].id + " uses the map's bar");
        for (std::size_t j = i + 1; j < all.workspaces.size(); ++j) {
            if (std::strcmp(all.workspaces[i].id, all.workspaces[j].id) == 0) out.push_back(std::string("two pages are called ") + all.workspaces[i].id);
        }
    }
    layout_detail::bar_problems(out);
    layout_detail::window_problems(out);
    layout_detail::tool_problems(out);
    return out;
}

void layout_detail::draw_part(Shell& s, Part which) {
    if (!s.session().is_open()) return;
    if (which == Part::Details) return draw_details(s);
    if (part(which) != nullptr) part(which)(s);
}

std::span<const MapSection> layout_detail::map_sections() {
    Registry& all = registry();
    if (!all.map_sections_sorted) {
        std::ranges::stable_sort(all.map_sections, {}, &MapSection::order);
        all.map_sections_sorted = true;
    }
    return std::span(all.map_sections).first(std::min(all.map_sections.size(), kMaxMapSections));
}

ImRect tool_dock::map_rect() { return g_centre; }
bool   tool_dock::page_in_front() { return front_page() != nullptr; }

// ---- Sections

// The section a button just led to, outlined for a moment.
struct Marked {
    ImGuiID id{};
    double  until{};
};
static Marked g_marked;

bool begin_section(const char* id, const ui::UserText& title, const ui::UserText& summary, bool open_first) {
    const ImGuiID key = ImHashStr(id);
    const bool    asked = take_request(id);
    // "Show all controls" has folds of its own, so the user's return when it is switched off.
    static ImGuiStorage all_open;
    ImGuiStorage&       folds = show_all_controls() ? all_open : g_sections;
    bool                open = folds.GetInt(key, open_first || show_all_controls() ? 2 : 1) == 2;

    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    const float        left = window->InnerRect.Min.x;
    const float        right = window->InnerRect.Max.x;
    const float        h = px(30);
    ImGui::PushID(id);
    ImGui::SetCursorScreenPos(ImVec2(left, ImGui::GetCursorScreenPos().y));   // the header spans the panel, past its padding
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    const bool pressed = ImGui::InvisibleButton("##header", ImVec2(std::max(right - left, 1.f), h));
    ImGui::PopStyleVar();
    if (pressed || (asked && !open)) {
        open = !open;
        folds.SetInt(key, open ? 2 : 1);
        ImGui::MarkIniSettingsDirty();
    }
    if (asked) {
        ImGui::SetScrollHereY(0.f);
        g_marked = {key, ImGui::GetTime() + 3.0};
    }

    const ImVec2 at = ImGui::GetItemRectMin();
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    if (ImGui::IsItemHovered()) draw->AddRectFilled(at, ImGui::GetItemRectMax(), tok::bg_hover);
    draw->AddLine(at, ImVec2(right, at.y), tok::border);
    if (g_marked.id == key && ImGui::GetTime() < g_marked.until) draw->AddRect(at, ImGui::GetItemRectMax(), tok::accent, 0.f, 0, px(2));
    ImGui::RenderNavCursor(ImRect(at, ImGui::GetItemRectMax()), ImGui::GetItemID());
    const auto text_y = [&] { return at.y + (h - ImGui::GetFontSize()) * 0.5f; };
    draw->AddText(ImVec2(at.x + px(9), text_y()), tok::text_dim, open ? ICON_LC_CHEVRON_DOWN : ICON_LC_CHEVRON_RIGHT);
    kit::PushFont(kit::Font::Title);
    draw->AddText(ImVec2(at.x + px(31), text_y()), tok::text, title.c_str());
    const float title_end = at.x + px(31) + ImGui::CalcTextSize(title.c_str()).x;
    kit::PopFont();
    if (!open && !summary.empty()) {
        kit::PushFont(kit::Font::Status);
        const float end = right - px(12);
        const float room = end - title_end - px(12);
        if (room > px(20)) {
            const float x = end - std::min(ImGui::CalcTextSize(summary.c_str()).x, room);
            ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
            ImGui::RenderTextEllipsis(draw, ImVec2(x, text_y()), ImVec2(end + 1, text_y() + ImGui::GetFontSize()), end + 1, end + 1, summary.c_str(), nullptr,
                                      nullptr);
            ImGui::PopStyleColor();
        }
        kit::PopFont();
    }
    if (!open) ImGui::PopID();
    return open;
}

void end_section() {
    ImGui::Dummy(ImVec2(0, px(4)));
    ImGui::PopID();
}

bool details_requested(std::string_view id) { return take_request(id); }

// ---- Pages

void open_workspace(Shell& s, std::string_view id, u64 key) {
    const auto& all = registry().workspaces;
    const auto  spec = std::ranges::find_if(all, [&](const WorkspaceSpec& w) { return id == w.id; });
    if (spec == all.end()) return log(s, LogLevel::Error, "The page \"" + std::string(id) + "\" is not in this build.");
    settle_pages();
    PageHost& host = host_of(spec->bar);
    if (&host == &g_main) cancel_tool(s);
    else open_tool(s, layout_detail::tool_with_pages(spec->bar));
    host.select = true;
    host.front = find_page(host, id, key);
    if (host.front != 0) return;
    host.pages.push_back({&*spec, key, {}});
    host.front = host.pages.size();
    refresh_pages(s);
}

static PageHost* host_with(std::string_view id, u64 key) {
    if (find_page(g_main, id, key) != 0) return &g_main;
    const auto at = std::ranges::find_if(g_windows, [&](const PageHost& host) { return find_page(host, id, key) != 0; });
    return at != g_windows.end() ? &*at : nullptr;
}

void close_workspace(Shell& s, std::string_view id, u64 key) {
    PageHost* host = host_with(id, key);
    if (host == nullptr) return;
    const auto may_close = host->pages[find_page(*host, id, key) - 1].spec->may_close;
    if (may_close != nullptr && !may_close(s, key)) return;
    host = host_with(id, key);
    if (host != nullptr) erase_page(*host, find_page(*host, id, key));
}

void close_all_workspaces(Shell& s) {
    cancel_tool(s);
    g_main.pages.clear();
    g_main.front = 0;
    for (PageHost& host : g_windows) {
        host.pages.clear();
        host.front = 0;
    }
    g_guest = nullptr;
    g_banner = {};
}

void show_map(Shell&) { g_main.front = 0; }

// The page drawn now; else the one in front where the keys go.
static const Page* page_in_use() {
    if (g_drawing) return &*g_drawing;
    const std::string_view tool = layout_detail::keys_tool();
    if (tool.empty()) return front_page();
    for (std::size_t b = 0; b < kBarCount; ++b) {
        if (layout_detail::tool_with_pages(static_cast<Bar>(b)) == tool) return front_of(g_windows[b]);
    }
    return nullptr;
}

OpenPage current_page() {
    const Page* page = page_in_use();
    return page != nullptr ? OpenPage{page->spec->id, page->key} : OpenPage{};
}

Bar current_bar() {
    const Page* page = page_in_use();
    return page != nullptr ? page->spec->bar : Bar::Map;
}

std::optional<Bar> layout_detail::workspace_bar(std::string_view id) {
    const auto& all = registry().workspaces;
    const auto  spec = std::ranges::find_if(all, [&](const WorkspaceSpec& w) { return id == w.id; });
    return spec != all.end() ? std::optional(spec->bar) : std::nullopt;
}

// The window's tabs. Returns the page whose X was pressed, 0 for none.
static std::size_t draw_window_tabs(PageHost& host) {
    std::size_t closed = 0;
    const bool  select = std::exchange(host.select, false);
    if (!ImGui::BeginTabBar("##pages", ImGuiTabBarFlags_FittingPolicyScroll)) return 0;
    std::size_t shown = host.front;
    for (std::size_t page = 1; page <= host.pages.size(); ++page) {
        const Page&       p = host.pages[page - 1];
        bool              keep = true;
        const std::string label = std::string(ui::shown_text(p.title).c_str()) + "###" + p.spec->id + std::to_string(p.key);
        if (ImGui::BeginTabItem(label.c_str(), &keep, select && page == host.front ? ImGuiTabItemFlags_SetSelected : 0)) {
            if (!select) shown = page;
            ImGui::EndTabItem();
        }
        if (!keep) closed = page;
    }
    host.front = shown;
    ImGui::EndTabBar();
    return closed;
}

bool layout_detail::draw_window_pages(Shell& s, Bar bar) {
    PageHost& host = g_windows[static_cast<std::size_t>(bar)];
    if (host.pages.empty()) return false;
    const std::size_t closed = draw_window_tabs(host);
    const Page        page = *front_of(host);
    bool              to_main = false;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    begin_area("page_bar", ImVec2(0, px(kBarHeight)), tok::bg_toolbar, ImVec2(px(8), px(6)), false);
    {
        const Drawing drawing(page);
        to_main = kit::IconButton("Back to the main screen##to_main", ICON_LC_MAXIMIZE_2, "tool.to_main");
        ImGui::SameLine(0.f, px(10));
        draw_button_bar(s, bar);
    }
    end_area();
    const ImVec2 room = ImGui::GetContentRegionAvail();
    draw_page(s, host, page, room.x, std::max(room.y, px(80)));
    ImGui::PopStyleVar();
    if (closed != 0 && closed <= host.pages.size()) {
        const Page gone = host.pages[closed - 1];
        close_workspace(s, gone.spec->id, gone.key);
    } else if (to_main) {
        close_tool(s, tool_with_pages(bar));
        host.to_main = true;
    }
    return true;
}

void draw_page_tabs(Shell& s, float max_width) {
    const float       room = max_width > 0 ? max_width : ImGui::GetContentRegionAvail().x;
    const std::string map = level_title(s);
    const bool        unsaved = has_unsaved_edits(s);
    const float       row_h = ImGui::GetCurrentWindow()->DC.CurrLineSize.y;   // the buttons before it
    const float       row_y = ImGui::GetCursorScreenPos().y;
    const auto        dot = [&](float x, float y) { ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(x, y), px(3.5f), tok::warn); };
    const auto        cut = [&](const char* text, ImVec2 at, float right, ImU32 colour) {
        const ui::UserText shown = ui::shown_text(text);
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), at, ImVec2(right, at.y + ImGui::GetFontSize()), right, right, shown.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
    };
    const std::vector<Page>& pages = g_main.pages;
    if (pages.empty()) {
        const float  w = std::min(ImGui::CalcTextSize(map.c_str()).x + px(unsaved ? 26.f : 14.f), room);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(w, row_h));
        cut(map.c_str(), ImVec2(at.x + px(12), at.y + (row_h - ImGui::GetFontSize()) * 0.5f), at.x + w - (unsaved ? px(12) : 0), tok::text_2);
        if (!unsaved) return;
        dot(at.x + w - px(4), at.y + row_h * 0.5f);
        if (ImGui::IsItemHovered()) kit::SetTooltip("There are changes you haven't saved.");
        return;
    }

    // Tabs stand on the bar below the title row and share the room when there are many.
    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    const float        tab_h = px(34);
    const float        top = window->Pos.y + window->Size.y - tab_h;
    const float        map_after = px(unsaved ? 20.f : 12.f);
    const float        map_w = std::min(ImGui::CalcTextSize(map.c_str()).x + px(12) + map_after, room / static_cast<float>(pages.size() + 1) - px(2));
    const float        most = (room - map_w - px(2)) / static_cast<float>(pages.size()) - px(2);
    std::size_t        go = g_main.front;
    std::size_t        close = 0;
    std::vector<std::string> titles;
    for (const Page& page : pages) titles.push_back(page.title);
    titles = ui::telling_titles(titles);
    for (std::size_t tab = 0; tab <= pages.size(); ++tab) {
        const Page* page = tab == 0 ? nullptr : &pages[tab - 1];
        const char* title = page != nullptr ? page->title.c_str() : map.c_str();
        const float after = page != nullptr ? px(28) : map_after;
        const float full_w = ImGui::CalcTextSize(title).x + px(page != nullptr ? 34.f : 12.f) + after;
        const float w = std::max(page != nullptr ? std::min(full_w, most) : map_w, px(30));
        const bool  icon = page != nullptr && page->spec->icon != nullptr && full_w <= w;   // short of room, the name says more
        const float before = px(icon ? 34.f : 12.f);
        ImGui::PushID(static_cast<int>(tab));
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, top));
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::SetNextItemAllowOverlap();
        if (ImGui::InvisibleButton("##tab", ImVec2(w, tab_h))) go = tab;
        const bool front = tab == g_main.front;
        const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
        if (front || hovered) ImGui::GetWindowDrawList()->AddRectFilled(at, at + ImVec2(w, tab_h), front ? tok::bg_toolbar : tok::bg_hover, px(6), ImDrawFlags_RoundCornersTop);
        if (hovered && full_w > w) kit::SetTooltip(ui::shown_text(title));
        const ImU32 colour = front ? tok::text : tok::text_dim;
        const float text_y = at.y + (tab_h - ImGui::GetFontSize()) * 0.5f;
        if (icon) ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + px(12), text_y), colour, page->spec->icon);
        cut(page != nullptr && full_w > w ? titles[tab - 1].c_str() : title, ImVec2(at.x + before, text_y), at.x + w - after, colour);
        if (page == nullptr && unsaved) dot(at.x + w - px(10), at.y + tab_h * 0.5f);
        if (page != nullptr) {
            ImGui::SetCursorScreenPos(ImVec2(at.x + w - px(26), at.y + px(5)));
            if (kit::IconButton("Close##tab", ICON_LC_X)) close = tab;
        }
        ImGui::PopID();
        ImGui::SetCursorScreenPos(ImVec2(at.x + w + px(2), row_y));
    }
    ImGui::Dummy(ImVec2(0, row_h));
    if (close != 0) {
        const Page page = pages[close - 1];
        close_workspace(s, page.spec->id, page.key);
    } else if (go != g_main.front) {
        cancel_tool(s);
        g_main.front = go;
    }
}

// ---- Going places

void open_details(Shell& s, std::string_view section) {
    show_map(s);
    tool_dock::bring_forward("details");
    request_details(section);
}

void open_map_section(Shell& s, std::string_view id) {
    show_map(s);
    tool_dock::bring_forward("details");
    cancel_tool(s);
    g_guest = nullptr;
    run_command(s, Command::Deselect);
    request_details(id);
}

void show_in_details(Shell&, void (*draw)(Shell&)) {
    tool_dock::bring_forward("details");
    g_guest = draw;
}

void open_library(Shell& s, std::string_view kind) {
    show_map(s);
    tool_dock::bring_forward("library");
    g_library_request = std::string(kind);
}

std::optional<std::string> take_library_request() { return std::exchange(g_library_request, std::nullopt); }

void take_details(Shell& s, const DetailsTool& tool) {
    cancel_tool(s);
    show_map(s);
    tool_dock::bring_forward("details");
    g_tool = tool;
}

bool details_taken() { return g_tool.has_value(); }
void leave_details(Shell& s) { cancel_tool(s); }

void message(Shell&, std::string_view text, std::string_view button, void (*run)(Shell&)) {
    if (!g_errors.texts.empty() && g_errors.texts.back() == text) {   // said already, by the note that stays
        if (!button.empty()) g_errors.button = button, g_errors.run = run;
        return;
    }
    // Long enough to read it, or to read it and reach the button.
    const double seconds = button.empty() ? std::max(4.0, 2.0 + 0.07 * static_cast<double>(text.size())) : 30.0;
    g_message = Message{std::string(text), std::string(button), run, seconds, !dialog_is_open()};
}

void message(Shell& s, std::string_view text, std::string_view button, void (*run)(Shell&), std::string_view other, void (*run_other)(Shell&)) {
    message(s, text, button, run);
    if (!g_message || g_message->text != text) return;
    g_message->other = other;
    g_message->run_other = run_other;
}

void error_message(Shell&, std::string_view text, std::string_view button, void (*run)(Shell&)) {
    const bool repeat = !g_errors.texts.empty() && g_errors.texts.back() == text;
    if (g_message && g_message->text == text) g_message.reset();
    if (repeat && button.empty()) return;   // keeps the button it has
    std::erase(g_errors.texts, text);
    g_errors.texts.emplace_back(text);
    g_errors.button = button;
    g_errors.run = run;
}

void drop_error_messages() { g_errors = {}; }

void opened_message(Shell& s, std::string_view text) {
    g_opened = Opened{std::string(text), s.session().generation(), std::max(8.0, 2.0 + 0.07 * static_cast<double>(text.size()))};
}

void drop_undo_offer() {
    if (g_message && g_message->button == "Undo") g_message.reset();
}

void drop_message(std::string_view text) {
    if (g_message && g_message->text == text) g_message.reset();
}

void layout_detail::draw_dialog_notes(Shell& s) {
    const auto inside = [](const char* id, const std::string& text, std::initializer_list<const std::string*> buttons, ImU32 edge, bool* hovered) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(12), px(7)));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, tok::bg_base);
        ImGui::PushStyleColor(ImGuiCol_Border, edge);
        ImGui::BeginChild(id, ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
        const std::string* pressed = note_content(text, buttons, ImGui::GetContentRegionAvail().x);
        if (hovered != nullptr) *hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar();
        return pressed;
    };
    draw_errors(s, inside);
    if (g_message && !g_message->seen_on_map) draw_message(s, inside);
}

void set_view_banner(Shell&, std::string_view text, std::string_view leave_label, void (*leave)(Shell&), std::string_view other_label, void (*other)(Shell&)) {
    if (text.empty()) g_banner = {};
    else if (text != g_banner.text) g_banner = {std::string(text), std::string(leave_label), leave, std::string(other_label), other};
}

// ---- The frame

void reset_layout() {
    g_old_sizes = {};
    g_reset_dock = true;
    reset_tools();
    if (ImGui::GetCurrentContext() != nullptr) ImGui::MarkIniSettingsDirty();
}

void register_layout_settings() {
    if (ImGui::GetCurrentContext() == nullptr || ImGui::FindSettingsHandler("EchoLayout") != nullptr) return;
    ImGuiSettingsHandler handler;
    handler.TypeName = "EchoLayout";
    handler.TypeHash = ImHashStr("EchoLayout");
    handler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char* name) -> void* {
        return std::strcmp(name, "Data") == 0 ? static_cast<void*>(&g_old_sizes) : nullptr;
    };
    handler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line) {
        unsigned key = 0;
        int      value = 0;
        if (layout_detail::read_tool_line(line)) return;
        int host = 0, left = 0, right = 0, folds = 0;
        if (sscanf_s(line, "columns %d=%d,%d,%d", &host, &left, &right, &folds) == 4) {
            if (host < 0 || host > static_cast<int>(kBarCount)) return;
            Columns& c = host == 0 ? g_main.columns : g_windows[static_cast<std::size_t>(host - 1)].columns;
            c.width = {static_cast<float>(left), static_cast<float>(right)};
            c.folded = {(folds & 1) != 0, (folds & 2) != 0};
            return;
        }
        if (sscanf_s(line, "section 0x%X=%d", &key, &value) == 2) g_sections.SetInt(key, value != 0 ? 2 : 1);
        else if (sscanf_s(line, "scene=%d", &value) == 1) g_old_sizes.scene = static_cast<float>(value);
        else if (sscanf_s(line, "details=%d", &value) == 1) g_old_sizes.details = static_cast<float>(value);
        else if (sscanf_s(line, "library=%d", &value) == 1) g_old_sizes.library = static_cast<float>(value);
        else if (float scale = 0; sscanf_s(line, "dock_scale=%f", &scale) == 1) g_dock_scale = between(scale, 0.f, 8.f);
    };
    handler.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* h, ImGuiTextBuffer* out) {
        out->appendf("[%s][Data]\ndock_scale=%.4f\n", h->TypeName, g_dock_scale);
        for (const ImGuiStoragePair& pair : g_sections.Data) out->appendf("section 0x%08X=%d\n", pair.key, pair.val_i == 2 ? 1 : 0);
        for (std::size_t host = 0; host <= kBarCount; ++host) {
            const Columns& c = host == 0 ? g_main.columns : g_windows[host - 1].columns;
            out->appendf("columns %d=%.0f,%.0f,%d\n", static_cast<int>(host), c.width[0], c.width[1], (c.folded[0] ? 1 : 0) | (c.folded[1] ? 2 : 0));
        }
        layout_detail::write_tool_lines(*out);
        out->append("\n");
    };
    ImGui::AddSettingsHandler(&handler);
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;   // the main window itself docks nowhere
}

void draw_layout(Shell& s, const LayoutHooks& hooks) {
    refresh_pages(s);
    const ImGuiViewport* screen = ImGui::GetMainViewport();
    const float          w = screen->WorkSize.x;
    ImGui::SetNextWindowPos(screen->WorkPos);
    ImGui::SetNextWindowSize(screen->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::Begin("##layout", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                          ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    g_spacing = ImGui::GetStyle().ItemSpacing;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));

    begin_area("title", ImVec2(w, px(kTitleHeight)), tok::bg_base, ImVec2(px(8), px(5)), false);
    if (hooks.title_row != nullptr) {
        StageTimer t{"title row"};
        hooks.title_row(s);
    }
    end_area();
    { StageTimer t{"button bar"}; draw_bar_row(s, w); }
    draw_body(s, hooks, w, std::max(screen->WorkSize.y - px(kTitleHeight) - px(kBarHeight) - px(kStatusHeight), px(80)));
    begin_area("status", ImVec2(w, px(kStatusHeight)), tok::bg_base, ImVec2(px(12), px(3)), false);
    if (hooks.status_row != nullptr) {
        StageTimer t{"status row"};
        hooks.status_row(s);
    }
    end_area();

    ImGui::PopStyleVar();
    draw_window_host(s);
    ImGui::End();
    draw_tool_windows(s);
    draw_notes(s);
}

}  // namespace echo::shell
