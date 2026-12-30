// The Export window: where the map will run, what it is for, what isn't ready, and what came out of it.
#include "play_export.hpp"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h>

#include <echo/foundation/outside_name.hpp>
#include <echo/persistence/quest_overrides.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/merge_report.hpp>

#include "changes_map.hpp"
#include "commands.hpp"
#include "frame_hooks.hpp"
#include "graph_page.hpp"
#include "gamemode_page.hpp"
#include "graph_panel.hpp"
#include "kit_imgui.hpp"
#include "lucide_icons.h"
#include "panels.hpp"
#include "play_panel.hpp"
#include "ready_lines.hpp"
#include "runtime_ui.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "wait_time.hpp"
#include <ui/app_jobs.hpp>
#include <ui/finding_text.hpp>
#include <ui/fixed_walls.hpp>
#include <ui/headset_export.hpp>
#include <ui/asset_refs.hpp>
#include <ui/object_ref.hpp>
#include <ui/quest_pc_only.hpp>
#include <ui/quest_report_page.hpp>
#include <ui/quest_report_view.hpp>
#include <ui/runtime_manager.hpp>
#include <ui/script_instances.hpp>
#include <ui/share_info.hpp>
#include <ui/share_zip.hpp>
#include <ui/shell_layout.hpp>

