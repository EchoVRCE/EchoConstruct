#pragma once
// Sounds the user imported from WAV files: stored beside the project, exported as the map's own bank.
#include <echo/foundation/primitives.hpp>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
namespace echo::ui {
struct CustomSoundIds { u32 sound{}, media{}, event{}, action{}, attenuation{}; friend bool operator==(const CustomSoundIds&, const CustomSoundIds&) = default; };
struct CustomSound {
    std::string    name;            // [A-Za-z0-9_]{1,63}; the label everywhere
    std::string    file;            // relative to the project dir: "sounds/<name>.wav"
    f32            volume_db{0.0f}; // -48..+12
    bool           positional_3d{false};
    f32            max_distance_m{30.0f};  // 1..500, used when 3D
    bool           loop{false};
    CustomSoundIds ids;
    friend bool operator==(const CustomSound&, const CustomSound&) = default;
};
struct CustomSoundSet {
    std::filesystem::path    project_dir;   // empty: the project was never saved
    std::string              bank_seed;     // "<seed>_sounds[#n]" chosen at first import; empty with no sounds
    u32                      bank_id{};     // wwise_id(bank_seed)
    u64                      bank_name{};   // data_name_key(bank_seed)
    std::vector<CustomSound> sounds;        // sorted by name
    const CustomSound* find(std::string_view name) const noexcept;
    std::filesystem::path wav_path(const CustomSound& s) const { return project_dir / s.file; }
    bool empty() const noexcept { return sounds.empty(); }
};
// Every id the game's banks use (HIRC, DIDX media, BKHD), sorted and unique. Computed once per corpus on a
// worker (request_ at startup); a later call returns the cached vector. Empty when the corpus has no banks.
std::shared_ptr<const std::vector<u32>> stock_wwise_ids(const std::filesystem::path& corpus);
void request_stock_wwise_ids(const std::filesystem::path& corpus);
// The 16 bank names the publish rule accepts for `map` (D11): data_name_key of "<map>_sounds", "<map>_sounds#1".."#15".
std::vector<u64> custom_bank_names_for(std::string_view map);
// Side file <project>.sounds: absent when the set is empty (written only when not empty, deleted otherwise).
bool write_custom_sounds(const std::filesystem::path& project_file, const CustomSoundSet&);
CustomSoundSet read_custom_sounds(const std::filesystem::path& project_file);   // empty set when absent

class SoundEventCatalog;
std::filesystem::path custom_sounds_path(const std::filesystem::path& project_file);   // <project>.sounds
// FNV-1a of "<seed>|<name>|<role>", salted "#1", "#2"... per role until the id is not 0, not in `stock`
// (sorted) and not in `taken` nor already chosen for another role of this sound.
CustomSoundIds choose_custom_sound_ids(std::string_view seed, std::string_view name, std::span<const u32> stock,
                                       std::span<const u32> taken);
// "<map>_sounds", else "#1".."#15" appended, the first whose wwise_id is not 0 and not in `stock`; empty when none is free.
std::string choose_custom_bank_seed(std::string_view map, std::span<const u32> stock);
// Keeps every role id of `current` that is non-zero and not in `stock`, `taken` or another kept role; re-picks only the
// others, salting "<seed>|<name>|<role>" from 0 past all of them.
CustomSoundIds rechoose_custom_sound_ids(const CustomSoundIds& current, std::string_view seed, std::string_view name,
                                         std::span<const u32> stock, std::span<const u32> taken);
// The next "#n" (n <= 15) after `current`'s base whose id is clear of `stock` and `taken`; empty when none.
std::string rechoose_custom_bank_seed(std::string_view current, std::span<const u32> stock, std::span<const u32> taken);
// Why `name` cannot name a new custom sound (bad characters, a stock event's name, another custom sound's); empty when it can.
std::string custom_sound_name_problem(std::string_view name, const SoundEventCatalog& stock, const CustomSoundSet&);
// Every id the set's bank and sounds own, for collision checks.
std::vector<u32> custom_sound_ids_taken(const CustomSoundSet&);
// custom_sounds_tests' must-fail mutants: write the side file for an empty set; choose ids without the stock check.
enum class CustomSoundsMutant : u8 { None, WriteEmpty, SkipStockCheck };
void set_custom_sounds_mutant_for_test(CustomSoundsMutant) noexcept;
}  // namespace echo::ui
