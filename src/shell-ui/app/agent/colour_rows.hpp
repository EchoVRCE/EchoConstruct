#pragma once
// The shared colour and material rows of the agent's colour reads (AIPARITY P2, audit 9). FROZEN: the `material`,
// `colour_sources` and `colour` read kinds and the later colour packets serialise through these, so every read
// reports a colour, a material and a colour source the same way.
#include <array>
#include <string>

#include <echo/bakes/colour_sources.hpp>
#include <ui/controller.hpp>
#include <ui/material_api.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"

namespace echo::agent {

// HSV of display (sRGB) values; channels are clamped to [0, 1].
ColourHsv hsv_of_srgb(const std::array<f32, 3>& srgb) noexcept;
// HSV of a LINEAR colour. A colour brighter than 1 (glow) is scaled down by its largest channel first, so a bright
// blue reads as blue at val 1 rather than as white.
ColourHsv hsv_of_linear(const std::array<f32, 3>& linear) noexcept;

// {"linear":[r,g,b],"srgb":[r,g,b],"hue":h,"sat":s,"val":v}, 3 decimals; srgb is of the scaled colour.
Json colour_json(const std::array<f32, 3>& linear);
// Adds colour_json's fields to `row`.
void add_colour(Json& row, const std::array<f32, 3>& linear);

KeyText material_handle(const codecs::MaterialRef&);   // "mat:<stock key hex>", the handle material ops take
KeyText texture_handle(u64 key);                           // "tex:<key hex>"
// A keyed socket or map binding as the agent sends it, in the form ui::parse_socket_id reads back (row 72).
KeyText socket_key(const ui::SocketId&);
// set_id for a socket id field: the key, and "<key>_name" beside it.
void set_socket_id(Json& obj, std::string_view key, const ui::SocketId& id, IdKind kind);

// One Material-panel entry: {ref, edited, routes:{colour,glow_colour,glow_strength:{route,why?}},
// colours:[{param,label,read_only?,+colour}], strengths:[{param,label,value}], inputs:[{input,role,overridable,
// tint?:{mode,+colour}}], users, users_in_ids, dynamic, locked?}. Params and inputs are "<hex>" symbols.
Json material_row(const ui::EditorController::PanelMaterial&);

// One Inspector Colour-section source: {kind, term, drives, label, note?, alpha, material?, script?, +colour}.
Json colour_source_row(const bakes::ColourSource&);

// The shaderset reader colour_sources takes, as the Inspector wires it.
bakes::ShadersetBytes shaderset_reader(const ui::EditorController&);

}  // namespace echo::agent
