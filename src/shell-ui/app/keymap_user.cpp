#include "keymap_user.hpp"

#include <algorithm>
#include <bitset>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <utility>
#include <vector>

#include <imgui_internal.h>

#include "commands.hpp"
#include "prefs_hooks.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
namespace {

constexpr std::size_t kCommandCount = static_cast<std::size_t>(Command::Count);

struct CommandName {
    Command          id;
    std::string_view name;
};
#define ECHO_COMMAND_NAME(x) CommandName{Command::x, #x}
// The settings file names a command by its enumerator, so a menu label can change without losing anyone's key.
constexpr std::array kCommandNames{
    ECHO_COMMAND_NAME(NewFromTemplate), ECHO_COMMAND_NAME(OpenProject), ECHO_COMMAND_NAME(Save), ECHO_COMMAND_NAME(SaveAs),
    ECHO_COMMAND_NAME(Export), ECHO_COMMAND_NAME(Play), ECHO_COMMAND_NAME(Exit), ECHO_COMMAND_NAME(Undo), ECHO_COMMAND_NAME(Redo),
    ECHO_COMMAND_NAME(Cut), ECHO_COMMAND_NAME(Copy), ECHO_COMMAND_NAME(Paste), ECHO_COMMAND_NAME(Duplicate), ECHO_COMMAND_NAME(Delete),
    ECHO_COMMAND_NAME(SelectAll), ECHO_COMMAND_NAME(Deselect), ECHO_COMMAND_NAME(FrameSelection), ECHO_COMMAND_NAME(ShowVolumes),
    ECHO_COMMAND_NAME(ResetLayout), ECHO_COMMAND_NAME(MoveTool), ECHO_COMMAND_NAME(RotateTool), ECHO_COMMAND_NAME(ScaleTool),
    ECHO_COMMAND_NAME(Shortcuts), ECHO_COMMAND_NAME(Setup), ECHO_COMMAND_NAME(About), ECHO_COMMAND_NAME(UserGuide),
    ECHO_COMMAND_NAME(AddSpawnBlue), ECHO_COMMAND_NAME(AddSpawnOrange), ECHO_COMMAND_NAME(AddSpawnSpectator),
    ECHO_COMMAND_NAME(AddSpawnSocial), ECHO_COMMAND_NAME(AddTriggerVolume), ECHO_COMMAND_NAME(AddTeleport),
    ECHO_COMMAND_NAME(BakeLighting), ECHO_COMMAND_NAME(BakeLightingPreview), ECHO_COMMAND_NAME(FitReflectionProbes),
    ECHO_COMMAND_NAME(ShowStaleLighting), ECHO_COMMAND_NAME(CycleVisibility), ECHO_COMMAND_NAME(OpenCommandSearch),
    ECHO_COMMAND_NAME(OpenAdd), ECHO_COMMAND_NAME(ModeBuild), ECHO_COMMAND_NAME(ModeLight), ECHO_COMMAND_NAME(ModeScript),
    ECHO_COMMAND_NAME(ModeScreens), ECHO_COMMAND_NAME(ModeGamemode), ECHO_COMMAND_NAME(ModePublish),
    ECHO_COMMAND_NAME(OpenPreferences), ECHO_COMMAND_NAME(ViewTop), ECHO_COMMAND_NAME(ViewFront), ECHO_COMMAND_NAME(ViewSide),
    ECHO_COMMAND_NAME(ViewPerspective), ECHO_COMMAND_NAME(HideSelection), ECHO_COMMAND_NAME(IsolateSelection),
    ECHO_COMMAND_NAME(ShowAll), ECHO_COMMAND_NAME(LockSelection), ECHO_COMMAND_NAME(SelectSimilar),
    ECHO_COMMAND_NAME(FindReplace), ECHO_COMMAND_NAME(PlacementOptions), ECHO_COMMAND_NAME(FaceMode),
    ECHO_COMMAND_NAME(PreviewBakedOnly), ECHO_COMMAND_NAME(SaveAsTemplate), ECHO_COMMAND_NAME(CopyDiagnostics),
    ECHO_COMMAND_NAME(SaveVersion), ECHO_COMMAND_NAME(Versions),
    ECHO_COMMAND_NAME(SolveLighting), ECHO_COMMAND_NAME(StopLightingSolve), ECHO_COMMAND_NAME(SelectTool),
};
#undef ECHO_COMMAND_NAME
static_assert(kCommandNames.size() == kCommandCount, "every Command needs its settings name");

constexpr bool names_in_enum_order() {
    for (std::size_t i = 0; i < kCommandNames.size(); ++i)
        if (kCommandNames[i].id != static_cast<Command>(i)) return false;
    return true;
}
static_assert(names_in_enum_order(), "command_name indexes the table by the enum");

constexpr ImGuiKeyChord kStock = -1;   // no user binding: the table's key applies

struct FileBinding {
    Command       id;
    ImGuiKeyChord chord;
    std::string   line;   // as read, kept if the binding is refused
};

InterfacePrefs                         g_prefs;
std::array<ImGuiKeyChord, kCommandCount> g_chords = [] {
    std::array<ImGuiKeyChord, kCommandCount> all{};
    all.fill(kStock);
    return all;
}();
std::vector<FileBinding> g_file_bindings;   // read, not yet checked against the command table
std::vector<std::string> g_kept_lines;      // lines this version does not use, written back as they were
bool                     g_loaded = false;
bool                     g_resolved = false;
bool                     g_unreadable = false;   // the file exists but did not open: never write over it
fs::path                 g_file;
std::string              g_notice;

void add_notice(const std::string& text) {
    if (!g_notice.empty()) g_notice += ' ';
    g_notice += text;
}

std::string_view trimmed(std::string_view text) {
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) text.remove_suffix(1);
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    return text;
}

