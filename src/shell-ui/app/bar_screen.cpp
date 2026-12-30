// The Screen page: its bar and its registration, and the texts Details shows for a clicked screen (ux6_parts.hpp). The
// page itself is drawn by screens_page.cpp.
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>

#include <lucide_icons.h>

#include <ui/session.hpp>

#include "gizmo_overlay.hpp"
#include "panels.hpp"
#include "screens_page.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

constexpr const char* kPage = "screen";

ActorId actor_of(u64 key) { return static_cast<ActorId>(static_cast<u32>(key)); }
u64     key_of(ActorId actor) { return static_cast<u64>(static_cast<u32>(actor)); }

std::string page_title(Shell& s, u64 key) {
    if (!s.session().is_open() || model::find_actor(s.session().document(), actor_of(key)) == nullptr) return {};
    const std::string name = screen_name(s, actor_of(key), 0);
    return name.empty() ? std::string("Screen") : name;
}

std::string menu_title(Shell& s, u64 canvas) { return s.session().is_open() ? screen_name(s, std::nullopt, canvas) : std::string(); }

const WorkspaceRegistration kScreenPage{{.id = kPage, .icon = ICON_LC_MONITOR, .bar = Bar::Screen, .title = page_title,
                                         .left = [](Shell& s, u64 key) { screen_page_left(s, actor_of(key)); },
                                         .centre = [](Shell& s, u64 key) { screen_page_centre(s, actor_of(key)); },
                                         .details = [](Shell& s, u64 key) { screen_page_details(s, actor_of(key)); },
                                         .left_name = "Screens and their parts", .details_name = "Settings of the part"}};
const WorkspaceRegistration kMenuPage{{.id = "menu_screen", .icon = ICON_LC_MONITOR, .bar = Bar::Screen, .title = menu_title,
                                       .left = menu_page_left, .centre = menu_page_centre, .details = menu_page_details,
                                       .left_name = "Screens and their parts", .details_name = "Settings of the part"}};

// The window beside the map: the same page, and while none is open the list of screens.
const ToolWindowRegistration kScreensWindow{{.id = "screens", .title = "Screens", .icon = ICON_LC_MONITOR, .group = kToolsEdit, .order = 2, .size = {1080, 700},
                                              .least = {480, 320}, .body = draw_all_screens, .workspace = kPage}};

const char* locked(const Shell&) { return screen_page_locked(); }
const char* needs_element(const Shell&) { return screen_page_needs_element(); }
const char* needs_button(const Shell&) { return screen_page_needs_button(); }

void order_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.label = "Bring to front", .run = [](Shell& s) { screen_page_order(s, ScreenOrder::Front); }});
    out.push_back({.label = "Bring forward", .run = [](Shell& s) { screen_page_order(s, ScreenOrder::Forward); }});
    out.push_back({.label = "Send backward", .run = [](Shell& s) { screen_page_order(s, ScreenOrder::Backward); }});
    out.push_back({.label = "Send to back", .run = [](Shell& s) { screen_page_order(s, ScreenOrder::Back); }});
}

void align_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.label = "Left", .run = [](Shell& s) { screen_page_align(s, 0.f, {}); }});
    out.push_back({.label = "Centre", .run = [](Shell& s) { screen_page_align(s, 0.5f, {}); }});
    out.push_back({.label = "Right", .run = [](Shell& s) { screen_page_align(s, 1.f, {}); }});
    out.push_back({});
    out.push_back({.label = "Top", .run = [](Shell& s) { screen_page_align(s, {}, 0.f); }});
    out.push_back({.label = "Middle", .run = [](Shell& s) { screen_page_align(s, {}, 0.5f); }});
    out.push_back({.label = "Bottom", .run = [](Shell& s) { screen_page_align(s, {}, 1.f); }});
}

// A screen keeps the shape it was made with, so another shape is another screen.
void shape_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.label = "This screen: " + screen_page_size()});
    out.push_back({.icon = ICON_LC_PLUS, .label = "New screen in another shape...", .run = [](Shell& s) { screens_page_new_screen(s); }});
}

const BarRegistration kText{{.id = "bar.screen.text", .bar = Bar::Screen, .group = 0, .order = 1, .icon = ICON_LC_TYPE, .label = "Text",
                             .run = screen_page_add_text, .unavailable = locked}};
const BarRegistration kPicture{{.id = "bar.screen.picture", .bar = Bar::Screen, .group = 0, .order = 2, .icon = ICON_LC_IMAGE, .label = "Picture",
                                .run = screen_page_add_picture, .unavailable = locked}};
