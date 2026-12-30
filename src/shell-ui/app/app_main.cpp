#include <echo/foundation/app_data_migration.hpp>
#include <ui/app_exit.hpp>
#include <ui/app_jobs.hpp>
#include <ui/user_templates.hpp>
#include <ui/screen_edits.hpp>
#include <ui/map_cost.hpp>
#include <ui/map_cost_window.hpp>
#include <ui/view_fov.hpp>
#include <ui/object_ref.hpp>
#include <ui/vis_preview.hpp>
#include <ui/names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/crash_handler.hpp>
#include <echo/foundation/file_open_log.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <thread>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <share.h>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <windows.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>

#include <echo/foundation/primitives.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/gpu_debug_mode.hpp>
#include <echo/foundation/gpu_error_log.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/foundation/error_text.hpp>
#include <echo/foundation/id_name.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <echo/renderer/bake.hpp>
#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/persistence/project.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/renderer/canvas_bind.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/recovery.hpp>
#include <echo/renderer/render_target_view.hpp>
#include <echo/renderer/scene.hpp>
#include <echo/renderer/shaderset_link.hpp>
#include <ui/generated_content.hpp>
#include <ui/publish_cdn.hpp>
#include <ui/audio_parts.hpp>
#include <ui/particle_parts.hpp>
#include <ui/settings_paths.hpp>
#include <ui/script_points_overlay.hpp>
#include <ui/open_runner.hpp>
#include <ui/map_templates.hpp>
#include <ui/proof_census.hpp>
#include <ui/quest_badges.hpp>
#include <ui/runtime_manager.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/stock_level_cache.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/capture_cli.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/event_xref.hpp>
#include <ui/script_export.hpp>
#include <ui/preflight.hpp>
#include <ui/finding_text.hpp>
#include <ui/status_tone.hpp>
#include <ui/mesh_source.hpp>
#include <ui/state_lighting.hpp>
#include <ui/transform_gesture.hpp>

#include "ui_kit.hpp"
#include "undo_selection.hpp"
#include "producer_context.hpp"
#include "../material_sidecar.hpp"
#include "stage_timer.hpp"
#include "frame_hooks.hpp"
#include "selftest_registry.hpp"
#include "agent_server.hpp"
#include "gizmo_overlay.hpp"
#include "debug_view.hpp"
#include "editors/canvas_editor.hpp"
#include <echo/assembler/canvas_stage.hpp>
#include <fstream>
#include <iterator>
#include "graph_panel.hpp"
#include "maps_window.hpp"
#include "bake_ui.hpp"
#include "commands.hpp"
#include <ui/shell_layout.hpp>
#include "dock_layout.hpp"
#include "edit_gate.hpp"
#include "gpu_rebuild.hpp"
#include "getting_started.hpp"
#include "guide_panel.hpp"
#include "hierarchy_state.hpp"
#include "import_window.hpp"
#include "component_suggestions.hpp"
#include "object_templates.hpp"
#include "opening_card.hpp"
#include "opening_view.hpp"
#include "own_clipboard.hpp"
#include "play_panel.hpp"
#include "publish_meta.hpp"
#include "shell.hpp"
#include "source_watch_ui.hpp"
#include <echo/persistence/backdrop_edits.hpp>
#include <echo/quest/combat_port.hpp>
#include "json_config_card.hpp"
#include "library_panel.hpp"
#include "light_overlay.hpp"
#include "material_editor_view.hpp"
#include "page_work.hpp"
#include "theme.hpp"
#include "ui_test_hooks.hpp"
#include "user_hidden.hpp"
#include "user_intent.hpp"
#include "viewport_tools.hpp"
#include "volumetric_light_ui.hpp"
#include "kit_imgui.hpp"
#include "imgui_guard.hpp"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace echo::shell {
int run_portable_selftest(const std::filesystem::path& root, const std::filesystem::path& corpus, std::ostream& out);
int run_screens_selftest(Shell&, const std::string& level, const std::string& mutant, const std::filesystem::path& shots,
                         const std::function<bool()>& frame,
                         const std::function<const render::CapturedFrame*(const std::filesystem::path&)>& shot);

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT        kFrames = 2;
constexpr UINT        kSrvFont = 0;
constexpr UINT        kSrvViewport = 1;
constexpr UINT        kSrvThumbnails = 2;
constexpr UINT        kSrvPreviewPages = 3;
constexpr UINT        kPreviewPageColumns = 16;   // a 2048 px BC1 page: 2 MB
constexpr UINT        kPreviewPageTiles = kPreviewPageColumns * kPreviewPageColumns;
constexpr UINT        kPreviewPagesMax = 32;
constexpr UINT        kCanvasTexturesPerFrame = 8;
constexpr UINT        kSrvCanvasTextures = kSrvPreviewPages + kPreviewPagesMax;   // one block per frame in flight
constexpr UINT        kThumbColumns = 14;   // kLibraryThumbnailTiles first, kMaterialThumbnailTiles last
constexpr UINT        kThumbEdge = 128;
static_assert(kThumbColumns * kThumbColumns >= kLibraryThumbnailTiles + kSurfacePictureTiles + kHomeThumbnailTiles + kMaterialThumbnailTiles);
constexpr UINT        kRtvViewport = kFrames;
constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr int         kExitDeviceLost = 3;
constexpr ULONGLONG   kFenceStallMs = 3000;   // no fence progress for this long: the GPU is hung

struct FrameContext {
    ComPtr<ID3D12CommandAllocator> allocator;
    UINT64                         fence_value{};
};

struct Gpu {
    ID3D12Device*                     device{};   // owned by the renderer
    ID3D12CommandQueue*               queue{};    // owned by the renderer
    ComPtr<IDXGISwapChain3>           swapchain;
    HANDLE                            swapchain_waitable{};
    bool                              tearing{};
    ComPtr<ID3D12DescriptorHeap>      rtv_heap;
    ComPtr<ID3D12DescriptorHeap>      srv_heap;
    UINT                              rtv_stride{};
    UINT                              srv_stride{};
    ComPtr<ID3D12Resource>            back_buffers[kFrames];
    FrameContext                      frames[kFrames];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence>               fence;
    HANDLE                            fence_event{};
    UINT64                            fence_last{};
    ComPtr<ID3D12Resource>            viewport_texture;
    u32                               viewport_width{};
    u32                               viewport_height{};
};

struct App {
    HWND                  hwnd{};
    bool                  starting{};          // the window is up and the renderer is not: paint the splash
    bool                  closed_while_starting{};
    bool                  exit_after_typing{};   // closed while a value was being typed
    Gpu                   gpu;
    Shell                 shell;
    // The open level's decoders. The renderer keeps pointers into them to draw assets an edit brings
    // in from other levels, so they live exactly as long as the level stays open.
    std::unique_ptr<ui::ViewportAssets> assets;
    std::vector<model::BackdropMaterial> built_backdrop_materials;   // what the viewport's backdrop was built with
    std::string                          built_backdrop_source;      // the grafted donor it was built with (XLEVEL X4)
    // What the scene was last built from. A new map opens its donor (a Reset, so a rebuild) and then reshapes it
    // outside the deltas the viewport follows; the first frame after a Reset rebuilds when this no longer matches.
    struct SceneSource {
        std::size_t actors{};
        std::size_t resources{};
        bool        world_removed{};
        std::string level;
        std::string parent;
        bool operator==(const SceneSource&) const = default;
    };
    SceneSource                          built_from;
    bool                                 check_after_reset{};
    bool                                 first_picture{};   // the open map has not been drawn yet
    bool                                 views_held{};      // make_new_map runs
    bool                                 views_outdated{};  // the document changed meanwhile
    bool                                 value_dragged{};   // a material's value is being dragged: the windows' lists wait
    ComPtr<ID3D12Resource>              thumb_atlas;
    ComPtr<ID3D12Resource>              thumb_upload;
    ComPtr<ID3D12CommandAllocator>      thumb_allocator;
    ComPtr<ID3D12GraphicsCommandList>   thumb_list;
    UINT64                              thumb_fence{};
    // The Content previews: pages filled through two staging halves used in turn, so a frame's upload
    // never waits on the one the frame before submitted.
    struct PreviewStaging {
        ComPtr<ID3D12CommandAllocator>    allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        UINT64                            fence{};
    };
    std::vector<ComPtr<ID3D12Resource>> preview_pages;
    ComPtr<ID3D12Resource>              preview_upload;
    u8*                                 preview_mapped{};
    std::array<PreviewStaging, 2>       preview_staging;
    u32                                 preview_turn{};
    // --selftest-content: input given to ImGui after the platform backend's, so a hidden window whose
    // cursor is elsewhere still sees the mouse where the test put it.
    std::optional<ImVec2>               test_mouse;
    f32                                 test_wheel{};
    // --selftest-lights: key and left-button events, given to ImGui in order on the next frame. ImGuiKey_MouseLeft
    // stands for the button.
    std::vector<std::pair<ImGuiKey, bool>> test_events;
    std::filesystem::path exe_dir;
    std::string           imgui_ini;
    u64                   scene_revision{};
    render::FlyCamera     rendered_camera;
    bool                  viewport_dirty{true};
    std::size_t           viewport_renders{};   // scene frames drawn into the viewport, for the frame-time bench
    // The viewport's k_time0_x: real seconds accumulated while the window is in front, so flipbooks and
    // scrolling layers animate as in game and an editor in the background neither advances nor redraws.
    // Only the interactive loop and --selftest-viewport-clock arm it; other benches and selftests draw at
    // kCaptureShaderTime.
    bool                                  animate_viewport{};
    double                                shader_seconds{};
    std::chrono::steady_clock::time_point shader_clock_at{};
    // Set only by --selftest-viewport-clock: the hidden desktop never makes the editor the foreground
    // window, so the selftest states focus here and the clock reads it in place of GetForegroundWindow.
    std::optional<bool>                   selftest_foreground;
    std::filesystem::path capture_path;     // a selftest screenshot of the next frame
    Status                capture_status;
    render::CapturedFrame capture_pixels;   // the last screenshot, kept for a selftest to compare
    bool                  fixed_frame_clock{};   // ImGui's timers step 1/60 s a frame, whatever the wall clock did
    UINT                  pending_width{};
    UINT                  pending_height{};
    float                 pending_dpi_scale{};
    std::wstring          window_title;
    HRESULT               device_lost{S_OK};   // first failure that means the device is gone
    HRESULT               last_present{S_OK};
    bool                  imgui_dx12_live{};   // the ImGui DX12 backend is initialised on the current device
    // W6-RENDER: every picture uploaded into the thumbnail atlas and the Content preview pages, kept CPU-side so a
    // rebuilt device gets them back without the panels knowing (their tiles stay valid across rebuild_gpu).
    std::vector<std::vector<u8>> thumb_shadow;
    std::vector<u8>              preview_shadow;    // kPreviewBytes per slot
    std::vector<bool>            preview_written;
    bool                         restoring_pictures{};
};

App g_app;
gpusafe::GpuDebugLog g_gpu_debug;   // open only under --gpu-debug

std::wstring widen(std::string_view text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
                                      nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void log_status(Shell& s, const Status& status, std::string_view doing) {
    static std::set<std::string> told;   // DegradeFeature: once per feature; SkipItem: once per code and item
    for (const Diagnostic& d : status.diagnostics()) {
        const ui::Tone  tone = ui::tone_of(d);
        const LogLevel level = tone == ui::Tone::Error ? LogLevel::Error : tone == ui::Tone::Warning ? LogLevel::Warning
                                                                                                   : LogLevel::Info;
        const render::RecoveryRow* row = d.severity == Severity::Info ? nullptr : render::recovery_of(d.code);
        if (row != nullptr && (row->how == render::Recovery::DegradeFeature || row->how == render::Recovery::SkipItem)) {
            const std::string key = row->how == render::Recovery::DegradeFeature ? "feature\t" + std::string(row->feature)
                                                                                 : d.code + "\t" + d.subject;
            if (told.insert(key).second) log(s, LogLevel::Warning, render::recovery_text(*row, persistence::shown_actor_name(d.subject)));
            log(s, LogLevel::Info, "Detail, " + std::string(doing) + ": " + d.message);
            continue;
        }
        log(s, level, std::string(doing) + ": " + d.message);
    }
}


// Same keys as the legacy host, kept per user. An echo_editor.ini beside the exe is never read: it may
// belong to another user of a shared install, or to a developer's build folder.
std::filesystem::path settings_file() { return user_settings_file("echo_editor.ini"); }

std::filesystem::path first_existing(std::initializer_list<std::filesystem::path> candidates) {
    std::error_code ec;
    for (const std::filesystem::path& candidate : candidates) {
        if (std::filesystem::exists(candidate, ec)) return std::filesystem::weakly_canonical(candidate, ec);
    }
    return {};
}

#ifdef ECHO_DEV_PATHS
// The folder beside the checkout holding NameRecovery/; the ECHO_DATA_ROOT variable overrides the build's default.
std::filesystem::path data_root() {
    std::filesystem::path root = ECHO_DATA_ROOT;
    wchar_t*              env = nullptr;
    std::size_t           size = 0;
    if (_wdupenv_s(&env, &size, L"ECHO_DATA_ROOT") == 0 && env != nullptr) {
        if (*env != L'\0') root = env;
        std::free(env);
    }
    return root;
}
#endif

void fill_default_name_files(Settings& settings);

bool g_settings_unreadable = false;   // the file exists but did not open: never write over it

void read_settings(Settings& settings) {
    const std::filesystem::path file = settings_file();
    std::error_code             ec;
    std::ifstream               in(file);
    // A scanner may hold the file for a moment.
    for (int tries = 0; tries < 20 && !in && std::filesystem::exists(file, ec); ++tries) {
        Sleep(10);
        in.clear();
        in.open(file);
    }
    g_settings_unreadable = !in && std::filesystem::exists(file, ec);
    std::string line;
    while (in && std::getline(in, line)) {
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string text = line.substr(eq + 1);
        const std::filesystem::path value = widen(text);
        const std::filesystem::path& exe = g_app.exe_dir;
        if (key == "corpus" && settings.corpus.empty()) settings.corpus = value;
        if (key == "extract") settings.extract_root = value;
        if (key == "quest") settings.quest_packages = value;
        if (key == "names" && settings.names.empty()) settings.names = ui::restored_setting_path(text, exe, "symbol_pool.txt");
        if (key == "roster" && settings.roster.empty()) settings.roster = ui::restored_setting_path(text, exe, "level_roster.tsv");
        if (key == "levels" && settings.level_names.empty()) settings.level_names = ui::restored_setting_path(text, exe, "level_names.json");
        if (key == "recovered" && settings.recovered_names.empty()) {
            settings.recovered_names = ui::restored_setting_path(text, exe, "recovered_names.json");
        }
        if (key == "recent" && !value.empty()) settings.recent.push_back(value);
        if (key == "maps_home") ui::set_maps_home(value);
        read_view_setting(settings, key, std::string_view(line).substr(eq + 1));
    }
    fill_default_name_files(settings);
}

// The name tables and roster ship beside the executable; a dev build (ECHO_DEV_PATHS) also reads ..\recon
// and ..\registry from a build folder inside a checkout, and the data folder beside it.
void fill_default_name_files(Settings& settings) {
    const std::filesystem::path& exe = g_app.exe_dir;
#ifdef ECHO_DEV_PATHS
    const std::filesystem::path recon = exe / ".." / "recon" / "name_recovery";
    if (settings.names.empty()) settings.names = first_existing({exe / "symbol_pool.txt", recon / "symbol_pool.txt"});
    if (settings.level_names.empty()) settings.level_names = first_existing({exe / "level_names.json", recon / "level_names.json"});
    if (settings.recovered_names.empty()) {
        settings.recovered_names = first_existing(
            {exe / "recovered_names.json", recon / "recovered_names.json", data_root() / "NameRecovery" / "names.json"});
    }
    if (settings.roster.empty()) settings.roster = first_existing({exe / "level_roster.tsv", exe / ".." / "registry" / "level_roster.tsv"});
#else
    if (settings.names.empty()) settings.names = first_existing({exe / "symbol_pool.txt"});
    if (settings.level_names.empty()) settings.level_names = first_existing({exe / "level_names.json"});
    if (settings.recovered_names.empty()) settings.recovered_names = first_existing({exe / "recovered_names.json"});
    if (settings.roster.empty()) settings.roster = first_existing({exe / "level_roster.tsv"});
#endif
}

void write_settings(const Settings& settings) {
    const std::filesystem::path file = settings_file();
    if (file.empty() || g_settings_unreadable) return;
    // Put in place once it is whole: a full drive leaves the old settings.
    const std::filesystem::path writing = std::filesystem::path(file) += ".writing";
    std::ofstream               out(writing, std::ios::trunc);
    out << "corpus=" << narrow(settings.corpus.wstring()) << "\n";
    out << "extract=" << echo::path_utf8(settings.extract_root) << "\n";
    out << "quest=" << echo::path_utf8(settings.quest_packages) << "\n";
    out << "names=" << ui::stored_setting_path(settings.names, g_app.exe_dir) << "\n";
    out << "roster=" << ui::stored_setting_path(settings.roster, g_app.exe_dir) << "\n";
    out << "levels=" << ui::stored_setting_path(settings.level_names, g_app.exe_dir) << "\n";
    out << "recovered=" << ui::stored_setting_path(settings.recovered_names, g_app.exe_dir) << "\n";
    if (!ui::maps_home().empty()) out << "maps_home=" << echo::path_utf8(ui::maps_home()) << "\n";
    for (std::size_t i = 0; i < settings.recent.size() && i < 8; ++i) {
        out << "recent=" << narrow(settings.recent[i].wstring()) << "\n";
    }
    write_view_settings(settings, out);
    out.close();
    if (!out) return;
    // A scanner may hold the old file for a moment.
    for (int tries = 0; tries < 20 && !MoveFileExW(writing.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING); ++tries) Sleep(10);
}

// Kits, map templates and the sound list are made from the user's own game files (ui/generated_content,
// ui/audio_parts), in the background.
void request_kits_and_templates(const Shell& s) {
    ui::request_generated_content({s.settings.corpus, s.settings.roster, s.settings.names, s.settings.level_names, {}, {}});
    ui::request_sound_events({s.settings.corpus, s.settings.roster, g_app.exe_dir / "echo_symbols.tsv", {}});
    ui::request_effect_catalog(s.settings.corpus);
}

// request_generated_content ignores a repeat of the inputs it last ran, so a rebuild alternates between the default
// app folder and the same folder named explicitly; the cache key is what decides whether anything is made again.
void rebuild_templates(const Shell& s) {
    static bool explicit_app_dir = false;
    explicit_app_dir = !explicit_app_dir;
    ui::GeneratedContentInputs in{s.settings.corpus, s.settings.roster, s.settings.names, s.settings.level_names, {}, {}};
    if (explicit_app_dir) in.app_dir = g_app.exe_dir;
    ui::request_generated_content(in);
}

std::optional<ActorId> lit_prop(Shell& s) {
    const bakes::LightingFingerprints f = bakes::fingerprints_of(s.session().document());
    std::optional<ActorId> found;
    for (const bakes::InstanceFingerprint& instance : f.instances) {
        s.controller.select(std::span<const ActorId>(&instance.actor, 1), ui::SelectMode::Replace);
        const std::optional<Aabb> box = ui::selection_bounds(s.renderer->live_scene(), s.controller.selection());
        if (!box) continue;
        const f32 extent = std::max({box->hi.x - box->lo.x, box->hi.y - box->lo.y, box->hi.z - box->lo.z});
        if (extent >= 1.f && extent <= 12.f) {
            found = instance.actor;
            break;
        }
    }
    s.controller.clear_selection();
    return found;
}

bool nudge(Shell& s, ActorId id, float dx) {
    s.controller.begin_transform_preview(std::span<const ActorId>(&id, 1));
    auto moved = s.session().commands().editor().actor(id)->transform;
    moved.pos.x += dx;
    s.controller.preview_transform(id, moved);
    return s.controller.commit_transform().ok();
}

bool nudge_lit_prop(Shell& s, float dx) {
    const std::optional<ActorId> prop = lit_prop(s);
    return prop.has_value() && nudge(s, *prop, dx);
}

}  // namespace

void use_corpus(Shell& s, const std::filesystem::path& corpus) {
    s.settings.corpus = corpus;
    s.session().set_corpus(corpus);
    ui::set_script_points_corpus(corpus);
    ui::set_stock_lift_corpus(corpus);
    ui::set_proof_corpus(corpus);
    s.levels = ui::enumerate_stock_levels(corpus, s.session().names());
    request_kits_and_templates(s);
    write_settings(s.settings);
    log(s, LogLevel::Info, "Game data: " + narrow(corpus.wstring()) + " (" + std::to_string(s.levels.size()) + " levels)");
}

void forget_corpus(Shell& s) {
    s.settings.corpus.clear();
    write_settings(s.settings);
}

const char* view_mode_name(ViewMode mode) {
    switch (mode) {
        case ViewMode::InGame:     return "In-game";
        case ViewMode::Editor:     return "Editor";
        case ViewMode::Everything: return "Everything";
    }
    return "Editor";
}

u32 viewport_layers(const Shell& s) {
    u32 editor = s.settings.view_layers & ~render::kViewHiddenInGame;
    if (new_layout()) {
        editor = (editor & ~kZoneLayers) | s.settings.zone_layers;
        if (!grid_shown()) editor |= render::kViewNoGrid;
    }
    switch (s.settings.view_mode) {
        case ViewMode::InGame:     return 0;
        case ViewMode::Editor:     return editor;
        case ViewMode::Everything: return editor | render::kViewHiddenInGame;
    }
    return editor;
}

void set_view_mode(Shell& s, ViewMode mode) {
    s.settings.view_mode = mode;
    write_settings(s.settings);
    redraw_viewport(s);
}

void cycle_view_mode(Shell& s) {
    set_view_mode(s, static_cast<ViewMode>((static_cast<u8>(s.settings.view_mode) + 1) % 3));
}

void set_view_layer(Shell& s, u32 layer, bool on) {
    s.settings.view_layers = on ? s.settings.view_layers | layer : s.settings.view_layers & ~layer;
    write_settings(s.settings);
    redraw_viewport(s);
}

void set_backdrop_shown(Shell& s, bool on) {
    s.settings.show_backdrop = on;
    write_settings(s.settings);
    redraw_viewport(s);
}

void set_light_shafts_shown(Shell& s, bool on) {
    s.settings.show_light_shafts = on;
    write_settings(s.settings);
    redraw_viewport(s);
}

void set_layers_dimmed(Shell& s, bool on) {
    s.settings.dim_layers = on;
    write_settings(s.settings);
    redraw_viewport(s);
}

void set_backdrop_piece_hidden(Shell& s, model::BackdropPiece piece, bool hide) {
    const Status set = s.controller.set_backdrop_pieces_hidden(std::span(&piece, 1), hide);
    for (const Diagnostic& d : set.diagnostics()) log(s, LogLevel::Warning, d.message);
    redraw_viewport(s);
}

