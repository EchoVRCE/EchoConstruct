#pragma once
// Makes a file for game servers in the background, where it can be stopped by itself.
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

#include <ui/server_file.hpp>

namespace echo::ui {

class ServerFileJob {
public:
    void              cancel() noexcept { cancel_ = true; }
    bool              cancelled() const noexcept { return cancel_; }
    const ServerFile* file() const noexcept { return done_.load() ? &file_ : nullptr; }   // null while it is being made
    float             share() const noexcept { return share_; }   // of the scripts it has read, 0 to 1
    const std::string map;

private:
    friend std::shared_ptr<ServerFileJob> start_server_file(ServerFileRequest, std::filesystem::path);
    explicit ServerFileJob(std::string of_map) : map(std::move(of_map)) {}

    std::atomic<bool> cancel_{false};
    std::atomic<bool> done_{false};
    std::atomic<float> share_{0.f};
    ServerFile        file_;   // written before done_
};

// Names ids as the calling thread does. A job that still makes the same file is stopped first.
std::shared_ptr<ServerFileJob> start_server_file(ServerFileRequest, std::filesystem::path folder);

// For an editor that closes: gives the files still being made this long, then stops them. Returns the maps whose file was
// stopped, with commas between.
std::string finish_server_files(std::chrono::milliseconds patience);

}  // namespace echo::ui
