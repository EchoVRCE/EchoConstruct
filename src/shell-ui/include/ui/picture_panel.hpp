#pragma once
// A picture file as something to place in a map: a thin upright panel, 1 m high and as wide as the picture's shape
// asks, with the picture on both sides. It is written as a small glTF that names the picture, so the model importer
// brings it in like any other model, and reading it again takes the picture as it is then.

#include <filesystem>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/texture_import.hpp>

namespace echo::ui {

struct PicturePanel {
    f32  width_per_height{1.f};
    bool glows{};         // shows at full brightness whatever the lighting
    bool see_through{};   // follow the picture's own see-through parts
    importers::TextureAlpha alpha{importers::TextureAlpha::None};
    bool operator==(const PicturePanel&) const = default;
};

// Writes `<folder>/<a folder of its own>/<picture's name>.gltf` and returns its path. The same picture and choices
// give the same path.
Result<std::filesystem::path> write_picture_panel(const std::filesystem::path& picture, const PicturePanel&,
                                                  const std::filesystem::path& folder);

// Whether an import is such a panel. By its shape: its file is the glTF, and a shared map's file may not be there.
bool is_picture_panel(const model::MeshBody&);
// The picture of a panel's material as a PNG, also when no object in the map draws that material any more.
Result<std::vector<u8>> picture_panel_png(const model::Document&, u64 material);
bool is_picture_file(const std::filesystem::path&);   // a type the texture importer reads

struct PictureSpot {
    Vec3 point;
    Quat turn;   // the panel's front faces out of the surface
};
// Upright on a wall; on a floor or a ceiling the picture's top is the top of the camera's view.
PictureSpot picture_spot(Vec3 point, Vec3 normal, Vec3 camera_up, Vec3 camera_forward);
// The panel flat over the surface, a little in front of it, its middle at the spot.
Trs hung_picture(const model::MeshBody& panel, const PictureSpot&, Vec3 scale);

}  // namespace echo::ui
