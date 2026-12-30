#pragma once

namespace echo::shell {

struct Shell;

void        open_find_replace(Shell&);
const char* find_replace_unavailable_reason(const Shell&);   // nullptr = available
void        draw_find_replace(Shell&);

}  // namespace echo::shell
