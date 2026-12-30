// First-run setup (F1): Welcome -> find the game -> build the game data cache -> plugins -> optional
// script compiler -> start from a template. Opens by itself while the editor has no game data, on the
// compiler page once at start when the script compiler is missing, and again from Help > Setup.
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <thread>

#include <echo/foundation/primitives.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/owned_dir.hpp>
#include <echo/distribution/play.hpp>
#include <echo/scripting/build.hpp>

#include <ui/derived_lighting.hpp>
#include <ui/lighting_derivation.hpp>
#include <ui/preflight.hpp>
#include <ui/session.hpp>
#include <ui/shell_layout.hpp>

#include <ui/play_job.hpp>

#include "commands.hpp"
#include "maps_window.hpp"
#include "new_layout.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "prefs_search.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
namespace {

constexpr const char* kWindow = "EchoConstruct Setup";
enum Page : int { Welcome, Game, Folder, Data, Plugins, Toolchain, Start, PageCount };
constexpr const char* kPageTitles[PageCount] = {"Welcome", "Echo VR", "Extract folder", "Game data", "Plugins", "Script tools", "Start"};

struct Extraction {
    dist::ExtractProgress progress;
    std::atomic<bool>     cancel{false};
    std::atomic<bool>     running{true};
    dist::ExtractResult   result;   // read only once `running` is false
    std::thread           worker;
    std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
    u64                   bytes_at_start{};

    ~Extraction() {
        cancel = true;
        if (worker.joinable()) worker.join();
    }
};

struct CacheMove {
    dist::ExtractProgress progress;
    std::atomic<bool>     cancel{false};
    std::atomic<bool>     running{true};
    dist::MoveResult      result;   // read only once `running` is false
    fs::path              corpus_name;   // the corpus folder's name inside the cache
    std::thread           worker;