void delete_selected_backdrop(Shell& s, std::optional<model::BackdropPiece> fallback) {
    std::vector<model::BackdropPiece> pieces;
    if (s.controller.selection().backdrop().empty() && fallback) pieces.push_back(*fallback);
    const Status deleted = s.controller.delete_backdrop_pieces(std::move(pieces));
    for (const Diagnostic& d : deleted.diagnostics()) log(s, LogLevel::Warning, d.message);
    redraw_viewport(s);
}

void show_every_backdrop_piece(Shell& s) {
    if (s.controller.document().hidden_backdrop.empty()) return;
    log_status(s, s.controller.show_all_backdrop_pieces(), "Backdrop");
    redraw_viewport(s);
}

namespace {
bool                   g_layout_notice_open = false;
std::optional<UiFrame> g_frame_setting_at_start;   // a later explicit switch changes the setting; that write marks it
std::string            g_frame_mutant;

bool frame_choice_marked(const Settings& settings) {
    return settings.ui_frame_chosen || (g_frame_setting_at_start && settings.ui_frame != *g_frame_setting_at_start);
}
}  // namespace

static bool read_ui_setting(Settings& settings, std::string_view key, std::string_view value) {
    if (key == "ui_frame") {
        if (value == "new" || value == "classic") settings.ui_frame = value == "new" ? UiFrame::New : UiFrame::Classic;
        return true;
    }
    if (key == "ui_frame_chosen") {
        settings.ui_frame_chosen = value == "1";
        return true;
    }
    if (key == "settings_version") {
        u32 version = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), version);
        if (error == std::errc{} && end == value.data() + value.size()) settings.settings_version = version;
        return true;
    }
    if (key == "ui_mode") {
        for (int i = 0; i < kUiModeCount; ++i) {
            if (value == ui_mode_name(static_cast<UiMode>(i))) settings.ui_mode = static_cast<UiMode>(i);
        }
        return true;
    }
    if (key == "show_advanced_everywhere") {
        settings.show_advanced_everywhere = value == "1";
        return true;
    }
    if (key == "ask_before_delete") {
        settings.ask_before_delete = value == "1";
        return true;
    }
    if (key.starts_with("mode_open.")) {
        for (int i = 0; i < kUiModeCount; ++i) {
            if (key.substr(10) == ui_mode_name(static_cast<UiMode>(i))) settings.mode_open[i] = value;
        }
        return true;
    }
    if (key == "drawer_open") {
        for (std::size_t i = 0; i < settings.drawer_open.size() && i < value.size(); ++i) settings.drawer_open[i] = value[i] == '1';
        return true;
    }
    return false;
}

bool read_view_setting(Settings& settings, std::string_view key, std::string_view value) {
    if (read_ui_setting(settings, key, value)) return true;
    if (key == "layout") {
        settings.layout       = value == "simple" ? PanelLayout::Simple : PanelLayout::Full;
        settings.layout_saved = true;
        return true;
    }
    if (key == "view_mode") {
        for (ViewMode mode : {ViewMode::InGame, ViewMode::Editor, ViewMode::Everything}) {
            if (value == view_mode_name(mode)) settings.view_mode = mode;
        }
        return true;
    }
    if (key == "view_layers") {
        u32 layers = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), layers, 16);
        if (error == std::errc{} && end == value.data() + value.size()) settings.view_layers = layers & ~render::kViewHiddenInGame;
        return true;
    }
    if (key == "backdrop") {
        settings.show_backdrop = value != "0";
        return true;
    }
    if (key == "dim_layers") {
        settings.dim_layers = value == "1";
        return true;
    }
    // 0.3.0's previews wrote materials_even_light=1 for everybody; that key is ignored.
    if (key == "materials_plain_light") {
        set_materials_even_light(value == "1");
        return true;
    }
    if (key == "autosave") {
        settings.autosave = value != "0";
        return true;
    }
    if (key == "autosave_seconds") {
        u32 seconds = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seconds);
        if (error == std::errc{} && end == value.data() + value.size()) {
            settings.autosave_seconds = std::clamp(seconds, kMinAutosaveSeconds, kMaxAutosaveSeconds);
        }
        return true;
    }
    if (key == "light_shafts") {
        settings.show_light_shafts = value != "0";
        return true;
    }
    if (key == "quest_dots") {
        ui::set_quest_dots_shown(value == "1");
        return true;
    }
    if (key == "map_cost") {
        ui::set_map_cost_window_open(value == "1");
        return true;
    }
    if (key == "stale_lighting") {
        set_stale_hatch_shown(value != "0");
        return true;
    }
    if (key == "view_fov") {
        f32 deg = 0.f;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), deg);
        if (error == std::errc{} && end == value.data() + value.size()) ui::set_viewport_fov_deg(deg);
        return true;
    }
    return read_gizmo_setting(settings, key, value);
}

void write_view_settings(const Settings& settings, std::ostream& out) {
    char layers[16];
    std::snprintf(layers, sizeof layers, "%x", settings.view_layers);
    out << "view_mode=" << view_mode_name(settings.view_mode) << "\n";
    out << "view_layers=" << layers << "\n";
    out << "backdrop=" << (settings.show_backdrop ? 1 : 0) << "\n";
    out << "dim_layers=" << (settings.dim_layers ? 1 : 0) << "\n";
    out << "materials_plain_light=" << (materials_even_light() ? 1 : 0) << "\n";
    out << "autosave=" << (settings.autosave ? 1 : 0) << "\n";
    out << "autosave_seconds=" << settings.autosave_seconds << "\n";
    out << "light_shafts=" << (settings.show_light_shafts ? 1 : 0) << "\n";
    out << "stale_lighting=" << (stale_hatch_shown() ? 1 : 0) << "\n";
    out << "quest_dots=" << (ui::quest_dots_shown() ? 1 : 0) << "\n";
    out << "map_cost=" << (ui::map_cost_window_open() ? 1 : 0) << "\n";
    out << "view_fov=" << ui::viewport_fov_deg() << "\n";
    out << "layout=" << (settings.layout == PanelLayout::Simple ? "simple" : "full") << "\n";
    out << "ui_frame=" << (settings.ui_frame == UiFrame::New ? "new" : "classic") << "\n";
    if (frame_choice_marked(settings)) out << "ui_frame_chosen=1\n";
    out << "settings_version=" << settings.settings_version << "\n";
    out << "ui_mode=" << ui_mode_name(settings.ui_mode) << "\n";
    out << "show_advanced_everywhere=" << (settings.show_advanced_everywhere ? 1 : 0) << "\n";
    out << "ask_before_delete=" << (settings.ask_before_delete ? 1 : 0) << "\n";
    for (int i = 0; i < kUiModeCount; ++i) {
        if (!settings.mode_open[i].empty()) out << "mode_open." << ui_mode_name(static_cast<UiMode>(i)) << "=" << settings.mode_open[i] << "\n";
    }
    out << "drawer_open=";
    for (bool open : settings.drawer_open) out << (open ? '1' : '0');
    out << "\n";
    write_gizmo_settings(settings, out);
}

void save_settings(const Shell& s) { write_settings(s.settings); }

// What a 0.2.1 user could turn on and has no switch for in the new layout.
static void drop_switches_without_a_place(Settings& settings) {
    const Settings normal;
    constexpr u32  kSwitched = render::kViewBounds | render::kViewMarkerCubes;
    settings.view_layers = (normal.view_layers & ~kSwitched) | (settings.view_layers & kSwitched);
}

bool migrate_frame_setting(Settings& settings, bool settings_existed) {
    const bool old_file = settings.settings_version < kSettingsVersion || g_frame_mutant == "migrate-always";
    const bool chosen = settings.ui_frame_chosen && g_frame_mutant != "migrate-over-choice";
    const bool moved = settings_existed && old_file && !chosen;
    if (moved) settings.ui_frame = UiFrame::New;
    if (settings_existed && old_file) drop_switches_without_a_place(settings);
    settings.settings_version = kSettingsVersion;
    return moved;
}

UiFrame start_frame(const Settings& settings, std::string_view ui_flag) {
    if (!ui_flag.empty()) return ui_flag == "new" ? UiFrame::New : UiFrame::Classic;
    return settings.ui_frame;
}

bool layout_notice_open() { return g_layout_notice_open; }

void open_layout_notice() { g_layout_notice_open = true; }

void switch_to_classic_layout(Shell& s) {
    g_layout_notice_open = false;
    s.settings.ui_frame       = UiFrame::Classic;
    s.settings.ui_frame_chosen = true;
    write_settings(s.settings);
    log(s, LogLevel::Info, "The classic layout returns the next time EchoConstruct opens.");
}

namespace {

bool g_frame_slot_taken = false;   // the end-of-turn wait already took this frame's latency slot

// Until SR-MAP-ROSTER is installed, persist refuses any project that declares a parent.
void install_roster(Shell& s) {
    if (s.settings.roster.empty()) return;
    dist::use_registry_dir(s.settings.roster.parent_path());
    const Result<std::vector<persist::RosterEntry>> roster = persist::read_level_roster(s.settings.roster);
    log_status(s, Status(std::vector<Diagnostic>(roster.diagnostics().begin(), roster.diagnostics().end())),
               "Level roster");
    if (roster.has_value() && !roster.value().empty()) persist::install_level_roster(roster.value());
}

// data/scene/decorative_shape_owners.tsv beside the program, or in a checkout the working folder's.
// A missing file installs nothing, so every shape owner's duplicate stays Blocking.
void install_decorative_shape_owners(Shell& s) {
    const std::filesystem::path list = std::filesystem::path("data") / "scene" / "decorative_shape_owners.tsv";
    std::ifstream in(first_existing({g_app.exe_dir / list, std::filesystem::current_path() / list}), std::ios::binary);
    if (!in) return;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    log_status(s, codecs::install_decorative_shape_owners(text), "Decorative shape owners");
}

D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle(UINT slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_app.gpu.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * g_app.gpu.rtv_stride;
    return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu(UINT slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_app.gpu.srv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(slot) * g_app.gpu.srv_stride;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu(UINT slot) {
    D3D12_GPU_DESCRIPTOR_HANDLE h = g_app.gpu.srv_heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(slot) * g_app.gpu.srv_stride;
    return h;
}

bool create_thumbnail_atlas() {
    Gpu& gpu = g_app.gpu;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC   tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = kThumbEdge * kThumbColumns;
    tex.Height = kThumbEdge * kThumbColumns;
    tex.DepthOrArraySize = 1;
    tex.MipLevels = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES upload_heap{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC   buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = UINT64{kThumbEdge} * kThumbEdge * 4 * 8;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                   nullptr, IID_PPV_ARGS(&g_app.thumb_atlas)))
        || FAILED(gpu.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                      nullptr, IID_PPV_ARGS(&g_app.thumb_upload)))
        || FAILED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_app.thumb_allocator)))
        || FAILED(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_app.thumb_allocator.Get(), nullptr,
                                                IID_PPV_ARGS(&g_app.thumb_list)))) {
        g_app.thumb_atlas.Reset();
        return false;
    }
    g_app.thumb_list->Close();
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    gpu.device->CreateShaderResourceView(g_app.thumb_atlas.Get(), &srv, srv_cpu(kSrvThumbnails));
    return true;
}

// A hung GPU may never signal, so no wait is unbounded: a fence that stops moving for kFenceStallMs, or a
// removed device, is recorded in device_lost (the frame loop then closes the editor) and returns false.
bool wait_fence(UINT64 value) {
    Gpu& gpu = g_app.gpu;
    if (!gpu.fence) return false;   // between a failed rebuild and the next attempt
    UINT64 seen = gpu.fence->GetCompletedValue();
    if (seen < value) gpu.fence->SetEventOnCompletion(value, gpu.fence_event);
    ULONGLONG moved = GetTickCount64();
    while (seen < value) {
        if (WaitForSingleObject(gpu.fence_event, 100) == WAIT_FAILED) break;
        const UINT64 completed = gpu.fence->GetCompletedValue();
        if (completed != seen) {
            seen = completed;
            moved = GetTickCount64();
        } else if (GetTickCount64() - moved >= kFenceStallMs) {
            break;
        }
    }
    if (seen >= value && seen != UINT64_MAX) return true;
    if (g_app.device_lost == S_OK) {
        const HRESULT reason = gpu.device->GetDeviceRemovedReason();
        g_app.device_lost = reason != S_OK ? reason : DXGI_ERROR_DEVICE_HUNG;
    }
    return false;
}

bool wait_gpu_idle() {
    Gpu& gpu = g_app.gpu;
    if (!gpu.queue || !gpu.fence) return false;
    const UINT64 value = ++gpu.fence_last;
    gpu.queue->Signal(gpu.fence.Get(), value);
    return wait_fence(value);
}

void create_back_buffer_views() {
    Gpu& gpu = g_app.gpu;
    for (UINT i = 0; i < kFrames; ++i) {
        gpu.swapchain->GetBuffer(i, IID_PPV_ARGS(&gpu.back_buffers[i]));
        gpu.device->CreateRenderTargetView(gpu.back_buffers[i].Get(), nullptr, rtv_handle(i));
    }
}

void resize_swapchain(UINT width, UINT height) {
    Gpu& gpu = g_app.gpu;
    if (!wait_gpu_idle()) return;
    for (ComPtr<ID3D12Resource>& buffer : gpu.back_buffers) buffer.Reset();
    DXGI_SWAP_CHAIN_DESC1 desc{};
    gpu.swapchain->GetDesc1(&desc);
    const HRESULT resized = gpu.swapchain->ResizeBuffers(kFrames, width, height, kBackBufferFormat, desc.Flags);
    if (FAILED(resized)) {
        g_app.device_lost = resized;
        return;
    }
    create_back_buffer_views();
}

bool create_gpu(HWND hwnd, std::string& error) {
    Gpu& gpu = g_app.gpu;
    gpu.device = g_app.shell.renderer->device();
    gpu.queue = g_app.shell.renderer->queue();
    g_gpu_debug.attach(gpu.device);

    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{};
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.NumDescriptors = kFrames + 1;
    D3D12_DESCRIPTOR_HEAP_DESC srv_desc{};
    srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_desc.NumDescriptors = kSrvCanvasTextures + kFrames * kCanvasTexturesPerFrame;
    srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(gpu.device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&gpu.rtv_heap)))
        || FAILED(gpu.device->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(&gpu.srv_heap)))) {
        error = "Could not create the editor's descriptor heaps.";
        return false;
    }
    gpu.rtv_stride = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    gpu.srv_stride = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    for (FrameContext& frame : gpu.frames) {
        if (FAILED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                      IID_PPV_ARGS(&frame.allocator)))) {
            error = "Could not create a command allocator.";
            return false;
        }
    }
    if (FAILED(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.frames[0].allocator.Get(),
                                             nullptr, IID_PPV_ARGS(&gpu.list)))
        || FAILED(gpu.list->Close())
        || FAILED(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)))) {
        error = "Could not create the editor's command list.";
        return false;
    }
    gpu.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    ComPtr<IDXGIFactory5> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        error = "Could not create a DXGI factory.";
        return false;
    }
    BOOL tearing = FALSE;
    factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing);
    gpu.tearing = tearing != FALSE;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.BufferCount = kFrames;
    desc.Format = kBackBufferFormat;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.SampleDesc.Count = 1;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
                 | (gpu.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
    ComPtr<IDXGISwapChain1> swapchain;
    if (FAILED(factory->CreateSwapChainForHwnd(gpu.queue, hwnd, &desc, nullptr, nullptr, &swapchain))
        || FAILED(swapchain.As(&gpu.swapchain))) {
        error = "Could not create the window's swap chain.";
        return false;
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    gpu.swapchain->SetMaximumFrameLatency(kFrames);
    gpu.swapchain_waitable = gpu.swapchain->GetFrameLatencyWaitableObject();
    g_frame_slot_taken = false;
    create_back_buffer_views();
    return true;
}

// The shell owns the viewport texture: TYPELESS so the renderer can write it through an sRGB RTV
// while ImGui samples the encoded bytes through a UNORM SRV. It rests in PIXEL_SHADER_RESOURCE.
bool resize_viewport_texture(u32 width, u32 height) {
    Gpu& gpu = g_app.gpu;
    if (!wait_gpu_idle()) return false;
    gpu.viewport_texture.Reset();

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = render::kViewportRtvFormat;
    if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear,
                                                   IID_PPV_ARGS(&gpu.viewport_texture)))) {
        log(g_app.shell, LogLevel::Error, "The viewport texture could not be created.");
        return false;
    }
    D3D12_RENDER_TARGET_VIEW_DESC rtv{};
    rtv.Format = render::kViewportRtvFormat;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    gpu.device->CreateRenderTargetView(gpu.viewport_texture.Get(), &rtv, rtv_handle(kRtvViewport));

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = render::kViewportTextureFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    gpu.device->CreateShaderResourceView(gpu.viewport_texture.Get(), &srv, srv_cpu(kSrvViewport));

    gpu.viewport_width = width;
    gpu.viewport_height = height;
    ViewportView& v = g_app.shell.viewport;
    v.texture = static_cast<ImTextureID>(srv_gpu(kSrvViewport).ptr);
    v.texture_width = width;
    v.texture_height = height;
    return true;
}

bool same_pose(const render::FlyCamera& a, const render::FlyCamera& b) {
    return a.eye.x == b.eye.x && a.eye.y == b.eye.y && a.eye.z == b.eye.z && a.yaw == b.yaw
           && a.pitch == b.pitch && a.fovy == b.fovy;
}

void advance_shader_clock(render::PreviewRenderer& renderer) {
    const bool in_front = g_app.selftest_foreground.value_or(GetForegroundWindow() == g_app.hwnd);
    if (!in_front || IsIconic(g_app.hwnd)) {
        g_app.shader_clock_at = {};
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (g_app.shader_clock_at != std::chrono::steady_clock::time_point{})
        g_app.shader_seconds += std::chrono::duration<double>(now - g_app.shader_clock_at).count();
    g_app.shader_clock_at = now;
    renderer.set_shader_time(static_cast<float>(g_app.shader_seconds));
    g_app.viewport_dirty = true;
}

App::SceneSource scene_source(const ui::EditorSession& session);
enum class SceneWait : u8 { Here, BehindCard };   // BehindCard: the window answers meanwhile; never under a frame's drawing
void             rebuild_scene(Shell& s, SceneWait wait = SceneWait::Here);

// True when the renderer got another set of objects to leave out.
bool send_vis_preview(Shell& s) {
    ui::VisPreviewService&      preview = ui::viewport_vis_preview();
    const ui::VisPreviewDisplay display = s.session().is_open() ? ui::vis_preview_settings().display : ui::VisPreviewDisplay::Off;
    const bool changed = display == ui::VisPreviewDisplay::Off
                             ? preview.reset()
                             : preview.update(s.controller, s.viewport.drawn_camera.eye, std::chrono::steady_clock::now());
    static struct { const void* renderer; ui::VisPreviewDisplay display; } sent{nullptr, ui::VisPreviewDisplay::Off};
    if (!changed && sent.renderer == s.renderer.get() && sent.display == display) return false;
    const ui::VisPreviewView* view = preview.view();
    s.renderer->set_vis_preview(view ? std::span<const ActorId>(view->culled) : std::span<const ActorId>{},
                                static_cast<render::VisPreviewMask>(display));
    sent = {s.renderer.get(), display};
    return true;
}

void render_viewport() {
    Shell&        s = g_app.shell;
    ViewportView& v = s.viewport;
    // A hidden viewport (the Screens page in front) still runs the renderer's frames the canvas raster needs.
    if (!s.renderer || (!v.visible && !canvas_wiring_busy(s))) return;
    if (std::exchange(g_app.check_after_reset, false) && s.session().is_open() && scene_source(s.session()) != g_app.built_from) {
        rebuild_scene(s);
    }
    if (s.session().is_open() && render::kiosk_model_gate_changed(s.renderer->scene())) rebuild_scene(s);
    sync_hidden(s);
    if (sync_viewport_layers(s)) g_app.viewport_dirty = true;
    if (v.visible && (v.want_width != g_app.gpu.viewport_width || v.want_height != g_app.gpu.viewport_height)) {
        if (!resize_viewport_texture(v.want_width, v.want_height)) return;
        g_app.viewport_dirty = true;
    }
    if (!g_app.gpu.viewport_texture) return;
    if (s.renderer->shading_upgrade_ready()) g_app.viewport_dirty = true;
    if (refresh_canvases(s)) g_app.viewport_dirty = true;
    if (g_app.animate_viewport) advance_shader_clock(*s.renderer);
    if (send_vis_preview(s)) g_app.viewport_dirty = true;   // its worker finishes on a frame of its own
    static bool line_only = false, even_light = false;
    if (line_only != materials_in_use(s) || even_light != selection_in_even_light()) {
        line_only  = materials_in_use(s);
        even_light = selection_in_even_light();
        g_app.viewport_dirty = true;
    }
    static auto drawn_as = debug_view();   // wireframe and its like; the menu and the assistant both set it
    if (drawn_as != debug_view()) {
        drawn_as = debug_view();
        g_app.viewport_dirty = true;
    }
    // The viewport drew its overlays with drawn_camera; a camera change after that shows next frame, in both.
    if (!g_app.viewport_dirty && same_pose(v.drawn_camera, g_app.rendered_camera)) return;

    const render::RenderTargetView target{g_app.gpu.viewport_texture.Get(), rtv_handle(kRtvViewport),
                                          g_app.gpu.viewport_width, g_app.gpu.viewport_height};
    s.renderer->set_game_view(in_game_view(s));
    s.renderer->set_view_layers(viewport_layers(s));
    if (new_layout()) s.renderer->set_grid_height(grid_height());
    s.renderer->set_backdrop(backdrop_shown(s));
    s.renderer->set_light_shafts(light_shafts_shown(s));
    // The shaft constants are rebuilt only when the rows do: a new document, renderer or scene revision.
    static struct { const void* renderer; u64 generation, revision; } shafts_sent{nullptr, 0, 0};
    const u64 shaft_revision = s.session().is_open() ? s.controller.scene_revision() : 0;
    if (shafts_sent.renderer != s.renderer.get() || shafts_sent.generation != s.controller.document_generation()
        || shafts_sent.revision != shaft_revision) {
        s.renderer->set_volumetric_lights(s.session().is_open() ? s.controller.volumetric_lights()
                                                                : std::span<const codecs::VolumetricLight>{});
        shafts_sent = {s.renderer.get(), s.controller.document_generation(), shaft_revision};
    }
    s.renderer->set_dim_layers(s.settings.dim_layers);
    s.renderer->set_selection_look(line_only, !even_light);
    s.renderer->set_debug_view(debug_view());   // the assistant's set_fields has no renderer to call
    const std::vector<model::BackdropPiece> undrawn = s.session().is_open() ? persist::undrawn_backdrop(s.controller.document())
                                                                             : std::vector<model::BackdropPiece>{};
    s.renderer->set_hidden_backdrop(undrawn);
    // The far plane follows what was framed last; a backdrop stands 600 m away whatever that was.
    render::FlyCamera camera = v.drawn_camera;
    if (camera.projection == render::Projection::Perspective && std::ranges::any_of(s.renderer->mesh_scene().batches, &render::MeshBatch::environment)) {
        camera.zfar = std::max(camera.zfar, render::FlyCamera{}.zfar);
    }
    Status     status;
    const auto timed_render = [&] {
        const auto from = std::chrono::steady_clock::now();
        status = s.renderer->render_to(target, camera);
        return std::chrono::steady_clock::now() - from;
    };
    timed_render();
    if (std::exchange(g_app.first_picture, false) && s.session().is_open()) {
        // A new map's first renders upload its meshes, textures and screens. The opening card is still up, so they
        // happen here and the map appears once it moves smoothly.
        using namespace std::chrono_literals;
        const auto until = std::chrono::steady_clock::now() + 1500ms;
        for (int smooth = 0; status.ok() && (smooth < 2 || canvas_wiring_busy(s)) && std::chrono::steady_clock::now() < until;)
            smooth = timed_render() < 50ms ? smooth + 1 : 0;
    }
    if (status.ok()) {
        ++g_app.viewport_renders;
    } else {
        log_status(s, status, "Viewport");
        s.viewport.visible = false;
    }
    g_app.rendered_camera = v.drawn_camera;
    g_app.viewport_dirty = false;
}

// A selftest's screenshot: the finished back buffer is copied out before Present. Leaves `barrier`
// ready for the transition to PRESENT.
ComPtr<ID3D12Resource> copy_back_buffer(ID3D12Resource* back_buffer, D3D12_RESOURCE_BARRIER& barrier,
                                       D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint) {
    Gpu& gpu = g_app.gpu;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    gpu.list->ResourceBarrier(1, &barrier);
    const D3D12_RESOURCE_DESC texture = back_buffer->GetDesc();
    UINT64                    bytes = 0;
    gpu.device->GetCopyableFootprints(&texture, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&readback)))) {
        g_app.capture_status =
            Status({{Severity::Blocking, "SHOT.READBACK", "The screenshot buffer could not be created.", {}, {}}});
    } else {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = back_buffer;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        gpu.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    return readback;
}

