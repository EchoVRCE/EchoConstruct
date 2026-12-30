#include <ui/quest_library.hpp>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <echo/renderer/material_scene.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/texture_quest_import.hpp>
#include <ui/controller.hpp>
#include <ui/quest_retarget.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace {

Status refusal(std::string code, std::string message, std::string subject) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}});
    return status;
}

Status refusal(std::span<const Diagnostic> why) {
    Status status;
    for (const Diagnostic& d : why) status.add(d);
    return status;
}

}  // namespace

struct QuestLibrary::OpenJob {
    std::string                             level;
    std::filesystem::path                   pc_corpus;
    std::filesystem::path                   cache_dir;
    quest::StageProgress                    progress;
    std::atomic<bool>                       finished{false};
    std::optional<Result<StagedQuestLevel>> staged;
    std::optional<std::string>              queued_next;   // chosen while this one ran: it starts when this one stops
    std::jthread                            thread;   // last: joined before the members it writes are destroyed
    ~OpenJob() { progress.cancel = true; }
};

Status QuestLibrary::set_source(const std::filesystem::path& packages, const std::filesystem::path& pc_corpus) {
    if (open_job_)
        return refusal("QUEST.OPEN.BUSY", "A Quest level is still being opened from the current data; wait for it or press Cancel.", path_utf8(packages));
    if ((encoder_ && !encoder_->done()) || std::ranges::any_of(retiring_, [](const auto& e) { return !e->done(); }))
        return refusal("QUEST.OPEN.BUSY", "The open Quest level's textures are still being compressed from the current data; try again when they are done.",
                       path_utf8(packages));
    retiring_.clear();
    if (pc_corpus.empty())
        return refusal("QUEST.OPEN.NO_CORPUS", "Quest levels open over the PC game files, and none are set up yet.", path_utf8(packages));
    std::filesystem::path android = packages;
    std::error_code       ec;
    for (const std::filesystem::path& candidate : {packages, packages / "android", packages / "rad15" / "android"}) {
        if (std::filesystem::is_directory(candidate / "manifests", ec)) android = candidate;
    }
    Result<quest::QuestSource> source = quest::QuestSource::open(android);
    if (!source.has_value()) return refusal(source.diagnostics());
    const Result<dist::StockIndex> pc = dist::StockIndex::load(pc_corpus.parent_path(), platform::Platform::Win10);
    if (!pc.has_value()) return refusal(pc.diagnostics());
    Result<std::vector<quest::QuestLevelEntry>> levels =
        quest::enumerate_quest_levels(source.value(), pc.value(), quest::roster_level_names(), quest_mode_family);
    if (!levels.has_value()) return refusal(levels.diagnostics());
    packages_ = packages;
    pc_corpus_ = pc_corpus;
    source_ = std::make_unique<quest::QuestSource>(std::move(source.value()));
    levels_.clear();
    levels_.reserve(levels.value().size());
    for (quest::QuestLevelEntry& level : levels.value())
        levels_.push_back({std::move(level.quest_name), std::move(level.pc_twin), std::move(level.pc_parent), std::move(level.mode_family),
                           std::move(level.unavailable_reason)});
    return {};
}

QuestLibrary::QuestLibrary()  = default;
// The session and bake snapshots share the encoders, so one can outlive this library; its thread reads source_.
QuestLibrary::~QuestLibrary() {
    if (encoder_) encoder_->cancel();
    for (const auto& encoder : retiring_) encoder->cancel();
    if (encoder_) (void)encoder_->wait();
    for (const auto& encoder : retiring_) (void)encoder->wait();
}

const QuestLevel* QuestLibrary::find(std::string_view quest_level) const noexcept {
    const auto at = std::ranges::find(levels_, quest_level, &QuestLevel::quest_name);
    return at == levels_.end() ? nullptr : &*at;
}

namespace {

Status check_openable(const QuestLibrary& library, std::string_view quest_level, bool queue_when_busy = false) {
    if (library.opening() && !queue_when_busy)
        return refusal("QUEST.OPEN.BUSY", "Another Quest level is still being opened; wait for it or press Cancel.", std::string(quest_level));
    if (!library.source())
        return refusal("QUEST.OPEN.NO_SOURCE", "Choose the Quest files in Settings > Game first.", std::string(quest_level));
    if (!library.find(quest_level))
        return refusal("QUEST.OPEN.UNKNOWN", std::string(quest_level) + " is not a level of the Quest data at " + path_utf8(library.packages()) + ".",
                       std::string(quest_level));
    return {};
}

void record_outcome(QuestLibrary& library, std::string_view quest_level, const Status& status) {
    if (status.ok()) {
        library.record_open(quest_level, "opened");
        return;
    }
    const auto&       all     = status.diagnostics();
    const auto        blocker = std::ranges::find(all, Severity::Blocking, &Diagnostic::severity);
    const Diagnostic& why     = blocker != all.end() ? *blocker : all.front();
    library.record_open(quest_level, "refused", why.code + ": " + why.message);
}

}  // namespace