namespace echo::shell {
namespace {
namespace fs = std::filesystem;

constexpr const char* kWindow = "export";
constexpr const char* kQuestReport = "quest_report";

enum class Purpose : u8 { MyGame, Share, Friends };

struct SharedFiles {
    fs::path    zip;
    std::string list_line;   // empty: this map can't be on EVR-Runtime's list
};

struct ExportUi {
    Targets                            targets;
    Purpose                            purpose{Purpose::MyGame};
    fs::path                           folder;   // empty: next to the map
    fs::path                           folder_for;   // the project it was picked for
    std::string                        pc_name;   // of the PC file, without .kfclvl; empty: the map's name
    fs::path                           pc_name_for;   // the project it was typed for
    bool                               show_result{};
    bool                               tell_ending{};   // an export of this window runs: its end is told when the window is closed
    bool                               zip_wanted{};   // the running export's file goes into a zip when it ends
    std::future<Result<SharedFiles>>   zipping;
    std::chrono::steady_clock::time_point zip_since;
    std::string                        zip_note, list_line;
    fs::path                           zip;   // the finished one
    bool                               zip_failed{};
};
ExportUi g_ui;

void note(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    kit::TextWrapped(kit::format("%s", text.c_str()));
    ImGui::PopStyleColor();
}

void heading(const std::string& text) {
    ImGui::Spacing();
    kit::PushFont(kit::Font::Title);
    kit::TextUnformatted(ui::shown_text(text));
    kit::PopFont();
}

std::string counted(std::size_t count, const char* one, const char* many) { return std::to_string(count) + (count == 1 ? one : many); }
std::string names_of(Targets targets) { return targets.pc && targets.quest ? "PC and Quest" : targets.quest ? "Quest" : "PC"; }
bool        none(Targets targets) { return !targets.pc && !targets.quest; }

std::string lower_case(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// The ticked targets a file can be made for.
Targets possible(Shell& s) {
    return {.pc = g_ui.targets.pc && !target_stopped(s, Target::Pc), .quest = g_ui.targets.quest && !target_stopped(s, Target::Quest)};
}

// `why_not` greys it out and is its tooltip.
bool card(const char* id, const char* icon, const char* title, const char* text, bool on, float width, const char* why_not = nullptr) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 size(width, px(66));
    const bool   off = why_not != nullptr;
    const bool   pressed = ImGui::InvisibleButton(id, size) && !off;
    if (off) kit::SetItemTooltip(ui::shown_text(why_not));
    const ImVec2 end(at.x + size.x, at.y + size.y);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, end, on ? tok::bg_selected : ImGui::IsItemHovered() && !off ? tok::bg_active : tok::bg_raised, px(6));
    draw->AddRect(at, end, on ? tok::selected_ring : tok::border_open, px(6));
    ImGui::RenderNavCursor(ImRect(at, end), ImGui::GetItemID());
    draw->PushClipRect(at, end, true);
    kit::AddText(draw, ImVec2(at.x + px(12), at.y + px(12)), off ? tok::text_disabled : on ? tok::text : tok::text_2, kit::text(on ? ICON_LC_CHECK : icon));
    kit::AddText(draw, ImVec2(at.x + px(38), at.y + px(12)), off ? tok::text_disabled : tok::text, kit::text(title));
    kit::AddText(draw, ImVec2(at.x + px(38), at.y + px(36)), off ? tok::text_disabled : tok::text_2, kit::text(text));
    draw->PopClipRect();
    return pressed;
}

float card_width(int count) {
    return (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * static_cast<float>(count - 1)) / static_cast<float>(count);
}

// In one line, with the sentences of Check map's "Good to know" under it.
void draw_stays_on_pc(Shell& s) {
    const std::span<const std::string> left_out = stays_on_pc(s);
    if (left_out.empty()) return;
    const std::string title = counted(left_out.size(), " thing stays", " things stay") + " on PC only###stays_on_pc";
    if (!kit::TreeNode(kit::label(title.c_str()))) return;
    for (const std::string& text : left_out) note(text);
    ImGui::TreePop();
}

// The Quest level an export of this map takes the place of, as choose_headset_level picks it.
std::optional<std::string> level_on_headset(Shell& s) {
    const persist::QuestExportSettings quest = s.session().quest_export();
    if (quest.headset_level || quest.headset_test_pack) return quest.headset_level;
    const std::string&         made_from = s.session().settings().level_name;
    std::optional<std::string> usual = ui::usual_headset_level(s.controller.play_preset().key, made_from);
    if (usual && *usual != made_from + "_lowspec" && !cannot_replace_on_headset(s).empty()) return std::nullopt;
    return usual;
}

void draw_targets(Shell& s) {
    heading("Where will it run?");
    const float width = card_width(2);
    Targets next = g_ui.targets;
    if (card("##pc", ICON_LC_MONITOR, "PC", "For players on a computer", next.pc, width)) next.pc = !next.pc;
    ImGui::SameLine();
    if (card("##quest", ICON_LC_SMARTPHONE, "Quest", "Makes a lighter copy for the headset", next.quest, width)) next.quest = !next.quest;
    if (next != g_ui.targets) {
        g_ui.targets = next;
        if (!none(next)) s.session().set_export_targets({next.pc, next.quest});
    }
    if (next.quest && combat_map_open(s)) note(ui::kCombatUnfinished);
    const std::optional<std::string> on_headset = next.quest ? level_on_headset(s) : std::nullopt;
    const bool                       lobby = ui::is_social_lobby(export_map_name_view(s)), lobby_on_headset = on_headset && ui::is_social_lobby(*on_headset);
    if (lobby || lobby_on_headset) {
        // The whole text is the notice's own: what is drawn after it gets the narrow place for buttons.
        kit::BeginBanner(kit::Tone::Warn, ui::shown_text(std::string(lobby ? "This map takes" : "On the headset this map takes") + " the place of the social lobby. "
                                                         + ui::kLobbyOnlyForYou));
        kit::EndBanner();
    }
    if (!next.quest) return;
    draw_stays_on_pc(s);
    // A map of several levels can only take the place of the very level it was copied from.
    const std::string& cannot = cannot_replace_on_headset(s);
    const bool         stays_beside = !cannot.empty() && on_headset != s.session().settings().level_name + "_lowspec";
    if (stays_beside) note(cannot);
    const model::QuestOverrides& layer = s.controller.document().quest_overrides;
    bool                         full_size = layer.keep_full_size;
    if (switch_field(kit::label("Keep full size pictures"), full_size, full_size)) {
        model::QuestOverrides changed = layer;
        changed.keep_full_size = full_size;
        const char*  step = full_size ? "Keep full size pictures on Quest" : "Fit pictures to the headset";
        const Status set = s.controller.submit_command(persist::author_set_quest_overrides(s.controller.document(), std::move(changed), step), step);
        if (!set.ok()) message(s, set.diagnostics().front().message);
    }
    item_tooltip("ux5.keep_full_size");
    // Only an older map or the assistant can have set this; the headset window picks the level now.
    const std::optional<std::string> replaced = s.session().quest_export().headset_level;
    if (!replaced) return;
    std::string_view level = *replaced;
    if (level.ends_with("_lowspec")) level.remove_suffix(std::string_view("_lowspec").size());
    if (!stays_beside && !lobby_on_headset) note("On the headset this map takes the place of " + std::string(level_display_name(level)) + ": a match there puts you in your map.");
    if (kit::Button("Keep the game's level", kit::Kind::Secondary, kit::Size::Sm)) {
        persist::QuestExportSettings settings = s.session().quest_export();
        settings.headset_level.reset();
        s.session().set_quest_export(std::move(settings));
    }
    item_tooltip("ux5.headset_level");
}

void draw_last_report_button(Shell& s) {
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    if (!last.report || last.level != export_map_name(s)) return;
    if (kit::Button(ui::shown_text("What changed for Quest at " + last.as_of), kit::Kind::Tertiary, kit::Size::Sm)) set_window_page(kQuestReport);
}

void draw_purpose() {
    heading("What is it for?");
    const float width = card_width(kChangesFiles ? 3 : 2);
    if (card("##mine", ICON_LC_GAMEPAD_2, "My game", "Play it yourself", g_ui.purpose == Purpose::MyGame, width)) g_ui.purpose = Purpose::MyGame;
    ImGui::SameLine();
    if (card("##share", ICON_LC_PACKAGE, "A file to share", "One zip with everything", g_ui.purpose == Purpose::Share, width))
        g_ui.purpose = Purpose::Share;
    if constexpr (kChangesFiles) {
        ImGui::SameLine();
        if (card("##friends", ICON_LC_USERS, "Small file for friends", "Opens in the editor", g_ui.purpose == Purpose::Friends, width)) g_ui.purpose = Purpose::Friends;
    }
}

// Where the folder window opens: in the folder picked for this map, else the one exported to last, else the map's own.
fs::path folder_to_offer(Shell& s) {
    std::error_code ec;
    for (const fs::path& folder : {g_ui.folder, play_settings().export_dir})
        if (fs::is_directory(folder, ec)) return folder;
    return s.session().project_path().parent_path();
}

void draw_folder(Shell& s) {
    if (g_ui.folder_for != s.session().project_path()) g_ui.folder.clear();
    std::string where = g_ui.folder.empty() ? std::string("The file is saved next to your map.") : "The file is saved in " + path_utf8(g_ui.folder) + ".";
    if (g_ui.targets.pc) where += " The PC map also goes into your game.";
    note(where);
    if (kit::Button("Save it somewhere else...", kit::Kind::Secondary, kit::Size::Sm)) {
        if (fs::path picked = pick_folder(folder_to_offer(s)); !picked.empty()) {
            g_ui.folder = std::move(picked);
            g_ui.folder_for = s.session().project_path();
        }
    }
    if (g_ui.folder.empty()) return;
    ImGui::SameLine();
    if (kit::Button("Save it next to my map", kit::Kind::Secondary, kit::Size::Sm)) g_ui.folder.clear();
}

// A file to share keeps the map's name, because a renamed one isn't loaded. So does a map in place of a game level.
bool can_name_file(Shell& s) { return g_ui.targets.pc && g_ui.purpose == Purpose::MyGame && !s.session().is_stock_name(export_map_name(s)); }

void draw_file_name(Shell& s) {
    if (g_ui.pc_name_for != s.session().project_path()) g_ui.pc_name.clear();
    if (!g_ui.targets.pc || g_ui.purpose != Purpose::MyGame) return;
    const std::string map = export_map_name(s);
    const bool        fixed = !can_name_file(s);
    std::string       name = fixed || g_ui.pc_name.empty() ? map : g_ui.pc_name;
    kit::BeginDisabled(fixed, "why.export.fixed_name");
    if (text_field(kit::label("File name"), name)) {
        if (lower_case(name).ends_with(".kfclvl")) name.resize(name.size() - std::string_view(".kfclvl").size());
        const std::vector<std::string> beside = ui::levels_beside_map(s.session().settings(), s.controller.document(), map);
        if (name.empty() || name == map) g_ui.pc_name.clear();
        else if (!is_plain_file_name(name)) refuse_field("Windows can't use that name for a file.");
        else if (std::ranges::any_of(beside, [&](const std::string& level) { return lower_case(level) == lower_case(name); }))
            refuse_field("This map also makes a file with that name.");
        else g_ui.pc_name = name;
        g_ui.pc_name_for = s.session().project_path();
    }
    kit::EndDisabled();
    if (!fixed && !g_ui.pc_name.empty()) note("The game only loads the map from a file called " + map + ".kfclvl. The copy that goes into your game has that name.");
}

// What stops a file, and what would do nothing in the game, in full. The rest is Check map's list.
void draw_what_is_left(Shell& s, std::span<const ReadyLine> lines) {
    std::vector<ReadyLine> named;
    std::ranges::copy_if(lines, std::back_inserter(named), [](const ReadyLine& line) { return line.stops_it || line.in_vain; });
    const std::size_t rest = lines.size() - named.size();
    draw_ready_lines(s, named);
    if (rest == 0) return;
    ImGui::AlignTextToFramePadding();
    note(counted(rest, " thing is", " things are") + " still left to do.");
    ImGui::SameLine();
    if (kit::Button("Show them in Check map", kit::Kind::Secondary, kit::Size::Sm)) open_window(s, "check_map");
}

bool has_scripts(Shell& s) {
    static std::pair<u64, u64> looked_at{~u64{0}, 0};
    static bool                scripts = false;
    const std::pair<u64, u64>  now{s.session().generation(), s.controller.edit_revision()};
    if (looked_at != now) {
        looked_at = now;
        scripts = ui::has_attached_scripts(s.controller.document(), s.session().graphs().get(), export_map_name(s));
    }
    return scripts;
}

void draw_choices(Shell& s) {
    draw_targets(s);
    draw_last_report_button(s);
    draw_purpose();
    if (g_ui.purpose == Purpose::Friends) {
        note("It holds only what you made and changed. EchoConstruct builds the map again from your friend's own game.");
        return draw_changes_map(s);
    }
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding();
    note("The map is called " + level_title(s) + ".");
    ImGui::SameLine();
    if (kit::Button("Change its name or info", kit::Kind::Secondary, kit::Size::Sm)) {
        close_window(s);
        return open_map_section(s, "general");
    }
    // Save as gives the map a new title, but not a new name in the game.
    if (const std::string in_game = export_map_name(s); in_game != level_title(s)) note("The game knows it as " + in_game + ".");
    if (none(g_ui.targets)) return;
    if (g_ui.purpose == Purpose::MyGame && g_ui.targets.pc && !g_ui.targets.quest)
        note("Only want to play it on this PC? You don't need Export: close this and press Play.");
    else
        note("Making it can take a few minutes, and you can keep building meanwhile.");
    draw_file_name(s);
    draw_folder(s);
    if (g_ui.targets.pc && has_scripts(s)) draw_scripts_need_runtime(s);
    if (const std::span<const ReadyLine> lines = ready_lines(s, g_ui.targets); !lines.empty()) {
        heading(ready_as_it_is(s, g_ui.targets) ? "Can be exported" : "Not ready yet");
        draw_what_is_left(s, lines);
    }
    if (from_game_level(s)) {
        ImGui::Spacing();
        if (kit::TextLink(kit::label("Make the game's level files for my server...###server_files"))) open_server_files(s);
    }
}

// The objects a report row stands for.
std::vector<ActorId> objects_of(Shell& s, const ui::QuestPageItem& item) {
    const model::Document& doc = s.controller.document();
    std::vector<ActorId>   out;
    switch (item.target) {
        case ui::QuestPageItem::Target::Object:
            if (const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{item.id})) out.push_back(actor->id);
            break;
        case ui::QuestPageItem::Target::Script:
            for (const script::ScriptInstanceView& instance : script::script_instances_of(doc, item.id)) out.push_back(instance.host);
            break;
        case ui::QuestPageItem::Target::Material: {
            const std::span<const ActorId> users = ui::material_users(s.controller, item.id);
            out.assign(users.begin(), users.end());
            break;
        }
        case ui::QuestPageItem::Target::Picture:
        case ui::QuestPageItem::Target::None: break;
    }
    return out;
}