void finish_capture(ComPtr<ID3D12Resource> readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, UINT64 fence_value) {
    const std::filesystem::path file = std::move(g_app.capture_path);
    g_app.capture_path.clear();
    if (!readback) return;
    readback->AddRef();
    std::shared_ptr<ID3D12Resource> held(readback.Get(), [](ID3D12Resource* r) { r->Release(); });
    // The copy into it may still be running after a failed wait: it stays alive until the fence passes or the device is removed.
    if (!gpusafe::release_or_park("a screenshot readback", wait_fence(fence_value), gpusafe::fence_progress(g_app.gpu.fence.Get()),
                                  fence_value, std::move(held))) {
        g_app.capture_status = Status(
            {{Severity::Blocking, "SHOT.READBACK", "The screenshot could not be read back: the GPU stopped responding.", {}, {}}});
        return;
    }
    const UINT             width = footprint.Footprint.Width;
    const UINT             height = footprint.Footprint.Height;
    const UINT             pitch = footprint.Footprint.RowPitch;
    // The last row is not padded to the pitch: a range of pitch * height overruns the buffer unless
    // the width happens to be a multiple of 64 pixels, and Map refuses it.
    const D3D12_RANGE      read{0, static_cast<SIZE_T>(footprint.Offset + static_cast<UINT64>(pitch) * (height - 1) +
                                                       static_cast<UINT64>(width) * 4)};
    void*                  mapped = nullptr;
    if (FAILED(readback->Map(0, &read, &mapped))) {
        g_app.capture_status =
            Status({{Severity::Blocking, "SHOT.READBACK", "The screenshot could not be read back.", {}, {}}});
        return;
    }
    render::CapturedFrame frame;
    frame.width = width;
    frame.height = height;
    frame.rgba.resize(static_cast<std::size_t>(width) * height * 4);
    const auto* rows = static_cast<const u8*>(mapped) + footprint.Offset;
    for (UINT y = 0; y < height; ++y) {
        std::memcpy(frame.rgba.data() + static_cast<std::size_t>(y) * width * 4, rows + static_cast<std::size_t>(y) * pitch,
                    static_cast<std::size_t>(width) * 4);
    }
    const D3D12_RANGE written{0, 0};
    readback->Unmap(0, &written);
    for (std::size_t i = 3; i < frame.rgba.size(); i += 4) frame.rgba[i] = 0xFF;
    g_app.capture_status = ui::write_png_file(file, frame);
    g_app.capture_pixels = std::move(frame);
}

// Canvas RTs the panels show this frame. Each source is asked for its resource only after the renderer's frame, which
// may replace an RT, and its view goes into this back buffer's own block, which the GPU is done reading.
std::array<std::function<ID3D12Resource*()>, kCanvasTexturesPerFrame> g_canvas_sources;
UINT                                                                 g_canvas_sources_used = 0;

void write_canvas_textures(UINT index) {
    for (UINT k = 0; k < g_canvas_sources_used; ++k) {
        ID3D12Resource* resource = g_canvas_sources[k] ? g_canvas_sources[k]() : nullptr;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;   // the encoded bytes, as the viewport image is sampled
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        if (resource != nullptr) {
            const D3D12_RESOURCE_DESC desc = resource->GetDesc();
            if (desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS) srv.Format = desc.Format;
            srv.Texture2D.MipLevels = desc.MipLevels;
        }
        g_app.gpu.device->CreateShaderResourceView(resource, &srv, srv_cpu(kSrvCanvasTextures + index * kCanvasTexturesPerFrame + k));
        g_canvas_sources[k] = {};
    }
    g_canvas_sources_used = 0;
}

// The editor's log file, <app data>\editor.log: every log line, so a bug report has them even when no console is
// attached, as in a launch from Explorer (FWR-86). It starts over once it passes kLogFileLimit.
constexpr std::uintmax_t kLogFileLimit = std::uintmax_t{8} << 20;
std::FILE*               g_log_file = nullptr;

void open_log_file() {
    const std::filesystem::path app_data = app_data_root();
    if (app_data.empty() || g_log_file != nullptr) return;
    const std::filesystem::path path = app_data / "editor.log";
    std::error_code             ec;
    std::filesystem::create_directories(app_data, ec);   // the very first start
    const std::uintmax_t        size = std::filesystem::file_size(path, ec);
    g_log_file = _wfsopen(path.c_str(), !ec && size > kLogFileLimit ? L"wb" : L"ab", _SH_DENYNO);
    if (g_log_file == nullptr) return;
    const std::time_t now = std::time(nullptr);
    std::tm           utc{};
    gmtime_s(&utc, &now);
    char stamp[32]{};
    std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &utc);
    std::fprintf(g_log_file, "EchoConstruct " ECHO_VERSION " started %s UTC, process %lu\n", stamp, GetCurrentProcessId());
    std::fflush(g_log_file);
}

void write_log_file(LogLevel level, std::string_view source, std::string_view text) {
    if (g_log_file == nullptr) return;
    const char* word = level == LogLevel::Error     ? "error"
                       : level == LogLevel::Warning ? "warning"
                       : level == LogLevel::Success ? "done"
                                                    : "info";
    std::fprintf(g_log_file, "[%s] %.*s: %.*s\n", word, static_cast<int>(source.size()), source.data(),
                 static_cast<int>(text.size()), text.data());
    std::fflush(g_log_file);
}

// The codes behind failures the user read in words (foundation::note_error_code, from any thread) go into the log,
// its file and so "Copy diagnostics" as Info lines: the log keeps them and no toast draws them.
void log_error_codes(Shell& s) {
    static std::uint64_t cursor = 0;
    for (std::string& line : foundation::error_codes_after(cursor)) {
        write_log_file(LogLevel::Info, "editor", line);
        s.log.push({LogLevel::Info, std::move(line), "editor"});
    }
}

void render_frame(bool vsync) {
    log_error_codes(g_app.shell);
    Gpu& gpu = g_app.gpu;
    if (!std::exchange(g_frame_slot_taken, false)) WaitForSingleObjectEx(gpu.swapchain_waitable, 1000, TRUE);
    const render::FrameDriverLock driver("render_frame");
    const UINT    index = gpu.swapchain->GetCurrentBackBufferIndex();
    FrameContext& frame = gpu.frames[index];
    bool fenced = false;
    { StageTimer t{"fence_wait"}; fenced = wait_fence(frame.fence_value); }
    if (!fenced) {
        g_canvas_sources_used = 0;
        ImGui::EndFrame();
        return;
    }

    { StageTimer t{"render_viewport"}; render_viewport(); }
    write_canvas_textures(index);
    draw_copied_note();
    ImGui::Render();

    frame.allocator->Reset();
    gpu.list->Reset(frame.allocator.Get(), nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = gpu.back_buffers[index].Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    gpu.list->ResourceBarrier(1, &barrier);

    const ImVec4 clear = to_vec4(tok::bg_base);
    const float  clear_rgba[4] = {clear.x, clear.y, clear.z, 1.f};
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_handle(index);
    gpu.list->ClearRenderTargetView(rtv, clear_rgba, 0, nullptr);
    gpu.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    ID3D12DescriptorHeap* heaps[] = {gpu.srv_heap.Get()};
    gpu.list->SetDescriptorHeaps(1, heaps);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), gpu.list.Get());

    const bool                         capturing = !g_app.capture_path.empty();
    ComPtr<ID3D12Resource>             readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    if (capturing) readback = copy_back_buffer(gpu.back_buffers[index].Get(), barrier, footprint);
    else std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    gpu.list->ResourceBarrier(1, &barrier);
    gpu.list->Close();
    ID3D12CommandList* lists[] = {gpu.list.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);

    const UINT flags = !vsync && gpu.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    const HRESULT presented = gpu.swapchain->Present(vsync ? 1 : 0, flags);
    g_app.last_present = presented;
    if (FAILED(presented) && g_app.device_lost == S_OK) g_app.device_lost = presented;
    frame.fence_value = ++gpu.fence_last;
    gpu.queue->Signal(gpu.fence.Get(), frame.fence_value);
    hide_opening_card();   // the map it announced is on screen
    if (capturing) finish_capture(std::move(readback), footprint, frame.fence_value);
}


// The drawn geometry, not the level's bounds volume: that box is far larger than the playable
// level and framing it leaves the level a quarter of the view.
Aabb framing_bounds(const render::PreviewRenderer& renderer) {
    const render::MeshScene& mesh = renderer.mesh_scene();
    return mesh.has_bounds ? mesh.bounds : renderer.scene().focus;
}

std::array<f32, 4> linear_rgba(ImU32 colour) {
    const ImVec4 srgb = to_vec4(colour);
    const auto   linear = [](float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
    return {linear(srgb.x), linear(srgb.y), linear(srgb.z), 1.f};
}

App::SceneSource scene_source(const ui::EditorSession& session) {
    const persist::ProjectSettings& project = session.settings();
    return {session.document().actors.size(), session.document().resources.size(), codecs::stock_world_removed(session.document()),
            project.level_name, project.parent_level_name.value_or("")};
}

// What the renderer needs of the open map. The materials point into `assets`, which outlives them.
struct BuiltScene {
    render::SceneData                   scene;
    std::unique_ptr<ui::ViewportAssets> assets;
    render::MeshScene                   mesh;
    render::MaterialScene               materials;
    render::LightmapScene               gi;
};

// Reads the session and nothing of the renderer, so a worker can run it while the last map is still on screen.
BuiltScene build_scene_parts(const ui::EditorSession& session, const bakes::BakeState& bound, u64 revision) {
    BuiltScene built;
    built.scene = render::build_scene(session.document(), revision);
    built.assets = std::make_unique<ui::ViewportAssets>(
        session.corpus(), session.settings().level_name,
        [&session](std::vector<u8>& out) { return importers::document_static_instances(session.document(), out); },
        &session.document());
    built.mesh = render::build_mesh_scene(built.scene, built.assets->level_mesh_sources());
    std::future<render::MaterialScene> materials = ui::app_async([&built] {
        return render::build_material_scene(built.mesh, built.assets->material_sources());
    });
    built.gi = ui::build_bound_lightmaps(session, bound, built.scene, built.mesh);
    built.materials = materials.get();
    return built;
}

// Hands the parts to the graphics card. No frame is drawn meanwhile, so a worker may do it.
std::vector<std::pair<const char*, Status>> upload_scene(BuiltScene& built, const ui::EditorSession& session, render::PreviewRenderer& renderer) {
    std::vector<std::pair<const char*, Status>> results;
    results.emplace_back("Scene", renderer.set_scene(std::move(built.scene)));
    renderer.set_asset_sources({});
    results.emplace_back("Meshes", renderer.set_mesh_scene(std::move(built.mesh)));
    const bool gi_live = built.gi.active();
    results.emplace_back("Baked GI", renderer.set_lightmap_scene(std::move(built.gi)));
    results.emplace_back("Level look", ui::apply_game_look(session, gi_live, renderer));
    results.emplace_back("Materials", renderer.set_material_scene(std::move(built.materials)));
    renderer.set_asset_sources({built.assets->mesh_sources(), built.assets->material_sources()});
    return results;
}

// Geometry and materials are decoded once per open, never on the frame path. Nothing on screen changes until every
// part is built; then the renderer takes them all in one go.
void rebuild_scene(Shell& s, SceneWait wait) {
    render::PreviewRenderer& renderer = *s.renderer;
    const ui::EditorSession& session = s.session();
    // A structural rebuild keeps the bound bake: dropping it would silently show the stock lighting.
    const bakes::BakeState bound = s.bake ? s.bake->bound() : bakes::BakeState{};
    const u64              revision = ++g_app.scene_revision;
    BuiltScene             built;

    std::vector<std::pair<const char*, Status>> results;
    const auto build = [&] {
        built = build_scene_parts(session, bound, revision);
        results = upload_scene(built, session, renderer);
    };
    if (wait == SceneWait::BehindCard) run_behind_opening_card(build);
    else build();

    for (const auto& [what, status] : results) log_status(s, status, what);
    // The Screen card reads stock canvases from memory.
    echo::ui::inspect::canvas::set_canvas_store(echo::ui::inspect::canvas::stock_canvas_store(session.corpus()));
    g_app.assets = std::move(built.assets);
    g_app.built_backdrop_materials = session.document().backdrop_materials;
    g_app.built_backdrop_source = session.document().backdrop_source.level;
    g_app.built_from = scene_source(session);
    { StageTimer t{"open: screens"}; wire_canvases(s); }
    g_app.viewport_dirty = true;
}

void fill_rows(Shell& s) {
    const auto& actors = s.session().document().actors;
    s.rows.clear();
    s.rows.reserve(actors.size());
    for (u32 i = 0; i < actors.size(); ++i) {
        const ui::OutlineEntry& entry = s.outline[i];
        s.rows.push_back({i, entry.label, entry.recovered || entry.renamed});
    }
}

void rebuild_rows(Shell& s) {
    const ui::EditorSession& session = s.session();
    s.outline.rebuild_for(s.controller);
    s.outline_hierarchy = s.controller.counters().hierarchy_rebuilds;
    fill_rows(s);
    ui::publish_object_refs(session.document(), s.outline);
}

void update_title() {
    Shell&       s = g_app.shell;
    std::wstring title = L"EchoConstruct";
    title += s.session().is_open() ? L" - " + widen(level_title(s)) + (has_unsaved_edits(s) ? L" *" : L"") : L" - A map editor for Echo VR";
    if (title != g_app.window_title) {
        g_app.window_title = title;
        SetWindowTextW(g_app.hwnd, title.c_str());
    }
}

void on_document_replaced(Shell& s) {
    s.selected = ui::HierarchyModel::kInvalid;
    note_stock_lights(s);
    { StageTimer t{"open: object names"}; rebuild_rows(s); }
    if (s.renderer) {
        // Read beside the building of the scene: the first check of the map would read it in one of the first frames.
        const std::future<void> check_files = ui::app_async([corpus = s.session().corpus(), source = s.controller.template_gap().source] {
            ui::gamemode::read_mode_tables();
            Status ignored;   // the check says itself what it could not read
            if (!corpus.empty() && !source.empty()) (void)ui::kit_source(corpus, source, ignored);
        });
        leave_view();
        rebuild_scene(s, SceneWait::BehindCard);
        run_behind_opening_card([&check_files] { check_files.wait(); });
        frame_level(s);
        if (new_layout()) {
            const bool returned = return_to_view(s);
            run_behind_opening_card([&s, returned] {
                lay_grid(s);
                if (!returned) look_into_map(s);
            });
        }
        load_layers_behind_card(s);
        // The first answer about the game mode asks for it, and a first start reads every script file of the game for it.
        run_behind_opening_card([] { (void)ui::script_proof_ledger(); });
        // Look counts who draws each material, which reads every model file of the map: 0.3 s in the frame of the first pick.
        run_behind_opening_card([&s] {
            const std::vector<model::Actor>& actors = s.controller.document().actors;
            if (!actors.empty()) (void)s.controller.panel_materials({&actors.front().id, 1});
        });
        g_app.check_after_reset = true;
        g_app.first_picture = true;
    }
    if (!s.session().is_open()) return;
    const ui::SessionStats& stats = s.session().stats();
    log(s, LogLevel::Info,
        "Opened " + level_title(s) + ": " + std::to_string(stats.actors) + " actors in "
            + std::to_string(static_cast<int>(stats.import_ms)) + " ms.");
}

void on_deltas(Shell& s, std::span<const ui::SceneDelta> deltas) {
    if (g_app.views_held) {
        g_app.views_outdated = true;
        return;
    }
    g_app.value_dragged = s.controller.content_revision() == s.content_revision && s.controller.content_change_held();
    if (g_app.value_dragged) return;   // the map view has it; new_frame tells the windows when the drag ends
    ++s.doc_revision;
    if (s.content_revision != s.controller.content_revision()) {
        s.content_revision = s.controller.content_revision();
        ui::prepare_script_points(s.session().document());
    }
    note_canvas_deltas(deltas);
    for (const ui::SceneDelta& delta : deltas) {
        if (delta.kind == ui::DeltaKind::Reset) {
            on_document_replaced(s);
            return;
        }
    }
    // The renderer took k_world_ambient from the same deltas (transform_gesture); the grade is ours.
    const bool look = std::any_of(deltas.begin(), deltas.end(),
                                  [](const ui::SceneDelta& d) { return d.kind == ui::DeltaKind::LookChanged; });
    if (look && s.renderer != nullptr) {
        log_status(s, ui::apply_game_look(s.session(), s.renderer->lightmaps().active(), *s.renderer),
                   "Level look");
    }
    const ui::EditorSession& session = s.session();
    const std::size_t        hierarchy = s.controller.counters().hierarchy_rebuilds;
    if (s.outline.apply_for(s.controller, deltas, hierarchy != s.outline_hierarchy)) {
        fill_rows(s);
        ui::publish_object_refs(session.document(), s.outline);
    }
    s.outline_hierarchy = hierarchy;
}

// The map view reads the backdrop with the scene, so another backdrop, or another material on it, builds the scene anew.
// Between two frames, because the window answers meanwhile.
void follow_backdrop(Shell& s) {
    if (s.renderer == nullptr || !s.session().is_open()) return;
    const model::Document& doc = s.session().document();
    const bool             other = doc.backdrop_source.level != g_app.built_backdrop_source;
    if (!other && doc.backdrop_materials == g_app.built_backdrop_materials) return;
    if (other && !s.controller.selection().backdrop().empty()) s.controller.clear_selection();
    set_opening_title("Loading the backdrop...");
    rebuild_scene(s, SceneWait::BehindCard);
}

void on_selection(Shell& s, const ui::Selection& selection) {
    const std::optional<ActorId> primary = selection.primary();
    s.selected = primary ? s.session().hierarchy().index_of(*primary) : ui::HierarchyModel::kInvalid;
}


float window_dpi_scale(HWND hwnd) { return static_cast<float>(GetDpiForWindow(hwnd)) / 96.f; }

void apply_scale(float scale) {
    std::string error;
    if (!apply_theme(interface_prefs().theme, g_app.exe_dir / "ui", scale, error)) log(g_app.shell, LogLevel::Warning, error);
}

void paint_starting(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC         dc = BeginPaint(hwnd, &ps);
    RECT        client;
    GetClientRect(hwnd, &client);
    HBRUSH background = CreateSolidBrush(RGB(0x14, 0x15, 0x18));
    FillRect(dc, &client, background);
    DeleteObject(background);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(0xC8, 0xCC, 0xD4));
    SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
    const wchar_t* text = L"Starting EchoConstruct...\n\nThe first start after an update or a graphics driver change "
                          L"prepares the GPU shaders and can take up to a minute.";
    RECT block = client;
    block.left += 32;
    block.right -= 32;
    DrawTextW(dc, text, -1, &block, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
    const LONG height = block.bottom - block.top;
    block = {client.left + 32, (client.top + client.bottom - height) / 2, client.right - 32, (client.top + client.bottom + height) / 2};
    DrawTextW(dc, text, -1, &block, DT_CENTER | DT_WORDBREAK);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam)) return 1;
    switch (msg) {
    case WM_SIZE:
        if (wparam != SIZE_MINIMIZED) {
            g_app.pending_width = LOWORD(lparam);
            g_app.pending_height = HIWORD(lparam);
        }
        return 0;
    case WM_DPICHANGED: {
        const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
        g_app.pending_dpi_scale = static_cast<float>(HIWORD(wparam)) / 96.f;
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == SC_KEYMENU) return 0;   // Alt belongs to the viewport's orbit
        break;
    case WM_PAINT:
        if (g_app.starting) {
            paint_starting(hwnd);
            return 0;
        }
        break;
    case WM_QUERYENDSESSION:   // Windows ends without closing the window; what is unsaved is offered at the next start
        if (!g_app.starting && !map_is_opening() && has_unsaved_edits(g_app.shell)) autosave_now(g_app.shell);
        return TRUE;
    case WM_ENDSESSION:
        if (wparam != FALSE) end_play_for_shutdown();
        return 0;
    case WM_CLOSE:
        if (g_app.starting) {
            g_app.closed_while_starting = true;
            return 0;
        }
        if (map_is_opening()) {   // asked again once the map is there
            note_close_while_opening();
            return 0;
        }
        // The value being typed is kept first; a minimised window draws no frame to keep it in.
        if (!IsIconic(hwnd) && kit::finish_typing()) g_app.exit_after_typing = true;
        else request_exit(g_app.shell);
        return 0;
    case WM_DROPFILES:
        accept_dropped_files(reinterpret_cast<void*>(wparam));
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

HWND create_window(HINSTANCE instance) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"EchoEditorMk2";
    RegisterClassExW(&wc);
    // ECHO_WINDOW_SIZE=1920x1080 lets the selftests run the layout at other window sizes.
    int width = 1600;
    int height = 900;
    char size_env[32]{};
    if (GetEnvironmentVariableA("ECHO_WINDOW_SIZE", size_env, sizeof size_env) != 0) {
        int w = 0;
        int h = 0;
        if (sscanf_s(size_env, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 240) {
            width = w;
            height = h;
        }
    }
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"EchoConstruct - A map editor for Echo VR", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                CW_USEDEFAULT, width, height, nullptr, nullptr, instance, nullptr);
    if (hwnd == nullptr) return nullptr;
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    const COLORREF caption = RGB(0x14, 0x15, 0x18);
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &caption, sizeof caption);
    return hwnd;
}

