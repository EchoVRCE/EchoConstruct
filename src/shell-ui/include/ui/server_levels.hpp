#pragma once
// The server files of the game's own levels for a host, one after the other: <server folder>\maps\<level>.server.json, and
// stock-maps.txt beside `maps` with the SHA-256 of each. An Echo-RS server uses a file for a level of the game only with that
// number, and the list is kept out of `maps` so that files copied in there can't bring their own.
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <ui/server_file_job.hpp>

namespace echo::ui {

inline constexpr std::string_view kStockMapsList = "stock-maps.txt";   // one line, as ERS_STOCK_MAP takes it

class ServerLevels {
public:
    ServerLevels(const std::filesystem::path& corpus, const std::filesystem::path& game, const std::string& made_with,
                 std::filesystem::path server_folder, const NameTable&);

    bool step();   // to be called until it is true: nothing is left to do
    void cancel();

    bool                            over() const noexcept { return over_; }
    bool                            cancelled() const noexcept { return cancelled_; }
    const std::string&              now() const noexcept { return now_; }   // the level being made
    std::size_t                     made() const noexcept { return made_; }
    std::size_t                     total() const noexcept { return total_; }
    const std::vector<std::string>& problems() const noexcept { return problems_; }   // sentences; empty: all is well
    const std::filesystem::path&    folder() const noexcept { return folder_; }

private:
    void take(const ServerFile&);
    void write_list();

    std::filesystem::path          folder_;
    std::vector<ServerFileRequest> left_;   // the next one last
    std::shared_ptr<ServerFileJob> job_;
    std::string                    now_, list_;
    std::vector<std::string>       problems_;
    std::size_t                    made_{}, total_{};
    bool                           cancelled_{}, over_{};
};

}  // namespace echo::ui