std::optional<float> parse_float(std::string_view text) {
    float value = 0.f;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value)) return std::nullopt;
    return value;
}

float clamp_speed(float speed) { return std::clamp(speed, kMinMouseSpeed, kMaxMouseSpeed); }

u16 nearest_text_percent(float percent) {
    u16 best = kTextPercents.front();
    for (const u16 option : kTextPercents)
        if (std::abs(static_cast<float>(option) - percent) < std::abs(static_cast<float>(best) - percent)) best = option;
    return best;
}

// True when the line is a setting this version reads; the value is then applied.
bool read_setting(std::string_view key, std::string_view value) {
    InterfacePrefs& p = g_prefs;
    if (key == "text_size") {
        if (const std::optional<float> percent = parse_float(value)) p.theme.text_percent = nearest_text_percent(*percent);
        return true;
    }
    if (key == "palette") {
        if (value == "colour_blind" || value == "standard") p.theme.palette = value == "colour_blind" ? Palette::ColourBlind : Palette::Standard;
        return value == "colour_blind" || value == "standard";
    }
    if (key == "high_contrast") {
        p.theme.high_contrast = value == "1";
        return true;
    }
    if (key == "mouse.invert_y") {
        p.mouse.invert_y = value == "1";
        return true;
    }
    if (key == "mouse.orbit_speed" || key == "mouse.fly_speed") {
        const std::optional<float> speed = parse_float(value);
        if (!speed) return false;
        (key == "mouse.orbit_speed" ? p.mouse.orbit_speed : p.mouse.fly_speed) = clamp_speed(*speed);
        return true;
    }
    return false;
}

void write_line(std::ofstream& out, std::string_view key, std::string_view value) { out << key << '=' << value << '\n'; }

std::string speed_text(float speed) {
    char text[32];
    std::snprintf(text, sizeof text, "%.2f", speed);
    return text;
}

// The chords `id` would collide with: every other command's keys with the user's applied.
std::optional<Command> chord_owner(std::span<const CommandInfo> table, Command id, ImGuiKeyChord chord) {
    for (const CommandInfo& info : table) {
        if (info.id == id) continue;
        const std::size_t i = static_cast<std::size_t>(info.id);
        const bool        user = g_chords[i] != kStock;
        if ((user ? g_chords[i] : info.chord) == chord) return info.id;
        if (!user && info.chord2 == chord) return info.id;
    }
    return std::nullopt;
}

bool is_stock_key(std::span<const CommandInfo> table, Command id, ImGuiKeyChord chord) {
    return std::ranges::any_of(table, [&](const CommandInfo& info) { return info.id == id && (info.chord == chord || info.chord2 == chord); });
}

