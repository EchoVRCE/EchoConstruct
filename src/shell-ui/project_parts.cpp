#include <ui/project_parts.hpp>

#include <algorithm>

namespace echo::ui {
namespace {

using enum PartPlace;

constexpr std::string_view kRefused = "a map that has it can't be written, and the message says so";
constexpr std::string_view kThisPc = "a cache or mark of this PC";
constexpr std::string_view kHistory = "undo history stays with its author";
constexpr std::string_view kLighting = "finished lighting is made again; a note says so";

constexpr bool             kWithSave = true;

constexpr ProjectPart kParts[] = {
    {Section, "1", ""},   // the map
    {Section, "2", kHistory},
    {Section, "3", "nothing uses it"},
    {Section, "4", ""},   // the level's files, as references to the game's
    {Section, "5", ""},   // scripts
    {Section, "6", kLighting},
    {Section, "7", kHistory},
    {Section, "8", ""},   // events the map made up
    {Section, "9", kHistory},

    {Document, "identity", "made from the names in the settings"},
    {Document, "actors", ""},
    {Document, "resources", ""},
    {Document, "gamemode", ""},
    {Document, "schema_version", ""},
    {Document, "level", ""},
    {Document, "export_name", ""},
    {Document, "lights", ""},
    {Document, "script_const_edits", ""},
    {Document, "canvas_edits", ""},
    {Document, "stock_graph_edits", ""},
    {Document, "hidden_backdrop", ""},
    {Document, "deleted_backdrop", ""},
    {Document, "backdrop_materials", ""},
    {Document, "backdrop_source", ""},
    {Document, "kept_bakes", kLighting},
    {Document, "vis_zones", ""},
    {Document, "vis_rules", ""},
    {Document, "quest_overrides", ""},
    {Document, "derived_marks", ""},
    {Document, "feature_origins", ""},
    {Document, "damaged_feature_origins", kRefused},

    {Settings, "level_name", ""},
    {Settings, "parent_level_name", ""},
    {Settings, "host_level_name", ""},
    {Settings, "replaces_sublevel", ""},
    {Settings, "host_copy_suffix", ""},
    {Settings, "play_launch_args", "somebody else's file may not say how the game starts; both sides are told"},
    {Settings, "export_targets", ""},
    {Settings, "quest_export", ""},

    {Content, "carried", ""},
    {Content, "graphs", ""},
    {Content, "level_script_host", ""},
    {Content, "minted_events", ""},

    {Beside, ".mode", "", {}, kWithSave},
    {Beside, ".sounds", "", {}, kWithSave},
    {Beside, ".imports", "", {}, kWithSave},
    {Beside, ".textures", "", {}, kWithSave},
    {Beside, ".labels", "", {}, kWithSave},
    {Beside, ".scene", ""},
    {Beside, ".rulers", ""},
    {Beside, ".publish.tsv", ""},
    {Beside, ".thumbnail.png", ""},
    {Beside, ".rules", kRefused, {}, kWithSave},
    {Beside, ".files", kRefused, {}, kWithSave},
    {Beside, ".material_list", "a list of the map's materials, made again when the map is saved", {}, kWithSave},
    {Beside, ".materials", "layers of mixed materials; the finished materials are in the file and a note says so", {}, kWithSave},
    {Beside, ".file_pictures", "which picture a model's file gave a material; the models themselves are not in the file", {}, kWithSave},
    {Beside, ".materials.d", "layers of mixed materials; the finished materials are in the file and a note says so"},
    {Beside, ".prefabs.tsv", "a collection to place from, not part of the map", true},
    {Beside, ".library.tsv", "the author's favourite objects to place from, not part of the map"},
    {Beside, ".viewstate", "what the author hid or locked while editing; the map ships all of it"},
    {Beside, ".level_data", "level files from outside the game; a map that has them can't be written"},
    {Beside, ".bake", kThisPc},
    {Beside, ".bake_times.tsv", kThisPc},
    {Beside, ".agentkeys.json", kThisPc, {}, kWithSave},
    {Beside, ".autosave", kThisPc},
    {Beside, ".writing", kThisPc},
    {Beside, ".saving", "a save on its way; finished or removed by the next open or save"},
    {Beside, ".unnamed", "the numbers shown for objects without a name, given out again when the map is opened"},
    {Beside, ".lock", kThisPc},
};

}  // namespace

std::span<const ProjectPart> project_parts() { return kParts; }

const ProjectPart* find_project_part(PartPlace place, std::string_view name) {
    const auto found = std::ranges::find_if(kParts, [&](const ProjectPart& p) { return p.place == place && p.name == name; });
    return found == std::end(kParts) ? nullptr : found;
}

}  // namespace echo::ui
