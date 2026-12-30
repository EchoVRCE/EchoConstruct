#pragma once
// The Wwise ids the Quest stock sound banks own (QUEST-PARITY §3.1, R6). Sound import and Regenerate sound ids salt
// past the union of these and the PC stock ids; the Quest export stops on a project sound that still collides.

#include <memory>
#include <span>
#include <string>
#include <vector>

#include <echo/quest/export_context.hpp>
#include <echo/quest/steps_carry.hpp>

namespace echo::quest {

// Every id the Quest stock banks own (ids_in_bank over bank_in_any_resource of each twin), sorted, unique.
std::vector<u32> quest_stock_wwise_ids(const QuestStockTwins&);

// Process memo keyed by the normalized quest_data path. Hit: the cached vector. Miss: load_quest_stock_twins(paths) on
// the calling thread, extract, cache, return. Failure: nullptr and `why` set (never throws). Thread-safe.
std::shared_ptr<const std::vector<u32>> quest_wwise_ids(const QuestExportPaths&, std::string* why = nullptr);
// The memo's entry, or nullptr; never computes and never waits on a compute.
std::shared_ptr<const std::vector<u32>> quest_wwise_ids_ready(const QuestExportPaths&) noexcept;
// The context loader's hand-off: stores `ids` for these paths.
void publish_quest_wwise_ids(const QuestExportPaths&, std::shared_ptr<const std::vector<u32>> ids);

// Sorted merge of two sorted id lists, unique.
std::vector<u32> union_wwise_ids(std::span<const u32> a, std::span<const u32> b);

}  // namespace echo::quest
