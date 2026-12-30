#pragma once
// MATED P6: the two ec_job kinds behind material.texture (texture_recipe) and material.file / material.library
// import (material_import). The job does the slow part off the UI thread into a small cache; the op installs from it
// inside its batch, so the install is part of the batch's one undo step (as texture_prepare / texture.import do).
#include <functional>
#include <string_view>

#include <echo/mcp/json.hpp>
#include <ui/controller.hpp>

namespace echo::agent {
// Main thread: validates `args` and captures what the worker needs. The work runs on a worker thread.
Result<std::function<Result<mcp::Json>()>> material_editor_job(const ui::EditorController&, std::string_view kind, const mcp::Json& args);
// material.set's uv.* fields: the linked tiling through set_material_uv, or with uv.group that one group.
Status set_material_uv_fields(ui::EditorController&, ResourceId material, const mcp::Json& set);
inline bool g_mutant_ops_bypass_uv_api = false;   // must-fail: material.set's uv.* writes each group, not set_material_uv
inline bool g_mutant_fields_drop_uv = false;       // must-fail: describe and set_fields on a project material leave out uv.*
// ec_job paint_layers {ref, set}: bakes the stack material.layers {ref, set} then installs (ops_material_layers.cpp).
Result<std::function<Result<mcp::Json>()>> paint_layers_job(const ui::EditorController&, const mcp::Json& args);
}  // namespace echo::agent