const BarRegistration kPanel{{.id = "bar.screen.panel", .bar = Bar::Screen, .group = 0, .order = 3, .icon = ICON_LC_SQUARE, .label = "Panel",
                              .run = screen_page_add_panel, .unavailable = locked}};
const BarRegistration kButton{{.id = "bar.screen.button", .bar = Bar::Screen, .group = 0, .order = 4, .icon = ICON_LC_SQUARE_MOUSE_POINTER, .label = "Button",
                               .run = screen_page_add_button, .unavailable = needs_button}};
const BarRegistration kDuplicate{{.id = "bar.screen.duplicate", .bar = Bar::Screen, .group = 1, .order = 1, .icon = ICON_LC_COPY, .label = "Duplicate",
                                  .run = screen_page_duplicate, .unavailable = needs_element}};
const BarRegistration kDelete{{.id = "bar.screen.delete", .bar = Bar::Screen, .group = 1, .order = 2, .icon = ICON_LC_TRASH_2, .label = "Delete",
                               .run = screen_page_delete, .unavailable = needs_element}};
const BarRegistration kOrder{{.id = "bar.screen.order", .bar = Bar::Screen, .group = 1, .order = 3, .icon = ICON_LC_LAYERS, .label = "Order",
                              .entries = order_entries, .unavailable = needs_element}};
const BarRegistration kAlign{{.id = "bar.screen.align", .bar = Bar::Screen, .group = 1, .order = 4, .icon = ICON_LC_ALIGN_CENTER_VERTICAL, .label = "Align",
                              .entries = align_entries, .unavailable = needs_element}};
const BarRegistration kShape{{.id = "bar.screen.shape", .bar = Bar::Screen, .group = 2, .order = 1, .icon = ICON_LC_MONITOR, .label = "Screen shape",
                              .entries = shape_entries}};
const BarRegistration kFit{{.id = "bar.screen.fit", .bar = Bar::Screen, .group = 2, .order = 2, .icon = ICON_LC_MAXIMIZE, .label = "Fit in window",
                            .run = [](Shell&) { screen_page_fit(); }}};

}  // namespace

void draw_screen_texts(Shell& s, ActorId screen) {
    const std::optional<ScreenTarget> target = screen_target(s, screen);
    if (target && kit::IconButton("Open on the Screens page##screens_page", ICON_LC_MONITOR, "tool.screens_page", false))
        screens_page_open(s, target->canvas, target->actor, target->row);
    if (!target) {
        kit::TextWrapped("The game adds this screen while you play, so it can't be changed here.");
        return;
    }
    if (target->shared) kit::TextWrapped(kit::format("This is a copy of the screen on %s. A change here shows on every copy.", target->name.c_str()));
    if (screen_lacks_pictures(s, screen)) kit::TextWrapped("Some of its pictures aren't in your copy of the game. They show as a pink pattern.");
    const std::vector<ScreenPageRef> pages = screen_pages(s, target->actor, target->row);
    if (const std::optional<ScreenPageRef> page = screen_page_choice(pages, target->actor, target->row)) show_screen_page(page->actor, page->row);
    for (const ui::ScreenEntry& e : screen_catalog().level)
        if (e.actor == target->actor && e.actor_row == target->actor_row && !e.note().empty()) kit::TextWrapped(kit::format("%s", e.note().c_str()));
    int shown = 0;
    if (!target->editable) kit::BeginDisabled(true, "why.screen.not_editable");
    for (const ScreenPart& part : screen_parts(s, *target)) {
        if (!part.text || part.hidden) continue;
        const std::string label = "Text " + std::to_string(++shown);
        std::string       text = *part.text;
        ImGui::PushID(shown);
        const bool set = text_field(kit::label(label.c_str()), text);
        draw_script_writes(s, target->actor, target->actor_row, part.element, false);
        ImGui::PopID();
        if (!set) continue;
        if (text.size() > part.text_room) {
            refuse_field("That's too long for this text box.");
        } else if (const Status done = set_screen_text(s, *target, part.element, text); !done.ok() && !done.diagnostics().empty()) {
            message(s, done.diagnostics().front().message);
        }
        break;   // the edit replaced the canvas the other texts were read from
    }
    if (!target->editable) kit::EndDisabled();
    if (shown == 0) kit::TextDisabled("No text on this page.");
    if (kit::Button("Edit screen")) open_workspace(s, kPage, key_of(target->actor));
}

}  // namespace echo::shell
