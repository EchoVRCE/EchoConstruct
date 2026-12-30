#pragma once
#include <optional>
#include <string>
#include <string_view>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

class EditorController;

// nullopt = removable; else the plain reason: "Used by 3 objects" / "Used by prefab Door A".
std::optional<std::string> import_in_use_reason(const EditorController&, std::string_view model_name);
Status remove_import(EditorController&, std::string_view model_name);   // one undo step

}  // namespace echo::ui
