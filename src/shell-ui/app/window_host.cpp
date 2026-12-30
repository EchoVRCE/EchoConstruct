// The one window, and the two shared dialogs that may sit on top of it: Ask and Choose. There is no way to open a
// second window: open_window() replaces the first.
#include <ui/shell_layout.hpp>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <utility>

#include <imgui_internal.h>
#include <lucide_icons.h>

#include "kit_imgui.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "typed_edit.hpp"
#include "ui_kit.hpp"

namespace echo::shell {
namespace {

constexpr float kTitleHeight = 42;
constexpr float kPad = 16;

std::vector<WindowSpec>& windows() {
    static std::vector<WindowSpec> specs;
    return specs;
}

const WindowSpec* find_window(std::string_view id) {
    const auto at = std::ranges::find_if(windows(), [&](const WindowSpec& w) { return id == w.id; });
    return at != windows().end() ? &*at : nullptr;
}

struct OpenWindow {
    const WindowSpec* spec{};
    std::string       page;
    bool              closing{};
};
OpenWindow           g_window;

struct Question {
    AskSpec               spec;
    std::string           about;       // spec.about at ask()
    std::optional<double> shown_at;    // when it was drawn first
    std::optional<double> first_shown_at;   // the same, but kept when a change makes it ask again
};
std::deque<Question> g_asks;

struct InView {
    std::string           shown;
    ImVec2                at;
    std::optional<double> since;          // when it was on screen, a frame after it was drawn
    bool                  drawn_ready{};
    std::optional<double> ready_at;       // when it was on screen as ready: only a press after this counts
    int                   frame{-2};
};
std::unordered_map<ImGuiID, InView> g_consent_buttons;
double                              g_last_consent = -1.0;

struct Chooser {
    ChooseSpec               spec;
    std::array<char, 96>     find{};
    std::string              matched_find;
    std::vector<std::size_t> matches;
};
std::optional<Chooser> g_chooser;

float g_footer_height[3]{};   // by dialog level, as drawn last
float g_notes_height[3]{};

struct DialogPlace {
    float top{};
    float height{};
    int   drawn_frame{-2};
    int   first_frame{};
};
DialogPlace g_places[3];

// Centred when it opens. After that its top stays, so opening a section moves nothing that is above it; only a dialog that
// would run off the screen goes up.
float dialog_top(DialogPlace& place, const ImGuiViewport& screen) {
    constexpr int kFramesToFindItsSize = 4;
    const int     frame = ImGui::GetFrameCount();
    if (place.drawn_frame < frame - 1) place.first_frame = frame;
    place.drawn_frame = frame;
    const float lowest = screen.WorkPos.y + screen.WorkSize.y - px(12) - place.height;
    if (frame - place.first_frame < kFramesToFindItsSize) place.top = screen.GetWorkCenter().y - place.height * 0.5f;
    place.top = std::max(std::min(place.top, lowest), screen.WorkPos.y);
    return place.top;
}

enum class Level : u8 { Window, Choose, Ask };

struct DialogLook {
    Level       level{};
    const char* title{};
    ImVec2      size;   // at 100%; height 0 fits the body
};

bool g_popup_over[3]{};   // a dropdown was open over the dialog at the end of its last frame: Esc closes that one

bool in_front(Level level) {
    return level == Level::Ask || (g_asks.empty() && (level == Level::Choose || !g_chooser));
}

// One centred dialog. True when the user closed it with the X or Esc. `over` draws the dialogs on top of this one.
template <class Body, class Footer, class Over>
bool draw_dialog(Shell& s, const DialogLook& look, bool has_footer, Body&& body, Footer&& footer, Over&& over) {
    constexpr const char* kIds[] = {"###window", "###choose", "###ask"};
    const std::size_t     level = static_cast<std::size_t>(look.level);
    const char*           id = kIds[level];
    if (!ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);

    const ImGuiViewport* screen = ImGui::GetMainViewport();
    const float          most_h = screen->WorkSize.y - px(24);
    const float          w = std::min(px(look.size.x), screen->WorkSize.x - px(24));
    const float          h = look.size.y > 0 ? std::min(px(look.size.y), most_h) : 0;
    ImGui::SetNextWindowPos(ImVec2(screen->GetWorkCenter().x, dialog_top(g_places[level], *screen)), ImGuiCond_Always, ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, most_h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(9));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, tok::bg_panel);
    ImGui::PushStyleColor(ImGuiCol_Border, tok::border_open);
    const bool open = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                                              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                                              ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    if (!open) return false;
    g_places[level].height = ImGui::GetWindowHeight();

