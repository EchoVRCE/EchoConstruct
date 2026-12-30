// consent_tests: only a deliberate click on what is on screen says yes to the assistant or to a publish, and a waiting
// export belongs to the map it was asked for. The real question dialog and approval code, driven without a window.
// menus: a menu with greyed rows keeps its width while it is open, and the first click in it counts.
#include <windows.h>

#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

#include <imgui.h>
#include <imgui_internal.h>

#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>
#include <ui/play_job.hpp>
#include <ui/shell_layout.hpp>

#include "../src/shell-ui/app/add_catalog.hpp"
#include "../src/shell-ui/app/agent/agent_panel.hpp"
#include "../src/shell-ui/app/agent/bridge.hpp"
#include "../src/shell-ui/app/agent/content.hpp"
#include "../src/shell-ui/app/agent/framed_view.hpp"
#include "../src/shell-ui/app/agent/script_graphs.hpp"
#include "../src/shell-ui/app/kit_imgui.hpp"
#include "../src/shell-ui/app/shell.hpp"
#include "../src/shell-ui/app/ui_kit.hpp"
#include "../src/shell-ui/app/waiting_job.hpp"

using namespace echo;
namespace fs = std::filesystem;

// What the question and approval code needs from the rest of the app, with no map open.
namespace echo::shell {
void log(Shell&, LogLevel, std::string, std::string_view) {}
u64  intent_frame() { return 0; }
bool new_layout() { return true; }
void message(Shell&, std::string_view, std::string_view, void (*)(Shell&)) {}
// No tool window is in this program.
void open_tool(Shell&, std::string_view, std::string_view) {}
bool tool_is_open(std::string_view) { return false; }
std::string_view focused_tool() { return {}; }
namespace layout_detail {
void         draw_tools_over_window(Shell&) {}
bool         has_tool(std::string_view) { return false; }
bool         drawing_tool() { return false; }
std::string& drawn_tool_page() { static std::string none; return none; }
void         close_drawn_tool() {}
void         draw_dialog_notes(Shell&) {}
}  // namespace layout_detail
}  // namespace echo::shell
namespace echo::agent {
std::deque<ActivityLine>   Bridge::activity() const { return {}; }
std::optional<FramedView>  take_framed_view() { return std::nullopt; }
std::vector<UncheckedPart> unchecked_for(const ui::EditorController&, const std::string&) { return {}; }
Json                       unchecked_warnings(std::span<const UncheckedPart>) { return Json::array(); }
std::vector<std::string>   unchecked_lines(std::span<const UncheckedPart>) { return {}; }
std::string                script_map_name(const ui::EditorController&) { return "arena"; }
}  // namespace echo::agent

namespace {
int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

// The dialogs only pass the Shell on; nothing here reads it.
alignas(shell::Shell) std::byte g_shell[sizeof(shell::Shell)];
shell::Shell& s = reinterpret_cast<shell::Shell&>(g_shell);

agent::ApprovalQueue* g_queue = nullptr;

void frame(float seconds = 1.f / 60.f) {
    ImGui::GetIO().DeltaTime = seconds;
    ImGui::GetIO().DisplaySize = ImVec2(1280, 720);
    ImGui::NewFrame();
    if (g_queue != nullptr) agent::ask_agent_approvals(s, *g_queue);
    shell::draw_window_host(s);
    ImGui::Render();
}

void wait(double seconds) {
    for (int i = 0; i < static_cast<int>(seconds * 60.0) + 1; ++i) frame();
}

void press(ImGuiKey key) {
    ImGui::GetIO().AddKeyEvent(key, true);
    frame();
    ImGui::GetIO().AddKeyEvent(key, false);
    frame();
}

void click() {
    ImGui::GetIO().AddMouseButtonEvent(0, true);
    frame();
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    frame();
}

// The yes button is at the right end of the question's footer.
void point_at_yes() {
    if (ImGui::GetCurrentContext()->OpenPopupStack.empty()) return;   // already answered: the check after it says so
    const ImGuiWindow* question = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
    ImGui::GetIO().AddMousePosEvent(question->Pos.x + question->Size.x - 36.f, question->Pos.y + question->Size.y - 26.f);
    frame();
}

u32 request(agent::ApprovalQueue& queue, const char* session) {
    return queue.enqueue({.session = session, .client = session, .map = "arena", .kind = agent::InstallKind::NewProject}).ticket;
}

void enter_never_approves() {
    agent::ApprovalQueue queue;
    g_queue = &queue;
    const u32 ticket = request(queue, "one");
    press(ImGuiKey_Enter);
    wait(0.6);
    press(ImGuiKey_Enter);
    check(queue.state(ticket) == agent::ApprovalState::Awaiting, "Enter doesn't approve the assistant's request, in its first frame or later");
    queue.withdraw(ticket, "one");
    wait(0.1);

    // Each number of steps gets its own request, because the key may land on Not now.
    bool approved = false;
    for (const bool backwards : {false, true}) {
        for (int steps = 1; steps <= 4; ++steps) {
            const u32 next = request(queue, "one");
            wait(0.6);
            ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, backwards);
            for (int i = 0; i < steps; ++i) press(ImGuiKey_Tab);
            ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
            press(ImGuiKey_Space);
            press(ImGuiKey_Enter);
            approved |= queue.state(next) == agent::ApprovalState::Approved;
            queue.withdraw(next, "one");
            wait(0.1);
        }
    }
    check(!approved, "Tab with Space or Enter on any button of the question doesn't approve it either");
    wait(0.1);
    g_queue = nullptr;

