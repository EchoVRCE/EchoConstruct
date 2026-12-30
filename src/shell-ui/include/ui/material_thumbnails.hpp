#pragma once
// Pictures of the level's stock materials for the material picker: each (shaderset, element) row is
// drawn on a sphere by the viewport's own renderer, bound exactly as a stock prop that uses the row
// binds it (its model's run, its material), on a device and thread of its own. Finished pictures are
// kept on disk, so a level's picker is rendered once per corpus.
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <echo/importers/palette_index.hpp>
#include <echo/renderer/mesh_scene.hpp>

namespace echo::ui {

class MaterialThumbnails {
public:
    static constexpr u32 kEdge = 128;   // RGBA8, top row first
    // Build folders left under a cache root: this build's and the most recently used others, so two
    // builds opened in turn do not evict each other.
    static constexpr std::size_t kBuildsKept = 4;
    // Where this build keeps its pictures under `cache_root` (the `cache_dir` given to start).
    static std::filesystem::path build_folder(const std::filesystem::path& cache_root);

    // Why a row has no picture.
    enum class Missing : u8 {
        None,
        NoProp,       // no placed stock prop's model has the row in its run
        NotDrawn,     // props have it, but none draws it at the viewport's level of detail
        Unrendered,   // the level or a device could not be opened
    };
    struct Done {
        importers::ShadersetRow row;
        std::vector<u8>         rgba;   // kEdge x kEdge, or empty
        bool                    from_cache{};
        Missing                 missing{};
    };

    MaterialThumbnails() = default;
    MaterialThumbnails(const MaterialThumbnails&) = delete;
    MaterialThumbnails& operator=(const MaterialThumbnails&) = delete;
    ~MaterialThumbnails() { stop(); }

    // Renders rows of `level`'s stock props; `cache_dir` empty keeps nothing on disk.
    void start(std::filesystem::path corpus, std::string level, std::filesystem::path cache_dir);
    void stop();
    bool running() const noexcept { return thread_.joinable(); }

    void              request(importers::ShadersetRow);
    std::vector<Done> take(std::size_t most);

private:
    void run();

    std::filesystem::path   corpus_;
    std::string             level_;
    std::filesystem::path   cache_dir_;
    std::thread             thread_;
    std::mutex              mutex_;
    std::condition_variable wake_;
    std::deque<importers::ShadersetRow> queue_;
    std::deque<Done>        done_;
    std::atomic<bool>       quit_{};   // also the worker renderer's shading cancel
};

// Marks `current` as just used and removes all but the `kept` most recently used build folders
// under `cache_root`, never `current`. Anything not named like a build folder is left alone.
void prune_build_folders(const std::filesystem::path& cache_root, const std::filesystem::path& current, std::size_t kept);
// A UV sphere of radius 0.5 about the origin, with tangents, for a material to be drawn on.
void append_sphere(render::MeshScene&, u32 segments, u32 rings);

}  // namespace echo::ui
