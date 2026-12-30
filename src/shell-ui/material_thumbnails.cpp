#include <ui/material_thumbnails.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <numbers>
#include <system_error>
#include <unordered_map>

#include <echo/foundation/primitives.hpp>
#include <echo/renderer/camera.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/renderer/scene.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {
namespace fs = std::filesystem;

namespace {

constexpr std::size_t kBytes = std::size_t{MaterialThumbnails::kEdge} * MaterialThumbnails::kEdge * 4;
// Bump when the picture changes (camera, sphere, renderer defaults): old files are then never read.
constexpr const char* kPictureVersion = "sphere-1";

fs::path cache_file(const fs::path& dir, const fs::path& corpus, const std::string& level, const importers::ShadersetRow& row) {
    char key[160];
    std::snprintf(key, sizeof key, "|%s|%016llx|%llu", kPictureVersion, static_cast<unsigned long long>(row.shaderset),
                  static_cast<unsigned long long>(row.element));
    char name[40];
    std::snprintf(name, sizeof name, "%016llx.rgba",
                  static_cast<unsigned long long>(static_cast<u64>(rad_hash(echo::generic_path_utf8(corpus) + "|" + level + key))));
    return dir / name;
}

bool is_build_folder(const fs::directory_entry& e) {
    std::error_code ec;
    const std::string name = echo::path_utf8(e.path().filename());
    return e.is_directory(ec) && name.size() == 17 && name[0] == 'b'
           && std::all_of(name.begin() + 1, name.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

bool read_cached(const fs::path& file, std::vector<u8>& rgba) {
    std::error_code ec;
    if (fs::file_size(file, ec) != kBytes || ec) return false;
    std::ifstream in(file, std::ios::binary);
    rgba.resize(kBytes);
    if (in.read(reinterpret_cast<char*>(rgba.data()), static_cast<std::streamsize>(kBytes))) return true;
    rgba.clear();
    return false;
}

// Written beside and renamed over, so a reader never sees half a picture.
void write_cached(const fs::path& file, const std::vector<u8>& rgba) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    fs::path part = file;
    part += ".part";
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        if (!out.write(reinterpret_cast<const char*>(rgba.data()), static_cast<std::streamsize>(rgba.size()))) return;
    }
    fs::rename(part, file, ec);
    if (ec) fs::remove(part, ec);
}

struct Donor {
    const model::Actor* prop{};
    u64                 model{};
    u32                 index{};
};

using PlacedModels = std::unordered_map<u64, const model::Actor*>;   // model -> a stock prop drawing it

// Placed stock props whose model's run in the level's table holds the row, in table order.
std::vector<Donor> find_donors(const PlacedModels& placed, const std::vector<importers::ShadersetRowUser>& users,
                               const importers::ShadersetRow& row) {
    std::vector<Donor> out;
    for (const importers::ShadersetRowUser& u : users) {
        if (!(u.row == row)) continue;
        if (const auto it = placed.find(u.model); it != placed.end()) out.push_back({it->second, u.model, u.index});
    }
    return out;
}

// That prop alone at the origin gives the batch that binds the row the way the level does; its
// geometry is then swapped for a sphere and nothing else about the draw changes.
std::vector<u8> render_row(render::PreviewRenderer& renderer, ViewportAssets& assets, const Donor& donor) {
    model::Document alone;
    alone.actors.push_back(*donor.prop);
    alone.actors.back().parent.reset();
    alone.actors.back().transform = {};
    if (!renderer.set_scene(render::build_scene(alone, 1)).ok()) return {};
    const render::MeshScene built = render::build_mesh_scene(renderer.scene(), assets.mesh_sources());
    const auto batch = std::find_if(built.batches.begin(), built.batches.end(), [&](const render::MeshBatch& b) {
        return b.model_asset == donor.model && b.shaderset_index == donor.index && b.instance_count > 0;
    });
    if (batch == built.batches.end()) return {};

    render::MeshScene sphere;
    append_sphere(sphere, 48, 24);
    render::MeshBatch drawn = *batch;
    drawn.index_count = static_cast<u32>(sphere.indices.size());
    drawn.first_index = 0;
    drawn.base_vertex = 0;
    drawn.first_instance = 0;
    drawn.instance_count = 1;
    drawn.run_count = 1;
    drawn.mesh_row = render::MeshBatch::kNoMeshRow;
    drawn.row_vertices = 0;
    render::GpuInstance instance = built.instances[batch->first_instance];
    std::fill(std::begin(instance.world), std::end(instance.world), 0.f);
    instance.world[0] = instance.world[5] = instance.world[10] = 1.f;
    sphere.batches = {drawn};
    sphere.instances = {instance};
    sphere.drawn_assets = built.drawn_assets;
    sphere.triangles_drawn = sphere.triangles;
    sphere.placements_drawn = 1;

    render::MaterialScene materials = render::build_material_scene(sphere, assets.material_sources());
    if (!renderer.set_mesh_scene(std::move(sphere)).ok() || !renderer.set_material_scene(std::move(materials)).ok()) return {};
    render::FlyCamera camera;
    camera.yaw = 0.785f;
    camera.pitch = -0.35f;
    // Far enough that the 0.5 m sphere's silhouette just fits, with a thin margin.
    const f32  distance = 0.5f / std::sin(camera.fovy * 0.5f) * 1.06f;
    const Vec3 forward = camera.forward();
    camera.eye = {-forward.x * distance, -forward.y * distance, -forward.z * distance};
    Result<render::CapturedFrame> frame =
        renderer.capture(camera, MaterialThumbnails::kEdge, MaterialThumbnails::kEdge, {.selection_outline = false});
    if (!frame.has_value() || frame.value().rgba.size() != kBytes) return {};
    return std::move(frame.value().rgba);
}

}  // namespace

