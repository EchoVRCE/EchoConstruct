#include "import_window.hpp"

#include <algorithm>
#include <deque>
#include <filesystem>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>

#include <imgui.h>
#include <lucide_icons.h>

#include <echo/importers/model_import.hpp>
#include <ui/map_file_open.hpp>
#include <ui/shell_layout.hpp>

#include "custom_sounds_panel.hpp"
#include "library_panel.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;

enum class Current : u8 { None, Model, Sound };

struct ImportWindow {
    std::deque<fs::path> waiting;
    Current              current{Current::None};
    fs::path             file;    // the current one
    std::string          refusal;
};
ImportWindow          g_import;
std::vector<fs::path> g_dropped;   // window_proc has no Shell, so they wait for the next frame

void drop_current() {
    drop_model_import();
    drop_sound_import();
    g_import.current = Current::None;
    g_import.file.clear();
}

void next_file(Shell& s) {
    drop_current();
    if (g_import.waiting.empty()) return;
    g_import.file = std::move(g_import.waiting.front());
    g_import.waiting.pop_front();
    if (begin_model_import(s, g_import.file)) g_import.current = Current::Model;
    else if (begin_sound_import(g_import.file)) g_import.current = Current::Sound;
    else g_import.refusal = "\"" + echo::path_utf8(g_import.file.filename()) + "\" can't be used here.";
}

std::vector<fs::path> choose_files() {
    std::wstring patterns = L"*.wav;*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff;*.gif;*.tga;*.hdr;*.dds";
    for (const std::string_view type : importers::model_file_extensions()) patterns += L";*" + std::wstring(type.begin(), type.end());
    std::wstring filter = L"Models, pictures and sounds";
    filter.push_back(L'\0');
    filter += patterns;
    filter.push_back(L'\0');
    filter += L"All files";
    filter.push_back(L'\0');
    filter += L"*.*";
    filter.push_back(L'\0');

    std::vector<wchar_t> buffer(1 << 16);
    OPENFILENAMEW        ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = static_cast<DWORD>(buffer.size());
    ofn.Flags = OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST | OFN_EXPLORER | OFN_ALLOWMULTISELECT;
    if (GetOpenFileNameW(&ofn) == 0) return {};
    // One file: its path. More: the folder, then each name, with a zero after each.
    const fs::path        first(buffer.data());
    std::vector<fs::path> files;
    for (const wchar_t* name = buffer.data() + first.native().size() + 1; *name != L'\0'; name += std::wcslen(name) + 1) files.push_back(first / name);
    if (files.empty()) files.push_back(first);
    return files;
}

void take_files(Shell& s, std::span<const fs::path> files) {
    if (files.empty()) return;
    if (const auto map = std::ranges::find_if(files, ui::is_exported_map); map != files.end()) return open_project(s, *map);   // it becomes the open map
    if (!s.session().is_open()) {
        message(s, ui_text("import_window.no_map"));
        return;
    }
    std::vector<fs::path> imports;
    for (const fs::path& file : files) {
        if (_wcsicmp(file.extension().c_str(), L".eckit") == 0) open_set_file(s, file);   // a piece somebody sent
        else imports.push_back(file);
    }
    if (imports.empty()) return;
    g_import.refusal.clear();
    if (g_import.current == Current::None) drop_error_messages();   // an old one would lie over the window
    g_import.waiting.insert(g_import.waiting.end(), imports.begin(), imports.end());
    if (!window_is_open("import") || window_page() != "") open_window(s, "import");
    if (g_import.current == Current::None) next_file(s);
}

void choose_and_take(Shell& s) {
    const std::vector<fs::path> files = choose_files();
    if (files.empty()) return;
    drop_current();
    const auto later = std::exchange(g_import.waiting, {});
    take_files(s, files);
    g_import.waiting.insert(g_import.waiting.end(), later.begin(), later.end());
}