// Drops the line the file kept for `id`: read again, it would replace what the user just chose.
void drop_kept_line(Command id) {
    std::erase_if(g_kept_lines, [&](const std::string& line) {
        const std::size_t eq = line.find('=');
        return line.starts_with("key.") && eq != std::string::npos && command_by_name(trimmed(std::string_view(line).substr(4, eq - 4))) == id;
    });
}

const char* command_label(std::span<const CommandInfo> table, Command id) {
    for (const CommandInfo& info : table)
        if (info.id == id) return info.label;
    return command_name(id).data();
}

void ensure_loaded() {
    if (!g_loaded) load_interface_prefs(interface_prefs_file());
}

}  // namespace

ImGuiKeyChord effective_chord(Command id, ImGuiKeyChord stock) {
    ++g_key_lookups;
    const ImGuiKeyChord user = g_chords[static_cast<std::size_t>(id)];
    return user == kStock ? stock : user;
}

ImGuiKeyChord effective_second_chord(Command id, ImGuiKeyChord stock2) {
    return g_chords[static_cast<std::size_t>(id)] == kStock ? stock2 : 0;
}

std::string chord_text(ImGuiKeyChord chord) {
    if (chord == 0) return {};
    const ImGuiKey key = static_cast<ImGuiKey>(chord & ~ImGuiMod_Mask_);
    std::string    text;
    if ((chord & ImGuiMod_Ctrl) != 0) text += "Ctrl+";
    if ((chord & ImGuiMod_Shift) != 0) text += "Shift+";
    if ((chord & ImGuiMod_Alt) != 0) text += "Alt+";
    if ((chord & ImGuiMod_Super) != 0) text += "Super+";
    if (key != ImGuiKey_None) text += ImGui::GetKeyName(key);
    else if (!text.empty()) text.pop_back();
    return text;
}

std::optional<ImGuiKeyChord> parse_chord(std::string_view text) {
    text = trimmed(text);
    if (text == "None") return 0;
    ImGuiKeyChord mods = 0;
    for (bool stripped = true; stripped;) {
        stripped = false;
        for (const auto& [prefix, mod] : {std::pair{std::string_view("Ctrl+"), ImGuiMod_Ctrl}, std::pair{std::string_view("Shift+"), ImGuiMod_Shift},
                                          std::pair{std::string_view("Alt+"), ImGuiMod_Alt}, std::pair{std::string_view("Super+"), ImGuiMod_Super}}) {
            if (text.size() > prefix.size() && text.starts_with(prefix)) {
                mods |= mod;
                text.remove_prefix(prefix.size());
                stripped = true;
            }
        }
    }
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_Keyboard_END; ++key) {
        if (text == ImGui::GetKeyName(static_cast<ImGuiKey>(key))) return mods | key;
    }
    return std::nullopt;
}

const char* reserved_chord_reason(ImGuiKeyChord chord) {
    const ImGuiKey key = static_cast<ImGuiKey>(chord & ~ImGuiMod_Mask_);
    if (key == ImGuiKey_None || ImGui::IsLRModKey(key) || (key >= ImGuiKey_ReservedForModCtrl && key <= ImGuiKey_ReservedForModSuper))
        return "A shortcut needs a key besides Ctrl, Shift and Alt (Alt alone opens the app menu).";
    if (!ImGui::IsKeyboardKey(key)) return "Only keyboard keys can be shortcuts.";
    if (key == ImGuiKey_F4 && (chord & ImGuiMod_Alt) != 0) return "Alt+F4 closes the window.";
    if (key == ImGuiKey_Tab && (chord & ImGuiMod_Alt) == 0) return "Tab moves between fields, and Ctrl+Tab between windows.";
    return nullptr;
}

std::string_view command_name(Command id) { return kCommandNames[static_cast<std::size_t>(id)].name; }

std::optional<Command> command_by_name(std::string_view name) {
    for (const CommandName& entry : kCommandNames)
        if (entry.name == name) return entry.id;
    return std::nullopt;
}

fs::path interface_prefs_file() { return user_settings_file("echo_editor_interface.ini"); }