    bool yes = false, no = false;
    shell::ask(s, {.title = "Leave the page?", .on_yes = [&](shell::Shell&, const std::string&) { yes = true; }, .on_no = [&](shell::Shell&) { no = true; }});
    press(ImGuiKey_Enter);
    check(!yes, "an Enter pressed before a question was on screen doesn't answer it");
    press(ImGuiKey_Enter);
    check(yes && !no, "Enter still says yes to the user's own question");
}

void one_click_answers_one_request() {
    agent::ApprovalQueue queue;
    g_queue = &queue;
    const u32 first = request(queue, "one"), second = request(queue, "two");
    wait(0.1);
    point_at_yes();
    click();
    check(queue.state(first) == agent::ApprovalState::Awaiting, "a click in the first moment of the question doesn't count");
    wait(0.6);
    click();
    click();
    check(queue.state(first) == agent::ApprovalState::Approved && queue.state(second) == agent::ApprovalState::Awaiting,
          "a double-click with two requests waiting approves only the first");
    wait(0.6);
    point_at_yes();
    click();
    check(queue.state(second) == agent::ApprovalState::Approved, "the second is approved by its own click");
    g_queue = nullptr;

    agent::ApprovalQueue after_restart;
    g_queue = &after_restart;
    const u32 again = request(after_restart, "one");
    wait(0.6);
    check(shell::question_is_open(), "a request made after the assistant was switched off and on is shown");
    point_at_yes();
    click();
    check(after_restart.state(again) == agent::ApprovalState::Approved, "and can be approved");
    g_queue = nullptr;
}

std::string g_channel;
std::string g_sent;

void ask_to_publish(shell::Shell& sh) {
    shell::ask(sh, {.title = "Publish it like this?", .text = "Channel: " + g_channel, .yes = "Publish",
                    .on_consent = [channel = g_channel](shell::Shell&, const shell::Consent&) { g_sent = channel; },
                    .about = [](shell::Shell&) { return g_channel; }, .on_changed = ask_to_publish});
}

void yes_belongs_to_what_was_shown() {
    g_channel = "test";
    ask_to_publish(s);
    wait(0.6);
    point_at_yes();
    ImGui::GetIO().AddMouseButtonEvent(0, true);
    frame();
    g_channel = "main";   // the assistant changes the channel while the button is held
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    frame();
    click();
    check(g_sent.empty() && shell::question_is_open(), "a yes for a channel that changed since publishes nothing and is asked again");
    wait(0.6);
    point_at_yes();
    click();
    check(g_sent == "main" && !shell::question_is_open(), "the yes to the new question sends the new channel");
}

void slow_frame_is_not_a_yes() {
    g_sent.clear();
    g_channel = "test";
    ask_to_publish(s);
    wait(0.1);
    g_channel = "beta";   // from here on the text keeps its height, so the button stays under the mouse
    wait(0.6);
    point_at_yes();
    g_channel = "main";
    frame();
    frame();   // on screen, not ready yet
    ImGui::GetIO().AddMouseButtonEvent(0, true);
    frame(0.8f);
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    frame();
    check(g_sent.empty() && shell::question_is_open(), "a click made during a slow frame, before the button showed as ready, isn't a yes");
    wait(0.6);
    click();
    check(g_sent == "main", "a click made after that is");
}

ui::EditorController* g_map = nullptr;

void ask_to_publish_map(shell::Shell& sh) {
    shell::ask(sh, {.title = "Publish it like this?", .text = "The open map", .yes = "Publish",
                    .on_consent = [](shell::Shell&, const shell::Consent&) { g_sent = "map"; },
                    .about = [](shell::Shell&) {
                        ui::JobRequest request;
                        request.kind = ui::JobKind::Export;
                        return std::to_string(ui::inputs_mark(ui::play_inputs(*g_map, request)));
                    },
                    .on_changed = ask_to_publish_map});
}

