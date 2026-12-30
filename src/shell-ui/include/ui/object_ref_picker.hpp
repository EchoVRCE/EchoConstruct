#pragma once
// The one control that shows and sets a reference to an object: every inspector object field and every script card
// object link draws through it (object_ref_tests scans for any other).
#include <ui/inspect.hpp>
#include <ui/object_ref.hpp>
#include <optional>
#include <string_view>

namespace echo::ui::inspect {

struct ObjectRefPicker {
    u64              current = 0;          // the referenced object's nodeid; 0 for none
    SymbolSource     source = nullptr;     // the objects it may take, by nodeid; every object of the level when null
    u32              source_filter = 0;
    bool             allow_none = true;    // offers None and Clear
    bool             disabled = false;     // Show still works: it changes nothing
    float            trailing = 0.f;       // width kept free to the right of the row
    std::string_view spot;                 // the field name pick_button_spot finds the Pick button by
    float            width = 0.f;          // the list's width; 0 fills the row (a script node has no row to fill)
    std::string_view elsewhere;            // shown for an object that isn't in the level; "Missing object" when empty
};

// The referenced object's label (object_ref.hpp), a type-to-filter list whose hovered entry the viewport outlines
// and frames, Show (Ctrl+click also selects it), Pick in the viewport, and Clear. Returns the chosen nodeid, 0 for
// None, on the frame the user chooses; nullopt otherwise.
std::optional<u64> object_ref_picker(Scope&, const ObjectRefPicker&);

// The level's reference labels: the shell's published index, or one built from the same outline for a headless
// caller. Rebuilt once per edit, never per frame.
const ObjectRefIndex& level_refs(const Scope&);

}  // namespace echo::ui::inspect
