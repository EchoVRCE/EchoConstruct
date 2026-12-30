#pragma once

// The two source readers. Both fill a SourceScene in the file's OWN space and units and neither one
// knows what a Document is: the basis conversion and the authoring live one layer up, so there is
// exactly one place where SR-AXIS-CONVENTION is applied and exactly one place to check it.
//
// Both return false having pushed at least one Blocking diagnostic that NAMES THE FILE (07 §3).

#include <filesystem>
#include <string_view>
#include <vector>

#include "source_scene.hpp"

namespace echo::importers::mesh {

bool read_gltf(const std::filesystem::path& file, SourceScene& out,
               std::vector<Diagnostic>& diags);

// ECHO_IMPORT_MUTANT=refuse brings back the refusals the importers now heal (sparse accessors, strips
// and lines, mirrored or sheared nodes, ragged primitives, OBJ material gaps): the must-fail rows.
bool import_heals_off();
// ECHO_IMPORT_MUTANT=<name> brings back one family of W3-ERR-IMPORT's refusals (import_heal2_tests' must-fails):
// isolate-refuse, attr-refuse, oob-refuse, buffer-refuse, uri-refuse, node-refuse, material-refuse, obj-refuse.
// W7-MODELS' must-fails: strip-as-list, sparse-ignored, mirror-keeps-winding, packed-not-routed (gltf_reader.cpp),
// bridge-cache-stale (blend_bridge.cpp), fbx-not-accepted (model_import.cpp).
bool import_mutant(std::string_view name);

// The plain name of a required glTF extension that packs the geometry in a way Blender unpacks and this reader does
// not ("Draco compression"); empty for any other extension.
std::string_view packed_gltf_label(std::string_view extension);

// The bytes of a file `model` names as `reference`, looked up from the model's folder. A model from somebody else can
// name anything: only this computer's files are read, and `spent` adds up what one model has read, up to 4 GB.
Result<std::vector<u8>> read_referenced(const std::filesystem::path& model, const std::filesystem::path& reference, u64& spent);

bool read_obj(const std::filesystem::path& file, SourceScene& out,
              std::vector<Diagnostic>& diags);

}  // namespace echo::importers::mesh
