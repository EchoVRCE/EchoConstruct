#pragma once
// Read-only stock rows of one platform, from an extract or a QuestSource (QUEST_EXPORT_DESIGN §12.2). P2 implements.
#include <filesystem>
#include <memory>
#include <vector>

#include <echo/platform/platform.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo_contracts.hpp>

namespace echo::quest {

class RowSource {                                   // read-only stock rows of one platform
public:
    virtual ~RowSource() = default;
    virtual platform::Platform platform() const noexcept = 0;
    virtual bool has(u64 type, u64 name) const noexcept = 0;               // platform's own type hash
    virtual Result<std::vector<u8>> read(u64 type, u64 name) const = 0;
    virtual std::vector<u64> names_of(u64 type) const = 0;                 // sorted
};
Result<std::unique_ptr<RowSource>> extract_row_source(const std::filesystem::path& extract, platform::Platform);
std::unique_ptr<RowSource>         quest_row_source(std::shared_ptr<const QuestSource>);   // Platform::Android

}  // namespace echo::quest
