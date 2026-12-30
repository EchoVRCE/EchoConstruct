#pragma once
#include <echo/scripting/node_palette.hpp>

namespace echo::shell {

// The ImGui drag-and-drop payload a Node Library row carries: the node type's registered name.
inline constexpr const char* kNodeTypePayload = "ECHO_NODE_TYPE";

// The editor's palette, built once from the script catalogue. The first call starts reading it on a worker: nullptr
// until that is done, and when the catalogue did not load.
const script::NodePalette* editor_palette();
bool editor_palette_reading();
// The ledger the palette badges against: the census ledger the editor loads (ui::script_proof_ledger).
const script::ProofLedger& editor_palette_ledger();

// A badge glyph on the current line: filled = proven, half = unchecked, ring = engine-read, hollow = unavailable.
// With `tooltip`, hovering it explains the badge (a canvas draws its own, between ed::Suspend and ed::Resume).
void draw_proof_badge(script::Proof, bool tooltip = true);
// The tooltip body for a palette row: names, category, doc, ports and the badge's meaning.
void palette_entry_tooltip(const script::PaletteEntry&);
// Everything the editor knows about a node: its pins, a typical use, the scripts of the game that use it. With "Add to graph".
void draw_node_facts(const script::PaletteEntry&);

// Selftest probes for --selftest-node-library.
namespace library_probe {
struct Counters {
    int warnings{};   // frames the selected entry's "can't compile this node yet" banner drew
};
void count(bool on);   // true resets the counters
const Counters& counters();
void note_warning();
std::size_t listed();   // the rows the Library's last search listed
}  // namespace library_probe

}  // namespace echo::shell
