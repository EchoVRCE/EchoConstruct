#pragma once
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <string_view>
#include <vector>
#include <echo_contracts.hpp>

namespace echo::quest {
class QuestSource;
class StageTextureEncoder;
struct StagedFile;
}
namespace echo::render {
struct TextureUpload;
}

namespace echo::ui {

class EditorController;

// A level the Quest data lists, copied out of quest::QuestLevelEntry so this header needs no quest include.
struct QuestLevel {
    std::string quest_name, pc_twin, pc_parent, mode_family;
    std::string unavailable_reason;   // "" = openable
};

// The Quest data the editor opens levels from: one Android package set and its levels, listed against a PC
// extract. File > Open Quest Level and the quest.* agent ops share it through EditorController::quest_library().
class QuestLibrary {
public:
    QuestLibrary();
    ~QuestLibrary();

    // Opens the packages at `packages` (or its android / rad15\android folder) and lists their levels against
    // `pc_corpus`. Refuses QUEST.OPEN.NO_CORPUS without a PC extract; on any refusal the current source stays.
    Status set_source(const std::filesystem::path& packages, const std::filesystem::path& pc_corpus);

    const std::filesystem::path&            packages() const noexcept { return packages_; }
    const std::filesystem::path&            pc_corpus() const noexcept { return pc_corpus_; }
    // Where opens stage their levels; empty = the app cache.
    const std::filesystem::path&            cache_dir() const noexcept { return cache_dir_; }
    void                                    set_cache_dir(std::filesystem::path dir) { cache_dir_ = std::move(dir); }
    const quest::QuestSource*               source() const noexcept { return source_.get(); }
    std::span<const QuestLevel>             levels() const noexcept { return levels_; }
    const QuestLevel*                       find(std::string_view quest_level) const noexcept;

    // The latest open of a listed level, by the menu or quest.level.open. state is "pending" (queued for the next
    // frame), "opened", "refused" (message says why) or "cancelled" (the unsaved-changes prompt was declined).
    struct OpenOutcome {
        std::string level, state, message;
    };

    // quest.level.open queues the open: it replaces the document, so the editor runs it between frames.
    void request_open(std::string quest_level) {
        last_open_    = OpenOutcome{quest_level, "pending", {}};
        open_request_ = std::move(quest_level);
    }
    std::optional<std::string>        take_open_request() { return std::exchange(open_request_, std::nullopt); }
    void                              record_open(std::string_view quest_level, std::string state, std::string message = {}) {
        last_open_ = OpenOutcome{std::string(quest_level), std::move(state), std::move(message)};
    }
    const std::optional<OpenOutcome>& last_open() const noexcept { return last_open_; }

    // The background open (begin_library_quest_open) while it runs: textures converted of the total (0 of 0 while
    // the level is planned) and whether Cancel was pressed.
    struct OpenProgress {
        std::string level;
        u32         textures_done{}, textures_total{};
        bool        cancelling{};
    };
    std::optional<OpenProgress> open_progress() const;
    bool                        opening() const noexcept { return open_job_ != nullptr; }
    bool                        cancel_open() noexcept;   // false when no open runs
    // The open level's texture stand-ins being compressed behind it (QOPEN P2): done of total; nullopt when none.
    struct EncodeProgress {
        u32 textures_done{}, textures_total{};
    };
    std::optional<EncodeProgress> encode_progress() const;
    // The textures the encoder finished since the last call, decoded for PreviewRenderer::replace_textures, swapped
    // into `into` (cleared first). The UI thread calls it each frame; it never waits on an encode.
    void take_texture_swaps(std::vector<render::TextureUpload>& into);

private:
    struct OpenJob;
    friend Status                begin_library_quest_open(EditorController&, std::string_view);
    friend std::optional<Status> poll_library_quest_open(EditorController&);
    friend void                  follow_library_texture_encode(EditorController&);

    std::filesystem::path               packages_, pc_corpus_, cache_dir_;
    std::unique_ptr<quest::QuestSource> source_;
    std::vector<QuestLevel>             levels_;
    std::optional<std::string>          open_request_;
    std::optional<OpenOutcome>          last_open_;
    std::unique_ptr<OpenJob>            open_job_;
    std::filesystem::path               finished_stage_;   // the session's stage, last seen listing no stand-ins
    struct TextureSwaps;
    std::shared_ptr<TextureSwaps>       swaps_;   // shared with the encoders' workers, which fill it
    // After source_: an encoder reads the source until it is joined.
    std::shared_ptr<quest::StageTextureEncoder>              encoder_;
    std::vector<std::shared_ptr<quest::StageTextureEncoder>> retiring_;   // cancelled, joined once done
};

// Opens a listed level of the controller's Quest library (staging it on first use), as File > Open Quest Level
// does. Refuses QUEST.OPEN.NO_SOURCE before a source is set and QUEST.OPEN.UNKNOWN for a name it does not list.
Status open_library_quest_level(EditorController&, std::string_view quest_level);
// The same open with the conversion on a background thread, so the editor keeps drawing frames: a GPU texture
// encoder waits for the frame's driver lock, so staging inside a frame deadlocked. Also refuses QUEST.OPEN.BUSY
// while an open runs. The document is unchanged until poll_library_quest_open opens the finished stage.
Status begin_library_quest_open(EditorController&, std::string_view quest_level);
// Each frame, on the UI thread: once the background stage is done, opens it (or records why not, or the cancel)
// and returns that status; nullopt while it runs or when none was started.
std::optional<Status> poll_library_quest_open(EditorController&);
// Each frame, on the UI thread: keeps one encoder on the stage the session reads (it moves to the project's level
// data on save) while that stage lists stand-ins, and drops encoders that are done. Never waits on one.
void follow_library_texture_encode(EditorController&);
// A finished texture's staged files as the viewport loads them (load_textures over just these bytes); nullopt when
// they do not load. Any thread.
std::optional<render::TextureUpload> viewport_texture_upload(u64 texture, std::span<const quest::StagedFile> files);

}  // namespace echo::ui