    const bool on_top = GImGui->OpenPopupStack.Size == GImGui->BeginPopupStack.Size;
    // In the window Esc first only leaves the box being typed in; a question or a picker is closed at once.
    const bool typing = look.level == Level::Window && (ImGui::GetActiveID() != 0 || !focused_tool().empty());   // or it closes the tool in front
    bool       closed = on_top && !g_popup_over[level] && !typing && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    const float line = ImGui::GetStyle().ItemSpacing.y;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));

    const ImVec2 at = ImGui::GetCursorScreenPos();
    kit::PushFont(kit::Font::Heading);
    const ui::UserText title = ui::shown_text(look.title);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), ImVec2(at.x + px(kPad), at.y + (px(kTitleHeight) - ImGui::GetFontSize()) * 0.5f),
                              ImVec2(at.x + w - px(48), at.y + px(kTitleHeight)), at.x + w - px(48), at.x + w - px(48), title.c_str(), nullptr, nullptr);
    kit::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(at.x + w - px(34), at.y + px(9)));
    if (kit::IconButton("Close##dialog", ICON_LC_X)) closed = true;
    const auto rule = [&](float y) { ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x, y), ImVec2(at.x + w, y), tok::border); };
    rule(at.y + px(kTitleHeight));
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + px(kTitleHeight) + 1));

    const float notes_h = g_notes_height[level];
    const float footer_h = has_footer ? std::max(g_footer_height[level], px(52)) : 0;
    const float body_most = std::max(most_h - px(kTitleHeight) - notes_h - footer_h - px(4), px(60));
    if (h <= 0) ImGui::SetNextWindowSizeConstraints(ImVec2(w, px(40)), ImVec2(w, body_most));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(kPad), px(kPad)));
    ImGui::BeginChild("body", ImVec2(w, h > 0 ? h - px(kTitleHeight) - notes_h - footer_h : 0),
                      ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened | (h > 0 ? 0 : ImGuiChildFlags_AutoResizeY));
    kit::ReserveScrollbar();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), line));
    body();
    ImGui::PopStyleVar();
    ImGui::EndChild();
    if (has_footer) {
        rule(ImGui::GetCursorScreenPos().y);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(kPad), px(10)));
        ImGui::BeginChild("footer", ImVec2(w, 0), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), line));
        footer();
        ImGui::PopStyleVar();
        g_footer_height[level] = ImGui::GetWindowHeight();
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }
    // Under everything else, so a note that comes or goes covers and moves no button.
    const float notes_y = ImGui::GetCursorScreenPos().y;
    if (in_front(look.level)) layout_detail::draw_dialog_notes(s);
    g_notes_height[level] = ImGui::GetCursorScreenPos().y - notes_y;
    ImGui::PopStyleVar(2);
    over();
    g_popup_over[level] = GImGui->OpenPopupStack.Size > GImGui->BeginPopupStack.Size;
    ImGui::EndPopup();
    return closed;
}

// Puts what is drawn next against the footer's right edge.
void align_right(float width) {
    const float x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - width;
    ImGui::SetCursorPosX(std::max(x, ImGui::GetCursorPosX()));
}

// ---- Ask

// Nothing lies over it, and no other dialog blocks it.
bool in_view(const ImRect& item) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    ImGuiWindow *top = nullptr, *under_moving = nullptr;
    ImGui::FindHoveredWindowEx(item.GetCenter(), true, &top, &under_moving);
    return top != nullptr && top->RootWindow == window->RootWindow && window->ClipRect.Contains(item.GetCenter())
           && ImGui::IsWindowContentHoverable(window);
}

