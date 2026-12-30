#include "internal/texture_streamer.hpp"

namespace echo::render {

TextureStreamer::TextureStreamer(std::unique_ptr<TextureProvider> reader)
    : reader_(std::move(reader)), thread_([this] { run(); }) {}

TextureStreamer::~TextureStreamer() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    work_.notify_all();
    thread_.join();
}

void TextureStreamer::submit(Request request) {
    {
        std::lock_guard lock(mutex_);
        queue_.push_back(std::move(request));
    }
    work_.notify_one();
}

std::optional<TextureStreamer::Result> TextureStreamer::take_finished() {
    std::lock_guard lock(mutex_);
    if (finished_.empty()) return std::nullopt;
    std::optional<Result> oldest(std::move(finished_.front()));
    finished_.pop_front();
    return oldest;
}

bool TextureStreamer::wait_idle(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return idle_.wait_for(lock, timeout, [this] { return queue_.empty() && !reading_; });
}

u64 TextureStreamer::bytes_read() const {
    std::lock_guard lock(mutex_);
    return bytes_read_;
}

void TextureStreamer::run() {
    for (;;) {
        Request request;
        {
            std::unique_lock lock(mutex_);
            work_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            request = std::move(queue_.front());
            queue_.pop_front();
            reading_ = true;
        }
        Result result{request.texture, request.mips, true, {}};
        result.levels.resize(request.levels.size());
        u64 read = 0;
        for (std::size_t i = 0; i < request.levels.size() && result.ok; ++i) {
            const StreamedLevel& level = request.levels[i];
            result.ok = reader_ != nullptr && reader_->fetch_packfile(static_cast<Symbol64>(level.packfile), result.levels[i])
                        && result.levels[i].size() == level.bytes;
            read += result.levels[i].size();
        }
        if (!result.ok) result.levels.clear();
        {
            std::lock_guard lock(mutex_);
            bytes_read_ += read;
            finished_.push_back(std::move(result));
            reading_ = false;
        }
        idle_.notify_all();
    }
}

}  // namespace echo::render
