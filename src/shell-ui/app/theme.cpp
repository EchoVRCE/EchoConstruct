#include "theme.hpp"
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <set>
#include <map>
#include <vector>

#include <ui/gizmo_style.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern void (*echo_on_missing_letter)(ImWchar);   // in third_party/imgui/imgui_draw.cpp

namespace echo::ui {
// Defined in finding_text.cpp, beside the finding table's own fragment reader.
std::vector<std::filesystem::path> text_fragments(const std::filesystem::path& table);
std::string                        fragment_row_problem(std::string_view line);
bool                               text_fragment_mutant(std::string_view arm);
}  // namespace echo::ui

#include "ui_kit.hpp"
#include "kit_imgui.hpp"

#include <imgui_internal.h>

namespace echo::shell {
namespace {

struct UiTextEntry {
    std::string text;
    std::string shortcut;
};

Fonts                                        g_fonts;
float                                        g_scale = 1.f;          // what px() multiplies by: DPI times text size
float                                        g_dpi_scale = 1.f;
float                                        g_atlas_scale = 1.f;    // the scale the font atlas was built at
ThemeOptions                                 g_options;
int                                          g_style_passes_due = 0;
std::map<std::string, UiTextEntry, std::less<>> g_text;
std::set<std::string, std::less<>>           g_missing;

// Lucide's private-use block; a static array because ImGui keeps the pointer until the atlas is rebuilt.
const ImWchar kIconRange[] = {ICON_MIN_LC, ICON_MAX_LC, 0};

// ImGui opens a font by its UTF-8 name; path::string() gives the ANSI code page, which a non-ASCII install folder
// (a user name with an accent) turns into a name ImGui cannot open, and 1.91 crashes on it.
std::string utf8_name(const std::filesystem::path& file) {
    const std::u8string name = file.u8string();
    return std::string(name.begin(), name.end());
}

// Western and Central European, Turkish, Greek, Cyrillic, Vietnamese, dashes and quotes, the euro sign. Every other
// letter comes from a Windows font once a text has it: all Chinese letters at once cost 1.5 s and 256 MB.
const ImWchar kTextRange[] = {0x20, 0x24F, 0x370, 0x52F, 0x1E00, 0x1EFF, 0x2010, 0x2027, 0x20AC, 0x20AC, 0};

struct WindowsFont {
    const wchar_t*       file;
    std::set<ImWchar>    letters;   // seen in a text and not in the editor's own fonts
    std::vector<ImWchar> ranges;    // `letters` as ImGui wants them, for the atlas's lifetime
    std::string          bytes;     // read once, when it is first needed
};
WindowsFont g_korean{L"malgun.ttf"};
WindowsFont g_chinese_japanese{L"msyh.ttc"};
WindowsFont g_other_letters{L"segoeui.ttf"};
bool        g_letters_due = false;   // the atlas lacks a letter that a Windows font may have

WindowsFont& windows_font_for(ImWchar letter) {
    const auto within = [letter](ImWchar first, ImWchar last) { return letter >= first && letter <= last; };
    if (within(0x1100, 0x11FF) || within(0x3130, 0x318F) || within(0xA960, 0xA97F) || within(0xAC00, 0xD7FF)) return g_korean;
    if (within(0x2E80, 0x9FFF) || within(0xF900, 0xFAFF) || within(0xFE30, 0xFE4F) || within(0xFF00, 0xFFEF)) return g_chinese_japanese;
    return g_other_letters;
}

void on_missing_letter(ImWchar letter) {
    const bool icon = letter >= 0xE000 && letter <= 0xF8FF;
    if (letter <= 0xFF || icon) return;
    // A letter no font has stays '?' and is asked for once only.
    if (windows_font_for(letter).letters.insert(letter).second) g_letters_due = true;
}

void prepare_windows_font(WindowsFont& font) {
    if (font.letters.empty()) return;
    font.ranges.clear();
    for (const ImWchar letter : font.letters) font.ranges.insert(font.ranges.end(), {letter, letter});
    font.ranges.push_back(0);
    if (!font.bytes.empty()) return;
    wchar_t windows[MAX_PATH]{};
    if (GetWindowsDirectoryW(windows, MAX_PATH) == 0) return;
    std::ifstream in(std::filesystem::path(windows) / L"Fonts" / font.file, std::ios::binary);
    font.bytes.assign(std::istreambuf_iterator<char>(in), {});
}

void merge_windows_font(WindowsFont& font, float px) {
    if (font.letters.empty() || font.bytes.empty()) return;
    ImFontConfig config;
    config.MergeMode = true;
    config.PixelSnapH = true;
    config.FontDataOwnedByAtlas = false;
    ImGui::GetIO().Fonts->AddFontFromMemoryTTF(font.bytes.data(), static_cast<int>(font.bytes.size()), px, &config, font.ranges.data());
}

ImFont* add_font(const std::filesystem::path& file, float px, const std::filesystem::path& icons,
                 float icon_px) {
    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig text_config;
    text_config.OversampleH = 2;
    text_config.PixelSnapH = true;
    ImFont* font = io.Fonts->AddFontFromFileTTF(utf8_name(file).c_str(), px, &text_config, kTextRange);
    if (font == nullptr) return font;
    for (WindowsFont* more : {&g_korean, &g_chinese_japanese, &g_other_letters}) merge_windows_font(*more, px);
    if (icons.empty()) return font;

    ImFontConfig icon_config;
    icon_config.MergeMode = true;
    icon_config.PixelSnapH = true;
    icon_config.GlyphMinAdvanceX = icon_px;
    // Lucide glyphs sit on the baseline of a 24-unit box; nudging them down centres them on Inter's
    // x-height instead of floating above it.
    icon_config.GlyphOffset = ImVec2(0.f, std::round((icon_px - px) * 0.5f + px * 0.08f));
    io.Fonts->AddFontFromFileTTF(utf8_name(icons).c_str(), icon_px, &icon_config, kIconRange);
    return font;
}

// The gizmo icons alone, as an ImGui range list (each codepoint a range of one); static for the atlas's lifetime.
const ImWchar* gizmo_icon_ranges() {
    static const std::vector<ImWchar> ranges = [] {
        std::vector<ImWchar> out;
        for (const ImWchar c : echo::ui::gizmo_icon_codepoints()) {
            out.push_back(c);
            out.push_back(c);
        }
        out.push_back(0);
        return out;
    }();
    return ranges.data();
}

ImFont* add_icon_font(const std::filesystem::path& icons, float px) {
    ImFontConfig config;
    config.PixelSnapH = true;
    return ImGui::GetIO().Fonts->AddFontFromFileTTF(utf8_name(icons).c_str(), px, &config, gizmo_icon_ranges());
}

float scale_for(float dpi_scale, const ThemeOptions& options) {
    return std::max(dpi_scale * static_cast<float>(options.text_percent) / 100.f, 0.5f);
}

void apply_token_options(const ThemeOptions& options) {
    const tok::RolePalette& roles = options.palette == Palette::ColourBlind ? tok::kColourBlindRoles : tok::kStandardRoles;
    tok::ok = roles.ok;
    tok::warn = roles.warn;
    tok::error = roles.error;
    tok::axis_x = roles.axis_x;
    tok::axis_y = roles.axis_y;
    tok::axis_z = roles.axis_z;
    tok::team_blue = roles.team_blue;
    tok::team_orange = roles.team_orange;
    tok::chip_ok = roles.chip_ok;
    tok::chip_warn = roles.chip_warn;
    tok::chip_error = roles.chip_error;
    tok::banner_warn = roles.banner_warn;
    tok::banner_error = roles.banner_error;

    const tok::TextTones& tones = options.high_contrast ? tok::kHighContrastText : tok::kStandardText;
    tok::text = tones.text;
    tok::text_2 = tones.text_2;
    tok::text_dim = tones.text_dim;
    tok::text_faint = tones.text_faint;
    tok::text_disabled = tones.text_disabled;
    tok::border = tones.border;
    tok::border_strong = tones.border_strong;
    tok::border_field = tones.border_field;
}

void apply_style(float scale) {
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle();

    style.WindowPadding = ImVec2(kit::size::panel_pad, kit::size::panel_pad);
    style.FramePadding = ImVec2(8, 5);
    style.ItemSpacing = ImVec2(8, 6);
    style.ItemInnerSpacing = ImVec2(6, 6);
    style.CellPadding = ImVec2(6, 4);
    style.IndentSpacing = 14;
    style.ScrollbarSize = 12;
    style.GrabMinSize = 10;
    style.WindowRounding = 0;
    style.ChildRounding = kit::size::r_card;
    style.FrameRounding = kit::size::r_field;
    style.PopupRounding = kit::size::r_popup;
    style.ScrollbarRounding = 6;
    style.GrabRounding = kit::size::r_field;
    style.TabRounding = 6;
    style.WindowBorderSize = 1;
    style.ChildBorderSize = 1;
    style.PopupBorderSize = 1;
    style.FrameBorderSize = 0;
    style.TabBorderSize = 0;
    style.TabBarBorderSize = 1;
    style.TabBarOverlineSize = 2;
    style.DockingSeparatorSize = 2;
    style.WindowMenuButtonPosition = ImGuiDir_None;
    style.SeparatorTextBorderSize = 1;
    style.WindowTitleAlign = ImVec2(0.f, 0.5f);
    style.ScaleAllSizes(scale);
    // ScaleAllSizes truncates; a frame is exactly field_h tall around the 13 px body font.

    ImVec4* c = style.Colors;
    const auto set = [&](ImGuiCol slot, ImU32 colour, float alpha = 1.f) {
        c[slot] = to_vec4(colour);
        c[slot].w = alpha;
    };
    set(ImGuiCol_Text, tok::text);
    set(ImGuiCol_TextDisabled, tok::text_disabled);
    set(ImGuiCol_WindowBg, tok::bg_panel);
    set(ImGuiCol_ChildBg, tok::bg_panel, 0.f);
    set(ImGuiCol_PopupBg, tok::bg_card);
    set(ImGuiCol_Border, tok::border);
    set(ImGuiCol_BorderShadow, tok::bg_base, 0.f);
    set(ImGuiCol_FrameBg, tok::box_off);
    set(ImGuiCol_FrameBgHovered, tok::box_hover);
    set(ImGuiCol_FrameBgActive, tok::box_hover);
    set(ImGuiCol_TitleBg, tok::bg_base);
    set(ImGuiCol_TitleBgActive, tok::bg_base);
    set(ImGuiCol_TitleBgCollapsed, tok::bg_base);
    set(ImGuiCol_MenuBarBg, tok::bg_base);
    set(ImGuiCol_ScrollbarBg, tok::bg_panel, 0.f);
    set(ImGuiCol_ScrollbarGrab, tok::bg_active);
    set(ImGuiCol_ScrollbarGrabHovered, tok::text_disabled);
    set(ImGuiCol_ScrollbarGrabActive, tok::text_dim);
    set(ImGuiCol_CheckMark, tok::accent);
    set(ImGuiCol_DockingEmptyBg, tok::bg_app);
    set(ImGuiCol_SliderGrab, tok::accent);
    set(ImGuiCol_SliderGrabActive, tok::accent_pressed);
    set(ImGuiCol_Button, tok::bg_raised);
    set(ImGuiCol_ButtonHovered, tok::bg_hover);
    set(ImGuiCol_ButtonActive, tok::bg_active);
    set(ImGuiCol_Header, tok::bg_selected);
    set(ImGuiCol_HeaderHovered, tok::bg_hover);
    set(ImGuiCol_HeaderActive, tok::bg_active);
    set(ImGuiCol_Separator, tok::border);
    set(ImGuiCol_SeparatorHovered, tok::accent_hover);
    set(ImGuiCol_SeparatorActive, tok::accent);
    set(ImGuiCol_ResizeGrip, tok::bg_base, 0.f);
    set(ImGuiCol_ResizeGripHovered, tok::accent_hover);
    set(ImGuiCol_ResizeGripActive, tok::accent);
    set(ImGuiCol_Tab, tok::bg_panel);
    set(ImGuiCol_TabHovered, tok::bg_hover);
    set(ImGuiCol_TabSelected, tok::bg_hover);
    set(ImGuiCol_TabSelectedOverline, tok::accent);
    set(ImGuiCol_TabDimmed, tok::bg_panel);
    set(ImGuiCol_TabDimmedSelected, tok::bg_hover);
    set(ImGuiCol_TabDimmedSelectedOverline, tok::border);
    set(ImGuiCol_DockingPreview, tok::accent, 0.55f);
    set(ImGuiCol_PlotLines, tok::text_dim);
    set(ImGuiCol_PlotLinesHovered, tok::accent);
    set(ImGuiCol_PlotHistogram, tok::accent);
    set(ImGuiCol_PlotHistogramHovered, tok::accent_hover);
    set(ImGuiCol_TableHeaderBg, tok::bg_card);
    set(ImGuiCol_TableBorderStrong, tok::border);
    set(ImGuiCol_TableBorderLight, tok::border, 0.6f);
    set(ImGuiCol_TableRowBg, tok::bg_panel, 0.f);
    set(ImGuiCol_TableRowBgAlt, tok::bg_raised, 0.35f);
    set(ImGuiCol_TextLink, tok::link);
    set(ImGuiCol_TextSelectedBg, tok::accent, 0.35f);
    set(ImGuiCol_DragDropTarget, tok::accent);
    set(ImGuiCol_NavCursor, tok::accent);
    set(ImGuiCol_NavWindowingHighlight, tok::accent);
    set(ImGuiCol_NavWindowingDimBg, tok::bg_base, 0.6f);
    set(ImGuiCol_ModalWindowDimBg, tok::bg_base, 0.6f);
}

}  // namespace

ImVec4 to_vec4(ImU32 colour) { return ImGui::ColorConvertU32ToFloat4(colour); }

bool apply_theme(const ThemeOptions& options, const std::filesystem::path& ui_dir, float dpi_scale, std::string& error) {
    g_options = options;
    apply_token_options(g_options);
    g_dpi_scale = dpi_scale;
    g_scale = scale_for(dpi_scale, g_options);
    g_atlas_scale = g_scale;
    g_letters_due = false;
    g_style_passes_due = 0;
    apply_style(g_scale);
    kit::register_card_settings();

    ImGuiIO& io = ImGui::GetIO();
    io.FontGlobalScale = 1.f;
    io.Fonts->Clear();
    g_fonts = {};

    const std::filesystem::path inter = ui_dir / "Inter-Regular.ttf";
    const std::filesystem::path inter_bold = ui_dir / "Inter-SemiBold.ttf";
    const std::filesystem::path mono = ui_dir / "JetBrainsMono-Regular.ttf";
    const std::filesystem::path icons = ui_dir / "lucide.ttf";
    std::error_code ec;
    for (const std::filesystem::path* file : {&inter, &inter_bold, &mono, &icons}) {
        if (!std::filesystem::exists(*file, ec)) {
            error = "Font file " + echo::path_utf8(*file) + " is missing; using the built-in font.";
            ImFontConfig fallback;
            fallback.SizePixels = std::round(13.f * g_scale);
            g_fonts.ui = g_fonts.title = g_fonts.status = g_fonts.caption = g_fonts.heading = g_fonts.display = g_fonts.mono =
                io.Fonts->AddFontDefault(&fallback);
            return false;
        }
    }

    echo_on_missing_letter = on_missing_letter;
    for (WindowsFont* more : {&g_korean, &g_chinese_japanese, &g_other_letters}) prepare_windows_font(*more);

    const float s = g_scale;
    g_fonts.ui = add_font(inter, std::round(14 * s), icons, std::round(16 * s));
    g_fonts.title = add_font(inter_bold, std::round(14 * s), icons, std::round(16 * s));
    g_fonts.status = add_font(inter, std::round(12 * s), icons, std::round(13 * s));
    g_fonts.caption = add_font(inter_bold, std::round(11 * s), {}, 0);
    g_fonts.heading = add_font(inter_bold, std::round(15 * s), icons, std::round(16 * s));
    g_fonts.display = add_font(inter_bold, std::round(20 * s), icons, std::round(20 * s));
    g_fonts.mono = add_font(mono, std::round(13 * s), {}, 0);
    g_fonts.gizmo = add_icon_font(icons, std::round(18 * s));
    g_fonts.gizmo_large = add_icon_font(icons, std::round(27 * s));
    io.FontDefault = g_fonts.ui;
    return true;
}

const Fonts& fonts() { return g_fonts; }
float        ui_scale() { return g_scale; }

void set_theme_options(const ThemeOptions& options) {
    if (options == g_options) return;
    g_options = options;
    apply_token_options(options);
    // A style rebuild under a pushed style var is undone by its pop; the second pass, a frame later, settles it.
    g_style_passes_due = 2;
}

const ThemeOptions& theme_options() { return g_options; }

void apply_pending_theme() {
    if (g_style_passes_due == 0) return;
    --g_style_passes_due;
    g_scale = scale_for(g_dpi_scale, g_options);
    ImGui::GetIO().FontGlobalScale = g_scale / g_atlas_scale;
    apply_style(g_scale);
}

bool theme_fonts_stale() { return g_letters_due || g_scale != g_atlas_scale; }

// A packet's rows (WAVE7 5.3 item 6): same columns as the table, but a key the table or an earlier fragment already
// has, or text naming something by a raw id, refuses the file.
static bool read_ui_text_fragment(const std::filesystem::path& file, std::string& error) {
    std::ifstream in(file);
    std::string   line;
    for (int number = 1; std::getline(in, line); ++number) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::size_t tab = line.find('\t');
        std::string       problem = tab == std::string::npos ? std::string("expected key<TAB>text[<TAB>shortcut]") : ui::fragment_row_problem(line);
        if (problem.empty()) {
            const std::size_t tab2 = line.find('\t', tab + 1);
            UiTextEntry       entry;
            entry.text = line.substr(tab + 1, tab2 == std::string::npos ? std::string::npos : tab2 - tab - 1);
            if (tab2 != std::string::npos) entry.shortcut = line.substr(tab2 + 1);
            const std::string key = line.substr(0, tab);
            if (!g_text.emplace(key, std::move(entry)).second && !ui::text_fragment_mutant("fragment-duplicate-accepted"))
                problem = "duplicate key '" + key + "'";
        }
        if (!problem.empty()) {
            error = "UI text table " + echo::path_utf8(file) + " line " + std::to_string(number) + ": " + problem + ".";
            return false;
        }
    }
    return true;
}