// Closes the first question when what it asks about has changed. Asked again, it keeps its turn.
void drop_changed(Shell& s) {
    Question& front = g_asks.front();
    if (!front.spec.about || front.spec.about(s) == front.about) return;
    const AskSpec changed = std::move(front.spec);
    const std::optional<double> first_shown_at = front.first_shown_at;
    g_asks.pop_front();
    const std::size_t others = g_asks.size();
    if (changed.on_changed) changed.on_changed(s);
    if (g_asks.size() <= others) return;
    Question again = std::move(g_asks.back());
    g_asks.pop_back();
    again.spec.text = "Something changed, so this is asked again.\n" + again.spec.text;
    again.first_shown_at = first_shown_at;
    g_asks.push_front(std::move(again));
}

void draw_ask(Shell& s) {
    if (!g_asks.empty()) drop_changed(s);
    if (g_asks.empty()) return;
    enum class Answer : u8 { None, Yes, No, Cancel } answer = Answer::None;
    AskSpec&               ask = g_asks.front().spec;
    std::optional<double>& shown_at = g_asks.front().shown_at;
    std::optional<Consent> consent;
    const ImGuiContext&    context = *ImGui::GetCurrentContext();
    const bool             enter_is_yes = !ask.danger && !ask.on_consent;
    // An Enter pressed before the question was on screen was meant for something else; on a focused button it is that button's.
    const bool on_button = context.NavCursorVisible && context.NavId != 0 && context.ActiveId == 0;
    const bool enter = enter_is_yes && shown_at && !on_button
                       && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
    if (!shown_at) shown_at = ImGui::GetTime();
    // These questions come up unasked, over whatever the user is doing: a key or click of the first moment was meant for
    // that. Counted from the first showing, so a question that keeps changing under the user can't hold off a no.
    std::optional<double>& first_shown_at = g_asks.front().first_shown_at;
    if (!first_shown_at) {
        first_shown_at = shown_at;
        if (ask.on_consent) ImGui::SetNavCursorVisible(false);   // else Space in the user's text presses a button here
    }
    const bool stray = ask.on_consent && ImGui::GetTime() - *first_shown_at < kConsentDelay;

    const auto body = [&] {
        if (!ask.text.empty()) kit::TextWrapped(ui::shown_text(ask.text));
        if (!ask.name) return;
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        text_field(kit::label("##name"), *ask.name);
    };
    const auto footer = [&] {
        const ui::UserText yes = ui::shown_text(ask.yes);
        const ui::UserText no = ui::shown_text(ask.no);
        const kit::Kind    kind = ask.danger ? kit::Kind::Danger : kit::Kind::Primary;
        align_right(kit::ButtonWidth(no.c_str()) + px(8) + kit::ButtonWidth(yes.c_str(), kind));
        ImGui::PushID("no");
        // The press is enough for a consent question: a change between press and release can move the button away.
        const bool said_no = kit::Button(no) || (ask.on_consent && ImGui::IsItemClicked());
        if (said_no && !stray) answer = Answer::No;
        ImGui::PopID();
        ImGui::SameLine();
        ImGui::PushID("yes");
        if (ask.on_consent) consent = ConsentButton(yes, kind, ask.title + "\n" + ask.text + "\n" + g_asks.front().about);
        if (consent || (!ask.on_consent && kit::Button(yes, kind)) || enter) answer = Answer::Yes;
        if (enter_is_yes && !ask.name) ImGui::SetItemDefaultFocus();
        ImGui::PopID();
    };
    if (draw_dialog(s, {Level::Ask, ask.title.c_str(), ImVec2(420, 0)}, true, body, footer, [] {}) && !stray) answer = Answer::Cancel;

    if (answer == Answer::None) return;
    if (answer == Answer::Yes && ask.name && ask.refuse) {
        const std::string why = ask.refuse(s, *ask.name);
        if (!why.empty()) return refuse_field(why);
    }
    const AskSpec done = std::move(ask);   // its answer may ask again
    g_asks.pop_front();
    if (consent) done.on_consent(s, *consent);
    if (answer == Answer::Yes && done.on_yes) done.on_yes(s, done.name.value_or(""));
    if (answer == Answer::No && done.on_no) done.on_no(s);
    if (answer == Answer::Cancel && done.on_cancel) done.on_cancel(s);
}