void select_item(Shell& s, const ui::QuestPageItem& item) {
    const std::vector<ActorId> objects = objects_of(s, item);
    if (objects.empty()) return message(s, "No object of this map uses it directly.");
    close_window(s);
    s.controller.select(objects, ui::SelectMode::Replace);
}

void show_in_folder(const fs::path& file) {
    const std::wstring select = L"/select,\"" + file.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
}

// The page of the last report, made once per report.
const ui::QuestReportPage& quest_page(const ui::QuestReportSnapshot& last) {
    static ui::QuestReportPage page;
    static u64                 generation = ~u64{};
    if (generation == last.generation) return page;
    std::error_code      ec;
    const std::uintmax_t bytes = fs::file_size(last.folder, ec);
    page = ui::quest_report_page(*last.report, ec ? 0 : bytes);
    generation = last.generation;
    return page;
}

void draw_page_item(Shell& s, const ui::QuestPageLine& line, const ui::QuestPageItem& item) {
    using Target = ui::QuestPageItem::Target;
    if (item.target == Target::Picture) {
        if (kit::Button("Keep full size", kit::Kind::Secondary, kit::Size::Sm)) {
            const Status kept = ui::keep_texture_full_size(s.controller, item.id);
            message(s, kept.ok() ? std::string("Export again to put the full size picture in the file.") : kept.diagnostics().front().message);
        }
        ImGui::SameLine();
    } else if (item.target == Target::Object && line.shelf == ui::QuestShelf::Different) {
        if (kit::Button("Change it in Details", kit::Kind::Secondary, kit::Size::Sm)) {
            select_item(s, item);
            return open_details(s, "quest");
        }
        ImGui::SameLine();
    }
    if (item.target == Target::None || item.target == Target::Picture) kit::TextUnformatted(ui::shown_text(item.text));
    else if (ImGui::Selectable(ui::shown_text(item.text).c_str())) select_item(s, item);
}

