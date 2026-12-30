#pragma once

// PF1: `echo_editor --capture` renders the editor's preview at a registered in-game pose, so the FID
// metric compares the editor frame and the game frame from one camera.
//
//   echo_editor --capture <out.png> --size WxH --pose px,py,pz,qx,qy,qz,qw,fovy [--level <stem>]
//   echo_editor --capture <dir>     --size WxH --poses <poses.tsv>            [--level <stem>]
//   echo_editor --capture <dir>     --size WxH --auto-poses <poses.tsv>       [--level <stem>]
//   (plus --project <file>, --corpus <dir>, --names <file>, --levels <file>, --roster <file>)
//
// A pose is the game's own camera convention (the pose rig writes and reads it back in game):
// world position, then the camera quaternion x,y,z,w, then the vertical field of view in radians.
// The quaternion turns a camera at rest that looks down +Z with +X right and +Y up, which is the
// editor's own left-handed view basis. The old editor's capture script assumed -Z; its three
// ground-truth frames show the +Z view (PF1 report). A poses file is TSV, one pose per line:
//   id <TAB> px,py,pz,qx,qy,qz,qw,fovy [<TAB> note]      ('#' lines and blank lines are skipped)

#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/gameplay.hpp>
#include <echo/renderer/camera.hpp>
#include <echo/renderer/preview.hpp>
#include <echo_contracts.hpp>

namespace echo::render { struct CapturedFrame; }

namespace echo::ui {

struct CapturePose {
    std::string        id;
    Vec3               eye{};
    std::array<f32, 4> quat{0.f, 0.f, 0.f, 1.f};   // x, y, z, w
    f32                fovy{};                     // vertical, radians
    std::string        note;
};

Result<CapturePose>              parse_pose_csv(std::string_view csv);
Result<std::vector<CapturePose>> parse_pose_file(std::string_view text);
std::string                      pose_csv(const CapturePose&);
std::string                      pose_file_text(std::span<const CapturePose>, std::string_view header_comment);

// The game's vertical field of view, fitted to the three arena_a ground-truth frames (edge NCC, joint
// peak; PF1 report). Auto poses carry it until the rig's read-back of the view-state fovY replaces it.
inline constexpr f32 kFittedGameFovy = 1.09f;

// The editor camera has no roll, so a pose's roll is dropped and reported; above this it refuses.
inline constexpr f32 kMaxDroppedRollRadians = 0.01f;

struct PoseCamera {
    render::FlyCamera camera;
    f32               roll{};   // radians the editor camera cannot represent
};
PoseCamera camera_from_pose(const CapturePose&);

// Six poses derived from a level's bounds (centre looking along the long axis both ways, across the
// short axis, from one end back to the centre, a high corner overview, and a downward floor view).
std::vector<CapturePose> auto_poses(const Aabb& bounds, f32 fovy);

// Six poses where a player stands: eye height over spawn `anchor` looking along the bounds' long axis
// both ways and across it, from the farthest spawn back to the anchor, from high over the spawns'
// centroid down to the anchor, and down at the floor ahead of the anchor. The bounds' centre can lie
// outside the playable geometry (mpl_combat_dyson); a spawn cannot.
std::vector<CapturePose> spawn_poses(std::span<const Vec3> spawns, std::size_t anchor, const Aabb& bounds, f32 fovy);

// The Primary spawn, else the first team spawn, else the first spawn.
std::size_t anchor_spawn(std::span<const model::gameplay::Spawn> spawns) noexcept;

enum class PoseSource : u8 { One, File, Auto };
struct CaptureCommand {
    std::filesystem::path out;
    u32                   width{};
    u32                   height{};
    PoseSource            source{PoseSource::One};
    std::string           pose;         // --pose
    std::filesystem::path poses_file;   // --poses (read) or --auto-poses (written)
    std::string           level{"mpl_arena_a"};
    std::filesystem::path project;
    std::filesystem::path corpus;
    std::filesystem::path symbol_pool;
    std::filesystem::path level_names;
    std::filesystem::path roster;
    bool                  draw_ids{false};   // --draw-ids: also <pose>.ids (u32 per pixel) and batches.tsv
    std::optional<u32>    sun_groups;        // --sun-groups: the sun's light-group mask set before the capture
    std::string           error;        // non-empty: the command line is refused with this text
};

// Opens the command's level or project and loads it into a new headless renderer, exactly as the
// shell's viewport does.
// `gameplay`, when given, receives the opened document's gameplay reading.
Result<render::PreviewPtr> load_capture_renderer(const CaptureCommand&,
                                                                       model::gameplay::Gameplay* gameplay = nullptr);

// nullopt when --capture is absent.
std::optional<CaptureCommand> parse_capture(std::span<const std::string> args);
int                           run_capture(const CaptureCommand&, std::ostream& out);

// Writes an RGBA8 frame as a PNG.
Status write_png_file(const std::filesystem::path&, const render::CapturedFrame&);

}  // namespace echo::ui