// Neither edit touches the level's objects, so neither moves edit_revision.
void yes_covers_scripts_and_project_settings() {
    ui::EditorController map;
    g_map = &map;
    g_sent.clear();
    ask_to_publish_map(s);
    wait(0.6);
    point_at_yes();
    map.session().graphs()->set("door", std::make_shared<const script::AuthoredGraph>());
    click();
    check(g_sent.empty() && shell::question_is_open(), "a script changed while the publish question is open: asked again");
    wait(0.6);
    point_at_yes();
    map.session().set_export_targets({.pc = true, .quest = false});
    click();
    check(g_sent.empty() && shell::question_is_open(), "the same for the project's export settings");
    wait(0.6);
    point_at_yes();
    click();
    check(g_sent == "map", "with nothing changed the yes counts");
    g_map = nullptr;
}

int g_changes = 0;

void ask_about_moving_target(shell::Shell& sh) {
    shell::ask(sh, {.title = "Publish it like this?", .text = "Change " + std::to_string(g_changes), .yes = "Publish", .no = "Not now",
                    .on_consent = [](shell::Shell&, const shell::Consent&) {},
                    .about = [](shell::Shell&) { return std::to_string(++g_changes); }, .on_changed = ask_about_moving_target});
}

void no_always_works() {
    ask_about_moving_target(s);
    wait(0.2);
    press(ImGuiKey_Escape);
    check(shell::question_is_open(), "Escape in the first moment was meant for what the user was doing and answers nothing");
    wait(0.4);
    press(ImGuiKey_Escape);
    check(!shell::question_is_open(), "Escape closes a question whose text changes on every frame");
    ask_about_moving_target(s);
    wait(0.5);
    const ImGuiWindow* question = ImGui::GetCurrentContext()->OpenPopupStack.back().Window;
    const float        yes_left = question->Pos.x + question->Size.x - 16.f - shell::kit::ButtonWidth("Publish", shell::kit::Kind::Primary);
    ImGui::GetIO().AddMousePosEvent(yes_left - 8.f - shell::kit::ButtonWidth("Not now") * 0.5f, question->Pos.y + question->Size.y - 26.f);
    frame();
    click();
    check(!shell::question_is_open(), "and so does Not now");
}

void waiting_export_keeps_its_map() {
    using shell::WaitingStep;
    const std::optional<shell::WaitingJob> job = shell::WaitingJob{.kind = ui::JobKind::Export, .output = "arena.kfclvl", .map = 7};
    check(shell::next_step(job, true, 7) == WaitingStep::Wait && shell::next_step(job, false, 7) == WaitingStep::Start
              && shell::next_step(job, false, 8) == WaitingStep::OtherMap && shell::next_step(job, true, 8) == WaitingStep::OtherMap,
          "a waiting export starts only while the map it was asked for is open");
}