void draw_page_line(Shell& s, const ui::QuestPageLine& line, int index) {
    ImGui::PushID(index);
    if (line.items.empty()) {
        kit::TextWrapped(kit::format("%s", line.text.c_str()));
    } else if (begin_section(("export.page." + std::to_string(index)).c_str(), ui::shown_text(line.text))) {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(line.items.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                ImGui::PushID(i);
                draw_page_item(s, line, line.items[static_cast<std::size_t>(i)]);
                ImGui::PopID();
            }
        }
        if (line.count > line.items.size()) note(counted(line.count - line.items.size(), " more has", " more have") + " no name.");
        end_section();
    }
    if (!line.advice.empty()) note(line.advice);
    ImGui::PopID();
}

// What a search finds of one line: all of it when its own words match, else the things in it that do.
bool draw_found_line(Shell& s, const ui::QuestPageLine& line, int index, const std::string& typed) {
    const auto               has = [&](const std::string& text) { return lower_case(text).find(typed) != std::string::npos; };
    const bool               whole = has(line.text) || has(line.advice);
    std::vector<std::size_t> found;
    for (std::size_t i = 0; i < line.items.size(); ++i)
        if (whole || has(line.items[i].text)) found.push_back(i);
    if (!whole && found.empty()) return false;
    ImGui::PushID(index);
    kit::TextWrapped(kit::format("%s", line.text.c_str()));
    ImGui::Indent();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(found.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            ImGui::PushID(i);
            draw_page_item(s, line, line.items[found[static_cast<std::size_t>(i)]]);
            ImGui::PopID();
        }
    }
    ImGui::Unindent();
    if (!line.advice.empty()) note(line.advice);
    ImGui::PopID();
    return true;
}

void draw_page_lines(Shell& s, const ui::QuestReportPage& page) {
    const std::size_t normal = static_cast<std::size_t>(std::ranges::count(page.lines, ui::QuestShelf::Normal, &ui::QuestPageLine::shelf));
    for (std::size_t i = 0; i + normal < page.lines.size(); ++i) {
        const ui::QuestPageLine& line = page.lines[i];
        if (i == 0 || page.lines[i - 1].shelf != line.shelf) heading(std::string(ui::quest_shelf_title(line.shelf)));
        draw_page_line(s, line, static_cast<int>(i));
    }
    if (normal != 0 && begin_section("export.page.normal", ui::shown_text(ui::quest_shelf_title(ui::QuestShelf::Normal)))) {
        for (std::size_t i = page.lines.size() - normal; i < page.lines.size(); ++i) draw_page_line(s, page.lines[i], static_cast<int>(i));
        end_section();
    }
}

void draw_quest_changes(Shell& s) {
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    if (!last.report) return;
    const ui::QuestReportPage& page = quest_page(last);
    heading("On Quest");
    kit::StatusDot(page.fits ? kit::Tone::Ok : kit::Tone::Warn);
    ImGui::SameLine();
    kit::TextWrapped(kit::format("%s", page.verdict.c_str()));
    for (const ui::QuestFitLine& line : page.fit) {
        ImGui::PushStyleColor(ImGuiCol_Text, line.over ? tok::warn : tok::text_2);
        kit::TextWrapped(kit::format("%s", line.text.c_str()));
        ImGui::PopStyleColor();
    }
    static std::array<char, 96> search{};
    const bool                  long_list = page.lines.size() > 1;
    if (long_list) kit::SearchField("##quest_search", search.data(), search.size(), "Search this list");
    if (!long_list || search[0] == '\0') {
        draw_page_lines(s, page);
    } else {
        const std::string typed = lower_case(search.data());
        bool              any = false;
        for (std::size_t i = 0; i < page.lines.size(); ++i) any |= draw_found_line(s, page.lines[i], static_cast<int>(i), typed);
        if (!any) note("Nothing found. Try another word.");
    }
    if (last.folder.empty()) return;
    if (kit::Button("Open the report file", kit::Kind::Tertiary, kit::Size::Sm)) {
        const fs::path  file = last.folder.parent_path() / ui::kQuestReportFile;
        std::error_code ec;
        if (fs::exists(file, ec)) show_in_folder(file);
        else message(s, "The report file is gone: installing on the headset keeps no files. Export for Quest to get one.");
    }
    item_tooltip("ux5.quest_report_file");
}