void added(Shell& s) {
    if (!g_import.waiting.empty()) return next_file(s);
    drop_current();
    close_window(s);
}

void draw_start() {
    empty_hint(ICON_LC_IMPORT, ui_text("import_window.start"));
}

void draw_import_window(Shell& s) {
    if (window_page() == "sounds") return draw_own_sounds(s);
    if (!g_import.refusal.empty()) {
        kit::TextColored(to_vec4(tok::error), kit::format("%s", g_import.refusal.c_str()));
        kit::TextWrapped(kit::format("%s", ui_text("import_window.types")));
        ImGui::Spacing();
    }
    switch (g_import.current) {
        case Current::Model: draw_model_import(s); break;
        case Current::Sound: draw_sound_import(s); break;
        case Current::None:
            if (g_import.refusal.empty()) draw_start();
            break;
    }
}

void draw_import_footer(Shell& s) {
    if (window_page() == "sounds") {
        if (kit::Button(ICON_LC_IMPORT "  Import a sound...", kit::Kind::Secondary, kit::Size::Md, "import_window.choose")) choose_and_take(s);
        return;
    }
    const bool model = g_import.current == Current::Model;
    if (g_import.current != Current::None) {
        const std::string waits = model ? model_import_waits(s) : sound_import_waits(s);
        const char*       why = waits.empty() ? nullptr : waits.c_str();
        if (kit::Button(ICON_LC_PACKAGE_PLUS "  Add to my map", kit::Kind::Primary, kit::Size::Md, "import_window.add", ui::shown_text(why))
            && (model ? add_model_import(s) : finish_sound_import(s, true)))
            return added(s);
        ImGui::SameLine();
        if (!model) {
            if (kit::Button("Only keep it in Sounds", kit::Kind::Secondary, kit::Size::Md, "import_window.keep", ui::shown_text(why)) && finish_sound_import(s, false))
                return added(s);
            ImGui::SameLine();
        }
    }
    if (kit::Button("Choose a file...", kit::Kind::Secondary, kit::Size::Md, "import_window.choose")) choose_and_take(s);
    if (g_import.waiting.empty()) return;
    ImGui::SameLine();
    if (kit::Button("Skip this one", kit::Kind::Secondary, kit::Size::Md, "import_window.skip")) {
        g_import.refusal.clear();
        next_file(s);
    }
    ImGui::SameLine();
    kit::TextDisabled(kit::format("%zu more after this", g_import.waiting.size()));
}

void accept_drops() {
    static HWND accepting = nullptr;
    const auto  window = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
    if (window == nullptr || window == accepting) return;
    DragAcceptFiles(window, TRUE);
    accepting = window;
}

const WindowRegistration kImportWindow({.id = "import", .title = "Import", .size = {640, 0}, .body = draw_import_window, .footer = draw_import_footer});

}  // namespace

void open_import(Shell& s, std::span<const fs::path> files) {
    if (files.empty()) choose_and_take(s);
    else take_files(s, files);
}

void tick_import(Shell& s) {
    accept_drops();
    const bool another_window = window_is_open("") && !window_is_open("import");
    if (!g_dropped.empty() && !another_window) take_files(s, std::exchange(g_dropped, {}));
    tick_model_import(s);
    if (!window_is_open("import")) {   // closed, or another window took its place
        g_import.waiting.clear();
        g_import.refusal.clear();
        if (g_import.current != Current::None) drop_current();
    }
}

void accept_dropped_files(void* drop) {
    const auto files = static_cast<HDROP>(drop);
    const UINT count = DragQueryFileW(files, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < count; ++i) {
        std::wstring path(DragQueryFileW(files, i, nullptr, 0) + 1, L'\0');
        path.resize(DragQueryFileW(files, i, path.data(), static_cast<UINT>(path.size())));
        g_dropped.emplace_back(path);
    }
    DragFinish(files);
}

}  // namespace echo::shell