bool pump_messages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (msg.message == WM_QUIT) return false;
    }
    return true;
}

void apply_pending_window_changes() {
    if (g_app.pending_width != 0 && g_app.pending_height != 0) {
        resize_swapchain(g_app.pending_width, g_app.pending_height);
        g_app.pending_width = g_app.pending_height = 0;
    }
    if (g_app.pending_dpi_scale <= 0.f && theme_fonts_stale()) g_app.pending_dpi_scale = window_dpi_scale(g_app.hwnd);   // Text size was changed
    if (g_app.pending_dpi_scale > 0.f) {
        // A failed wait records the device loss; the font atlas the GPU reads stays.
        gpusafe::release_if_drained("the UI font atlas", wait_gpu_idle(), [] {
            apply_scale(g_app.pending_dpi_scale);
            ImGui_ImplDX12_InvalidateDeviceObjects();   // NewFrame re-uploads the rebuilt font atlas
        });
        g_app.pending_dpi_scale = 0.f;
    }
}

// What a restarted editor tells the user about the device loss that restarted it.
struct GpuResetNotice {
    HRESULT                           code{S_OK};
    bool                              recovered{};   // the unsaved work came back from the autosave
    std::optional<bakes::BakeQuality> retry;         // the bake the reset stopped
    std::string                       refusal;       // why Bake again did not start the bake
    bool                              open{};
};
GpuResetNotice g_gpu_reset_notice;

// The notice stays open, with the reason, when the bake refuses to start.
void bake_again_after_gpu_reset(Shell& s) {
    GpuResetNotice& n = g_gpu_reset_notice;
    const Status started = n.retry ? request_bake(s, *n.retry) : Status{};
    n.refusal = started.ok() ? std::string() : started.diagnostics().front().message;
    n.open = !started.ok();
}

void draw_gpu_reset_notice(Shell& s) {
    GpuResetNotice& n = g_gpu_reset_notice;
    if (!n.open) return;
    constexpr const char* kTitle = "The graphics device was reset";
    if (!ImGui::IsPopupOpen(kTitle)) ImGui::OpenPopup(kTitle);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ECHO_TEST_OPEN(kTitle);
    if (!kit::BeginPopupModal(kit::label(kTitle), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.f);
    kit::TextUnformatted(kit::text(("Windows reset the graphics driver" + std::string(n.retry ? " during the bake" : "") + " ("
                            + gpusafe::device_lost_name(n.code) + "). EchoConstruct restarted itself on a fresh graphics device.")
                               .c_str()));
    ImGui::Spacing();
    kit::TextUnformatted(kit::text(n.recovered ? "Your unsaved changes were recovered. Save to keep them."
                                       : "Your project is as you last saved it; nothing was lost."));
    if (n.retry) {
        ImGui::Spacing();
        kit::TextUnformatted("The bake did not finish. If it stops again, lower the bake quality or close other programs using the GPU.");
    }
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    // The new editor reads the bake's support and prewarms first; until then a press would do nothing.
    const bool ready = n.retry && bake_available(s);
    if (n.retry) {
        kit::BeginDisabled(!ready, "why.gpu_reset.not_ready");
        if (kit::Button("Try again", kit::Kind::Primary)) {
            bake_again_after_gpu_reset(s);
            if (!n.open) ImGui::CloseCurrentPopup();
        }
        kit::EndDisabled();
        ImGui::SameLine();
    }
    if (n.retry ? kit::Button("Not now") : kit::Button("OK")) {
        n.open = false;
        ImGui::CloseCurrentPopup();
    }
    if (n.retry && !ready) {
        ImGui::SameLine();
        kit::TextDisabled("Getting ready to bake...");
    }
    if (!n.refusal.empty()) kit::TextWrapped(kit::format("The bake did not start: %s", n.refusal.c_str()));
    ImGui::EndPopup();
}

// Not modal: the user is meant to look at the new layout behind it.
void draw_layout_notice(Shell& s) {
    if (!layout_notice_open() || new_layout()) return;
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(view->WorkPos.x + view->WorkSize.x * 0.5f, view->WorkPos.y + view->WorkSize.y * 0.25f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking
                                        | ImGuiWindowFlags_NoSavedSettings;
    bool open = true;
    if (kit::Begin(kit::label("New layout"), &open, kFlags)) {
        kit::TextUnformatted("New layout. Switch back any time in Settings > Layout.");
        ImGui::Spacing();
        if (kit::Button("Switch to Classic")) switch_to_classic_layout(s);
        ImGui::SameLine();
        if (kit::Button("Keep the new layout", kit::Kind::Primary)) open = false;
    }
    ImGui::End();
    if (!open) g_layout_notice_open = false;
}

void new_frame() {
    advance_intent_frame();
    follow_backdrop(g_app.shell);
    const render::FrameDriverLock driver("new_frame");   // the viewport's draws and uploads run in draw_shell
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    // The backend still reports the real cursor each frame; trickling would hold the wheel back behind
    // that apparent move for as long as the test holds the mouse.
    ImGui::GetIO().ConfigInputTrickleEventQueue = !g_app.test_mouse;
    if (g_app.test_mouse) ImGui::GetIO().AddMousePosEvent(g_app.test_mouse->x, g_app.test_mouse->y);
    if (g_app.test_wheel != 0.f) ImGui::GetIO().AddMouseWheelEvent(0.f, std::exchange(g_app.test_wheel, 0.f));
    for (const auto& [key, down] : std::exchange(g_app.test_events, {})) {
        if (key == ImGuiKey_MouseLeft) ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, down);
        else if (key == ImGuiKey_MouseRight) ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, down);
        else ImGui::GetIO().AddKeyEvent(key, down);
    }
    if (g_app.fixed_frame_clock) ImGui::GetIO().DeltaTime = 1.f / 60.f;
    kit::before_new_frame();
    imgui_guard::note_hovered_conflict();
    ImGui::NewFrame();
    kit::after_new_frame();
    tick_source_watch(g_app.shell);
    tick_material_layer_bakes(g_app.shell);
    if (g_app.value_dragged && !g_app.shell.controller.content_change_held()) {
        const ui::SceneDelta changed{ui::DeltaKind::ResourceChanged, {}, {}};
        on_deltas(g_app.shell, {&changed, 1});
    }
    if (g_app.shell.renderer) g_app.shell.renderer->hold_textures(g_app.shell.controller.material_edit_open());
    draw_shell(g_app.shell);
    draw_gpu_reset_notice(g_app.shell);
    draw_layout_notice(g_app.shell);
    if (std::exchange(g_app.exit_after_typing, false)) request_exit(g_app.shell);
}


struct Launch {
    std::string           level;
    std::filesystem::path project;
    std::size_t           bench_frames{};   // --bench-ui <frames>: B1, idle orbit with panels docked
    bool                  bench_bake{};     // --bench-ui-bake: B1 starts a lighting bake, so the run exits during it
    std::string           bench_off;        // --bench-off a,b: B1 with those features off (game_ui, layers, markers, icons)
    std::filesystem::path bench_baseline;   // --bench-baseline <tsv>: B1 fails when slower than the level's recorded row
    std::size_t           lose_device_after{};   // --debug-device-lost <frames>: removes the device after that many frames
    bool                  lose_device_in_bake{};   // --debug-device-lost-in-bake: removes it once a bake is on the GPU
    HRESULT               after_gpu_reset{S_OK};   // --after-gpu-reset <code>: started by an editor that lost its device
    std::filesystem::path recover_autosave;      // --recover-autosave <file>: that editor's unsaved work, opened without asking
    std::optional<bakes::BakeQuality> retry_bake;   // --retry-bake final|preview: the bake the reset stopped
    bool                  gpu_reset_selftest{};   // --selftest-gpu-reset: edit, bake, lose the device, restart, check the restart
    std::filesystem::path gpu_reset_report;      // --gpu-reset-report <file>: the restarted editor's checks go there
    std::string           gpu_reset_mutant;      // --gpu-reset-mutant stale-autosave: the restart reuses an autosave from before the rename (must-fail)
    std::string           gpu_rebuild_selftest;  // --selftest-gpu-rebuild removed|warp: lose the device at frame 10, check the rebuilt chain
    bool                  bench_stutter{};
    bool                  bench_drag{};          // --bench drag: B2 through the whole UI frame
    bool                  drag_lights_selftest{};   // --selftest-drag-lights: incremental light refresh == full, pixel for pixel
    bool                  new_map_selftest{};    // --selftest-new-map: File > New Map, Create by a real click
    bool                  play_stage_only{};     // --play-stage-only: Play exports and installs, never starts the game
    std::string           ui_frame;              // --ui classic|new: this run's frame; the setting is unchanged
    bool                  new_layout{};          // the one fixed layout (ui/shell_layout.hpp); every start without test flags
    bool                  layout_asked{};        // --layout said which
    SelftestRun           registered_selftest{};   // a --selftest-* flag that a SelftestRegistration owns
    std::vector<std::pair<std::string, std::string>> mutants;   // every other --<name>-mutant <value>, for it
    bool                  blank_bake_selftest{};  // --selftest-blank-bake: Bake, Export, Play on a blank arena
    BlankBakeOptions      blank_bake;
    bool                  clock_selftest{};       // --selftest-viewport-clock: the shader clock, focused and not
    bool                  screens_selftest{};    // --selftest-screens: the Screens page (SCREENUI P3)
    std::string           screens_mutant;        // --screens-mutant stale-preview|overlay-offset: its must-fails
    std::filesystem::path shots;                 // --shots <dir>: where the bake selftest writes them
    std::string           view_pose;             // --view-pose <px,py,pz,qx,qy,qz,qw,fovy>: the clock selftest's camera
    std::string           view_screen;           // --view-screen <texture hex>,<nth>,<metres>: facing a stand-in screen
    bool                  hide_markers{};        // --hide-markers: the clock selftest's shots without the marker layer
    std::filesystem::path import_model;          // --import <file>: opens File > Import Model on it
    bool                  import_place{};        // --import-place <file>: and places it once loaded
    bool                  first_run_selftest{};  // --first-run-selftest <stem> <map>: setup to an open template
    std::string           template_stem;
    std::string           template_map;
    u64                   select_nodeid{};       // --select 0x<nodeid>: selects that actor once open
    std::string           error;
};

bool parse_count(const std::string& text, std::size_t& count) {
    const char* end = text.data() + text.size();
    const auto [stop, failure] = std::from_chars(text.data(), end, count);
    return failure == std::errc{} && stop == end && count != 0;
}

// A node id in hex, with or without "0x"; the whole text must be the number and it must not be 0.
bool parse_nodeid(const std::string& text, u64& nodeid) {
    const bool prefixed = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    const char* begin = text.data() + (prefixed ? 2 : 0);
    const char* end = text.data() + text.size();
    const auto [stop, failure] = std::from_chars(begin, end, nodeid, 16);
    return failure == std::errc{} && stop == end && nodeid != 0;
}

Launch parse_launch(const std::vector<std::string>& args, Settings& settings) {
    Launch launch;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        const std::string  value = i + 1 < args.size() ? args[i + 1] : std::string();
        if (flag == "--corpus") settings.corpus = widen(value);
        else if (flag == "--names") settings.names = widen(value);
        else if (flag == "--roster") settings.roster = widen(value);
        else if (flag == "--quest") settings.quest_packages = widen(value);
        else if (flag == "--levels") settings.level_names = widen(value);
        else if (flag == "--recovered-names") settings.recovered_names = widen(value);
        else if (flag == "--level") launch.level = value;
        else if (flag == "--shots") launch.shots = widen(value);
        else if (flag == "--view-pose") launch.view_pose = value;
        else if (flag == "--view-screen") launch.view_screen = value;
        else if (flag == "--hide-markers") {
            launch.hide_markers = true;
            continue;
        }
        else if (flag == "--select") {
            if (!parse_nodeid(value, launch.select_nodeid)) {
                launch.error = "--select needs an actor's node id in hex, like 0x8D747892E03D3A7F, not \"" + value + "\".";
            }
        }
        else if (flag == "--place") queue_content_place(value);
        else if (flag == "--project") launch.project = widen(value);
        else if (flag == "--import" || flag == "--import-place") {
            launch.import_model = widen(value);
            launch.import_place = flag == "--import-place";
        }
        else if (flag == "--bench-ui") {
            if (!parse_count(value, launch.bench_frames)) {
                launch.error = "--bench-ui needs a frame count above zero, not \"" + value + "\".";
            }
        } else if (flag == "--bench-off") {
            launch.bench_off = value;
        } else if (flag == "--bench-baseline") {
            launch.bench_baseline = widen(value);
        } else if (flag == "--bench" && value == "drag") {
            launch.bench_drag = true;
        } else if (flag == "--bench" && value == "stutter") {
            launch.bench_stutter = true;
        } else if (flag == "--first-run-selftest") {
            if (i + 2 >= args.size()) {
                launch.error = "--first-run-selftest needs a template level and a new map name.";
                break;
            }
            launch.first_run_selftest = true;
            launch.template_stem = args[i + 1];
            launch.template_map = args[i + 2];
            i += 2;
            continue;
        } else if (flag == "--selftest-drag-lights") {
            launch.drag_lights_selftest = true;
            continue;
        } else if (flag == "--selftest-new-map") {
            launch.new_map_selftest = true;
            continue;
        } else if (flag == "--play-stage-only") {
            launch.play_stage_only = true;
            continue;
        } else if (flag == "--bench-ui-bake") {
            launch.bench_bake = true;
            continue;
        } else if (flag == "--lightmap-mutant" && i + 1 < args.size()) {
            // the renderer reads its mutant arm from the environment on first use (lightmap_scene.cpp)
            _putenv_s("ECHO_LIGHTMAP_MUTANT", args[++i].c_str());
            continue;
        } else if (flag == "--selftest-screens") {
            launch.screens_selftest = true;
            continue;
        } else if (flag == "--screens-mutant" && i + 1 < args.size()) {
            launch.screens_mutant = args[++i];
            continue;
        } else if (flag == "--selftest-blank-bake") {
            launch.blank_bake_selftest = true;
            continue;
        } else if (flag == "--blank-template" && i + 1 < args.size()) {
            launch.blank_bake.template_key = args[++i];
            continue;
        } else if (flag == "--blank-bake-only") {
            launch.blank_bake.bake_only = true;
            continue;
        } else if (flag == "--blank-bake-budget" && i + 1 < args.size()) {
            launch.blank_bake.bake_budget_seconds = std::atof(args[++i].c_str());
            continue;
        } else if (flag == "--gpu-bc-device-per-encoder") {
            render::force_gpu_bc_device_per_encoder(true);   // the bake-repeat must-fail: a new device per encoder
            continue;
        } else if (flag == "--selftest-viewport-clock") {
            launch.clock_selftest = true;
            continue;
        } else if (flag == "--debug-device-lost") {
            if (!parse_count(value, launch.lose_device_after)) {
                launch.error = "--debug-device-lost needs a frame count above zero, not \"" + value + "\".";
            }
        } else if (flag == "--debug-device-lost-in-bake") {
            launch.lose_device_in_bake = true;
            continue;
        } else if (flag == "--selftest-gpu-reset") {
            launch.gpu_reset_selftest = true;
            continue;
        } else if (flag == "--after-gpu-reset") {
            launch.after_gpu_reset = static_cast<HRESULT>(std::strtoul(value.c_str(), nullptr, 0));
            if (SUCCEEDED(launch.after_gpu_reset)) launch.after_gpu_reset = DXGI_ERROR_DEVICE_REMOVED;
        } else if (flag == "--recover-autosave") {
            launch.recover_autosave = widen(value);
        } else if (flag == "--retry-bake") {
            if (value == "final") launch.retry_bake = bakes::BakeQuality::Final;
            else if (value == "preview") launch.retry_bake = bakes::BakeQuality::Preview;
            else launch.error = "--retry-bake takes final or preview, not \"" + value + "\".";
        } else if (flag == "--gpu-reset-report") {
            launch.gpu_reset_report = widen(value);
        } else if (flag == "--gpu-reset-mutant") {
            launch.gpu_reset_mutant = value;
        } else if (flag == "--selftest-gpu-rebuild") {
            if (value != "removed" && value != "warp") launch.error = "--selftest-gpu-rebuild takes removed or warp, not \"" + value + "\".";
            launch.gpu_rebuild_selftest = value;
        }
        else if (flag == "--ui") launch.ui_frame = value;
        else if (flag == "--layout") {
            if (value != "new" && value != "old") launch.error = "--layout takes new or old, not \"" + value + "\".";
            launch.new_layout = value == "new";
            launch.layout_asked = true;
        }
        else if (flag.starts_with("--") && flag.ends_with("-mutant") && flag.size() > 9 && i + 1 < args.size()) {
            launch.mutants.emplace_back(flag.substr(2, flag.size() - 9), value);
        }
        else if (SelftestRun registered = find_selftest(flag)) {
            launch.registered_selftest = registered;
            if (flag == "--selftest-ui-shell") launch.new_layout = launch.layout_asked = true;
            continue;
        }
        else continue;
        ++i;
    }
    for (const std::string& flag : duplicate_selftest_flags()) launch.error += "two selftests register " + flag + ". ";
    return launch;
}