bool written(const ui::TargetResult& result) { return result.status == ui::TargetStatus::Written; }

// Every ticked version is written and nothing about it is unchecked.
bool complete(const JobView& job) {
    const bool pc = !g_ui.targets.pc || (job.targets.pc && written(job.pc) && job.unchecked == 0);
    const bool quest = !g_ui.targets.quest || (job.targets.quest && written(job.quest) && job.quest.dropped == 0 && job.quest.unverified == 0);
    return job.stage == ui::JobStage::Finished && pc && quest && job.lighting_fallback.empty() && !g_ui.zip_failed;
}

void draw_failed_target(Shell& s, const char* name, bool asked, const ui::TargetResult& result, const std::string& why) {
    if (!asked || written(result)) return;
    std::string reason = result.why.empty() ? why : result.why;
    static std::map<std::string, bool, std::less<>> judged;   // the banner is drawn every frame
    auto known = judged.find(reason);
    if (known == judged.end()) known = judged.emplace(reason, only_for_the_log(s, reason)).first;
    const bool in_log = reason.empty() || known->second;
    if (in_log) reason = "The exact reason is in the log.";
    ImGui::PushID(name);
    kit::BeginBanner(kit::Tone::Error, ui::shown_text(std::string("The ") + name + " file was not made. " + reason));
    if (in_log && kit::Button("Show the log", kit::Kind::Secondary, kit::Size::Sm)) {
        close_window(s);
        open_tool(s, "log");
    }
    if (!in_log && kit::Button("Open Check map", kit::Kind::Secondary, kit::Size::Sm)) open_window(s, "check_map");
    kit::EndBanner();
    ImGui::PopID();
}

void start_zip(Shell& s, const JobView& job) {
    g_ui.zip_wanted = false;
    ui::ExportedMap map{.quest_pack = written(job.quest) ? job.quest.pack : fs::path()};
    if (written(job.pc) && job.output) {
        map.pc = *job.output;
        map.beside = ui::levels_beside_map(s.session().settings(), s.controller.document(), path_utf8(job.output->stem()));
    }
    if (map.pc.empty() && map.quest_pack.empty()) return;
    g_ui.zip_since = std::chrono::steady_clock::now();
    g_ui.zipping = ui::app_async([project = s.session().project_path(), map = std::move(map)]() -> Result<SharedFiles> {
        const Result<ui::PlayerZip> zip = ui::package_for_players(project, map, ui::player_zip_path(map));
        if (!zip.ok()) return std::vector<Diagnostic>(zip.diagnostics().begin(), zip.diagnostics().end());
        SharedFiles out{.zip = zip.value().file};
        const Result<ui::PublishInfo> info = ui::read_publish_info(project);
        if (map.pc.empty() || !map.beside.empty() || ui::is_social_lobby(path_utf8(map.pc.stem())) || !info.ok()) return out;   // their list takes one file for a map
        if (const Result<std::string> line = ui::map_list_line(map.pc, info.value().title, info.value().author); line.ok()) out.list_line = line.value();
        return out;
    });
}

double zip_seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_ui.zip_since).count(); }

void poll_zip() {
    if (!g_ui.zipping.valid() || g_ui.zipping.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const Result<SharedFiles> shared = g_ui.zipping.get();
    if (shared.ok()) note_wait("zip", zip_seconds());
    g_ui.zip_failed = !shared.ok();
    g_ui.zip_note = shared.ok() ? "Send your friends the zip " + path_utf8(shared.value().zip.filename()) + ". It tells them how to play the map."
                                : "The zip was not made. " + shared.diagnostics().front().message;
    g_ui.list_line = shared.ok() ? shared.value().list_line : std::string();
    g_ui.zip = shared.ok() ? shared.value().zip : fs::path();
}

// EVR-Runtime's team decides which maps every player gets. The editor uploads nothing.
void draw_for_everyone(Shell& s, const JobView& job) {
    if (g_ui.list_line.empty() || !job.output) return;
    if (!begin_section("export.everyone", "Get it into everyone's game")) return;
    note("The EVR-Runtime team decides which maps all players get. Send them two things: the file " + path_utf8(job.output->filename()) + " and this line for their list.");
    if (kit::Button("Copy the line", kit::Kind::Secondary, kit::Size::Sm)) {
        ImGui::SetClipboardText(g_ui.list_line.c_str());
        message(s, "Copied. Send it together with the map file.");
    }
    ImGui::SameLine();
    kit::TextLinkOpenURL(kit::label("Open the team's page"), kit::text(ui::kRuntimeSite));
    end_section();
}

// "It is in the folders "arena for PC" and "arena for Quest", next to your map."
std::string where_it_went(Shell& s, const JobView& job) {
    std::vector<fs::path> folders;
    if (written(job.pc) && job.output) folders.push_back(job.output->parent_path());
    if (written(job.quest)) folders.push_back(job.quest.path.parent_path());
    if (folders.empty()) return {};
    std::string text = folders.size() == 1 ? "It is in the folder \"" : "It is in the folders \"";
    text += path_utf8(folders.front().filename()) + (folders.size() == 1 ? "\"" : "\" and \"" + path_utf8(folders.back().filename()) + "\"");
    const fs::path beside = folders.front().parent_path();
    return text + (beside == s.session().project_path().parent_path() ? ", next to your map." : " in " + path_utf8(beside) + ".");
}

void draw_headset_file(const ui::TargetResult& quest) {
    if (quest.pack.empty()) return;
    std::string_view level = quest.pack_replaces;
    if (level.ends_with("_lowspec")) level.remove_suffix(std::string_view("_lowspec").size());
    note("For Quest headsets: " + path_utf8(quest.pack.filename()) +
         (level.empty() ? ". It is a level of its own, so only a server that asks for it loads it."
                        : ". On a headset the map takes the place of " + std::string(level_display_name(level)) + ".") +
         " INSTALL.txt beside it says how to put it on.");
    if (kit::Button("Show in folder###show_headset_file", kit::Kind::Secondary, kit::Size::Sm)) show_in_folder(quest.pack);
}

void show_server_note(Shell& s, const ui::ServerFileNote& about) {
    std::vector<ActorId> objects;
    for (const u64 id : about.objects)
        if (const model::Actor* actor = model::find_actor_by_nodeid(s.controller.document(), ActorNameHash{id})) objects.push_back(actor->id);
    if (about.graph.empty() && objects.empty()) return message(s, "That object isn't in the map any more.");
    close_window(s);
    if (!objects.empty()) s.controller.select(objects, ui::SelectMode::Replace);
    if (!about.graph.empty()) graph_panel_focus(about.graph, about.node);
}

// The objects of a note about walls that stay, as long as they can be repaired from here.
std::vector<ActorId> fixed_objects(Shell& s, const ui::ServerFileNote& about) {
    std::vector<ActorId> out;
    if (about.text != ui::kFixedWallOnServer) return out;
    const model::Document& doc = s.controller.document();
    for (const u64 id : about.objects) {
        const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{id});
        if (actor != nullptr && ui::imported_static_model(doc, *actor)) out.push_back(actor->id);
    }
    return out;
}

