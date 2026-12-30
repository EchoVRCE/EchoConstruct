#include <echo/persistence/level_data.hpp>

#include <cstdint>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

namespace echo::persist {
namespace fs = std::filesystem;

namespace {

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

// The path below `root`, or empty when `path` is not inside it.
fs::path inside(const fs::path& path, const fs::path& root) {
    const fs::path rel = path.lexically_normal().lexically_relative(root.lexically_normal());
    if (rel.empty() || rel.is_absolute() || *rel.begin() == "..") return {};
    return rel;
}

bool is_link(const fs::path& path) {
    std::error_code     ec;
    const fs::file_type type = fs::symlink_status(path, ec).type();
    return type == fs::file_type::symlink || type == fs::file_type::junction;
}

bool same_bytes(const fs::path& a, const fs::path& b) {
    Result<std::vector<u8>> left = fs_bytes::read_all_bytes(a);
    Result<std::vector<u8>> right = fs_bytes::read_all_bytes(b);
    return left.has_value() && right.has_value() && left.value() == right.value();
}

}  // namespace

fs::path level_data_dir(const fs::path& project) {
    fs::path dir = project;
    dir += ".level_data";
    return dir;
}

Result<LevelDataCopy> copy_level_data(const fs::path& stage, const fs::path& project) {
    using Out = Result<LevelDataCopy>;
    const fs::path dest = level_data_dir(project);
    std::error_code ec;
    if (!fs::is_directory(stage, ec)) {
        return Out({blocking("PROJ.LEVEL_DATA.NO_STAGE",
                             "The level's converted Quest files are no longer at " + path_utf8(stage)
                                 + ", so the project cannot keep a copy and would not reopen. Open the Quest level again "
                                   "from File > Open, then save.",
                             path_utf8(stage))});
    }
    LevelDataCopy out;
    if (fs::equivalent(stage, dest, ec)) return out;
    if (is_link(dest)) {
        return Out({blocking("PROJ.LEVEL_DATA.LINK",
                             path_utf8(dest) + " is a link to another folder, and files there are not the map's to replace. Remove the link, then save again.",
                             path_utf8(dest))});
    }
    ec.clear();

    std::unordered_set<std::string> wanted;
    for (auto it = fs::recursive_directory_iterator(stage, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path rel = it->path().lexically_relative(stage);
        const fs::path target = dest / rel;
        wanted.insert(generic_path_utf8(rel));
        std::error_code source_ec, target_ec;
        const std::uintmax_t size = it->file_size(source_ec);
        if (!source_ec && fs::file_size(target, target_ec) == size && !target_ec && same_bytes(it->path(), target)) {
            ++out.kept;
            continue;
        }
        fs::create_directories(target.parent_path(), ec);
        if (!fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing, ec)) {
            return Out({blocking("PROJ.LEVEL_DATA.WRITE",
                                 "A converted Quest file could not be copied into the project (" + ec.message() + "): "
                                     + path_utf8(target),
                                 path_utf8(target))});
        }
        ++out.copied;
    }
    if (ec) {
        return Out({blocking("PROJ.LEVEL_DATA.READ", "The stage folder could not be listed (" + ec.message() + "): " + path_utf8(stage),
                             path_utf8(stage))});
    }
    std::vector<fs::path> stale;
    for (auto it = fs::recursive_directory_iterator(dest, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (is_link(it->path())) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && !wanted.contains(generic_path_utf8(it->path().lexically_relative(dest)))) stale.push_back(it->path());
    }
    for (const fs::path& p : stale) out.removed += fs::remove(p, ec);
    return out;
}

model::CarriedSet portable_locators(const model::CarriedSet& carried, const fs::path& stage) {
    model::CarriedSet out = carried;
    if (stage.empty()) return out;
    for (model::CarriedFile& f : out.files) {
        const fs::path locator = path_from_utf8(f.locator);
        if (!locator.is_absolute()) continue;
        if (const fs::path rel = inside(locator, stage); !rel.empty()) f.locator = std::string(kLevelDataLocator) + generic_path_utf8(rel);
    }
    return out;
}

Result<bool> resolve_level_data(model::CarriedSet& carried, const fs::path& project) {
    const fs::path dir = level_data_dir(project);
    bool           named = false;
    std::size_t    missing = 0;
    std::string    first;
    for (model::CarriedFile& f : carried.files) {
        if (!f.locator.starts_with(kLevelDataLocator)) continue;
        named = true;
        const fs::path path = dir / path_from_utf8(std::string_view(f.locator).substr(kLevelDataLocator.size()));
        std::error_code ec;
        if (fs::file_size(path, ec) != f.size || ec) {
            if (missing++ == 0) first = path_utf8(fs::path(path).make_preferred());
            continue;
        }
        f.locator = generic_path_utf8(path);
    }
    if (missing != 0) {
        return Result<bool>({blocking("PROJ.LEVEL_DATA.MISSING",
                                      std::to_string(missing) + " of the level's converted Quest files are missing from the project's "
                                          "level data, so it is not opened (the level would open without them). First missing: "
                                          + first + ". Restore that folder, or open the Quest level again from File > Open.",
                                      path_utf8(dir))});
    }
    return named;
}

}  // namespace echo::persist