// ---- Choose

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool contains(std::string_view text, std::string_view word) {
    return !std::ranges::search(text, word, [](char a, char b) { return lower(a) == lower(b); }).empty();
}

// Every word typed is somewhere in the row's name or place.
bool matches(const ChooseRow& row, std::string_view find) {
    while (!find.empty()) {
        const std::string_view word = find.substr(0, find.find(' '));
        if (!word.empty() && !contains(row.name, word) && !contains(row.where, word)) return false;
        find.remove_prefix(std::min(word.size() + 1, find.size()));
    }
    return true;
}

void find_matches(Chooser& c) {
    c.matched_find = c.find.data();
    c.matches.clear();
    for (std::size_t i = 0; i < c.spec.rows.size(); ++i) {
        if (matches(c.spec.rows[i], c.matched_find)) c.matches.push_back(i);
    }
}

void draw_name(const std::string& name, ImVec2 at, float right, ImU32 colour) {
    const ui::UserText shown = ui::shown_text(name.c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), at, ImVec2(right, at.y + ImGui::GetFontSize() + px(2)), right, right, shown.c_str(), nullptr, nullptr);
    ImGui::PopStyleColor();
}

bool draw_choose_row(Shell& s, const Chooser& c, const ChooseRow& row) {
    const float  h = px(28);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float  preview_w = c.spec.preview != nullptr ? px(30) : 0;
    const float  right = at.x + ImGui::GetContentRegionAvail().x;
    ImGui::SetNextItemAllowOverlap();
    const bool picked = ImGui::Selectable("##row", false, ImGuiSelectableFlags_NoAutoClosePopups, ImVec2(0, h));
    float       x = at.x + px(8);
    const float text_y = at.y + (h - ImGui::GetFontSize()) * 0.5f;
    if (row.icon != nullptr) {
        ImGui::GetWindowDrawList()->AddText(ImVec2(x, text_y), tok::text_dim, row.icon);
        x += px(24);
    }
    const float where_w = row.where.empty() ? 0 : std::min(ImGui::CalcTextSize(row.where.c_str()).x + px(12), (right - x) * 0.4f);
    draw_name(row.name, ImVec2(x, text_y), right - preview_w - where_w, tok::text);
    if (where_w > 0) draw_name(row.where, ImVec2(right - preview_w - where_w + px(6), text_y), right - preview_w, tok::text_dim);
    if (preview_w > 0) {
        ImGui::SameLine();
        ImGui::SetCursorScreenPos(ImVec2(right - px(28), at.y + px(2)));
        if (kit::IconButton("Listen##preview", ICON_LC_PLAY)) c.spec.preview(s, row.key);
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + h));
        ImGui::Dummy(ImVec2(0, 0));
    }
    return picked;
}

bool draw_choose_tile(Shell& s, const Chooser& c, const ChooseRow& row, ImVec2 size) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool   picked = ImGui::InvisibleButton("##tile", size);
    const float  picture_h = size.y - px(24);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    if (ImGui::IsItemHovered()) {
        draw->AddRectFilled(at, at + size, tok::bg_hover, px(5));
        kit::SetTooltip(ui::shown_text(row.name.c_str()));
    }
    ImGui::RenderNavCursor(ImRect(at, at + size), ImGui::GetItemID());
    draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + picture_h), tok::bg_raised, px(5));
    if (const ImTextureID picture = c.spec.picture(s, row.key)) {
        const float side = std::min(size.x, picture_h);
        const ImVec2 corner(at.x + (size.x - side) * 0.5f, at.y + (picture_h - side) * 0.5f);
        draw->AddImageRounded(picture, corner, corner + ImVec2(side, side), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, px(5));
    }
    draw_name(row.name, ImVec2(at.x + px(3), at.y + picture_h + px(4)), at.x + size.x - px(3), tok::text_2);
    return picked;
}

