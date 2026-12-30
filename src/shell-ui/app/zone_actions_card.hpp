#pragma once
#include <echo/document-model/document.hpp>

namespace echo::shell {

struct Shell;

// "When a player enters" and "When a player leaves" of one trigger zone, each with what happens then.
void draw_zone_actions(Shell&, const model::Actor& zone, bool locked);

}  // namespace echo::shell
