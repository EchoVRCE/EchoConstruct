#include <ui/server_levels.hpp>

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <ui/names.hpp>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

// MAPS in Echo-RS's src/engine/filter.rs. The lobby takes longest, so it is last.
constexpr std::array<std::string_view, 6> kHosted = {"mpl_arena_a",         "mpl_combat_dyson", "mpl_combat_combustion",
                                                     "mpl_combat_fission", "mpl_combat_gauss", "mpl_lobby_b2"};

std::string sum_of(const fs::path& file) {
    std::ifstream                in(file, std::ios::binary);
    const std::vector<u8>        bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const Result<model::Sha256> sum = persist::sha256(bytes);
    return !bytes.empty() && !in.bad() && sum.has_value() ? persist::sha256_hex(sum.value()) : std::string();
}

}  // namespace

ServerLevels::ServerLevels(const fs::path& corpus, const fs::path& game, const std::string& made_with, fs::path server_folder, const NameTable& names)
    : folder_(std::move(server_folder)), now_(kHosted.front()), total_(kHosted.size()) {
    std::error_code ec;
    fs::create_directories(folder_ / "maps", ec);
    // Without the list a server plays every level by its own rules, so a stopped run leaves no mixture behind.
    if (!ec) fs::remove(folder_ / kStockMapsList, ec);
    if (ec) {
        problems_.push_back("Windows didn't let the editor write into " + path_utf8(folder_) + ". Pick another folder.");
        over_ = true;
        return;
    }
    for (auto level = kHosted.rbegin(); level != kHosted.rend(); ++level) {
        std::optional<ServerFileRequest> request = stock_server_request(corpus, std::string(*level), names, true);
        if (!request) {
            problems_.push_back(std::string(*level) + ": the editor doesn't know this level.");
            continue;
        }
        request->made_with = made_with;
        request->game = game;
        left_.push_back(std::move(*request));
    }
}

bool ServerLevels::step() {
    if (over_) return true;
    if (job_) {
        const ServerFile* const file = job_->file();
        if (file == nullptr) return false;
        cancelled_ = cancelled_ || job_->cancelled();   // an editor that closes stops the job by itself
        if (!cancelled_) take(*file);
        job_.reset();
    }
    if (cancelled_ || left_.empty()) {
        over_ = true;
        if (!cancelled_ && !list_.empty()) write_list();
        return true;
    }
    now_ = left_.back().levels.front().name;
    job_ = start_server_file(std::move(left_.back()), folder_ / "maps");
    left_.pop_back();
    return false;
}

void ServerLevels::cancel() {
    cancelled_ = true;
    if (job_) job_->cancel();
}

void ServerLevels::take(const ServerFile& file) {
    if (file.path.empty()) {
        problems_.push_back(now_ + ": " + file.why);
        return;
    }
    const std::string sum = sum_of(file.path);
    if (sum.empty()) {
        problems_.push_back(now_ + ": the file was written but can't be read again.");
        return;
    }
    if (std::ranges::find(file.notes, kNoStartValues, &ServerFileNote::text) != file.notes.end()) problems_.push_back(now_ + ": " + std::string(kNoStartValues));
    list_ += (list_.empty() ? "" : ",") + now_ + "=" + sum;
    ++made_;
}

void ServerLevels::write_list() {
    std::ofstream out(folder_ / kStockMapsList, std::ios::binary);
    out << list_ << "\r\n";
    out.close();
    if (!out) problems_.push_back("Windows didn't let the editor write " + path_utf8(folder_ / kStockMapsList) + ". Without it the server doesn't use the files.");
}

}  // namespace echo::ui