void bind_console() {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if ((out == nullptr || out == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* stream = nullptr;
        freopen_s(&stream, "CONOUT$", "w", stdout);
        freopen_s(&stream, "CONOUT$", "w", stderr);
    }
}

// --data-paths: every runtime data path this build resolves with no settings file, one
// "<runtime|external>\t<name>\t<path>" line each, for package_layout_tests. A runtime path must lie
// beside the executable; external is the game data, which never ships with the editor.
int print_data_paths(std::ostream& out) {
    Settings defaults;
    fill_default_name_files(defaults);
    const std::filesystem::path kits = ui::EditorController::kits_directory();
    const std::optional<ui::ScriptCatalogFiles> script_files = ui::find_script_catalog_files();
    const std::pair<const char*, std::filesystem::path> runtime[] = {
        {"kits", kits},
        {"modes", kits.parent_path() / "modes"},
        {"level_names_default", ui::default_level_roster()},
        {"registry", dist::registry_dir()},
        {"session_roles", dist::registry_dir() / "level_session_roles.tsv"},
        {"script_streams", dist::registry_dir() / "level_script_streams.tsv"},
        {"names", defaults.names},
        {"level_names", defaults.level_names},
        {"roster", defaults.roster},
        {"script_catalog", script_files ? script_files->catalog_dir : std::filesystem::path()},
    };
    for (const auto& [name, path] : runtime) out << "runtime\t" << name << "\t" << echo::path_utf8(path) << "\n";
#ifdef ECHO_DEV_PATHS
    out << "external\tgame_data\t" << echo::path_utf8(data_root()) << "\n";
#endif
    out << "external\trecovered_names\t" << echo::path_utf8(defaults.recovered_names) << "\n";
    out.flush();
    return 0;
}

// B1: the camera orbits the level for `frames` frames with every panel docked, vsync off. The time
// between frame starts is the whole frame: UI build, viewport render and present.
bool device_lost() {
    if (g_app.device_lost == S_OK && gpusafe::device_lost()) g_app.device_lost = gpusafe::device_lost_reason();
    if (g_app.device_lost == S_OK && g_app.shell.renderer && !g_app.gpu.swapchain) g_app.device_lost = DXGI_ERROR_DEVICE_REMOVED;   // no window half
    if (g_app.device_lost == S_OK && g_app.gpu.device != nullptr) {
        const HRESULT reason = g_app.gpu.device->GetDeviceRemovedReason();
        if (reason != S_OK) g_app.device_lost = reason;
        else if (g_app.shell.renderer && g_app.shell.renderer->stats().device_resets > 0) {
            g_app.device_lost = DXGI_ERROR_DEVICE_RESET;
        }
    }
    if (g_app.device_lost != S_OK) gpusafe::note_device_lost(g_app.device_lost, "the viewport");
    return g_app.device_lost != S_OK;
}

HHOOK g_save_box_hook{};

// MessageBox has no custom buttons; this renames Yes and No as the box first activates.
LRESULT CALLBACK label_save_buttons(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HCBT_ACTIVATE) {
        const HWND box = reinterpret_cast<HWND>(wparam);
        SetDlgItemTextW(box, IDYES, L"&Save");
        SetDlgItemTextW(box, IDNO, L"Do&n't Save");
        UnhookWindowsHookEx(g_save_box_hook);
        g_save_box_hook = nullptr;
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

bool ask_to_save(const std::wstring& text) {
    g_save_box_hook = SetWindowsHookExW(WH_CBT, label_save_buttons, nullptr, GetCurrentThreadId());
    const int answer = MessageBoxW(g_app.hwnd, text.c_str(), L"EchoConstruct", MB_YESNO | MB_ICONERROR);
    if (g_save_box_hook != nullptr) UnhookWindowsHookEx(g_save_box_hook);
    g_save_box_hook = nullptr;
    return answer == IDYES;
}

// Logs the loss and writes gpu-error.log; returns the text a dialog shows, naming where the details went.
std::wstring record_device_loss(Shell& s) {
    const std::string reason = std::string(gpusafe::device_lost_name(g_app.device_lost)) + ": "
                               + gpusafe::device_lost_meaning(g_app.device_lost);
    log(s, LogLevel::Error, "The graphics device was lost (" + reason + ").");
    const std::filesystem::path app_data = app_data_root();
    const std::filesystem::path error_log = app_data.empty() ? app_data : app_data / "gpu-error.log";
    const bool error_log_written = !error_log.empty()
                        && gpusafe::write_gpu_error_log(error_log, g_app.gpu.device, g_app.device_lost,
                                                        "version\tEchoConstruct " ECHO_VERSION "\nprogress\t"
                                                            + gpusafe::progress_text() + "\n");
    g_gpu_debug.device_lost(g_app.gpu.device, g_app.device_lost);
    std::wstring lost = L"The graphics driver stopped and the view could not be rebuilt, so the editor has to close.\n\nWhy: "
                        + widen(gpusafe::device_lost_meaning(g_app.device_lost));
    if (error_log_written) lost += L"\n\nDetails for a bug report: " + error_log.wstring();
    if (g_gpu_debug.is_open()) lost += L"\n\nGPU debug log (attach it too): " + g_gpu_debug.file().wstring();
    return lost;
}

// The fallback when the editor cannot restart itself: nothing can be drawn once the device is gone, so the
// save is offered natively and the editor closes. The document is CPU-side and intact; saving it needs no GPU.
int close_after_device_loss(Shell& s, std::wstring lost) {
    if (!s.session().is_open() || !s.session().dirty()) {
        tell_in_box(g_app.hwnd, lost + L"\n\nYou have no unsaved work.", MB_ICONERROR);
        return kExitDeviceLost;
    }
    std::wstring question = lost + L"\n\nYour work is still in memory. Save the map before closing?";
    while (ask_to_save(question)) {
        const std::size_t logged = s.log.size();
        save_now(s);
        if (!s.session().dirty()) break;
        std::wstring why;
        if (s.log.size() > logged && s.log.back().level == LogLevel::Error) why = L": " + widen(s.log.back().text);
        question = lost + L"\n\nThe map was not saved" + why + L"\n\nTry again?";
    }
    return kExitDeviceLost;
}

// A real removal, not a flag: every fence then reads UINT64_MAX and every call fails as after a TDR.
void remove_device_for_test() {
    ComPtr<ID3D12Device5> device;
    if (g_app.gpu.device != nullptr && SUCCEEDED(g_app.gpu.device->QueryInterface(IID_PPV_ARGS(&device)))) device->RemoveDevice();
    else g_app.device_lost = DXGI_ERROR_DEVICE_REMOVED;
}

double ms_since_process_start();

std::wstring quoted_arg(const std::filesystem::path& path) {
    std::wstring text = path.wstring();
    while (text.size() > 3 && (text.back() == L'\\' || text.back() == L'/')) text.pop_back();   // a final \ would escape the quote
    return L" \"" + text + L"\"";
}

// D3D12 hands a process back its removed device until every reference to it is gone, and the panels, previews
// and parked uploads hold many, so a fresh device takes a fresh process: the editor autosaves, starts a new copy
// of itself on the same work and closes. Returns that editor, or null when the work could not be autosaved (the
// caller then asks to save, as before) or this editor is itself a restart that lost its device again within two
// minutes, so a GPU that keeps failing does not restart forever.
HANDLE restart_after_device_loss(Shell& s, const Launch& launch, bool during_bake, const std::filesystem::path& selftest_report) {
    if (launch.after_gpu_reset != S_OK && ms_since_process_start() < 120000.0) {
        log(s, LogLevel::Error, "The graphics device was lost again within two minutes of the last restart; not restarting again.");
        return nullptr;
    }
    if (s.renderer) s.renderer->abandon_shading();
    s.bake.reset();   // cancels and joins the stopped bake, so its GPU lock is free for the new editor
    std::filesystem::path autosave;
    if (s.session().is_open() && has_unsaved_edits(s)) {
        if (launch.gpu_reset_mutant != "stale-autosave" && !autosave_now(s).ok()) return nullptr;
        autosave = autosave_file(s);
        std::error_code ec;
        if (autosave.empty() || !std::filesystem::exists(autosave, ec)) return nullptr;
    }
    write_settings(s.settings);
    std::wstring exe(32768, L'\0');
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    if (exe.empty()) return nullptr;
    std::wstring command = L"\"" + exe + L"\" --after-gpu-reset " + widen(std::to_string(static_cast<unsigned long>(g_app.device_lost)));
    command += echo::shell::new_frame() ? L" --ui new" : L" --ui classic";   // the restarted editor resumes in this run's frame
    command += echo::shell::new_layout() ? L" --layout new" : L" --layout old";
    if (!autosave.empty()) command += L" --recover-autosave" + quoted_arg(autosave);
    if (s.session().is_open() && !s.session().project_path().empty()) command += L" --project" + quoted_arg(s.session().project_path());
    if (during_bake) {
        command += last_requested_bake().value_or(bakes::BakeQuality::Final) == bakes::BakeQuality::Final ? L" --retry-bake final"
                                                                                                         : L" --retry-bake preview";
    }
    if (!selftest_report.empty()) {
        const Settings& set = s.settings;
        command += L" --gpu-reset-report" + quoted_arg(selftest_report);
        if (!set.corpus.empty()) command += L" --corpus" + quoted_arg(set.corpus);
        if (!set.roster.empty()) command += L" --roster" + quoted_arg(set.roster);
        if (!set.names.empty()) command += L" --names" + quoted_arg(set.names);
        if (!set.level_names.empty()) command += L" --levels" + quoted_arg(set.level_names);
    }
    STARTUPINFOW        startup{sizeof startup};
    PROCESS_INFORMATION started{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &started)) {
        log(s, LogLevel::Error, "The editor could not restart itself (error " + std::to_string(GetLastError()) + ").");
        return nullptr;
    }
    CloseHandle(started.hThread);
    return started.hProcess;
}

constexpr const char* kGpuResetRename = "gpu reset rename";

bool bake_running(Shell& s) { return gpusafe::exclusive_jobs() > 0 || (s.bake && s.bake->status().progress.has_value()); }

// --selftest-gpu-reset, the first editor: once the level is open it asks for a Quick preview bake, and on the
// first frame that bake is on the GPU it renames an object (work only the restart's own autosave holds) and the
// loop removes the device.
struct GpuResetParent {
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    bool                                  requested{};
    bool                                  renamed{};
    bool                                  stale_autosave{};   // the mutant: autosave now, before the rename
    bool armed(Shell& s, std::size_t frames) {
        if (!requested) {
            if (frames < 10 || !s.session().is_open() || !bake_available(s)) return false;
            request_bake(s, bakes::BakeQuality::Preview);
            requested = true;
            std::cout << "gpu reset selftest: Quick preview bake requested at frame " << frames << "\n";
            return false;
        }
        if (renamed || !bake_running(s)) return renamed;
        if (stale_autosave && !autosave_now(s).ok()) std::cout << "gpu reset selftest: the stale autosave failed\n";
        const auto& actors = s.session().document().actors;
        for (u32 i = 0; i < actors.size() && i < s.outline.size() && !renamed; ++i) {
            const ui::ActorKind kind = s.outline[i].kind;
            if (kind == ui::ActorKind::Prop || kind == ui::ActorKind::StaticMesh) renamed = s.controller.rename_actor(actors[i].id, kGpuResetRename).ok();
        }
        std::cout << "gpu reset selftest: the bake is on the GPU; " << (renamed ? "renamed an object, removing the device" : "no object took the rename") << "\n";
        return renamed;
    }
    bool timed_out(std::size_t) const { return !renamed && std::chrono::steady_clock::now() - started > std::chrono::minutes(6); }
};

// --gpu-reset-report: the restarted editor checks what the user sees, then asks to bake again as its button does.
struct GpuResetChild {
    using Clock = std::chrono::steady_clock;
    int               failures{};
    bool              checked{};
    bool              moved{};
    bool              retried{};
    bool              done{};
    Clock::time_point deadline{};
    std::ofstream     out;
    void check(bool ok, const char* token, const std::string& what) {
        const std::string line = (ok ? std::string("PASS ") : std::string(token) + ": ") + what;
        std::cout << line << "\n";
        out << line << "\n";
        out.flush();
        failures += !ok;
    }
    void step(Shell& s, std::size_t frames, const std::filesystem::path& report) {
        if (done || frames < 30) return;
        if (!checked) {
            checked = true;
            deadline = Clock::now() + std::chrono::minutes(3);
            out.open(report, std::ios::app);
            const auto& labels = s.controller.editor_labels();
            const bool kept = s.session().is_open()
                              && std::any_of(labels.begin(), labels.end(), [](const auto& l) { return l.second == kGpuResetRename; });
            check(kept, "FAIL.gpu.reset.lost.the.edit", "the restarted editor reopens the work, the rename made during the bake included");
            check(g_gpu_reset_notice.open && g_gpu_reset_notice.retry.has_value() && g_gpu_reset_notice.recovered,
                  "FAIL.gpu.reset.no.retry", "it explains the reset and offers Try again");
            check(!device_lost() && g_app.gpu.device != nullptr && g_app.gpu.device->GetDeviceRemovedReason() == S_OK,
                  "FAIL.gpu.reset.device.still.lost", "it draws on a working device");
        }
        if (!retried) {
            // The notice keeps Bake again disabled until then, so the test presses when a user could.
            const bool ready = bake_available(s);
            if (!ready && Clock::now() < deadline) return;
            check(ready, "FAIL.gpu.reset.never.ready",
                  "the bake gets ready on the new device" + (ready ? std::string() : " (" + bake_unavailable_reason(s) + ")"));
            // A rename leaves the lighting stock, and a bake of stock lighting ends before a frame sees it run.
            if (ready && !moved) {
                moved = true;
                check(nudge_lit_prop(s, 0.25f), "FAIL.gpu.reset.no.prop", "a lightmapped prop moves 0.25 m, so Try again has lighting to bake");
                return;
            }
            bake_again_after_gpu_reset(s);
            retried = true;
            deadline = Clock::now() + std::chrono::minutes(1);
            return;
        }
        const bool baking = bake_running(s);
        if (!baking && Clock::now() < deadline) return;
        check(baking, "FAIL.gpu.reset.retry.did.not.bake",
              "Try again puts a bake on the new device"
                  + (baking ? std::string() : " (refusal \"" + g_gpu_reset_notice.refusal + "\"; status \"" + (s.bake ? s.bake->status().text : "") + "\")"));
        done = true;
        s.quit = true;
    }
};

// The first editor waits for the restarted one and passes its verdict on.
int wait_for_restarted_editor(HANDLE restarted, const std::filesystem::path& report) {
    DWORD code = 1;
    if (WaitForSingleObject(restarted, 8 * 60 * 1000) != WAIT_OBJECT_0) {
        TerminateProcess(restarted, 1);
        std::cout << "FAIL.gpu.reset.restart.hung: the restarted editor did not finish in 8 minutes\n";
    } else {
        GetExitCodeProcess(restarted, &code);
    }
    std::ifstream in(report);
    bool          reported = false;
    for (std::string line; std::getline(in, line); reported = true) std::cout << "restarted editor: " << line << "\n";
    std::cout << "gpu reset selftest: " << (code == 0 && reported ? "PASS" : "FAIL") << " (restarted editor exit " << code
              << (reported ? "" : ", no report") << ")\n";
    return code == 0 && reported ? 0 : 1;
}

// One whole frame for a bench: messages, panels, viewport render and present.
// While a bake or probe capture runs in this process the viewport draws at most 30 frames a second, so
// the bake keeps most of the GPU. Input queues meanwhile and lands on the next frame, at most 33 ms away.
void pace_frame_during_bake() {
    static std::chrono::steady_clock::time_point last_frame{};
    wait_frame_running_agent_items(nullptr, gpusafe::viewport_frame_not_before(last_frame));
    last_frame = std::chrono::steady_clock::now();
}

bool bench_frame() {
    if (!pump_messages()) return false;
    apply_pending_window_changes();
    if (device_lost()) return false;
    pace_frame_during_bake();
    { StageTimer t{"new_frame"}; new_frame(); }
    { StageTimer t{"render_frame"}; render_frame(false); }
    return !device_lost();
}

// The interactive loop's shader clock (advance_shader_clock): k_time0_x runs while the editor is in front
// and holds while it is not. The hidden desktop never puts the editor in front, so three phases state focus
// through g_app.selftest_foreground and a fourth reads the real foreground window. Each phase runs frames
// for 1.5 s and screenshots the window before and after; the PNGs are compared byte for byte.
// Points the viewport at the screen a --view-screen spec names, `metres` in front of it, once canvases have bound.
bool face_stand_in_screen(Shell& s, const std::string& spec, const std::filesystem::path& shots) {
    std::vector<std::string_view> cells;
    for (std::string_view rest = spec;;) {
        const std::size_t comma = rest.find(',');
        cells.push_back(rest.substr(0, comma));
        if (comma == std::string_view::npos) break;
        rest.remove_prefix(comma + 1);
    }
    u64         texture = 0;
    std::size_t nth = 0;
    f32         metres = 0.f;
    if (cells.size() != 3 || std::from_chars(cells[0].data(), cells[0].data() + cells[0].size(), texture, 16).ec != std::errc{}
        || std::from_chars(cells[1].data(), cells[1].data() + cells[1].size(), nth).ec != std::errc{}
        || std::from_chars(cells[2].data(), cells[2].data() + cells[2].size(), metres).ec != std::errc{} || metres == 0.f) {
        std::cout << "CLOCK FAIL: --view-screen is <texture hex>,<nth>,<metres (negative: behind)>, not \"" << spec << "\"\n";
        return false;
    }
    const render::CanvasDraw* draw = nullptr;
    for (int i = 0; i < 600 && (draw = stand_in_screen(texture, nth)) == nullptr; ++i) bench_frame();
    if (draw == nullptr) {
        std::cout << "CLOCK FAIL: no stand-in screen " << nth << " shows texture " << cells[0] << "\n";
        return false;
    }
    const render::Mat4& m = draw->world;
    const Vec3 centre{m.m[0][3], m.m[1][3], m.m[2][3]};
    const Vec3 out = render::vec3_normalize(Vec3{m.m[0][2], m.m[1][2], m.m[2][2]});
    const Vec3 forward = render::vec3_scale(out, metres > 0.f ? -1.f : 1.f);   // negative metres: from behind
    render::FlyCamera& camera = s.viewport.camera;
    camera.eye = render::vec3_add(centre, render::vec3_scale(out, metres));
    camera.yaw = std::atan2(forward.x, forward.z);
    camera.pitch = std::asin(std::clamp(forward.y, -1.f, 1.f));
    char line[256];
    std::snprintf(line, sizeof line,
                  "screen %zu of %s: %.3f x %.3f, centre (%.3f,%.3f,%.3f) facing (%.3f,%.3f,%.3f), eye (%.3f,%.3f,%.3f)\n", nth,
                  std::string(cells[0]).c_str(), draw->curve->width, draw->curve->height, centre.x, centre.y, centre.z,
                  out.x, out.y, out.z, camera.eye.x, camera.eye.y, camera.eye.z);
    std::cout << "    " << line;
    std::ofstream(shots / "view_screen.txt") << line;
    g_app.viewport_dirty = true;
    for (int i = 0; i < 5; ++i) bench_frame();
    int quads_here = 0, drawn_here = 0;
    if (const render::CanvasBind* bind = render::canvas_bind_of(*s.renderer))
        for (const render::CanvasWorldQuad& q : bind->world_quads())
            if (render::vec3_length(render::vec3_sub(q.corners[0], centre)) < draw->curve->width + draw->curve->height) {
                ++quads_here;
                drawn_here += q.drawn ? 1 : 0;
            }
    // The same pose with the canvas pass off: the pixels that change are the ones the screens drew.
    const auto capture = [&](const char* file) {
        g_app.capture_path = shots / file;
        g_app.capture_pixels = {};
        g_app.viewport_dirty = true;
        bench_frame();
        return g_app.capture_pixels;
    };
    const render::CapturedFrame with_ui = capture("screen_on.png");
    s.renderer->set_game_ui(false);
    const render::CapturedFrame without_ui = capture("screen_off.png");
    s.renderer->set_game_ui(game_ui_on(s));
    g_app.viewport_dirty = true;
    long changed = 0;
    u32  x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;
    if (with_ui.rgba.size() == without_ui.rgba.size())
        for (u32 y = 0; y < with_ui.height; ++y)
            for (u32 x = 0; x < with_ui.width; ++x) {
                const std::size_t p = (static_cast<std::size_t>(y) * with_ui.width + x) * 4;
                if (std::memcmp(&with_ui.rgba[p], &without_ui.rgba[p], 3) == 0) continue;
                ++changed;
                x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
            }
    std::snprintf(line, sizeof line, "game_ui %d, quads at the screen %d, drawn %d; canvas pixels %ld in (%u,%u)-(%u,%u)\n",
                  s.settings.game_ui ? 1 : 0, quads_here, drawn_here, changed, x0, y0, x1, y1);
    std::cout << "    " << line;
    std::ofstream(shots / "view_screen.txt", std::ios::app) << line;
    return true;
}

int run_viewport_clock_selftest(const std::filesystem::path& shots, const std::string& view_pose,
                                const std::string& view_screen, bool hide_markers) {
    Shell& s = g_app.shell;
    if (!s.session().is_open()) {
        std::cout << "CLOCK FAIL: no level open (pass --level and --corpus)\n";
        return 2;
    }
    if (!view_pose.empty()) {
        const Result<ui::CapturePose> pose = ui::parse_pose_csv(view_pose);
        if (!pose.ok()) {
            std::cout << "CLOCK FAIL: --view-pose is px,py,pz,qx,qy,qz,qw,fovy, not \"" << view_pose << "\"\n";
            return 2;
        }
        s.viewport.camera = ui::camera_from_pose(pose.value()).camera;
    }
    // The viewport shares its dock with the Graph panel and only a shown viewport renders. Its window
    // exists once a frame has drawn it; the dock then selects the tab of the focused window.
    for (int i = 0; i < 3; ++i) bench_frame();
    kit::SetWindowFocus(kit::label("###Viewport"));
    for (int i = 0; i < 3; ++i) bench_frame();
    // A run-local switch: restored before returning, so the user's saved layers never see it.
    const u32 saved_layers = s.settings.view_layers;
    if (hide_markers) s.settings.view_layers &= ~render::kViewMarkers;
    struct RestoreLayers {
        Shell& s;
        u32    layers;
        ~RestoreLayers() { s.settings.view_layers = layers; }
    } restore_layers{s, saved_layers};
    std::filesystem::create_directories(shots);
    if (!view_screen.empty() && !face_stand_in_screen(s, view_screen, shots)) return 2;
    g_app.animate_viewport = true;
    std::printf("    window %s, viewport %s, renderer %s\n", IsIconic(g_app.hwnd) ? "minimised" : "restored",
                s.viewport.visible ? "visible" : "hidden", s.renderer ? "up" : "missing");
    int failures = 0;
    const auto expect = [&](bool ok, const std::string& what) {
        std::cout << (ok ? "  [PASS] " : "  [FAIL] ") << what << "\n";
        failures += ok ? 0 : 1;
    };
    // Gauss's ring flipbook (draw 326, bp_592BE1D9E465AA27): cell f0 = floor(k_time0_x * 4 + 8).
    const auto ring_frame = [](double seconds) { return static_cast<long long>(std::floor(seconds * 4.0 + 8.0)); };
    // The viewport panel's pixels only: the Content panel's thumbnails keep loading meanwhile.
    const auto shot = [](const std::filesystem::path& file) {
        g_app.capture_path = file;
        g_app.capture_pixels = {};
        bench_frame();
        std::vector<u8> pixels;
        const ImGuiWindow* panel = ImGui::FindWindowByName("###Viewport");
        const render::CapturedFrame& frame = g_app.capture_pixels;
        if (panel == nullptr || frame.rgba.empty()) return pixels;
        const auto clamp_x = [&](float x) { return std::clamp(static_cast<int>(x), 0, static_cast<int>(frame.width)); };
        const auto clamp_y = [&](float y) { return std::clamp(static_cast<int>(y), 0, static_cast<int>(frame.height)); };
        const int x0 = clamp_x(panel->InnerRect.Min.x), x1 = clamp_x(panel->InnerRect.Max.x);
        const int y0 = clamp_y(panel->InnerRect.Min.y), y1 = clamp_y(panel->InnerRect.Max.y);
        for (int y = y0; y < y1; ++y) {
            const u8* row = frame.rgba.data() + (static_cast<std::size_t>(y) * frame.width + x0) * 4;
            pixels.insert(pixels.end(), row, row + static_cast<std::size_t>(x1 - x0) * 4);
        }
        return pixels;
    };
    struct Phase { double advanced, wall; long long first_frame, last_frame; bool image_changed; };
    const auto run_phase = [&](std::optional<bool> foreground, const std::string& name) {
        g_app.selftest_foreground = foreground;
        for (int i = 0; i < 5; ++i) bench_frame();
        const auto start = std::chrono::steady_clock::now();
        const std::vector<u8> first = shot(shots / (name + "_first.png"));
        const double first_seconds = g_app.shader_seconds;
        for (std::size_t frame = 1; std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500); ++frame) {
            bench_frame();
            if (frame % 20 == 0) std::printf("    %-9s frame %3zu  k_time0_x %.3f s\n", name.c_str(), frame, g_app.shader_seconds);
        }
        const std::vector<u8> last = shot(shots / (name + "_last.png"));
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const Phase phase{g_app.shader_seconds - first_seconds, wall, ring_frame(first_seconds), ring_frame(g_app.shader_seconds),
                          first.empty() || last.empty() || first != last};
        std::printf("    %-9s clock advanced %.3f s in %.3f s, ring frame %lld -> %lld, viewport pixels %s (%zu / %zu bytes)\n", name.c_str(),
                    phase.advanced, phase.wall, phase.first_frame, phase.last_frame, phase.image_changed ? "changed" : "identical",
                    first.size(), last.size());
        return phase;
    };
    const Phase focused = run_phase(true, "focused");
    const Phase away = run_phase(false, "unfocused");
    const Phase back = run_phase(true, "refocused");
    SetForegroundWindow(g_app.hwnd);
    const bool os_front = GetForegroundWindow() == g_app.hwnd;
    const Phase real = run_phase(std::nullopt, "real");
    g_app.selftest_foreground.reset();
    std::printf("    real      foreground: %s\n", os_front ? "the editor" : "another window");
    expect(focused.advanced > 1.0 && back.advanced > 1.0, "the clock runs while the editor is in front (> 1 s of 1.5 s)");
    expect(back.advanced <= back.wall, "refocused, the clock resumes without counting the 1.5 s spent unfocused");
    expect(focused.last_frame > focused.first_frame && back.last_frame > back.first_frame,
           "the ring flipbook steps to a later cell while the editor is in front");
    expect(focused.image_changed && back.image_changed, "the viewport animates while the editor is in front");
    expect(away.advanced == 0.0 && away.first_frame == away.last_frame, "the clock and the flipbook cell hold while it is not");
    expect(!away.image_changed, "the viewport is still while the editor is not in front");
    expect((real.advanced > 0.0) == os_front, "on the real foreground window the clock runs exactly when the editor is in front");
    std::cout << "viewport clock selftest: " << (failures == 0 ? "PASS" : "FAIL") << " (" << failures << " failure(s))\n";
    return failures == 0 ? 0 : 1;
}

