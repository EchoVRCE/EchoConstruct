#pragma once
// An actor's scene carriage (scene_rows, scene_node) in bytes, shared by the ActorSet journal payload, the
// scene-node journal kind and the snapshot section (SE-R; plan §4.2a). Defined in journal_scene_node.cpp.
#include <optional>
#include <vector>

#include <echo_contracts.hpp>

#include "bytes.hpp"

namespace echo::persist {

// The same row layout as journal_scene.cpp's SetSceneRows payload.
void write_scene_rows(ByteWriter&, const std::vector<model::ScenePropRow>&);
bool read_scene_rows(ByteReader&, std::vector<model::ScenePropRow>&);

void write_scene_node(ByteWriter&, const std::optional<model::SceneNode>&);
// False when the bytes do not read, or a shape's +872 entry is present but does not decode.
bool read_scene_node(ByteReader&, std::optional<model::SceneNode>&);

// Each shape's map1_position (GLR), which read_scene_node's layout predates: written after a record's
// scene nodes, behind a mark, only when some shape holds one, so records written before it still read.
bool has_shape_order(const std::optional<model::SceneNode>&);
void write_shape_order(ByteWriter&, const std::optional<model::SceneNode>&);
// False when the bytes do not read or name another shape count than `node` holds.
bool read_shape_order(ByteReader&, std::optional<model::SceneNode>&);
inline constexpr u32 kShapeOrderMark = 0x314F'5053u;   // "SPO1"

// SceneNode::owned_shapes, written after the shape order (when present) behind its own mark, only when some
// node holds a record, so records written before it still read.
bool has_shape_claim(const std::optional<model::SceneNode>&);
void write_shape_claim(ByteWriter&, const std::optional<model::SceneNode>&);
// False when the bytes do not read or disagree with `node` on whether a node is present.
bool read_shape_claim(ByteReader&, std::optional<model::SceneNode>&);
inline constexpr u32 kShapeClaimMark = 0x3143'5053u;   // "SPC1"

}  // namespace echo::persist