void draw_choose(Shell& s) {
    if (!g_chooser) return draw_ask(s);
    Chooser&           c = *g_chooser;
    std::optional<u64> picked;
    bool               browse = false;

    const auto body = [&] {
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-FLT_MIN);
        kit::SearchField("##find", c.find.data(), c.find.size(), "Find");
        if (c.matched_find != c.find.data()) find_matches(c);
        if (c.matches.empty()) kit::TextDisabled(c.spec.rows.empty() ? ui::shown_text(c.spec.empty) : ui::UserText("Nothing found. Try another word."));
        ImGui::BeginChild("rows", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        const float  room = ImGui::GetContentRegionAvail().x;
        const ImVec2 tile(px(104), px(100));
        const float  gap = px(8);
        const int    columns = c.spec.picture != nullptr ? std::max(static_cast<int>((room + gap) / (tile.x + gap)), 1) : 1;
        const int    count = static_cast<int>(c.matches.size());
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, c.spec.picture != nullptr ? gap : 0));
        ImGuiListClipper clip;
        clip.Begin((count + columns - 1) / columns, c.spec.picture != nullptr ? tile.y + gap : px(28));
        while (clip.Step()) {
            for (int line = clip.DisplayStart; line < clip.DisplayEnd; ++line) {
                for (int i = line * columns; i < std::min((line + 1) * columns, count); ++i) {
                    const ChooseRow& row = c.spec.rows[c.matches[static_cast<std::size_t>(i)]];
                    ImGui::PushID(i);
                    if (i > line * columns) ImGui::SameLine();
                    if (c.spec.picture != nullptr ? draw_choose_tile(s, c, row, tile) : draw_choose_row(s, c, row)) picked = row.key;
                    ImGui::PopID();
                }
            }
        }
        ImGui::PopStyleVar();
        ImGui::EndChild();
    };
    const auto footer = [&] { browse = kit::Button(ui::shown_text(c.spec.browse)); };
    const bool closed = draw_dialog(s, {Level::Choose, c.spec.title.c_str(), ImVec2(560, 520)}, !c.spec.browse.empty(), body, footer, [&] { draw_ask(s); });

    if (!closed && !picked && !browse) return;
    const ChooseSpec done = std::move(c.spec);   // its answer may open another picker
    g_chooser.reset();
    if (picked && done.on_pick) done.on_pick(s, *picked);
    else if (browse && done.on_browse) done.on_browse(s);
}

}  // namespace

WindowRegistration::WindowRegistration(const WindowSpec& spec) { windows().push_back(spec); }

void open_window(Shell& s, std::string_view id, std::string_view page) {
    if (layout_detail::has_tool(id)) return open_tool(s, id, page);
    const WindowSpec* spec = find_window(id);
    if (spec == nullptr) return log(s, LogLevel::Error, "The window \"" + std::string(id) + "\" is not in this build.");
    g_window = {spec, std::string(page), false};
}

void close_window(Shell&) {
    if (layout_detail::drawing_tool()) layout_detail::close_drawn_tool();
    else g_window.closing = g_window.spec != nullptr;
}

bool window_is_open(std::string_view id) {
    return (g_window.spec != nullptr && !g_window.closing && (id.empty() || id == g_window.spec->id)) || tool_is_open(id);
}

static std::string& page_shown() { return layout_detail::drawing_tool() ? layout_detail::drawn_tool_page() : g_window.page; }

std::string_view window_page() { return page_shown(); }
void             set_window_page(std::string_view page) { page_shown() = std::string(page); }

