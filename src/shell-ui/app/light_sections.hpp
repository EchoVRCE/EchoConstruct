#pragma once
#include "shell.hpp"

namespace echo::shell {

// light_sections.cpp: the Level & Rules panel's environment light and fog sections.
void draw_environment_light(Shell&, float label_w);
void draw_fog(Shell&, float label_w);
// The same sections without their sub-heading, for the Lighting panel's cards (the card title names them).
void draw_environment_light_body(Shell&, float label_w);
void draw_fog_body(Shell&, float label_w);
void draw_post_process_body(Shell&, float label_w);

// finish_lighting.cpp's part of the Lighting window: what runs or waits, with Cancel, then what to do and how well.
void draw_lighting_work(Shell&);
void draw_lighting_reflections(Shell&);

}  // namespace echo::shell
