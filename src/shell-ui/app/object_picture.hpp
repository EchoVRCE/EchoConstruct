#pragma once
// A picture put on objects: from a file, or the one a material of an imported model shows.
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ui/material_api.hpp>

namespace echo::shell {

struct Shell;

struct PictureSource {
    std::string           name;
    std::filesystem::path file;       // empty: what `material` shows
    u64                   material{};
    std::function<void(Shell&)> hang{};   // offered afterwards: the picture as an object of its own where it was dropped
};
// Says what the last edit did, with Undo. `instead` gets a button of its own, which takes the edit back first.
void say_done(Shell&, const std::string& text, std::string_view label = {}, std::function<void(Shell&)> instead = {});
PictureSource picture_from_file(std::filesystem::path);
// None: not a material of an imported model, or it shows no picture.
std::optional<PictureSource> picture_of_material(const Shell&, u64 material);
// None: that import's file is no picture.
std::optional<PictureSource> picture_of_import(const Shell&, std::string_view name);
std::vector<PictureSource>   imported_pictures(const Shell&);
bool                         wears(const Shell&, ActorId, u64 material);

// `part`: one of prop_material_slots. None: a single object with several asks which one, several objects get it everywhere.
void put_picture_on(Shell&, std::vector<ActorId> objects, std::optional<u32> part, PictureSource);
void put_picture_into(Shell&, std::vector<ActorId> objects, std::vector<ui::PicturePlace>, PictureSource);
// On the screen a click on `clicked` would open, as Edit screen > Picture puts it there. A message says why not.
void put_picture_on_screen(Shell&, ActorId clicked, PictureSource);
void tick_object_picture(Shell&);   // the file is read beside the window; this puts it on when it is ready

}  // namespace echo::shell
