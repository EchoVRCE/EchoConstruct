#pragma once
#include <echo/renderer/material_scene.hpp>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace echo::render {

// Reads streamed mip levels on its own thread with its own packfile reader. The render thread
// submits and takes finished results without waiting on any read.
class TextureStreamer {
public:
    struct Request {
        u32                        texture{};
        u32                        mips{};     // the resident count once these levels land
        std::vector<StreamedLevel> levels;     // the missing levels, largest first
    };
    struct Result {
        u32                          texture{};
        u32                          mips{};
        bool                         ok{};
        std::vector<std::vector<u8>> levels;   // parallel to Request::levels
    };

    explicit TextureStreamer(std::unique_ptr<TextureProvider> reader);
    ~TextureStreamer();
    TextureStreamer(const TextureStreamer&) = delete;
    TextureStreamer& operator=(const TextureStreamer&) = delete;

    void                submit(Request request);
    std::optional<Result> take_finished();   // the oldest read that is done
    // Blocks until nothing is queued or being read. Only for renders that must show the settled
    // state (read-backs and captures), never the interactive viewport.
    bool                wait_idle(std::chrono::milliseconds timeout);
    u64                 bytes_read() const;

private:
    void run();

    std::unique_ptr<TextureProvider> reader_;
    mutable std::mutex               mutex_;
    std::condition_variable          work_;
    std::condition_variable          idle_;
    std::deque<Request>              queue_;
    std::deque<Result>               finished_;
    bool                             reading_{};
    bool                             stop_{};
    u64                              bytes_read_{};
    std::thread                      thread_;
};

}  // namespace echo::render