bool dialog_is_open() { return g_window.spec != nullptr || !g_asks.empty() || g_chooser.has_value(); }

bool question_is_open() { return !g_asks.empty() || g_chooser.has_value(); }

std::optional<Consent> ConsentButton(const ui::UserText& label, kit::Kind kind, std::string_view shown, const ui::UserText& why_not) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImRect item(at, at + ImVec2(kit::ButtonWidth(label.c_str(), kind), px(kit::size::button_h)));
    const double now = ImGui::GetTime();
    const int    frame = ImGui::GetFrameCount();
    InView&      seen = g_consent_buttons[ImGui::GetID(label.c_str())];
    const bool   moved = std::abs(seen.at.x - at.x) + std::abs(seen.at.y - at.y) > px(2);
    const bool   answered = seen.since && g_last_consent >= *seen.since;
    if (seen.frame != frame - 1 || seen.shown != shown || moved || answered || !in_view(item)) seen = {.shown = std::string(shown), .at = at};
    else if (!seen.since) seen.since = now;
    seen.frame = frame;

    const bool ready = seen.since && now - *seen.since >= kConsentDelay;
    // ImGui stamps a press with the frame that reads it. One made during a slow frame, before the button showed as ready,
    // is read by the next frame or still waits in the queue, so neither may count.
    if (seen.drawn_ready && !seen.ready_at && GImGui->InputEventsQueue.empty()) seen.ready_at = now;
    seen.drawn_ready = ready;
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    const ui::UserText wait = ready ? ui::UserText(nullptr) : ui::UserText("Read it first.");
    const bool         pressed = kit::Button(label, kind, kit::Size::Md, nullptr, why_not.is_null() ? wait : why_not);
    ImGui::PopItemFlag();
    if (!pressed || !seen.ready_at || !ImGui::IsMouseReleased(ImGuiMouseButton_Left)
        || ImGui::GetIO().MouseClickedTime[ImGuiMouseButton_Left] <= *seen.ready_at)
        return std::nullopt;
    g_last_consent = now;
    return Consent{};
}

void ask(Shell& s, AskSpec spec) {
    std::string about = spec.about ? spec.about(s) : std::string();
    g_asks.push_back({std::move(spec), std::move(about), std::nullopt});
}

void choose(Shell&, ChooseSpec spec) {
    g_chooser.emplace();
    g_chooser->spec = std::move(spec);
    find_matches(*g_chooser);
}

void draw_window_host(Shell& s) {
    // A value still being typed is kept: its box is drawn until the frame after finish_typing() ended the edit.
    static bool ending_edit = false;
    if (g_window.closing) {
        const bool typing = kit::finish_typing();
        if (!typing && !std::exchange(ending_edit, false)) g_window = {};
        ending_edit = ending_edit || typing;
    }
    if (g_window.spec == nullptr) return draw_choose(s);

    const WindowSpec spec = *g_window.spec;   // the body may open another window
    const auto body = [&] {
        if (spec.body != nullptr) spec.body(s);
    };
    const auto footer = [&] { spec.footer(s); };
    const ImVec2 size = spec.size_now != nullptr ? spec.size_now(s) : spec.size;
    if (draw_dialog(s, {Level::Window, spec.title, size}, spec.footer != nullptr, body, footer, [&] {
        layout_detail::draw_tools_over_window(s);
        draw_choose(s);
    })) close_window(s);
}

namespace layout_detail {

const WindowSpec* window_spec(std::string_view id) { return find_window(id); }
bool              big_window_is_open() { return g_window.spec != nullptr && !g_window.closing; }

void window_problems(std::vector<std::string>& out) {
    const std::vector<WindowSpec>& all = windows();
    for (std::size_t i = 0; i < all.size(); ++i) {
        for (std::size_t j = i + 1; j < all.size(); ++j) {
            if (std::strcmp(all[i].id, all[j].id) == 0) out.push_back(std::string("two windows are called ") + all[i].id);
        }
    }
}

}  // namespace layout_detail

}  // namespace echo::shell
