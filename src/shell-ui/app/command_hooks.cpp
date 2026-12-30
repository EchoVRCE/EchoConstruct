#include "command_hooks.hpp"

#include <algorithm>
#include <array>
#include <optional>

#include "agent/gui_parity.hpp"
#include "commands.hpp"
#include "prefs_hooks.hpp"

namespace echo::agent {
extern bool g_mutant_ext_parity_unchecked;   // gui_actions.cpp
}

namespace echo::shell {
namespace {

constexpr std::array<std::string_view, 7> kMenus{"File", "Edit", "Edit/Select", "View", "View/Debug", "Gameplay", "Graph"};

bool phantom_run(Shell&) { return false; }
constexpr ExtCommand kPhantom{"w7.phantom", "Edit", "Unregistered", "", "view:must-fail arm", phantom_run, nullptr, nullptr};

struct CommandRegistry {
    std::vector<ExtCommand>    registered;
    std::vector<ExtCommand>    accepted;
    std::vector<ImGuiKeyChord> chords;     // accepted[i]'s key, 0 for none
    std::vector<std::string>   problems;
    std::vector<std::string>   palette_text;   // accepted[i]'s label and key, NUL-terminated for the palette
    std::vector<ExtPaletteRow> palette;
    std::string                mutant;
    bool                       checked{};
};

CommandRegistry& command_registry() {
    static CommandRegistry r;
    return r;
}

bool id_is_plain(std::string_view id) {
    return !id.empty() && std::ranges::all_of(id, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_'; });
}

// Why `command` cannot be offered, or "" with its key in `chord`. `taken` holds the keys of the commands accepted so far.
std::string refusal(std::string_view mutant, const ExtCommand& command, std::span<const ExtCommand> earlier,
                    std::span<const ImGuiKeyChord> taken, ImGuiKeyChord& chord) {
    chord = 0;
    if (!id_is_plain(command.id)) return "its id must be lower-case words joined by '.' or '_'";
    if (mutant != "ext-id-unchecked" && std::ranges::any_of(earlier, [&](const ExtCommand& e) { return e.id == command.id; }))
        return "another command already has this id";
    if (std::ranges::find(kMenus, command.menu) == kMenus.end()) return "'" + std::string(command.menu) + "' is not a menu commands can join";
    if (command.label.empty()) return "it has no label";
    if (command.run == nullptr) return "it has nothing to run";
    if (!agent::g_mutant_ext_parity_unchecked && (command.parity.starts_with("gap:") || !agent::parity_path_registered(command.parity)))
        return "the assistant cannot reach it: '" + std::string(command.parity) + "' is not registered";
    if (command.shortcut.empty()) return {};
    const std::optional<ImGuiKeyChord> parsed = parse_chord(command.shortcut);
    if (!parsed || *parsed == 0) return "'" + std::string(command.shortcut) + "' is not a key";
    if (const char* reserved = reserved_chord_reason(*parsed); reserved != nullptr) return std::string(command.shortcut) + ": " + reserved;
    if (mutant != "ext-chord-unchecked") {
        for (const CommandInfo& info : command_table()) {
            if (info.chord == *parsed || info.chord2 == *parsed) return std::string(command.shortcut) + " already runs " + info.label;
        }
    }
    if (const auto clash = std::ranges::find(taken, *parsed); clash != taken.end())
        return std::string(command.shortcut) + " already runs " + std::string(earlier[static_cast<std::size_t>(clash - taken.begin())].label);
    chord = *parsed;
    return {};
}

// Splits `registered`, in order, into the commands that are offered (with their keys) and one line per refused one.
void sort_out(std::string_view mutant, std::span<const ExtCommand> registered, std::vector<ExtCommand>& accepted,
              std::vector<ImGuiKeyChord>& chords, std::vector<std::string>& problems) {
    for (const ExtCommand& command : registered) {
        ImGuiKeyChord     chord = 0;
        const std::string why = refusal(mutant, command, accepted, chords, chord);
        if (!why.empty()) {
            problems.push_back("command '" + std::string(command.id) + "' (" + std::string(command.label) + ") is not offered: " + why);
            continue;
        }
        accepted.push_back(command);
        chords.push_back(chord);
    }
}

// Runs on the first use after a registration, so every static registration, op and entity kind exists by then.
CommandRegistry& checked_commands() {
    CommandRegistry& r = command_registry();
    if (r.checked) return r;
    r.accepted.clear();
    r.chords.clear();
    r.problems.clear();
    sort_out(r.mutant, r.registered, r.accepted, r.chords, r.problems);
    if (r.mutant == "ext-menu-draws-unregistered") {
        r.accepted.push_back(kPhantom);
        r.chords.push_back(0);
    }
    // Stable by menu: "Edit" sorts before "Edit/Select", so a menu's own items come before its submenus.
    std::vector<std::size_t> order(r.accepted.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) { return r.accepted[a].menu < r.accepted[b].menu; });
    std::vector<ExtCommand>    commands;
    std::vector<ImGuiKeyChord> chords;
    for (std::size_t i : order) {
        commands.push_back(r.accepted[i]);
        chords.push_back(r.chords[i]);
    }
    r.accepted = std::move(commands);
    r.chords = std::move(chords);
    r.palette.clear();
    r.palette_text.clear();
    if (r.mutant != "ext-palette-omits-commands") {
        for (const ExtCommand& command : r.accepted) {
            r.palette_text.emplace_back(command.label);
            r.palette_text.emplace_back(command.shortcut);
        }
        for (std::size_t i = 0; i < r.accepted.size(); ++i)
            r.palette.push_back({r.palette_text[2 * i].c_str(), r.palette_text[2 * i + 1].c_str(), &r.accepted[i]});
    }
    r.checked = true;
    return r;
}

}  // namespace

ExtCommandRegistration::ExtCommandRegistration(const ExtCommand& command) {
    CommandRegistry& r = command_registry();
    r.registered.push_back(command);
    r.checked = false;
}

std::span<const ExtCommand> ext_commands() { return checked_commands().accepted; }

std::vector<std::string> ext_command_problems() { return checked_commands().problems; }

std::vector<std::string> ext_command_refusals(std::span<const ExtCommand> commands) {
    std::vector<ExtCommand>    accepted;
    std::vector<ImGuiKeyChord> chords;
    std::vector<std::string>   problems;
    sort_out(command_registry().mutant, commands, accepted, chords, problems);
    return problems;
}

std::span<const ExtPaletteRow> ext_palette_rows() { return checked_commands().palette; }

std::size_t ext_menu_item_count(std::string_view menu) {
    std::size_t count = 0;
    for (const ExtCommand& command : ext_commands()) {
        const std::string_view at = command.menu;
        count += at == menu || (at.size() > menu.size() && at.starts_with(menu) && at[menu.size()] == '/');
    }
    return count;
}

bool run_ext_shortcuts(Shell& s) {
    const CommandRegistry& r = checked_commands();
    for (std::size_t i = 0; i < r.accepted.size(); ++i) {
        if (r.chords[i] == 0 || !ImGui::IsKeyChordPressed(r.chords[i])) continue;
        const ExtCommand& command = r.accepted[i];
        if (command.unavailable != nullptr && !command.unavailable(s).empty()) continue;
        command.run(s);
        return true;
    }
    return false;
}

void set_ext_command_mutant(std::string_view arm) {
    CommandRegistry& r = command_registry();
    r.mutant = arm;
    r.checked = false;
}

}  // namespace echo::shell
