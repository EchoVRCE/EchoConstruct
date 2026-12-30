#pragma once

// bakes::LevelSources over the extracted corpus (BAKE design 4.6, packet BK9a). The corpus is one
// directory per resource type or GPU bucket, each file named 0x<hash>.bin or by a name whose
// rad_hash is the hash. It is shared by every level, so a stock read is the same read. The level's
// own per-level files (bakes::kLevelOwnName) are the carried files the session opened with.

#include <filesystem>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/bakes/bake.hpp>
#include <echo/document-model/carried.hpp>

namespace echo::ui {

class CorpusLevelSources final : public bakes::LevelSources {
public:
    CorpusLevelSources(std::filesystem::path corpus, model::CarriedSet carried);

    bool fetch(ResourceTypeHash type, Symbol64 name, std::vector<u8>& out) override;
    bool fetch_payload(u64 bucket, Symbol64 name, std::vector<u8>& out) override;
    bool fetch_stock(std::string_view level, ResourceTypeHash type, Symbol64 name, std::vector<u8>& out) override;

private:
    using Index = std::unordered_map<u64, std::filesystem::path>;
    bool read(u64 directory, u64 name, std::vector<u8>& out);

    std::filesystem::path corpus_;
    model::CarriedSet carried_;
    std::unordered_map<u64, std::filesystem::path> directories_;   // type or bucket hash -> directory
    std::unordered_map<u64, Index> files_;                         // indexed on first use
};

}  // namespace echo::ui
