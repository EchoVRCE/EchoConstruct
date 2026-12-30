#pragma once
// The parts of a map the editor works out from the game's own files: which corner of a changed or copied game model takes
// which light, and game pictures the map recolours or copies whole. How each was made stands in the map too (the model's
// detail levels and cuts, the picture's tint), so a changes file leaves the result out and its reader makes it again.
#include <filesystem>
#include <functional>

#include <echo/persistence/map_changes.hpp>

namespace echo::ui {

// Empties those parts, each only after making it again gave the same bytes. CHANGES.MADE_FROM_GAME: one did not.
// `base` is the game level or template the map starts from. What the map still notes on objects it no longer holds is
// dropped. Answers with the content_hash the map had before anything was emptied.
Result<u64> leave_out_made_parts(persist::MapContent&, const persist::MapContent& base, const std::filesystem::path& corpus);
// Makes every part that was left out. CHANGES.MADE_FROM_GAME: this PC's game lacks what one is made from, there are more
// than the limits below, or `given_up`, asked before each part, said so.
Status make_left_out_parts(persist::MapContent&, const persist::MapContent& base, const std::filesystem::path& corpus, const std::function<bool()>& given_up = {});

// Each part takes time to make, and a tiny file can ask for any number.
inline constexpr std::size_t kMostGamePictures = 200;
inline constexpr u64         kMostGamePictureBytes = 128ull << 20;
inline constexpr std::size_t kMostGameModels = 1000;
inline constexpr std::size_t kMostCuts = 1000;   // in all models together

}  // namespace echo::ui