bool load_ui_text(const std::filesystem::path& file, std::string& error) {
    std::ifstream in(file);
    if (!in) {
        error = "UI text table " + echo::path_utf8(file) + " could not be read; tooltips show their keys.";
        return false;
    }
    g_text.clear();
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        const std::size_t tab2 = line.find('\t', tab + 1);
        UiTextEntry entry;
        entry.text = line.substr(tab + 1, tab2 == std::string::npos ? std::string::npos : tab2 - tab - 1);
        if (tab2 != std::string::npos) entry.shortcut = line.substr(tab2 + 1);
        g_text[line.substr(0, tab)] = std::move(entry);
    }
    for (const std::filesystem::path& fragment : ui::text_fragments(file)) {
        if (!read_ui_text_fragment(fragment, error)) return false;
    }
    return true;
}

const char* ui_text(std::string_view key) {
    if (const auto it = g_text.find(key); it != g_text.end()) return it->second.text.c_str();
    // emplace builds its node before it finds the key, so look first: a drawn control asks every frame.
    if (const auto it = g_missing.find(key); it != g_missing.end()) return it->c_str();
    return g_missing.emplace(key).first->c_str();
}

const char* ui_text_or(std::string_view key, const char* fallback) {
    const auto it = g_text.find(key);
    return it != g_text.end() ? it->second.text.c_str() : fallback;
}

