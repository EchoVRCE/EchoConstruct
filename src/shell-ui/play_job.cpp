#include <ui/play_job.hpp>

#include <ui/map_programs.hpp>
#include <ui/preflight.hpp>

#include <deque>
#include <format>
#include <functional>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include <echo/scripting/build.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/object_names.hpp>
#include <ui/object_ref.hpp>
#include <ui/publish_info.hpp>
#include <echo/scripting/toolchain_install.hpp>
#include <ui/share_info.hpp>

#include <echo/nevr/nevr_local.hpp>
#include <ui/unbaked_imports.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/persistence/minted_name.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>

#include <ui/bake_job.hpp>
#include <ui/map_file_open.hpp>
#include <ui/quest_merge_stage.hpp>
#include <ui/quest_report_page.hpp>
#include <ui/quest_pc_only.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/quest_script_promote.hpp>
#include <ui/scripts_by_others.hpp>
#include <ui/duplicate_asset.hpp>
#include <ui/headset_export.hpp>
#include <ui/runtime_manager.hpp>
#include <ui/session.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include <echo/bakes/bake.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/renderer/bake.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/level_family.hpp>
#include <echo/distribution/game_maps.hpp>
#include <echo/distribution/play.hpp>
#include <echo/evr/test_start.hpp>
#include <echo/distribution/stock_facts.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/publish/publish.hpp>
#include <echo/importers/carry.hpp>
#include <echo/codecs/resource_refs.hpp>
#include <echo/distribution/nevrmap_writer.hpp>
#include <ui/editor_stock_facts.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/apply_overrides.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/missing_scripts.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/quest/quest_nevrmap_writer.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/quest_pack_writer.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/quest_stock_files.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/quest/steps_texture.hpp>
#include <echo/quest/texture_quest_encode.hpp>
#include <echo/spec-registry/registry.hpp>
#include <charconv>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace echo {
// placement_stage.cpp; bake_stage.hpp does not declare it yet.
std::vector<std::string> statics_needing_lightmap_rebake(const model::Document&);
}  // namespace echo

