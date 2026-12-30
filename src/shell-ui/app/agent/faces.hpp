#pragma once
// Face access below object level (FIX-D): the triangles face mode edits, in world space, with the selectors the
// `faces` read, face.split and describe's shape share. Main thread only: it reads the viewport's LiveScene.
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <echo/renderer/face_pick.hpp>

#include "agent/json_util.hpp"
#include "agent/scene_index.hpp"

namespace echo::render {
class LiveScene;
}

namespace echo::agent {

// The placement face mode would edit for an actor (its first document placement with model faces, as the face
// tool's refusal rules allow) and that placement's world matrix (row-major 3x4).
struct PropFaces {
    u32                                      placement{};
    std::shared_ptr<const render::ModelFaces> faces;
    std::array<f32, 12>                      world{};
};
// Empty with `why` set when the actor draws nothing face mode can pick (a marker, another level's piece, a skinned
// or row-less mesh).
std::optional<PropFaces> prop_faces(const render::LiveScene&, ActorId, std::string& why);

struct WorldFace {
    u32                 mesh_row{}, triangle{};   // what face.split takes
    u32                 model_triangle{};
    std::array<Vec3, 3> corners{};
    Vec3                normal{};   // unit, world space; zero for a degenerate triangle
    Vec3                centre{};
    f32                 area{};     // m^2
    u64                 material{};
};
WorldFace world_face(const PropFaces&, u32 model_triangle);
std::optional<u32> model_triangle_of(const render::ModelFaces&, u32 mesh_row, u32 triangle);

// "up" (normal within 30 degrees of +Y), "down", "side" (within 30 degrees of horizontal), else "slope".
std::string_view facing_class(Vec3 normal) noexcept;

// Which faces of one prop: every term given must hold. box tests the triangle's centre; facing keeps normals within
// within_deg of the direction; material is the "mat:<hex>" find returns; seed with spread reproduces the face tool's
// Select connected ("connected"), Grow 30 degrees ("grow"), the clicked face ("face") and Select same material
// ("material") from one [mesh_row, triangle].
struct FaceSelector {
    std::optional<Aabb>                box;
    std::optional<Vec3>                facing;
    f32                                within_deg{30.f};
    std::optional<u64>                 material;
    std::optional<std::array<u32, 2>>  seed;
    std::string                        spread{"face"};
};
// {box:{center,half}, facing:[x,y,z]|"up"|"down"|"side", within_deg?, material?, seed?:[mesh_row,triangle], spread?}
Result<FaceSelector> parse_face_selector(const Json&, std::string_view op);
bool face_selected(const FaceSelector&, const WorldFace&);
// The model triangles of `prop` the selector picks, sorted. E_ARGS when the seed is not a triangle of the model.
Result<std::vector<u32>> select_faces(const PropFaces&, const FaceSelector&, std::string_view op);

Json face_json(const std::string& handle, const WorldFace&);
// describe's "what is this": world box, oriented box, triangle count, area by facing class, dominant materials.
Json shape_json(const PropFaces&);

}  // namespace echo::agent
