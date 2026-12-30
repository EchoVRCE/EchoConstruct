#pragma once
// GOALFLASH-V3 §4.6: the literal editor of a level_light port, a filterable combo of the level's lights by name.
#include <array>
#include <optional>
#include <string_view>

#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_commands.hpp>

namespace echo::shell {

struct LightLiteralFilter {
    std::array<char, 64> text{};
};

// Draws the combo for `port` of `node`; returns the literal to store when the user picks a light. A port a target
// set fills per light is drawn read-only with the set's rule and never returns a literal.
std::optional<script::Literal> light_literal_widget(const char* imgui_id, const model::Document&, const script::AuthoredGraph&, u32 node,
                                                    std::string_view port, LightLiteralFilter&);

}  // namespace echo::shell
