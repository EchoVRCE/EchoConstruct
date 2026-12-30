#include "redirect_index.hpp"

#include <string>
#include <utility>

#include "map_manifest.hpp"

namespace echo::maploader {

MapRedirects::MapRedirects(std::size_t map, std::vector<OverrideRow> rows, std::vector<ConfigSwap> swaps)
    : map_(map),
      rows_(std::move(rows)),
      swaps_(std::move(swaps)),
      served_(std::make_unique<std::atomic<std::uint8_t>[]>(rows_.size())) {}

bool MapRedirects::any_served() const noexcept {
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        if (served_[i].load(std::memory_order_relaxed) != 0) return true;
    }
    return false;
}

bool MapRedirects::clear_if_served(std::uint32_t row) noexcept {
    return served_[row].exchange(0, std::memory_order_relaxed) != 0;
}

namespace {

constexpr std::size_t kOverlapLines = 8;   // more than this are counted in one line

std::string key_text(std::uint64_t type, std::uint64_t name) { return hash16(type) + ":" + hash16(name); }
std::string map_text(const MapRedirects& m) { return "#" + std::to_string(m.map()); }

}  // namespace

std::unique_ptr<LiveTable> LiveTable::build(std::span<MapRedirects* const> precedence, const LogSink& log) {
    std::size_t total_rows = 0;
    for (const MapRedirects* m : precedence) total_rows += m->rows().size();
    const std::size_t   nslots = slot_count(total_rows);
    const std::uint64_t mask = nslots == 0 ? 0 : nslots - 1;

    std::unique_ptr<LiveTable>                     table;
    std::vector<const MapRedirects*>               owner;   // per slot, for the overlap log
    std::array<const MapRedirects*, kMaxLiveSwaps> swap_owner{};
    const auto reset = [&] {
        table.reset(new LiveTable());
        table->slots_.assign(nslots, Slot{0, 0, 0, nullptr});
        table->mask_ = mask;
        owner.assign(nslots, nullptr);
    };
    const auto distance_from_home = [&](const Slot& s, std::uint64_t at) {
        return (at - slot_hash(s.type, s.name)) & mask;
    };

    // Robin Hood insertion: an entry farther from its home slot takes the place of one nearer to its
    // own, which keeps the longest probe short. Every entry still sits in the unbroken run after its
    // home slot, so redirect() is plain linear probing. Duplicates can only lie before the first swap.
    // False when some entry would land more than kMaxLiveProbe slots into its run.
    const auto insert_row = [&](MapRedirects* m, std::uint32_t r, std::vector<std::string>* overlaps) {
        const OverrideRow&  row = m->rows()[r];
        Slot                moving{row.type, row.name, row.alias, &m->served(r)};
        const MapRedirects* moving_owner = m;
        bool                is_new = false;
        std::uint64_t       i = slot_hash(row.type, row.name) & mask;
        for (std::uint64_t dist = 0;; ++dist, i = (i + 1) & mask) {
            if (dist >= kMaxLiveProbe) return false;
            Slot& s = table->slots_[i];
            if (s.alias == 0) {
                s = moving;
                owner[i] = moving_owner;
                return true;
            }
            if (!is_new && s.type == moving.type && s.name == moving.name) {
                if (overlaps) {
                    overlaps->push_back("loader.live.overlap " + key_text(row.type, row.name) + " " +
                                        map_text(*owner[i]) + " over " + map_text(*m));
                }
                return true;
            }
            const std::uint64_t theirs = distance_from_home(s, i);
            if (theirs < dist) {
                std::swap(s, moving);
                std::swap(owner[i], moving_owner);
                dist = theirs;
                is_new = true;
            }
        }
    };
    // The reason `m` cannot join the table, or nullptr once it has.
    const auto add_map = [&](MapRedirects* m, std::vector<std::string>* overlaps) -> const char* {
        for (std::uint32_t r = 0; r < m->rows().size(); ++r) {
            if (!insert_row(m, r, overlaps)) return "probe";
        }
        for (const ConfigSwap& swap : m->swaps()) {
            bool taken = false;
            for (std::uint32_t k = 0; k < table->nswaps_ && !taken; ++k) {
                if (table->swaps_[k].key != swap.key) continue;
                taken = true;
                if (overlaps) {
                    overlaps->push_back("loader.live.overlap config:" + hash16(swap.key) + " " +
                                        map_text(*swap_owner[k]) + " over " + map_text(*m));
                }
            }
            if (taken) continue;
            if (table->nswaps_ == kMaxLiveSwaps) return "swaps";
            swap_owner[table->nswaps_] = m;
            table->swaps_[table->nswaps_++] = swap;
        }
        return nullptr;
    };

    reset();
    std::vector<MapRedirects*> accepted;
    std::vector<std::string>   overlaps;
    for (MapRedirects* m : precedence) {
        overlaps.clear();
        if (const char* refused = add_map(m, &overlaps)) {
            // Insertion is deterministic, so replaying the maps already in rebuilds the same table.
            reset();
            for (MapRedirects* kept : accepted) add_map(kept, nullptr);
            if (log) {
                log("loader.live.refused " + map_text(*m) + " reason=" + refused + " (max probe " +
                    std::to_string(kMaxLiveProbe) + ", max config redirects " + std::to_string(kMaxLiveSwaps) + ")");
            }
            continue;
        }
        accepted.push_back(m);
        if (!log) continue;
        const std::size_t shown = overlaps.size() > kOverlapLines ? 1 : overlaps.size();
        for (std::size_t i = 0; i < shown; ++i) log(overlaps[i]);
        if (shown < overlaps.size()) {
            log("loader.live.overlap " + std::to_string(overlaps.size() - shown) + " more names of " + map_text(*m) +
                " belong to a map before it");
        }
    }
    for (std::uint64_t i = 0; i < nslots; ++i) {
        const Slot& s = table->slots_[i];
        if (s.alias == 0) continue;
        const auto probe = static_cast<std::uint32_t>(distance_from_home(s, i) + 1);
        if (probe > table->max_probe_) table->max_probe_ = probe;
    }
    return table;
}

std::uint64_t LiveTable::redirect(std::uint64_t type, std::uint64_t name) const noexcept {
    const Slot*   slots = slots_.data();
    std::uint64_t i = slot_hash(type, name) & mask_;
    for (std::uint32_t n = 0; n < max_probe_; ++n, i = (i + 1) & mask_) {
        const Slot& s = slots[i];
        if (s.alias == 0) return 0;
        if (s.name == name && s.type == type) {
            if (s.served->load(std::memory_order_relaxed) == 0) s.served->store(1, std::memory_order_relaxed);
            return s.alias;
        }
    }
    return 0;
}

std::uint64_t LiveTable::config_alias(std::uint64_t key) const noexcept {
    for (std::uint32_t k = 0; k < nswaps_; ++k) {
        if (swaps_[k].key == key) return swaps_[k].alias;
    }
    return 0;
}

std::uint32_t redirected_lookup(const std::atomic<const LiveTable*>& live, FnIndexLookup original, void* rm,
                                std::uint64_t type, std::uint64_t name, std::uint64_t a4, std::uint64_t a5,
                                void* a6, std::uint64_t a7, void* a8) noexcept {
    if (const LiveTable* t = live.load(std::memory_order_acquire)) {
        if (const std::uint64_t alias = t->redirect(type, name)) name = alias;
    }
    return original(rm, type, name, a4, a5, a6, a7, a8);
}

}  // namespace echo::maploader