const char* ui_shortcut(std::string_view key) {
    const auto it = g_text.find(key);
    return it != g_text.end() ? it->second.shortcut.c_str() : "";
}

const std::set<std::string, std::less<>>& missing_ui_text() { return g_missing; }

void item_tooltip(std::string_view key) {
    // Looked up before the hover test so every drawn control is checked against the table each frame.
    const char* text = ui_text(key);
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) return;
    const char* shortcut = ui_shortcut(key);
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.f);
    kit::TextUnformatted(kit::gated_text(text));
    ImGui::PopTextWrapPos();
    if (shortcut[0] != '\0') {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
        kit::TextUnformatted(kit::text(shortcut));
        ImGui::PopStyleColor();
    }
    ImGui::EndTooltip();
}

void item_tooltip(std::string_view key, const std::function<std::string(std::string_view text)>& fill) {
    const char* text = ui_text(key);
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) return;
    const std::string shown = fill(text);
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.f);
    kit::TextUnformatted(kit::gated_text(shown.c_str()));
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

namespace {
double g_copied_until = 0.0;
}

void copy_to_clipboard(const ClipboardData& data) {
    kit::SetClipboard(data);
    g_copied_until = ImGui::GetTime() + 1.0;
}

void draw_copied_note() {
    if (ImGui::GetTime() < g_copied_until) kit::SetTooltip("Copied");
}

