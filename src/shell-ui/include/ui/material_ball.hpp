#pragma once

// The material preview's two pictures (MATERIALS_DESIGN 5.5), both captures from the viewport's own renderer:
// Moving is a sphere on the movable route lit at the target instance's position (CaptureOptions::ball);
// Still is a framed capture of the real target as the viewport draws it (its lightmap, or the stale hatch).

#include <array>
#include <chrono>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/renderer/preview.hpp>

#include <ui/material_api.hpp>

namespace echo::ui {

class EditorController;

enum class BallKind : u8 { Moving, Still };
// The Moving ball's look (MT-07). Still is always the real target, so neither applies to it.
enum class BallShape : u8 { Sphere, Cube, Plane };
enum class BallLight : u8 { Level, Neutral };   // Level: the probe and volume where it is used; Neutral: neither
inline constexpr std::array<const char*, 3> kBallShapeLabels{"Sphere", "Cube", "Plane"};
inline constexpr std::array<const char*, 3> kBallShapeKeys{"sphere", "cube", "plane"};   // the agent's words
inline constexpr std::array<const char*, 2> kBallLightLabels{"Here in the level", "Neutral"};
inline constexpr std::array<const char*, 2> kBallLightKeys{"level", "neutral"};
std::optional<BallShape> ball_shape_named(std::string_view key);
std::optional<BallLight> ball_light_named(std::string_view key);
struct BallLook {
    BallShape shape{};
    BallLight light{};
};
// The Material panel's Shape and Light: one editor-wide choice, which the agent's material.preview reads and sets.
BallLook& preview_look();

inline bool g_mutant_ball_ignores_busy = false;    // material_ball_tests: a busy renderer still gets a shot built each poll
inline bool g_mutant_ball_still_sphere = false;   // material_ball_tests: the Still picture draws the Moving sphere
inline bool g_mutant_ball_shape_ignored = false;  // fw_mat_preview_shapes: every shape draws the sphere
inline bool g_mutant_ball_light_ignored = false;  // fw_mat_preview_shapes: Neutral keeps the level's light
struct BallRequest {
    ResourceId             material{};
    u64                    revision{};
    BallKind               kind{};
    std::optional<ActorId> target;
    std::optional<Vec3>    at;   // with no target: the camera focus
    BallShape              shape{};
    BallLight              light{};
};
struct BallImage {
    BallRequest     req;
    std::vector<u8> rgba;   // kBallSize x kBallSize RGBA8; empty when there is no picture (why says so)
    bool            approximate{};
    std::string     why;
};

inline constexpr u32    kBallSize = 256;
inline constexpr f32    kBallRadius = 0.5f;
inline constexpr double kBallSlowCaptureMs = 8.0;   // a slower capture switches to release-only
inline constexpr auto   kBallInterval = std::chrono::milliseconds(250);
inline constexpr const char* kBallNoTarget = "Pick an object that has it";
inline constexpr const char* kBallBakeToSee = "Bake to see the final light";

// One capture in flight. A newer request of a kind replaces the pending one and discards an older result
// still on the GPU. Submits at most one per kBallInterval; once a capture records slower than
// kBallSlowCaptureMs, only a request left unchanged for kBallInterval (the release) renders. Main thread.
class MaterialBall {
public:
    MaterialBall(const EditorController&, render::PreviewRenderer&);
    void                   request(const BallRequest&);
    std::vector<BallImage> take_done();
    bool                   release_only() const noexcept { return slow_; }
    double                 last_capture_ms() const noexcept { return last_capture_ms_; }
    std::size_t            shots_built() const noexcept { return shots_built_; }

private:
    using Clock = std::chrono::steady_clock;
    struct Pending {
        BallRequest       req;
        Clock::time_point since;
    };
    struct InFlight {
        render::CaptureTicket ticket;
        BallRequest           req;
        bool                  approximate{};
        std::string           why;
    };
    void submit(Clock::time_point now);

    const EditorController&                c_;
    render::PreviewRenderer&               renderer_;
    std::array<std::optional<Pending>, 2>  pending_;
    std::optional<InFlight>                in_flight_;
    std::vector<BallImage>                 done_;
    Clock::time_point                      last_submit_{};
    double                                 last_capture_ms_{};
    std::size_t                            shots_built_{};
    bool                                   slow_{};
};

// The camera and options one request captures with; a refusal carries the sentence the slot shows.
struct BallShot {
    render::FlyCamera      camera;
    render::CaptureOptions options;
    bool                   approximate{};
    std::string            why;   // set beside a picture: the Still target's bake is stale
};
Result<BallShot> ball_shot(const EditorController&, const render::PreviewRenderer&, const BallRequest&);
// ball_shot for a material the renderer knows by its key alone (a game material); req.material is not read.
Result<BallShot> key_ball_shot(const render::PreviewRenderer&, u64 key, bool approximate, const BallRequest&);

inline bool g_mutant_thumb_ignores_values = false;   // material_ball_tests: the fingerprint leaves socket values out

// What a material's picture depends on: its key, base, pass, users and every socket's switch, value and map.
u64 material_fingerprint(const MaterialGraph&);

// The mesh the Moving ball draws, model space, centred on the origin, inside a sphere of `radius`.
render::MeshScene ball_mesh(BallShape, f32 radius);
// Gives a ball capture the shape and light; the agent's material renders and the editor's ball share it.
void apply_ball_look(render::CaptureOptions&, BallShape, BallLight);

// The library's pictures (MATERIALS_DESIGN 5.6): one Moving ball per material, rendered the first time its row asks
// and again only when its fingerprint changes, one capture at a time through a MaterialBall of its own. Main thread.
class BallThumbnails {
public:
    // Where a material's ball is lit: an actor that draws it, else a point.
    using WhereFn = std::function<std::pair<std::optional<ActorId>, std::optional<Vec3>>(u64 key)>;
    struct Picture {
        std::vector<u8> rgba;   // kBallSize x kBallSize RGBA8, or empty: why says why, or the first render is pending
        std::string     why;
        bool            approximate{};
        u64             serial{};   // changes with every new picture
    };

    BallThumbnails(const EditorController&, render::PreviewRenderer&, WhereFn where);
    // The material's current picture. Reads the material once per document revision; queues a render when it changed.
    const Picture& get(ResourceId material, u64 doc_revision);
    void           update();   // collects a finished capture and asks for the next queued one
    // Forgets every picture (another level opened). A capture in flight is still collected, so the renderer's one
    // capture slot is never left held, and its picture is dropped.
    void           clear();
    u32            renders_asked() const noexcept { return asked_count_; }
    bool           idle() const noexcept { return !asked_ && queue_.empty(); }   // no render queued or in flight

private:
    struct Entry {
        Picture picture;
        u64     key{};
        u64     checked_revision{~0ull};
        u64     fingerprint{};
        std::optional<u64> drawn_fingerprint;   // set once a render (or a refusal) answered for this fingerprint
        bool    queued{};
    };
    const EditorController&                c_;
    WhereFn                                where_;
    MaterialBall                           ball_;
    std::unordered_map<ResourceId, Entry>  entries_;
    std::deque<ResourceId>                 queue_;
    std::optional<ResourceId>              asked_;
    u32                                    asked_count_{};
    u64                                    serial_{};
};

// The export ships `actor` as a movable: its CInstanceModelCRWin10 asset is an imported mesh (FACTS_P0 U-11).
bool ships_as_movable(const model::Document&, ActorId);

}  // namespace echo::ui