const InterfacePrefs& interface_prefs() {
    ensure_loaded();
    return g_prefs;
}

void set_interface_prefs(const InterfacePrefs& prefs, bool save) {
    ensure_loaded();
    g_prefs = prefs;
    g_prefs.mouse.orbit_speed = clamp_speed(prefs.mouse.orbit_speed);
    g_prefs.mouse.fly_speed = clamp_speed(prefs.mouse.fly_speed);
    g_prefs.theme.text_percent = nearest_text_percent(prefs.theme.text_percent);
    if (save) save_interface_prefs();
}

bool load_interface_prefs(const fs::path& file) {
    g_loaded = true;
    g_resolved = false;
    g_file = file;
    g_prefs = {};
    g_chords.fill(kStock);
    g_file_bindings.clear();
    g_kept_lines.clear();
    g_unreadable = false;
    std::error_code ec;
    if (file.empty() || !fs::exists(file, ec)) return true;
    std::ifstream in(file);
    if (!in) {
        g_unreadable = true;
        add_notice("The settings could not be read from " + echo::path_utf8(file) + ", so this session's Interface and Keys changes are not saved over it.");
        return false;
    }
    std::vector<std::string> unknown_commands;
    std::string              line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) {
            if (!line.empty()) g_kept_lines.push_back(line);
            continue;
        }
        const std::string_view key = trimmed(std::string_view(line).substr(0, eq));
        const std::string_view value = trimmed(std::string_view(line).substr(eq + 1));
        if (!key.starts_with("key.")) {
            if (!read_setting(key, value)) g_kept_lines.push_back(line);
            continue;
        }
        const std::optional<Command>       id = command_by_name(key.substr(4));
        const std::optional<ImGuiKeyChord> chord = parse_chord(value);
        if (!id || !chord) {
            unknown_commands.emplace_back(key.substr(4));
            g_kept_lines.push_back(line);
            continue;
        }
        std::erase_if(g_file_bindings, [&](const FileBinding& b) { return b.id == *id; });
        g_file_bindings.push_back({*id, *chord, line});
    }
    if (!unknown_commands.empty()) {
        std::string names;
        for (const std::string& name : unknown_commands) names += (names.empty() ? "" : ", ") + name;
        add_notice("Keyboard shortcuts left as they were for " + std::to_string(unknown_commands.size()) +
                   " line(s) this version cannot use (" + names + "); the settings file keeps them.");
    }
    return true;
}

void resolve_key_bindings(std::span<const CommandInfo> table) {
    ensure_loaded();
    if (g_resolved) return;
    g_resolved = true;
    std::vector<std::string> refused;
    const auto               refuse = [&](const FileBinding& binding, const std::string& why) {
        g_chords[static_cast<std::size_t>(binding.id)] = kStock;
        g_kept_lines.push_back(binding.line);
        refused.push_back(chord_text(binding.chord) + " for " + command_label(table, binding.id) + " (" + why + ")");
    };
    // Every key goes in before any is checked: two commands may have swapped theirs.
    std::erase_if(g_file_bindings, [&](const FileBinding& binding) {
        const bool reserved = binding.chord != 0 && reserved_chord_reason(binding.chord) != nullptr;
        if (reserved) refuse(binding, "reserved");
        else g_chords[static_cast<std::size_t>(binding.id)] = binding.chord;
        return reserved;
    });
    // A refused command gets its stock key back, which another line may have taken: look again until nothing changes.
    for (bool again = true; again;) {
        again = false;
        // From the last line up, so the first of two equal keys stays.
        for (std::size_t i = g_file_bindings.size(); i-- > 0;) {
            const FileBinding& binding = g_file_bindings[i];
            if (binding.chord == 0 || is_stock_key(table, binding.id, binding.chord)) continue;
            std::optional<Command> owner = chord_owner(table, binding.id, binding.chord);
            // Q was free in 0.2.1: a key the user gave it there wins over the newer Select.
            ImGuiKeyChord& select = g_chords[static_cast<std::size_t>(Command::SelectTool)];
            if (owner == Command::SelectTool && select == kStock) {
                select = 0;
                owner = chord_owner(table, binding.id, binding.chord);
            }
            if (!owner) continue;
            refuse(binding, std::string(command_label(table, *owner)) + " uses it");
            g_file_bindings.erase(g_file_bindings.begin() + static_cast<std::ptrdiff_t>(i));
            again = true;
        }
    }
    g_file_bindings.clear();
    if (!refused.empty()) {
        std::string list;
        for (const std::string& r : refused) list += (list.empty() ? "" : "; ") + r;
        add_notice("Keyboard shortcuts not applied because the key is taken: " + list + ". Change them in Settings > Keys.");
    }
}

