#include <ui/audio_parts.hpp>

#include <algorithm>
#include <memory>
#include <string>

namespace echo::ui {
namespace {

bool g_labels_show_ids = false;
bool g_labels_show_level_stems = false;
LevelDisplayName g_level_display_name = nullptr;

bool numbered(const SoundEvent& e) { return e.name.empty() && e.stock_level.empty(); }

}  // namespace

void set_sound_labels_show_ids_for_test(bool on) noexcept { g_labels_show_ids = on; }
void set_sound_labels_show_level_stems_for_test(bool on) noexcept { g_labels_show_level_stems = on; }

void install_level_display_name(LevelDisplayName rule) noexcept { g_level_display_name = rule; }

std::string sound_level_name(std::string_view level) {
    if (g_labels_show_level_stems) return std::string(level);
    // The editor installs its rule before the census builds labels; a binary without it (the ui-only tests) names
    // no level rather than keep a second copy of the rule that could drift from it.
    return g_level_display_name != nullptr ? g_level_display_name(level) : std::string("a stock level");
}

std::string sound_event_label(const SoundEvent& e) {
    const std::string bank = e.bank.empty() ? std::string("Unnamed bank") : e.bank;
    if (g_labels_show_ids) return bank + " " + std::to_string(e.id);
    const std::string place = bank + " sound " + std::to_string(e.bank_number);
    if (e.name.empty() && !e.stock_level.empty()) return "Ambient sound of " + sound_level_name(e.stock_level) + " (" + place + ")";
    std::string label = e.name.empty() ? place : e.name + " (" + bank + ")";
    if (e.stock_ambient_tables > 0) label += " (stock ambient)";
    return label;
}

std::string aux_bus_label(const SoundEventCatalog& catalog, u32 bus) {
    if (catalog.empty()) return "an effect bus (the sound list is not read yet)";
    const std::span<const u32> buses = catalog.aux_buses();
    const auto it = std::ranges::lower_bound(buses, bus);
    if (it == buses.end() || *it != bus) return "an effect bus the game's sound banks do not define";
    if (g_labels_show_ids) return "Effect bus " + std::to_string(bus);
    return "Effect bus " + std::to_string(it - buses.begin() + 1);
}

std::string aux_bus_label(u32 bus) { return aux_bus_label(*sound_events(), bus); }

std::string sound_event_name(const SoundEventCatalog& catalog, u32 id) {
    if (const SoundEvent* e = catalog.find(id)) return e->label;
    return catalog.empty() ? "a sound (the sound list is not read yet)" : "a sound the game's sound banks do not define";
}

u32 numbered_sound_events(const SoundEventCatalog& catalog) {
    return static_cast<u32>(std::ranges::count_if(catalog.events(), numbered));
}

}  // namespace echo::ui
