#pragma once
// The detail levels part of an object's Details: the bar, its distances, Make lower levels and the level preview.
// Changes reach every object that draws the model. It makes no window; draw_model_lods goes wherever the section is.
#include <optional>

#include <ui/inspect.hpp>

namespace echo::ui::inspect {

bool has_model_lods(const model::Actor&);   // the object draws a static model
void draw_model_lods(ActorContext&);

// The level the user is looking at, read by the viewport each frame; nullopt once the card is no longer drawn.
struct PreviewedLevel { u64 model{}; u32 level{}; };
std::optional<PreviewedLevel> previewed_level();

}  // namespace echo::ui::inspect