double ms_since_process_start() {
    FILETIME created{}, exited{}, kernel{}, user{}, now{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    GetSystemTimePreciseAsFileTime(&now);
    const auto ticks = [](FILETIME t) { return (static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return static_cast<double>(ticks(now) - ticks(created)) / 1e4;
}

double median_of(std::vector<double> samples) {
    if (samples.empty()) return 0.0;
    std::ranges::nth_element(samples, samples.begin() + samples.size() / 2);
    return samples[samples.size() / 2];
}

// --bench-off: switches features off for the timed frames, so a regression can be pinned to one of them.
bool apply_bench_off(Shell& s, const std::string& list) {
    std::size_t start = 0;
    while (start < list.size()) {
        const std::size_t comma = std::min(list.find(',', start), list.size());
        const std::string name = list.substr(start, comma - start);
        start = comma + 1;
        if (name == "game_ui") s.settings.game_ui = false;
        else if (name == "markers") s.settings.view_layers &= ~render::kViewMarkers;
        else if (name == "icons") s.settings.gizmo_categories = 0;
        else if (name == "layers") {
            for (std::size_t i = 0; i < s.session().layers().size(); ++i) s.session().set_layer_visible(i, false);
        } else {
            std::cout << "BENCH B1 FAIL: --bench-off knows game_ui, layers, markers and icons, not \"" << name << "\"\n";
            return false;
        }
    }
    return true;
}

// The level's row of a baseline file (level<TAB>median_ms<TAB>p95_ms, # comments). A run fails when its median
// is more than 50% (and 2 ms) over the recorded one: the slack absorbs run-to-run noise on a shared machine, while
// the regressions it guards against (a per-draw read of upload memory cost 20x) are far larger.
int check_bench_baseline(const std::filesystem::path& file, const std::string& level, double median) {
    std::ifstream in(file);
    if (!in) {
        std::cout << "BENCH B1 FAIL: the baseline " << echo::path_utf8(file.filename()) << " could not be read\n";
        return 1;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream row(line);
        std::string        name;
        double             recorded = 0.0;
        if (!std::getline(row, name, '\t') || name != level || !(row >> recorded)) continue;
        const double limit = std::max(recorded * 1.5, recorded + 2.0);
        const bool   ok = median <= limit;
        std::printf("BENCH B1 baseline %s: median %.2f ms, recorded %.2f ms, limit %.2f ms: %s\n", level.c_str(), median, recorded,
                    limit, ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
    std::cout << "BENCH B1 FAIL: the baseline has no row for " << level << "\n";
    return 1;
}

int run_ui_bench(std::size_t frames, bool bake, const std::string& level, const std::string& off,
                 const std::filesystem::path& baseline) {
    Shell& s = g_app.shell;
    if (!s.session().is_open()) {
        std::cout << "BENCH B1 FAIL: no level open (pass --level and --corpus)\n";
        for (const LogLine& line : s.log) std::cout << "  " << line.text << "\n";
        return 2;
    }
    // The family layers load on a worker; the timed frames draw them, as a user's session does once they land.
    const auto layers_deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
    while (s.session().layer_load_in_flight() && std::chrono::steady_clock::now() < layers_deadline && bench_frame()) {}
    if (s.session().layer_load_in_flight()) {
        std::cout << "BENCH B1 FAIL: the level's layers were still loading after 3 minutes\n";
        return 2;
    }
    std::size_t layer_actors = 0;
    for (const ui::LevelLayer& layer : s.session().layers()) layer_actors += layer.doc ? layer.doc->actors.size() : 0;
    if (!apply_bench_off(s, off)) return 2;
    s.reset_layout = true;
    constexpr std::size_t kWarmup = 30;
    std::vector<double>   samples;
    samples.reserve(frames);
    // Cold-start marks, from process creation: the level is open now, then its first frame is drawn.
    const double level_open_ms = ms_since_process_start();
    double first_frame_ms = 0.0;
    double shaded_ms = 0.0;
    std::size_t renders_at_warmup = 0;
    std::vector<double> ui_ms, submit_ms, renderer_cpu_ms, renderer_gpu_ms, gizmo_ms;
    for (std::vector<double>* v : {&ui_ms, &submit_ms, &renderer_cpu_ms, &renderer_gpu_ms, &gizmo_ms}) v->reserve(frames);
    auto last = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < frames + kWarmup && !s.quit && pump_messages() && !device_lost(); ++i) {
        apply_pending_window_changes();
        if (device_lost()) break;
        const auto frame_start = std::chrono::steady_clock::now();
        new_frame();
        const auto panels_done = std::chrono::steady_clock::now();
        render::CameraInput turn;
        turn.yaw_delta = 0.01f;
        render::apply(s.viewport.camera, turn);
        g_app.viewport_dirty = true;   // B1 times scene frames, so the scene draws every frame, dirty or not
        render_frame(false);
        if (i >= kWarmup) {
            const render::PreviewStats& frame_stats = s.renderer->stats();
            ui_ms.push_back(std::chrono::duration<double, std::milli>(panels_done - frame_start).count());
            submit_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - panels_done).count());
            renderer_cpu_ms.push_back(frame_stats.cpu_ms);
            renderer_gpu_ms.push_back(frame_stats.gpu_ms);
            gizmo_ms.push_back(gizmo_frame_stats().cpu_ms);
        }
        if (i == 0) first_frame_ms = ms_since_process_start();
        // The layout reset docks the Graph panel over the viewport, and a hidden viewport draws nothing.
        if (i == 0) kit::SetWindowFocus(kit::label("###Viewport"));
        if (shaded_ms == 0.0 && !s.renderer->stats().stand_in_frame) shaded_ms = ms_since_process_start();
        const auto now = std::chrono::steady_clock::now();
        if (i + 1 == kWarmup) renders_at_warmup = g_app.viewport_renders;
        if (i >= kWarmup) samples.push_back(std::chrono::duration<double, std::milli>(now - last).count());
        last = now;
    }
    wait_gpu_idle();
    if (device_lost()) {
        std::cout << "BENCH B1 FAIL: the graphics device was lost (" << gpusafe::device_lost_name(g_app.device_lost) << ")\n";
        return 2;
    }
    if (samples.empty()) return 2;
    std::sort(samples.begin(), samples.end());
    const std::size_t scene_frames = g_app.viewport_renders - renders_at_warmup;
    const double median = samples[samples.size() / 2];
    const double p95 = samples[std::min(samples.size() - 1, samples.size() * 95 / 100)];
    const render::PreviewStats& stats = s.renderer->stats();
    const render::MeshScene&    mesh = s.renderer->mesh_scene();
    std::printf("BENCH B1 median=%.2f p95=%.2f counters=frames=%zu,scene_frames=%zu,viewport=%ux%u,window=%dx%d,"
                "renderer_cpu_ms=%.2f,renderer_gpu_ms=%.2f,triangles=%llu,triangles_static=%llu,"
                "triangles_actor=%llu,level=%s\n",
                median, p95, samples.size(), scene_frames, g_app.gpu.viewport_width, g_app.gpu.viewport_height,
                static_cast<int>(ImGui::GetIO().DisplaySize.x), static_cast<int>(ImGui::GetIO().DisplaySize.y),
                stats.cpu_ms, stats.gpu_ms, static_cast<unsigned long long>(triangles_drawn(s)),
                static_cast<unsigned long long>(mesh.triangles_drawn),
                static_cast<unsigned long long>(mesh.dyn_triangles_drawn), level_title(s).c_str());
    // Per pass, medians over the timed frames: panels = the ImGui frame (every panel and the gizmo overlay),
    // submit = viewport render plus ImGui draw and Present; renderer cpu/gpu are the scene's own share of it.
    std::printf("BENCH B1 passes panels_ms=%.2f gizmo_overlay_ms=%.2f submit_ms=%.2f renderer_cpu_ms=%.2f renderer_gpu_ms=%.2f "
                "draws=%u instances=%u mesh_batches=%u layers=%zu layer_actors=%zu off=%s\n",
                median_of(ui_ms), median_of(gizmo_ms), median_of(submit_ms), median_of(renderer_cpu_ms), median_of(renderer_gpu_ms),
                stats.draws, stats.instances, stats.mesh_batches, s.session().layers().size(), layer_actors,
                off.empty() ? "none" : off.c_str());
    if (!baseline.empty()) {
        if (const int verdict = check_bench_baseline(baseline, level, median); verdict != 0) return verdict;
    }
    // Bake Lighting is refused while the level is checked or the bake prewarms, so wait until it is offered,
    // then keep drawing for ECHO_BENCH_BAKE_TAIL_S (default 0) so the exit lands at a chosen point of the running bake.
    // ECHO_BENCH_BAKE_MOVE_M first moves a lightmapped prop, so the bake is a real Final bake that stores.
    if (bake) {
        char tail_env[16]{};
        const DWORD tail_len = GetEnvironmentVariableA("ECHO_BENCH_BAKE_TAIL_S", tail_env, sizeof tail_env);
        const double tail_s = tail_len > 0 && tail_len < sizeof tail_env ? std::strtod(tail_env, nullptr) : 0.0;
        char move_env[16]{};
        const DWORD move_len = GetEnvironmentVariableA("ECHO_BENCH_BAKE_MOVE_M", move_env, sizeof move_env);
        const float move_m = move_len > 0 && move_len < sizeof move_env ? std::strtof(move_env, nullptr) : 0.f;
        bool moved = move_m == 0.f;
        const auto bake_wait_start = std::chrono::steady_clock::now();
        const auto waited_s = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - bake_wait_start).count(); };
        bool started = false;
        double started_at_s = 0.0;
        while (!s.quit && pump_messages() && !device_lost() && waited_s() < 180.0 && (!started || waited_s() < started_at_s + tail_s)) {
            apply_pending_window_changes();
            new_frame();
            render_frame(false);
            if (!started && command_enabled(s, Command::BakeLighting)) {
                if (!moved) {
                    moved = true;
                    const bool ok = nudge_lit_prop(s, move_m);
                    std::printf("BENCH BAKE moved=%d m=%.2f after_s=%.1f\n", ok ? 1 : 0, move_m, waited_s());
                    if (!ok) break;
                    continue;
                }
                if (move_m != 0.f && !s.bake->status().stale.lighting_stale) continue;
                run_command(s, Command::BakeLighting);
                started = s.bake->status().badge == ui::LightingBadge::Baking;
                started_at_s = waited_s();
                std::printf("BENCH BAKE started=%d after_s=%.1f status=%s\n", started ? 1 : 0, started_at_s,
                            s.bake->status().text.c_str());
                if (!started) break;
            }
        }
    }
    std::printf("BENCH COLD level_open_ms=%.0f first_frame_ms=%.0f shaded_ms=%.0f bench_end_ms=%.0f\n", level_open_ms,
                first_frame_ms, shaded_ms, ms_since_process_start());
    if (bake) {
        std::printf("BENCH BAKE running_at_exit=%d quit=%d status=%s\n", s.bake->status().badge == ui::LightingBadge::Baking ? 1 : 0,
                    s.quit ? 1 : 0, s.bake->status().text.c_str());
        for (const LogLine& line : s.log) {
            if (line.text.find("ake") != std::string::npos) std::printf("  log: %s\n", line.text.c_str());
        }
    }
    std::printf("UI_TEXT missing=%zu", missing_ui_text().size());
    for (const std::string& key : missing_ui_text()) std::printf(" %s", key.c_str());
    std::printf("\n");
    if (scene_frames != samples.size())
        std::printf("BENCH B1 FAIL: the scene was drawn on %zu of %zu timed frames\n", scene_frames, samples.size());
    const bool pass = median <= 16.6 && p95 <= 25.0 && scene_frames == samples.size();
    std::printf("BENCH B1 %s (budget median<=16.6 p95<=25, the scene drawn every frame)\n", pass ? "PASS" : "FAIL");
    std::fflush(stdout);
    return pass ? 0 : 1;
}
std::string launch_mutant(const Launch& launch, std::string_view name) {
    for (const auto& [mutant, value] : launch.mutants) {
        if (mutant == name) return value;
    }
    return {};
}

// Texture conversions (Quest import, texture import, export) encode BC6H and BC7 on this adapter; the reference
// keeps the device alive for a conversion still running at teardown.
void install_bc_encoder(Shell& s) {
    codecs::set_preferred_bc_encoder([device = ComPtr<ID3D12Device>(s.renderer->device())]() -> std::unique_ptr<codecs::BcEncoder> {
        Result<std::unique_ptr<codecs::BcEncoder>> made = render::make_gpu_bc_encoder(device.Get());
        return made.ok() ? std::move(made.value()) : nullptr;
    });
}

void init_imgui_dx12() {
    ImGui_ImplDX12_Init(g_app.gpu.device, kFrames, kBackBufferFormat, g_app.gpu.srv_heap.Get(), srv_cpu(kSrvFont), srv_gpu(kSrvFont));
    g_app.imgui_dx12_live = true;
}

// Everything the shell made on the device. A removed device completes every fence at once; a hung one is waited
// out for kFenceStallMs.
void release_app_gpu() {
    Gpu& gpu = g_app.gpu;
    if (gpu.fence && gpu.queue) wait_gpu_idle();
    if (g_app.imgui_dx12_live) ImGui_ImplDX12_Shutdown();
    g_app.imgui_dx12_live = false;
    g_app.thumb_atlas.Reset();
    g_app.thumb_upload.Reset();
    g_app.thumb_allocator.Reset();
    g_app.thumb_list.Reset();
    g_app.thumb_fence = 0;
    g_app.preview_pages.clear();
    g_app.preview_upload.Reset();
    g_app.preview_mapped = nullptr;
    g_app.preview_staging = {};
    g_app.preview_turn = 0;
    gpu.viewport_texture.Reset();
    gpu.viewport_width = gpu.viewport_height = 0;
    g_app.shell.viewport.texture = {};
    for (ComPtr<ID3D12Resource>& buffer : gpu.back_buffers) buffer.Reset();
    gpu.swapchain.Reset();
    if (gpu.swapchain_waitable != nullptr) CloseHandle(gpu.swapchain_waitable);
    gpu.swapchain_waitable = nullptr;
    gpu.list.Reset();
    for (FrameContext& frame : gpu.frames) frame = {};
    gpu.fence.Reset();
    gpu.fence_last = 0;
    if (gpu.fence_event != nullptr) CloseHandle(gpu.fence_event);
    gpu.fence_event = nullptr;
    gpu.rtv_heap.Reset();
    gpu.srv_heap.Reset();
    gpu.device = nullptr;
    gpu.queue = nullptr;
}

// The thumbnail tiles and Content previews the panels uploaded, back on the new device from their CPU copies.
void restore_uploaded_pictures() {
    g_app.restoring_pictures = true;
    if (!g_app.thumb_shadow.empty() && thumbnail_atlas().texture != ImTextureID{}) {
        for (u32 tile = 0; tile < g_app.thumb_shadow.size(); ++tile) {
            if (!g_app.thumb_shadow[tile].empty()) upload_thumbnail(tile, g_app.thumb_shadow[tile]);
        }
    }
    const u32 slots = static_cast<u32>(g_app.preview_written.size());
    if (slots > 0 && reserve_preview_slots(slots)) {
        std::vector<PreviewUpload> batch;
        for (u32 slot = 0; slot < slots; ++slot) {
            if (g_app.preview_written[slot]) batch.push_back({slot, g_app.preview_shadow.data() + std::size_t{slot} * kPreviewBytes});
            if (batch.size() == kPreviewUploadBatch || (slot + 1 == slots && !batch.empty())) {
                upload_previews(batch);
                batch.clear();
            }
        }
    }
    g_app.restoring_pictures = false;
}

// W6-RENDER (ER-29): a lost device is rebuilt in place. Two failed rebuilds within 60 s move the view to WARP. A loss
// that keeps coming back (kRebuildsBeforeGivingUp within two minutes), one on WARP, or a failed WARP rebuild gives up:
// the editor autosaves and closes with a plain message, and does not restart into the same failing driver.
struct GpuRecovery {
    using Clock = std::chrono::steady_clock;
    std::vector<Clock::time_point> failures;   // failed rebuilds
    std::vector<Clock::time_point> rebuilds;   // completed ones
    Clock::time_point              retry_at{};
    bool                           on_warp{};
    bool                           gave_up{};
    std::size_t                    forced_failures{};   // --selftest-gpu-rebuild warp: attempts that fail as a refused device would
    bool                           renderer_only{};     // --rnd-mutant renderer-only: the shell's half of the chain is skipped
};
GpuRecovery          g_recovery;
constexpr std::size_t kRebuildsBeforeGivingUp = 3;

enum class GpuState : u8 { Running, Waiting, GaveUp };

bool rebuild_gpu_chain(Shell& s, const char* where, bool warp) {
    if (!s.renderer) return false;
    s.renderer->abandon_shading();
    codecs::set_preferred_bc_encoder({});   // its closure holds the old device
    render::release_gpu_bc_device();
    if (!g_app.capture_path.empty()) {
        g_app.capture_status = Status({Diagnostic{Severity::Blocking, "RND.CAPTURE.LOST",
                                                  "The graphics driver restarted while the screenshot was taken. Try again.", {}}});
        g_app.capture_path.clear();
    }
    release_app_gpu();
    const Status rebuilt = render::rebuild_preview_device(*s.renderer, {.clear_colour = linear_rgba(tok::empty_sky), .warp = warp});
    std::string  error;
    // D3D12 hands back the removed device while anything still holds it (a Content preview mid-draw, a conversion):
    // that attempt counts as failed and the next one, or WARP, follows.
    bool ok = rebuilt.ok() && s.renderer->device() != nullptr && s.renderer->device()->GetDeviceRemovedReason() == S_OK;
    if (!ok) error = rebuilt.ok() ? "the driver handed back the removed device" : rebuilt.diagnostics().front().message;
    if (ok && g_recovery.forced_failures > 0) {
        --g_recovery.forced_failures;
        ok = false;
        error = "the self-test refused this device";
    }
    if (ok && !g_recovery.renderer_only) {
        ok = create_gpu(g_app.hwnd, error);
        if (ok) {
            // Ending the DX12 half also cleared what the Win32 half keeps on the main window; the next frame reads it.
            ImGui_ImplWin32_Shutdown();
            ImGui_ImplWin32_Init(g_app.hwnd);
            init_imgui_dx12();
        }
    }
    log(s, LogLevel::Info, std::string("Detail: rebuilding the graphics chain for ") + where + (warp ? " on WARP" : "") + ": "
                               + (ok ? "done on " + std::string(s.renderer->adapter_name()) : "failed, " + error) + ".");
    if (!ok) return false;
    install_bc_encoder(s);
    install_producer_context(s);
    restore_uploaded_pictures();
    g_app.device_lost = S_OK;
    gpusafe::clear_device_lost();
    if (s.session().is_open()) rebuild_scene(s);
    s.renderer->set_selection(s.controller.selection().actors());
    g_app.viewport_dirty = true;
    render::bump_gpu_generation();
    return true;
}

GpuState recover_gpu(Shell& s) {
    const auto now = GpuRecovery::Clock::now();
    if (now < g_recovery.retry_at) return GpuState::Waiting;
    if (g_recovery.failures.empty()) {
        log(s, LogLevel::Info, std::string("Detail: the graphics device was lost (")
                                   + gpusafe::device_lost_name(g_app.device_lost) + ").");
        g_gpu_debug.device_lost(g_app.gpu.device, g_app.device_lost);
    }
    std::erase_if(g_recovery.rebuilds, [now](auto at) { return now - at > std::chrono::minutes(2); });
    std::erase_if(g_recovery.failures, [now](auto at) { return now - at > std::chrono::seconds(60); });
    if (g_recovery.on_warp || g_recovery.rebuilds.size() >= kRebuildsBeforeGivingUp) {
        g_recovery.gave_up = true;
        return GpuState::GaveUp;
    }
    const bool warp = g_recovery.failures.size() >= 2;
    if (rebuild_gpu_chain(s, "the viewport", warp)) {
        g_recovery.rebuilds.push_back(now);
        g_recovery.failures.clear();
        g_recovery.on_warp = warp;
        if (warp) log(s, LogLevel::Warning, "The view is using a slow software renderer until you restart the editor.");
        else log(s, LogLevel::Info, render::recovery_text(*render::recovery_of("RND.DEVICE.REMOVED")));
        return GpuState::Running;
    }
    if (warp) {
        g_recovery.gave_up = true;
        return GpuState::GaveUp;
    }
    g_recovery.failures.push_back(now);
    g_recovery.retry_at = now + (g_recovery.failures.size() >= 2 ? std::chrono::seconds(0) : std::chrono::seconds(1));
    return GpuState::Waiting;
}

// --selftest-gpu-rebuild: the device is removed for real at frame 10; ten frames after the rebuild the window must be
// presenting through the new swapchain with ImGui drawing, and the document must be the one from before.
struct GpuRebuildCheck {
    std::string mode;   // removed | warp
    bool        failed{};
    bool        removed{};
    std::size_t removed_at{};
    u64         revision{};
    bool        unsaved{};
    u64         generation{};

    std::string_view check_name() const { return mode == "warp" ? "rnd.warp.after_two" : "rnd.device_removed.rebuilds"; }

    bool fail(std::string_view why) {
        std::cout << "FAIL." << check_name() << ": " << why << "\n";
        failed = true;
        return true;
    }

    // True once the check has its verdict.
    bool step(Shell& s, std::size_t frame) {
        if (!removed) {
            if (frame < 10) return false;
            removed = true;
            removed_at = frame;
            revision = s.controller.edit_revision();
            unsaved = has_unsaved_edits(s);
            generation = render::gpu_generation();
            if (mode == "warp") g_recovery.forced_failures = 2;
            remove_device_for_test();
            return false;
        }
        if (frame < removed_at + 10) return frame > removed_at + 600 && fail("no rebuilt frame within 600 frames");
        const ImDrawData* drawn = ImGui::GetDrawData();
        if (render::gpu_generation() != generation + 1) return fail("gpu_generation() did not rise by exactly one");
        if (g_app.last_present != S_OK || g_app.gpu.swapchain == nullptr) return fail("the window does not present through a new swapchain");
        if (g_app.gpu.device == nullptr || g_app.gpu.device->GetDeviceRemovedReason() != S_OK) return fail("the view still draws on the removed device");
        if (drawn == nullptr || drawn->CmdListsCount == 0) return fail("ImGui drew nothing after the rebuild");
        if (s.controller.edit_revision() != revision || has_unsaved_edits(s) != unsaved) return fail("the document changed across the rebuild");
        const bool on_warp = s.renderer->adapter_name().find("WARP") != std::string_view::npos;
        if (mode == "warp" && !on_warp) return fail("two failed rebuilds did not move the view to WARP");
        const bool warned = std::any_of(s.log.begin(), s.log.end(), [](const auto& line) {
            return line.level == LogLevel::Warning && line.text.find("slow software renderer") != std::string::npos;
        });
        if (mode == "warp" && !warned) return fail("no Warning says the view is on the software renderer");
        std::cout << "PASS " << check_name() << " (adapter " << s.renderer->adapter_name() << ", generation " << render::gpu_generation() << ")\n";
        return true;
    }
};

