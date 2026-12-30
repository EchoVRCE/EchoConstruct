#pragma once
// A piece: some objects and lights of a map with everything of the user's that they use, to place again in any map.
// "Save as my own piece" keeps one in a folder of its own, in the project file format with its side files; Copy keeps
// one for a paste into another map.
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <echo/persistence/project.hpp>
#include <ui/controller.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/project_assets.hpp>
#include <ui/scene_groups.hpp>

namespace echo::ui {

struct OwnPiece {
    std::string                           title;    // "" for a copy
    std::string                           map;      // the name its map's script keys are scoped by
    std::vector<u64>                      objects;  // nodeids, parents before children
    // The map it came from, without the user's content the piece doesn't use. The other objects stay, so a link to one
    // of them can be found again in the map the piece is placed in.
    model::Document                       doc;
    persist::ProjectSettings              settings;
    std::vector<persist::ScriptGraphText> graphs;   // the scripts its objects run
    std::vector<persist::MintedEvent>     events;   // the user's events those scripts name
    CustomSoundSet                        sounds;
    ImportSources                         imports;
    TextureSources                        textures;
    EditorLabels                          labels;
    std::vector<SceneSet>                 folders;  // members by nodeid, lights by name
    std::vector<std::string>              left_out; // what a piece can't hold of its objects: "Door: when it can be seen"
};

// The objects with everything under them, and the lights: the chosen ones and those attached to the objects.
OwnPiece take_piece(EditorController&, std::span<const ActorId>, std::span<const LightId>);

// Into a new folder; an existing one is refused.
Status           write_piece(const OwnPiece&, const std::filesystem::path& folder);
Result<OwnPiece> read_piece(const std::filesystem::path& folder);

struct SavedPiece {
    std::string           title;
    std::filesystem::path folder;
};
std::vector<SavedPiece> own_pieces();   // by title
Status                  save_own_piece_as(const OwnPiece&, std::string_view title);
Status                  delete_own_piece(const SavedPiece&);
u64                     own_pieces_revision() noexcept;   // moves when this editor saves or deletes one
std::filesystem::path   own_pieces_dir();                 // beside the user's templates
std::filesystem::path   copied_piece_dir(u64 copy_id);    // where another running editor finds what was copied
void                    keep_copied_piece(std::shared_ptr<const OwnPiece>, u64 copy_id);   // written in the background

}  // namespace echo::ui