    ~CacheMove() {
        cancel = true;
        if (worker.joinable()) worker.join();
    }
};

struct FirstRunUi {
    bool     open{};
    bool     focus{};
    int      page{Welcome};
    fs::path inspected;   // the game folder `build` and `data` describe
    fs::path inspected_root;   // the extract folder `cache_dir` was made for
    std::unique_ptr<CacheMove>     move;
    std::optional<fs::path>        pending_root;   // a newly chosen extract folder, waiting for "move" or "copy again"
    std::string                    folder_message;
    bool                           folder_ok{};
    dist::GameBuild                build;
    std::optional<dist::GameData>  data;
    std::string                    data_error;
    fs::path                       cache_dir;
    dist::CacheState               cache_state{dist::CacheState::Missing};
    u64                            still_needed{};
    std::optional<u64>             free_space;
    std::unique_ptr<Extraction>    extraction;
    std::string                    extraction_message;
    bool                           extraction_ok{};
    bool                           ready_known{};   // `ready` describes `ready_for`
    fs::path                       ready_for;
    bool                           ready{};
    std::string                    ready_code;
    std::string                    ready_problem;
    bool                           extract_retried{};   // SETUP.EXTRACT: a failed copy restarts once by itself
};

FirstRunUi& state() {
    static FirstRunUi ui;
    return ui;
}

std::string utf8(const fs::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

std::string gigabytes(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f GB", static_cast<double>(bytes) / 1e9);
    return text;
}

fs::path pick_folder(const fs::path& start) {
    const HRESULT    com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    fs::path         chosen;
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        IShellItem* folder = nullptr;
        if (!start.empty() && SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dialog->SetFolder(folder);
            folder->Release();
        }
        IShellItem* result = nullptr;
        if (SUCCEEDED(dialog->Show(GetActiveWindow())) && SUCCEEDED(dialog->GetResult(&result))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                chosen = path;
                CoTaskMemFree(path);
            }
            result->Release();
        }
        dialog->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return chosen;
}

fs::path pick_game_folder() { return pick_folder({}); }

bool has_game_exe(const fs::path& game) {
    std::error_code ec;
    return !game.empty() && fs::is_regular_file(dist::game_exe(game), ec);
}

// Nothing is created here: the cache folder is made, with its owner marker, only by the extraction.
void refresh_cache_facts(FirstRunUi& ui) {
    if (!ui.data) return;
    ui.cache_state = dist::corpus_cache_state(*ui.data, ui.cache_dir);
    ui.still_needed = dist::bytes_still_needed(*ui.data, ui.cache_dir);
    ui.free_space = dist::free_bytes(ui.cache_dir);
}

fs::path cache_root(const Shell& s) {
    const Result<fs::path> root = dist::editor_data_root();
    return dist::corpus_cache_root(root.has_value() ? root.value() : fs::path(), s.settings.extract_root);
}

// Reads the build and the data set of the chosen game folder once per folder and extract folder.
void inspect_game(const Shell& s, FirstRunUi& ui) {
    const fs::path game = game_folder();
    if ((game == ui.inspected && s.settings.extract_root == ui.inspected_root) || (ui.extraction && ui.extraction->running)) return;
    ui.inspected = game;
    ui.inspected_root = s.settings.extract_root;
    ui.build = {};
    ui.data.reset();
    ui.data_error.clear();
    if (!has_game_exe(game)) return;
    ui.build = dist::identify_game_build(game);
    Result<dist::GameData> data = dist::read_game_data(game);
    if (!data.has_value()) {
        ui.data_error = data.diagnostics().empty() ? "The game's data could not be read." : data.diagnostics().front().message;
        return;
    }
    ui.data = std::move(data.value());
    const fs::path root = cache_root(s);
    if (root.empty()) {
        ui.data_error = dist::editor_data_root().diagnostics().front().message;
        ui.data.reset();
        return;
    }
    ui.cache_dir = dist::corpus_cache_dir(root, ui.build.exe_md5);
    refresh_cache_facts(ui);
}

void start_extraction(Shell& s, FirstRunUi& ui) {
    if (!ui.data || (ui.extraction && ui.extraction->running) || ui.move) return;
    ui.extraction_message.clear();
    ui.ready_known = false;
    if (!s.settings.extract_root.empty()) {
        // The extract folder comes back if it was deleted; one that now holds someone else's files is refused.
        const Status made = dist::make_owned_dir(s.settings.extract_root);
        if (!made.ok()) {
            ui.extraction_ok = false;
            ui.extraction_message = made.diagnostics().front().message;
            return;
        }
    }
    if (ui.cache_state == dist::CacheState::Stale) {
        // A rebuild deletes the cache first: the saved setting must not outlive it, and the data this
        // session has open is never deleted under it.
        if (!s.settings.corpus.empty() && dist::may_lie_within(ui.cache_dir, s.settings.corpus)) forget_corpus(s);
        if (!s.session().corpus().empty() && dist::may_lie_within(ui.cache_dir, s.session().corpus())) {
            ui.extraction_ok = false;
            ui.extraction_message = "The editor is using this game data right now, so it cannot be replaced. Restart the editor: setup will "
                                    "open by itself and copy the game data again.";
            return;
        }
    }
    ui.extraction = std::make_unique<Extraction>();
    Extraction&          job = *ui.extraction;
    const dist::GameData& data = *ui.data;
    job.bytes_at_start = data.extracted_bytes() - ui.still_needed;
    job.worker = std::thread([&job, &data, game = ui.inspected, cache = ui.cache_dir, root = s.settings.extract_root] {
        try {
            job.result = dist::extract_corpus(data, game, cache, job.progress, job.cancel, {.extract_root = root});
        } catch (const std::exception& error) {
            job.result = {dist::ExtractOutcome::Failed,
                          Status({Diagnostic{Severity::Blocking, "SETUP.EXTRACT",
                                             std::string("The game data copy stopped on an unexpected error: ") + error.what(),
                                             echo::path_utf8(cache), {}}})};
        }
        job.running = false;
    });
}

// Called every frame while an extraction exists; applies the corpus once it completes.
void poll_extraction(Shell& s, FirstRunUi& ui) {
    if (!ui.extraction || ui.extraction->running) return;
    ui.extraction->worker.join();
    const dist::ExtractResult result = std::move(ui.extraction->result);
    ui.extraction.reset();
    ui.ready_known = false;
    refresh_cache_facts(ui);
    switch (result.outcome) {
    case dist::ExtractOutcome::Complete:
        ui.extraction_ok = true;
        ui.extraction_message = "The game data is ready.";
        use_corpus(s, dist::corpus_path(ui.cache_dir, *ui.data));
        if (new_layout() && !s.session().is_open() && !dialog_is_open()) open_window(s, "maps", "new");
        break;
    case dist::ExtractOutcome::Cancelled:
        ui.extraction_ok = false;
        ui.extraction_message = "Stopped. Press Continue to carry on from where it stopped.";
        break;
    case dist::ExtractOutcome::Failed:
        ui.extraction_ok = false;
        ui.extraction_message = result.status.diagnostics().empty() ? "The game data could not be copied." : result.status.diagnostics().front().message;
        if (!ui.extract_retried) {
            ui.extract_retried = true;
            log(s, LogLevel::Info, "Setup: the game data copy stopped (" + ui.extraction_message + "). Trying again from where it stopped.");
            start_extraction(s, ui);
            if (ui.extraction) return;
        }
        break;
    }
    log(s, ui.extraction_ok ? LogLevel::Success : LogLevel::Warning, "Setup: " + ui.extraction_message);
}

// Checked once per corpus path (it walks the cache), again after each extraction.
bool corpus_ready(const Shell& s) {
    FirstRunUi& ui = state();
    if (!ui.ready_known || ui.ready_for != s.settings.corpus) {
        const Status ready = dist::check_corpus_ready(s.settings.corpus, cache_root(s));
        ui.ready_known = true;
        ui.ready_for = s.settings.corpus;
        ui.ready = ready.ok();
        ui.ready_code = ready.ok() ? std::string() : ready.diagnostics().front().code;
        ui.ready_problem = ready.ok() ? std::string() : ready.diagnostics().front().message;
    }
    return ui.ready;
}

void status_line(bool ok, const std::string& text, ImU32 bad = tok::error) {
    ImGui::PushStyleColor(ImGuiCol_Text, ok ? tok::ok : bad);
    kit::TextUnformatted(kit::text(ok ? ICON_LC_CIRCLE_CHECK : ICON_LC_TRIANGLE_ALERT));
    ImGui::PopStyleColor();
    ImGui::SameLine();
    kit::TextWrapped(kit::format("%s", text.c_str()));
}

void dim_wrapped(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextWrapped(kit::format("%s", text));
    ImGui::PopStyleColor();
}

bool primary_button(const char* label, bool enabled = true) {
    ImGui::PushStyleColor(ImGuiCol_Button, tok::accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, tok::accent_hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, tok::accent_pressed);
    ImGui::PushStyleColor(ImGuiCol_Text, tok::bg_base);
    kit::BeginDisabled(!enabled, "why.setup.step_waiting");
    const bool pressed = new_layout() ? kit::Button(ui::shown_text(label), kit::Kind::Primary) : kit::Button(ui::shown_text(label));
    kit::EndDisabled();
    ImGui::PopStyleColor(4);
    return pressed;
}

void draw_welcome(const FirstRunUi& ui) {
    kit::TextWrapped(kit::format("%s", ui_text("setup.welcome")));
    ImGui::Spacing();
    dim_wrapped(ui_text("setup.welcome_steps"));
    if (!ui.extraction_ok && !ui.extraction_message.empty()) {
        ImGui::Spacing();
        status_line(false, ui.extraction_message, tok::warn);
    }
}

// The Echo VR folder row is Preferences' own (settings_panel.cpp), so Setup and Preferences cannot disagree.
void draw_game(Shell& s, FirstRunUi& ui) {
    for (const std::string& step : game_discovery().steps) dim_wrapped(step.c_str());
    ImGui::Spacing();
    const fs::path game = game_folder();
    if (!has_game_exe(game)) {
        status_line(false, ui_text("setup.game_missing"));
    } else {
        status_line(true, "Echo VR: " + utf8(game));
        if (ui.build.known) {
            status_line(true, "This is the Echo VR build the editor was made for.");
        } else {
            status_line(false, "Unknown Echo VR build (echovr.exe md5 " + ui.build.exe_md5 + "). " + ui_text("setup.unknown_build"), tok::warn);
        }
    }
    ImGui::Spacing();
    draw_preference_row(s, PrefRow::GameFolder);
}

// The cache the session's game data sits in, when the editor made it and it is finished: the copy a
// new extract folder can take along.
fs::path movable_cache(const Shell& s) {
    if (s.settings.corpus.empty()) return {};
    const fs::path cache = s.settings.corpus.parent_path();
    if (dist::in_left_behind_app_data(cache)) return {};
    return dist::is_owned_dir(cache) && dist::check_corpus_ready(s.settings.corpus, cache_root(s)).ok() ? cache : fs::path();
}

void apply_extract_root(Shell& s, FirstRunUi& ui, const fs::path& root) {
    if (!root.empty()) {
        const Status made = dist::make_owned_dir(root);
        if (!made.ok()) {
            ui.folder_ok = false;
            ui.folder_message = made.diagnostics().front().message;
            return;
        }
    }
    s.settings.extract_root = root;
    save_settings(s);
    ui.folder_ok = true;
    ui.folder_message = "Game data the editor extracts from now on goes in " + utf8(cache_root(s)) + ".";
}

void start_move(Shell& s, FirstRunUi& ui, const fs::path& root) {
    const fs::path from = movable_cache(s);
    apply_extract_root(s, ui, root);
    if (!ui.folder_ok || from.empty()) return;
    ui.move = std::make_unique<CacheMove>();
    CacheMove& job = *ui.move;
    job.corpus_name = s.settings.corpus.filename();
    job.worker = std::thread([&job, from, root] {
        try {
            job.result = dist::move_corpus_cache(from, root, job.progress, job.cancel);
        } catch (const std::exception& error) {
            job.result.status.add({Severity::Blocking, "SETUP.MOVE", std::string("Moving the game data stopped on an unexpected error: ") + error.what(),
                                   echo::path_utf8(from), {}});
        }
        job.running = false;
    });
}

void poll_move(Shell& s, FirstRunUi& ui) {
    if (!ui.move || ui.move->running) return;
    ui.move->worker.join();
    const dist::MoveResult result = std::move(ui.move->result);
    const fs::path         corpus_name = ui.move->corpus_name;
    ui.move.reset();
    ui.ready_known = false;
    ui.inspected.clear();
    const std::string problem = result.status.diagnostics().empty() ? std::string() : result.status.diagnostics().front().message;
    if (result.outcome == dist::ExtractOutcome::Complete) {
        use_corpus(s, result.cache_dir / corpus_name);
        ui.folder_ok = result.old_removed;
        ui.folder_message = "The game data is now in " + utf8(result.cache_dir) + "." +
                            (result.old_removed ? std::string() : " The old copy could not be removed: " + problem);
    } else {
        ui.folder_ok = false;
        ui.folder_message = result.outcome == dist::ExtractOutcome::Cancelled
                                ? "Moving stopped. The game data stays where it was; the partial copy was removed."
                                : "The game data was not moved, and stays where it was: " + problem;
    }
    log(s, ui.folder_ok ? LogLevel::Success : LogLevel::Warning, "Extract folder: " + ui.folder_message);
}

// Empty when nothing was picked, or when the pick can't hold the copy: folder_message then says why.
std::optional<fs::path> pick_extract_root(const Shell& s, FirstRunUi& ui) {
    const fs::path picked = pick_folder(s.settings.extract_root.empty() ? fs::path() : s.settings.extract_root.parent_path());
    if (picked.empty()) return std::nullopt;
    const Result<fs::path> accepted = dist::extract_root_for(picked, game_folder(), ui::executable_dir());
    if (accepted.has_value()) return accepted.value();
    ui.folder_ok = false;
    ui.folder_message = accepted.diagnostics().front().message;
    return std::nullopt;
}

bool stock_game(const dist::GameData& data) {
    return data.manifests.front().name == dist::kStockManifestName &&
           data.manifests.front().manifest.resources.size() == dist::kStockResourceCount;
}

// The extract folder: shown on setup's Extract folder page and in Settings. Picking a folder makes the
// editor's own "EchoConstruct Extract" folder inside it; the picked folder itself is never written to.
void draw_extract_folder(Shell& s, FirstRunUi& ui, bool in_setup) {
    const fs::path root = cache_root(s);
    status_line(!root.empty(), "Folder: " + (root.empty() ? std::string("none (LOCALAPPDATA is not set)") : utf8(root)) +
                                   (s.settings.extract_root.empty() ? " (the default)" : ""));
    const u64 needed = ui.data ? ui.data->extracted_bytes() : dist::kTypicalExtractBytes;
    std::string facts = "The game data needs about " + gigabytes(needed) + ".";
    if (const std::optional<u64> free = root.empty() ? std::nullopt : dist::free_bytes(root)) facts += " Free on that drive: " + gigabytes(*free) + ".";
    dim_wrapped(facts.c_str());

    if (ui.move) {
        CacheMove& job = *ui.move;
        const u64  done = job.progress.bytes_done;
        const u64  total = std::max<u64>(job.progress.bytes_total, 1);
        const std::string label = "Moving: " + gigabytes(done) + " of " + gigabytes(total);
        kit::ProgressBar(static_cast<float>(static_cast<double>(done) / static_cast<double>(total)), ImVec2(-1.f, 0.f), kit::opt_text(label.c_str()));
        kit::BeginDisabled(job.cancel, "why.setup.stopping");
        if (kit::Button(ICON_LC_CIRCLE_X "  Stop moving")) job.cancel = true;
        kit::EndDisabled();
        return;
    }

    if (ui.pending_root) {
        const fs::path target = *ui.pending_root;
        dim_wrapped(("You already have a copy of the game data in " + utf8(movable_cache(s)) +
                     ". Move it to the new folder, or copy it again from the game there (the old copy stays until you delete it).")
                        .c_str());
        if (primary_button(ICON_LC_FOLDER_INPUT "  Move it")) {
            ui.pending_root.reset();
            start_move(s, ui, target);
        }
        ImGui::SameLine();
        if (kit::Button(ICON_LC_DOWNLOAD "  Copy again from the game")) {
            ui.pending_root.reset();
            apply_extract_root(s, ui, target);
            if (ui.folder_ok && !in_setup) {
                open_first_run();
                state().page = Data;
            }
        }
        ImGui::SameLine();
        if (kit::Button("Cancel")) ui.pending_root.reset();
        return;
    }

    auto choose = [&](const fs::path& picked_root) {
        if (picked_root == s.settings.extract_root) return;
        if (movable_cache(s).empty()) {
            apply_extract_root(s, ui, picked_root);
        } else {
            ui.pending_root = picked_root;
        }
    };
    const bool busy = ui.extraction != nullptr;
    kit::BeginDisabled(busy, "why.setup.busy");
    if (kit::Button(ICON_LC_FOLDER_SEARCH "  Choose a folder...")) {
        if (const std::optional<fs::path> picked = pick_extract_root(s, ui)) choose(*picked);
    }
    item_tooltip("setup.extract_folder");
    ImGui::SameLine();
    kit::BeginDisabled(s.settings.extract_root.empty(), "why.setup.default_in_use");
    if (kit::Button(ICON_LC_REFRESH_CW "  Use the default")) choose({});
    kit::EndDisabled();
    kit::EndDisabled();
    if (!ui.folder_message.empty()) status_line(ui.folder_ok, ui.folder_message, tok::warn);
}

void draw_folder(Shell& s, FirstRunUi& ui) {
    kit::TextWrapped("Where should EchoConstruct put extracted game files?");
    ImGui::Spacing();
    dim_wrapped("The editor copies the game's files out of Echo VR once, so it can read them. By default they go in the editor's "
                "folder in your user profile. If you choose a folder, the editor makes a folder named \"EchoConstruct Extract\" inside "
                "it and keeps everything there; nothing else in the folder you choose is touched. You can change this later in Settings > Game.");
    ImGui::Spacing();
    draw_extract_folder(s, ui, true);
}

void draw_copy_progress(Extraction& job) {
    const u64   done = job.progress.bytes_done;
    const u64   total = std::max<u64>(job.progress.bytes_total, 1);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - job.started).count();
    const double rate = seconds > 1.0 ? static_cast<double>(done - std::min(done, job.bytes_at_start)) / seconds : 0.0;
    char         label[96];
    if (rate > 0.0) {
        std::snprintf(label, sizeof label, "%s of %s, about %.0f min left", gigabytes(done).c_str(), gigabytes(total).c_str(),
                      std::ceil(static_cast<double>(total - done) / rate / 60.0));
    } else {
        std::snprintf(label, sizeof label, "%s of %s", gigabytes(done).c_str(), gigabytes(total).c_str());
    }
    kit::ProgressBar(static_cast<float>(static_cast<double>(done) / static_cast<double>(total)), ImVec2(-1.f, 0.f), kit::opt_text(label));
    kit::BeginDisabled(job.cancel, "why.setup.stopping");
    if (kit::Button(ICON_LC_CIRCLE_X "  Cancel")) job.cancel = true;
    kit::EndDisabled();
    item_tooltip("setup.cancel");
}