std::optional<QuestLibrary::OpenProgress> QuestLibrary::open_progress() const {
    if (!open_job_) return std::nullopt;
    const quest::StageProgress& p = open_job_->progress;
    return OpenProgress{open_job_->level, p.textures_done.load(), p.textures_total.load(), p.cancel.load()};
}

bool QuestLibrary::cancel_open() noexcept {
    if (!open_job_) return false;
    open_job_->progress.cancel = true;
    open_job_->queued_next.reset();
    return true;
}

Status open_library_quest_level(EditorController& controller, std::string_view quest_level) {
    QuestLibrary& library = controller.quest_library();
    Status        status  = check_openable(library, quest_level);
    if (status.ok()) status = controller.open_quest_level(*library.source(), quest_level, library.pc_corpus(), library.cache_dir());
    record_outcome(library, quest_level, status);
    return status;
}

Status begin_library_quest_open(EditorController& controller, std::string_view quest_level) {
    QuestLibrary& library = controller.quest_library();
    Status        status  = check_openable(library, quest_level, true);
    if (!status.ok()) {
        record_outcome(library, quest_level, status);
        return status;
    }
    if (library.open_job_) {
        // The latest choice wins: the running open stops at its next texture and this one starts after it.
        QuestLibrary::OpenJob& running = *library.open_job_;
        if (running.level == quest_level && !running.progress.cancel) {
            status.add(Diagnostic{Severity::Info, "QUEST.OPEN.ALREADY", running.level + " is already being opened.", running.level, {}});
            return status;
        }
        running.queued_next     = std::string(quest_level);
        running.progress.cancel = true;
        library.record_open(quest_level, "pending", "opens when the open of " + running.level + " has stopped");
        status.add(Diagnostic{Severity::Info, "QUEST.OPEN.QUEUED",
                              std::string(quest_level) + " opens next; the open of " + running.level + " stops first.", std::string(quest_level), {}});
        return status;
    }
    auto job       = std::make_unique<QuestLibrary::OpenJob>();
    job->level     = std::string(quest_level);
    job->pc_corpus = library.pc_corpus();
    job->cache_dir = library.cache_dir();
    library.record_open(quest_level, "pending", "converting in the background");
    job->thread = std::jthread([job = job.get(), source = library.source(), game_levels = controller.quest_game_levels(),
                              retarget = controller.session().quest_retarget()] {
        try {
            job->staged.emplace(stage_quest_level_for_open(*source, job->level, job->pc_corpus, job->cache_dir, game_levels, retarget, &job->progress, true));
        } catch (const std::exception& e) {
            job->staged.emplace(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "QUEST.OPEN.FAILED", e.what(), job->level, {}}});
        }
        job->finished.store(true, std::memory_order_release);
    });
    library.open_job_ = std::move(job);
    return status;
}

std::optional<Status> poll_library_quest_open(EditorController& controller) {
    QuestLibrary& library = controller.quest_library();
    if (!library.open_job_ || !library.open_job_->finished.load(std::memory_order_acquire)) return std::nullopt;
    const std::unique_ptr<QuestLibrary::OpenJob> job = std::move(library.open_job_);
    job->thread.join();
    if (job->queued_next) {
        library.record_open(job->level, "cancelled", *job->queued_next + " was chosen while it converted");
        Status next = begin_library_quest_open(controller, *job->queued_next);
        if (next.ok()) return std::nullopt;   // the queued open runs now; its outcome is reported when it finishes
        return next;
    }
    const Result<StagedQuestLevel>& staged    = *job->staged;
    const bool                      cancelled = !staged.has_value() && std::ranges::any_of(staged.diagnostics(), [](const Diagnostic& d) {
        return d.code == quest::kStageCancelledCode;
    });
    if (cancelled) {
        library.record_open(job->level, "cancelled", "Cancel was pressed while its textures converted; the open level is unchanged");
        Status status;
        status.add(Diagnostic{Severity::Warning, std::string(quest::kStageCancelledCode),
                              "The open of " + job->level + " was cancelled; the open level is unchanged.", job->level, {}});
        return status;
    }
    Status status = controller.open_staged_quest_level(job->pc_corpus, staged);
    library.finished_stage_.clear();   // a new stage may sit where a finished one was
    record_outcome(library, job->level, status);
    return status;
}