int run(HINSTANCE instance) {
    // Beside a build that keeps every processor busy, the window's thread otherwise waits seconds for its turn.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    ui::set_display_source([] {
        Shell& s = g_app.shell;
        return ui::DisplayRefs{&s.controller.session().names(), &s.controller.document()};
    });
    foundation::set_id_namer(ui::app_id_name);
    ui::use_user_game_numbers();
    // A worker launched from the main thread takes these through ScopedIdNamer::current() (FWR-140). The snapshot
    // walks the whole level, so it is kept until a shown name may change: callers may ask every frame.
    foundation::set_main_thread_namer_sources([] {
        struct TakenFor {
            const model::Document* document{};
            const ui::NameTable*   names{};   // the cached game source holds this table, so its address stays unique
            u64                    shown_revision{};
            bool operator==(const TakenFor&) const = default;
        };
        static std::optional<TakenFor>    taken_for;
        static foundation::IdNamerSources taken;
        const ui::EditorSession& session = g_app.shell.controller.session();
        const TakenFor           now{&session.document(), session.names_shared().get(), g_app.shell.shown_revision()};
        if (taken_for != now) {
            taken = foundation::IdNamerSources{ui::snapshot_id_names(session.document(), session.names()),
                                               ui::game_name_source(session.names_shared())};
            taken_for = now;
        }
        return taken;
    });
    const auto started = std::chrono::steady_clock::now();
    auto       phase_start = started;
    std::string startup;   // where the launch spent its time, for the console: a cold start is slow
    const auto  mark = [&](const char* phase) {
        const auto now = std::chrono::steady_clock::now();
        startup += (startup.empty() ? "" : ", ") + std::string(phase) + " "
                   + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - phase_start).count()) + " ms";
        phase_start = now;
    };
    int                      argc = 0;
    LPWSTR*                  argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(narrow(argv[i]));
    LocalFree(argv);
    open_log_file();
    if (gpusafe::gpu_debug_requested(args)) {
        const std::filesystem::path app_data = app_data_root();
        if (!app_data.empty()) g_gpu_debug.open(gpusafe::gpu_debug_log_path(app_data, std::time(nullptr)), "EchoConstruct " ECHO_VERSION);
    }
    if (std::ranges::any_of(args, [](const std::string& a) { return a.starts_with("--selftest") || a.ends_with("-selftest"); })) {
        dist::forbid_game_launch();
    }
    bool own_clipboard = on_hidden_desktop();
    if (own_clipboard) use_own_clipboard();

    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_app.exe_dir = std::filesystem::path(exe).parent_path();
    if (std::find(args.begin(), args.end(), "--portable-selftest") != args.end()) {
        bind_console();
        Settings settings;
        read_settings(settings);
        return run_portable_selftest(g_app.exe_dir, settings.corpus, std::cout);
    }

    // Before any window: Auto types get their automatic inspector sections from this table (B1b ships it).
    if (const std::filesystem::path table = dist::registry_dir() / "component_editability.tsv"; std::filesystem::exists(table)) {
        ui::inspect::load_editability_table(table);
    }
    if (std::find(args.begin(), args.end(), "--selftest-inspect-coverage") != args.end()) {
        bind_console();
        const std::filesystem::path census = dist::registry_dir() / "component_census.tsv";
        if (ui::inspect::write_inspect_coverage(census, std::cout).ok()) {
            std::cout << "PASS  inspect coverage over " << echo::path_utf8(census) << "\n";
            return 0;
        }
        std::cout << "FAIL  inspect coverage: the component census cannot be read: " << echo::path_utf8(census) << "\n";
        return 1;
    }
    if (std::find(args.begin(), args.end(), "--data-paths") != args.end()) {
        bind_console();
        return print_data_paths(std::cout);
    }
    if (const std::optional<ui::CaptureCommand> capture = ui::parse_capture(args)) {
        bind_console();
        use_own_clipboard();
        return ui::run_capture(*capture, std::cout);
    }
    const bool drag_bench = std::adjacent_find(args.begin(), args.end(), [](const std::string& a, const std::string& b) {
                                return a == "--bench" && (b == "drag" || b == "graph" || b == "stutter");
                            }) != args.end();
    if (const std::optional<ui::HeadlessCommand> headless = ui::parse_headless(args); headless && !drag_bench) {
        bind_console();
        use_own_clipboard();
        return ui::run_headless(*headless, std::cout);
    }

    Shell& s = g_app.shell;
    Launch launch = parse_launch(args, s.settings);
    if (!launch.error.empty()) {
        bind_console();
        std::cerr << "echo_editor: " << launch.error << "\n";
        return 2;
    }
    const bool selftest = launch.first_run_selftest || launch.blank_bake_selftest || launch.new_map_selftest || launch.drag_lights_selftest
                          || launch.screens_selftest || launch.registered_selftest != nullptr;   // window hidden
    const bool benching = launch.bench_frames != 0 || launch.bench_drag || launch.bench_stutter || selftest || launch.clock_selftest
                          || !launch.gpu_rebuild_selftest.empty();
    if (benching) install_noninteractive_prompts();
    // The GPU-reset selftest runs both editors as a user's runs, per-job GPU lock included: the restarted
    // editor's bake takes the lock while the first editor still waits for it to finish.
    const bool gpu_reset_test = launch.gpu_reset_selftest || !launch.gpu_reset_report.empty();
    if (benching || gpu_reset_test) {
        bind_console();
        own_clipboard = true;
    }
    if (!launch.layout_asked && !benching && !gpu_reset_test) launch.new_layout = true;
    // Tests and benches hold the GPU lock from their first device; a user's editor only per heavy job.
    if (!benching) gpusafe::mark_interactive_process();
    gpusafe::enable_dred();   // before the viewport's device: DRED applies only to devices created after it
    if (g_gpu_debug.is_open()) g_gpu_debug.enable_debug_layer();
    // Every selftest/bench run reads and writes its own settings, play-settings and recovery files
    // under a per-process scratch root, deleted on exit -- it neither starts from a real user's
    // settings (a fresh-profile test must see no game data) nor reaches them (Save, Open, Play
    // export options, an autosave). What it needs comes from its flags. run_menu_selftest
    // additionally narrows its OWN recovery folder for its finer-grained checks.
    std::filesystem::path bench_scratch;
    if (benching || gpu_reset_test) {
        bench_scratch = std::filesystem::temp_directory_path() /
                        ("echo_editor_bench_" + std::to_string(GetCurrentProcessId()));
        std::error_code ec;
        std::filesystem::remove_all(bench_scratch, ec);
        std::filesystem::create_directories(bench_scratch, ec);
        set_settings_root(bench_scratch);
        set_recovery_folder(bench_scratch / "recovery");
    }
    for (const auto& [name, value] : launch.mutants) {
        if (name == "frame") g_frame_mutant = value;
    }
    if (g_frame_mutant == "default-classic") s.settings.ui_frame = UiFrame::Classic;
    std::error_code no_settings;
    const bool      had_settings = !settings_file().empty() && std::filesystem::exists(settings_file(), no_settings);
    read_settings(s.settings);
    const bool frame_migrated = migrate_frame_setting(s.settings, had_settings);
    if (frame_migrated) write_settings(s.settings);   // at once: the next start finds version 2 and never migrates again
    g_frame_setting_at_start = s.settings.ui_frame;
    if (!g_settings_unreadable) note_projects_from_before(s.settings);   // it runs once and needs the recent list
    install_producer_context(s);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_app.hwnd = create_window(instance);
    if (g_app.hwnd == nullptr) return 1;
    if (!selftest) {
        // Shown before the renderer exists: with a cold driver shader cache its pipelines take many
        // seconds to build, and the window must not wait for them.
        g_app.starting = true;
        ShowWindow(g_app.hwnd, SW_SHOWMAXIMIZED);
        UpdateWindow(g_app.hwnd);
    }
    mark("window");

    const bool after_reset = launch.after_gpu_reset != S_OK;
    std::future<Result<render::PreviewPtr>> creating = ui::app_async([after_reset] {
        // Right after a reset the driver may refuse a new device for a few seconds while it restarts.
        for (int attempt = 1;; ++attempt) {
            Result<render::PreviewPtr> made = render::PreviewRenderer::create({.clear_colour = linear_rgba(tok::empty_sky)});
            if (made.ok() || !after_reset || attempt == 20) return made;
            Sleep(500);
        }
    });
    std::optional<std::chrono::steady_clock::time_point> closed_at;
    while (creating.wait_for(std::chrono::milliseconds(16)) != std::future_status::ready) {
        pump_messages();
        if (!g_app.closed_while_starting) continue;
        if (!closed_at) closed_at = std::chrono::steady_clock::now();
        ShowWindow(g_app.hwnd, SW_HIDE);
        // A cold driver cache can hold the renderer's start for a minute, and nothing the user made is open yet.
        if (std::chrono::steady_clock::now() - *closed_at > std::chrono::seconds(3)) TerminateProcess(GetCurrentProcess(), 0);
    }
    Result<render::PreviewPtr> created = creating.get();
    g_app.starting = false;
    if (g_app.closed_while_starting) return 0;
    std::string error = "No Direct3D 12 device is available for the viewport.";
    if (created.ok()) {
        s.renderer = std::move(created.value());
        error.clear();
    }
    if (!s.renderer || !create_gpu(g_app.hwnd, error)) {
        tell_in_box(g_app.hwnd, widen(error), MB_ICONERROR);
        return 1;
    }
    mark("Direct3D");
    // Texture conversions (Quest import, texture import, export) encode BC6H and BC7 on this adapter; the reference
    // keeps the device alive for a conversion still running at teardown.
    install_bc_encoder(s);
    // Info: a note for developers, so it goes to the Log and never to a toast.
    echo::set_marked_lock_reporter([](const char* message) { log(g_app.shell, LogLevel::Info, message); });

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    if (own_clipboard) use_own_clipboard();
    imgui_guard::install(s);
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    if (!launch.new_layout) io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigWindowsMoveFromTitleBarOnly = true;
    io.ConfigDragClickToInputText = true;   // one click on a number selects all of it for typing
    // The window layout is per user, kept with the settings; without LOCALAPPDATA it is not kept.
    set_new_layout(launch.new_layout);
    const UiFrame frame = start_frame(s.settings, launch.new_layout ? std::string("new") : launch.ui_frame);
    set_new_frame(frame == UiFrame::New);
    if (launch.new_layout) {
        register_layout_settings();
        // The old layout's switches: here icons have switches of their own, and a new map would open in stripes.
        s.settings.view_layers |= render::kViewMarkers;
        set_stale_hatch_shown(false);
    } else if (frame_migrated && frame == UiFrame::New) open_layout_notice();
    // DockIds belong to one dockspace, so each frame keeps its own window layout.
    const std::filesystem::path layout_file = user_settings_file(launch.new_layout           ? "echo_editor_layout_v3.ini"
                                                                 : echo::shell::new_frame() ? "echo_editor_layout_v2.ini"
                                                                                            : "echo_editor_layout.ini");
    // A fresh install starts on the Simple layout; a user who already has a saved window layout keeps it.
    std::error_code no_layout;
    if (!benching && !launch.new_layout && !s.settings.layout_saved && !layout_file.empty() && !std::filesystem::exists(layout_file, no_layout)) {
        s.settings.layout = PanelLayout::Simple;
    }
    g_app.imgui_ini = narrow(layout_file.wstring());
    io.IniFilename = benching || layout_file.empty() ? nullptr : g_app.imgui_ini.c_str();
    apply_scale(window_dpi_scale(g_app.hwnd));
    if (!load_ui_text(g_app.exe_dir / "ui" / "ui_text.tsv", error)) log(s, LogLevel::Warning, error);
    if (!ui::load_finding_text(g_app.exe_dir / "ui" / "finding_text.tsv", error)) log(s, LogLevel::Warning, error);

    ImGui_ImplWin32_Init(g_app.hwnd);
    init_imgui_dx12();

    s.session().set_layer_loader(true);   // tick_layers answers every layer request
    set_opening_window({g_app.hwnd, [](bool closed) {
        if (closed) PostMessageW(g_app.hwnd, WM_CLOSE, 0, 0);
    }});
    ui::set_open_runner([](const std::function<Status()>& work) {
        Status status;
        run_behind_opening_card([&] { status = work(); });
        return status;
    });
    s.controller.subscribe([&s](std::span<const ui::SceneDelta> deltas) { on_deltas(s, deltas); });
    s.controller.subscribe([&s](std::span<const ui::SceneDelta> deltas) {
        if (s.bake) s.bake->on_document_changed(deltas);
    });
    s.controller.on_selection([&s](const ui::Selection& selection) { on_selection(s, selection); });
    ui::connect_renderer(s.controller, *s.renderer, [] { g_app.viewport_dirty = true; }, [] { return g_app.views_held; });
    install_edit_ops(s);
    install_json_config_picker(s);
    install_publish_hooks(s);
    install_agent_services(s);
    ui::set_template_stale_handler([&s] { rebuild_templates(s); });
    log_status(s, s.session().load_names(s.settings.names), "Names " + echo::path_utf8(s.settings.names));
    if (!s.settings.level_names.empty()) {
        log_status(s, s.session().add_level_roster(s.settings.level_names), "Level names");
    }
    if (!s.settings.recovered_names.empty()) {
        log_status(s, s.session().add_recovered_names(s.settings.recovered_names), "Recovered names");
    }
    log_status(s, s.session().add_echo_symbols(g_app.exe_dir / "echo_symbols.tsv"), "echo-symbols names");
    // display_symbol's last fallback reads these tables on its first miss; load them here, not in an edit.
    // Joined when run() returns, so the read never outlives the statics it uses.
    std::jthread warm_deployed_game_names([] { (void)foundation::deployed_game_name(0); });
    install_roster(s);
    install_decorative_shape_owners(s);
    ui::bind_event_mints(&s.session());
    mark("names and roster");
    drop_unfinished_corpus(s);
    s.session().set_corpus(s.settings.corpus);
    ui::set_script_points_corpus(s.settings.corpus);
    ui::set_stock_lift_corpus(s.settings.corpus);
    ui::set_proof_corpus(s.settings.corpus);
    // Only raw parts, which nothing can check, are worth a warning in the user's own scripts.
    ui::set_editor_script_proof([](const echo::script::AuthoredGraph&, const echo::script::GeneratedModule& module) {
        std::vector<ScriptProofGap> gaps;
        for (echo::script::ProofGap& gap : echo::script::proof_report(module, echo::script::ProofLedger::none()).gaps) {
            if (gap.why == "raw") gaps.push_back({gap.node, std::move(gap.key), std::move(gap.why)});
        }
        return gaps;
    });
    s.levels = ui::enumerate_stock_levels(s.settings.corpus, s.session().names());
    request_kits_and_templates(s);
    mark("level list");
    if (s.settings.corpus.empty()) log(s, LogLevel::Info, ui_text("console.no_corpus"));   // the setup opens below
    if (settings_file().empty()) log(s, LogLevel::Warning, "LOCALAPPDATA is not set, so settings will not be kept.");
    if (g_settings_unreadable) {
        log(s, LogLevel::Warning, "Your settings could not be read from " + echo::path_utf8(settings_file())
                                      + ", so this session starts without them and saves none over them. Start the editor again once the file can be opened.");
    }
    start_toolchain_check();
    // The new layout's Maps window holds the first run, and Play and Export offer the missing tools themselves.
    if (!benching && !gpu_reset_test && !launch.new_layout && needs_first_run(s)) {
        open_first_run();
    } else if (!benching && !gpu_reset_test && !launch.new_layout) {
        arm_toolchain_prompt();
    }
    if (!benching || launch.bench_frames != 0) start_content_index(s);   // B1 docks the panel, as a user's session does

    mark("ready");
    log(s, LogLevel::Info, "Started in " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - started).count())
                               + " ms (" + startup + ")");
    if (benching) std::printf("startup: %s\n", startup.c_str());
    if (launch.after_gpu_reset != S_OK) {
        bool recovered = false;
        if (!launch.recover_autosave.empty()) {
            const Status status = recover_autosave_now(s, launch.recover_autosave, launch.project);
            log_status(s, status, "Recover the work from before the GPU reset");
            recovered = status.ok();
        }
        g_gpu_reset_notice = {.code = launch.after_gpu_reset, .recovered = recovered, .retry = launch.retry_bake, .open = true};
    } else if (!benching && !gpu_reset_test) {
        offer_recovery(s);
    }
    if (launch.new_layout && !benching && !gpu_reset_test) keep_last_views(user_settings_file("last_views.txt"));
    if (!s.session().is_open()) {   // a recovered document stays open
        if (!launch.project.empty()) open_project(s, launch.project);   // a selftest then runs on this project
        else if (!launch.level.empty() && !selftest) open_level(s, launch.level);
    }
    if (launch.new_layout && !selftest && !s.session().is_open()) open_window(s, "maps", "new");
    if (!launch.import_model.empty()) open_import_dialog(s, launch.import_model, launch.import_place);
    if (launch.play_stage_only) play_settings().stage_only = true;
    if (launch.select_nodeid != 0 && s.session().is_open()) {
        const auto& actors = s.session().document().actors;
        bool found = false;
        for (u32 i = 0; i < actors.size() && !found; ++i) {
            found = static_cast<u64>(actors[i].nodeid) == launch.select_nodeid;
            if (found) select_actor(s, i);
        }
        if (!found) {
            log(s, LogLevel::Warning, "--select: no actor in this level has node id " + std::to_string(launch.select_nodeid) + ".");
        }
    }

    const auto post_click = [](float x, float y) {
        const LPARAM at = MAKELPARAM(static_cast<int>(x), static_cast<int>(y));
        PostMessageW(g_app.hwnd, WM_MOUSEMOVE, 0, at);
        PostMessageW(g_app.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at);
        for (int i = 0; i < 3; ++i) bench_frame();
        // The cursor may leave the (hidden) window between messages; restate where it is.
        PostMessageW(g_app.hwnd, WM_MOUSEMOVE, MK_LBUTTON, at);
        PostMessageW(g_app.hwnd, WM_LBUTTONUP, 0, at);
        for (int i = 0; i < 3; ++i) bench_frame();
    };
    // A user's cursor arrives before the press: an ImGui AllowOverlap item (a kit card header) takes a press only on a
    // frame after its first hover, so the cursor rests on the spot for two frames first.
    const auto post_resting_click = [post_click](float x, float y) {
        g_app.test_mouse = ImVec2(x, y);
        for (int i = 0; i < 2; ++i) bench_frame();
        post_click(x, y);
        g_app.test_mouse.reset();
        // The real cursor is not over the hidden window: Windows sent a leave during the rest, which the held
        // position overrode. Restate it, or the cursor stays parked on the spot and hovers what is drawn there next.
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    };
    int exit_code = 0;
    if (launch.drag_lights_selftest) {
        g_app.fixed_frame_clock = true;
        const auto screenshot = [&s](const std::filesystem::path& file) {
            // Content thumbnails, the palette index, a level's lighting fit and the bake pre-warm (which greys
            // the toolbar's Bake button) finish on worker threads; a shot taken with one pending differs from
            // the next by what lands in between.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
            while (!content_settled() || lighting_fit_running() || probe_job_running() || bake_prewarm_pending(s)) {
                if (std::chrono::steady_clock::now() > deadline) {
                    return Status({{Severity::Blocking, "SHOT.SETTLE", "Background thumbnails, lighting fits or the bake pre-warm never finished.", {}, {}}});
                }
                if (!bench_frame()) {
                    return Status({{Severity::Blocking, "SHOT.FRAME", "A frame before the screenshot was not drawn.", {}, {}}});
                }
            }
            g_app.capture_path = file;
            g_app.capture_status = Status{};
            // A refresh applied straight to the renderer does not mark the viewport; without this the
            // shot would reuse the last drawn image.
            g_app.viewport_dirty = true;
            if (!bench_frame()) {
                return Status({{Severity::Blocking, "SHOT.FRAME", "The frame for the screenshot was not drawn.", {}, {}}});
            }
            return g_app.capture_status;
        };
        if (!launch.level.empty()) open_level(s, launch.level);
        exit_code = run_drag_lights_selftest(s, [] { return bench_frame(); }, screenshot,
                                             launch.shots.empty() ? std::filesystem::current_path() / "shots" : launch.shots);
    } else if (launch.new_map_selftest) {
        NewMapClickHooks hooks;
        hooks.frame = [] { return bench_frame(); };
        hooks.click = post_click;
        if (!launch.shots.empty()) {
            hooks.shot = [&launch](const std::string& file) {
                std::filesystem::create_directories(launch.shots);
                g_app.capture_path = launch.shots / file;
                g_app.capture_status = Status{};
            };
        }
        exit_code = run_new_map_click_selftest(s, hooks);
    } else if (launch.first_run_selftest) {
        exit_code = run_first_run_selftest(s, launch.template_stem, launch.template_map);
    } else if (launch.blank_bake_selftest) {
        exit_code = run_blank_bake_selftest(s, launch.blank_bake, [] { return bench_frame(); });
    } else if (launch.clock_selftest) {
        exit_code = run_viewport_clock_selftest(launch.shots.empty() ? std::filesystem::current_path() / "shots" : launch.shots,
                                                launch.view_pose, launch.view_screen, launch.hide_markers);
    } else if (launch.screens_selftest) {
        exit_code = run_screens_selftest(
            s, launch.level, launch.screens_mutant, launch.shots.empty() ? std::filesystem::current_path() / "shots" : launch.shots,
            [] { return bench_frame(); },
            [](const std::filesystem::path& file) -> const render::CapturedFrame* {
                g_app.capture_path = file;
                g_app.capture_status = Status{};
                g_app.capture_pixels = {};
                if (!bench_frame() || !g_app.capture_status.ok() || g_app.capture_pixels.rgba.empty()) return nullptr;
                return &g_app.capture_pixels;
            });
    } else if (launch.bench_frames != 0) {
        exit_code = run_ui_bench(launch.bench_frames, launch.bench_bake, launch.level, launch.bench_off, launch.bench_baseline);
    } else if (launch.bench_stutter) {
        exit_code = run_stutter_bench(s, bench_frame, wait_gpu_idle);
    } else if (launch.bench_drag) {
        exit_code = run_drag_bench(s, bench_frame, wait_gpu_idle);
    } else if (launch.registered_selftest != nullptr) {
        const SelftestArgs selftest_args{launch.level, s.settings.corpus,
                                launch.shots.empty() ? std::filesystem::current_path() / "shots" : launch.shots,
                                launch.mutants, [] { return bench_frame(); }, post_resting_click,
                                [](const std::filesystem::path& file) -> const render::CapturedFrame* {
                                    g_app.capture_path = file;
                                    g_app.capture_status = Status{};
                                    g_app.capture_pixels = {};
                                    if (!bench_frame() || !g_app.capture_status.ok() || g_app.capture_pixels.rgba.empty()) return nullptr;
                                    return &g_app.capture_pixels;
                                }};
        exit_code = launch.registered_selftest(s, selftest_args);
        g_app.test_mouse.reset();
    } else {
        auto                  last = std::chrono::steady_clock::now();
        std::size_t           frames_drawn = 0;
        bool                  removed_for_test = false;
        auto                  bake_seen = std::chrono::steady_clock::time_point{};
        GpuResetParent        reset_parent{.stale_autosave = launch.gpu_reset_mutant == "stale-autosave"};
        GpuResetChild         reset_child;
        const std::filesystem::path reset_report = launch.gpu_reset_selftest ? bench_scratch / "gpu_reset_report.txt" : launch.gpu_reset_report;
        g_app.animate_viewport = true;
        GpuRebuildCheck rebuild_check{.mode = launch.gpu_rebuild_selftest};
        g_recovery.renderer_only = launch_mutant(launch, "rnd") == "renderer-only";
        while (!s.quit && pump_messages()) {
            const bool gpu_down = device_lost();
            if (!gpu_down) pump_agent_server();
            if (s.session().is_open()) (void)prop_listings(s);   // gives the props their titles once the Library has been read
            if (std::exchange(s.rename_rows, false)) rebuild_rows(s);
            ui::flush_unnamed_numbers();   // every iteration, minimised or not: it holds no lock past itself (FWR-97)
            if (IsIconic(g_app.hwnd)) {
                WaitMessage();   // a lost device is rebuilt once the window is visible again
                continue;
            }
            if (bake_running(s)) bake_seen = std::chrono::steady_clock::now();
            if (gpu_down) {
                // A bake shares the adapter's device and its GPU lock: the restart path stops it and runs it again.
                const bool during_bake = std::chrono::steady_clock::now() - bake_seen < std::chrono::seconds(5);
                if (during_bake || launch.gpu_reset_selftest || !launch.gpu_reset_report.empty()) break;
                const GpuState state = recover_gpu(s);
                if (state == GpuState::GaveUp) break;
                if (state == GpuState::Waiting) MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
                continue;   // a rebuilt chain is checked again before its first frame
            }
            apply_pending_window_changes();
            pace_frame_during_bake();
            new_frame();
            render_frame(true);
            ++frames_drawn;
            const bool lose_in_bake = (launch.lose_device_in_bake && bake_running(s))
                                      || (launch.gpu_reset_selftest && reset_parent.armed(s, frames_drawn));
            if (!removed_for_test && (frames_drawn == launch.lose_device_after || lose_in_bake)) {
                removed_for_test = true;
                remove_device_for_test();
            }
            if (!rebuild_check.mode.empty() && rebuild_check.step(s, frames_drawn)) {
                exit_code = rebuild_check.failed ? 1 : 0;
                s.quit = true;
            }
            if (!launch.gpu_reset_report.empty()) reset_child.step(s, frames_drawn, reset_report);
            if (launch.gpu_reset_selftest && reset_parent.timed_out(frames_drawn)) {
                std::cout << "FAIL.gpu.reset.no.bake.reached.the.gpu: the selftest's bake never started (bake status \""
                          << (s.bake ? s.bake->status().text + "\", " + s.bake->status().failure_code : std::string("none\""))
                          << "; " << gpusafe::in_flight_text() << ")\n";
                exit_code = 1;
                s.quit = true;
            }
            update_title();
            const auto now = std::chrono::steady_clock::now();
            s.frame_ms = std::chrono::duration<float, std::milli>(now - last).count();
            last = now;
            // The wait for the next frame runs the agent's find-owned items, outside the ImGui frame.
            if (!device_lost()) g_frame_slot_taken = wait_frame_running_agent_items(g_app.gpu.swapchain_waitable, now + std::chrono::seconds(1));
        }
        stop_agent_server();
        if (!launch.gpu_reset_report.empty()) exit_code = reset_child.failures == 0 && reset_child.done ? 0 : 1;
        if (g_app.device_lost != S_OK && !rebuild_check.mode.empty()) {
            std::cout << "FAIL." << rebuild_check.check_name() << ": the view was not rebuilt (" << gpusafe::device_lost_name(g_app.device_lost) << ", "
                      << (g_recovery.gave_up ? "recovery gave up" : "the loop ended") << ")\n";
            exit_code = 1;
        } else if (g_app.device_lost != S_OK) {
            std::wstring lost = record_device_loss(s);
            const bool during_bake = std::chrono::steady_clock::now() - bake_seen < std::chrono::seconds(5);
            if (g_recovery.gave_up) {
                // Restarting into a driver that keeps stopping would only repeat this; the work is autosaved and offered.
                lost = L"The graphics driver keeps stopping, so the editor has to close. Your map is safe: save it now, and "
                       L"an autosave was also written.\n\nWhy: " + widen(gpusafe::device_lost_meaning(g_app.device_lost));
                if (has_unsaved_edits(s)) log_status(s, autosave_now(s), "Autosave");
            }
            const HANDLE restarted = g_recovery.gave_up ? nullptr
                                     : restart_after_device_loss(s, launch, during_bake, launch.gpu_reset_selftest ? reset_report : std::filesystem::path{});
            if (restarted == nullptr) {
                exit_code = launch.gpu_reset_selftest ? 1 : close_after_device_loss(s, lost);
                if (launch.gpu_reset_selftest) std::cout << "FAIL.gpu.reset.no.restart: the editor did not restart itself\n";
            } else {
                log(s, LogLevel::Info, "Restarted on a fresh graphics device; this editor closes.");
                exit_code = launch.gpu_reset_selftest ? wait_for_restarted_editor(restarted, reset_report) : kExitDeviceLost;
                CloseHandle(restarted);
            }
        }
        leave_view();
        write_settings(s.settings);
    }

    ShowWindow(g_app.hwnd, SW_HIDE);   // everything is saved; what is left can take seconds
    if (s.renderer) s.renderer->abandon_shading();   // no queued pipeline compile starts during the teardown
    shutdown_content();
    ui::stop_generated_content();
    s.bake.reset();   // cancels and joins a running bake before the renderer goes
    shutdown_bake_ui();
    if (bake_ui_jobs_alive()) {
        std::cout << "FAIL bake.jobs_at_exit: a probe check or lighting fit still runs after the teardown" << std::endl;
        exit_code = 1;
    }
    codecs::set_preferred_bc_encoder({});
    render::release_gpu_bc_device();
    wait_for_autosave(s);
    ui::mated::stop_store_carries();   // Exit waited for it unless the user chose Quit now; a stopped carry resumes on the next open
    ui::cdn_publisher().shutdown();   // stops a hosted-bucket upload before its job thread is joined
    stop_play_job();
    stop_stock_census();
    stop_toolchain_install();
    shutdown_first_run(s);
    ui::runtime_manager().shutdown();
    shutdown_material();
    shutdown_import_dialog();
    shutdown_add_button();
    shutdown_assets_panel();
    finish_layer_loads();
    ui::map_cost_meter().stop();
    ui::stop_app_jobs();
    const bool gpu_idle = gpusafe::release_if_drained("the editor's textures, heaps, UI objects and swapchain", wait_gpu_idle(), [] {
        g_app.thumb_atlas.Reset();
        g_app.preview_pages.clear();
        g_app.preview_upload.Reset();
        g_app.preview_staging = {};
        if (g_app.imgui_dx12_live) ImGui_ImplDX12_Shutdown();
        g_app.imgui_dx12_live = false;
        ImGui_ImplWin32_Shutdown();
        if (g_app.device_lost == S_OK) layout_shutting_down();   // DestroyContext writes the window layout
        ImGui::DestroyContext();
        g_app.gpu.viewport_texture.Reset();
        g_app.gpu.swapchain.Reset();
        CloseHandle(g_app.gpu.fence_event);
    });
    DestroyWindow(g_app.hwnd);
    if (!bench_scratch.empty()) {
        std::error_code ec;
        if (launch.bench_bake) {
            // What the bake left after the whole teardown: a store renames a finished ".tmp-" folder into
            // place, so a torn entry would show as a leftover ".tmp-" folder or an empty entry.
            std::size_t entries = 0, empty_entries = 0, in_flight = 0;
            for (const auto& entry : std::filesystem::directory_iterator(bench_scratch / "bake-cache", ec)) {
                if (!entry.is_directory(ec)) continue;
                if (echo::path_utf8(entry.path().filename()).find(".tmp") != std::string::npos) {
                    ++in_flight;
                } else {
                    ++entries;
                    if (std::filesystem::is_empty(entry.path(), ec)) ++empty_entries;
                }
            }
            std::printf("BENCH BAKE cache entries=%zu empty=%zu tmp_left=%zu\n", entries, empty_entries, in_flight);
            std::fflush(stdout);
        }
        std::filesystem::remove_all(bench_scratch, ec);
    }
    if (!gpu_idle) {
        // The shell's queue never drained, so nothing it used may be released from here: static destructors
        // would free textures and heaps the GPU still reads. Ending the process lets the kernel tear the
        // device context down before its memory goes.
        std::fprintf(stderr, "GPU-SAFE: the editor's GPU queue did not drain at exit; the process ends without releasing it.\n");
        std::fflush(nullptr);
        TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exit_code));
    }
    // Every other job has ended. A picture thread that is opening a level holds nothing of the user's, and its store
    // drops a record cut short.
    for (int waited_ms = 0; !content_stopped(); waited_ms += 20) {
        if (waited_ms >= 1500) {
            std::cout.flush();
            std::fflush(nullptr);
            TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exit_code));
        }
        Sleep(20);
    }
    return exit_code;
}

}  // namespace