void draw_data(Shell& s, FirstRunUi& ui) {
    if (!ui.data) {
        status_line(false, ui.data_error.empty() ? ui_text("setup.data_needs_game") : ui.data_error);
        return;
    }
    const dist::GameData& data = *ui.data;
    kit::TextWrapped(kit::format("%s", ui_text("setup.data_intro")));
    ImGui::Spacing();
    if (!stock_game(data)) status_line(false, ui_text("setup.data_modified"), tok::warn);
    dim_wrapped(("Size: " + gigabytes(data.extracted_bytes()) + " in " + std::to_string(data.resource_count()) + " files. Folder: " +
                 utf8(ui.cache_dir))
                    .c_str());

    if (ui.extraction) {
        draw_copy_progress(*ui.extraction);
        return;
    }

    if (ui.cache_state == dist::CacheState::Complete) {
        status_line(true, "The game data is ready.");
        if (s.settings.corpus != dist::corpus_path(ui.cache_dir, data)) use_corpus(s, dist::corpus_path(ui.cache_dir, data));
        return;
    }
    const Status disk = dist::check_disk_space(ui.still_needed, ui.free_space);
    if (ui.free_space) dim_wrapped(("Free on that drive: " + gigabytes(*ui.free_space) + ".").c_str());
    if (!disk.ok()) status_line(false, disk.diagnostics().front().message);
    if (ui.cache_state == dist::CacheState::Stale) dim_wrapped(ui_text("setup.data_stale"));
    const bool partial = ui.cache_state == dist::CacheState::Partial;
    if (primary_button(partial ? ICON_LC_DOWNLOAD "  Continue" : ICON_LC_DOWNLOAD "  Copy game data", disk.ok())) {
        ui.extract_retried = false;
        start_extraction(s, ui);
    }
    item_tooltip("setup.extract");
    if (!ui.extraction_message.empty()) status_line(ui.extraction_ok, ui.extraction_message);
}

