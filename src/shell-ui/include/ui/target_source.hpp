#pragma once
// GOALFLASH-V3 §4.3 C2: the Ship source every build that ships code passes to generate.
#include <filesystem>
#include <memory>

#include <echo/scripting/target_sets.hpp>

namespace echo::ui {

// Ship mode: the runtime lights of `doc` (read now), and each listed material's authored value with the document's
// edits applied, decoded from `corpus` on first use and memoised. `doc` must outlive the source.
std::shared_ptr<const script::TargetSource> make_target_source(const model::Document& doc, const std::filesystem::path& corpus);

}  // namespace echo::ui