void append_sphere(render::MeshScene& mesh, u32 segments, u32 rings) {
    const u32 first = static_cast<u32>(mesh.vertices.size());
    const f32 pi = std::numbers::pi_v<f32>;
    for (u32 ring = 0; ring <= rings; ++ring) {
        const f32 theta = pi * static_cast<f32>(ring) / static_cast<f32>(rings);
        for (u32 seg = 0; seg <= segments; ++seg) {
            const f32 phi = 2.f * pi * static_cast<f32>(seg) / static_cast<f32>(segments);
            const f32 n[3] = {std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi)};
            render::MeshVertexPNT v;
            for (int k = 0; k < 3; ++k) {
                v.pos[k] = 0.5f * n[k];
                v.normal[k] = n[k];
            }
            // Twice around, so a texel covers about the same area at the equator as up the side.
            v.uv[0] = 2.f * static_cast<f32>(seg) / static_cast<f32>(segments);
            v.uv[1] = static_cast<f32>(ring) / static_cast<f32>(rings);
            v.tangent[0] = -std::sin(phi);
            v.tangent[2] = std::cos(phi);
            v.tangent[3] = 1.f;
            mesh.vertices.push_back(v);
        }
    }
    const u32 row = segments + 1;
    for (u32 ring = 0; ring < rings; ++ring) {
        for (u32 seg = 0; seg < segments; ++seg) {
            const u32 a = first + ring * row + seg, b = a + row;
            mesh.indices.insert(mesh.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
        }
    }
    const Aabb box{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
    if (mesh.has_bounds) {
        mesh.bounds.lo = {std::min(mesh.bounds.lo.x, box.lo.x), std::min(mesh.bounds.lo.y, box.lo.y), std::min(mesh.bounds.lo.z, box.lo.z)};
        mesh.bounds.hi = {std::max(mesh.bounds.hi.x, box.hi.x), std::max(mesh.bounds.hi.y, box.hi.y), std::max(mesh.bounds.hi.z, box.hi.z)};
    } else {
        mesh.bounds = box;
        mesh.has_bounds = true;
    }
    mesh.triangles += u64{rings} * segments * 2;
}

// One folder per editor build, so a renderer change draws every sphere again.
fs::path MaterialThumbnails::build_folder(const fs::path& cache_root) {
    char name[24];
    std::snprintf(name, sizeof name, "b%016llx",
                  static_cast<unsigned long long>(static_cast<u64>(rad_hash(importers::running_build_identity()))));
    return cache_root / name;
}

void prune_build_folders(const fs::path& cache_root, const fs::path& current, std::size_t kept) {
    std::error_code ec;
    fs::create_directories(current, ec);
    fs::last_write_time(current, fs::file_time_type::clock::now(), ec);
    struct Folder {
        fs::path            path;
        fs::file_time_type  used;
    };
    std::vector<Folder> others;
    for (fs::directory_iterator it(cache_root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!is_build_folder(*it) || it->path() == current) continue;
        std::error_code time_ec;
        const fs::file_time_type used = fs::last_write_time(it->path(), time_ec);
        others.push_back({it->path(), time_ec ? fs::file_time_type::min() : used});
    }
    if (others.size() + 1 <= kept) return;
    std::sort(others.begin(), others.end(), [](const Folder& a, const Folder& b) { return a.used > b.used; });
    for (std::size_t i = kept == 0 ? 0 : kept - 1; i < others.size(); ++i) {
        std::error_code removed;
        fs::remove_all(others[i].path, removed);
    }
}

void MaterialThumbnails::start(fs::path corpus, std::string level, fs::path cache_dir) {
    stop();
    corpus_ = std::move(corpus);
    level_ = std::move(level);
    const fs::path root = std::move(cache_dir);
    cache_dir_ = root.empty() ? fs::path{} : build_folder(root);
    quit_ = false;
    thread_ = std::thread([this, root] {
        if (!root.empty()) prune_build_folders(root, cache_dir_, kBuildsKept);
        run();
    });
}

void MaterialThumbnails::stop() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
        queue_.clear();
        done_.clear();
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void MaterialThumbnails::request(importers::ShadersetRow r) {
    {
        std::lock_guard lock(mutex_);
        queue_.push_back(r);
    }
    wake_.notify_one();
}

std::vector<MaterialThumbnails::Done> MaterialThumbnails::take(std::size_t most) {
    std::lock_guard   lock(mutex_);
    const std::size_t n = std::min(most, done_.size());
    std::vector<Done> out(std::make_move_iterator(done_.begin()), std::make_move_iterator(done_.begin() + static_cast<std::ptrdiff_t>(n)));
    done_.erase(done_.begin(), done_.begin() + static_cast<std::ptrdiff_t>(n));
    return out;
}

void MaterialThumbnails::run() {
    // Made on the first request the disk does not answer: a cached picker never opens a device.
    render::PreviewPtr renderer;
    std::unique_ptr<importers::LoadedLevel>  donor;
    std::unique_ptr<ViewportAssets>          assets;
    std::vector<importers::ShadersetRowUser> users;
    PlacedModels                             placed;
    bool                                     prepared = false;
    for (;;) {
        importers::ShadersetRow r;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return quit_ || !queue_.empty(); });
            if (quit_) return;
            r = queue_.front();
            queue_.pop_front();
        }
        Done           done{r, {}, false, Missing::Unrendered};
        const fs::path file = cache_dir_.empty() ? fs::path{} : cache_file(cache_dir_, corpus_, level_, r);
        if (!file.empty() && read_cached(file, done.rgba)) {
            done.from_cache = true;
        } else {
            if (!prepared) {
                prepared = true;
                Result<render::PreviewPtr> created =
                    render::PreviewRenderer::create({.clear_colour = {0.02f, 0.02f, 0.025f, 1.f}});
                Result<std::unique_ptr<importers::LoadedLevel>> loaded = importers::import_level_document(corpus_, level_);
                Result<std::vector<importers::ShadersetRowUser>> table =
                    loaded.has_value() ? importers::level_shaderset_row_users(loaded.value()->doc)
                                       : Result<std::vector<importers::ShadersetRowUser>>(std::vector<importers::ShadersetRowUser>{});
                if (created.ok() && loaded.has_value() && table.has_value()) {
                    renderer = std::move(created.value());
                    renderer->set_shading_cancel(&quit_);
                    donor = std::move(loaded.value());
                    assets = std::make_unique<ViewportAssets>(corpus_, level_);
                    users = std::move(table.value());
                    for (const model::Actor& a : donor->doc.actors) {
                        if (const std::optional<u64> m = importers::static_model_of(a)) placed.emplace(*m, &a);
                    }
                    // What the game draws: no grid, axes or markers over the material.
                    renderer->set_game_view(true);
                }
            }
            // A model whose row the level's draw skips (another tier, say) gives no batch; the next may.
            if (renderer) {
                const std::vector<Donor> donors = find_donors(placed, users, r);
                done.missing = donors.empty() ? Missing::NoProp : Missing::NotDrawn;
                for (const Donor& d : donors) {
                    done.rgba = render_row(*renderer, *assets, d);
                    if (!done.rgba.empty()) break;
                }
            }
            if (!done.rgba.empty()) done.missing = Missing::None;
            // After stop() the render may have drawn stand-ins: nothing is cached from it.
            if (!done.rgba.empty() && !file.empty() && !quit_) write_cached(file, done.rgba);
        }
        std::lock_guard lock(mutex_);
        if (quit_) return;
        done_.push_back(std::move(done));
    }
}

}  // namespace echo::ui