// The new layout's one setup page: the game was found, and one button copies its files.
void draw_copy_page(Shell& s, FirstRunUi& ui) {
    kit::TextWrapped(kit::format("%s", ui_text("setup.copy_intro")));
    ImGui::Spacing();
    if (ui.extraction) {
        draw_copy_progress(*ui.extraction);
        dim_wrapped(ui_text("setup.copy_running"));
        return;
    }
    if (ui.cache_state == dist::CacheState::Complete) {
        use_corpus(s, dist::corpus_path(ui.cache_dir, *ui.data));
        return;
    }
    const bool partial = ui.cache_state == dist::CacheState::Partial;
    const bool fits = dist::check_disk_space(ui.still_needed, ui.free_space).ok();
    if (ui.cache_state == dist::CacheState::Stale) dim_wrapped(ui_text("setup.data_stale"));
    const std::string size = partial ? "Still to copy: " + gigabytes(ui.still_needed) + " of " + gigabytes(ui.data->extracted_bytes()) + "."
                                     : "This is done once. It copies " + gigabytes(ui.still_needed) + " and takes a few minutes. After that you pick your first map.";
    kit::TextWrapped(kit::format("%s", size.c_str()));
    const std::string where = "Folder: " + utf8(cache_root(s)) +
                              (ui.free_space ? " (" + gigabytes(*ui.free_space) + " free)" : std::string());
    dim_wrapped(where.c_str());
    ImGui::Spacing();
    if (!fits) status_line(false, "That drive is too full. Choose a folder on another drive, or free some space.");
    if (fits && primary_button(partial ? ICON_LC_DOWNLOAD "  Continue" : ICON_LC_DOWNLOAD "  Copy the game's files")) {
        ui.extract_retried = false;
        start_extraction(s, ui);
    }
    if (fits) ImGui::SameLine();
    const char* other = ICON_LC_FOLDER_SEARCH "  Another folder...";
    if (fits ? kit::Button(ui::shown_text(other)) : primary_button(other)) {
        if (const std::optional<fs::path> root = pick_extract_root(s, ui)) {
            apply_extract_root(s, ui, *root);
            ui.extraction_message.clear();
        }
    }
    if (!ui.folder_ok && !ui.folder_message.empty()) status_line(false, ui.folder_message, tok::warn);
    if (!ui.extraction_message.empty()) status_line(ui.extraction_ok, ui.extraction_message, tok::warn);
    if (!stock_game(*ui.data)) dim_wrapped(ui_text("setup.data_modified"));
}

