#pragma once

// Component fields saved under a record layout that has since been modelled further. A project
// written before the change still holds the old fields; this rewrites them onto the current layout
// on load, so the project exports the bytes it always did instead of refusing.

#include <echo_contracts.hpp>

namespace echo::codecs {

enum class FieldUpgrade {
    None,        // not a retired layout: nothing to do
    Upgraded,    // rewritten onto the current layout; it authors the same bytes as before
    Unmappable,  // a retired layout whose values the current one cannot hold; left untouched
};

FieldUpgrade upgrade_retired_fields(model::ComponentInstance&);

}  // namespace echo::codecs
