#pragma once
// The map's own sound bank, built at export from the project's imported sounds.
#include <optional>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <ui/custom_sounds.hpp>

namespace echo::ui {

struct CustomBank {
    u64              name{};      // the bank's resource name: CustomSoundSet::bank_name
    std::vector<u8>  resource;    // the CWWiseSoundBankResourceWin10 record the map ships
    std::vector<u32> events;      // every sound's event id, sorted
};

// Empty optional when `set` is empty. Refuses, naming the sound, when a WAV is missing or unreadable.
Result<std::optional<CustomBank>> build_custom_bank(const CustomSoundSet& set);

}  // namespace echo::ui