void draw_plugins(Shell& s) {
    kit::TextWrapped(kit::format("%s", ui_text("setup.plugins_intro")));
    ImGui::Spacing();
    draw_install_setup(s);
}

void draw_toolchain() {
    kit::TextWrapped(kit::format("%s", ui_text("setup.toolchain_intro")));
    ImGui::Spacing();
    draw_toolchain_section();
    ImGui::Spacing();
    draw_toolchain_startup_option();
}

void draw_start(Shell& s, FirstRunUi& ui) {
    if (!corpus_ready(s)) {
        status_line(false, ui_text("setup.start_needs_data"));
        return;
    }
    kit::TextWrapped(kit::format("%s", ui_text("setup.start")));
    ImGui::Spacing();
    if (primary_button(ICON_LC_FILE_PLUS "  Start from a template...")) {
        ui.open = false;
        open_new_map_window();
        show_panel("GettingStarted");
    }
    item_tooltip("menu.file.new_template");
    ImGui::Spacing();
    kit::SubHeading(ui::shown_text(pref_section_title(PrefSection::PlayExport)));
    for (const PrefRowInfo& info : pref_rows())
        if (drawn_section(info.row) == PrefSection::PlayExport) draw_preference_row(s, info.row);
}

bool can_leave(const Shell& s, const FirstRunUi& ui) {
    switch (ui.page) {
    case Game: return has_game_exe(game_folder()) || corpus_ready(s);
    case Folder: return !ui.move && !ui.pending_root;
    case Data: return !ui.extraction && corpus_ready(s);
    default: return true;
    }
}

