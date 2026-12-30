#pragma once
// The app side of the map's publish info (ui/publish_info.hpp): where the project keeps its picture, and the
// viewport capture that makes one.

#include <filesystem>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

std::filesystem::path project_thumbnail_path(const std::filesystem::path& project);   // empty: none yet

// "Use this view": the viewport's camera, as the game draws it (no grid, markers or selection outline), written as the
// map's picture. UI.PUBLISH.NO_PROJECT before the first save, UI.PUBLISH.NO_VIEW without a renderer.
Status capture_view_thumbnail(Shell&);
Status capture_view_picture(Shell&, const std::filesystem::path& png);   // the same picture, into any file

// Lets the agent's publish.thumbnail {from: "view"} reach the viewport; idempotent, call once a frame.
void install_publish_hooks(Shell&);

}  // namespace echo::shell
