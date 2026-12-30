#pragma once
// The list of what the game's files on this PC hold, which every file a user shares is compared with first.
#include <filesystem>
#include <memory>
#include <optional>

#include <echo/distribution/nevrmap_writer.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/publish/publish.hpp>

namespace echo::ui {

// Everything the list answers from stays alive with it.
struct GameGuard {
    std::optional<dist::StockIndex>      index;
    std::unique_ptr<nevrmap::StockFacts> facts;
    std::unique_ptr<publish::StockList>  stock;
};

// Where the list is kept between runs. A file of its own: the publisher's stock_hashes.ecsh2 also covers the game's
// scripts, and the two would replace each other.
std::filesystem::path game_hashes_file();

// On a worker: reads every file of the game when `hash_cache` doesn't fit them (up to a minute, minutes on a busy PC),
// else only the list, in seconds. The last one is kept for the session.
Result<std::shared_ptr<const GameGuard>> kept_game_guard(const std::filesystem::path& corpus, const std::filesystem::path& hash_cache,
                                                         std::shared_ptr<dist::HashProgress> progress = nullptr);
// Whether kept_game_guard would answer at once. Never waits; also false while a worker is in there.
bool game_guard_is_kept(const std::filesystem::path& corpus);

}  // namespace echo::ui