fs::path g_settings_root_override;

fs::path real_user_settings_file(std::string_view name) {
    const Result<fs::path> root = dist::editor_data_root();
    return root.has_value() ? root.value() / name : fs::path();
}

}  // namespace

fs::path user_settings_file(std::string_view name) {
    const fs::path file = g_settings_root_override.empty() ? real_user_settings_file(name) : g_settings_root_override / name;
    if (!file.empty()) {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
    }
    return file;
}

void set_settings_root(fs::path folder) { g_settings_root_override = std::move(folder); }

bool needs_first_run(const Shell& s) { return !corpus_ready(s); }

void drop_unfinished_corpus(Shell& s) {
    if (s.settings.corpus.empty() || corpus_ready(s)) return;
    FirstRunUi& ui = state();
    if (ui.ready_code != "SETUP.CACHE_UNFINISHED") return;
    ui.extraction_ok = false;
    ui.extraction_message = "The game data was not opened: " + ui.ready_problem + ".";
    log(s, LogLevel::Warning, "Setup: " + ui.extraction_message);
    s.settings.corpus.clear();
}

void open_first_run() {
    if (ask_new_home("first_run")) return;
    FirstRunUi& ui = state();
    ui.open = true;
    ui.focus = true;
    ui.page = Welcome;
    ui.inspected.clear();
}

void draw_extract_folder_setting(Shell& s) { draw_extract_folder(s, state(), false); }

