#pragma once
// The texture format census (MATERIALS_SPLITTER §6.8, spike X3): for every stock shaderset row a static instance or
// a scene draws with, and each overridable texture input that row declares, the DXGI format stock binds there.
// Generated from the corpus by texture_format_census_tests, which re-derives it and fails on any difference;
// `texture_format_census_tests --emit <file>` rewrites the table.
//
// The textures of one (row, input) are the element's default and each drawing material's binding for that input
// (flags bit 9). The row's format is the one most of them use, ties going to the lower format code.

#include <echo_contracts.hpp>

#include <optional>
#include <span>

namespace echo::codecs {

struct InputFormat {
    u64 shaderset{};
    u32 element{};
    u64 input{};          // the shader input's name hash
    u32 dxgi_format{};
    u16 textures{};       // distinct textures seen at this (row, input), saturating
    u16 agreeing{};       // how many of them are in `dxgi_format`
};

std::span<const InputFormat> texture_format_census();   // ascending by (shaderset, element, input)
const InputFormat* census_input_format(u64 shaderset, u32 element, u64 input);
// Over every census row that declares `input`, the format most rows use (ties to the lower code); nullopt when none.
std::optional<u32> census_input_format_any_row(u64 input);

}  // namespace echo::codecs