void draw_server_notes(Shell& s, const ui::ServerFile& file) {
    if (file.about_players) note(file.notes.front().text);
    if (kit::Button("Show in folder###show_server_file", kit::Kind::Secondary, kit::Size::Sm)) show_in_folder(file.path);
    const std::size_t shown = file.about_players ? 1 : 0;
    if (file.notes.size() == shown) return;
    const std::string heading = counted(file.notes.size() - shown, " thing to know", " things to know") + " about this map on a server";
    const bool        few = file.notes.size() - shown <= 3;   // nobody opens a section to look for a warning
    if (few) kit::TextUnformatted(ui::shown_text(heading + ":"));
    else if (!begin_section("export.server_notes", ui::shown_text(heading))) return;
    for (std::size_t i = shown; i < file.notes.size(); ++i) {
        const ui::ServerFileNote& about = file.notes[i];
        ImGui::PushID(static_cast<int>(i));
        kit::TextWrapped(kit::format("%s", ui::shown_text(ui::server_note_text(s.controller.document(), about)).c_str()));
        if (!about.graph.empty() || !about.objects.empty())
            if (kit::Button(kit::text(about.graph.empty() ? "Show the object###show" : about.node != 0 ? "Show the step###show" : "Show the script###show"), kit::Kind::Tertiary, kit::Size::Sm))
                show_server_note(s, about);
        if (about.of_the_game && !file.game_notes.empty() && kit::Button("Show the log", kit::Kind::Tertiary, kit::Size::Sm)) open_tool(s, "log");
        if (const std::vector<ActorId> fixed = fixed_objects(s, about); !fixed.empty()) {
            ImGui::SameLine();
            if (kit::Button("Let scripts move it###let_move", kit::Kind::Secondary, kit::Size::Sm)) {
                const Status done = ui::let_scripts_move(s.controller, fixed);
                message(s, done.ok() ? "Done. Export the map again." : done.diagnostics().front().message.c_str());
            }
        }
        ImGui::PopID();
    }
    if (!few) end_section();
}

void draw_skip_server_file(ui::ServerFileJob& job) {
    if (job.file() != nullptr) return;
    if (kit::Button("Skip it###skip_server_file", kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(job.cancelled() ? "It is stopping." : nullptr))) job.cancel();
    note("Only a game server needs this file. If you skip it, the map is finished without it.");
}

void draw_server_file(Shell& s, const ui::ServerFile& file) {
    if (file.path.empty()) return note("There is no file for game servers. " + file.why + " The map file is fine.");
    note("For whoever runs a game server: " + path_utf8(file.path.filename()) + ". It is in the folder \"" + path_utf8(file.path.parent_path().filename()) +
         "\". It works on a server that supports custom maps. Players don't need this file.");
    draw_server_notes(s, file);
}

void draw_result(Shell& s, const JobView& job) {
    const std::string map = export_map_name(s);
    const Targets     made{.pc = written(job.pc), .quest = written(job.quest)};
    if (none(made)) {
        const bool cancelled = job.stage == ui::JobStage::Cancelled;
        heading(cancelled ? "Export was cancelled" : map + " could not be exported");
        if (cancelled) return note("Nothing was saved.");
        draw_failed_target(s, "PC", job.targets.pc, job.pc, job.why);
        draw_failed_target(s, "Quest", job.targets.quest, job.quest, job.why);
        return;
    }
    const std::size_t left = things_left(s, g_ui.targets);
    const bool        ready = complete(job) && !job.not_in_game && !job.changed_since && !g_ui.zipping.valid() && nothing_left(s, g_ui.targets);
    heading(job.not_in_game ? map + " is exported, but it is not in your game" : map + (ready ? " is ready for " : " is exported for ") + names_of(made));
    note(where_it_went(s, job));
    if (!job.game_note.empty()) note(job.game_note);
    if (job.can_put_old_map_back && kit::Button("Put the old map back", kit::Kind::Secondary, kit::Size::Sm)) put_old_map_back();
    if (made.quest) draw_headset_file(job.quest);
    if (job.server && job.server->file()) draw_server_file(s, *job.server->file());
    draw_failed_target(s, "PC", job.targets.pc, job.pc, job.why);
    draw_failed_target(s, "Quest", job.targets.quest, job.quest, job.why);
    if (ready) {
        note("The files are complete and nothing is left to do.");
    } else if (job.changed_since) {
        note("You fixed something after this export. Export again to put it in the file.");
    } else if (left > 0 && !job.not_in_game) {
        const std::string it = left == 1 ? "it" : "them";
        note("It runs as it is. Fix what is left and export again, or leave " + it + ".");
    }
    if (!job.lighting_fallback.empty()) note("The lighting could not be finished, so the file has simpler light. Finish the lighting, then export again.");
    if (job.unchecked > 0) note(counted(job.unchecked, " part", " parts") + " of the scripts has not been seen working in the game yet. Try the map before you share it.");
    if (left > 0) draw_what_is_left(s, ready_lines(s, g_ui.targets));
    if (made.quest) draw_quest_changes(s);
    if (g_ui.zipping.valid()) draw_wait("Making the zip", {.key = "zip", .seconds = zip_seconds()});
    else if (!g_ui.zip_note.empty()) note(g_ui.zip_note);
    draw_for_everyone(s, job);
}

