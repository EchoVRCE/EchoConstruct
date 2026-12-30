#pragma once
// QSH C4: the on-disk program cache, <root>\<k0k1>\<key>.qsh. Root: %LOCALAPPDATA%\EchoConstruct\cache\quest_shaders.

#include <echo/quest/quest_program.hpp>

#include <array>
#include <atomic>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace echo::quest {

using ProgramKey = std::array<u8, 32>;

std::array<u8, 32> sha256_parts(std::span<const std::span<const u8>> parts);

class QuestShaderCache {
public:
    explicit QuestShaderCache(std::filesystem::path root);   // empty root: nothing is read or written
    static std::filesystem::path default_root();             // empty when LOCALAPPDATA is not set

    static ProgramKey key_of(std::span<const u32> fs_module, std::string_view compiler_identity);
    // Truncated, bad CRC, wrong version or wrong key -> nullopt, the file deleted, QSH.CACHE.CORRUPT into `notes`.
    std::optional<QuestProgram> load(const ProgramKey& key, std::vector<Diagnostic>* notes = nullptr);
    bool store(const QuestProgram&);                          // <key>.tmp-<pid>, then MoveFileExW(REPLACE_EXISTING)
    bool warm_marker(std::string_view content_key, std::string_view compiler_identity) const;
    void set_warm_marker(std::string_view content_key, std::string_view compiler_identity);

    std::filesystem::path path_of(const ProgramKey& key) const;
    u32 loads() const noexcept { return loads_; }
    u32 stores() const noexcept { return stores_; }

private:
    std::filesystem::path root_;
    std::atomic<u32> loads_{0}, stores_{0};
};

std::vector<u8> serialize_program(const QuestProgram&);
std::optional<QuestProgram> parse_program(std::span<const u8> file);

}  // namespace echo::quest
