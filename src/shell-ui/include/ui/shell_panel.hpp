#pragma once

// The UI header namespace. layers.txt forbids `ui/*` to every module, and the `firewall` gate
// enforces it on the include graph; only shell-ui may include from here. Attempt #2's assembler
// imported the GUI viewport, so the exported bytes depended on whether the GUI toolkit was
// importable on the build machine.

#include <string_view>

namespace echo::ui {

class ShellPanel {
public:
    virtual ~ShellPanel() = default;
    virtual std::string_view title() const = 0;
    virtual void draw() = 0;
};

}  // namespace echo::ui