void draw_body(Shell& s) {
    if (!s.session().is_open()) return note("Open a map first.");
    if (window_page() == kQuestReport) return draw_quest_changes(s);
    const JobView job = job_view(s);
    if (job.waiting || job.running) {
        heading(job.play ? "Play is still running" : "Exporting");
        draw_wait(ui::shown_text(job.doing), job_wait(job, g_ui.targets.quest));
        if (!job.play && job.running && job.server) draw_skip_server_file(*job.server);
        if (!job.play) note(job.running ? "You can close this window and keep building; a message tells you when it is done. The file has the map as it was when this step began."
                                        : "It starts when that is done, with the map as it is then. Keep this map open.");
    } else if (g_ui.show_result && job.over && !job.play) {
        draw_result(s, job);
    } else {
        draw_choices(s);
    }
}

void align_right(float width) {
    const float room = ImGui::GetContentRegionAvail().x - width;
    if (room > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + room);
}

float pair_width(const char* left, const char* right) {
    return kit::ButtonWidth(left, kit::Kind::Secondary) + kit::ButtonWidth(right, kit::Kind::Primary) + ImGui::GetStyle().ItemSpacing.x;
}

void draw_result_footer(Shell& s, const JobView& job) {
    // The headset file has its own button.
    if (const fs::path file = !g_ui.zip.empty() ? g_ui.zip : written(job.pc) && job.output ? *job.output : fs::path(); !file.empty()) {
        if (kit::Button("Show in folder")) show_in_folder(file);
        ImGui::SameLine();
        if (kit::Button("Copy path")) {
            ImGui::SetClipboardText(path_utf8(file).c_str());
            message(s, "Copied the path of " + path_utf8(file.filename()) + ".");
        }
        ImGui::SameLine();
    }
    if (written(job.quest)) {
        if (kit::Button("Put it on my headset")) return open_headset_window(s);
        ImGui::SameLine();
    }
    align_right(pair_width("Export again", "Done"));
    if (kit::Button("Export again")) g_ui.show_result = false;
    ImGui::SameLine();
    if (kit::Button("Done", kit::Kind::Primary)) close_window(s);
}

void draw_friends_footer(Shell& s) {
    align_right(pair_width("Cancel", "Make the small file"));
    if (kit::Button("Cancel")) return close_window(s);
    ImGui::SameLine();
    if (kit::Button("Make the small file", kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(why_no_changes_map(s)))) start_changes_map(s);
}

void draw_choices_footer(Shell& s) {
    if (g_ui.purpose == Purpose::Friends) return draw_friends_footer(s);
    const Targets     can = possible(s);
    const std::string label = none(g_ui.targets) ? "Pick PC or Quest" : none(can) ? "Export" : "Export for " + names_of(can);
    if (!none(can) && things_left(s, can) > 0) {
        ImGui::AlignTextToFramePadding();
        kit::TextDisabled("You can export now and fix this later.");
        ImGui::SameLine();
    }
    align_right(pair_width("Cancel", label.c_str()));
    if (kit::Button("Cancel")) return close_window(s);
    ImGui::SameLine();
    const char* why_not = none(g_ui.targets) ? "Tick PC, Quest or both first." : none(can) ? "Fix the first line above, then export." : nullptr;
    if (!kit::Button(ui::shown_text(label), kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(why_not))) return;
    g_ui.folder_for = s.session().project_path();
    if (!start_export_to(s, can, &g_ui.folder, can_name_file(s) ? g_ui.pc_name : std::string())) return;
    g_ui.show_result = g_ui.tell_ending = true;
    g_ui.zip_wanted = g_ui.purpose == Purpose::Share;
    g_ui.zip_note.clear();
    g_ui.list_line.clear();
    g_ui.zip.clear();
    g_ui.zip_failed = false;
}

void draw_footer(Shell& s) {
    if (!s.session().is_open()) return;
    if (window_page() == kQuestReport) {
        if (kit::Button("Back")) set_window_page({});
        return;
    }
    const JobView job = job_view(s);
    if (job.waiting || job.running) {
        align_right(kit::ButtonWidth("Cancel", kit::Kind::Secondary));
        if (kit::Button("Cancel", kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(job.cancelling ? "It is stopping." : nullptr))) stop_job(s);
    } else if (g_ui.show_result && job.over && !job.play) {
        draw_result_footer(s, job);
    } else {
        draw_choices_footer(s);
    }
}

void show_last_result(Shell& s) {
    open_export(s);
    g_ui.show_result = true;
}