struct QuestLibrary::TextureSwaps {
    std::mutex                         mutex;
    std::vector<render::TextureUpload> ready;
    std::atomic<bool>                  any{false};
};

namespace {

// Serves one texture from the bytes the encoder just wrote; every level is resident, so no packfile is read.
class FinishedTextureFiles final : public render::TextureProvider {
public:
    FinishedTextureFiles(u64 texture, std::span<const quest::StagedFile> files) : texture_(texture), files_(files) {}
    bool fetch(Symbol64 asset, render::TextureBlobs& out) override {
        if (static_cast<u64>(asset) != texture_) return false;
        const quest::StagedFile* resource = file(quest::kPcTextureType);
        const quest::StagedFile* gpu      = file(quest::kPcTextureGpuType);
        if (!resource || !gpu) return false;
        out.resource = resource->bytes;
        out.sidecar  = gpu->bytes;
        return true;
    }
    bool fetch_packfile(Symbol64, std::vector<u8>&) override { return false; }

private:
    const quest::StagedFile* file(u64 type) const {
        const auto it = std::ranges::find_if(files_, [&](const quest::StagedFile& f) { return f.pc.type == type && f.pc.name == texture_; });
        return it == files_.end() ? nullptr : &*it;
    }
    u64                                texture_;
    std::span<const quest::StagedFile> files_;
};

}  // namespace

std::optional<render::TextureUpload> viewport_texture_upload(u64 texture, std::span<const quest::StagedFile> files) {
    FinishedTextureFiles    provider(texture, files);
    render::MaterialSources sources;
    sources.textures = &provider;
    render::MaterialScene loaded;
    std::vector<u32>      slot = render::load_textures({&texture, 1}, sources, loaded);
    if (slot.front() == render::MaterialScene::kNoTexture) slot = render::load_textures({&texture, 1}, sources, loaded, true);
    if (slot.front() == render::MaterialScene::kNoTexture || slot.front() >= loaded.textures.size()) return std::nullopt;
    return std::move(loaded.textures[slot.front()]);
}

void QuestLibrary::take_texture_swaps(std::vector<render::TextureUpload>& into) {
    into.clear();
    if (!swaps_ || !swaps_->any.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(swaps_->mutex);
    std::swap(into, swaps_->ready);
    swaps_->any.store(false, std::memory_order_relaxed);
}

std::optional<QuestLibrary::EncodeProgress> QuestLibrary::encode_progress() const {
    if (!encoder_ || encoder_->done()) return std::nullopt;
    const quest::StageProgress& p = encoder_->progress();
    return EncodeProgress{p.textures_done.load(std::memory_order_relaxed), p.textures_total.load(std::memory_order_relaxed)};
}

void follow_library_texture_encode(EditorController& controller) {
    QuestLibrary&                library = controller.quest_library();
    const std::filesystem::path& stage   = controller.session().quest_stage();
    std::erase_if(library.retiring_, [](const auto& e) { return e->done(); });
    if (library.encoder_ && library.encoder_->stage_root() == stage) return;
    if (!library.encoder_ && !stage.empty() && stage == library.finished_stage_) return;
    if (library.encoder_) {
        library.encoder_->cancel();
        library.retiring_.push_back(std::move(library.encoder_));
    }
    // Only when the stage changed: a new open, a save (the project's level data), a reopened project.
    if (stage.empty() || !library.source() || quest::pending_stage_textures(stage).empty()) {
        if (library.source()) library.finished_stage_ = stage;
        controller.session().set_quest_texture_encoder(nullptr);
        return;
    }
    if (!library.swaps_) library.swaps_ = std::make_shared<QuestLibrary::TextureSwaps>();
    // On the encoder's workers: the decode happens there, so the UI thread only moves finished uploads.
    auto swap = [swaps = library.swaps_](u64 texture, std::span<const quest::StagedFile> files) {
        std::optional<render::TextureUpload> upload = viewport_texture_upload(texture, files);
        if (!upload) return;
        const std::lock_guard lock(swaps->mutex);
        swaps->ready.push_back(std::move(*upload));
        swaps->any.store(true, std::memory_order_release);
    };
    library.encoder_ = std::make_shared<quest::StageTextureEncoder>(stage, *library.source(), library.cache_dir(), std::move(swap));
    controller.session().set_quest_texture_encoder(library.encoder_);
}

}  // namespace echo::ui
