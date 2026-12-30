#pragma once

// PH1: what each physics value was in the stock level, so the Inspector can offer "reset to stock"
// per value. Read from the level's own stock tables in the corpus, not from the opened document,
// because a reopened project holds its edits and would call them stock.

#include <filesystem>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

#include <echo/document-model/physics.hpp>
#include <echo/document-model/physics_tunables.hpp>

namespace echo::ui {

class PhysicsStock {
public:
    // Actors the stock level does not have (a copy, a placed object) have no stock value. A level
    // the corpus lacks gives an empty set, never an error: reset is then simply not offered.
    static PhysicsStock load(const std::filesystem::path& corpus, std::string_view level_name);

    std::optional<f32> value(ActorNameHash, model::physics::Knob) const;
    std::size_t        size() const noexcept { return values_.size(); }

private:
    std::map<std::pair<u64, model::physics::Knob>, f32> values_;
};

}  // namespace echo::ui