// The right-click menu with the Add menu's real rows, drawn through the kit, and one submenu for each way to grey a row.
namespace menus {
namespace kit = shell::kit;

std::map<std::string, ImVec2> g_rows;   // a point on each row, as last drawn
int                           g_capture_points = 0;

kit::EnabledIf greyed() { return kit::enabled_unless(ui::shown_text("A reason much longer than the row it belongs to, so that it would show if it counted.")); }

struct GreyedForm {
    const char* name;
    void (*draw)();
};
const GreyedForm kGreyedForms[] = {
    {"Row", [] { kit::MenuItem(kit::label("Greyed"), nullptr, false, greyed()); }},
    {"Kit row", [] { kit::MenuItem(ui::shown_text("Greyed"), ui::shown_text("Ctrl+G"), false, greyed(), kit::Tone::Error); }},
    {"Choice", [] { kit::Selectable(kit::label("Greyed"), false, greyed()); }},
    {"Submenu", [] { if (kit::BeginMenu(kit::label("Greyed"), greyed())) ImGui::EndMenu(); }},
    {"Scope", [] {
        kit::BeginDisabled(true, "why.menu.select_first");
        ImGui::MenuItem("Greyed");
        ImGui::MenuItem("Greyed too");
        kit::EndDisabled();
    }},
};

bool begin_menu(const char* name) {
    if (kit::BeginMenu(kit::label(name))) return true;
    g_rows[name] = ImGui::GetItemRectMin() + ImVec2(20.f, 6.f);
    return false;
}

void draw_add_category(std::string_view category) {
    for (const shell::AddEntry& row : shell::kAddCatalog) {
        if (row.category != category) continue;
        if (row.kind == shell::AddKind::Submenu) {
            if (begin_menu(row.label)) ImGui::EndMenu();
            continue;
        }
        const bool off = row.id == shell::AddItem::TrackPoint || row.id == shell::AddItem::Goal;
        const bool picked = kit::MenuItem(ui::shown_text(row.label), nullptr, false, off ? greyed() : kit::EnabledIf{});
        g_rows[row.label] = ImGui::GetItemRectMin() + ImVec2(20.f, 6.f);
        g_capture_points += picked && row.id == shell::AddItem::CapturePoint;
    }
}

std::set<std::string> add_categories() {
    std::set<std::string> names;
    for (const shell::AddEntry& row : shell::kAddCatalog) names.insert(row.category);
    return names;
}

void draw() {
    if (!ImGui::BeginPopup("##right_click")) return;
    if (begin_menu("Add")) {
        for (const std::string& category : add_categories()) {
            if (!begin_menu(category.c_str())) continue;
            draw_add_category(category);
            ImGui::EndMenu();
        }
        for (const GreyedForm& form : kGreyedForms) {
            if (!begin_menu(form.name)) continue;
            ImGui::MenuItem("Usable");
            form.draw();
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    ImGui::EndPopup();
}

void frames(int count, bool open = false) {
    ImGui::GetIO().DeltaTime = 1.f / 60.f;
    ImGui::GetIO().DisplaySize = ImVec2(1280, 720);
    for (int i = 0; i < count; ++i) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("##view", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        if (open && i == 0) ImGui::OpenPopup("##right_click");
        draw();
        ImGui::End();
        ImGui::Render();
    }
}

void point_at(const std::string& row) { ImGui::GetIO().AddMousePosEvent(g_rows[row].x, g_rows[row].y); }

// The submenu's window, opened as a user does: a right-click, then the pointer over Add and over the submenu's row.
const ImGuiWindow* open_submenu(const std::string& name) {
    ImGui::ClosePopupsOverWindow(nullptr, false);
    ImGui::GetIO().AddMousePosEvent(700, 200);
    frames(3, true);
    point_at("Add");
    frames(4);
    point_at(name);
    frames(4);
    const ImVector<ImGuiPopupData>& open = ImGui::GetCurrentContext()->OpenPopupStack;
    return open.Size == 3 ? open.back().Window : nullptr;
}

void keep_their_width(float scale) {
    std::set<std::string> names = add_categories();
    for (const GreyedForm& form : kGreyedForms) names.insert(form.name);
    for (const std::string& name : names) {
        const ImGuiWindow* menu = open_submenu(name);
        const float        width = menu != nullptr ? menu->Size.x : 0.f;
        frames(10);
        const bool ok = menu != nullptr && menu->Size.x == width && width < 420.f * scale && menu->Pos.x >= 0.f && menu->Pos.y >= 0.f
                        && menu->Pos.x + menu->Size.x <= 1280.f && menu->Pos.y + menu->Size.y <= 720.f;
        char what[200];
        std::snprintf(what, sizeof what, "the menu %s at %.0f %% keeps its width for 10 frames and fits: %.0f, then %.0f", name.c_str(),
                      scale * 100.f, width, menu != nullptr ? menu->Size.x : 0.f);
        check(ok, what);
    }
}

void first_click_counts() {
    const ImGuiWindow* menu = open_submenu("Gameplay");
    frames(300);
    check(menu != nullptr && menu->Size.x < 420.f, "Add > Gameplay is no wider after five seconds");
    g_capture_points = 0;
    point_at("Capture point");
    ImGui::GetIO().AddMouseButtonEvent(0, true);
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    frames(6);
    check(g_capture_points == 1, "the first click on Capture point places one, without a moment over it first");
}

void run() {
    ImGuiIO&         io = ImGui::GetIO();
    const ImGuiStyle normal = ImGui::GetStyle();
    keep_their_width(1.f);
    io.ConfigInputTrickleEventQueue = true;   // as the editor runs
    first_click_counts();
    io.ConfigInputTrickleEventQueue = false;
    io.FontGlobalScale = 1.5f;
    ImGui::GetStyle().ScaleAllSizes(1.5f);
    keep_their_width(1.5f);
    ImGui::GetStyle() = normal;
    io.FontGlobalScale = 1.f;
    ImGui::ClosePopupsOverWindow(nullptr, false);
}
}  // namespace menus
}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigInputTrickleEventQueue = false;
    unsigned char* pixels = nullptr;
    int            width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

    enter_never_approves();
    one_click_answers_one_request();
    yes_belongs_to_what_was_shown();
    slow_frame_is_not_a_yes();
    yes_covers_scripts_and_project_settings();
    no_always_works();
    waiting_export_keeps_its_map();
    menus::run();
    std::printf("%d failed\n", failures);
    ImGui::DestroyContext();
    return failures != 0;
}