bool save_interface_prefs() {
    if (g_unreadable || g_file.empty()) return false;
    const fs::path temp = fs::path(g_file).concat(".tmp");
    {
        std::ofstream out(temp, std::ios::trunc);
        if (!out) {
            add_notice("The settings could not be written to " + echo::path_utf8(g_file) + "; the change lasts until the editor closes.");
            return false;
        }
        const InterfacePrefs& p = g_prefs;
        write_line(out, "text_size", std::to_string(p.theme.text_percent));
        write_line(out, "palette", p.theme.palette == Palette::ColourBlind ? "colour_blind" : "standard");
        write_line(out, "high_contrast", p.theme.high_contrast ? "1" : "0");
        write_line(out, "mouse.invert_y", p.mouse.invert_y ? "1" : "0");
        write_line(out, "mouse.orbit_speed", speed_text(p.mouse.orbit_speed));
        write_line(out, "mouse.fly_speed", speed_text(p.mouse.fly_speed));
        std::bitset<kCommandCount> written;
        for (std::size_t i = 0; i < kCommandCount; ++i) {
            if (g_chords[i] == kStock) continue;
            written.set(i);
            write_line(out, "key." + std::string(kCommandNames[i].name), g_chords[i] == 0 ? std::string("None") : chord_text(g_chords[i]));
        }
        // Not yet resolved, the file's own bindings are still only in g_file_bindings.
        for (const FileBinding& binding : g_file_bindings)
            if (!written.test(static_cast<std::size_t>(binding.id))) out << binding.line << '\n';
        for (const std::string& line : g_kept_lines) out << line << '\n';
        if (!out.flush()) return false;
    }
    std::error_code ec;
    fs::rename(temp, g_file, ec);
    if (ec) {
        add_notice("The settings could not replace " + echo::path_utf8(g_file) + " (" + ec.message() + "); the change lasts until the editor closes.");
        return false;
    }
    return true;
}

std::string take_interface_prefs_notice() { return std::exchange(g_notice, {}); }

KeyBindResult bind_key(std::span<const CommandInfo> table, Command id, ImGuiKeyChord chord) {
    resolve_key_bindings(table);
    if (const char* reserved = reserved_chord_reason(chord)) return {.refusal = reserved};
    if (!g_keys_mutant_allow_collision) {
        if (const std::optional<Command> owner = chord_owner(table, id, chord)) {
            return {.taken_by = owner,
                    .refusal = chord_text(chord) + " already runs " + command_label(table, *owner) + ". Pick another key, or give " +
                               command_label(table, *owner) + " a different one first."};
        }
    }
    g_chords[static_cast<std::size_t>(id)] = chord;
    drop_kept_line(id);
    save_interface_prefs();
    return {.ok = true};
}

void unbind_key(Command id) {
    ensure_loaded();
    g_chords[static_cast<std::size_t>(id)] = 0;
    drop_kept_line(id);
    save_interface_prefs();
}

void reset_key(Command id) {
    ensure_loaded();
    g_chords[static_cast<std::size_t>(id)] = kStock;
    drop_kept_line(id);
    save_interface_prefs();
}

void reset_all_keys() {
    ensure_loaded();
    g_chords.fill(kStock);
    g_file_bindings.clear();
    // Lines for commands a newer version has stay: Reset all is about this version's keys.
    std::erase_if(g_kept_lines, [](const std::string& line) {
        const std::size_t eq = line.find('=');
        return line.starts_with("key.") && eq != std::string::npos && command_by_name(trimmed(std::string_view(line).substr(4, eq - 4)));
    });
    save_interface_prefs();
}

bool key_is_user_bound(Command id) { return g_chords[static_cast<std::size_t>(id)] != kStock; }

}  // namespace echo::shell
