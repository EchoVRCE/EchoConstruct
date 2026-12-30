#pragma once
// Which components stock objects carry together, counted once per corpus from every stock level (cached on
// disk under the Content palette's key) and offered in Add Component as one-click suggestions.
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ui/preflight.hpp>

#include "shell.hpp"

namespace echo::shell {

struct ObjectKind;

using ComponentStatusSink = void (*)(Shell&, const Status&);

// The "Suggested for this object" section of the Add Component popup; call it inside the popup.
// An add closes the popup. `on_status` gets every add's Status.
void draw_suggested_components(Shell&, const model::Actor&, ComponentStatusSink on_status);

// One warning line when the object lacks a component that stock objects like it almost always carry.
void draw_missing_component_warning(Shell&, const model::Actor&);

// The kinds census_missing checks: every curated kind, then each census-only motion kind whose stock objects carry
// net physics at least 90% of the time (a networked rule). Never in Add Object. Empty until the census is Ready.
std::span<const ui::CensusKind> census_check_kinds();

// The game itself has an object with exactly the actor's components, so it lacks none. False before the census is Ready.
bool game_ships_like(const model::Actor&);

// A census-only motion kind: its stock objects and the share of them that also carry net physics.
struct MotionShare {
    CsNameHash  system{};
    std::string name;
    u32         stock_count{};
    u32         net_physics_percent{};   // rounded down
};

// One kind in the requirements coverage census: what the editor offers to build one without copying a stock object.
struct KindCoverage {
    CsNameHash               system{};
    std::string              name;
    u32                      stock_objects{};
    u32                      makeups{};          // distinct stock component sets counted as this kind
    bool                     model_template{};   // New object from template places it on one of the user's models
    bool                     stock_only{};       // its stock objects draw a moving model: only the Content panel places one
    bool                     make_entry{};       // Make this object a adds every required component an object lacks
    std::vector<std::string> not_offered;        // addable required components Add all required would not offer
    std::vector<std::string> not_addable;        // required components the editor cannot add (ones every object has skipped)
};
struct CoverageCensus {
    std::vector<KindCoverage> kinds;              // object_kinds() order
    u32                       uncovered_makeups{};   // stock component sets that no kind names, so have no template
    u32                       uncovered_objects{};
    std::vector<std::string>  uncovered_examples;    // the first few, "level: an object with <component names>"
};

// The kind a stock object with the actor's components would be counted as; nullptr before Ready or when none.
const ObjectKind* kind_of(const model::Actor&);
// One line for the agent's describe: the actor's kind, its required components, which it lacks and which the editor
// cannot add.
std::string requirements_text(const model::Actor&);

namespace detail {
}  // namespace detail

}  // namespace echo::shell