bool copy_menu_item(const char* label, const ClipboardData& data) {
    if (!kit::MenuItem(kit::gated_label(label))) return false;
    copy_to_clipboard(data);
    return true;
}

void copy_context_menu(std::string_view text, const char* str_id) {
    if (!ImGui::BeginPopupContextItem(str_id)) return;
    copy_menu_item(ICON_LC_COPY "  Copy", ClipboardData(text));
    ImGui::EndPopup();
}

void copyable_text(const char* id, std::string_view text, ImU32 colour) {
    if (text.find('\n') != std::string_view::npos) {   // a single-line field would hide the rest
        copyable_wrapped(id, text, colour);
        return;
    }
    thread_local std::string buffer;   // ImGui wants a char*; ReadOnly means it never writes to it
    buffer.assign(text);
    // The current line's baseline offset as vertical padding puts the glyphs exactly where Text would.
    const float baseline = ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset;
    const float width = std::min(ImGui::CalcTextSize(buffer.c_str()).x + 2.f, ImGui::GetContentRegionAvail().x);
    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.f, baseline));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(0, 0, 0, 0));
    if (colour != 0) ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::SetNextItemWidth(std::max(width, 1.f));   // a width of 0 or less would mean "to the right edge"
    kit::InputText(kit::label("##copyable"), buffer.data(), buffer.size() + 1,
                     ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_AutoSelectAll);
    ImGui::PopStyleColor(colour != 0 ? 4 : 3);
    ImGui::PopStyleVar(2);
    copy_context_menu(text);
    ImGui::PopID();
}

void copyable_wrapped(const char* id, std::string_view text, ImU32 colour) {
    if (colour != 0) ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::PushTextWrapPos(0.f);
    kit::TextUnformatted(kit::gated_text(text.data(), text.data() + text.size()));
    ImGui::PopTextWrapPos();
    if (colour != 0) ImGui::PopStyleColor();
    copy_context_menu(text, id);
}

void empty_hint(const char* icon, const char* text) { kit::EmptyState(ui::shown_text(icon), nullptr, ui::shown_text(text)); }

MonoFont::MonoFont() { ImGui::PushFont(fonts().mono); }
MonoFont::~MonoFont() { ImGui::PopFont(); }

}  // namespace echo::shell
