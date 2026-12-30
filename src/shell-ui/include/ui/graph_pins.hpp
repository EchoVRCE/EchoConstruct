#pragma once
// What a script node's inline pin widgets write: an object pin from the shared object picker, a vector pin's three
// typed components, and Auto-arrange's choice of nodes. Shared by the graph panel, its agent op and the tests.
#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_layout.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>

namespace echo::ui {

enum class PinsMutant : u8 { None, NoneWritesZero, LayoutIgnoresSelection };
void set_pins_mutant(PinsMutant) noexcept;

// The literal an object pin takes for the picker's choice. None (0) is the game's own "no object" (~0, game_none), as
// the stock scripts pass it; nullopt when no actor of `doc` has that nodeid.
std::optional<script::Literal> pin_actor_literal(const model::Document&, u64 chosen_nodeid);
// The nodeid the picker shows for an object pin's literal: 0 for none, a nodeid no actor has for a deleted object.
u64 pin_actor_nodeid(const model::Document&, const script::Literal&);

// The same for an input that takes its object as a symbol (symbol_names_object): the literal holds the nodeid.
std::optional<script::Literal> pin_object_symbol(const model::Document&, u64 chosen_nodeid);
// nullopt when the input holds a typed name that is no object of the map, such as "Player".
std::optional<u64> pin_symbol_nodeid(const model::Document&, const script::Literal&);

// Sets the component inputs `<base>.x`, `.y` and `.z` (a Set Variable's vector value, a call's vector argument) in one
// edit, so one Undo takes all three back. Refused when the node has no such inputs.
script::Edit pin_set_vector(const script::AuthoredGraph&, const script::NodeCatalog&, u32 node, std::string_view base, f32 x, f32 y,
                            f32 z);

// Auto-arrange: with two or more nodes selected only those move (every other node and comment stays); otherwise the
// whole graph.
script::AuthoredGraph pin_arrange(const script::AuthoredGraph&, const script::NodeCatalog*,
                                  const std::unordered_map<u32, script::NodeExtent>* measured, std::span<const u32> selection);
// The graph panel registers its arrange (which uses the node sizes the canvas measured) so the agent op arranges
// exactly as the button does; without one, pin_arrange with the layout's own size estimates.
using CanvasArrange = script::AuthoredGraph (*)(const script::AuthoredGraph&, std::span<const u32> selection);
void                  set_canvas_arrange(CanvasArrange) noexcept;
script::AuthoredGraph arrange_like_canvas(const script::AuthoredGraph&, const script::NodeCatalog*, std::span<const u32> selection);

}  // namespace echo::ui
