#include <ui/capture_cli.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>

#include <miniz.h>

#include <echo/foundation/primitives.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/renderer/scene.hpp>
#include <echo/renderer/shader_programs.hpp>
#include <echo/renderer/shaderset_link.hpp>
#include <echo/bakes/bake.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/journal_lights.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <ui/mesh_source.hpp>
#include <ui/state_lighting.hpp>
#include <ui/session.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/stream_sinks.hpp>

namespace echo::ui {

using render::kWorldUp;
using render::vec3_add;
using render::vec3_cross;
using render::vec3_length;
using render::vec3_normalize;
using render::vec3_scale;
using render::vec3_sub;

namespace {

constexpr f32 kPi = 3.14159265358979f;

Diagnostic blocking(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
    return text;
}

std::vector<std::string_view> split(std::string_view text, char separator) {
    std::vector<std::string_view> cells;
    for (std::size_t start = 0;;) {
        const std::size_t stop = text.find(separator, start);
        cells.push_back(text.substr(start, stop == std::string_view::npos ? std::string_view::npos : stop - start));
        if (stop == std::string_view::npos) return cells;
        start = stop + 1;
    }
}

bool parse_f32(std::string_view text, f32& value) {
    text = trim(text);
    const char* end = text.data() + text.size();
    const auto [stop, failure] = std::from_chars(text.data(), end, value);
    return failure == std::errc{} && stop == end && std::isfinite(value);
}

std::string fixed(f32 value) {
    char text[32];
    std::snprintf(text, sizeof text, "%.6f", static_cast<double>(value));
    return text;
}

std::string vec_text(Vec3 v) { return "(" + fixed(v.x) + "," + fixed(v.y) + "," + fixed(v.z) + ")"; }

// Rotates v by the unit quaternion q = (x, y, z, w).
Vec3 rotate(const std::array<f32, 4>& q, Vec3 v) {
    const Vec3 u{q[0], q[1], q[2]};
    const f32  w = q[3];
    const Vec3 t = vec3_scale(vec3_cross(u, v), 2.f);
    return vec3_add(vec3_add(v, vec3_scale(t, w)), vec3_cross(u, t));
}

// The quaternion of a camera at rest looking down +Z, turned to look along `forward` with no roll:
// pitch about +X, then yaw about +Y.
std::array<f32, 4> look_quat(Vec3 forward) {
    forward = vec3_normalize(forward);
    const f32 yaw = std::atan2(forward.x, forward.z);
    const f32 pitch = -std::asin(std::clamp(forward.y, -1.f, 1.f));
    const f32 cy = std::cos(yaw * 0.5f), sy = std::sin(yaw * 0.5f);
    const f32 cp = std::cos(pitch * 0.5f), sp = std::sin(pitch * 0.5f);
    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}

CapturePose pose_at(std::string id, Vec3 eye, Vec3 target, f32 fovy, std::string note) {
    return CapturePose{std::move(id), eye, look_quat(vec3_sub(target, eye)), fovy, std::move(note)};
}

bool parse_size(std::string_view text, u32& width, u32& height) {
    const std::size_t x = text.find('x');
    if (x == std::string_view::npos) return false;
    const auto dimension = [](std::string_view part, u32& value) {
        const auto [stop, failure] = std::from_chars(part.data(), part.data() + part.size(), value);
        return failure == std::errc{} && stop == part.data() + part.size() && value >= 16 && value <= 16384;
    };
    return dimension(text.substr(0, x), width) && dimension(text.substr(x + 1), height);
}

Status write_png(const std::filesystem::path& file, const render::CapturedFrame& frame) {
    std::size_t length = 0;
    void* png = tdefl_write_image_to_png_file_in_memory_ex(frame.rgba.data(), static_cast<int>(frame.width),
                                                           static_cast<int>(frame.height), 4, &length, 6, MZ_FALSE);
    if (png == nullptr) return Status({blocking("CAPTURE.PNG_ENCODE", "the frame could not be encoded as PNG: " + echo::path_utf8(file))});
    const Status written = fs_bytes::write_all_bytes(file, std::span<const u8>(static_cast<const u8*>(png), length));
    mz_free(png);
    return written;
}

}  // namespace

Status write_png_file(const std::filesystem::path& file, const render::CapturedFrame& frame) {
    return write_png(file, frame);
}

namespace {

// The bake a saved project's viewport shows on open: the project cache's entry for the map as it stands
// (BakeController's baked-from lookup). Empty for a stock level, an unsaved map, or a map edited since.
bakes::BakeState project_bake(const EditorSession& session) {
    if (session.project_path().empty()) return {};
    const BakeCache cache(bake_cache_root(session));
    return cache.find_baked_from(fingerprint_digest(lighting_fingerprints(session)));
}

// The shell's level-load path (app_main.cpp rebuild_scene): the Document's own meshes, materials and
// textures over the corpus, and the bound bake, so a custom map's imports and lighting are what it draws.
Status load_level(const EditorSession& session, render::PreviewRenderer& renderer) {
    if (Status status = renderer.set_scene(render::build_scene(session.document(), 1)); !status.ok()) return status;
    ViewportAssets assets(
        session.corpus(), session.settings().level_name,
        [&session](std::vector<u8>& out) { return importers::document_static_instances(session.document(), out); },
        &session.document());
    const render::MeshScene mesh = render::build_mesh_scene(renderer.scene(), assets.level_mesh_sources());
    if (Status status = renderer.set_mesh_scene(mesh); !status.ok()) return status;
    render::LightmapScene lightmaps = build_bound_lightmaps(session, project_bake(session), renderer.scene(), mesh);
    const bool gi_live = lightmaps.active();
    if (Status status = renderer.set_lightmap_scene(std::move(lightmaps)); !status.ok()) return status;
    if (Status status = apply_game_look(session, gi_live, renderer); !status.ok()) return status;
    // The renderer keeps the providers to decode later assets; the capture never edits, so it drops them here.
    return renderer.set_material_scene(render::build_material_scene(mesh, assets.material_sources()));
}

void print_diagnostics(std::ostream& out, std::string_view what, std::span<const Diagnostic> diagnostics) {
    out << "CAPTURE refused: " << what << "\n";
    for (const Diagnostic& d : diagnostics) out << "  " << d.code << " " << d.message << "\n";
}

}  // namespace

Result<CapturePose> parse_pose_csv(std::string_view csv) {
    const std::vector<std::string_view> cells = split(trim(csv), ',');
    f32 v[8]{};
    if (cells.size() != 8) {
        return std::vector{blocking("CAPTURE.POSE_FIELDS", "a pose is px,py,pz,qx,qy,qz,qw,fovy (8 numbers), not \"" + std::string(csv) + "\"")};
    }
    for (std::size_t i = 0; i < 8; ++i) {
        if (!parse_f32(cells[i], v[i])) {
            return std::vector{blocking("CAPTURE.POSE_NUMBER", "pose field " + std::to_string(i + 1) + " is not a number: \"" + std::string(cells[i]) + "\"")};
        }
    }
    const f32 norm = std::sqrt(v[3] * v[3] + v[4] * v[4] + v[5] * v[5] + v[6] * v[6]);
    if (std::fabs(norm - 1.f) > 1e-3f) {
        return std::vector{blocking("CAPTURE.POSE_QUAT", "the pose quaternion has length " + fixed(norm) + "; it must be a unit rotation")};
    }
    if (!(v[7] > 0.01f && v[7] < kPi - 0.01f)) {
        return std::vector{blocking("CAPTURE.POSE_FOVY", "fovy is the vertical field of view in radians, between 0.01 and pi; got " + fixed(v[7]))};
    }
    CapturePose pose;
    pose.eye = {v[0], v[1], v[2]};
    pose.quat = {v[3] / norm, v[4] / norm, v[5] / norm, v[6] / norm};
    pose.fovy = v[7];
    return pose;
}

Result<std::vector<CapturePose>> parse_pose_file(std::string_view text) {
    std::vector<CapturePose> poses;
    std::size_t              line_number = 0;
    for (std::string_view line : split(text, '\n')) {
        ++line_number;
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> cells = split(line, '\t');
        const std::string where = "line " + std::to_string(line_number);
        if (cells.size() < 2 || trim(cells[0]).empty()) {
            return std::vector{blocking("CAPTURE.POSES_ROW", where + ": a pose row is id<TAB>px,py,pz,qx,qy,qz,qw,fovy[<TAB>note]")};
        }
        Result<CapturePose> pose = parse_pose_csv(cells[1]);
        if (!pose.ok()) {
            std::vector<Diagnostic> diagnostics(pose.diagnostics().begin(), pose.diagnostics().end());
            for (Diagnostic& d : diagnostics) d.message = where + ": " + d.message;
            return diagnostics;
        }
        pose.value().id = std::string(trim(cells[0]));
        if (cells.size() > 2) pose.value().note = std::string(trim(cells[2]));
        for (const CapturePose& seen : poses) {
            if (seen.id == pose.value().id) return std::vector{blocking("CAPTURE.POSES_DUPLICATE", where + ": pose id " + seen.id + " appears twice")};
        }
        poses.push_back(std::move(pose.value()));
    }
    if (poses.empty()) return std::vector{blocking("CAPTURE.POSES_EMPTY", "the poses file has no pose rows")};
    return poses;
}

std::string pose_csv(const CapturePose& pose) {
    return fixed(pose.eye.x) + "," + fixed(pose.eye.y) + "," + fixed(pose.eye.z) + "," + fixed(pose.quat[0]) + "," +
           fixed(pose.quat[1]) + "," + fixed(pose.quat[2]) + "," + fixed(pose.quat[3]) + "," + fixed(pose.fovy);
}

std::string pose_file_text(std::span<const CapturePose> poses, std::string_view header_comment) {
    std::string text;
    for (std::string_view line : split(header_comment, '\n')) text += "# " + std::string(line) + "\n";
    text += "# id\tpx,py,pz,qx,qy,qz,qw,fovy\tnote\n";
    for (const CapturePose& pose : poses) text += pose.id + "\t" + pose_csv(pose) + "\t" + pose.note + "\n";
    return text;
}

PoseCamera camera_from_pose(const CapturePose& pose) {
    const Vec3 forward = vec3_normalize(rotate(pose.quat, Vec3{0.f, 0.f, 1.f}));
    const Vec3 right = rotate(pose.quat, Vec3{-1.f, 0.f, 0.f});   // forward x up: the game basis
    PoseCamera result;
    result.camera.eye = pose.eye;
    result.camera.yaw = std::atan2(forward.x, forward.z);
    result.camera.pitch = std::asin(std::clamp(forward.y, -1.f, 1.f));
    result.camera.fovy = pose.fovy;
    // Measured from the horizontal plane; a camera looking straight up or down has no defined roll.
    const Vec3 level_right = vec3_cross(forward, kWorldUp);
    result.roll = vec3_length(level_right) < 1e-4f ? 0.f : std::asin(std::clamp(right.y, -1.f, 1.f));
    return result;
}

std::vector<CapturePose> auto_poses(const Aabb& bounds, f32 fovy) {
    const Vec3 lo = bounds.lo, hi = bounds.hi;
    const Vec3 c{(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    const Vec3 half{(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
    const bool long_z = half.z >= half.x;
    // along(a, s): a point at fraction a of the half-extent along the long axis and s along the short.
    const auto at = [&](f32 along_long, f32 up, f32 along_short) {
        return long_z ? Vec3{c.x + along_short * half.x, c.y + up * half.y, c.z + along_long * half.z}
                      : Vec3{c.x + along_long * half.x, c.y + up * half.y, c.z + along_short * half.z};
    };
    return {
        pose_at("a1_centre_long_pos", at(0.f, 0.f, 0.f), at(1.f, 0.f, 0.f), fovy, "centre, looking down the long axis (+)"),
        pose_at("a2_centre_long_neg", at(0.f, 0.f, 0.f), at(-1.f, 0.f, 0.f), fovy, "centre, looking down the long axis (-)"),
        pose_at("a3_centre_short", at(0.f, 0.f, 0.f), at(0.f, 0.f, 1.f), fovy, "centre, looking across the short axis"),
        pose_at("a4_end_to_centre", at(0.6f, 0.1f, 0.f), at(0.f, 0.f, 0.f), fovy, "from 60% down the long axis back to the centre"),
        pose_at("a5_overview_high", at(0.45f, 0.6f, 0.6f), at(0.f, -0.2f, 0.f), fovy, "high corner overview towards the centre"),
        pose_at("a6_floor_down", at(-0.3f, 0.3f, 0.f), at(-0.55f, -0.8f, 0.f), fovy, "looking down at the floor"),
    };
}

std::vector<CapturePose> spawn_poses(std::span<const Vec3> spawns, std::size_t anchor, const Aabb& bounds, f32 fovy) {
    constexpr f32 kEyeHeight = 1.6f;
    constexpr f32 kLookDistance = 10.f;
    constexpr f32 kOverviewHeight = 12.f;
    const bool long_z = bounds.hi.z - bounds.lo.z >= bounds.hi.x - bounds.lo.x;
    const Vec3 along = long_z ? Vec3{0.f, 0.f, 1.f} : Vec3{1.f, 0.f, 0.f};
    const Vec3 across = long_z ? Vec3{1.f, 0.f, 0.f} : Vec3{0.f, 0.f, 1.f};
    const auto offset = [](Vec3 p, Vec3 dir, f32 by, f32 up) { return Vec3{p.x + dir.x * by, p.y + dir.y * by + up, p.z + dir.z * by}; };

    const Vec3  eye = offset(spawns[anchor], along, 0.f, kEyeHeight);
    Vec3        centroid{};
    std::size_t farthest = anchor;
    f32         farthest_d2 = 0.f;
    for (std::size_t i = 0; i < spawns.size(); ++i) {
        centroid = offset(centroid, spawns[i], 1.f / static_cast<f32>(spawns.size()), 0.f);
        const Vec3 d = vec3_sub(spawns[i], spawns[anchor]);
        const f32  d2 = d.x * d.x + d.y * d.y + d.z * d.z;
        if (d2 > farthest_d2) {
            farthest_d2 = d2;
            farthest = i;
        }
    }
    const Vec3 far_eye = farthest == anchor ? offset(eye, along, -kLookDistance, 0.f) : offset(spawns[farthest], along, 0.f, kEyeHeight);
    return {
        pose_at("a1_centre_long_pos", eye, offset(eye, along, kLookDistance, 0.f), fovy, "anchor spawn, looking down the long axis (+)"),
        pose_at("a2_centre_long_neg", eye, offset(eye, along, -kLookDistance, 0.f), fovy, "anchor spawn, looking down the long axis (-)"),
        pose_at("a3_centre_short", eye, offset(eye, across, kLookDistance, 0.f), fovy, "anchor spawn, looking across the short axis"),
        pose_at("a4_end_to_centre", far_eye, eye, fovy, "from the spawn farthest from the anchor, back to it"),
        pose_at("a5_overview_high", offset(centroid, along, 0.f, kOverviewHeight), eye, fovy, "high over the spawn centroid, towards the anchor"),
        pose_at("a6_floor_down", eye, offset(eye, along, 2.f, -kEyeHeight), fovy, "looking down at the floor ahead of the anchor spawn"),
    };
}

std::size_t anchor_spawn(std::span<const model::gameplay::Spawn> spawns) noexcept {
    for (std::size_t i = 0; i < spawns.size(); ++i) {
        if (spawns[i].kind == model::gameplay::SpawnKind::Primary) return i;
    }
    for (std::size_t i = 0; i < spawns.size(); ++i) {
        if (spawns[i].kind == model::gameplay::SpawnKind::Team) return i;
    }
    return 0;
}

namespace {

// Render sanity's key to <pose>.ids and <pose>.tids: one row per mesh batch, id = batch + 1 (preview.hpp
// CapturedFrame::draw_ids, translucent_draw_ids).
// The k_time0_x a capture draws at: kCaptureShaderTime, or ECHO_SHADER_TIME (seconds) to show another flipbook
// frame as evidence. batches.tsv records it, since sanity exceptions key on it.
float capture_shader_time() {
    const char* text = std::getenv("ECHO_SHADER_TIME");
    if (text == nullptr || *text == '\0') return render::kCaptureShaderTime;
    char* end = nullptr;
    const float seconds = std::strtof(text, &end);
    return *end == '\0' && std::isfinite(seconds) ? seconds : render::kCaptureShaderTime;
}

Status write_batch_table(const std::filesystem::path& file, const render::PreviewRenderer& renderer, float shader_time) {
    const render::MeshScene&     mesh = renderer.mesh_scene();
    const render::MaterialScene& materials = renderer.material_scene();
    const bool                   has_passes = materials.batch_pass.size() == mesh.batches.size();
    foundation::AtomicTextFile table(file);
    std::ostream& out = table.out();
    out << "id\tkind\tprogram\tshaderset\tmodel\tmaterial\tinstances\ttwo_sided\tshader_time\n";
    for (std::size_t b = 0; b < mesh.batches.size(); ++b) {
        const render::MeshBatch& batch = mesh.batches[b];
        const char* kind = batch.environment ? "backdrop" : batch.mesh_row == render::MeshBatch::kNoMeshRow ? "dynamic" : "static";
        std::string program = "-";
        if (has_passes) {
            const render::BatchPass& pass = materials.batch_pass[b];
            if (pass.shader_program != nullptr) program = pass.shader_program->ps;
            else if (pass.program != nullptr) program = "backdrop_program";
            else if (pass.fx != nullptr) program = "fx";
            else if (pass.lit_backdrop) program = "lit_backdrop";
        }
        // shader_sanity.py reads these columns; the default stream format of a double is printf's %g.
        out << b + 1 << '\t' << kind << '\t' << program << '\t' << foundation::HexKey(static_cast<u64>(batch.shaderset)) << '\t'
            << foundation::HexKey(static_cast<u64>(batch.model_asset)) << '\t' << foundation::HexKey(static_cast<u64>(batch.material)) << '\t'
            << batch.instance_count << '\t' << (has_passes && materials.batch_pass[b].two_sided ? 1 : 0) << '\t'
            << static_cast<double>(shader_time) << '\n';
    }
    return table.commit();
}

}  // namespace

std::optional<CaptureCommand> parse_capture(std::span<const std::string> args) {
    CaptureCommand command;
    bool           found = false;
    int            pose_sources = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (flag == "--draw-ids") {
            command.draw_ids = true;
            continue;
        }
        if (flag != "--capture" && flag != "--size" && flag != "--pose" && flag != "--poses" && flag != "--auto-poses" &&
            flag != "--level" && flag != "--project" && flag != "--corpus" && flag != "--names" && flag != "--levels" &&
            flag != "--roster" && flag != "--sun-groups") {
            continue;
        }
        if (i + 1 >= args.size()) {
            command.error = flag + " needs a value";
            continue;
        }
        const std::string& value = args[++i];
        if (flag == "--capture") {
            command.out = value;
            found = true;
        } else if (flag == "--size") {
            if (!parse_size(value, command.width, command.height)) command.error = "--size is WxH, each 16..16384, not \"" + value + "\"";
        } else if (flag == "--pose") {
            command.source = PoseSource::One;
            command.pose = value;
            ++pose_sources;
        } else if (flag == "--poses" || flag == "--auto-poses") {
            command.source = flag == "--poses" ? PoseSource::File : PoseSource::Auto;
            command.poses_file = value;
            ++pose_sources;
        } else if (flag == "--level") command.level = value;
        else if (flag == "--project") command.project = value;
        else if (flag == "--corpus") command.corpus = value;
        else if (flag == "--names") command.symbol_pool = value;
        else if (flag == "--levels") command.level_names = value;
        else if (flag == "--roster") command.roster = value;
        else if (flag == "--sun-groups") {
            u32 groups = 0;
            const char* end = value.data() + value.size();
            const bool hex = value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X');
            const auto parsed = std::from_chars(value.data() + (hex ? 2 : 0), end, groups, hex ? 16 : 10);
            if (parsed.ec != std::errc{} || parsed.ptr != end || groups > 0xFFFFu) {
                command.error = "--sun-groups is a 16-bit light-group mask such as 0xFFFF, not \"" + value + "\"";
            } else {
                command.sun_groups = groups;
            }
        }
    }
    if (!found) return std::nullopt;
    if (command.error.empty() && command.width == 0) command.error = "--size WxH is required";
    if (command.error.empty() && pose_sources != 1) command.error = "exactly one of --pose, --poses or --auto-poses is required";

    std::error_code ec;
    if (command.corpus.empty()) {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_CORPUS") == 0 && value != nullptr) command.corpus = value;
        std::free(value);
    }
    if (command.symbol_pool.empty() && std::filesystem::exists("recon/name_recovery/symbol_pool.txt", ec)) {
        command.symbol_pool = "recon/name_recovery/symbol_pool.txt";
    }
    if (command.level_names.empty() && std::filesystem::exists("recon/name_recovery/level_names.json", ec)) {
        command.level_names = "recon/name_recovery/level_names.json";
    }
    if (command.roster.empty() && std::filesystem::exists("registry/level_roster.tsv", ec)) {
        command.roster = "registry/level_roster.tsv";
    }
    if (command.error.empty() && command.corpus.empty()) command.error = "no corpus: pass --corpus <dir> or set ECHO_CORPUS";
    return command;
}

Result<render::PreviewPtr> load_capture_renderer(const CaptureCommand& command, model::gameplay::Gameplay* gameplay) {
    EditorSession   session;
    HeadlessOptions sources;
    sources.corpus = command.corpus;
    sources.symbol_pool = command.symbol_pool;
    sources.level_names = command.level_names;
    sources.roster = command.roster;
    load_headless_sources(session, sources);
    const Status opened = command.project.empty() ? session.open_stock_level(command.corpus, command.level)
                                                  : session.open_project(command.project);
    if (!opened.ok()) return std::vector<Diagnostic>(opened.diagnostics().begin(), opened.diagnostics().end());
    if (gameplay != nullptr) *gameplay = model::gameplay::read_gameplay(session.document());
    if (command.sun_groups) {
        const model::SceneLight* sun = nullptr;
        for (const model::SceneLight& l : session.document().lights) {
            const model::LightFields f = model::read_fields(l);
            if (f.kind == LightKind::Directional && f.sun) sun = &l;
        }
        if (sun == nullptr) return std::vector<Diagnostic>{{Severity::Blocking, "CAPTURE.SUN.NONE", "--sun-groups: the level has no sun", {}, {}}};
        model::SceneLight next = *sun;
        model::LightFields fields = model::read_fields(next);
        fields.light_mask = *command.sun_groups;
        if (const Status written = model::write_fields(next, fields); !written.ok()) {
            return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
        }
        if (!session.apply(persist::author_set_light(session.document(), sun->id, {next.name, next.pose, next.baked, next.row}, "Sun light groups"))) {
            return std::vector<Diagnostic>{{Severity::Blocking, "CAPTURE.SUN.EDIT", "--sun-groups: the sun's light groups could not be set", {}, {}}};
        }
    }

    Result<render::PreviewPtr> created = render::PreviewRenderer::create({});
    if (!created.ok()) return created;
    created.value()->set_game_view(true);   // a capture is the game's frame, without the editor's markers
    if (const Status loaded = load_level(session, *created.value()); !loaded.ok()) {
        return std::vector<Diagnostic>(loaded.diagnostics().begin(), loaded.diagnostics().end());
    }
    return created;
}

int run_capture(const CaptureCommand& command, std::ostream& out) {
    if (!command.error.empty()) {
        out << "CAPTURE refused: " << command.error << "\n";
        return 2;
    }

    std::vector<CapturePose> poses;
    if (command.source == PoseSource::One) {
        Result<CapturePose> pose = parse_pose_csv(command.pose);
        if (!pose.ok()) {
            print_diagnostics(out, "--pose", pose.diagnostics());
            return 2;
        }
        pose.value().id = echo::path_utf8(command.out.stem());
        poses.push_back(pose.value());
    } else if (command.source == PoseSource::File) {
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(command.poses_file);
        if (!bytes.ok()) {
            print_diagnostics(out, "cannot read " + echo::path_utf8(command.poses_file), bytes.diagnostics());
            return 2;
        }
        Result<std::vector<CapturePose>> parsed =
            parse_pose_file(std::string_view(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size()));
        if (!parsed.ok()) {
            print_diagnostics(out, echo::path_utf8(command.poses_file), parsed.diagnostics());
            return 2;
        }
        poses = std::move(parsed.value());
    }

    model::gameplay::Gameplay                                  gameplay;
    Result<render::PreviewPtr> loaded = load_capture_renderer(command, &gameplay);
    if (!loaded.ok()) {
        print_diagnostics(out, "the level did not load", loaded.diagnostics());
        return 1;
    }
    render::PreviewRenderer& renderer = *loaded.value();
    const render::LightmapScene& bound = renderer.lightmaps();
    out << "CAPTURE lighting "
        << (bound.baked_tables ? "baked" : bound.active() ? "stock: the level's shipped lightmaps (no current project bake)"
                               : "unlit: no bake is bound, so surfaces show their textures display-referred")
        << "\n";
    if (!command.project.empty() && !bound.baked_tables) {
        out << "CAPTURE refused: " << echo::path_utf8(command.project)
            << " has no current bake in its project cache, so the capture would not show our lighting\n";
        return 1;
    }

    if (command.source == PoseSource::Auto) {
        const render::MeshScene& mesh = renderer.mesh_scene();
        if (!mesh.has_bounds) {
            out << "CAPTURE refused: the level has no mesh bounds to derive poses from\n";
            return 1;
        }
        const render::SceneData& scene = renderer.scene();
        std::vector<Vec3>        spawn_positions;
        std::vector<model::gameplay::Spawn> placed;
        for (const model::gameplay::Spawn& spawn : gameplay.spawns) {
            const auto it = std::find(scene.actor_ids.begin(), scene.actor_ids.end(), spawn.actor);
            if (it == scene.actor_ids.end()) continue;
            const f32* m = scene.actor_world[static_cast<std::size_t>(it - scene.actor_ids.begin())].m;
            spawn_positions.push_back({m[3], m[7], m[11]});
            placed.push_back(spawn);
        }
        std::string header;
        if (spawn_positions.empty()) {
            poses = auto_poses(mesh.bounds, kFittedGameFovy);
            header = "auto poses for " + command.level + ", derived from the mesh bounds lo " + vec_text(mesh.bounds.lo) +
                     " hi " + vec_text(mesh.bounds.hi);
        } else {
            const std::size_t anchor = anchor_spawn(placed);
            poses = spawn_poses(spawn_positions, anchor, mesh.bounds, kFittedGameFovy);
            header = "auto poses for " + command.level + ", anchored on " + std::to_string(spawn_positions.size()) +
                     " spawn actors; anchor spawn id " + std::to_string(placed[anchor].id) + " at " +
                     vec_text(spawn_positions[anchor]) + ", long axis from the mesh bounds";
        }
        const std::string text = pose_file_text(poses, header);
        if (Status written = fs_bytes::write_all_bytes(command.poses_file, std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
            !written.ok()) {
            print_diagnostics(out, "cannot write " + echo::path_utf8(command.poses_file), written.diagnostics());
            return 1;
        }
        out << "CAPTURE wrote " << poses.size() << " auto poses to " << echo::path_utf8(command.poses_file) << "\n";
    }

    const bool single = command.source == PoseSource::One;
    std::error_code ec;
    if (!single) std::filesystem::create_directories(command.out, ec);
    const float shader_time = capture_shader_time();
    renderer.set_shader_time(shader_time);
    if (shader_time != render::kCaptureShaderTime) out << "CAPTURE shader time " << shader_time << " s (ECHO_SHADER_TIME)\n";
    if (command.draw_ids) {
        const std::filesystem::path table = (single ? command.out.parent_path() : command.out) / "batches.tsv";
        if (const Status written = write_batch_table(table, renderer, shader_time); !written.ok()) {
            print_diagnostics(out, echo::path_utf8(table), written.diagnostics());
            return 1;
        }
    }
    int failures = 0;
    for (const CapturePose& pose : poses) {
        const PoseCamera view = camera_from_pose(pose);
        const std::filesystem::path file = single ? command.out : command.out / (pose.id + ".png");
        char line[512];
        std::snprintf(line, sizeof line, "%s %ux%u eye=(%.3f,%.3f,%.3f) yaw=%.3f pitch=%.3f fovy=%.4f dropped_roll=%.4fdeg",
                      pose.id.c_str(), command.width, command.height, pose.eye.x, pose.eye.y, pose.eye.z,
                      view.camera.yaw * 180.f / kPi, view.camera.pitch * 180.f / kPi, pose.fovy, view.roll * 180.f / kPi);
        if (std::fabs(view.roll) > kMaxDroppedRollRadians) {
            out << "CAPTURE FAIL " << line << " -- the pose has roll the editor camera cannot represent\n";
            ++failures;
            continue;
        }
        Result<render::CapturedFrame> frame =
            renderer.capture(view.camera, command.width, command.height, {.selection_outline = false, .draw_ids = command.draw_ids});
        if (!frame.ok()) {
            print_diagnostics(out, pose.id, frame.diagnostics());
            ++failures;
            continue;
        }
        if (const Status written = write_png(file, frame.value()); !written.ok()) {
            print_diagnostics(out, echo::path_utf8(file), written.diagnostics());
            ++failures;
            continue;
        }
        if (command.draw_ids) {
            const auto write_ids = [&](const char* extension, const std::vector<u32>& ids) {
                std::filesystem::path ids_file = file;
                ids_file.replace_extension(extension);
                const Status written = fs_bytes::write_all_bytes(
                    ids_file, std::span<const u8>(reinterpret_cast<const u8*>(ids.data()), ids.size() * sizeof(u32)));
                if (!written.ok()) print_diagnostics(out, echo::path_utf8(ids_file), written.diagnostics());
                return written.ok();
            };
            std::filesystem::path shaders_file = file;
            shaders_file.replace_extension(".cps");   // u8 per batch: render::ColourShader
            const std::vector<render::ColourShader>& shaders = frame.value().colour_shaders;
            const Status shaders_written = fs_bytes::write_all_bytes(
                shaders_file, std::span<const u8>(reinterpret_cast<const u8*>(shaders.data()), shaders.size()));
            if (!shaders_written.ok()) print_diagnostics(out, echo::path_utf8(shaders_file), shaders_written.diagnostics());
            if (!shaders_written.ok() || !write_ids(".ids", frame.value().draw_ids)
                || !write_ids(".tids", frame.value().translucent_draw_ids)) {
                ++failures;
                continue;
            }
        }
        out << "CAPTURE OK " << line << " -> " << echo::path_utf8(file) << "\n";
    }
    out << "CAPTURE " << (failures == 0 ? "PASS" : "FAIL") << " " << poses.size() - failures << "/" << poses.size() << " frames\n";
    return failures == 0 ? 0 : 1;
}

}  // namespace echo::ui