void ready_viewport_texture(Shell& s) {
    if (s.renderer && s.viewport.texture == ImTextureID{} && resize_viewport_texture(s.viewport.want_width, s.viewport.want_height))
        g_app.viewport_dirty = true;
}

Status make_new_map(Shell& s, const std::function<Status()>& make) {
    g_app.views_outdated = false;
    Status made;
    {
        const struct Hold {
            Hold() { g_app.views_held = true; }
            ~Hold() { g_app.views_held = false; }
        } hold;
        made = make();
    }
    if (!std::exchange(g_app.views_outdated, false)) return made;
    const ui::SceneDelta reset{ui::DeltaKind::Reset, {}, {}};
    on_deltas(s, {&reset, 1});
    on_selection(s, s.controller.selection());
    if (s.renderer) s.renderer->set_selection(s.controller.selection().actors());
    return made;
}

void log(Shell& s, LogLevel level, std::string text, std::string_view source) {
    log_error_codes(s);
    text = ui::without_missing_names(std::move(text));
    write_log_file(level, source, text);
    toast_from_log(s, level, text);
    s.log.push({level, std::move(text), source});
}

LogLevel log_level(const Diagnostic& d) {
    if (d.severity == Severity::Info || ui::not_an_error(d.code)) return LogLevel::Info;
    if (d.severity == Severity::Warning) return LogLevel::Warning;
    return LogLevel::Error;
}

std::string level_title(Shell& s) {
    const ui::EditorSession& session = s.session();
    if (!session.project_path().empty()) return echo::path_utf8(session.project_path().stem());
    const std::string& name = session.map_name().empty() ? session.settings().level_name : session.map_name();
    return new_layout() && session.is_stock_name(name) ? level_display_name(name) : name;
}

ImTextureID canvas_texture(std::function<ID3D12Resource*()> source) {
    Gpu& gpu = g_app.gpu;
    if (!gpu.srv_heap || !gpu.swapchain || g_canvas_sources_used == kCanvasTexturesPerFrame) return {};
    const UINT k = g_canvas_sources_used++;
    g_canvas_sources[k] = std::move(source);
    const UINT index = gpu.swapchain->GetCurrentBackBufferIndex();
    return static_cast<ImTextureID>(srv_gpu(kSrvCanvasTextures + index * kCanvasTexturesPerFrame + k).ptr);
}

ThumbnailAtlas thumbnail_atlas() {
    if (!g_app.thumb_atlas && (!g_app.gpu.device || !create_thumbnail_atlas())) return {};
    return {static_cast<ImTextureID>(srv_gpu(kSrvThumbnails).ptr), kThumbColumns, kThumbColumns * kThumbColumns};
}

// One tile per call, through its own list: the copy lands before the next frame's list samples it,
// both on the one queue. The staging buffer is reused only once the previous copy's fence passed.
bool upload_thumbnail(u32 tile, const std::vector<u8>& rgba) {
    Gpu& gpu = g_app.gpu;
    if (!g_app.thumb_atlas || tile >= kThumbColumns * kThumbColumns || rgba.size() != std::size_t{kThumbEdge} * kThumbEdge * 4) return false;
    if (!wait_fence(g_app.thumb_fence)) return false;
    if (!g_app.restoring_pictures) {
        if (g_app.thumb_shadow.size() <= tile) g_app.thumb_shadow.resize(tile + 1);
        g_app.thumb_shadow[tile] = rgba;
    }
    u8* mapped = nullptr;
    if (FAILED(g_app.thumb_upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
    std::memcpy(mapped, rgba.data(), rgba.size());   // 128 px * 4 B = 512 B rows: already pitch-aligned
    g_app.thumb_upload->Unmap(0, nullptr);

    g_app.thumb_allocator->Reset();
    ID3D12GraphicsCommandList* list = g_app.thumb_list.Get();
    list->Reset(g_app.thumb_allocator.Get(), nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = g_app.thumb_atlas.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{g_app.thumb_atlas.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src{g_app.thumb_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kThumbEdge, kThumbEdge, 1, kThumbEdge * 4};
    list->CopyTextureRegion(&dst, (tile % kThumbColumns) * kThumbEdge, (tile / kThumbColumns) * kThumbEdge, 0, &src, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    list->Close();
    ID3D12CommandList* lists[] = {list};
    gpu.queue->ExecuteCommandLists(1, lists);
    g_app.thumb_fence = ++gpu.fence_last;
    gpu.queue->Signal(gpu.fence.Get(), g_app.thumb_fence);
    return true;
}

bool reserve_preview_slots(u32 count) {
    Gpu&       gpu = g_app.gpu;
    const UINT pages = (count + kPreviewPageTiles - 1) / kPreviewPageTiles;
    if (!gpu.device || pages > kPreviewPagesMax) return false;
    if (!g_app.preview_upload) {
        D3D12_HEAP_PROPERTIES upload_heap{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC   buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = UINT64{2} * kPreviewUploadBatch * kPreviewBytes;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upload;
        if (FAILED(gpu.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                       nullptr, IID_PPV_ARGS(&upload)))) {
            return false;
        }
        for (App::PreviewStaging& half : g_app.preview_staging) {
            if (FAILED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&half.allocator)))
                || FAILED(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, half.allocator.Get(), nullptr,
                                                        IID_PPV_ARGS(&half.list)))) {
                return false;
            }
            half.list->Close();
        }
        const D3D12_RANGE nothing_read{0, 0};
        if (FAILED(upload->Map(0, &nothing_read, reinterpret_cast<void**>(&g_app.preview_mapped)))) return false;
        g_app.preview_upload = std::move(upload);   // stays mapped: an upload heap may be
    }
    while (g_app.preview_pages.size() < pages) {
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC   tex{};
        tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        tex.Width = tex.Height = kPreviewEdge * kPreviewPageColumns;
        tex.DepthOrArraySize = 1;
        tex.MipLevels = 1;
        tex.Format = DXGI_FORMAT_BC1_UNORM;
        tex.SampleDesc.Count = 1;
        ComPtr<ID3D12Resource> page;
        if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                       nullptr, IID_PPV_ARGS(&page)))) {
            return false;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_BC1_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        gpu.device->CreateShaderResourceView(page.Get(), &srv, srv_cpu(kSrvPreviewPages + static_cast<UINT>(g_app.preview_pages.size())));
        g_app.preview_pages.push_back(std::move(page));
    }
    return true;
}

// One list per call, submitted before the frame's own list on the one queue, so the frame samples the copies.
bool upload_previews(std::span<const PreviewUpload> tiles) {
    Gpu& gpu = g_app.gpu;
    if (tiles.empty()) return true;
    if (!g_app.preview_upload || tiles.size() > kPreviewUploadBatch) return false;
    const u32 slots = static_cast<u32>(g_app.preview_pages.size()) * kPreviewPageTiles;
    for (const PreviewUpload& t : tiles) {
        if (t.slot >= slots || t.bc1 == nullptr) return false;
    }
    App::PreviewStaging& half = g_app.preview_staging[g_app.preview_turn];
    if (!wait_fence(half.fence)) return false;
    const UINT64 base = UINT64{g_app.preview_turn} * kPreviewUploadBatch * kPreviewBytes;
    std::array<bool, kPreviewPagesMax> touched{};
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        std::memcpy(g_app.preview_mapped + base + i * kPreviewBytes, tiles[i].bc1, kPreviewBytes);
        touched[tiles[i].slot / kPreviewPageTiles] = true;
        if (g_app.restoring_pictures) continue;
        const std::size_t slot = tiles[i].slot;
        if (g_app.preview_written.size() <= slot) {
            g_app.preview_written.resize(slot + 1);
            g_app.preview_shadow.resize((slot + 1) * kPreviewBytes);
        }
        std::memcpy(g_app.preview_shadow.data() + slot * kPreviewBytes, tiles[i].bc1, kPreviewBytes);
        g_app.preview_written[slot] = true;
    }
    half.allocator->Reset();
    ID3D12GraphicsCommandList* list = half.list.Get();
    list->Reset(half.allocator.Get(), nullptr);
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    for (UINT page = 0; page < g_app.preview_pages.size(); ++page) {
        if (!touched[page]) continue;
        D3D12_RESOURCE_BARRIER& b = barriers.emplace_back();
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = g_app.preview_pages[page].Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        const u32 page = tiles[i].slot / kPreviewPageTiles, tile = tiles[i].slot % kPreviewPageTiles;
        D3D12_TEXTURE_COPY_LOCATION dst{g_app.preview_pages[page].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{g_app.preview_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint.Offset = base + i * kPreviewBytes;   // 8 KB apart: 512-aligned
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_BC1_UNORM, kPreviewEdge, kPreviewEdge, 1, kPreviewEdge / 4 * 8};   // 256 B rows
        list->CopyTextureRegion(&dst, (tile % kPreviewPageColumns) * kPreviewEdge, (tile / kPreviewPageColumns) * kPreviewEdge, 0, &src,
                                nullptr);
    }
    for (D3D12_RESOURCE_BARRIER& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
    list->Close();
    ID3D12CommandList* lists[] = {list};
    gpu.queue->ExecuteCommandLists(1, lists);
    half.fence = ++gpu.fence_last;
    gpu.queue->Signal(gpu.fence.Get(), half.fence);
    g_app.preview_turn ^= 1;
    return true;
}

PreviewTile preview_tile(u32 slot) {
    const u32 page = slot / kPreviewPageTiles, tile = slot % kPreviewPageTiles;
    if (page >= g_app.preview_pages.size()) return {};
    const f32 step = 1.f / static_cast<f32>(kPreviewPageColumns);
    const f32 u = static_cast<f32>(tile % kPreviewPageColumns) * step, v = static_cast<f32>(tile / kPreviewPageColumns) * step;
    return {static_cast<ImTextureID>(srv_gpu(kSrvPreviewPages + page).ptr), ImVec2(u, v), ImVec2(u + step, v + step)};
}

std::size_t preview_store_bytes() { return g_app.preview_pages.size() * std::size_t{kPreviewPageTiles} * kPreviewBytes; }

std::filesystem::path shipped_data_dir() { return g_app.exe_dir; }

std::filesystem::path cache_dir() {
    const std::filesystem::path in_app_data = user_settings_file("cache");
    if (!in_app_data.empty()) return in_app_data;
    std::error_code ec;
    return std::filesystem::temp_directory_path(ec) / "EchoConstruct" / "cache";
}

std::filesystem::path app_exe_path() {
    wchar_t     path[4 * MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return std::filesystem::path(std::wstring(path, length));
}

bool has_unsaved_edits(Shell& s) {
    if (!s.session().is_open()) return false;
    return s.controller.labels_dirty() || s.session().edited() || page_work_waiting(s);
}

bool rebuild_gpu(Shell& s, const char* where) { return rebuild_gpu_chain(s, where, g_recovery.on_warp); }

u64 triangles_drawn(const Shell& s) {
    if (!s.renderer) return 0;
    const render::MeshScene& mesh = s.renderer->mesh_scene();
    return mesh.triangles_drawn + mesh.dyn_triangles_drawn;
}

void undo(Shell& s) {
    if (clear_field_refusal()) return;
    // A recipe map still being made is the newest edit: Undo drops it and leaves the command stack alone.
    if (!s.session().is_open() || cancel_pending_recipe(s) || cancel_placing_prop(s)) return;
    if (s.controller.undo()) {
        drop_undo_offer();
        if (new_layout()) bring_back_selection(s);
        return;
    }
    if (const std::string notice = s.controller.undo_unavailable_notice(); !notice.empty()) log(s, LogLevel::Info, notice + ".");
}

void redo(Shell& s) {
    if (s.session().is_open() && s.controller.redo() && new_layout()) bring_back_selection(s);
}

void select_actor(Shell& s, u32 actor) {
    const auto& actors = s.session().document().actors;
    if (actor >= actors.size()) return;
    const ActorId id = actors[actor].id;
    s.controller.select(std::span<const ActorId>(&id, 1), ui::SelectMode::Replace);
}

void redraw_viewport(Shell&) { g_app.viewport_dirty = true; }
const render::FlyCamera& rendered_viewport_camera() { return g_app.rendered_camera; }
ui::ViewportAssets* viewport_assets() { return g_app.assets.get(); }

void frame_level(Shell& s) {
    if (!s.renderer || !s.session().is_open()) return;
    ViewportView& v = s.viewport;
    const Aabb    box = framing_bounds(*s.renderer);
    const f32     aspect = v.want_height != 0 ? static_cast<f32>(v.want_width) / static_cast<f32>(v.want_height)
                                              : 16.f / 9.f;
    v.camera.frame(box, aspect);
    const Vec3 centre{(box.lo.x + box.hi.x) * 0.5f, (box.lo.y + box.hi.y) * 0.5f,
                              (box.lo.z + box.hi.z) * 0.5f};
    v.orbit_distance = std::max(render::vec3_length(render::vec3_sub(centre, v.camera.eye)), 0.5f);
    g_app.viewport_dirty = true;
}

}  // namespace echo::shell

// test_copy.txt beside the exe: settings, templates and new maps live beside the program, not in this account.
// Never through USERPROFILE, LOCALAPPDATA, APPDATA or TEMP: they reach the graphics driver too, and with a made-up user
// folder a start of the editor removed empty folders all over the drive.
static void start_as_test_copy() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::filesystem::path folder = std::filesystem::path(exe).parent_path();
    std::error_code             ec;
    if (!std::filesystem::exists(folder / "test_copy.txt", ec)) return;
    const std::filesystem::path home = folder.parent_path() / "settings" / "EchoConstruct";
    std::filesystem::create_directories(home, ec);
    _wputenv_s(L"ECHO_APP_DATA", home.c_str());
    _wputenv_s(L"ECHO_NEVR_NO_NETWORK", L"1");
    _wputenv_s(L"ECHO_EVR_NO_NETWORK", L"1");
    echo::dist::mark_test_copy(folder);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    start_as_test_copy();
    if (const std::filesystem::path chosen = echo::chosen_app_data(); !chosen.empty() && !chosen.is_absolute()) {
        const std::wstring text = L"ECHO_APP_DATA must be a full path, beginning with a drive letter. It is \"" + chosen.wstring()
                                  + L"\".\n\nThe editor did not start and changed nothing.";
        echo::shell::tell_in_box(nullptr, text, MB_ICONERROR);
        return 1;
    }
    echo::migrate_app_data_at_startup();
    echo::file_open_log::start_from_environment();
    echo::crash::install(echo::crash::default_folder(), ECHO_VERSION);
    echo::quest::register_evidence_combat_port();
    const int exit_code = echo::shell::run(instance);
    echo::gpusafe::end_if_gpu_busy(exit_code);
    return exit_code;
}
