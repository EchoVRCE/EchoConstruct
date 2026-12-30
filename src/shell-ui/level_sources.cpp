#include <ui/level_sources.hpp>

#include <fstream>
#include <string>

#include <echo/bakes/bake_inputs.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::ui {

CorpusLevelSources::CorpusLevelSources(std::filesystem::path corpus, model::CarriedSet carried)
    : corpus_(std::move(corpus)), carried_(std::move(carried)) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(corpus_, ec)) {
        if (entry.is_directory(ec)) directories_.emplace(data_name_key(echo::path_utf8(entry.path().filename())), entry.path());
    }
}

static bool read_file(const std::filesystem::path& path, std::vector<u8>& out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    out.resize(static_cast<std::size_t>(in.tellg()));
    in.seekg(0);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())));
}

bool CorpusLevelSources::read(u64 directory, u64 name, std::vector<u8>& out) {
    auto indexed = files_.find(directory);
    if (indexed == files_.end()) {
        const auto dir = directories_.find(directory);
        indexed = files_.emplace(directory, dir == directories_.end() ? Index{} : data_folder_index(dir->second)).first;
    }
    const auto file = indexed->second.find(name);
    return file != indexed->second.end() && read_file(file->second, out);
}

bool CorpusLevelSources::fetch(ResourceTypeHash type, Symbol64 name, std::vector<u8>& out) {
    if (name == bakes::kLevelOwnName) {
        // A staged file's locator is absolute (level_locator), so this join reads the stage for a Quest level.
        for (const model::CarriedFile& file : carried_.files) {
            if (file.type == type && file.name == 0) return read_file(corpus_ / file.locator, out);
        }
        return false;
    }
    return read(static_cast<u64>(type), static_cast<u64>(name), out);
}

bool CorpusLevelSources::fetch_payload(u64 bucket, Symbol64 name, std::vector<u8>& out) {
    return read(bucket, static_cast<u64>(name), out);
}

bool CorpusLevelSources::fetch_stock(std::string_view, ResourceTypeHash type, Symbol64 name, std::vector<u8>& out) {
    return read(static_cast<u64>(type), static_cast<u64>(name), out);
}

}  // namespace echo::ui