void open_first_run_at_toolchain() {
    show_script_tools();
    open_first_run();
    state().page = Toolchain;
}

void tick_game_setup(Shell& s) {
    poll_extraction(s, state());
    poll_move(s, state());
}

bool game_copy_running() { return state().extraction != nullptr; }

void shutdown_first_run(Shell& s) {
    FirstRunUi& ui = state();
    ui.extraction.reset();
    if (!ui.move) return;
    CacheMove& job = *ui.move;
    job.cancel = true;
    job.worker.join();
    if (job.result.outcome == dist::ExtractOutcome::Complete) {
        // It was past stopping and the old copy is gone: without this the settings would still name it.
        s.settings.corpus = job.result.cache_dir / job.corpus_name;
        save_settings(s);
    }
    ui.move.reset();
}

bool draw_game_setup(Shell& s) {
    if (corpus_ready(s)) return true;
    FirstRunUi& ui = state();
    inspect_game(s, ui);
    if (ui.data) {
        draw_copy_page(s, ui);
        return false;
    }
    static std::string refused;
    status_line(false, ui.data_error.empty() ? ui_text("setup.game_missing") : ui.data_error);
    ImGui::Spacing();
    if (primary_button(ICON_LC_FOLDER_SEARCH "  Choose the Echo VR folder...")) {
        if (const fs::path picked = pick_game_folder(); !picked.empty()) {
            const Result<fs::path> accepted = ui::accept_game_folder_setting(picked);
            refused = accepted.has_value() ? std::string() : accepted.diagnostics().front().message;
            if (accepted.has_value()) {
                play_settings().game = accepted.value();
                refresh_install_checks();
                save_play_settings();
            }
        }
    }
    if (!refused.empty()) status_line(false, refused, tok::warn);
    return false;
}

void draw_first_run(Shell& s) {
    FirstRunUi& ui = state();
    poll_extraction(s, ui);
    poll_move(s, ui);
    if (!ui.open && take_toolchain_prompt()) open_first_run_at_toolchain();
    if (ui::take_toolchain_install_request()) open_toolchain_install();
    if (!ui.open) return;
    if (ui.page == Game || ui.page == Folder || ui.page == Data) inspect_game(s, ui);

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.45f), ImGuiCond_Appearing,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(px(620), px(420)), ImGuiCond_Appearing);
    if (ui.focus) {
        ImGui::SetNextWindowFocus();
        ui.focus = false;
    }
    bool keep_open = true;
    if (!kit::Begin(kit::label(kWindow), &keep_open, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::End();
        ui.open = keep_open;
        return;
    }
    for (int page = 0; page < PageCount; ++page) {
        if (page != 0) {
            ImGui::SameLine();
            kit::TextDisabled(kit::format(ICON_LC_CHEVRON_RIGHT));
            ImGui::SameLine();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, page == ui.page ? tok::accent : tok::text_dim);
        kit::TextUnformatted(kit::text(kPageTitles[page]));
        ImGui::PopStyleColor();
    }
    ImGui::Separator();

    const float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
    ImGui::BeginChild("page", ImVec2(0.f, -footer));
    kit::PushFont(kit::Font::Title);
    kit::TextUnformatted(kit::text(kPageTitles[ui.page]));
    kit::PopFont();
    switch (ui.page) {
    case Welcome: draw_welcome(ui); break;
    case Game: draw_game(s, ui); break;
    case Folder: draw_folder(s, ui); break;
    case Data: draw_data(s, ui); break;
    case Plugins: draw_plugins(s); break;
    case Toolchain: draw_toolchain(); break;
    case Start: draw_start(s, ui); break;
    }
    ImGui::EndChild();

    ImGui::Separator();
    kit::BeginDisabled(ui.page == Welcome || ui.extraction != nullptr || ui.move != nullptr, "why.setup.no_back");
    if (kit::Button(ICON_LC_ARROW_LEFT "  Back")) --ui.page;
    kit::EndDisabled();
    ImGui::SameLine();
    if (ui.page == Toolchain) {
        if (kit::Button("Skip")) ++ui.page;
        item_tooltip("setup.skip_toolchain");
        ImGui::SameLine();
    }
    if (ui.page + 1 < PageCount) {
        if (primary_button("Next  " ICON_LC_ARROW_RIGHT, can_leave(s, ui))) ++ui.page;
    } else if (kit::Button("Close")) {
        keep_open = false;
    }
    ImGui::End();
    ui.open = keep_open;
}

