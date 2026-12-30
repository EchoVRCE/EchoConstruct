#pragma once

// .blend import through the user's own Blender, run headless. Blender is never
// bundled and never required: GLB/glTF/OBJ import without it.

#include <chrono>
#include <filesystem>
#include <optional>

#include <echo_contracts.hpp>

namespace echo::importers {

// ECHO_BLENDER if it names a file, else the newest "Program Files\Blender Foundation\Blender *",
// else blender.exe on PATH.
std::optional<std::filesystem::path> find_blender();

// Runs `blender -b --factory-startup <blend> --python <export_glb.py> -- <out_glb>`. Refuses with
// IMP.BLEND.* naming the step that failed and the tail of Blender's own output. On success, an Info
// IMP.BLEND.LIGHT_SKIPPED names each visible light glTF cannot carry (an area light).
Status export_blend_to_glb(const std::filesystem::path& blender, const std::filesystem::path& blend,
                           const std::filesystem::path& out_glb,
                           std::chrono::seconds timeout = std::chrono::seconds(180));

}  // namespace echo::importers