namespace echo::ui {
namespace fs = std::filesystem;

namespace {

constexpr std::wstring_view kEchoFolder = L"Software\\ready-at-dawn-echo-arena";

std::optional<std::wstring> registry_string(HKEY key, const wchar_t* value) {
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(key, value, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS || type != REG_SZ || bytes == 0) {
        return std::nullopt;
    }
    std::wstring text(bytes / sizeof(wchar_t), L'\0');
    if (RegQueryValueExW(key, value, nullptr, nullptr, reinterpret_cast<BYTE*>(text.data()), &bytes) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    while (!text.empty() && text.back() == L'\0') text.pop_back();
    return text;
}

// The Oculus app stores a library as \\?\Volume{guid}\rest; the drive letter is what people know.
fs::path with_drive_letter(const std::wstring& path) {
    constexpr std::wstring_view prefix = L"\\\\?\\Volume{";
    if (!path.starts_with(prefix)) return path;
    const std::size_t end = path.find(L"}\\");
    if (end == std::wstring::npos) return path;
    const std::wstring volume = path.substr(0, end + 2);
    wchar_t            names[MAX_PATH + 1]{};
    DWORD              length = 0;
    if (!GetVolumePathNamesForVolumeNameW(volume.c_str(), names, MAX_PATH, &length) || names[0] == L'\0') return path;
    return fs::path(names) / path.substr(end + 2);
}

bool has_game(const fs::path& install_root) {
    std::error_code ec;
    return fs::is_regular_file(dist::game_exe(install_root), ec);
}

std::string megabytes(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

std::string seconds(double ms) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f s", ms / 1000.0);
    return text;
}

std::string upper(std::string_view id) {
    std::string out(id);
    for (char& c : out) c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    return out;
}

// A Diagnostic from lower layers can start lowercase and carry no full stop; the Console and Issues
// show sentences.
std::string sentence(std::string text) {
    const std::string_view first_word = std::string_view(text).substr(0, text.find(' '));
    const bool             file_name = first_word.find('.') != std::string_view::npos;   // "echovr.exe is not..."
    if (!file_name && !text.empty() && text.front() >= 'a' && text.front() <= 'z') text.front() = static_cast<char>(text.front() - 'a' + 'A');
    if (!text.empty() && text.back() != '.' && text.back() != '?' && text.back() != '!') text += '.';
    return text;
}

bool process_alive(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
}

// Folders named for a process that has exited; a reused pid only keeps a folder longer.
void remove_orphaned_build_folders(const fs::path& play) {
    std::error_code ec;
    for (fs::directory_iterator it(play, ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring name = it->path().filename().wstring();
        if (name.empty() || name.size() > 10 || name.find_first_not_of(L"0123456789") != std::wstring::npos) continue;
        const unsigned long long pid = std::stoull(name);
        if (pid > MAXDWORD || pid == GetCurrentProcessId() || process_alive(static_cast<DWORD>(pid))) continue;
        std::error_code removed;
        fs::remove_all(it->path(), removed);
    }
}

// One folder per editor process: two editors exporting the same map name would otherwise write over
// each other's map file and staging folder.
fs::path build_folder() {
    static const fs::path folder = [] {
        const fs::path play = fs::temp_directory_path() / "echo_editor" / "play";
        remove_orphaned_build_folders(play);
        return play / std::to_string(GetCurrentProcessId());
    }();
    return folder;
}

}  // namespace

std::vector<fs::path> oculus_library_roots(const fs::path& registry_hive) {
    HKEY hive = nullptr;
    if (!registry_hive.empty() && RegLoadAppKeyW(registry_hive.c_str(), &hive, KEY_READ, 0, 0) != ERROR_SUCCESS) return {};
    HKEY       libraries = nullptr;
    const LONG opened = hive ? RegOpenKeyExW(hive, L"Libraries", 0, KEY_READ, &libraries)
                             : RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Oculus VR, LLC\\Oculus\\Libraries", 0, KEY_READ, &libraries);
    std::vector<fs::path> roots;
    if (opened == ERROR_SUCCESS) {
        wchar_t name[256];
        for (DWORD i = 0;; ++i) {
            DWORD length = static_cast<DWORD>(std::size(name));
            if (RegEnumKeyExW(libraries, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            HKEY library = nullptr;
            if (RegOpenKeyExW(libraries, name, 0, KEY_READ, &library) != ERROR_SUCCESS) continue;
            if (auto path = registry_string(library, L"Path")) roots.push_back(with_drive_letter(*path));
            if (auto original = registry_string(library, L"OriginalPath")) roots.emplace_back(*original);
            RegCloseKey(library);
        }
        RegCloseKey(libraries);
    }
    if (hive) RegCloseKey(hive);
    return roots;
}

std::vector<fs::path> default_oculus_libraries() {
    std::vector<fs::path> libraries;
    for (const wchar_t* variable : {L"ProgramFiles", L"ProgramFiles(x86)"}) {
        wchar_t*    value = nullptr;
        std::size_t length = 0;
        if (_wdupenv_s(&value, &length, variable) != 0 || value == nullptr) continue;
        const fs::path library = fs::path(value) / L"Oculus" / L"Software";
        std::free(value);
        if (std::find(libraries.begin(), libraries.end(), library) == libraries.end()) libraries.push_back(library);
    }
    return libraries;
}

// Links inside the game folder count too: what the editor puts there lands beside echovr.exe.
static bool game_in_test_copy(const fs::path& game) { return dist::in_test_copy(game) && dist::in_test_copy(dist::game_exe(game)); }

GameSearchPlaces game_search_places(const fs::path& saved) {
    if (dist::test_copy()) {
        const fs::path game = dist::in_test_copy(saved) ? dist::game_root(saved) : fs::path{};
        return {game_in_test_copy(game) ? game : fs::path{}, {}, {}};
    }
    // A self-test that points Settings at a non-install must not be handed the real game found elsewhere.
    // With nothing saved it searches as the editor does: an export needs the game's stock index.
    if (dist::game_launch_forbidden() && !saved.empty()) return {saved, {}, {}};
    return {saved, oculus_library_roots(), default_oculus_libraries()};
}

GameDiscovery discover_game(const GameSearchPlaces& places) {
    GameDiscovery found;
    const auto    finish = [&](const fs::path& folder, GameSource source, std::string step) {
        found.folder = folder;
        found.source = source;
        found.steps.push_back(std::move(step));
        return found;
    };
    const auto first_with_game = [](const std::vector<fs::path>& libraries) -> std::optional<fs::path> {
        for (const fs::path& library : libraries) {
            if (has_game(library / kEchoFolder)) return library / kEchoFolder;
        }
        return std::nullopt;
    };
    const auto listed = [](const std::vector<fs::path>& folders) {
        std::string text;
        for (const fs::path& folder : folders) text += (text.empty() ? "" : ", ") + echo::path_utf8(folder);
        return text;
    };

    const fs::path saved_root = dist::game_root(places.saved);
    if (places.saved.empty()) {
        found.steps.push_back("No Echo VR folder is saved in Settings yet.");
    } else if (!saved_root.empty()) {
        return finish(saved_root, GameSource::Saved, "Using the Echo VR folder saved in Settings: " + echo::path_utf8(saved_root) + ".");
    } else {
        found.steps.push_back("The folder saved in Settings (" + echo::path_utf8(places.saved) +
                              ") has no bin\\win10\\echovr.exe any more, so the editor looked for Echo VR elsewhere.");
    }

    if (places.oculus_libraries.empty()) {
        found.steps.push_back("The Oculus app has no game libraries registered on this PC.");
    } else if (const std::optional<fs::path> game = first_with_game(places.oculus_libraries)) {
        return finish(*game, GameSource::OculusLibrary, "Found Echo VR in your Oculus library: " + echo::path_utf8(*game) + ".");
    } else {
        found.steps.push_back("Echo VR is not in your Oculus libraries (" + listed(places.oculus_libraries) + ").");
    }

    if (const std::optional<fs::path> game = first_with_game(places.default_libraries)) {
        return finish(*game, GameSource::DefaultFolder, "Found Echo VR in the default Oculus folder: " + echo::path_utf8(*game) + ".");
    }
    if (!places.default_libraries.empty()) {
        found.steps.push_back("Echo VR is not in the default Oculus folder (" + listed(places.default_libraries) + ").");
    }
    found.steps.push_back("Echo VR was not found automatically. Choose its folder: the one that holds "
                          "bin\\win10\\echovr.exe, usually Software\\ready-at-dawn-echo-arena inside your Oculus library.");
    return found;
}

std::optional<fs::path> detect_game_install() { return discover_game(game_search_places({})).folder; }

Result<fs::path> accept_picked_game_folder(const fs::path& picked) {
    const std::vector outside{Diagnostic{Severity::Blocking, "TEST_COPY", dist::kTestCopyRefusal, {}, {}}};
    if (dist::test_copy() && !dist::in_test_copy(picked)) return outside;
    if (picked.empty()) {
        return std::vector{Diagnostic{Severity::Blocking, "GAME.NO_FOLDER", "No folder was chosen. Choose the Echo VR folder.", {}, {}}};
    }
    for (const fs::path& candidate : {picked, picked / kEchoFolder, picked / L"ready-at-dawn-echo-arena"}) {
        const fs::path root = dist::game_root(candidate);
        if (root.empty()) continue;
        if (dist::test_copy() && !game_in_test_copy(root)) return outside;
        return root;
    }
    return std::vector{Diagnostic{Severity::Blocking, "GAME.NOT_ECHO_VR",
                                  echo::path_utf8(picked) + " does not hold Echo VR: bin\\win10\\echovr.exe is not in it. Choose the "
                                                    "ready-at-dawn-echo-arena folder, usually inside your Oculus library's Software folder.",
                                  echo::path_utf8(picked), {}}};
}

Result<fs::path> accept_game_folder_setting(const fs::path& entered) {
    if (entered.empty()) return fs::path{};
    return accept_picked_game_folder(entered);
}

static constexpr std::string_view kWhereToFixIt = " Settings > Game does that.";

static std::string runtime_not_ready(const evr::Installed& found) {
    switch (found.state) {
        case evr::State::Ready: return {};
        case evr::State::OldRuntime:
        case evr::State::Both: return "This game still uses nEVR. Play needs EVR-Runtime instead: take nEVR out and install EVR-Runtime." + std::string(kWhereToFixIt);
        case evr::State::ForeignHid: return "Another mod uses the game's file hid.dll, which EVR-Runtime needs. Take that mod out, then install EVR-Runtime in Settings > Game.";
        case evr::State::Damaged: return "EVR-Runtime isn't complete, so Echo VR can't load your map. Install it again." + std::string(kWhereToFixIt);
        case evr::State::OwnBuild: return kOwnBuildText;
        case evr::State::None: break;
    }
    return "Echo VR needs EVR-Runtime to load your map. Install it once." + std::string(kWhereToFixIt);
}

static std::string test_start_problem(const evr::Problem& refused) {
    using R = evr::Reason;
    evr::Installed found;
    switch (refused.reason) {
        case R::NevrPresent: found.state = evr::State::Both; break;
        case R::ForeignHidDll: found.state = evr::State::ForeignHid; break;
        case R::RuntimeDamaged: found.state = evr::State::Damaged; break;
        case R::NotInstalled: break;
        default: return runtime_problem(refused);
    }
    return runtime_not_ready(found);
}

static bool has_older_map_loader(const fs::path& bin, const evr::Seams& runtime_parts) {
    return has_older_map_loader(evr::inspect(bin, false, runtime_parts));
}

std::optional<RuntimeNeed> runtime_need(const evr::Installed& found, bool older_loader, bool scripts) {
    const std::string needs = "This map has scripts. To play it, Echo VR needs EVR-Runtime with the new map loader.";
    const bool        own = !found.own_build.empty();
    const bool        usable = found.state == evr::State::Ready || found.state == evr::State::OwnBuild;
    if (usable && scripts && older_loader) {
        if (own) {
            return RuntimeNeed{needs + " Your own build of EVR-Runtime has an older map loader. Build it again with the new one, or install the "
                                       "official EVR-Runtime in Settings > Game.", {}, true};
        }
        return RuntimeNeed{needs + " The one in this game is older. Install the newest one in Settings > Game. If a version with the new map loader "
                                   "isn't out yet, you are told there. Until then you can play maps without scripts.", {}, true};
    }
    if (found.state == evr::State::Ready) return std::nullopt;
    if (found.state == evr::State::OwnBuild) return RuntimeNeed{runtime_not_ready(found), found.own_build, false};
    if (found.state == evr::State::None && scripts)
        return RuntimeNeed{needs + " This game has no EVR-Runtime yet. Install it once." + std::string(kWhereToFixIt), {}, true};
    return RuntimeNeed{runtime_not_ready(found), {}, found.state == evr::State::None || found.state == evr::State::Damaged};
}

std::optional<RuntimeNeed> runtime_need(const fs::path& install_root, bool scripts, const evr::Seams& runtime_parts) {
    std::error_code ec;
    const fs::path  game = dist::game_exe(install_root);
    if (!fs::is_regular_file(game, ec)) return std::nullopt;
    const evr::Installed found = evr::inspect(game.parent_path(), false, runtime_parts);
    return runtime_need(found, has_older_map_loader(found), scripts);
}

std::vector<PartCheck> check_install(const fs::path& install_root, const evr::Seams& runtime_parts) {
    std::error_code        ec;
    std::vector<PartCheck> parts;

    PartCheck game{InstallPart::Game, "Echo VR", dist::game_exe(install_root)};
    game.ok = fs::is_regular_file(game.file, ec);
    if (!game.ok) game.problem = "Echo VR was not found here. In Settings, choose the folder that holds bin\\win10\\echovr.exe.";
    parts.push_back(std::move(game));

    const fs::path       bin = dist::game_exe(install_root).parent_path();
    const evr::Installed found = evr::inspect(bin, false, runtime_parts);
    PartCheck            runtime{InstallPart::Runtime, "EVR-Runtime", bin / "hid.dll"};
    runtime.ok = found.state == evr::State::Ready;
    if (!runtime.ok) runtime.problem = runtime_not_ready(found);
    if (found.state == evr::State::OwnBuild) runtime.own_build = found.own_build;
    parts.push_back(std::move(runtime));
    return parts;
}

std::vector<std::string> game_version_question(const fs::path& install_root, bool version_check_on) {
    if (!version_check_on) return {};
    dist::GameVersionCheck version = dist::check_game_version(dist::game_exe(install_root));
    return version.readable ? std::move(version.differences) : std::vector<std::string>{};
}

std::string_view stage_name(JobStage stage) {
    switch (stage) {
    case JobStage::Exporting: return "Exporting the map";
    case JobStage::Installing: return "Installing the map";
    case JobStage::Launching: return "Starting Echo VR";
    case JobStage::Loading: return "Loading the map";
    case JobStage::InGame: return "In game";
    case JobStage::Finished: return "Done";
    case JobStage::Failed: return "Failed";
    case JobStage::Cancelled: return "Cancelled";
    case JobStage::BakingPreview: return "Taking a quick look at the lighting";
    case JobStage::BakingFinal: return "Finishing the lighting";
    }
    return "";
}

namespace {

// The machine lock nests inside this process, so it does not keep two of its bakes apart: wait for the other one.
bool wait_for_bakes_in_process(const std::atomic<bool>& cancel) {
    while (gpusafe::exclusive_jobs() > 0) {
        if (cancel) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return true;
}

// Work a bounded wait gave up on may still be running on the GPU; the game must not start beside it. False: cancelled.
bool wait_for_parked_gpu_work(const std::atomic<bool>& cancel) {
    while (gpusafe::GpuParking::instance().in_flight() > 0) {
        if (cancel) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return true;
}

// An export whose Final bake failed and has no fallback lighting (or the fallback is off) stops there.
std::vector<Diagnostic> export_bake_refusal(std::vector<Diagnostic> why) {
    for (Diagnostic& d : why) {
        if (d.severity != Severity::Blocking || d.code == "BAKE.NO_DXR" || d.code == "BAKE.UNSUPPORTED") continue;
        std::string reason = d.message;
        while (!reason.empty() && (reason.back() == '.' || reason.back() == ' ')) reason.pop_back();
        d.code = "BAKE.FAILED";
        d.message = "Export stopped: the lighting could not be finished (" + reason + "). Nothing was written.";
    }
    return why;
}

}  // namespace

// Quest report subjects (QuestEmitInput::name_of): the export's own level and sound names, the map's actor names,
// then the editor's name table for stock rows. "" for a hash none of them names; the report then shows the hex id.
std::function<std::string(u64)> quest_row_names(const NameTable& names, const model::Document& doc, std::span<const std::string> known) {
    if (perf::mutant("quest-name-of-unset")) return {};
    auto own = std::make_shared<std::unordered_map<u64, std::string>>();
    for (const std::string& name : known) own->try_emplace(static_cast<u64>(rad_hash(name)), name);
    for (const model::Actor& actor : doc.actors) {
        if (!actor.name.empty()) own->try_emplace(static_cast<u64>(rad_hash(actor.name)), actor.name);
    }
    return [own, &names](u64 hash) {
        const auto found = own->find(hash);
        return found != own->end() ? found->second : std::string(names.lookup(hash));
    };
}

namespace {

namespace quest = echo::quest;

// play_job.hpp is frozen for the Quest train, so a running Quest half is reached through this table.
struct RunningQuest {
    quest::QuestEmitProgress* progress{};
    std::stop_source          stop;   // ends a script check
};
std::mutex                                       g_quest_cancel_mutex;
std::unordered_map<const PlayJob*, RunningQuest> g_quest_cancel;

void signal_quest_cancel(const PlayJob* job) {
    const std::lock_guard lock(g_quest_cancel_mutex);
    if (const auto it = g_quest_cancel.find(job); it != g_quest_cancel.end()) {
        it->second.progress->cancel = true;
        it->second.stop.request_stop();
    }
}

// The part of the running Quest half's pictures that is converted; below 0 while it does something else.
float quest_pictures_done(const PlayJob* job) {
    const std::lock_guard lock(g_quest_cancel_mutex);
    const auto            it = g_quest_cancel.find(job);
    if (it == g_quest_cancel.end()) return -1.f;
    const quest::QuestEmitProgress& progress = *it->second.progress;
    const u32                       total = progress.textures_total;
    if (total == 0 || progress.phase != static_cast<u8>(quest::EmitPhase::Textures)) return -1.f;
    return static_cast<float>(progress.textures_done) / static_cast<float>(total);
}

class QuestCancelLink {
public:
    QuestCancelLink(const PlayJob* job, quest::QuestEmitProgress& progress, std::stop_source stop, const std::atomic<bool>& cancelled) : job_(job) {
        {
            const std::lock_guard lock(g_quest_cancel_mutex);
            g_quest_cancel[job_] = {&progress, std::move(stop)};
        }
        if (cancelled) signal_quest_cancel(job_);   // a cancel that came before the link
    }
    ~QuestCancelLink() {
        const std::lock_guard lock(g_quest_cancel_mutex);
        g_quest_cancel.erase(job_);
    }
    QuestCancelLink(const QuestCancelLink&) = delete;
    QuestCancelLink& operator=(const QuestCancelLink&) = delete;

private:
    const PlayJob* job_;
};

}  // namespace

std::filesystem::path quest_export_cache_dir() { return std::filesystem::temp_directory_path() / "echo_editor" / "quest_export_cache"; }

std::filesystem::path pc_export_file(const std::filesystem::path& map_folder, const std::string& map_name) {
    return map_folder / echo::path_from_utf8(map_name + " for PC") / echo::path_from_utf8(map_name + std::string(kfclvl::kExtension));
}

std::filesystem::path quest_export_folder(const std::filesystem::path& pc_folder, const std::string& map_name) {
    const bool own = pc_folder.filename() == echo::path_from_utf8(map_name + " for PC");
    return (own ? pc_folder.parent_path() : pc_folder) / echo::path_from_utf8(map_name + " for Quest");
}

std::string unsaved_identity(const EditorSession& session) {
    static const auto start = std::chrono::system_clock::now().time_since_epoch().count();
    return "unsaved " + std::to_string(start) + " " + std::to_string(session.generation());
}

std::string map_identity(const EditorSession& session) {
    const fs::path& file = session.project_path();
    return file.empty() ? unsaved_identity(session) : echo::path_utf8(file.lexically_normal());
}

namespace {

std::vector<Diagnostic> diagnostics_of(const Status& status) { return {status.diagnostics().begin(), status.diagnostics().end()}; }

template <class T>
std::vector<Diagnostic> diagnostics_of(const Result<T>& result) { return {result.diagnostics().begin(), result.diagnostics().end()}; }

Diagnostic quest_refusal(std::string code, std::string message) { return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}; }

fs::path quest_output_dir(const JobRequest& request, const fs::path& out_dir, const std::string& map_name) {
    return quest_export_folder(perf::mutant("quest-output-into-install") ? request.install_root : out_dir, map_name);
}

fs::path env_path(const wchar_t* name) {
    wchar_t     value[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(name, value, MAX_PATH);
    return n > 0 && n < MAX_PATH ? fs::path(value) : fs::path{};
}

// Every PC maps folder the editor knows: the game's (with its .testmap), the nEVR library's, %LOCALAPPDATA%'s EchoMaps
// and ECHOMAPS_ROOT. A Quest file in any of them would be scanned as a PC map.
std::vector<fs::path> pc_maps_roots(const JobRequest& request) {
    std::vector<fs::path> roots{dist::maps_folder(request.install_root, request.maps_root)};
    if (const fs::path nevr_root = nevr::default_nevr_root(); !nevr_root.empty())
        roots.push_back(nevr::loader_root(nevr_root) / std::wstring(kfclvl::kMapsDirName));
    if (const fs::path local = env_path(L"LOCALAPPDATA"); !local.empty()) roots.push_back(local / std::wstring(kfclvl::kRootDirName));
    if (const fs::path root = env_path(std::wstring(kfclvl::kRootEnvVar).c_str()); !root.empty()) roots.push_back(root);
    std::erase_if(roots, [](const fs::path& p) { return p.empty(); });
    return roots;
}

// Nothing the Quest half writes lands in a game install (the configured one, or any folder with
// an echovr.exe in it or above it), in the Quest data, or in a PC maps folder. Checked before the Quest half reads
// anything; write_quest_map and write_quest_pack check again.
std::optional<Diagnostic> quest_output_refusal(const JobRequest& request, const fs::path& dir) {
    const std::vector<fs::path> forbidden{request.install_root, request.quest_data};
    if (dist::inside_game_folder(dir) || dist::inside_quest_data(dir, forbidden)) {
        return quest_refusal("QUEST.WRITE.INSIDE_QUEST_DATA", "The Quest output is never written inside the game install or the Quest game data ("
                                                                  + echo::path_utf8(dir) + "). Choose another export folder.");
    }
    if (!perf::mutant("quest-into-pc-maps") && dist::inside_quest_data(dir, pc_maps_roots(request))) {
        return quest_refusal("QUEST.WRITE.INSIDE_PC_MAPS", "Choose an export folder outside the PC maps folders; the Quest file goes in its "
                                                               "quest subfolder (" + echo::path_utf8(dir) + ").");
    }
    return std::nullopt;
}

// The exported list (Win10 keys) and its flattened dependency chain, read from the sealed package's own load list and
// the PC corpus's lists of the archives it depends on (Â§12.1 QuestEmitInput::load_list, chain).
struct QuestLoadList {
    std::vector<quest::AssetKey>      entries;
    std::vector<quest::ParentArchive> chain;
};
}  // namespace

std::vector<quest::MapRow> rows_beside_package(const BuiltMap& built) {
    std::set<std::pair<u64, u64>> packed;
    for (const Package::IndexEntry& e : built.package.index()) packed.emplace(static_cast<u64>(e.type), static_cast<u64>(e.name));
    std::vector<quest::MapRow> rows;
    for (const dist::MapResource& r : built.map.resources)
        if (!packed.contains({r.type_hash, r.resource_hash})) rows.push_back({r.type_hash, r.resource_hash, r.bytes});
    return rows;
}

namespace {

// The finished lighting for a copy of the map without some of its objects: their charts would belong to nobody.
BakeStageInput bake_for_copy(BakeStageInput bake, const model::Document& whole, const model::Document& copy) {
    if (!bake.bake.lighting || copy.actors.size() == whole.actors.size()) return bake;
    std::unordered_set<u64> kept;
    for (const model::Actor& a : copy.actors) kept.insert(static_cast<u64>(a.nodeid));
    std::vector<u64> gone;
    for (const model::Actor& a : whole.actors)
        if (!kept.contains(static_cast<u64>(a.nodeid))) gone.push_back(static_cast<u64>(a.nodeid));
    auto lighting = std::make_shared<bakes::LightingArtifacts>(*bake.bake.lighting);
    lighting->charts = chart_plan_without(std::move(lighting->charts), gone);
    bake.bake.lighting = std::move(lighting);
    return bake;
}

Result<QuestLoadList> quest_load_list(const Package& package, u64 level, const fs::path& pc_corpus, const quest::QuestExportContext& ctx) {
    const u64 archive_type = static_cast<u64>(rad_hash(registry::kArchiveType));
    const std::span<const u8> bytes = package.bytes();
    std::optional<importers::LoadList> list;
    std::size_t cursor = 0;
    for (const Package::IndexEntry& e : package.index()) {
        const std::span<const u8> resource = bytes.subspan(cursor, e.bytes);
        cursor += e.bytes;
        if (static_cast<u64>(e.type) != archive_type || static_cast<u64>(e.name) != level) continue;
        Result<importers::LoadList> decoded = importers::decode_load_list(resource);
        if (!decoded.has_value()) return diagnostics_of(decoded);
        list = std::move(decoded.value());
        break;
    }
    QuestLoadList out;
    if (!list) return out;   // a level without a load list loads only what its package holds
    out.entries.assign(list->entries.begin(), list->entries.end());
    const std::optional<quest::AndroidKey> quest_archive = quest::to_android(quest::Win10Key{archive_type, 0});
    std::unordered_set<u64> seen;
    std::vector<u64>        pending(list->dependencies.begin(), list->dependencies.end());
    while (!pending.empty()) {
        const u64 name = pending.back();
        pending.pop_back();
        if (!seen.insert(name).second) continue;
        std::vector<u8> archive;
        if (!dist::read_corpus_file(pc_corpus, archive_type, name, archive))
            return std::vector{quest_refusal("QUEST.EXPORT.DEPENDENCY", "The level's load list depends on archive " + foundation::id_name(name, foundation::IdKind::Asset) +
                                                                            ", which the game's PC files do not hold.")};
        Result<importers::LoadList> dependency = importers::decode_load_list(archive);
        if (!dependency.has_value()) return diagnostics_of(dependency);
        const bool on_quest = quest_archive && ctx.quest_stock && ctx.quest_stock->contains(quest_archive->type, name);
        out.chain.push_back({name, on_quest, {dependency.value().entries.begin(), dependency.value().entries.end()}});
        pending.insert(pending.end(), dependency.value().dependencies.begin(), dependency.value().dependencies.end());
    }
    return out;
}

// The stock manifest's file name hash: the corpus manifest whose bytes are the ones the context read (0: none is).
u64 stock_manifest_id(const quest::QuestExportContext& ctx) {
    if (!ctx.quest_corpus) return 0;
    for (const quest::CorpusManifest& m : ctx.quest_corpus->manifests) {
        std::error_code ec;
        if (fs::file_size(m.file, ec) != ctx.quest_manifest.size() || ec) continue;
        std::ifstream in(m.file, std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (bytes == ctx.quest_manifest) return m.hash;
    }
    return 0;
}

// The stock manifest as messages name it: the game gives its manifests no names, only file name hashes.
std::string stock_manifest_name(const quest::QuestExportContext& ctx, u64 id) {
    u64 main_id = 0;
    std::from_chars(dist::kStockManifestName.data(), dist::kStockManifestName.data() + dist::kStockManifestName.size(), main_id, 16);
    if (id == main_id) return "the Quest game's main manifest";
    if (ctx.quest_corpus) {
        for (const quest::CorpusManifest& m : ctx.quest_corpus->manifests) {
            if (m.hash == id) return "the Quest game manifest of " + std::to_string(m.payload.manifest.resources.size()) + " rows";
        }
    }
    return "the Quest game data's manifest";
}


bool write_text_atomically(const fs::path& path, std::string_view text) {
    const fs::path partial = fs::path(path).concat(L".partial");
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        if (!out.write(text.data(), static_cast<std::streamsize>(text.size()))) return false;
    }
    std::error_code ec;
    fs::rename(partial, path, ec);
    if (ec) fs::remove(partial, ec);
    return !ec;
}

}  // namespace

// Beside the context cache: a texture whose PC bytes did not change is never encoded twice, in any editor process.
quest::QuestEncodeCache& quest_texture_cache() {
    static quest::QuestEncodeCache cache(quest_export_cache_dir() / "textures", quest::kQuestEncodeCacheBytes);
    return cache;
}

std::vector<std::string> quest_unconverted_texture_lines(const quest::ConversionReport& report) {
    if (perf::mutant("quest-standin-silent")) return {};
    u64 texture_type = 0;
    for (const quest::FamilyType& t : quest::quest_family_types())
        if (!t.sidecar && t.name == "cgtextureresource") texture_type = t.win10;
    std::vector<std::string> lines;
    for (const quest::ConversionEntry& e : report.entries())
        if (e.rule == "QS.TEX.UNREADABLE" && e.type == texture_type)
            lines.push_back("Quest: texture " + persistence::shown_actor_name(e.subject) + " was not converted: " + e.reason + ". The Quest default texture stands in for it.");
    return lines;
}

namespace {

TargetResult quest_counts(const quest::ConversionReport& report) {
    TargetResult out;
    for (const quest::ConversionEntry& e : report.entries()) {
        if (e.step == quest::Step::Converted) ++out.converted;
        if (e.step == quest::Step::Dropped) ++out.dropped;
        if (e.step == quest::Step::Override) ++out.overrides;
        if (e.unverified) ++out.unverified;
    }
    return out;
}

// The page for the map maker and the complete list beside the written map file, on the main thread after fill_names, so
// the saved report holds the names (FWR-134). A report that cannot be saved fails the Quest row, as it did when the export wrote it.
void save_quest_report(const quest::ConversionReport& report, const std::string& map, JobUpdate& update) {
    const fs::path folder = update.quest.path.parent_path();
    std::error_code ec;
    const std::uintmax_t bytes = fs::file_size(update.quest.path, ec);
    Status saved = report.write(folder);
    if (saved.ok() && !write_text_atomically(folder / kQuestReportFile, quest_report_text(quest_report_page(report, ec ? 0 : bytes), map)))
        saved = Status(std::vector{quest_refusal("QUEST.REPORT.WRITE", "The Quest report could not be saved in " + echo::path_utf8(folder) + ".")});
    if (saved.ok()) return;
    for (const Diagnostic& d : saved.diagnostics()) {
        const std::string text = "Quest: " + sentence(d.message);
        update.issues.push_back({Severity::Warning, d.code, text, {}});
        update.lines.push_back({LineLevel::Error, "quest", text});
    }
    update.quest.status = TargetStatus::Failed;
    update.quest.path.clear();
    update.quest.pack.clear();
}

// Tests only (quest_export_job_tests C): sees each level an Export adds to Quest ("quest") and each family copy it writes
// for PC ("pc"), with the document that level was built from.
std::function<void(std::string_view half, const std::string& level, const model::Document&)> g_export_level_observer;

// An object of the snapshot as the Hierarchy names it. The snapshot must outlive the function.
std::function<std::string(u64)> object_names(const ExportSnapshot& from) {
    std::unordered_map<u64, const model::Actor*> actors;
    for (const model::Actor& a : from.document.actors) actors.emplace(static_cast<u64>(a.nodeid), &a);
    return [actors = std::move(actors), labels = from.actor_labels](u64 actor) {
        if (labels)
            if (const auto label = labels->find(actor); label != labels->end() && !label->second.empty()) return label->second;
        const auto found = actors.find(actor);
        if (found == actors.end()) return foundation::id_name(actor, foundation::IdKind::Object);
        return shown_object_name(*found->second);
    };
}

// The project's sound bank as the Quest audio rule sees it: every id the bank owns, each named by its sound.
std::vector<quest::ProjectBank> project_banks(const CustomSoundSet& set) {
    if (set.empty()) return {};
    quest::ProjectBank bank{set.bank_name, set.bank_seed, {}, {}};
    bank.owners.emplace_back(set.bank_id, "");
    for (const CustomSound& sound : set.sounds) {
        for (const u32 id : {sound.ids.sound, sound.ids.media, sound.ids.event, sound.ids.action, sound.ids.attenuation})
            if (id != 0) bank.owners.emplace_back(id, sound.name);
        bank.sounds.push_back(sound.name);
    }
    std::vector<quest::ProjectBank> banks;
    banks.push_back(std::move(bank));
    return banks;
}

// Why a map's scripts keep it from taking a stock level's place on the headset. Only what runs there counts: the modules
// built from graphs, and stock scripts, which can only name the map when its name is a stock level's.
std::optional<Diagnostic> replaced_level_refusal(const JobRequest& request, const std::string& map, const ExportSnapshot& snapshot, const BuiltMap& built) {
    if (!request.quest_headset_test_pack || !request.quest_replace_level) return std::nullopt;
    std::vector<ScriptModule>    scripts;
    std::deque<std::vector<u8>>  stock_dlls;   // stable: scripts[].dll views them
    std::set<u64>                shipped;
    for (const CompiledScript& script : built.scripts) {
        shipped.insert(script.asset);
        if (snapshot.graphs && snapshot.graphs->get(script.graph)) scripts.push_back({script.graph, script.bytes()});
    }
    if (dist::stock_level_name(static_cast<u64>(rad_hash(map)))) {
        for (const u64 asset : script::script_assets(snapshot.document)) {
            if (shipped.contains(asset)) continue;
            Result<std::optional<script::LevelScriptDll>> run = script::level_script_dll(snapshot.corpus, asset);
            if (run.has_value() && !run.value()) continue;   // stock levels name scripts the game never shipped
            std::vector<u8>& dll = stock_dlls.emplace_back();
            if (run.has_value()) dll = std::move(run.value()->dll);
            scripts.push_back({foundation::id_name(asset, foundation::IdKind::Script), dll});
        }
    }
    return replace_script_refusal(map, *request.quest_replace_level, scripts);
}

std::optional<Diagnostic> rooms_need_own_place(const JobRequest& request, const ExportOptions& options, const std::string& level) {
    if (plays_in_stock_rooms(request, options, level)) return std::nullopt;
    if (request.quest_headset_test_pack && request.quest_replace_level && (request.host_copy || options.level_renames.size() > 1))
        return quest_refusal("QUEST.EXPORT.ROOMS", "This map ships as several levels, and those can only find it under its own name, so it cannot take the place of " +
                                                       *request.quest_replace_level + ". Choose \"Its own level\" instead.");
    if (quest_ships_map_scripts()) return std::nullopt;
    if (request.host_copy)
        return quest_refusal("QUEST.EXPORT.ROOMS", "This map brings its own copy of the level around it, and that needs Google's Android tools to run on Quest.");
    if (options.level_renames.size() < 2) return std::nullopt;   // the map itself: it loads no other rooms
    return quest_refusal("QUEST.EXPORT.ROOMS", "The other rooms of this map open on Quest only when the map takes the place of the game level it was copied "
                                               "from. In the Quest headset window, choose that level under Load on headset as.");
}

// The Quest half builds Android libraries out of compiled scripts, unless the pack holds the PC's programs.
ExportOptions for_quest(ExportOptions options) {
    options.compiled_scripts = !quest::scripts_as_programs();
    return options;
}

// Nothing but a script that can't be a program stands in the way: a PC map can't be made, a Quest map can.
bool only_programs_refused(std::span<const Diagnostic> diagnostics) {
    bool found = false;
    for (const Diagnostic& d : diagnostics) {
        if (d.severity != Severity::Blocking) continue;
        if (!d.code.starts_with("SCR.PROGRAM.") && d.code != "SCR.CHANGED.PROGRAM") return false;
        found = true;
    }
    return found;
}

// The Quest half of an Export (QUEST_EXPORT_DESIGN Â§5.2 step 4). It reads the PC half's assembled map, never the
// written PC file, so Both and Quest-only give the same Quest bytes and nothing here can touch the PC output.
class QuestExport {
public:
    using OnCheck = decltype(ScriptChecks::on_check);

    QuestExport(const PlayJob* job, const std::atomic<bool>& cancelled, const JobRequest& request, fs::path pc_corpus, OnCheck on_check)
        : request_(request), pc_corpus_(std::move(pc_corpus)), checks_{stop_.get_token(), std::move(on_check)}, link_(job, progress_, stop_, cancelled) {}

    // `built` is the PC half's map of `snapshot.document`; `bake` the bake it shipped, reused as it is when overrides
    // hide objects (Â§5.3: the second assembly never bakes again).
    Status add_level(const std::atomic<bool>& cancelled, const BuiltMap& built, const ExportSnapshot& snapshot,
                     const std::string& level, const ExportOptions& options, const BakeStageInput* bake, std::string_view author,
                     const ScriptProvider& scripts, QuestLevelRole role) {
        if (!ctx_) {
            Result<std::shared_ptr<const quest::QuestExportContext>> ctx =
                quest::load_quest_export_context({request_.quest_data, pc_corpus_.parent_path(), quest_export_cache_dir()});
            if (!ctx.has_value()) return Status(diagnostics_of(ctx));
            ctx_ = std::move(ctx.value());
        }
        if (cancelled) return Status(std::vector{quest_refusal(std::string(quest::kEmitCancelled), "The Quest export was cancelled.")});
        if (!later_measured_) measure_later_levels();

        Result<quest::QuestExportPlan> plan = quest::plan_platform_export(snapshot.document, platform::Platform::Android, *report_);
        if (!plan.has_value()) return Status(diagnostics_of(plan));
        // Hide and the edits of stock scripts change the document on Quest alone: a copy is assembled again, from the same bake.
        std::optional<ExportSnapshot>   hidden;
        std::optional<Result<BuiltMap>> rebuilt;
        const BuiltMap*                 source = &built;
        const ExportSnapshot*           from = &snapshot;
        const bool                      ships_scripts = quest_ships_map_scripts();
        if (stock_rooms_ || plan.value().doc.actors.size() != snapshot.document.actors.size() || has_script_edits(plan.value().doc)
            || (!built.scripts.empty() && !quest::scripts_as_programs()) || (ships_scripts && !rebuildable_missing_scripts(plan.value().doc, snapshot.corpus, *ctx_, android_ndk_root(), checks_).empty())) {
            hidden.emplace(snapshot);
            hidden->document = plan.value().doc;
            const QuestCopyBuild assemble = [&](const ExportSnapshot& copy, const ExportOptions& with, const ScriptProvider& compile) {
                return bake != nullptr ? build_map_file(copy, for_quest(with), author, compile, bake_for_copy(*bake, snapshot.document, copy.document))
                                       : build_map_file(copy, for_quest(with), author, compile);
            };
            const std::string  map_name = options.map_name.empty() ? hidden->level : options.map_name;
            if (ships_scripts) {
                if (Status left = leave_out_unknown_steps(*hidden, level, map_name, *ctx_, *report_); !left.ok()) return left;
                rebuilt.emplace(build_quest_copy(*hidden, options, scripts, {level, android_ndk_root(), request_.quest_replace_level, &progress_.cancel, ctx_.get(), checks_}, assemble, *report_));
            } else {
                if (Status left = leave_out_pc_only(*hidden, level, map_name, *report_); !left.ok()) return left;
                rebuilt.emplace(assemble(*hidden, options, {}));
            }
            if (!rebuilt->has_value()) return Status(diagnostics_of(*rebuilt));
            source = &rebuilt->value();
            from = &*hidden;
        }
        if (Status s = quest::report_missing_scripts(script::script_assets(from->document), *ctx_, level, *report_, combat_rules_ && role == QuestLevelRole::Main); !s.ok()) return s;

        std::vector<quest::QuestScriptModule> modules;
        std::vector<quest::ScriptObjectRow>   script_objects;
        std::vector<u64>                      script_lights;
        if (!source->scripts.empty()) {
            const script::GraphStore  none;   // a level without graphs still runs stock scripts changed for this map
            const script::GraphStore& graphs = from->graphs ? *from->graphs : none;
            Result<ScriptStageInput> stage = export_script_stage_input(*from, from->document, level);
            if (!stage.has_value()) return Status(diagnostics_of(stage));
            quest::QuestScriptOptions script_options;
            script_options.ndk_root = android_ndk_root();
            script_options.cancel = &progress_.cancel;
            script_options.stage = &stage.value();
            script_options.replace_level = request_.quest_replace_level;
            script_options.changed_program = [&](u64 script, std::span<const u8> dll) { return changed_script_program(from->document, from->corpus, script, dll); };
            Result<std::vector<quest::QuestScriptModule>> compiled =
                quest::build_quest_scripts(source->scripts, graphs, *ctx_, script_options, *report_);
            if (!compiled.has_value()) return Status(diagnostics_of(compiled));
            modules = std::move(compiled.value());
            for (quest::QuestScriptModule& made : modules) {
                if (made.from_game) game_scripts_.push_back(made.asset);
                if (!made.program.empty()) programs_.insert_or_assign(made.asset, std::move(made.program));
            }
            for (const CompiledScript& own : source->scripts) {
                const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(own.graph);
                if (graph == nullptr || std::ranges::find(modules, own.asset, &quest::QuestScriptModule::asset) != modules.end()) continue;
                // A goal flash without the level's lights: reported, and the map runs without it.
                if (script::ship_source_refusal(*graph, stage.value().targets.get(), own.graph)) continue;
                const auto said = std::ranges::find(report_->entries(), own.asset, &quest::ConversionEntry::name);
                std::string why = "Your script '" + friendly_label(own.graph) + "' couldn't be built for Quest, so there is no Quest map. Take it off its object to export the rest.";
                if (said != report_->entries().end()) why += " Reason: " + said->reason;
                return Status(std::vector{quest_refusal("QUEST.EXPORT.SCRIPT", std::move(why))});
            }
            script_objects = quest::script_object_rows(source->scripts, graphs, *stage.value().document);
            script_lights = quest::script_light_ids(source->scripts, graphs);
        }

        std::vector<quest::NativeOriginal> natives;
        if (!snapshot.files_root.empty() && !is_map_file_stage(snapshot.files_root)) {
            Result<std::vector<quest::NativeOriginal>> read = quest::read_stage_natives(snapshot.files_root);
            if (!read.has_value()) {
                Diagnostic damaged = quest_refusal(read.diagnostics().front().code,
                                                   "The Quest files kept with this map are missing or damaged. Open the Quest level again from "
                                                   "File > Open, or an earlier copy of the project together with its .level_data folder.");
                damaged.subject = path_utf8(snapshot.files_root);
                return Status(std::vector{std::move(damaged)});
            }
            natives = std::move(read.value());
        }
        Result<QuestLoadList> list = quest_load_list(source->package, static_cast<u64>(rad_hash(level)), pc_corpus_, *ctx_);
        if (!list.has_value()) return Status(diagnostics_of(list));
        std::vector<quest::ProjectBank> banks = project_banks(from->custom_sounds);
        for (quest::ProjectBank& bank : banks) bank.resource = source->custom_bank;   // a map row beside the package, not in it
        if (perf::mutant("d10-erase") && !from->custom_sounds.empty()) {   // the pre-Q6 job: the project bank never reaches Quest
            std::erase(list.value().entries, quest::AssetKey{nevrmap::kTypeSoundBank, from->custom_sounds.bank_name});
            banks.clear();
        }
        std::vector<quest::MapRow> map_rows = rows_beside_package(*source);
        if (perf::mutant("rules-rows-pc-only"))
            std::erase_if(map_rows, [&](const quest::MapRow& m) {
                return std::ranges::any_of(source->rule_rows, [&](const RulesRow& r) { return r.type == m.type && r.name == m.name; });
            });
        progress_.phase = static_cast<u8>(quest::EmitPhase::Merging);
        Result<QuestMergeStage> stage_merge =
            merge_quest_level({*source, *from, level, pc_corpus_, *ctx_, plan.value(), list.value().entries, progress_.cancel});
        if (!stage_merge.has_value()) return Status(diagnostics_of(stage_merge));
        const quest::MergeOutput&              merged = stage_merge.value().output;
        const bool                             combined = merged.report.discarded.empty();
        const Package&                         package = combined ? merged.package : source->package;
        const std::span<const quest::AssetKey> load_list = combined ? merged.load_list : list.value().entries;
        const std::string quest_level = quest_level_name(request_, role, level);
        // The package has no row for these lights, and the Quest light limit matches the document's lights to its rows.
        std::vector<model::SceneLight>& lights = plan.value().doc.lights;
        for (const SolvedLighting& s : solved_lighting_ever_shipped(from->solved_lighting)) {
            const std::vector<u32> added = untouched_derived_lights(plan.value().doc, s);
            for (auto at = added.rbegin(); at != added.rend(); ++at) lights.erase(lights.begin() + *at);
        }
        quest::QuestEmitInput input{package, load_list, list.value().chain, level, quest_level, plan.value(), modules, natives};
        input.project_banks = banks;
        input.map_rows = map_rows;
        input.script_objects = script_objects;
        input.script_lights = script_lights;
        input.runtime = request_.quest_runtime;
        input.uploaded = request_.cdn_publish.has_value();
        input.family_level = role == QuestLevelRole::FamilyCopy || request_.host_copy.has_value() || !options.level_renames.empty();
        if (family_.empty()) {
            family_ = expected_;
            family_.push_back(snapshot.level);
        }
        input.family_levels = family_;
        input.shipped_textures = &shipped_textures_;
        input.shipped_names = &shipped_names_;
        for (const quest::QuestEmitOutput& done : levels_) input.shipped_fixed_bytes += done.cost.plan.probe_bytes + done.cost.plan.mesh_bytes;
        input.later_levels = std::span<const quest::LevelDemand>(later_).subspan(std::min(levels_.size(), later_.size()));
        std::vector<std::string> known{level, quest_level};
        for (const CustomSound& sound : from->custom_sounds.sounds) known.push_back(sound.name);
        input.name_of = quest_row_names(from->names, from->document, known);
        quest::QuestEmitOptions      emit_options;
        emit_options.progress = &progress_;
        emit_options.spill_dir = quest_export_cache_dir() / "rows";   // a family's levels wait for the writer on disk
        if (!perf::mutant("quest-texture-cache-off")) emit_options.texture_cache = &quest_texture_cache();
        progress_.textures_total = progress_.textures_done = 0;
        Result<quest::QuestEmitOutput> out = quest::emit_quest(input, *ctx_, emit_options, *report_);
        if (!out.has_value()) return Status(diagnostics_of(out));
        if (combined)
            if (Status s = quest::ledger_against_original(out.value().ledger, source->package, package, list.value().entries, list.value().chain, banks, *ctx_); !s.ok())
                return s;
        if (source != &built) {
            Result<QuestLoadList> pc_list = quest_load_list(built.package, static_cast<u64>(rad_hash(level)), pc_corpus_, *ctx_);
            if (!pc_list.has_value()) return Status(diagnostics_of(pc_list));
            const std::vector<quest::MapRow> pc_rows = rows_beside_package(built);
            const quest::LedgerMap           pc{built.package, pc_rows, pc_list.value().entries, pc_list.value().chain};
            const quest::LedgerMap           copy{source->package, map_rows, list.value().entries, list.value().chain};
            if (Status s = quest::ledger_against_pc_map(out.value().ledger, pc, copy, banks, *report_, *ctx_); !s.ok()) return s;
        }
        if (request_.quest_replace_level) replace_rule_files(source->map.config_redirects, out.value());
        quest::QuestLevelSummary summary =
            quest::summarize_level(quest_level.empty() ? level : quest_level, merged.report, out.value().cost, ctx_->budget, object_names(*from));
        stage_merge.value().name_scripts(summary);
        if (Status s = quest::report_merge(std::move(summary), {static_cast<u64>(rad_hash("CGameLevelResourceWin10")), static_cast<u64>(rad_hash(level))}, *report_); !s.ok())
            return s;
        // The writers name rows after this level's snapshot is gone: its own rows, and the stock rows it replaces or loads.
        const auto keep_name = [&](u64 hash) {
            if (!input.name_of || row_names_->contains(hash)) return;
            if (std::string name = input.name_of(hash); !name.empty()) row_names_->emplace(hash, std::move(name));
        };
        for (const auto& e : out.value().package.index()) keep_name(static_cast<u64>(e.name));
        for (const auto& [stock, ours] : out.value().stock_replaced) {
            keep_name(stock.second);
            keep_name(ours.second);
        }
        for (const quest::AssetKey& listed : out.value().quest_load_list) keep_name(listed.second);
        level_names_.push_back(quest_level);
        shipped_textures_.insert(out.value().textures.begin(), out.value().textures.end());
        shipped_names_.insert(out.value().demand.shared_names.begin(), out.value().demand.shared_names.end());
        busiest_ = std::max(busiest_, std::pair{merged.report.draws_after, merged.report.triangles_after});
        levels_.push_back(std::move(out.value()));
        report_->set_map_weight(map_weight());
        if (g_export_level_observer) g_export_level_observer("quest", level, from->document);
        return {};
    }

    struct Written {
        fs::path map, pack;   // pack: empty for a publish to a channel
    };

    // The map file in `out_dir` (quest_output_dir), then the ledger, then the headset pack beside them. The report
    // is saved by PlayJob::poll once fill_names has named it (FWR-134).
    Result<Written> write(const fs::path& out_dir, const std::string& map_name, const dist::MapFile& pc_map) {
        const std::vector<fs::path> forbidden{request_.install_root, request_.quest_data};
        const std::vector<fs::path> pc_maps = perf::mutant("quest-into-pc-maps") ? std::vector<fs::path>{} : pc_maps_roots(request_);
        Written written{out_dir / echo::path_from_utf8(quest::quest_map_file_name(quest::quest_load_name(map_name, quest::QuestApk::Standard))), {}};
        quest::QuestMapRequest      map_request{written.map, pc_map, levels_, forbidden, pc_maps, ctx_.get()};
        map_request.map.name = map_name;
        map_request.level_names = level_names_;
        map_request.name_of = row_names();
        std::optional<quest::ConversionReport> unreported;   // mutant: the map writer's entries never reach the report
        if (perf::mutant("quest-map-notes-unreported")) unreported.emplace(*report_);
        if (Status wrote = quest::write_quest_map(map_request, unreported ? *unreported : *report_); !wrote.ok()) return diagnostics_of(wrote);
        const std::vector<quest::LedgerRow> ledger = quest::map_ledger(levels_, level_names_, map_name, quest::QuestApk::Standard);
        if (!write_text_atomically(out_dir / "quest_ledger.tsv", quest::ledger_tsv(ledger)))
            return std::vector{quest_refusal("QUEST.MAP.WRITE", "The Quest ledger could not be saved in " + echo::path_utf8(out_dir) + ".")};
        // Last: an export that fails leaves no pack of its own.
        if (request_.quest_headset_test_pack && !write_pack(out_dir / quest::content_pack_file_name(map_name), map_name, ledger, written))
            return pack_failure_;
        return written;
    }

    // A host family copy the Quest map leaves out; the entry tells the user why, and `detail` what the build said.
    Status note_family_pc_only(const std::string& map, const std::string& copy, std::string reason, const std::string& detail = {}) {
        left_out_.push_back({copy, detail.empty() ? reason : reason + ": " + detail});
        quest::ConversionEntry e;
        e.step = quest::Step::Dropped;
        e.rule = "QS.F15.FAMILY_PC_ONLY";
        e.family = "F15";
        e.subject = map;
        e.original = copy;
        e.reason = std::move(reason);
        e.severity = Severity::Warning;
        return report_->add(std::move(e));
    }

    // The stock levels whose copies follow the map's own level, in the order add_level gets them.
    void expect_copies_of(std::vector<std::string> stock_levels) { expected_ = std::move(stock_levels); }

    // The map loads the game's own sub-levels, so it is assembled again without the names of the PC copies.
    void use_stock_rooms() { stock_rooms_ = true; }

    // The map is a combat map for the export's warning, which its scripts alone don't always show.
    void is_combat() { combat_rules_ = true; }

    std::size_t stock_rows() const {
        std::size_t rows = 0;
        for (const quest::QuestEmitOutput& level : levels_) rows += level.stock_replaced.size();
        return rows;
    }
    std::shared_ptr<quest::ConversionReport>       report() const { return report_; }
    std::span<const quest::QuestEmitOutput>        levels() const { return levels_; }
    const quest::QuestExportContext*               context() const { return ctx_.get(); }

private:
    // What the copies will hold, so the first level's textures leave them room. One that can't be measured counts nothing:
    // the last level then makes up for it.
    void measure_later_levels() {
        later_measured_ = true;
        for (const std::string& level : expected_) later_.push_back(quest::stock_level_demand(*ctx_, level, &progress_).value_or(quest::LevelDemand{}));
    }

    // The game asks for its rules by their stock name. Only nEVR answers that with the map's file, so where the map takes a
    // game level's place its file takes the stock file's place too.
    void replace_rule_files(std::span<const kfclvl::format2::ConfigRedirect> redirects, quest::QuestEmitOutput& out) const {
        const std::optional<u64> json = platform::retype(static_cast<u64>(rad_hash("CJsonResourceWin10")), platform::Platform::Android);
        if (!json) return;
        for (const kfclvl::format2::ConfigRedirect& redirect : redirects) {
            const bool shipped = std::ranges::any_of(out.package.index(), [&](const quest::IndexEntry& row) {
                return static_cast<u64>(row.type) == *json && static_cast<u64>(row.name) == redirect.alias;
            });
            if (shipped && ctx_->quest_stock->contains(*json, redirect.key))
                out.stock_replaced.emplace_back(quest::AssetKey{*json, redirect.key}, quest::AssetKey{*json, redirect.alias});
        }
    }

    quest::QuestMapWeight map_weight() const {
        std::vector<const quest::BudgetPlan*> plans;
        for (const quest::QuestEmitOutput& level : levels_) plans.push_back(&level.cost.plan);
        quest::QuestMapWeight weight = quest::map_weight(plans, ctx_->budget);
        std::tie(weight.spot_draws, weight.spot_triangles) = busiest_;
        for (const quest::QuestEmitOutput& level : levels_)
            for (const quest::IndexEntry& e : level.package.index()) weight.package_bytes += e.bytes;
        return weight;
    }

    // quest_export_verify's checks on the finished pack, before it takes its name.
    Status check_pack(const fs::path& pack, std::vector<quest::LedgerRow> ledger) const {
        const fs::path                      folder = quest_export_cache_dir() / ("check_" + std::to_string(GetCurrentProcessId()));
        std::error_code                     ec;
        std::vector<Diagnostic>             faults;
        fs::remove_all(folder, ec);
        for (const quest::PackCheck::Finding& finding : quest::check_pack_file(pack, folder, request_.quest_data, ledger).findings)
            for (const std::string& defect : finding.defects) faults.push_back(quest_refusal("QUEST.PACK.CHECK", finding.check + ": " + defect));
        fs::remove_all(folder, ec);
        if (faults.empty()) return {};
        faults.insert(faults.begin(), quest_refusal("QUEST.PACK.CHECK", "The finished Quest file did not pass its check, so it was not kept. This is an editor defect; "
                                                                        "please send us the log."));
        return Status(std::move(faults));
    }

    bool write_pack(const fs::path& pack, const std::string& map_name, const std::vector<quest::LedgerRow>& ledger, Written& written) {
        const std::vector<fs::path> forbidden{request_.install_root, request_.quest_data};
        quest::QuestPackRequest     pack_request;
        pack_request.out_file = pack;
        pack_request.pack_id = quest::content_pack_id(map_name);
        pack_request.level_name = map_name;
        pack_request.version = "1";
        pack_request.stock_manifest = ctx_->quest_manifest;
        pack_request.levels = levels_;
        pack_request.game_scripts = game_scripts_;
        pack_request.programs = programs_;
        pack_request.level_names = level_names_;
        pack_request.left_out = left_out_;
        pack_request.name_of = row_names();
        pack_request.replace_level = request_.quest_replace_level;
        pack_request.acknowledged = request_.quest_replace_acknowledged;
        pack_request.forbidden_roots = forbidden;
        pack_request.stock_manifest_id = stock_manifest_id(*ctx_);
        pack_request.stock_manifest_name = stock_manifest_name(*ctx_, pack_request.stock_manifest_id);
        pack_request.stock_holds = ctx_->presence();
        pack_request.check = [&](const fs::path& file) { return check_pack(file, ledger); };
        if (Status wrote = quest::write_quest_pack(pack_request); !wrote.ok()) {
            pack_failure_ = diagnostics_of(wrote);
            return false;
        }
        written.pack = pack;
        return true;
    }

    std::vector<Diagnostic>                          pack_failure_;
    std::vector<quest::LevelLeftOut>                 left_out_;
    const JobRequest&                                request_;
    fs::path                                         pc_corpus_;
    std::shared_ptr<const quest::QuestExportContext> ctx_;
    std::shared_ptr<quest::ConversionReport>         report_ = std::make_shared<quest::ConversionReport>();
    quest::QuestEmitProgress                         progress_;
    std::stop_source                                 stop_;
    ScriptChecks                                     checks_;
    QuestCancelLink                                  link_;   // after what a cancel reaches
    bool                                             combat_rules_{};
    // The writers' refusals name rows and levels; a level's snapshot is gone by then, so its row names are kept here.
    std::function<std::string(u64)> row_names() const {
        return [names = row_names_](u64 hash) {
            const auto found = names->find(hash);
            return found != names->end() ? found->second : std::string();
        };
    }

    std::vector<quest::QuestEmitOutput>              levels_;
    std::map<u64, std::vector<u8>>                   programs_;       // of levels_: the scripts that go in as programs
    std::vector<u64>                                 game_scripts_;   // of levels_: the scripts made from the Quest game's own
    quest::ShippedTextures                           shipped_textures_;   // of levels_: one map holds one copy of a texture
    std::unordered_set<u64>                          shipped_names_;      // of levels_: their models and materials
    std::vector<std::string>                         expected_;           // the stock levels copied after the map's own
    bool                                             stock_rooms_{};
    std::vector<quest::LevelDemand>                  later_;              // of each of expected_
    std::vector<std::string>                         family_;             // expected_ and the stock level the map changes
    bool                                             later_measured_ = false;
    std::pair<u32, u64>                              busiest_{};          // draws and triangles of the busiest spot of any level
    std::vector<std::string>                         level_names_;   // the headset's name of each of levels_
    std::shared_ptr<std::unordered_map<u64, std::string>> row_names_ = std::make_shared<std::unordered_map<u64, std::string>>();
};

// The Quest stock a Quest package is checked against; QuestPackage::stock_owner keeps it alive through the upload.
struct QuestStockForPublish {
    explicit QuestStockForPublish(dist::StockIndex loaded) : index(std::move(loaded)), facts(index) {}
    dist::StockIndex         index;
    nevrmap::IndexStockFacts facts;
};

// Publish to CDN's Quest half (CDN E4): the Quest export's rows as <id>_lowspec, checked against the Quest game's files,
// read in the packages the export itself reads, and the PC stock, with the Quest game's own scripts referenced rather
// than shipped.
Result<QuestPackage> package_quest(const QuestExport& quest_export, const QuestPackageInput& in, const fs::path& pc_hash_cache,
                                   quest::StockReadProgress progress) {
    const quest::QuestExportContext* ctx = quest_export.context();
    if (ctx == nullptr || !ctx->quest_corpus) {
        return std::vector{quest_refusal(std::string(kCdnQuestRefused), "The Quest export loaded no Quest data, so there is no Quest package.")};
    }
    Result<dist::StockIndex> index = quest::quest_stock_index(ctx->quest_corpus, std::move(progress));
    if (!index.has_value()) return diagnostics_of(index);
    if (!pc_hash_cache.empty()) index.value().use_hash_cache(fs::path(pc_hash_cache).replace_filename(L"stock_hashes_quest.ecsh2"));
    const auto stock = std::make_shared<const QuestStockForPublish>(std::move(index.value()));
    if (const Status ready = stock->facts.ready(); !ready.ok()) return diagnostics_of(ready);
    // Refused, never empty, when the Quest data holds no script: an empty list would quietly route scripts by ledger alone.
    Result<std::vector<dist::StockScript>> scripts = quest::quest_stock_scripts(*ctx->quest_corpus);
    if (!scripts.has_value()) return diagnostics_of(scripts);

    const quest::QuestNevrmapRequest request{in.pc_map, quest_export.levels(), ctx, quest::QuestApk::Standard};
    quest::QuestNevrmapRows          rows;
    std::deque<std::vector<u8>>      renamed_rows;
    if (const Status gathered = quest::quest_nevrmap_rows(request, rows, renamed_rows); !gathered.ok()) return diagnostics_of(gathered);
    const quest::QuestMapStock       levels(*ctx);
    const quest::QuestNevrmapSources sources{stock->facts, in.pc_stock, in.derived_marks, {}, scripts.value(),
                                             [&levels](u64 level) { return levels.stock_parent(level); }};
    nevrmap::NevrmapOptions          options;
    options.source_sha256 = in.source_sha256;
    Result<quest::QuestNevrmapResult> written = quest::write_quest_nevrmap(rows, sources, options, in.out_dir, in.out_dir);
    if (!written.has_value()) return diagnostics_of(written);
    Result<std::unique_ptr<publish::StockList>> list = publish::stock_list_of(stock->facts);
    if (!list.has_value()) return diagnostics_of(list);

    QuestPackage package;
    package.package = written.value().file;
    package.stock_owner = stock;
    package.quest_stock = std::move(list.value());
    for (const nevrmap::NevrmapFinding& note : written.value().notes) package.stand_ins.push_back(note.diagnostic);
    return package;
}

}  // namespace

PlayJob::PlayJob(ExportSnapshot snapshot, JobRequest request, std::shared_ptr<PlayMonitor> monitor)
    : PlayJob(std::move(snapshot), std::move(request), std::move(monitor), editor_bake_pipeline(), bakes::BakeParts{}) {}

PlayJob::PlayJob(ExportSnapshot snapshot, JobRequest request, std::shared_ptr<PlayMonitor> monitor,
                 std::shared_ptr<BakePipeline> pipeline, bakes::BakeParts parts)
    : kind_(request.kind),
      map_name_(request.export_options.map_name.empty() ? snapshot.level : request.export_options.map_name),
      clicked_(request.clicked),
      monitor_(std::move(monitor)),
      pipeline_(std::move(pipeline)),
      parts_(parts),
      bake_before_play_(request.bake_before_play),
      allow_unbaked_movables_(request.allow_unbaked_movables),
      full_rebake_on_export_(request.full_rebake_on_export),
      cdn_publish_run_(request.kind == JobKind::Export && request.cdn_publish ? request.cdn_publish->run : nullptr),
      cdn_sounds_(cdn_publish_run_ ? stamp_sounds(snapshot.custom_sounds) : std::vector<FileStamp>{}),
      lighting_fallback_(request.lighting_fallback) {
    if (kind_ == JobKind::Play && monitor_->running()) {
        if (!request.replace_running_game || !monitor_->stop() || monitor_->running()) {
            stage_ = JobStage::Failed;
            pending_.issues.push_back({Severity::Blocking, "PLAY.RUNNING",
                                       request.replace_running_game
                                           ? "The game from the last Play did not close. Close Echo VR, then press Play again."
                                           : "The game from the last Play is still running; close it first.",
                                       {}});
            pending_.lines.push_back({LineLevel::Error, "editor", pending_.issues.back().message});
            return;
        }
        pending_.issues.push_back({Severity::Info, "PLAY.RESTARTED", "The game from the last Play was closed so this Play can start.", {}});
        pending_.lines.push_back({LineLevel::Info, "editor", pending_.issues.back().message});
    }
    reused_ = !request.reuse_package.empty();
    install_root_ = request.install_root;
    maps_dir_ = dist::maps_folder(request.install_root, request.maps_root);
    runtime_parts_ = request.runtime_parts;
    sign_in_wait_ = request.sign_in_wait;
    quiet_wait_ = request.quiet_wait;
    for (Issue& note : std::exchange(request.start_notes, {})) {
        pending_.lines.push_back({note.severity == Severity::Info ? LineLevel::Info : LineLevel::Warning, "editor", note.message});
        pending_.issues.push_back(std::move(note));
    }
    // The export names ids on this worker (2.1, rule W): the document's names as of this Play, then the game's.
    foundation::IdNamerSources names{snapshot_id_names(snapshot.document, snapshot.names),
                                     game_name_source(std::make_shared<const NameTable>(snapshot.names))};
    worker_ = std::thread([this, names = std::move(names), s = std::move(snapshot), r = std::move(request)]() mutable {
        const foundation::ScopedIdNamer naming(std::move(names));
        run(std::move(s), std::move(r));
    });
}

PlayJob::~PlayJob() {
    cancel_ = true;
    signal_quest_cancel(this);
    if (worker_.joinable()) worker_.join();
    // Never handed to the monitor, so nothing would guard it.
    if (handoff_) {
        handoff_->process().kill();
        handoff_->finish();
        std::vector<JobLine> ignored;
        end_test(ignored);
    }
    // A game that still runs keeps its test files, unless close() came first: the next Play or the editor's clean-up takes
    // them out.
}

bool PlayJob::close() {
    cancel();
    if (worker_.joinable()) worker_.join();
    if (std::optional<dist::PlayWatch> never_watched = std::exchange(handoff_, std::nullopt)) {
        never_watched->process().kill();
        never_watched->finish();
    }
    if (monitor_->running()) monitor_->stop();

    // The game's crash reporter, also an echovr.exe, can outlive it by a few seconds.
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (true) {
        std::vector<JobLine> ignored;
        if (end_test(ignored)) return true;
        if (monitor_->running() || std::chrono::steady_clock::now() >= give_up) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

bool PlayJob::end_test(std::vector<JobLine>& lines) {
    {
        const std::lock_guard lock(mutex_);
        if (!test_in_game_) return true;
    }
    // The map first: while it is in the game, our plugin has to be there too, which keeps it out of a normal start.
    const Status       maps = dist::take_test_maps_out(maps_dir_);
    const evr::Problem runtime = maps.ok() ? evr::end_test_start(dist::game_exe(install_root_).parent_path(), runtime_parts_) : evr::Problem{};
    if (runtime.ok() && maps.ok()) {
        lines.push_back({LineLevel::Info, "editor", "The test map and its settings are out of the game again."});
        const std::lock_guard lock(mutex_);
        test_in_game_ = false;
        return true;
    }
    constexpr std::string_view kLater = " EchoConstruct keeps trying while it is open, and again when it starts.";
    if (!runtime.ok()) lines.push_back({LineLevel::Warning, "editor", "EVR-Runtime's settings aren't back yet: " + runtime_problem(runtime) + std::string(kLater)});
    if (!maps.ok()) lines.push_back({LineLevel::Warning, "editor", "The test map is still in the game: " + sentence(maps.diagnostics().front().message) + std::string(kLater)});
    return false;
}

namespace detail {
bool g_marks_mutant_carry_in_place = false;   // must-fail (--mattex6-mutant carry-in-place): an own copy ships under the game's key
}

std::vector<nevrmap::StockMark> stock_marks_of(const model::Document& doc) {
    std::vector<nevrmap::StockMark> out;
    out.reserve(doc.derived_marks.size());
    for (const model::DerivedMark& m : doc.derived_marks) {
        const u64 row_type = codecs::record_type_of(m.kind).value_or(m.stock_type);
        const u64 row_name = static_cast<u64>(m.name);
        // A game asset edited under its own key is not a duplicate: carried as one it would ship as a recipe over the
        // game's key. Left out, the writers refuse it as the game's file changed (NEVRMAP.STOCK_KEY_CHANGED).
        if (row_type == m.stock_type && row_name == m.stock_name) continue;
        out.push_back({m.stock_type, m.stock_name, m.stock_sha256, row_type, detail::g_marks_mutant_carry_in_place ? m.stock_name : row_name});
    }
    return out;
}

double PlayJob::since_click() const {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - clicked_).count();
}

void PlayJob::emit(LineLevel level, std::string_view source, std::string text) {
    const std::lock_guard lock(mutex_);
    pending_.lines.push_back({level, source, std::move(text)});
}

void PlayJob::set_step(std::string text) {
    const std::lock_guard lock(mutex_);
    step_ = std::move(text);
}

PlayJob::Step PlayJob::step() const {
    Step step{.share = quest_pictures_done(this)};
    const std::lock_guard lock(mutex_);
    step.text = step_;
    if (server_) step.share = server_->share();
    if (const script::ScriptsBuilt built = script::scripts_built(); built.done < built.total)
        step.text = (step_.empty() ? "PC: script " : "Quest: script ") + std::to_string(built.done + 1) + " of " + std::to_string(built.total);
    return step;
}

void PlayJob::set_stage(JobStage stage) {
    const std::lock_guard lock(mutex_);
    stage_ = stage;
}

void PlayJob::install_export(const JobRequest& request, std::span<const fs::path> files) {
    if (!request.copy_into_game) {
        emit(LineLevel::Info, "editor", "Not copied into the maps folder: written to " + echo::path_utf8(files.front().parent_path()) + " only.");
        return set_stage(JobStage::Finished);
    }
    const fs::path maps = dist::maps_folder(request.install_root, request.maps_root);
    if (maps.empty()) {
        keep_out_of_game("Echo VR was not found on this PC, so the map was not put into the game. Choose the Echo VR folder in Settings, then press \"Export again\".");
        emit(LineLevel::Warning, "editor", game_note() + " It is written to " + echo::path_utf8(files.front().parent_path()) + ".");
        return set_stage(JobStage::Finished);
    }
    std::string warnings;
    const auto  warn = [&](const Diagnostic& d) {
        warnings += " " + d.message;
        emit(LineLevel::Warning, "editor", d.message);
        const std::lock_guard lock(mutex_);
        pending_.issues.push_back({Severity::Warning, d.code, d.message, {}});
    };
    const bool older_loader = has_older_map_loader(dist::game_exe(request.install_root).parent_path(), request.runtime_parts);
    for (const fs::path& file : files) {
        const std::string name = file == files.front() ? map_name_ : echo::path_utf8(file.stem());
        if (const std::optional<Diagnostic> problem = dist::map_load_problem(file, name, maps, older_loader)) {
            warn(*problem);
        } else if (older_loader && name.size() > dist::kNameForEveryPlayer) {
            warn({Severity::Warning, "PLAY.NAME_LONG",
                  "The name " + name + " has " + std::to_string(name.size()) + " characters. Players whose Echo VR lies in a folder with a longer path than "
                  "yours may not be able to load it. Up to " + std::to_string(dist::kNameForEveryPlayer) + " is safe for nearly everyone.", {}, {}});
        }
    }
    // The game loads a map only from a file with the map's name; the export may have another one.
    std::vector<fs::path> for_game(files.begin(), files.end());
    if (files.front().stem() != echo::path_from_utf8(map_name_)) {
        std::error_code ec;
        for_game.front() = build_folder() / echo::path_from_utf8(map_name_ + std::string(kfclvl::kExtension));
        fs::create_directories(build_folder(), ec);
        if (!fs::copy_file(files.front(), for_game.front(), fs::copy_options::overwrite_existing, ec)) {
            keep_out_of_game("The map was not put into the game, because Windows did not let the editor make a copy of it. Check that the disk isn't full, then press \"Export again\".");
            emit(LineLevel::Warning, "editor", game_note());
            return set_stage(JobStage::Finished);
        }
    }
    std::vector<dist::MapBackup> not_put_back;
    Result<dist::GameInstall>    installed = dist::install_into_game(for_game, maps, request.project, &not_put_back);
    if (!installed.has_value()) {
        const Diagnostic& why = installed.diagnostics().front();
        if (why.code == "SELFTEST_NO_GAME_WRITE") {
            emit(LineLevel::Warning, "editor", "Self-test: the map was not copied into the maps folder " + echo::path_utf8(maps) + ".");
            return set_stage(JobStage::Finished);
        }
        if (why.code == dist::kBackupFailed) {
            keep_out_of_game(why.message + " Move that file somewhere else yourself, then press \"Export again\".");
            emit(LineLevel::Warning, "editor", why.message);
            return set_stage(JobStage::Finished);
        }
        const std::string what_now = !not_put_back.empty() ? " Close Echo VR, then press \"Put the old map back\"."
                                     : why.code == "PLAY.MAP_INSTALL" ? " Close Echo VR, then press \"Export again\"."
                                                                      : " Your map file is fine. Press \"Export again\" when that is fixed.";
        keep_out_of_game(why.message + what_now, std::move(not_put_back));
        return fail("Copying into the maps folder", {installed.diagnostics().begin(), installed.diagnostics().end()});
    }
    emit(LineLevel::Success, "editor",
         "Installed in " + echo::path_utf8(maps) + (files.size() > 1 ? " with its custom host family" : "") +
             "; Echo VR loads it from there.");
    std::string note = "It is in the game too." + warnings;
    for (const dist::MapBackup& old : installed.value().backups) {
        note += " The game already had a map file called " + echo::path_utf8(old.file.filename()) + ". It is now in " + echo::path_utf8(old.backup) + ".";
        emit(LineLevel::Info, "editor", "The maps folder had another " + echo::path_utf8(old.file.filename()) + "; it was backed up to " + echo::path_utf8(old.backup) + ".");
    }
    set_game_note(std::move(note), std::move(installed.value().backups));
    set_stage(JobStage::Finished);
}

void PlayJob::set_game_note(std::string text, std::vector<dist::MapBackup> backups) {
    const std::lock_guard lock(mutex_);
    game_note_ = std::move(text);
    map_backups_ = std::move(backups);
}

void PlayJob::keep_out_of_game(std::string why, std::vector<dist::MapBackup> backups) {
    set_game_note(std::move(why), std::move(backups));
    kept_out_of_game_ = true;
}

std::string PlayJob::game_note() const {
    const std::lock_guard lock(mutex_);
    return game_note_;
}

bool PlayJob::can_put_old_map_back() const {
    const std::lock_guard lock(mutex_);
    return !map_backups_.empty();
}

void PlayJob::put_old_map_back() {
    const std::lock_guard lock(mutex_);
    for (const dist::MapBackup& old : map_backups_) {
        if (const Status back = dist::put_map_back(old); !back.ok()) {
            game_note_ = back.diagnostics().front().message;
            return;
        }
    }
    map_backups_.clear();
    game_note_ = "The old map is back in the game. Your export is still in its own folder.";
}

namespace {

std::optional<ActorId> object_with_model(const model::Document& doc, u64 model) {
    for (const model::Actor& actor : doc.actors) {
        const std::vector<importers::DrawnModel> drawn = importers::drawn_models(actor);
        if (std::ranges::find(drawn, model, &importers::DrawnModel::asset) != drawn.end()) return actor.id;
    }
    return std::nullopt;
}

}  // namespace

void PlayJob::fail(std::string_view doing, const std::vector<Diagnostic>& diagnostics, const model::Document* made_from) {
    if (cdn_publish_run_ && !cdn_publish_run_->done()) {
        cdn_publish_run_->found(diagnostics);
        cdn_publish_run_->finish(false, std::nullopt);
    }
    const std::lock_guard lock(mutex_);
    bool any = false;
    for (const Diagnostic& d : diagnostics) {
        if (d.severity == Severity::Info) continue;
        any = true;
        const std::string text = !d.message.empty() ? sentence(d.message)
                                                    : "[" + d.code + "] about [" + persistence::shown_actor_name(d.subject) + "] spec [" + d.spec_id.value_or("") + "], with no sentence";
        const bool about_model = made_from != nullptr && d.subject_kind == foundation::IdKind::Model;
        pending_.issues.push_back({d.severity, d.code, text, about_model ? object_with_model(*made_from, d.subject_id) : std::nullopt});
        pending_.lines.push_back({d.severity == Severity::Blocking ? LineLevel::Error : LineLevel::Warning, "editor",
                                  std::string(doing) + (d.severity == Severity::Blocking ? " failed: " : " warning: ") + text +
                                      (d.subject.empty() ? std::string() : " (" + persistence::shown_actor_name(d.subject) + ")")});
    }
    if (!any) {
        const std::string text = std::string(doing) + " failed without saying why.";
        pending_.issues.push_back({Severity::Blocking, "PLAY.UNKNOWN", text, {}});
        pending_.lines.push_back({LineLevel::Error, "editor", text});
    }
    stage_ = JobStage::Failed;
}

namespace {

// Why a map with lighting or reflections of its own ships the original level's, when no part of it is lit.
std::optional<Diagnostic> own_lighting_left_out(const ExportSnapshot& snapshot) {
    const bool reflections = bakes_own_reflections(snapshot.document);
    const bool lighting = snapshot.stock_fingerprints
                          && !bakes::stock_state(lighting_fingerprints(snapshot), *snapshot.stock_fingerprints).lightmap_is_stock;
    if (!reflections && !lighting) return std::nullopt;
    const std::string what = reflections && lighting ? "lighting and reflections are" : reflections ? "reflections are" : "lighting is";
    const std::string why = snapshot.bake_support && !snapshot.bake_support->lighting
                                ? "this level's lighting can't be redone (" + snapshot.bake_support->reason + ")"
                                : std::string("the editor's lighting had not started when this began. Try again once the map is on screen");
    return Diagnostic{Severity::Warning, "BAKE.LEFT_OUT",
                      "The map's own " + what + " left out, and the original level's are used: " + why + ".", snapshot.level, {}};
}

}  // namespace

std::optional<BakeStageInput> PlayJob::bake(ExportSnapshot& snapshot) {
    const Result<bakes::BakeParts> resolved = bake_parts_for(snapshot, parts_, *pipeline_);
    if (!resolved.ok()) {
        std::vector<Diagnostic> why(resolved.diagnostics().begin(), resolved.diagnostics().end());
        // A blank map whose lighting cannot bake here (BAKE.UNSUPPORTED) still ships, with flat sky lighting.
        const bool unsupported = std::any_of(why.begin(), why.end(), [](const Diagnostic& d) { return d.code == "BAKE.UNSUPPORTED"; });
        if (unsupported && lighting_fallback_) return ship_fallback_lighting(snapshot, std::move(why));
        fail("Finishing the lighting", why);
        return std::nullopt;
    }
    for (const Diagnostic& d : resolved.diagnostics()) {
        if (d.severity != Severity::Warning || without_bake_) continue;   // the pass before Play without baking said them
        const std::lock_guard lock(mutex_);
        pending_.issues.push_back({d.severity, d.code, sentence(d.message), {}});
        pending_.lines.push_back({LineLevel::Warning, "editor", sentence(d.message)});
    }
    const bakes::BakeParts parts = resolved.value();
    if (!parts.lighting && !parts.probes) {
        const std::optional<Diagnostic> left_out = resolved.diagnostics().empty() ? own_lighting_left_out(snapshot) : std::nullopt;
        if (left_out) {
            const std::lock_guard lock(mutex_);
            pending_.issues.push_back({left_out->severity, left_out->code, left_out->message, {}});
            pending_.lines.push_back({LineLevel::Warning, "editor", left_out->message});
        }
        return BakeStageInput{};
    }
    if (!snapshot.cache) {
        fail("Finishing the lighting", {{Severity::Blocking, "BAKE.FAILED",
                                  "The map's lighting can't be finished yet. Save the map, then export again.", {}, {}}});
        return std::nullopt;
    }
    const bool play = kind_ == JobKind::Play;
    bool may_bake = (bake_before_play_ && !without_bake_) || (!play && full_rebake_on_export_);
    const bool bake_optional = play && may_bake;
    if (!may_bake) {
        const std::vector<ActorId> unbaked = unbaked_import_actors(
            snapshot.document, snapshot.bake.lighting ? snapshot.bake_from : std::nullopt, snapshot.stock_fingerprints);
        const auto objects_are = [](std::size_t n) {
            return std::to_string(n) + (n == 1 ? " imported object is" : " imported objects are");
        };
        // A movable import is not lit correctly in game yet (black on a blank map, overbright on a stock arena:
        // MOVABLE2), so an unbaked import plays as a movable only when the player opts in.
        if (!unbaked.empty() && !allow_unbaked_movables_) {
            may_bake = true;
            emit(LineLevel::Warning, "editor",
                 objects_are(unbaked.size()) + " not lit yet, and the game can't light them itself, so the lighting is "
                     "finished first.");
        } else if (!unbaked.empty() && !movables_have_volume_light(snapshot.document, snapshot.bake.lighting.get())) {
            may_bake = true;
            emit(LineLevel::Warning, "editor",
                 objects_are(unbaked.size()) + " not lit yet and this map has no light for moving objects yet, so the "
                     "lighting is finished first: they would be black.");
        } else if (!unbaked.empty()) {
            const Result<u32> movables = ship_unbaked_imports_as_movables(snapshot.document, unbaked, map_name_);
            const bool no_static_left = std::any_of(movables.diagnostics().begin(), movables.diagnostics().end(),
                                                    [](const Diagnostic& d) { return d.code == kNoStaticLeft; });
            if (no_static_left) {
                may_bake = true;
                emit(LineLevel::Warning, "editor",
                     objects_are(unbaked.size()) + " not lit yet and the map has no other fixed object, so the lighting "
                         "is finished first: the game can't load a map without one.");
            } else if (!movables.has_value()) {
                fail("Exporting", {movables.diagnostics().begin(), movables.diagnostics().end()});
                return std::nullopt;
            } else if (movables.value() > 0) {
                emit(LineLevel::Info, "editor",
                     objects_are(movables.value()) + " not lit yet: it is lit like a moving object for now. Press Finish "
                         "lighting for the full light.");
            }
        }
    }
    set_stage(!may_bake && (snapshot.bake.lighting || statics_needing_lightmap_rebake(snapshot.document).empty()) ? JobStage::Exporting
                                                                                                                : JobStage::BakingFinal);
    render::BakeProgress progress;
    const auto set_note = [&](std::string note) {
        const std::lock_guard lock(mutex_);
        lighting_note_ = std::move(note);
    };
    const auto before_blank_map_bake = [&] {
        set_note("Finishing the lighting first");
        set_stage(JobStage::BakingFinal);
        emit(LineLevel::Info, "editor",
             "A map made from nothing has no lighting to start from, so the lighting is finished first.");
    };
    const auto cancelled = [&]() -> std::optional<BakeStageInput> {
        emit(LineLevel::Warning, "editor", std::string(play ? "Play" : "Export") + " cancelled; nothing was saved.");
        set_stage(JobStage::Cancelled);
        return std::nullopt;
    };
    if (gpusafe::exclusive_jobs() > 0) {
        emit(LineLevel::Info, "editor", "Waiting for the lighting the editor is already finishing.");
        if (!wait_for_bakes_in_process(cancel_)) return cancelled();
    }
    // Play and Export both ship Final: a quick preview bake never reaches the game.
    bool skipped_bake = false;
    Result<ShippedBake> shipped = [&] {
        // The same hold as the editor's own bakes: the machine-wide GPU lock, the viewport paced, the Content
        // pre-render paused, taken at the first GPU step only. It ends with the bake, before the export and the game.
        GpuLockedPipeline gpu(pipeline_, "play-bake", stop_gpu_wait_, [this, bake_optional] {
            const std::string who = gpusafe::machine_lock_holders_text();
            {
                const std::lock_guard lock(mutex_);
                gpu_wait_ = who;
                bake_optional_ = bake_optional;
            }
            emit(LineLevel::Info, "editor",
                 "Waiting for the GPU: " + who + " is using it (machine-wide GPU lock)."
                     + (bake_optional ? " Play without waiting uses the last finished lighting." : ""));
        });
        render::open_bake_log();
        Result<ShippedBake> baked = bake_for_ship(snapshot, bakes::BakeQuality::Final, may_bake, parts, *snapshot.cache,
                                                  progress, cancel_, gpu, before_blank_map_bake,
                                                  ship_scope(snapshot, !play && full_rebake_on_export_));
        render::close_bake_log();
        skipped_bake = bake_optional && gpu.asked_for_gpu() && !gpu.held() && without_bake_ && !cancel_;
        return baked;
    }();
    {
        const std::lock_guard lock(mutex_);
        gpu_wait_.clear();
        bake_optional_ = false;
    }
    if (cancel_) return cancelled();
    if (skipped_bake) {
        emit(LineLevel::Info, "editor", "Playing without waiting: the last finished lighting is used as it is.");
        stop_gpu_wait_ = false;
        if (cancel_) stop_gpu_wait_ = true;
        return bake(snapshot);
    }
    if (!shipped.ok()) {
        std::vector<Diagnostic> why(shipped.diagnostics().begin(), shipped.diagnostics().end());
        if (lighting_fallback_ && bake_refusal_has_fallback(why)) return ship_fallback_lighting(snapshot, std::move(why));
        if (!play) why = export_bake_refusal(std::move(why));
        fail("Finishing the lighting", why);
        return std::nullopt;
    }
    Result<BakeStageInput> input = bake_stage_input(snapshot, shipped.value(), *pipeline_);
    if (!input.ok()) {
        fail("Finishing the lighting", {input.diagnostics().begin(), input.diagnostics().end()});
        return std::nullopt;
    }
    const ShippedBake& ship = shipped.value();
    for (const Diagnostic& d : shipped.diagnostics()) {
        if (d.severity == Severity::Warning) emit(LineLevel::Warning, "editor", d.message);
    }
    if (ship.relit == 0u) {
        emit(LineLevel::Info, "editor", "The lighting is up to date.");
    } else if (ship.relit) {
        emit(LineLevel::Info, "editor",
             "Finished the lighting of the " + std::to_string(*ship.relit)
                 + (*ship.relit == 1 ? " object" : " objects") + " that changed.");
    }
    if (ship.lighting == PlayLighting::LastBake) {
        const std::string note = last_bake_note(ship);
        set_note(note);
        const std::string unlit = ship.added_since == 0 ? std::string()
                                : ship.added_since == 1 ? " The object added since is not lit."
                                : " The " + std::to_string(ship.added_since) + " objects added since are not lit.";
        emit(LineLevel::Warning, "editor",
             note + "." + unlit + " Press Finish lighting to see your changes lit in the game.");
    } else if (ship.lighting == PlayLighting::Original) {
        set_note("Using the original level's lighting");
        emit(LineLevel::Warning, "editor",
             "The lighting isn't finished, so the whole map shows the original level's lighting. Press Finish lighting "
             "to light your changes.");
    } else if (ship.lighting == PlayLighting::BlankMapBaked) {
        set_note("");
    }
    if (ship.lighting != PlayLighting::LastBake && ship.lighting != PlayLighting::Original
        && ship.original_reflections) {
        set_note("Using the original level's reflections");
        emit(LineLevel::Warning, "editor",
             "The lighting isn't finished, so the map shows the original level's reflections. Press Finish lighting to "
             "see yours in the game.");
    }
    set_stage(JobStage::Exporting);
    return std::move(input.value());
}

// No bake could run: ships fallback_lighting_for_ship's lighting with BAKE.FALLBACK's Warning. When even that
// cannot ship, the bake's own refusal stands.
std::optional<BakeStageInput> PlayJob::ship_fallback_lighting(ExportSnapshot& snapshot, std::vector<Diagnostic> why) {
    const bool play = kind_ == JobKind::Play;
    const auto refuse = [&] {
        fail("Finishing the lighting", play ? why : export_bake_refusal(why));
        return std::nullopt;
    };
    set_stage(JobStage::BakingFinal);
    Result<ShippedBake> shipped = fallback_lighting_for_ship(snapshot, parts_, snapshot.cache.get(), *pipeline_, cancel_);
    if (cancel_) {
        emit(LineLevel::Warning, "editor", std::string(play ? "Play" : "Export") + " cancelled; nothing was saved.");
        set_stage(JobStage::Cancelled);
        return std::nullopt;
    }
    if (!shipped.ok()) return refuse();
    Result<BakeStageInput> input = bake_stage_input(snapshot, shipped.value(), *pipeline_);
    if (!input.ok()) return refuse();
    const std::string text = fallback_lighting_text(shipped.value(), fallback_cause(why));
    {
        const std::lock_guard lock(mutex_);
        fallback_text_ = text;
        lighting_note_ = shipped.value().lighting == PlayLighting::Simple ? "Simple lighting (the lighting could not be finished)"
                                                                          : "Older lighting (the lighting could not be finished)";
        pending_.issues.push_back({Severity::Warning, kFallbackCode, text, {}});
        pending_.lines.push_back({LineLevel::Warning, "editor", text});
    }
    for (const Diagnostic& d : shipped.diagnostics()) {
        if (d.severity == Severity::Warning) emit(LineLevel::Warning, "editor", d.message);
    }
    set_stage(JobStage::Exporting);
    return std::move(input.value());
}

std::optional<model::ValidationIssue> export_stale_issue(const ExportSnapshot& snapshot, bakes::BakeParts rebuilt) {
    model::LayoutDelta layout;
    if (const std::optional<model::ImportPoses> poses = codecs::import_pose_map(snapshot.document)) {
        layout = model::layout_delta(snapshot.document, *poses);
    }
    model::BakeDelta bake;
    if (snapshot.stock_fingerprints) {
        const bakes::StaleSummary shipped =
            shipped_staleness(lighting_fingerprints(snapshot), *snapshot.stock_fingerprints, snapshot.bake_from, snapshot.bake);
        // A rebuilt part is fresh or the export refused (BAKE.STALE) before reaching here.
        bake.known = true;
        bake.lighting_stale = shipped.lighting_stale && !rebuilt.lighting;
        bake.probes_stale = shipped.probes_stale && !rebuilt.probes && !keeps_game_light(snapshot);
        bake.lighting_bakes = rebuilt.lighting;
        bake.probes_bakes = rebuilt.probes;
        bake.changed = shipped.hatch;
    }
    return model::carried_stale_issue(snapshot.carried, layout, bake, importers::carried_rule);
}

namespace {

ServerFileRequest server_file_request(const BuiltMap& built, const ExportSnapshot& snapshot, const ExportOptions& options, const JobRequest& request) {
    ServerFileRequest out;
    out.title = built.map.title;
    out.author = request.author;
    if (!built.map.version.empty()) out.version = built.map.version;
    out.made_with = request.made_with;
    out.submode = built.map.submode;
    out.objective = snapshot.mode.combat_mode;
    out.team_size = snapshot.mode.team_size;
    out.server_rules = snapshot.mode.server_rules;
    out.corpus = snapshot.corpus;
    out.game = request.install_root;
    const auto& renames = request.host_copy ? request.host_copy->renames : options.level_renames;
    for (const auto& [stock, copy] : renames) out.renames.emplace(static_cast<u64>(rad_hash(stock)), static_cast<u64>(rad_hash(copy)));
    if (request.host_copy) out.gametype = dist::host_gametype(static_cast<u64>(rad_hash(request.host_copy->host)));
    else if (!built.map.gametypes.empty()) out.gametype = built.map.gametypes.front();
    out.levels.push_back(server_level(built, snapshot, options.map_name));
    out.settings = server_settings(built.rule_rows, snapshot.corpus, snapshot.names, snapshot.level, out.left_out);
    if (request.host_copy || !options.level_renames.empty()) return out;   // its other rooms are copies, built after this
    add_stock_rooms(out, snapshot.level, snapshot.names);
    return out;
}

// The Quest version of each of `levels`, up to the first room the Quest map lacks.
std::vector<ServerQuestLevel> quest_levels(const QuestExport& quest, std::span<const ServerLevel> levels) {
    std::vector<ServerQuestLevel> out;
    std::unordered_map<u64, std::size_t> at;   // by the level's PC name: its rows get the Quest one only when the file is written
    std::unordered_map<u64, u64>         pc_type;
    for (const u64 type : server_level_types())
        if (const std::optional<u64> android = platform::retype(type, platform::Platform::Android)) pc_type.emplace(*android, type);
    for (const ServerLevel& level : levels) {
        at.emplace(static_cast<u64>(rad_hash(level.name)), out.size());
        out.push_back({quest::quest_load_name(level.name, quest::QuestApk::Standard), {}});
    }
    for (const quest::QuestEmitOutput& made : quest.levels()) {
        std::size_t offset = 0;
        for (const quest::IndexEntry& row : made.package.index()) {
            const auto level = at.find(static_cast<u64>(row.name));
            const auto type = pc_type.find(static_cast<u64>(row.type));
            if (level != at.end() && type != pc_type.end()) {
                const std::span<const u8> file = made.package.bytes().subspan(offset, row.bytes);
                out[level->second].files.emplace(type->second, std::vector<u8>(file.begin(), file.end()));
            }
            offset += row.bytes;
        }
    }
    for (std::size_t i = 1; i < out.size(); ++i) {
        ServerQuestLevel& level = out[i];
        if (!level.files.empty()) continue;   // else the room is the game's own
        const u64 name = static_cast<u64>(rad_hash(level.name));
        for (const auto& [android, type] : pc_type) {
            if (quest.context() == nullptr || !quest.context()->quest->has(android, name)) continue;
            if (Result<std::vector<u8>> file = quest.context()->quest->read(android, name); file.has_value()) level.files.emplace(type, std::move(file.value()));
        }
        if (level.files.empty()) {
            out.resize(i);
            break;
        }
    }
    return out;
}

}  // namespace

void PlayJob::run(ExportSnapshot snapshot, JobRequest request) {
    const script::ScopedToolCancel   cancel_tools(cancel_);
    const script::ScopedToolsAwaited somebody_waits;
    if (kind_ == JobKind::Play && !snapshot.parent.empty() &&
        dist::loads_under_tutorial_global(static_cast<u64>(rad_hash(snapshot.parent)))) {
        return fail("Play", {Diagnostic{Severity::Blocking, "PLAY.TUTORIAL_PARENT",
                                        map_name_ + "'s parent level is " + snapshot.parent +
                                            ", which loads the single-player tutorial's gamespace r14_glb_global_tutorial. Play starts "
                                            "every map in a multiplayer session, which already runs r14_glb_global_mp, and the game "
                                            "cannot hold both: the map never finishes loading. Set Parent level to r14_glb_global_mp "
                                            "in Level, then Play again.",
                                        snapshot.parent, {}}});
    }
    if (!request.reuse_package.empty()) {
        std::error_code ec;
        for (const fs::path& file : request.reuse_package) {
            if (fs::is_regular_file(file, ec)) continue;
            return fail("Play", {Diagnostic{Severity::Blocking, "PLAY.AGAIN.PACKAGE_GONE",
                                            "The map the last Play installed (" + echo::path_utf8(file.filename()) +
                                                ") is no longer there. Press Play again: it exports the map anew.",
                                            echo::path_utf8(file), {}}});
        }
        emit(LineLevel::Info, "editor", "No changes since the last Play: starting the same map.");
        {
            const std::lock_guard lock(mutex_);
            output_ = request.reuse_package.front();
            package_ = request.reuse_package;
            timings_.exported = since_click();
        }
        return launch(request, request.reuse_package, request.export_options.force_replace_stock);
    }
    if (request.host_copy) {
        if (std::optional<Diagnostic> refused = host_copy_script_refusal(snapshot.corpus, request.host_copy->host)) return fail("Export", {*refused});
    }
    const auto one_package_only = [this] {
        return Diagnostic{Severity::Blocking, "PLAY.CDN_LOCAL.FAMILY",
                          map_name_ + " is made of several levels, and an online map is one file.", map_name_, {}};
    };
    if (cdn_publish_run_ && request.host_copy) return fail("Put it online", {one_package_only()});
    // Read now: the snapshot is released once the map is built.
    std::vector<nevrmap::StockMark> derived_marks;
    if (cdn_publish_run_) derived_marks = stock_marks_of(snapshot.document);
    std::optional<BakeStageInput> baked = bake(snapshot);
    if (!baked) return;
    std::error_code ec;
    ExportOptions   options = request.export_options;
    options.map_name = map_name_;
    if (request.targets.quest && perf::mutant("quest-renames-pc-map")) options.map_name = quest::quest_load_name(map_name_, quest::QuestApk::Standard);
    if (!request.host_copy && options.level_renames.empty()) options.level_renames = shipped_level_renames(snapshot.document, snapshot.level, map_name_);
    if (cdn_publish_run_ && !options.level_renames.empty()) return fail("Put it online", {one_package_only()});
    // Play stages into maps\.testmap, which only a -testmap launch reads, so testing a replacement
    // needs no acknowledgement (D2c section 10.4); the replacement warning still shows as an Issue.
    if (kind_ == JobKind::Play) options.force_replace_stock = true;
    // Play and every PC-only export run the PC half alone; the Quest half only reads what the PC half assembled.
    // Publish to CDN writes PC always, and Quest when its page asks, whatever the project's export targets say.
    const bool pc_wanted = kind_ != JobKind::Export || request.targets.pc || cdn_publish_run_;
    const bool quest_target = kind_ == JobKind::Export && (cdn_publish_run_ ? request.cdn_publish->settings.quest : request.targets.quest);
    if (options.output.empty()) {
        fs::create_directories(build_folder(), ec);
        options.output = build_folder() / (map_name_ + std::string(kfclvl::kExtension));
    }

    emit(LineLevel::Info, "editor", "Exporting '" + map_name_ + "'...");
    const fs::path   corpus = snapshot.corpus;
    const std::optional<model::ValidationIssue> kept_stale = export_stale_issue(snapshot, parts_);
    Result<BuiltMap> built = build_map_file(snapshot, options, request.author, request.scripts, *baked);
    const bool quest_runs = quest_target && !request.quest_data.empty();   // the Quest half reads the snapshot and the bake
    std::optional<std::vector<Diagnostic>> pc_failure;   // why PC gets no map, or not all its files; Quest goes on
    bool pc_target = pc_wanted;
    if (!built.has_value() && quest_runs && !cdn_publish_run_ && !cancel_ && only_programs_refused(built.diagnostics())) {
        if (pc_wanted) pc_failure.emplace(built.diagnostics().begin(), built.diagnostics().end());
        pc_target = false;
        built = build_map_file(snapshot, for_quest(options), request.author, request.scripts, *baked);
    }
    if (!built.has_value()) {
        if (!cancel_) return fail("Export", {built.diagnostics().begin(), built.diagnostics().end()}, &snapshot.document);
        emit(LineLevel::Warning, "editor", std::string(kind_ == JobKind::Play ? "Play" : "Export") + " cancelled; nothing was saved.");
        return set_stage(JobStage::Cancelled);
    }
    std::optional<ServerFileRequest> server;   // filled while a level is at hand, used once every file of the map is written
    if (kind_ == JobKind::Export && !cdn_publish_run_) server = server_file_request(built.value(), snapshot, options, request);
    const bool combat_map = quest_target && is_combat_map(snapshot.document, request.gametype, snapshot.level, snapshot.parent);
    if (combat_map) emit(LineLevel::Warning, "editor", kCombatUnfinished);
    if (!quest_runs) baked.reset();
    if (!request.host_copy && options.level_renames.empty() && !quest_runs) snapshot = {};
    built.value().map.made_with = request.made_with;
    {
        std::vector<UncheckedPart> unchecked;
        for (const CompiledScript& script : built.value().scripts) unchecked.insert(unchecked.end(), script.unchecked.begin(), script.unchecked.end());
        const std::lock_guard lock(mutex_);
        unchecked_ = std::move(unchecked);
    }
    for (const std::string& line : script_report_lines(built.value().scripts)) {
        emit(line.find("unchecked") != std::string::npos ? LineLevel::Warning : LineLevel::Info, "scripts", line);
    }
    const auto report_warnings = [&](std::span<const Diagnostic> diagnostics) {
        const std::lock_guard lock(mutex_);
        for (const Diagnostic& d : diagnostics) {
            if (d.severity != Severity::Warning) continue;
            pending_.issues.push_back({d.severity, d.code, sentence(d.message), {}});
            pending_.lines.push_back({LineLevel::Warning, "editor", sentence(d.message)});
        }
    };
    report_warnings(built.diagnostics());
    if (kept_stale) {
        const Diagnostic line{Severity::Warning, kept_stale->code, kept_stale->message + " " + kept_stale->fix, {}, {}};
        report_warnings(std::span(&line, 1));
    }
    // Written beside the target and renamed over it only once kept, so a cancel or a failure never
    // touches a file the user already had there.
    if (cdn_publish_run_) built.value().map.version = request.cdn_publish->version;   // E1 writes it into package.json, the .kfclvl too
    const fs::path partial = fs::path(options.output).concat(L".partial");
    Result<dist::StockIndex> stock = pc_target ? dist::StockIndex::load(request.install_root, corpus) : Result<dist::StockIndex>(std::vector<Diagnostic>{});
    if (pc_target && !stock.has_value()) return fail("Export", {stock.diagnostics().begin(), stock.diagnostics().end()});
    if (cdn_publish_run_ && !request.cdn_publish->hash_cache.empty()) stock.value().use_hash_cache(request.cdn_publish->hash_cache);
    if (pc_target) {
        fs::create_directories(partial.parent_path(), ec);
        Status wrote = dist::write_map_file(built.value().map, stock.value(), partial);
        if (!wrote.ok()) {
            fs::remove(partial, ec);
            return fail("Export", {wrote.diagnostics().begin(), wrote.diagnostics().end()});
        }
        report_warnings(wrote.diagnostics());
    }
    if (kind_ == JobKind::Export && cancel_) {
        fs::remove(partial, ec);
        emit(LineLevel::Warning, "editor", "Export cancelled; nothing was saved.");
        return set_stage(JobStage::Cancelled);
    }
    if (pc_target) fs::rename(partial, options.output, ec);
    if (pc_target && ec) {
        fs::remove(partial, ec);
        return fail("Export", {Diagnostic{Severity::Blocking, "PLAY.EXPORT_REPLACE",
                                          "Windows did not let the editor save " + echo::path_utf8(options.output) +
                                              ". Close any program using that file, or choose another name.",
                                          echo::path_utf8(options.output), {}}});
    }
    if (pc_target && kind_ == JobKind::Export) {
        const std::lock_guard lock(mutex_);
        pending_.pc = TargetResult{TargetStatus::Written, options.output};
    }
    const bool replaces_stock = built.value().map.force_replace_stock;
    // A custom host family ships its copies of the host and siblings; a copy of a stock level that streams
    // sub-levels ships their copies (shipped_level_renames), so neither ever loads a stock family level.
    std::vector<std::pair<std::string, std::string>> members;
    if (request.host_copy) {
        members.emplace_back(request.host_copy->host, request.host_copy->host_copy);
        members.insert(members.end(), request.host_copy->siblings.begin(), request.host_copy->siblings.end());
    } else if (!options.level_renames.empty()) {
        members.assign(options.level_renames.begin() + 1, options.level_renames.end());
    }
    std::vector<fs::path>                  family_files{options.output};
    bool                                   family_ran = false;
    bool                                   family_cancelled = false;
    std::string                            making;   // the wait's text, which a script check replaces for a while
    // Each copy is built once from its own stock level, added to the Quest export while that half is healthy and
    // written for PC in the same iteration, so one copy is alive at a time.
    const auto family_pass = [&](QuestExport* quest_export, Status& quest_made) {
        family_ran = true;
        for (std::size_t i = 0; i < members.size(); ++i) {
            const auto& [listed_stock, copy] = members[i];
            const std::string& stock_name = perf::mutant("family-copies-one-stock") ? members.front().first : listed_stock;
            const bool quest_on = quest_export != nullptr && quest_made.ok();
            const bool pc_on = pc_target && !pc_failure;
            if (!quest_on && !pc_on) return;
            making = "Making the other rooms, " + std::to_string(i + 1) + " of " + std::to_string(members.size());
            set_step(making);
            emit(LineLevel::Info, "editor", "Exporting '" + copy + "', the custom copy of " + stock_name + "...");
            ExportOptions member{copy, fs::path(options.output).replace_filename(echo::path_from_utf8(copy + std::string(kfclvl::kExtension))),
                                 request.host_copy ? std::string(dist::host_gametype(static_cast<u64>(rad_hash(request.host_copy->host))))
                                                   : options.gametype};
            member.install_root = options.install_root;
            member.level_renames = request.host_copy ? request.host_copy->renames : options.level_renames;
            if (request.host_copy && stock_name == request.host_copy->host) member.must_link = request.host_copy->renames[1].first;
            member.parent_outside_family = !request.host_copy;
            const auto stop_here = [&] {
                family_cancelled = true;
                if (quest_on && quest_made.ok())
                    quest_made = Status(std::vector{quest_refusal(std::string(quest::kEmitCancelled), "The Quest export was cancelled.")});
            };
            if (cancel_) return stop_here();
            Result<FamilyCopy> family_copy = build_family_copy_parts(snapshot, stock_name, member, request.author);
            if (cancel_) return stop_here();
            if (!family_copy.has_value() && quest_on && only_programs_refused(family_copy.diagnostics())) {
                if (pc_on) pc_failure.emplace(family_copy.diagnostics().begin(), family_copy.diagnostics().end());
                family_copy = build_family_copy_parts(snapshot, stock_name, for_quest(member), request.author);
                if (cancel_) return stop_here();
            }
            if (!family_copy.has_value()) {
                if (!pc_failure) pc_failure.emplace(family_copy.diagnostics().begin(), family_copy.diagnostics().end());
                const std::string build = pc_target ? "PC build" : "build";
                for (std::size_t j = i; quest_on && j < members.size() && quest_made.ok(); ++j) {
                    quest_made = quest_export->note_family_pc_only(
                        map_name_, members[j].second, j == i ? "its " + build + " failed"
                                                             : "the copies stopped at '" + copy + "', whose " + build + " failed",
                        j == i && !family_copy.diagnostics().empty() ? family_copy.diagnostics().front().message : std::string());
                }
                return;
            }
            report_warnings(family_copy.diagnostics());
            FamilyCopy& fc = family_copy.value();
            fc.built.map.made_with = request.made_with;
            // A server loads the copy of the host, which loads the map.
            if (server) server->levels.insert(request.host_copy && i == 0 ? server->levels.begin() : server->levels.end(), server_level(fc.built, fc.snapshot, copy));
            if (quest_on && !perf::mutant("family-quest-main-snapshot")) {
                quest_made = quest_export->add_level(cancel_, fc.built, fc.snapshot, copy, member, nullptr, request.author, {},
                                                     QuestLevelRole::FamilyCopy);
            } else if (quest_on) {
                quest_made = quest_export->add_level(cancel_, built.value(), snapshot, copy, member, nullptr, request.author, {},
                                                     QuestLevelRole::FamilyCopy);
            }
            if (quest_on && !quest_made.ok() && !cancel_)
                (void)quest_export->note_family_pc_only(map_name_, copy, "its Quest conversion stopped; the Quest errors say why");
            if (pc_on && !pc_failure) {
                const fs::path copy_partial = fs::path(member.output).concat(L".partial");
                if (Status wrote = dist::write_map_file(fc.built.map, stock.value(), copy_partial); !wrote.ok()) {
                    fs::remove(copy_partial, ec);
                    pc_failure.emplace(wrote.diagnostics().begin(), wrote.diagnostics().end());
                } else if (fs::rename(copy_partial, member.output, ec); ec) {
                    fs::remove(copy_partial, ec);
                    pc_failure = std::vector{Diagnostic{Severity::Blocking, "PLAY.EXPORT_REPLACE",
                                                        "Windows did not let the editor save " + echo::path_utf8(member.output) +
                                                            ". Close any program using that file, or choose another name.",
                                                        echo::path_utf8(member.output), {}}};
                } else {
                    family_files.push_back(member.output);
                    if (g_export_level_observer) g_export_level_observer("pc", copy, fc.snapshot.document);
                }
                if (pc_failure && quest_on && perf::mutant("pc-copy-failure-returns-early")) {
                    quest_made = Status(*pc_failure);
                    return;
                }
            }
            if (cancel_) return stop_here();
        }
    };
    std::optional<QuestExport> quest_job;       // Publish to CDN packages the Quest half from it
    std::vector<Diagnostic>    quest_refused;   // why the Quest half has no package
    fs::path                   quest_file, quest_pack;   // the Quest map and the headset's file, once written
    std::string                quest_why;       // why it wasn't, a sentence
    TargetStatus               quest_status{};
    if (quest_target) {
        TargetResult                             result;
        std::shared_ptr<quest::ConversionReport> report;
        if (!quest_runs) {
            result.status = TargetStatus::Failed;
            const std::string why = result.why = "Quest was not exported: choose the Quest files in Settings > Game and export again.";
            quest_refused.push_back(quest_refusal(std::string(kCdnQuestRefused), why));
            emit(LineLevel::Warning, "quest", why);
        } else {
            emit(LineLevel::Info, "quest", "Exporting '" + map_name_ + "' for Quest...");
            if (cdn_publish_run_) request.quest_headset_test_pack = false;
            // Nobody chose the level, so a script that needs the map's own name decides.
            if (request.quest_level_by_mode && replaced_level_refusal(request, map_name_, snapshot, built.value())) request.quest_replace_level.reset();
            const auto on_check = [this, &making](u64 script, std::size_t at, std::size_t count) {
                set_step(count == 0 ? making : "Checking the script " + script_display_name(script) + " for Quest, " + std::to_string(at) + " of " + std::to_string(count));
            };
            making = "Making the Quest version. New scripts and pictures take the longest, and only the first time";
            set_step(making);
            QuestExport&                    quest_export = quest_job.emplace(this, cancel_, request, corpus, on_check);
            if (combat_map) quest_export.is_combat();
            const fs::path                  quest_dir = quest_output_dir(request, fs::path(options.output).parent_path(), map_name_);
            std::optional<Diagnostic>       refused = quest_output_refusal(request, quest_dir);
            if (!refused) refused = replaced_level_refusal(request, map_name_, snapshot, built.value());
            if (!refused && !wait_for_script_compiler(cancel_)) refused = quest_refusal(std::string(quest::kEmitCancelled), "The Quest export was cancelled.");
            if (!refused) refused = rooms_need_own_place(request, options, snapshot.level);
            const bool    stock_rooms = plays_in_stock_rooms(request, options, snapshot.level);
            ExportOptions quest_options = options;
            if (stock_rooms) {
                quest_options.level_renames.clear();
                quest_export.use_stock_rooms();
            } else {
                std::vector<std::string> copied;
                for (const auto& [stock_level, copy] : members) copied.push_back(stock_level);
                quest_export.expect_copies_of(std::move(copied));
            }
            Status made = refused ? Status(std::vector{*refused})
                                  : quest_export.add_level(cancel_, built.value(), snapshot, map_name_, quest_options,
                                                           baked ? &*baked : nullptr, request.author, request.scripts, QuestLevelRole::Main);
            if (!stock_rooms && !perf::mutant("quest-family-after-pc-return")) family_pass(&quest_export, made);
            if (made.ok() && cancel_) made = Status(std::vector{quest_refusal(std::string(quest::kEmitCancelled), "The Quest export was cancelled.")});
            set_step("Writing the Quest files");
            using QuestWritten = Result<QuestExport::Written>;
            QuestWritten pack = made.ok() ? quest_export.write(quest_dir, map_name_, built.value().map) : QuestWritten(diagnostics_of(made));
            result = quest_counts(*quest_export.report());
            if (pack.has_value() && !pack.value().pack.empty())
                write_for_everyone(pack.value().pack, options.publish.title, request.author, request.quest_replace_level.value_or(map_name_));
            // Only the headset pack changes stock Quest rows; the map file's changes are level-scoped aliases.
            const std::string replaces = pack.has_value() && !pack.value().pack.empty() && !request.quest_level_by_mode
                                             ? quest::quest_stock_replacement_message(request.quest_replace_level, quest_export.stock_rows())
                                             : std::string();
            report = quest_export.report();
            const std::lock_guard lock(mutex_);
            if (pack.has_value()) {
                result.status = TargetStatus::Written;
                result.path = quest_file = pack.value().map;
                result.pack = quest_pack = pack.value().pack;
                result.pack_replaces = request.quest_replace_level.value_or(std::string());
                pending_.lines.push_back({LineLevel::Success, "quest", "Saved the Quest map file to " + echo::path_utf8(result.path) + "."});
                if (!result.pack.empty())
                    pending_.lines.push_back({LineLevel::Success, "quest", "Saved and checked the file for headsets: " + echo::path_utf8(result.pack) + "."});
                if (!replaces.empty()) {
                    pending_.issues.push_back({Severity::Warning, "QUEST.EXPORT.REPLACES_STOCK", replaces, {}});
                    pending_.lines.push_back({LineLevel::Warning, "quest", replaces});
                }
            } else {
                const bool cancelled = cancel_ || std::ranges::any_of(pack.diagnostics(), [](const Diagnostic& d) { return d.code == quest::kEmitCancelled; });
                result.status = cancelled ? TargetStatus::Cancelled : TargetStatus::Failed;
                quest_refused.assign(pack.diagnostics().begin(), pack.diagnostics().end());
                if (quest_refused.empty()) quest_refused.push_back(quest_refusal(std::string(kCdnQuestRefused), "The Quest export stopped without a reason."));
                const auto stopped = std::ranges::find(quest_refused, Severity::Blocking, &Diagnostic::severity);   // notes can come first
                result.why = sentence((stopped != quest_refused.end() ? *stopped : quest_refused.front()).message);
                if (perf::mutant("quest-failure-removes-pc")) fs::remove(options.output, ec);
                // A Quest refusal is the Quest row's; the PC file already written stays as it is.
                for (const Diagnostic& d : pack.diagnostics()) {
                    const std::string text = "Quest: " + sentence(d.message);
                    pending_.issues.push_back({Severity::Warning, d.code, text, {}});
                    pending_.lines.push_back({cancelled ? LineLevel::Warning : LineLevel::Error, "quest", text});
                }
                if (pack.diagnostics().empty()) pending_.lines.push_back({LineLevel::Error, "quest", "Quest: the export stopped without a reason."});
            }
        }
        quest_why = result.why.substr(0, result.why.find(" Reason: "));   // the export itself shows the compiler's words
        quest_status = result.status;
        const std::lock_guard lock(mutex_);
        // One update carries both: poll names the report, then saves it beside result.path.
        pending_.quest_report = std::move(report);
        pending_.quest = std::move(result);
    }
    if (cdn_publish_run_) {
        for (const FileStamp& sound : cdn_sounds_) {
            if (stamp_of(sound.file) == sound) continue;
            return fail("Put it online", {Diagnostic{Severity::Blocking, "CDN.PUBLISH.SOUND_CHANGED",
                                                      "The sound file " + echo::path_utf8(sound.file.filename()) + " changed while the map was being made, so nothing was published. Publish again.",
                                                      echo::path_utf8(sound.file), {}}});
        }
        emit(LineLevel::Info, "editor", "Publishing '" + map_name_ + "' " + request.cdn_publish->version + " to the channel '" +
                                            request.cdn_publish->settings.channel + "'...");
        QuestPackager quest_packager;
        if (quest_target) {
            quest_packager = [&](const QuestPackageInput& in) -> Result<QuestPackage> {
                if (!quest_refused.empty()) return Result<QuestPackage>(std::vector<Diagnostic>(quest_refused));
                const auto progress = [this, shown = std::make_shared<std::atomic<int>>(-1)](float part) {
                    const int percent = static_cast<int>(part * 100.0f);
                    if (int last = shown->load(); percent > last && shown->compare_exchange_strong(last, percent))
                        cdn_publish_run_->step("Reading the Quest game's files, once for this copy of the game: " + std::to_string(percent) + "%");
                    return !cancel_ && !cdn_publish_run_->cancel_requested();
                };
                Result<QuestPackage> package = package_quest(*quest_job, in, request.cdn_publish->hash_cache, progress);
                if (!package.has_value() && package.diagnostics().front().code == quest::kStockReadStopped)
                    return std::vector{Diagnostic{Severity::Blocking, std::string(kCdnStopped), "Stopped before the upload; nothing was uploaded.", {}, {}}};
                return package;
            };
        }
        const Status published = run_cdn_publish(*request.cdn_publish, built.value().map, stock.value(), derived_marks, options.output,
                                                 quest_packager, [this] { return cancel_.load(); });
        if (!published.ok()) return fail("Put it online", {published.diagnostics().begin(), published.diagnostics().end()});
        const CdnRunView result = cdn_publish_run_->view();
        emit(LineLevel::Info, "editor", result.doing + ": " + std::to_string(result.uploaded.size()) + " objects uploaded, " +
                                            std::to_string(result.already_there) + " pieces were already in the bucket.");
    }
    baked.reset();
    built = Result<BuiltMap>(std::vector<Diagnostic>{});   // free the assembled package before the game loads
    if (!family_ran) {
        Status no_quest;
        family_pass(nullptr, no_quest);
    }
    const bool some_map_written = pc_target || !quest_file.empty();
    // One place for the server file, whichever half was exported: beside the PC map, if there is one.
    fs::path server_folder = fs::path(options.output).parent_path(), other_folder = quest_output_dir(request, server_folder, map_name_);
    if (!pc_target && !fs::exists(options.output, ec)) std::swap(server_folder, other_folder);
    if (server && some_map_written) {
        server->other_folder = other_folder;
        if (const std::string stuck = set_old_server_files_aside(*server, server_folder); !stuck.empty()) emit(LineLevel::Warning, "editor", stuck);
    }
    if (family_cancelled) {
        emit(LineLevel::Warning, "editor", "Cancelled; the files written so far stay beside the map.");
        return set_stage(JobStage::Cancelled);
    }
    if (pc_failure && pc_target) return fail("Export", *pc_failure);
    if (server && some_map_written) {
        if (!quest_file.empty()) server->quest = quest_levels(*quest_job, server->levels);
        else if (quest_target) server->no_quest = "The Quest map wasn't made. " + quest_why;
        else server->no_quest = "This export was for PC only. To let them in, export for PC and Quest together.";
        if (!pc_target) server->pc_not_made = "Only the Quest map was exported this time. If you changed the map since the last PC export, export for PC and Quest together, or PC players may not be able to join.";
        quest_job.reset();
        snapshot = {};
        set_step("Making the file for game servers");
        const std::shared_ptr<ServerFileJob> server_job = start_server_file(std::move(*server), server_folder);
        {
            const std::lock_guard lock(mutex_);
            pending_.server = server_ = server_job;
        }
        while (server_job->file() == nullptr) {
            if (cancel_) server_job->cancel();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (cancel_) {
            emit(LineLevel::Warning, "editor", "Cancelled; the files written so far stay beside the map.");
            return set_stage(JobStage::Cancelled);
        }
        if (const fs::path& file = server_job->file()->path; !file.empty()) {
            const Result<std::string> sum = script::sha256_of_file(file);
            const auto                put = [&](const fs::path& map, auto* put_hash) {
                if (sum.has_value() && put_hash(map, sum.value()).ok()) return;
                emit(LineLevel::Warning, "editor", "The map file " + echo::path_utf8(map.filename()) + " works, but Windows did not let the editor note in it which server file it belongs to. Check that the disk has room and export again.");
            };
            if (pc_target)
                for (const fs::path& map : family_files) put(map, dist::put_server_file_hash);
            if (!quest_file.empty()) put(quest_file, dist::put_server_file_hash);
            if (!quest_pack.empty()) {
                put(quest_pack, quest::put_server_file_hash);
                write_for_everyone(quest_pack, options.publish.title, request.author, request.quest_replace_level.value_or(map_name_));
            }
        }
    }
    if (pc_failure) return fail("Export", *pc_failure);   // Quest and its server file are written
    if (!pc_target) {
        snapshot = {};
        const std::lock_guard lock(mutex_);
        timings_.exported = since_click();
        // Not from pending_: the window may have taken it already.
        stage_ = quest_status == TargetStatus::Cancelled ? JobStage::Cancelled
               : quest_status == TargetStatus::Written   ? JobStage::Finished
                                                         : JobStage::Failed;
        return;
    }

    snapshot = {};

    const double exported = since_click();
    {
        const std::lock_guard lock(mutex_);
        output_ = options.output;
        package_ = family_files;
        timings_.exported = exported;
    }
    emit(LineLevel::Success, "editor",
         "Exported " + echo::path_utf8(options.output.filename()) + " (" + megabytes(fs::file_size(options.output, ec)) + ") in " +
             seconds(exported) + ".");

    if (kind_ == JobKind::Export) {
        emit(LineLevel::Success, "editor", "Saved to " + echo::path_utf8(options.output) + ".");
        // The team's list takes one file for a map.
        if (family_files.size() == 1 && options.output.stem() == echo::path_from_utf8(map_name_)) write_for_everyone(options.output, options.publish.title, request.author, map_name_);
        if (family_files.size() > 1) {
            emit(LineLevel::Success, "editor", "Its custom host family is saved beside it (" + std::to_string(family_files.size() - 1)
                                                   + " more files).");
        }
        return install_export(request, family_files);
    }
    launch(request, family_files, replaces_stock);
}

void PlayJob::finish_staged(const dist::LaunchRequest& launch, const fs::path& map) {
    StagedLaunch staged{dist::game_exe(launch.install_root), dist::launch_arguments(launch), dist::launch_environment(launch), map};
    emit(LineLevel::Success, "editor", "Prepared only; the game was not started. Play would run: " + staged_command_line(staged));
    {
        const std::lock_guard lock(mutex_);
        staged_ = std::move(staged);
    }
    set_stage(JobStage::Finished);
}

void PlayJob::launch(const JobRequest& request, const std::vector<fs::path>& family_files, bool replaces_stock) {
    if (dist::test_copy()) return fail("Play", {Diagnostic{Severity::Blocking, "TEST_COPY", dist::kTestCopyRefusal, {}, {}}});
    // Refused before staging: a self-test only stages, into its own scratch ECHOMAPS_ROOT, never the real maps folder.
    if (dist::game_launch_forbidden() && (!request.stage_only || request.maps_root.empty())) {
        return fail("Play", {Diagnostic{Severity::Blocking, "SELFTEST_NO_LAUNCH",
                                        "A self-test never starts Echo VR, so nothing was staged and the game was not started.", {}, {}}});
    }
    if (cancel_) {
        emit(LineLevel::Warning, "editor", "Play cancelled before installing; nothing was installed.");
        return set_stage(JobStage::Cancelled);
    }
    if (gpusafe::exclusive_jobs() > 0) {
        emit(LineLevel::Info, "editor", "Waiting until the lighting is finished before starting the game.");
        if (!wait_for_bakes_in_process(cancel_)) {
            emit(LineLevel::Warning, "editor", "Play cancelled before installing; nothing was installed.");
            return set_stage(JobStage::Cancelled);
        }
    }
    if (gpusafe::GpuParking::instance().in_flight() > 0) {
        emit(LineLevel::Info, "editor", "Waiting for the graphics card to finish the editor's earlier work; the game starts as "
                                        "soon as it does. Stop cancels Play.");
        if (!wait_for_parked_gpu_work(cancel_)) {
            emit(LineLevel::Warning, "editor", "Play cancelled before installing; nothing was installed.");
            return set_stage(JobStage::Cancelled);
        }
    }

    Result<dist::PlayTarget> target = request.host_copy ? dist::host_copy_play_target(request.host_copy->host_copy, request.host_copy->host)
                                                        : dist::play_target(map_name_, request.gametype);
    if (!target.has_value()) return fail("Play", {target.diagnostics().begin(), target.diagnostics().end()});
    const dist::PlayTarget& play = target.value();

    set_stage(JobStage::Installing);
    dist::PreflightOptions checks = request.preflight;
    checks.needs_nevr = false;
    if (Status ready = dist::preflight(request.install_root, checks); !ready.ok()) {
        return fail("Play", {ready.diagnostics().begin(), ready.diagnostics().end()});
    }
    dist::LaunchRequest launch{request.install_root, play.level, play.gametype};
    launch.maps_root = request.maps_root;
    launch.player_sign_in = true;
    launch.user_args = request.launch_args;

    // Prepared only: the player's own maps folder is left alone, or his next normal start would load the test map.
    if (request.stage_only && request.maps_root.empty()) return finish_staged(launch, family_files.front());

    const auto give_up = [this] {
        std::vector<JobLine> lines;
        end_test(lines);
        for (JobLine& line : lines) emit(line.level, line.source, std::move(line.text));
    };
    const fs::path bin = dist::game_exe(request.install_root).parent_path();
    const bool     older_loader = has_older_map_loader(bin, request.runtime_parts);
    std::vector<std::string> test_files;
    for (std::size_t i = 0; i < family_files.size(); ++i) {
        const std::string name = dist::play_test_name(i);
        if (const std::optional<Diagnostic> problem = dist::map_load_problem(family_files[i], name, maps_dir_, older_loader)) return fail("Play", {*problem});
        test_files.push_back(name + std::string(kfclvl::kExtension));
    }
    if (!request.stage_only) {
        // Before the map goes in: from here on another editor's clean-up leaves this test alone.
        const fs::path test_start = request.test_start_dll.empty() ? executable_dir() / evr::kTestStartDll : request.test_start_dll;
        if (const evr::Problem refused = evr::begin_test_start(bin, test_start, request.runtime_parts); !refused.ok()) {
            return fail("Play", {Diagnostic{Severity::Blocking, "PLAY.TEST_START", test_start_problem(refused), refused.subject, {}}});
        }
        const std::lock_guard lock(mutex_);
        test_in_game_ = true;
        test_files_ = std::move(test_files);
    }
    Result<std::vector<fs::path>> installed = dist::put_test_map_in(family_files, maps_dir_);
    if (!installed.has_value()) {
        give_up();
        return fail("Copying the test map into the game", {installed.diagnostics().begin(), installed.diagnostics().end()});
    }
    {
        const std::lock_guard lock(mutex_);
        timings_.installed = since_click();
    }
    if (request.stage_only) return finish_staged(launch, installed.value().front());
    emit(LineLevel::Info, "editor", "Put " + echo::path_utf8(installed.value().front().filename()) + " into the game's maps folder for this test.");
    if (cancel_) {
        give_up();
        emit(LineLevel::Warning, "editor", "Play cancelled before starting the game.");
        return set_stage(JobStage::Cancelled);
    }

    set_stage(JobStage::Launching);
    const std::string why = request.host_copy ? " (" + play.level + " is the custom copy of " + request.host_copy->host + " that loads " + map_name_ + ")"
                            : play.level != map_name_
                                ? " (the game loads " + map_name_ + " only inside " + play.level + "; the edited copy replaces the stock one there)"
                            : replaces_stock ? " (it replaces the stock level of that name)"
                                             : "";
    std::string own_args;
    for (const std::string& arg : request.launch_args) own_args += " " + arg;
    emit(LineLevel::Info, "editor", "Starting Echo VR to test the map: -level " + play.level + " -gametype " + play.gametype + why
                                        + (own_args.empty() ? "" : "; your launch arguments:" + own_args));
    const fs::path loader_log = maps_dir_.parent_path() / std::wstring(kfclvl::kLoaderLogName);
    std::vector<dist::FollowedLog> logs{{"game", dist::LogTail(bin / "plugins" / "evr-runtime.log")},
                                        {"loader", dist::LogTail(loader_log)},
                                        {"loader", dist::LogTail(evr::test_start_log(bin))}};
    for (dist::FollowedLog& log : logs) log.tail.skip_existing();
    Result<dist::GameProcess> game = dist::launch_game(launch);
    if (!game.has_value()) {
        give_up();
        return fail("Starting the game", {game.diagnostics().begin(), game.diagnostics().end()});
    }
    const u32        pid = game.value().pid();
    dist::PlayWatch  watch(std::move(game.value()), request.install_root, play.level, std::move(logs));
    const double     launched = since_click();

    std::unique_lock lock(mutex_);
    timings_.launched = launched;
    last_sign_of_life_ = std::chrono::steady_clock::now();
    game_pid_ = pid;
    if (cancel_) {
        watch.process().kill();
        watch.finish();
        pending_.lines.push_back({LineLevel::Warning, "editor", "Play cancelled; the game was closed."});
        lock.unlock();
        give_up();
        return set_stage(JobStage::Cancelled);
    }
    handoff_.emplace(std::move(watch));
    stage_ = JobStage::Loading;
    pending_.lines.push_back({LineLevel::Success, "editor",
                              "Echo VR started (process " + std::to_string(pid) + "), " + seconds(launched) + " after Play."});
}

void append_event_lines(std::vector<JobLine>& lines, const dist::PlayEvent& e) {
    if (e.source == "guard") {
        lines.push_back({LineLevel::Error, e.source, e.line});
    } else if (dist::shareable_log_line(e.line)) {
        const std::string_view script = dist::script_trace_kind(e.line);
        if (script.empty()) lines.push_back({LineLevel::Info, e.source, e.line});
        else lines.push_back({script == "error" ? LineLevel::Warning : LineLevel::Info, kScriptTraceSource, e.line});
    }
    const dist::Marker* marker = e.marker;
    if (marker == nullptr) return;
    LineLevel level = LineLevel::Info;
    if (marker->kind == dist::MarkerKind::Warning) level = LineLevel::Warning;
    if (marker->kind == dist::MarkerKind::Failure) level = LineLevel::Error;
    if (marker->id == "map_loaded" || marker->id == "in_game") level = LineLevel::Success;
    lines.push_back({level, e.source, std::string(marker->sentence)});
}

// Signs after which the game can't show the map any more, or would go online.
static bool ends_the_test(std::string_view marker) {
    return marker == "offline_refused" || marker == "public_session" || marker == "not_owned";
}

void PlayJob::check_waiting(JobUpdate& update) {
    const std::lock_guard lock(mutex_);
    if (stage_ != JobStage::Loading || ended_early_) return;
    const auto now = std::chrono::steady_clock::now();
    if (sign_in_refused_ && now - *sign_in_refused_ >= sign_in_wait_) {
        const std::string text = "Echo VR couldn't sign in, so the test was closed. Check that you can play normally, then try again.";
        update.lines.push_back({LineLevel::Error, "editor", text});
        update.issues.push_back({Severity::Blocking, "PLAY.SIGN_IN", text, {}});
        ended_early_ = true;
    } else if (!told_quiet_ && now - last_sign_of_life_ >= quiet_wait_) {
        const std::string text = "Nothing has happened in Echo VR for a while. If the map doesn't appear, press Stop, check that you can play "
                                 "normally, then press Play again.";
        update.lines.push_back({LineLevel::Warning, "editor", text});
        update.issues.push_back({Severity::Warning, "PLAY.QUIET", text, {}});
        told_quiet_ = true;
    }
}

void PlayJob::follow_game(JobUpdate& update) {
    const auto take = [&](std::vector<dist::PlayEvent> events) {
        for (dist::PlayEvent& e : events) {
            append_event_lines(update.lines, e);
            const std::lock_guard lock(mutex_);
            // The game would go to the level all the same, and crash there.
            for (const std::string& file : test_files_) {
                const std::string why = dist::loader_refusal(e.line, file);
                if (why.empty() || std::exchange(ended_early_, true)) continue;
                const std::string text = "Echo VR's map loader refused your map, so the test was closed: " + why;
                update.lines.push_back({LineLevel::Error, "editor", text});
                update.issues.push_back({Severity::Blocking, "PLAY.MAP_REFUSED", text, {}});
            }
            const dist::Marker* marker = e.marker;
            if (marker == nullptr) continue;

            if (marker->id == "map_loaded" && !timings_.map_loaded) timings_.map_loaded = since_click();
            if (marker->id == "in_game" && !timings_.in_game) {
                timings_.in_game = since_click();
                if (stage_ == JobStage::Loading) stage_ = JobStage::InGame;
            }
            if (marker->id == "net_peer") net_stopped_ = true;
            last_sign_of_life_ = std::chrono::steady_clock::now();
            if (marker->id == "sign_in_refused" && !sign_in_refused_) sign_in_refused_ = last_sign_of_life_;
            if (marker->id == "loading_global") sign_in_refused_.reset();
            if (ends_the_test(marker->id)) {
                if (std::exchange(ended_early_, true)) continue;
            }
            if (marker->kind == dist::MarkerKind::Failure) {
                update.issues.push_back({Severity::Blocking, "PLAY." + upper(marker->id), std::string(marker->sentence), {}});
            }
        }
    };

    take(monitor_->poll());
    check_waiting(update);
    if (ended_early_) monitor_->stop();
    if (monitor_->running()) return;
    take(monitor_->poll());   // lines the game wrote as it closed
    end_test(update.lines);

    // The guard sets its flag before it kills, so this sees a kill whose net_peer line never arrived.
    const bool guard_killed = monitor_->killed_for_network();
    const std::lock_guard lock(mutex_);
    if (guard_killed && !net_stopped_) {
        const dist::Marker* net_peer = dist::find_marker("net_peer");
        const std::string   text(net_peer ? net_peer->sentence : "The game was closed because it tried to reach the network.");
        update.lines.push_back({LineLevel::Error, "guard", text});
        update.issues.push_back({Severity::Blocking, "PLAY.NET_PEER", text, {}});
        net_stopped_ = true;
    }
    if (net_stopped_ || ended_early_) {
        stage_ = JobStage::Failed;
    } else if (cancel_) {
        update.lines.push_back({LineLevel::Info, "editor", "The game was closed."});
        stage_ = JobStage::Cancelled;
    } else if (stage_ == JobStage::Loading) {
        const dist::Marker* exited = dist::find_marker("exited");
        const std::string   text(exited ? exited->sentence : "The game closed before getting in game.");
        update.lines.push_back({LineLevel::Error, "editor", text});
        update.issues.push_back({Severity::Blocking, "PLAY.EXITED", text, {}});
        stage_ = JobStage::Failed;
    } else {
        update.lines.push_back({LineLevel::Info, "editor", "The game closed."});
        stage_ = JobStage::Finished;
    }
}

JobUpdate PlayJob::poll() {
    JobUpdate                      update;
    std::optional<dist::PlayWatch> watch;
    JobStage                       stage;
    {
        const std::lock_guard lock(mutex_);
        update = std::exchange(pending_, {});
        watch = std::exchange(handoff_, std::nullopt);
        stage = stage_;
    }
    if (update.quest_report) {
        foundation::fill_names(*update.quest_report);
        update.quest_report->assign_ids();   // a filled subject moves the entry's sort key
        if (update.quest.status == TargetStatus::Written) save_quest_report(*update.quest_report, map_name_, update);
        for (std::string& line : quest_unconverted_texture_lines(*update.quest_report))
            update.lines.push_back({LineLevel::Warning, "quest", std::move(line)});
    }
    if (watch) monitor_->watch(std::move(*watch));
    if (stage == JobStage::Loading || stage == JobStage::InGame) follow_game(update);
    return update;
}

void PlayJob::play_without_bake() {
    without_bake_ = true;
    stop_gpu_wait_ = true;
}

bool PlayJob::can_play_without_bake() const {
    const std::lock_guard lock(mutex_);
    return bake_optional_ && !without_bake_;
}

std::string PlayJob::gpu_wait() const {
    const std::lock_guard lock(mutex_);
    return gpu_wait_;
}

void PlayJob::cancel() {
    cancel_ = true;
    signal_quest_cancel(this);
    stop_gpu_wait_ = true;
    JobStage stage;
    {
        const std::lock_guard lock(mutex_);
        stage = stage_;
        if (handoff_) handoff_->process().kill();
    }
    if (stage == JobStage::Loading || stage == JobStage::InGame) monitor_->stop();
}

JobStage PlayJob::stage() const {
    const std::lock_guard lock(mutex_);
    return stage_;
}

bool PlayJob::done() const {
    const JobStage s = stage();
    return s == JobStage::Finished || s == JobStage::Failed || s == JobStage::Cancelled;
}

JobTimings PlayJob::timings() const {
    const std::lock_guard lock(mutex_);
    return timings_;
}

std::optional<fs::path> PlayJob::output() const {
    const std::lock_guard lock(mutex_);
    return output_;
}

std::vector<UncheckedPart> PlayJob::unchecked() const {
    const std::lock_guard lock(mutex_);
    return unchecked_;
}

std::optional<StagedLaunch> PlayJob::staged() const {
    const std::lock_guard lock(mutex_);
    return staged_;
}

std::string staged_command_line(const StagedLaunch& staged) {
    const auto utf8 = [](std::wstring_view wide) {
        if (wide.empty()) return std::string();
        const int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), size, nullptr, nullptr);
        return out;
    };
    std::string line;
    for (const auto& [name, value] : staged.environment) line += utf8(name) + "=" + utf8(value) + " ";
    return line + "\"" + utf8(staged.exe.wstring()) + "\" " + utf8(staged.arguments);
}

std::string PlayJob::lighting_note() const {
    const std::lock_guard lock(mutex_);
    return lighting_note_;
}

std::string PlayJob::lighting_fallback() const {
    const std::lock_guard lock(mutex_);
    return fallback_text_;
}

namespace {
Status layers_still_loading(const EditorController& controller, JobKind kind) {
    const std::optional<Diagnostic> loading = layers_loading(controller.session().layer_load_in_flight(), kind == JobKind::Play ? "Play" : "Export");
    return loading ? Status({*loading}) : Status{};
}

// The file writer would refuse it too, but only after lighting and build.
Status refuse_map_name(const JobRequest& request) {
    const std::string& name = request.export_options.map_name;
    if (name.empty() || kfclvl::is_valid_map_name(name)) return {};
    return Status({Diagnostic{Severity::Blocking, "PLAY.MAP_NAME",
                              "'" + name + "' cannot be a map name. Use lowercase letters, digits and _, and start with a letter.", name, {}}});
}

Status refuse_runtime(const EditorController& controller, const JobRequest& request) {
    if (request.kind != JobKind::Play || request.stage_only) return {};   // a prepared start doesn't touch the game
    std::error_code ec;
    if (!fs::is_regular_file(dist::game_exe(request.install_root), ec)) return {};   // preflight names it
    const bool scripts = has_attached_scripts(controller.document(), controller.session().graphs().get(), request.export_options.map_name);
    if (const std::optional<RuntimeNeed> need = runtime_need(request.install_root, scripts, request.runtime_parts))
        return Status({Diagnostic{Severity::Blocking, "PLAY.SETUP", need->text, {}, {}}});
    const bool     older_loader = has_older_map_loader(dist::game_exe(request.install_root).parent_path(), request.runtime_parts);
    const fs::path maps = dist::maps_folder(request.install_root, request.maps_root);
    if (std::optional<Diagnostic> problem = dist::map_load_problem(scripts, dist::play_test_name(0), maps, older_loader)) return Status({std::move(*problem)});
    return {};
}

Status refuse_start(EditorController& controller, const JobRequest& request) {
    if (Status name = refuse_map_name(request); !name.ok()) return name;
    if (Status runtime = refuse_runtime(controller, request); !runtime.ok()) return runtime;
    if (Status loading = layers_still_loading(controller, request.kind); !loading.ok()) return loading;
    if (Status scripts = refuse_scripts_by_others(controller.session()); !scripts.ok()) return scripts;
    if (request.allow_unfinished && !request.cdn_publish) return {};
    return controller.refuse_on_validation_errors(request.kind == JobKind::Play ? "Play" : "Export");
}
}  // namespace

std::unique_ptr<PlayJob> start_play_job(EditorController& controller, JobRequest request,
                                        std::shared_ptr<PlayMonitor> monitor, Status& refused) {
    refused = refuse_start(controller, request);
    if (!refused.ok()) return nullptr;
    PlayStartResult start;
    ExportSnapshot  snapshot = play_snapshot(controller, request, start);
    request.start_notes = std::move(start.notes);
    return std::make_unique<PlayJob>(std::move(snapshot), std::move(request), std::move(monitor));
}

std::unique_ptr<PlayJob> start_play_job(EditorController& controller, JobRequest request,
                                        std::shared_ptr<PlayMonitor> monitor, Status& refused, const BakeController& bake) {
    refused = refuse_start(controller, request);
    if (!refused.ok()) return nullptr;
    if (bake.stock_problem() && request.reuse_package.empty() && (bake.parts().lighting || bake.parts().probes)) {
        refused = Status({*bake.stock_problem()});
        return nullptr;
    }
    PlayStartResult start;
    ExportSnapshot  snapshot = play_snapshot(controller, request, start);
    request.start_notes = std::move(start.notes);
    if (request.reuse_package.empty()) bake.fill_snapshot(snapshot);
    return std::make_unique<PlayJob>(std::move(snapshot), std::move(request), std::move(monitor), bake.pipeline(),
                                     bake.parts());
}

std::vector<fs::path> PlayJob::package() const {
    const std::lock_guard lock(mutex_);
    return package_;
}

std::optional<fs::path> PlayJob::game_log() const {
    const std::lock_guard lock(mutex_);
    if (game_log_ || game_pid_ == 0) return game_log_;
    const auto now = std::chrono::steady_clock::now();
    if (now - game_log_looked_ < std::chrono::seconds(2)) return std::nullopt;
    game_log_looked_ = now;
    game_log_ = dist::find_game_log(dist::r14_log_dir(install_root_), game_pid_);
    return game_log_;
}

namespace {

std::atomic<PlayLoopMutant> g_play_loop_mutant{PlayLoopMutant::None};

bool same_pose(const Trs& a, const Trs& b) {
    return a.pos.x == b.pos.x && a.pos.y == b.pos.y && a.pos.z == b.pos.z && a.rot.x == b.rot.x && a.rot.y == b.rot.y &&
           a.rot.z == b.rot.z && a.rot.w == b.rot.w && a.scale.x == b.scale.x && a.scale.y == b.scale.y && a.scale.z == b.scale.z;
}

std::string counted(std::size_t n, std::string_view one, std::string_view many) {
    return std::to_string(n) + " " + std::string(n == 1 ? one : many);
}

std::unordered_set<u32> actor_set(const auto& rows) {
    std::unordered_set<u32> ids;
    for (const auto& row : rows) ids.insert(static_cast<u32>(row.actor));
    return ids;
}

}  // namespace

void set_play_loop_mutant(PlayLoopMutant mutant) { g_play_loop_mutant = mutant; }

void set_export_level_observer(std::function<void(std::string_view, const std::string&, const model::Document&)> observer) {
    g_export_level_observer = std::move(observer);
}

std::string play_request_key(const JobRequest& request) {
    std::string key;
    const auto add = [&key](std::string_view part) {
        key.append(part);
        key.push_back('\x1f');
    };
    const ExportOptions& options = request.export_options;
    add(options.map_name);
    add(options.gametype);
    add(echo::path_utf8(options.output));
    add(options.force_replace_stock ? "replaces stock" : "");
    for (const auto& [from, to] : options.level_renames) {
        add(from);
        add(to);
    }
    add(request.gametype);
    add(request.author);
    add(echo::path_utf8(request.install_root));
    add(echo::path_utf8(request.maps_root));
    add(request.bake_before_play ? "bake" : "");
    add(request.allow_unbaked_movables ? "movables" : "");
    add(request.stage_only ? "stage only" : "");
    for (const std::string& arg : request.launch_args) add(arg);
    add(request.host_copy ? request.host_copy->host_copy : "");
    const PlayStart& start = request.start;
    add(std::format("{} {} {} {} {} {}", static_cast<int>(start.kind), static_cast<u32>(start.spawn), start.at.x, start.at.y,
                    start.at.z, start.yaw));
    // The runtime changes the Quest bytes (the combat port is consulted only under nevr).
    if (request.quest_runtime == persist::QuestRuntime::Nevr && !perf::mutant("key-omits-runtime")) add("quest nevr");
    if (request.kind == JobKind::Export) {   // the project's own targets and Quest settings are in PlayInputs::project_revision
        add(echo::path_utf8(request.quest_data));
        add(request.full_rebake_on_export ? "full rebake" : "");
    }
    return key;
}

FileStamp stamp_of(const fs::path& file) {
    FileStamp       stamp{file};
    std::error_code ec;
    stamp.bytes = fs::file_size(file, ec);
    stamp.written = fs::last_write_time(file, ec);
    return stamp;
}

std::vector<FileStamp> stamp_sounds(const CustomSoundSet& set) {
    std::vector<FileStamp> stamps;
    for (const CustomSound& sound : set.sounds) stamps.push_back(stamp_of(set.wav_path(sound)));
    return stamps;
}

Status apply_project_export_settings(JobRequest& request, const persist::ProjectSettings& project, std::string_view map,
                                     const std::filesystem::path& quest_data) {
    request.targets = project.export_targets.value_or(persist::ExportTargets{});
    request.quest_data = quest_data;
    const std::optional<persist::QuestExportSettings>& quest = project.quest_export;
    // Nothing replaces a stock Quest level without the headset pack (QuestExport::write_pack).
    request.quest_headset_test_pack = request.targets.quest;
    request.quest_replace_level = request.targets.quest && quest ? quest->headset_level : std::nullopt;
    // Both callers ask before an Export replaces a Quest level: the panel's question, the agent's log line.
    request.quest_replace_acknowledged = request.quest_replace_level.has_value();
    if (!perf::mutant("builder-drops-runtime")) request.quest_runtime = quest ? quest->runtime : persist::QuestRuntime::Stock;
    request.host_copy.reset();
    if (project.host_copy_suffix) {
        Result<HostCopyPlan> plan = host_copy_plan(project, map);
        if (!plan.has_value()) return Status(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
        request.export_options.level_renames = plan.value().renames;
        request.host_copy = std::move(plan.value());
    }
    return {};
}

std::string quest_level_name(const JobRequest& request, QuestLevelRole role, const std::string& level) {
    const bool main = role == QuestLevelRole::Main || perf::mutant("copy-takes-replace-level");
    return main && request.quest_headset_test_pack && request.quest_replace_level ? *request.quest_replace_level : level;
}

PlayInputs play_inputs(EditorController& controller, const JobRequest& request) {
    PlayInputs           in;
    const EditorSession& session = controller.session();
    in.generation = session.generation();
    in.edit_revision = controller.edit_revision();
    in.label_revision = controller.label_revision();
    in.graphs_revision = session.graphs() ? session.graphs()->revision() : 0;
    in.file_edits_revision = session.file_edits_revision();
    in.publish_generation = publish_generation();
    in.side_edits = controller.counters().side_edits;
    in.project_revision = session.project_revision();
    in.layer_edits = bake_layer_edits(session.layers());
    in.bake_quality = session.bake_quality();
    in.sounds = stamp_sounds(session.custom_sounds());
    for (EditorController::HistoryStep& step : controller.history_steps()) {
        if (step.done) in.done_steps.push_back(std::move(step.label));
    }
    in.request = play_request_key(request);
    in.corpus = session.corpus();
    std::error_code ec;
    in.corpus_written = fs::last_write_time(in.corpus, ec);
    return in;
}

u64 inputs_mark(PlayInputs now) {
    static PlayInputs seen;
    static u64        mark = 0;
    if (mark == 0 || !(seen == now)) {
        seen = std::move(now);
        ++mark;
    }
    return mark;
}

std::optional<std::vector<fs::path>> play_again_package(const PlayMark* mark, const PlayInputs& now) {
    if (mark == nullptr || mark->package.empty()) return std::nullopt;
    if (g_play_loop_mutant != PlayLoopMutant::AlwaysReuse && !(mark->inputs == now)) return std::nullopt;
    std::error_code ec;
    for (const fs::path& file : mark->package) {
        if (!fs::is_regular_file(file, ec)) return std::nullopt;
    }
    return mark->package;
}

PlayChanges play_changes(const PlayMark* mark, const model::Document& now, const PlayInputs& in, const NameTable& names) {
    PlayChanges out;
    if (mark == nullptr || !mark->document || mark->inputs.generation != in.generation) {
        out.nothing_to_compare = true;
        return out;
    }
    const std::vector<std::string>& then_steps = mark->inputs.done_steps;
    std::size_t                     common = 0;
    while (common < then_steps.size() && common < in.done_steps.size() && then_steps[common] == in.done_steps[common]) ++common;
    out.edits.assign(in.done_steps.begin() + static_cast<std::ptrdiff_t>(common), in.done_steps.end());
    out.undone.assign(then_steps.begin() + static_cast<std::ptrdiff_t>(common), then_steps.end());

    const model::Document&                       before = *mark->document;
    std::unordered_map<u64, const model::Actor*> then_by_node;
    then_by_node.reserve(before.actors.size());
    for (const model::Actor& a : before.actors) then_by_node.emplace(static_cast<u64>(a.nodeid), &a);
    const model::gameplay::Gameplay play_now = model::gameplay::read_gameplay(now);
    const model::gameplay::Gameplay play_then = model::gameplay::read_gameplay(before);
    const std::unordered_set<u32>   goals_now = actor_set(play_now.goals), spawns_now = actor_set(play_now.spawns);
    const std::unordered_set<u32>   goals_then = actor_set(play_then.goals), spawns_then = actor_set(play_then.spawns);

    std::unordered_set<u64> still_here;
    still_here.reserve(now.actors.size());
    for (const model::Actor& a : now.actors) {
        const u64 node = static_cast<u64>(a.nodeid);
        still_here.insert(node);
        const auto              was = then_by_node.find(node);
        std::optional<ObjectChangeKind> kind;
        if (was == then_by_node.end()) {
            kind = ObjectChangeKind::Added;
        } else if (!same_pose(was->second->transform, a.transform)) {
            kind = ObjectChangeKind::Moved;
        } else if (was->second->visible != a.visible || was->second->parent != a.parent ||
                   was->second->components.size() != a.components.size() || was->second->scene_rows.size() != a.scene_rows.size()) {
            kind = ObjectChangeKind::Changed;
        }
        if (!kind) continue;
        const u32 id = static_cast<u32>(a.id);
        out.objects.push_back({a.id, *kind, object_ref_label(now, a, names), goals_now.contains(id), spawns_now.contains(id)});
    }
    for (const model::Actor& a : before.actors) {
        if (still_here.contains(static_cast<u64>(a.nodeid))) continue;
        const u32 id = static_cast<u32>(a.id);
        out.objects.push_back({a.id, ObjectChangeKind::Removed, object_ref_label(before, a, names), goals_then.contains(id),
                               spawns_then.contains(id)});
    }

    const bool scripts_changed = in.graphs_revision != mark->inputs.graphs_revision;
    out.same = out.objects.empty() && out.edits.empty() && out.undone.empty() && !scripts_changed &&
               in.file_edits_revision == mark->inputs.file_edits_revision && in.publish_generation == mark->inputs.publish_generation;

    std::size_t added = 0, moved = 0, changed = 0, removed = 0, goals_added = 0, goals_removed = 0, spawns = 0;
    for (const ObjectChange& change : out.objects) {
        spawns += change.spawn;
        if (change.goal && change.kind == ObjectChangeKind::Added) ++goals_added;
        else if (change.goal && change.kind == ObjectChangeKind::Removed) ++goals_removed;
        else if (change.kind == ObjectChangeKind::Added) ++added;
        else if (change.kind == ObjectChangeKind::Moved) ++moved;
        else if (change.kind == ObjectChangeKind::Changed) ++changed;
        else ++removed;
    }
    std::vector<std::string>& check = out.what_to_check;
    if (goals_added > 0) check.push_back("You added a goal: score one.");
    if (goals_removed > 0) check.push_back("You removed a goal: check the round can still be won.");
    if (spawns > 0) check.push_back("You changed a spawn point: check where each team starts.");
    if (added > 0) check.push_back("You added " + counted(added, "object", "objects") + ": walk up to them in game.");
    if (moved > 0) check.push_back("You moved " + counted(moved, "object", "objects") + ": check they sit where you put them.");
    if (changed > 0) check.push_back("You changed " + counted(changed, "object", "objects") + ": look at them in game.");
    if (removed > 0) check.push_back("You removed " + counted(removed, "object", "objects") + ": check nothing is left floating.");
    if (scripts_changed) check.push_back("You edited a script: trigger it in game.");
    if (out.objects.empty() && !out.edits.empty()) check.push_back("You changed the rules or level settings: play a round.");
    if (!out.undone.empty()) check.push_back("You undid " + counted(out.undone.size(), "edit", "edits") + " since the last Play: check they are gone.");
    return out;
}

ExportSnapshot play_snapshot(EditorController& controller, const JobRequest& request, PlayStartResult& start) {
    start = {};
    if (!request.reuse_package.empty()) return {};
    if (request.kind != JobKind::Play || request.start.kind == PlayStart::Default) return snapshot_for_export(controller.session());
    if (g_play_loop_mutant == PlayLoopMutant::StartWritesDoc) {
        const model::Document& live = controller.document();
        model::Document        moved = live;
        start = apply_play_start(moved, request.start);
        std::vector<ActorId>   ids;
        std::vector<Transform> poses;
        for (std::size_t i = 0; i < moved.actors.size(); ++i) {
            if (same_pose(moved.actors[i].transform, live.actors[i].transform)) continue;
            ids.push_back(moved.actors[i].id);
            poses.push_back(moved.actors[i].transform);
        }
        (void)controller.move_actors(ids, poses);
        return snapshot_for_export(controller.session());
    }
    ExportSnapshot snapshot = snapshot_for_export(controller.session());
    start = apply_play_start(snapshot.document, request.start);
    return snapshot;
}

}  // namespace echo::ui
