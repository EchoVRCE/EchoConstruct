#pragma once
#include <cstddef>

#include <echo_contracts.hpp>

namespace echo::ui {

// Equal stamps: the same map with the same things in it. A pure move, turn or scale leaves it as it is, so nothing that
// reads where an object stands may be kept by it.
struct ContentStamp {
    u64         document{}, content{};   // EditorController::document_generation, content_revision
    std::size_t side_edits{};
    bool        operator==(const ContentStamp&) const = default;
};

}  // namespace echo::ui
