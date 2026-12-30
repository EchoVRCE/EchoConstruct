#pragma once

#include <filesystem>
#include <string>

#include <echo_contracts.hpp>

namespace echo::model { struct Document; }

namespace echo::ui {

// The stock level `level` of `corpus`, imported once per process and kept; worker-safe. Null, with `status` set, when
// it does not import.
const model::Document* kit_source(const std::filesystem::path& corpus, const std::string& level, Status& status);
// The same level only if it is read already: never waits for the disk.
const model::Document* kit_source_if_read(const std::filesystem::path& corpus, const std::string& level);

}  // namespace echo::ui
