#pragma once

// Kept out of mesh_source.hpp: module edges are PRIVATE, so only targets that link quest may see its headers.

#include <cstddef>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/quest/quest_shaderset.hpp>

namespace echo::ui {

// The Quest-only shadersets (QSH C2): CGShaderSetResourceAndroid bodies and their 0x0594EE663256AAD3 GPU streams
// in an Android extract. A root holds each bucket itself or one level down, per package. A set is Quest-only when
// the PC root has no CGShaderSetResourceWin10 file of the same key; with no PC root every set counts as one.
class CorpusQuestShaderSetProvider final : public quest::QuestShaderSetProvider {
public:
    CorpusQuestShaderSetProvider(std::filesystem::path quest_root, std::filesystem::path pc_root);

    bool        fetch(Symbol64 set, std::vector<u8>& data, std::vector<u8>& gpu) override;
    void        list_quest_only(std::vector<Symbol64>& out) override;
    // rad_hash of every (key, body size, stream size), ascending: changes when the install's shadersets do.

    std::size_t sets() { if (!indexed_) build_index(); return bodies_.size(); }
    std::size_t streamless() { if (!indexed_) build_index(); return streamless_; }

private:
    void build_index();

    std::filesystem::path                          quest_root_, pc_root_;
    std::unordered_map<u64, std::filesystem::path> bodies_, streams_;
    std::vector<Symbol64>                          quest_only_;
    std::size_t                                    streamless_{};
    bool                                           indexed_{};
};

}  // namespace echo::ui