void tell_ending(Shell& s) {
    const JobView job = job_view(s);
    if (job.waiting || (!job.over && job.refusal.empty())) return;
    if (job.over && !job.play && (g_ui.zip_wanted || g_ui.zipping.valid())) return;   // the zip is the file to show
    g_ui.tell_ending = false;
    if (job.play || !job.refusal.empty() || job.stage == ui::JobStage::Cancelled || window_is_open(kWindow)) return;
    const Targets     made{.pc = written(job.pc), .quest = written(job.quest)};
    const bool        all = made.pc == job.targets.pc && made.quest == job.targets.quest;
    const std::string map = made.pc && job.output ? path_utf8(job.output->stem()) : export_map_name(s);
    const ToastAction show_me{"Show me", show_last_result};
    if (all && !job.not_in_game && !g_ui.zip_failed) {
        const fs::path file = !g_ui.zip.empty() ? g_ui.zip : made.pc && job.output ? *job.output : job.quest.path;
        return ending_note(s, "export", {map + " is ready for " + names_of(made) + ".", false, {"Show the files", [file](Shell&) { show_in_folder(file); }}, {"See the result", show_last_result}});
    }
    if (all) return ending_note(s, "export", {map + (g_ui.zip_failed ? " is exported, but the zip was not made." : " is exported, but it is not in your game."), true, show_me, {}});
    const std::string       text = map + (none(made) ? std::string(" could not be exported. ") : " is exported for " + names_of(made) + " only. ");
    const ui::TargetResult& missing = job.targets.pc && !made.pc ? job.pc : job.quest;
    const std::string&      why = missing.why.empty() ? job.why : missing.why;
    if (!why.empty() && !only_for_the_log(s, why)) return ending_note(s, "export", {text + why, true, show_me, {}});
    ending_note(s, "export", {text + "The exact reason is in the log.", true, {"Show the log", [](Shell& sh) { open_tool(sh, "log"); }}, show_me});
}

// "Blue spawn 3", without its folder.
std::string spawn_name(ActorId actor) {
    const ui::ObjectRef* ref = ui::object_refs().by_actor(actor);
    return ref ? ref->label.substr(0, ref->label.find(" \xC2\xB7 ")) : std::string("a spawn point");
}

void pick_play_spawn(Shell& s) {
    ChooseSpec list{.title = "Where should Play start?"};
    for (const ui::SpawnChoice& spawn : play_spawns(s)) list.rows.push_back({static_cast<u32>(spawn.actor), spawn_name(spawn.actor), std::string(spawn.team_name), ICON_LC_MAP_PIN});
    std::ranges::sort(list.rows, {}, [](const ChooseRow& row) { return std::pair(row.name.size(), std::string_view(row.name)); });   // 9 before 10
    list.on_pick = [](Shell&, u64 actor) {
        play_start_choice().kind = ui::PlayStart::Spawn;
        play_start_choice().spawn = static_cast<ActorId>(static_cast<u32>(actor));
    };
    choose(s, std::move(list));
}

const WindowRegistration kExportWindow({.id = kWindow, .title = "Export", .body = draw_body, .footer = draw_footer});

}  // namespace

void open_export(Shell& s) {
    g_ui.targets = saved_targets(s);
    if (const JobView job = job_view(s); !job.running && !job.waiting) g_ui.show_result = false;
    open_window(s, kWindow);
}

bool export_end_is_told() { return g_ui.tell_ending; }

void tick_export(Shell& s) {
    poll_zip();
    tick_runtime(s);
    tick_changes_map();
    if (g_ui.tell_ending) tell_ending(s);
    tick_script_build(s);
    tick_server_files(s);
    if (!g_ui.zip_wanted) return;
    if (const JobView job = job_view(s); job.over && !job.play) start_zip(s, job);
}

void play_entries(Shell& s, std::vector<MenuEntry>& out) {
    if (job_view(s).can_skip_lighting) out.push_back({.icon = ICON_LC_LIGHTBULB, .label = "Play without finished lighting", .run = [](Shell&) { skip_lighting(); }});
    if (game_running()) out.push_back({.icon = ICON_LC_REFRESH_CW, .label = "Close the game and start again", .run = restart_play});
    out.push_back({.icon = ICON_LC_MAP_PIN, .label = "Start at the team spawn points", .run = [](Shell&) { play_start_choice().kind = ui::PlayStart::Default; },
                   .checked = [](const Shell&) { return play_start_choice().kind == ui::PlayStart::Default; }});
    out.push_back({.icon = ICON_LC_VIDEO, .label = "Start where I am looking", .run = [](Shell&) { play_start_choice().kind = ui::PlayStart::Camera; },
                   .checked = [](const Shell&) { return play_start_choice().kind == ui::PlayStart::Camera; }});
    if (!play_spawns(s).empty()) {
        const bool chosen = play_start_choice().kind == ui::PlayStart::Spawn;
        out.push_back({.icon = ICON_LC_USER, .label = (chosen ? "Start at " + spawn_name(play_start_choice().spawn) : std::string("Start at one spawn point")) + "...",
                       .run = pick_play_spawn, .checked = [](const Shell&) { return play_start_choice().kind == ui::PlayStart::Spawn; }});
    }
    out.push_back({.icon = ICON_LC_USERS, .label = "Save a two-player test sheet", .run = save_two_player_sheet});
    out.push_back({.icon = ICON_LC_FILE_TEXT, .label = "What changed since the last Play...", .run = [](Shell& sh) { open_window(sh, "check_map", "changes"); }});
    if (has_game_log()) out.push_back({.icon = ICON_LC_SCROLL_TEXT, .label = "Open the game's log", .run = open_game_log});
}

}  // namespace echo::shell