// `echo_editor --first-run-selftest <template stem> <map name>`: the wizard's steps without clicks,
// timed from start to an open template. Never installs into the game and never launches it.
int run_first_run_selftest(Shell& s, const std::string& stem, const std::string& map_name) {
    using clock = std::chrono::steady_clock;
    const auto  start = clock::now();
    auto        elapsed = [&] { return std::chrono::duration<double>(clock::now() - start).count(); };
    int         failures = 0;
    auto        check = [&](bool ok, const std::string& what) {
        std::printf("%s [%6.1f s] %s\n", ok ? "  ok" : "FAIL", elapsed(), what.c_str());
        failures += ok ? 0 : 1;
        return ok;
    };
    FirstRunUi& ui = state();
    if (!ui.extraction_message.empty()) std::printf("  setup says: %s\n", ui.extraction_message.c_str());
    check(needs_first_run(s), "a fresh profile has no game data, so setup opens by itself");

    const fs::path game = game_folder();
    if (!check(has_game_exe(game), "Echo VR found automatically: " + utf8(game))) return 1;
    std::map<std::string, std::pair<u64, fs::file_time_type>> before;
    for (const auto& e : fs::recursive_directory_iterator(game / "_data")) {
        if (e.is_regular_file()) before[echo::path_utf8(e.path())] = {e.file_size(), e.last_write_time()};
    }
    inspect_game(s, ui);
    check(ui.build.known, "echovr.exe md5 " + ui.build.exe_md5 + (ui.build.known ? " is the supported build" : " is NOT the supported build"));
    if (!check(ui.data.has_value(), "game data read: " + (ui.data ? std::to_string(ui.data->resource_count()) + " rows, " + gigabytes(ui.data->extracted_bytes()) : ui.data_error)))
        return 1;
    check(dist::check_disk_space(ui.still_needed, ui.free_space).ok(), "disk space: " + gigabytes(ui.still_needed) + " needed, " +
                                                                           (ui.free_space ? gigabytes(*ui.free_space) : std::string("unknown")) + " free");
    start_extraction(s, ui);
    while (ui.extraction) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        poll_extraction(s, ui);
    }
    check(ui.extraction_ok && corpus_ready(s), "game data extracted to " + utf8(s.settings.corpus) + ": " + ui.extraction_message);
    const fs::path saved = user_settings_file("echo_editor.ini");
    const fs::path real = real_user_settings_file("echo_editor.ini");
    check(fs::exists(saved), "settings saved to this run's own settings folder: " + utf8(saved));
    wchar_t        exe[MAX_PATH];
    const fs::path exe_folder = fs::path(std::wstring(exe, GetModuleFileNameW(nullptr, exe, MAX_PATH))).parent_path();
    const Result<fs::path> data_root = dist::editor_data_root();
    check(data_root.has_value() && real == data_root.value() / "echo_editor.ini" && real.parent_path() != exe_folder,
          "a real user's settings live per user, not beside the exe: " + utf8(real));
    check(saved != real && !fs::exists(real), "the real per-user settings were not written by the test: " + utf8(real));

    std::map<std::string, std::pair<u64, fs::file_time_type>> after;
    for (const auto& e : fs::recursive_directory_iterator(game / "_data")) {
        if (e.is_regular_file()) after[echo::path_utf8(e.path())] = {e.file_size(), e.last_write_time()};
    }
    check(before == after, "the game's _data folder is unchanged (" + std::to_string(after.size()) + " files)");

    for (const ui::PartCheck& part : install_checks()) {
        std::printf("  plugin %-12s %s%s\n", part.name.c_str(), part.ok ? "ok" : "missing: ", part.problem.c_str());
    }
    const Result<script::MsvcToolset> toolchain = script::find_script_toolset();
    std::printf("  script compiler: %s\n", toolchain.has_value() ? ("MSVC " + toolchain.value().version).c_str() : "not installed (optional)");

    check(!needs_first_run(s), "setup no longer needed");
    const Status created = new_from_template(s, stem, map_name);
    check(created.ok() && s.session().is_open(), "template " + stem + " open as new map " + map_name);

    ui::ShippedLightingReport lighting;
    if (const Result<bakes::LightAssignment> law = ui::global_light_law(); law.ok())
        lighting = ui::check_shipped_lighting(s.settings.corpus, s.settings.roster, law.value());
    else
        lighting.failures.push_back("the '*' law of bake_calibration.tsv does not read");
    if (lighting.failures.empty()) {
        std::printf("FIRST_RUN PASS solved lighting: %u of %u fitted stock levels hit; %u refused and %u unsolved show their reasons; %u without lightmaps\n",
                    lighting.fitted_hit, lighting.fitted, lighting.refused, lighting.unsolved, lighting.without_lightmaps);
    } else {
        std::printf("FIRST_RUN FAIL solved lighting: %s\n", lighting.failures.front().c_str());
        ++failures;
    }
    const double total = elapsed();
    std::printf("FIRST_RUN %s: %d failure(s), start to template open %.1f s (budget 600 s)\n", failures == 0 && total <= 600.0 ? "PASS" : "FAIL",
                failures, total);
    return failures == 0 && total <= 600.0 ? 0 : 1;
}

}  // namespace echo::shell
