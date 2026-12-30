#include <echo/quest/quest_stock_files.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/quest/quest_shader_cache.hpp>

#include <windows.h>

namespace echo::quest {
namespace {

namespace fs = std::filesystem;

class PackagedStockFiles final : public dist::StockFiles {
public:
    PackagedStockFiles(std::shared_ptr<const PlatformCorpus> corpus, StockReadProgress progress)
        : corpus_(std::move(corpus)), progress_(std::move(progress)), reader_(*corpus_) {
        for (const CorpusManifest& m : corpus_->manifests) {
            const std::size_t slot = m.hash == kfclvl::kStockManifestMain ? 0 : 1;
            for (const dist::ResourceIndexEntry& row : m.payload.manifest.resources) places_[slot].try_emplace({row.type_hash, row.resource_hash}, &m, &row);
        }
    }

    std::vector<Entry> entries() const override {
        std::vector<Entry> out;
        for (std::size_t slot = 0; slot < places_.size(); ++slot)
            for (const auto& [key, place] : places_[slot]) out.push_back({key.first, key.second, place.second->size, slot});
        return out;
    }

    // The manifests say what every byte is; the packages' sizes and times notice a copy that was changed under them.
    Result<dist::Sha256> fingerprint() const override {
        std::vector<u8> print;
        const auto      add = [&print](u64 value) {
            const auto* bytes = reinterpret_cast<const u8*>(&value);
            print.insert(print.end(), bytes, bytes + sizeof value);
        };
        for (const CorpusManifest& m : corpus_->manifests) {
            add(m.hash);
            for (const dist::ResourceIndexEntry& row : m.payload.manifest.resources) {
                add(row.type_hash);
                add(row.resource_hash);
                add(u64{row.frame_index} << 32 | row.offset);
                add(row.size);
            }
            for (std::size_t part = 0; part < m.part_sizes.size(); ++part) {
                std::error_code ec;
                const fs::path  file = package_part_path(corpus_->root, m.hash, static_cast<u32>(part));
                add(m.part_sizes[part]);
                add(static_cast<u64>(fs::last_write_time(file, ec).time_since_epoch().count()));
            }
        }
        const std::array<std::span<const u8>, 1> parts{print};
        return sha256_parts(parts);
    }

    Result<std::vector<u8>> read(u64 type, u64 name, std::size_t slot) const override {
        const auto at = places_[slot].find({type, name});
        if (at == places_[slot].end())
            return std::vector{Diagnostic{Severity::Blocking, "QUEST.CORPUS.MISSING", "The Quest game does not ship this file.", {}, {}}};
        const auto [manifest, row] = at->second;
        const std::lock_guard             hold(reader_lock_);
        const Result<std::span<const u8>> frame = reader_.read(*manifest, row->frame_index);
        if (!frame.has_value()) return std::vector<Diagnostic>(frame.diagnostics().begin(), frame.diagnostics().end());
        const std::span<const u8> bytes = frame.value().subspan(row->offset, row->size);
        return std::vector<u8>(bytes.begin(), bytes.end());
    }

    Status for_each(const Visitor& visit) const override {
        struct Frame {
            const CorpusManifest*                       manifest;
            u32                                         index;
            std::vector<const dist::ResourceIndexEntry*> rows;
        };
        std::vector<Frame> frames;
        u64                total = 0;
        for (const CorpusManifest& m : corpus_->manifests) {
            std::vector<std::vector<const dist::ResourceIndexEntry*>> rows(m.payload.manifest.frames.size());
            for (const dist::ResourceIndexEntry& row : m.payload.manifest.resources) rows[row.frame_index].push_back(&row);
            for (u32 i = 0; i < rows.size(); ++i) {
                if (rows[i].empty()) continue;
                total += m.payload.manifest.frames[i].decompressed_size;
                frames.push_back({&m, i, std::move(rows[i])});
            }
        }

        std::atomic<std::size_t> next{0};
        std::atomic<u64>         done{0};
        std::atomic<bool>        stop{false};
        std::mutex               failure_lock;
        std::vector<Diagnostic>  failure;
        const auto               fail = [&](std::vector<Diagnostic> why) {
            stop = true;
            const std::lock_guard hold(failure_lock);
            if (failure.empty()) failure = std::move(why);
        };
        const auto work = [&] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            try {
                FrameReader reader(*corpus_);
                for (std::size_t at = next++; at < frames.size() && !stop; at = next++) {
                    const Frame&                      frame = frames[at];
                    const Result<std::span<const u8>> bytes = reader.read(*frame.manifest, frame.index);
                    if (!bytes.has_value()) return fail({bytes.diagnostics().begin(), bytes.diagnostics().end()});
                    for (const dist::ResourceIndexEntry* row : frame.rows) visit(row->type_hash, row->resource_hash, bytes.value().subspan(row->offset, row->size));
                    const u64 read = done += bytes.value().size();
                    if (progress_ && !progress_(static_cast<float>(static_cast<double>(read) / static_cast<double>(std::max<u64>(total, 1)))))
                        return fail({Diagnostic{Severity::Blocking, std::string(kStockReadStopped), "Reading the Quest game's files was stopped.", {}, {}}});
                }
            } catch (const std::bad_alloc&) {
                fail({Diagnostic{Severity::Blocking, "QUEST.CORPUS.MEMORY", "This PC ran out of memory while reading the Quest game's files. Close other programs and try again.", {}, {}}});
            }
        };
        {
            std::vector<std::jthread> pool;
            for (unsigned i = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u); i > 0; --i) pool.emplace_back(work);
        }
        return Status(std::move(failure));
    }

private:
    using Place = std::pair<const CorpusManifest*, const dist::ResourceIndexEntry*>;
    std::shared_ptr<const PlatformCorpus>             corpus_;
    StockReadProgress                                 progress_;
    std::array<std::map<std::pair<u64, u64>, Place>, 2> places_;
    mutable std::mutex                                reader_lock_;
    mutable FrameReader                               reader_;
};

}  // namespace

Result<dist::StockIndex> quest_stock_index(std::shared_ptr<const PlatformCorpus> corpus, StockReadProgress progress) {
    if (!corpus || corpus->platform != Platform::Android || corpus->manifests.empty()) {
        return std::vector{Diagnostic{Severity::Blocking, "QUEST.CORPUS.MISSING",
                                      "The Quest files chosen in Settings are an unpacked copy, and putting a map online needs the game's own packages. "
                                      "Press Get the Quest files from a headset, or choose a folder that holds manifests and packages.", {}, {}}};
    }
    return dist::StockIndex::from_files(std::make_shared<const PackagedStockFiles>(std::move(corpus), std::move(progress)));
}

}  // namespace echo::quest
