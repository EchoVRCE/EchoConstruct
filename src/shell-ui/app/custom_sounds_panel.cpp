#include "custom_sounds_panel.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <windows.h>
#include <commdlg.h>

#include <imgui.h>
#include <lucide_icons.h>

#include <echo/foundation/primitives.hpp>
#include <echo/quest/quest_wwise_ids.hpp>
#include <ui/controller.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/play_job.hpp>
#include <ui/shell_layout.hpp>

#include "import_window.hpp"
#include "new_layout.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;

constexpr const char* kSaveFirst = "Save the map first, so the sound can be copied beside it.";

struct Change {
    std::string        name;
    std::optional<f32> volume_db, max_distance_m;
    std::optional<bool> positional_3d, loop;
    bool               remove = false;
    bool               regenerate = false;
};

// Which project sounds hold an id a Quest stock bank also owns, recomputed only when the ids or the Quest memo change.
struct QuestClashes {
    std::shared_ptr<const std::vector<u32>> quest_ids;
    std::vector<u32>                        checked;   // the bank id, then each sound's five ids, as last computed
    std::vector<std::string>                sounds;    // sorted
    bool                                    bank = false;
};

struct SoundsWindow {
    bool                 open = false;
    fs::path             pending_wav;   // picked, waiting for its name to be confirmed
    std::array<char, 64> pending_name{};
    bool                 new_loop = false;   // of the pending one, from the Import window
    bool                 new_3d = true;
    std::string          refusal;
    std::string          active_slider;   // "<sound>|<field>" while a slider is held; its value lives below
    f32                  active_value{};
    QuestClashes         clashes;
};
SoundsWindow g_window;

const QuestClashes& quest_clashes(Shell& s, SoundsWindow& w) {
    QuestClashes& c = w.clashes;
    std::shared_ptr<const std::vector<u32>> quest_ids;
    if (!s.settings.quest_packages.empty()) {
        quest_ids = quest::quest_wwise_ids_ready({s.settings.quest_packages, s.session().corpus().parent_path(), ui::quest_export_cache_dir()});
    }
    const ui::CustomSoundSet& set = s.session().custom_sounds();
    std::vector<u32> ids{set.bank_id};
    for (const ui::CustomSound& sound : set.sounds) ids.insert(ids.end(), {sound.ids.sound, sound.ids.media, sound.ids.event, sound.ids.action, sound.ids.attenuation});
    if (quest_ids == c.quest_ids && ids == c.checked) return c;
    c = QuestClashes{quest_ids, std::move(ids), {}, false};
    if (!quest_ids) return c;
    const auto held = [&](u32 id) { return std::ranges::binary_search(*quest_ids, id); };
    c.bank = !set.sounds.empty() && held(set.bank_id);
    for (const ui::CustomSound& sound : set.sounds) {
        const ui::CustomSoundIds& i = sound.ids;
        if (held(i.sound) || held(i.media) || held(i.event) || held(i.action) || held(i.attenuation)) c.sounds.push_back(sound.name);
    }
    return c;
}

bool clashes(const QuestClashes& c, const std::string& sound) { return c.bank || std::ranges::binary_search(c.sounds, sound); }

std::string quoted_list(const std::vector<std::string>& items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += i + 1 == items.size() ? " and " : ", ";
        out += "'" + items[i] + "'";
    }
    return out;
}

std::string counted(std::size_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); }

// "Regenerated 'horn': its event id changed, so its PC sound bank changes too; updated 2 placed sounds, 1 script sound
// setting and the scripts 'horn_door', 'lobby'. Export again."
std::string regenerated_line(const ui::SoundIdRegen& regen) {
    std::vector<std::string> sounds;
    bool event_changed = false;
    for (const ui::SoundIdChange& change : regen.changes) {
        if (change.role == "bank") continue;
        if (std::ranges::find(sounds, change.sound) == sounds.end()) sounds.push_back(change.sound);
        event_changed = event_changed || change.role == "event";
    }
    std::size_t placed = 0, settings = 0;
    std::vector<std::string> scripts;
    for (const ui::SoundRefChange& ref : regen.references) {
        if (ref.where.starts_with("the ambient sound")) ++placed;
        else if (ref.where.starts_with("a script sound setting")) ++settings;
        else if (const std::string graph = ref.where.substr(std::string_view("the script '").size(), ref.where.size() - std::string_view("the script ''").size());
                 std::ranges::find(scripts, graph) == scripts.end()) {
            scripts.push_back(graph);
        }
    }
    std::string line = "Regenerated " + (sounds.empty() ? std::string("the project's sound bank") : quoted_list(sounds)) + ": ";
    line += event_changed ? "an event id changed, so the PC sound bank changes too" : "only ids inside the sound bank changed";
    std::vector<std::string> updated;
    if (placed > 0) updated.push_back(counted(placed, "placed sound", "placed sounds"));
    if (settings > 0) updated.push_back(counted(settings, "script sound setting", "script sound settings"));
    if (!scripts.empty()) updated.push_back((scripts.size() == 1 ? "the script " : "the scripts ") + quoted_list(scripts));
    if (!updated.empty()) {
        line += "; updated ";
        for (std::size_t i = 0; i < updated.size(); ++i) line += (i == 0 ? "" : i + 1 == updated.size() ? " and " : ", ") + updated[i];
    }
    return line + ". Export again.";
}

