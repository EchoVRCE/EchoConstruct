#include <echo/importers/shape_key_clash.hpp>

#include <echo/importers/stock_level.hpp>

#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/foundation/primitives.hpp>

#include <set>

namespace echo::importers {
namespace {

std::string first_reason(std::span<const Diagnostic> diagnostics) {
    if (diagnostics.empty()) return "unknown error";
    return diagnostics.front().code + " " + diagnostics.front().message;
}

}  // namespace

std::vector<std::string> co_loaded_levels(std::string_view level, std::string_view parent, const ParentOf& parent_of,
                                          const LoaderOf& loader_of, const SublevelsOf& sublevels_of) {
    std::vector<std::string> loaders{std::string(level)};
    std::set<std::string, std::less<>> seen{std::string(level)};
    const auto walk_up = [&](std::optional<std::string> at) {
        while (at && !at->empty() && seen.insert(*at).second) {
            loaders.push_back(*at);
            at = parent_of(*at);
        }
    };
    walk_up(loader_of(level));
    walk_up(parent.empty() ? std::nullopt : std::optional<std::string>(parent));

    std::vector<std::string> out(loaders.begin() + 1, loaders.end());
    for (const std::string& loader : loaders) {
        for (std::string& sublevel : sublevels_of(loader)) {
            if (seen.insert(sublevel).second) out.push_back(std::move(sublevel));
        }
    }
    return out;
}

CoLoadedShapeKeys co_loaded_shape_keys(const std::filesystem::path& corpus, std::span<const std::string> levels) {
    CoLoadedShapeKeys out;
    const std::string_view scene_type = codecs::scene_emitter().type_name;
    std::error_code ec;
    const bool have_scenes = !corpus.empty() && std::filesystem::is_directory(corpus / std::string(scene_type), ec);
    for (const std::string& level : levels) {
        if (!have_scenes) {
            out.unread.push_back(level + ": no " + std::string(scene_type) + " folder in the game files");
            continue;
        }
        const std::filesystem::path file = corpus_file(corpus, scene_type, level);
        if (!std::filesystem::exists(file, ec)) continue;
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
        if (!bytes.ok()) {
            out.unread.push_back(level + ": " + first_reason(bytes.diagnostics()));
            continue;
        }
        Result<codecs::SceneResource> scene = codecs::decode_scene_resource(bytes.value());
        if (!scene.ok()) {
            out.unread.push_back(level + ": " + first_reason(scene.diagnostics()));
            continue;
        }
        Result<std::vector<codecs::ShapeRef>> refs = codecs::shape_refs_from_scene_shape_lists(scene.value().shape_lists);
        if (!refs.ok()) {
            out.unread.push_back(level + ": " + first_reason(refs.diagnostics()));
            continue;
        }
        for (const codecs::ShapeRef& ref : refs.value()) {
            if (ref.shapelists_array < codecs::kShapeArrayCount) out.level_of[ref.shapelists_array].try_emplace(ref.key, level);
        }
    }
    return out;
}

std::vector<model::ShapeKeyClash> shape_key_clashes(const codecs::ShapeSet& set, const CoLoadedShapeKeys& keys) {
    std::vector<model::ShapeKeyClash> out;
    for (const codecs::ShapeRef& shape : set.shapes) {
        if (shape.shapelists_array >= codecs::kShapeArrayCount) continue;
        const auto& level_of = keys.level_of[shape.shapelists_array];
        const auto it = level_of.find(shape.key);
        if (it != level_of.end()) out.push_back({shape.shapelists_array, shape.key, it->second});
    }
    return out;
}

}  // namespace echo::importers
