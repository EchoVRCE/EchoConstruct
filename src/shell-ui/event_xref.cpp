#include <ui/event_xref.hpp>

namespace echo::ui {

// In the library, not the panel: script_refs.cpp and find_index.cpp read it, and their tests link no app code.
script::EventRegistry& editor_event_registry() {
    static script::EventRegistry registry;
    return registry;
}

}  // namespace echo::ui