bool name_char(unsigned c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

// A file stem as a sound name ([A-Za-z0-9_]{1,63}): each run of other characters becomes one '_'.
std::string sound_name_from_stem(std::string_view stem) {
    std::string name;
    for (const char c : stem) {
        if (name.size() == 63) break;
        if (name_char(static_cast<unsigned char>(c))) name += c;
        else if (!name.empty() && name.back() != '_') name += '_';
    }
    while (!name.empty() && name.back() == '_') name.pop_back();
    return name.empty() ? std::string("sound") : name;
}

int filter_name_char(ImGuiInputTextCallbackData* data) { return name_char(data->EventChar) ? 0 : 1; }

std::string first_message(std::span<const Diagnostic> diagnostics, std::string_view fallback) {
    for (const Diagnostic& d : diagnostics) {
        if (d.severity != Severity::Info && !d.message.empty()) return d.message;
    }
    return std::string(fallback);
}

void log_notes(Shell& s, std::span<const Diagnostic> diagnostics) {
    for (const Diagnostic& d : diagnostics) {
        if (d.severity != Severity::Info) log(s, log_level(d), d.message);
    }
}

fs::path pick_wav_file() {
    static constexpr wchar_t kFilter[] = L"WAV sounds (*.wav)\0*.wav\0All files\0*.*\0";
    wchar_t       buffer[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = kFilter;
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
    return GetOpenFileNameW(&ofn) ? fs::path(buffer) : fs::path{};
}

void begin_import(SoundsWindow& w, const fs::path& wav) {
    w.pending_wav = wav;
    w.refusal.clear();
    const std::string name = sound_name_from_stem(path_utf8(wav.stem()));
    w.pending_name.fill('\0');
    name.copy(w.pending_name.data(), w.pending_name.size() - 1);
}

std::optional<ui::CustomSound> finish_import(Shell& s, SoundsWindow& w) {
    const Result<const ui::CustomSound*> imported = s.controller.import_custom_sound(w.pending_wav, w.pending_name.data(), s.settings.quest_packages);
    if (!imported.ok() || imported.value() == nullptr) {
        w.refusal = first_message(imported.diagnostics(), "The sound was not imported.");
        return std::nullopt;
    }
    log_notes(s, imported.diagnostics());
    log(s, LogLevel::Info, "Imported the sound '" + imported.value()->name + "'. Pick it anywhere a game sound is picked.");
    w.pending_wav.clear();
    w.refusal.clear();
    return *imported.value();
}

void regenerate(Shell& s, SoundsWindow& w, std::optional<std::string> name) {
    const Result<ui::SoundIdRegen> done = s.controller.regenerate_custom_sound_ids(std::move(name), s.settings.quest_packages);
    if (!done.ok()) {
        w.refusal = first_message(done.diagnostics(), "The sound ids were not regenerated.");
        return;
    }
    w.refusal.clear();
    log(s, LogLevel::Info, done.value().changes.empty() ? std::string("The sound ids are already clear of the PC and Quest game's.")
                                                        : regenerated_line(done.value()));
}

void apply(Shell& s, SoundsWindow& w, const Change& change) {
    if (change.regenerate) {
        regenerate(s, w, change.name);
        return;
    }
    const Result<bool> done = change.remove ? s.controller.delete_custom_sound(change.name)
                                            : s.controller.set_custom_sound(change.name, change.volume_db, change.positional_3d,
                                                                            change.max_distance_m, change.loop);
    if (!done.ok()) {
        w.refusal = first_message(done.diagnostics(), "The sound '" + change.name + "' was not changed.");
        return;
    }
    w.refusal.clear();
    log_notes(s, done.diagnostics());
    if (change.remove) log(s, LogLevel::Info, "Deleted the sound '" + change.name + "'.");
}

// The slider keeps its own value while held; the project changes once, on release, so the sound catalog is
// rebuilt per edit rather than per frame.
bool edit_slider(SoundsWindow& w, const char* id, const std::string& key, f32 stored, f32 lo, f32 hi, const char* format,
                 ImGuiSliderFlags flags, f32& edited) {
    edited = w.active_slider == key ? w.active_value : stored;
    ImGui::SetNextItemWidth(-FLT_MIN);
    kit::SliderFloat(kit::label(id), &edited, lo, hi, kit::opt_text(format), flags | ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::IsItemActive()) {
        w.active_slider = key;
        w.active_value = edited;
    }
    const bool committed = ImGui::IsItemDeactivatedAfterEdit();
    if (ImGui::IsItemDeactivated() && w.active_slider == key) w.active_slider.clear();
    return committed;
}

void draw_pending_import(Shell& s, SoundsWindow& w) {
    kit::SubHeading("New sound");
    kit::TextDisabled(kit::format("%s", path_utf8(w.pending_wav.filename()).c_str()));
    kit::SetItemTooltip([&] { return kit::format("%s", path_utf8(w.pending_wav).c_str()); });
    ImGui::SetNextItemWidth(px(260));
    const bool entered = kit::InputText(kit::label("Name"), w.pending_name.data(), w.pending_name.size(),
                                          ImGuiInputTextFlags_CallbackCharFilter | ImGuiInputTextFlags_EnterReturnsTrue,
                                          filter_name_char);
    kit::SetItemTooltip([&] { return kit::format("%s", "The sound's name everywhere it is picked: letters, digits and _ only."); });
    const char* nameless = w.pending_name[0] == '\0' ? "Give the sound a name." : nullptr;
    const bool import = kit::Button(ICON_LC_IMPORT "  Import", kit::Kind::Primary, kit::Size::Sm, nullptr, ui::shown_text(nameless));
    ImGui::SameLine();
    if (kit::Button("Cancel", kit::Kind::Secondary, kit::Size::Sm)) {
        w.pending_wav.clear();
        w.refusal.clear();
        return;
    }
    if ((import || entered) && nameless == nullptr) finish_import(s, w);
    ImGui::Separator();
}

std::optional<Change> draw_sound_row(SoundsWindow& w, const ui::CustomSoundSet& set, const ui::CustomSound& sound, bool quest_clash) {
    std::optional<Change> change;
    const auto edit = [&]() -> Change& {
        if (!change) change = Change{.name = sound.name};
        return *change;
    };
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(sound.name.c_str()));
    kit::SetItemTooltip([&] { return kit::format("%s", path_utf8(set.wav_path(sound)).c_str()); });
    if (quest_clash) {
        kit::TextColored(to_vec4(tok::warn), "The Quest game has a sound with the same id");
        ImGui::SameLine();
        if (kit::Button(ICON_LC_REFRESH_CW " Regenerate", kit::Kind::Secondary, kit::Size::Sm)) edit().regenerate = true;
        kit::SetItemTooltip([] { return ui::UserText("Picks new ids for what clashes and updates every placed sound, script setting and "
                                                     "script that plays it, in one undo step. The PC sound bank changes too, so export again."); });
    }

    ImGui::TableNextColumn();
    f32 volume{};
    if (edit_slider(w, "##volume", sound.name + "|volume", sound.volume_db, -48.f, 12.f, "%.1f dB", 0, volume)) {
        edit().volume_db = volume;
    }
    kit::SetItemTooltip([&] { return kit::format("%s", "How loud the sound plays: 0 dB is the WAV as recorded. Ctrl+click to type a value."); });

    ImGui::TableNextColumn();
    bool positional = sound.positional_3d;
    if (kit::Checkbox(kit::label("##3d"), &positional)) edit().positional_3d = positional;
    kit::SetItemTooltip([&] { return kit::format("%s", "On: the sound comes from where it is placed and fades to silence at Max distance.\n"
                                "Off: every player hears it at the same level."); });

    ImGui::TableNextColumn();
    kit::BeginDisabled(!sound.positional_3d, "why.sound.custom_2d");
    f32 distance{};
    if (edit_slider(w, "##distance", sound.name + "|distance", sound.max_distance_m, 1.f, 500.f, "%.0f m",
                    ImGuiSliderFlags_Logarithmic, distance)) {
        edit().max_distance_m = distance;
    }
    kit::EndDisabled();
    if (sound.positional_3d) kit::SetItemTooltip([&] { return kit::format("%s", "Players farther than this hear nothing."); });

    ImGui::TableNextColumn();
    bool loop = sound.loop;
    if (kit::Checkbox(kit::label("##loop"), &loop)) edit().loop = loop;
    kit::SetItemTooltip([&] { return kit::format("%s", "On: the sound repeats until it is stopped. Off: it plays once."); });

    ImGui::TableNextColumn();
    if (kit::Button(ICON_LC_TRASH_2 "##delete", kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("##confirm_delete");
    kit::SetItemTooltip([&] { return kit::format("Delete '%s'", sound.name.c_str()); });
    if (ImGui::BeginPopup("##confirm_delete")) {
        kit::Text(kit::format("Delete the sound '%s'?", sound.name.c_str()));
        kit::TextDisabled(kit::format("%s", "Delete cannot be undone. Anything that plays it will name a missing sound."));
        if (kit::Button(ICON_LC_TRASH_2 "  Delete", kit::Kind::Danger, kit::Size::Sm)) {
            edit().remove = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (kit::Button("Cancel", kit::Kind::Secondary, kit::Size::Sm)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    return change;
}

void draw_sounds(Shell& s, SoundsWindow& w);

void draw_body(Shell& s, SoundsWindow& w) {
    const char* off = custom_sound_import_off_reason(s);
    if (kit::Button(ICON_LC_IMPORT "  Import Sound...", kit::Kind::Primary, kit::Size::Sm, nullptr, ui::shown_text(off))) {
        if (const fs::path wav = pick_wav_file(); !wav.empty()) begin_import(w, wav);
    }
    ImGui::SameLine();
    kit::TextDisabled(kit::format("%s", "WAV files. The map carries them in its own sound bank."));
    if (!w.pending_wav.empty()) draw_pending_import(s, w);
    draw_sounds(s, w);
}

void draw_sounds(Shell& s, SoundsWindow& w) {
    if (!w.refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", w.refusal.c_str()));

    const ui::CustomSoundSet& set = s.session().custom_sounds();
    if (set.empty()) {
        kit::TextWrapped(kit::format("%s", "No sounds of your own yet. Once you import one, you can pick it wherever you pick a game sound."));
        return;
    }
    const QuestClashes& quest = quest_clashes(s, w);
    if (quest.bank || !quest.sounds.empty()) {
        if (kit::Button(ICON_LC_REFRESH_CW "  Regenerate sound ids", kit::Kind::Secondary, kit::Size::Sm)) {
            regenerate(s, w, std::nullopt);
            return;   // the rows below would read the ids the regenerate just replaced
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", quest.bank ? "Your sounds and the Quest game's use the same id, so the map can't go on Quest yet. This fixes it."
                                             : "Some of your sounds and the Quest game's use the same id, so the map can't go on Quest yet. This fixes it.");
    }
    std::optional<Change> change;
    constexpr ImGuiTableFlags kTable = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("##project_sounds", 6, kTable)) {
        kit::TableSetupColumn(kit::label("Sound"), ImGuiTableColumnFlags_WidthStretch);
        kit::TableSetupColumn(kit::label("Volume"), ImGuiTableColumnFlags_WidthFixed, px(140));
        kit::TableSetupColumn(kit::label("3D"), ImGuiTableColumnFlags_WidthFixed);
        kit::TableSetupColumn(kit::label("Max distance"), ImGuiTableColumnFlags_WidthFixed, px(120));
        kit::TableSetupColumn(kit::label("Loop"), ImGuiTableColumnFlags_WidthFixed);
        kit::TableSetupColumn(kit::label("##delete"), ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableHeadersRow();
        for (const ui::CustomSound& sound : set.sounds) {
            ImGui::PushID(sound.name.c_str());
            if (std::optional<Change> row = draw_sound_row(w, set, sound, clashes(quest, sound.name))) change = std::move(row);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    // Applied after the loop: a delete or a catalog rebuild must not run under the row references.
    if (change) apply(s, w, *change);
}

}  // namespace

const char* custom_sound_import_off_reason(Shell& s) {
    if (!s.session().is_open()) return "Open or create a project first.";
    if (s.session().project_path().empty()) return kSaveFirst;
    return nullptr;
}

void pick_custom_sound_wav(Shell& s) {
    if (custom_sound_import_off_reason(s) != nullptr) return;
    if (const fs::path wav = pick_wav_file(); !wav.empty()) {
        begin_import(g_window, wav);
        g_window.open = true;
    }
}

void open_custom_sounds_window() {
    if (!ask_new_home("project_sounds")) g_window.open = true;
}

void draw_custom_sounds_window(Shell& s) {
    SoundsWindow& w = g_window;
    if (!w.open) return;
    if (!s.session().is_open()) {
        w = SoundsWindow{};
        return;
    }
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(view->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(px(640), px(380)), ImGuiCond_Appearing);
    if (kit::Begin(kit::label(ICON_LC_AUDIO_LINES "  Project Sounds###project_sounds"), &w.open, ImGuiWindowFlags_NoCollapse)) {
        draw_body(s, w);
    }
    ImGui::End();
}

// ---- The Import window's page (import_window.cpp). The old window stays shut while it draws.

bool begin_sound_import(const fs::path& file) {
    std::string type = path_utf8(file.extension());
    std::ranges::transform(type, type.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (type != ".wav") return false;
    begin_import(g_window, file);
    g_window.open = false;
    g_window.new_loop = false;
    g_window.new_3d = true;
    return true;
}

void drop_sound_import() {
    g_window.pending_wav.clear();
    g_window.refusal.clear();
}

void draw_sound_import(Shell& s) {
    SoundsWindow& w = g_window;
    kit::TextDisabled(kit::format("%s", path_utf8(w.pending_wav.filename()).c_str()));
    std::string name = w.pending_name.data();
    if (text_field(kit::label("Name"), name)) {
        name = sound_name_from_stem(name);
        w.pending_name.fill('\0');
        name.copy(w.pending_name.data(), w.pending_name.size() - 1);
    }
    bool on = false;
    if (switch_field(kit::label("Repeat"), w.new_loop, on)) w.new_loop = on;
    if (switch_field(kit::label("Comes from where it stands"), w.new_3d, on)) w.new_3d = on;
    item_tooltip("import_window.sound_3d");
    if (s.session().project_path().empty()) {
        kit::TextWrapped(kit::format("%s", ui_text("import_window.save_first")));
        if (kit::Button("Save my map...", kit::Kind::Secondary, kit::Size::Sm)) save(s);
    }
    if (!w.refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", w.refusal.c_str()));
}

std::string sound_import_waits(Shell& s) {
    if (s.session().is_open() && s.session().project_path().empty()) return "Save your map first. The sound is kept beside it.";
    const char* off = custom_sound_import_off_reason(s);
    return off != nullptr ? off : "";
}

bool finish_sound_import(Shell& s, bool place) {
    SoundsWindow& w = g_window;
    ui::BatchScope step(s.controller, "Import a sound", false);
    const std::optional<ui::CustomSound> imported = finish_import(s, w);
    if (!imported) return false;
    const ui::CustomSound& sound = *imported;
    if (const Result<bool> set = s.controller.set_custom_sound(sound.name, std::nullopt, w.new_3d, std::nullopt, w.new_loop); !set.ok())
        log_notes(s, set.diagnostics());
    if (!place) {
        step.commit();
        message(s, sound.name + " is in the Library, under Sounds.");
        return true;
    }
    Trs at;
    at.pos = point_in_view(s);
    const Status               placed = s.controller.add_ambient_sound(sound.ids.event, at);
    const std::vector<ActorId> picked(s.controller.selection().actors().begin(), s.controller.selection().actors().end());
    step.commit();   // puts the old selection back
    if (placed.ok()) s.controller.select(picked, ui::SelectMode::Replace);
    message(s, placed.ok() ? sound.name + " is in your map." : first_message(placed.diagnostics(), "The sound is in the Library, but could not be placed."));
    return true;
}

void draw_own_sounds(Shell& s) { draw_sounds(s, g_window); }

namespace {

// The user's own sounds, then the map's: music, echo areas and what the original level plays.
void draw_sounds_tool(Shell& s) {
    kit::SubHeading("My sounds");
    draw_body(s, g_window);
    ImGui::Spacing();
    if (kit::Button(ICON_LC_LIBRARY "  Place a sound from the Library", kit::Kind::Secondary, kit::Size::Sm)) open_library(s, "sounds");
    ImGui::Spacing();
    ImGui::Separator();
    const std::span<const MapSection> sections = layout_detail::map_sections();
    if (const auto sound = std::ranges::find(sections, std::string_view("sound"), &MapSection::id); sound != sections.end()) sound->body(s);
}

const ToolWindowRegistration kSoundsTool(
    {.id = "sounds", .title = "Sounds", .icon = ICON_LC_VOLUME_2, .group = kToolsEdit, .order = 4, .size = {720, 600}, .least = {420, 300}, .body = draw_sounds_tool});

}  // namespace

}  // namespace echo::shell
