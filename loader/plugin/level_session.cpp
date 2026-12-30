#include "level_session.hpp"

#include <algorithm>
#include <cstdio>

namespace echo::maploader {

namespace {

// CJsonResourceWin10 (corpus_type_names.inc): a row of this type is a JsonConfig registry key.
constexpr std::uint64_t kTypeJsonResource = 0x607D858C90268F9AULL;
constexpr std::size_t   kMaxChainDepth = 16;
constexpr std::size_t   kBlockSample = 5;

class Exclusive {
public:
    explicit Exclusive(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~Exclusive() { ReleaseSRWLockExclusive(&lock_); }
    Exclusive(const Exclusive&) = delete;
    Exclusive& operator=(const Exclusive&) = delete;

private:
    SRWLOCK& lock_;
};

class Shared {
public:
    explicit Shared(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockShared(&lock_); }
    ~Shared() { ReleaseSRWLockShared(&lock_); }
    Shared(const Shared&) = delete;
    Shared& operator=(const Shared&) = delete;

private:
    SRWLOCK& lock_;
};

std::string hex(std::uint64_t v) {
    char text[20];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(v));
    return text;
}

const char* origin_token(Origin o) {
    switch (o) {
        case Origin::Api:       return "api";
        case Origin::Parent:    return "parent";
        case Origin::StateMask: return "statemask";
        case Origin::NetGame:   return "netgame";
        case Origin::Untraced:  return "untraced";
        case Origin::None:      return "none";
    }
    return "none";
}

const char* class_token(FireClass c) {
    switch (c) {
        case FireClass::PlayMap:   return "play-map";
        case FireClass::PlayStock: return "play-stock";
        case FireClass::Session:   return "session";
        case FireClass::Inherit:   return "inherit";
    }
    return "inherit";
}

bool contains(const std::vector<std::uint64_t>& v, std::uint64_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }

}  // namespace

LevelSession::LevelSession(const std::vector<InstalledMap>& maps, std::vector<MapRedirects*> redirects,
                           std::span<const StockLevel> stock, std::optional<std::size_t> prearm,
                           std::atomic<const LiveTable*>& live, LogSink log)
    : stock_rows_(stock), live_(live), log_(std::move(log)), prearm_(prearm), prearm_open_(prearm.has_value()) {
    for (const StockLevel& s : stock) stock_.push_back(&s);
    std::sort(stock_.begin(), stock_.end(), [](const StockLevel* a, const StockLevel* b) { return a->hash < b->hash; });

    maps_.resize(maps.size());
    live_rank_ = std::make_unique<std::atomic<std::uint32_t>[]>(maps.size());
    for (std::size_t i = 0; i < maps.size(); ++i) {
        const MapManifest& m = maps[i].manifest;
        Map& info = maps_[i];
        info.level = m.level_hash;
        info.name = m.name;
        info.redirects = i < redirects.size() ? redirects[i] : nullptr;
        if (const StockLevel* s = this->stock(m.level_hash)) {
            info.replacement = true;
            info.scope = s->scope;
        }
        info.inherits = ancestors(m.parent_hash);
        if (m.clone_source_hash != 0 && !contains(info.inherits, m.clone_source_hash)) info.inherits.push_back(m.clone_source_hash);
        installed_.emplace_back(m.level_hash, i);
    }
    std::sort(installed_.begin(), installed_.end());
    if (prearm_ && *prearm_ >= maps_.size()) {
        prearm_.reset();
        prearm_open_ = false;
    }
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        Map& info = maps_[i];
        info.chain = fire_chain(info.level, i);
        if (!info.redirects) continue;
        const auto rows = info.redirects->rows();
        info.by_key.resize(rows.size());
        for (std::uint32_t r = 0; r < rows.size(); ++r) {
            info.by_key[r] = r;
            if (rows[r].type == kTypeJsonResource) info.json_rows.push_back(r);
        }
        std::sort(info.by_key.begin(), info.by_key.end(), [&](std::uint32_t a, std::uint32_t b) {
            return std::pair(rows[a].type, rows[a].name) < std::pair(rows[b].type, rows[b].name);
        });
    }
}

const StockLevel* LevelSession::stock(std::uint64_t level) const noexcept {
    const auto it = std::lower_bound(stock_.begin(), stock_.end(), level,
                                     [](const StockLevel* s, std::uint64_t h) { return s->hash < h; });
    return it != stock_.end() && (*it)->hash == level ? *it : nullptr;
}

std::optional<std::size_t> LevelSession::installed(std::uint64_t level) const noexcept {
    const auto it = std::lower_bound(installed_.begin(), installed_.end(), std::pair(level, std::size_t{0}));
    if (it != installed_.end() && it->first == level) return it->second;
    return std::nullopt;
}

std::optional<std::size_t> LevelSession::playable(std::uint64_t level) const noexcept {
    const std::optional<std::size_t> map = installed(level);
    return map && !maps_[*map].withheld ? map : std::nullopt;
}

std::vector<std::uint64_t> LevelSession::ancestors(std::uint64_t parent) const {
    std::vector<std::uint64_t> out;
    while (parent != 0 && out.size() < kMaxChainDepth && !contains(out, parent)) {
        out.push_back(parent);
        const StockLevel* s = stock(parent);
        parent = s ? s->parent : 0;
    }
    return out;
}

// Section 8.4 chain(x): the level, what it inherits (ancestors, clone source) and its roster descendants.
std::vector<std::uint64_t> LevelSession::fire_chain(std::uint64_t level, std::optional<std::size_t> map) const {
    std::vector<std::uint64_t> chain{level};
    if (map) {
        for (std::uint64_t a : maps_[*map].inherits) chain.push_back(a);
    } else if (const StockLevel* s = stock(level)) {
        for (std::uint64_t a : ancestors(s->parent)) chain.push_back(a);
    }
    std::vector<std::uint64_t> frontier{level};
    for (std::size_t i = 0; i < frontier.size(); ++i) {
        for (const StockLevel& s : stock_rows_) {
            if (s.parent == frontier[i] && !contains(chain, s.hash)) {
                chain.push_back(s.hash);
                frontier.push_back(s.hash);
            }
        }
    }
    return chain;
}

std::optional<std::uint32_t> LevelSession::find_row(std::size_t map, std::uint64_t type, std::uint64_t name) const noexcept {
    const Map& m = maps_[map];
    if (!m.redirects) return std::nullopt;
    const auto rows = m.redirects->rows();
    const auto it = std::lower_bound(m.by_key.begin(), m.by_key.end(), std::pair(type, name),
                                     [&](std::uint32_t r, const std::pair<std::uint64_t, std::uint64_t>& k) {
                                         return std::pair(rows[r].type, rows[r].name) < k;
                                     });
    if (it != m.by_key.end() && rows[*it].type == type && rows[*it].name == name) return *it;
    return std::nullopt;
}

// Section 8.4: the bytes x expects under key (type, name); null means stock.
const std::array<std::uint8_t, 32>* LevelSession::expected_sha(std::uint64_t type, std::uint64_t name,
                                                              std::optional<std::size_t> x,
                                                              const std::vector<std::uint64_t>& chain) const {
    if (x) {
        if (auto r = find_row(*x, type, name)) return &maps_[*x].redirects->rows()[*r].sha;
    }
    const std::array<std::uint8_t, 32>* by_level = nullptr;
    std::uint64_t by_level_hash = 0;
    for (std::size_t w = 0; w < maps_.size(); ++w) {
        const Map& m = maps_[w];
        if (!m.replacement || !m.merged || m.withheld || m.scope == Scope::Process || !contains(chain, m.level)) continue;
        if (by_level && m.level > by_level_hash) continue;
        if (auto r = find_row(w, type, name)) {
            by_level = &m.redirects->rows()[*r].sha;
            by_level_hash = m.level;
        }
    }
    if (by_level) return by_level;
    for (std::size_t p = 0; p < maps_.size(); ++p) {
        const Map& m = maps_[p];
        if (m.scope != Scope::Process || !m.replacement || !m.merged) continue;
        if (auto r = find_row(p, type, name)) return &m.redirects->rows()[*r].sha;
    }
    return nullptr;
}

std::string LevelSession::label(std::uint64_t level) const {
    if (const StockLevel* s = stock(level)) return std::string(s->name);
    if (auto m = installed(level)) return maps_[*m].name;
    return hex(level);
}

void LevelSession::log(const std::string& line) const {
    if (log_) log_(line);
}

// Session thread only. Called from the sweep's scans, never from the lookup detour.
void LevelSession::log_keyed(Map& map, std::uint32_t row, std::uint8_t bit, bool served) const {
    if (map.logged.size() <= row) map.logged.resize(map.redirects->rows().size(), 0);
    if (map.logged[row] & bit) return;
    map.logged[row] |= bit;
    const OverrideRow& r = map.redirects->rows()[row];
    std::string line = std::string(served ? "loader.override.served " : "loader.override.late_key ") + map.name +
                       " type=" + hex(r.type) + " key=" + hex(r.name);
    if (served) line += " alias=" + hex(r.alias);
    log(line);
}

FireClass LevelSession::classify(const Fire& fire) const noexcept {
    Shared hold(lock_);
    return classify_locked(fire);
}

FireClass LevelSession::classify_locked(const Fire& fire) const noexcept {
    if (fire.origin == Origin::Parent || fire.origin == Origin::StateMask) return FireClass::Inherit;
    if (play_ && fire.level != maps_[*play_].level && contains(maps_[*play_].inherits, fire.level)) return FireClass::Inherit;
    if (fire.origin == Origin::NetGame) return FireClass::Session;
    // The game unloads a play level before it loads the next one, so a level that loads beside the play map is a
    // sub level of it. (A null gamespace asks before the fire; the old play level is gone by then too.)
    const bool        beside = play_ && play_gs_ && fire.gs != play_gs_ && fire.level != maps_[*play_].level;
    const StockLevel* s = stock(fire.level);
    if (beside && !(s && s->role == StockRole::Session)) return FireClass::Inherit;
    if (auto m = playable(fire.level); m && maps_[*m].scope == Scope::Play) return FireClass::PlayMap;
    if (!s) return FireClass::PlayStock;
    switch (s->role) {
        case StockRole::Session:  return FireClass::Session;
        case StockRole::Play:     return FireClass::PlayStock;
        case StockRole::Parent:
        case StockRole::SubLevel: return FireClass::Inherit;
    }
    return FireClass::PlayStock;
}

void LevelSession::on_adds_merged(std::size_t map, bool merged) {
    Exclusive hold(lock_);
    if (map >= maps_.size()) return;
    maps_[map].merged = merged;
    if (!merged) log("loader.session " + maps_[map].name + " not live: its package did not mount");
}

void LevelSession::set_withheld(std::size_t map, bool withheld) {
    Exclusive hold(lock_);
    if (map < maps_.size()) maps_[map].withheld = withheld;
}

LevelSession::Binding& LevelSession::binding(const void* gs) {
    for (Binding& b : bindings_) {
        if (b.gs == gs) return b;
    }
    bindings_.push_back(Binding{});
    bindings_.back().gs = gs;
    return bindings_.back();
}

// Precedence order (section 6.1): the play map, then bound replacements and sub levels by ascending level hash, then
// process-scoped replacements in pick order. Only merged maps with a table take part.
std::vector<std::size_t> LevelSession::combo() const {
    std::vector<std::size_t> out;
    const auto eligible = [&](std::size_t m) { return maps_[m].merged && !maps_[m].withheld && maps_[m].redirects; };
    if (play_ && eligible(*play_)) out.push_back(*play_);
    const std::size_t loads_begin = out.size();
    for (const Binding& b : bindings_) {
        if (b.load && eligible(*b.load) && std::find(out.begin(), out.end(), *b.load) == out.end()) out.push_back(*b.load);
    }
    std::sort(out.begin() + static_cast<std::ptrdiff_t>(loads_begin), out.end(),
              [&](std::size_t a, std::size_t b) { return maps_[a].level < maps_[b].level; });
    for (std::size_t m = 0; m < maps_.size(); ++m) {
        if (maps_[m].replacement && maps_[m].scope == Scope::Process && eligible(m)) out.push_back(m);
    }
    return out;
}

void LevelSession::publish() {
    std::vector<std::size_t> key = combo();
    const LiveTable* table = nullptr;
    if (!key.empty()) {
        auto it = cache_.find(key);
        if (it == cache_.end()) {
            std::vector<MapRedirects*> precedence;
            for (std::size_t m : key) precedence.push_back(maps_[m].redirects);
            it = cache_.emplace(key, LiveTable::build(precedence, log_)).first;
        }
        table = it->second.get();
    }
    live_.store(table, std::memory_order_seq_cst);
    if (key == published_) return;
    for (std::size_t m : published_) live_rank_[m].store(0, std::memory_order_release);
    for (std::size_t i = 0; i < key.size(); ++i)
        live_rank_[key[i]].store(static_cast<std::uint32_t>(i + 1), std::memory_order_release);
    std::string line = "loader.live live=";
    for (std::size_t i = 0; i < key.size(); ++i) line += (i ? "," : "") + maps_[key[i]].name;
    log(key.empty() ? line + "none" : line);
    published_ = std::move(key);
}

Verdict LevelSession::on_fire(const Fire& fire, ResidencyProbe& probe) {
    Exclusive hold(lock_);
    if (disabled_) return {};

    Binding& b = binding(fire.gs);
    if (b.level != 0) {
        if (play_gs_ == fire.gs) {
            play_.reset();
            play_gs_ = nullptr;
        }
        b.load.reset();
        b.json_absent.clear();
        if (b.level != fire.level) b.pending_drop = b.level;
    }
    b.level = fire.level;
    b.in_progress = true;

    if (prearm_open_ && !play_ && maps_[*prearm_].merged) play_ = prearm_;
    const FireClass cls = classify_locked(fire);
    if (auto w = playable(fire.level);
        w && maps_[*w].scope != Scope::Process && (maps_[*w].replacement || cls == FireClass::Inherit)) b.load = w;
    log("loader.session fire level=" + label(fire.level) + " origin=" + origin_token(fire.origin) + " class=" +
        class_token(cls));

    Verdict verdict;
    switch (cls) {
        case FireClass::Inherit:
            publish();
            break;
        case FireClass::Session:
            if (!prearm_open_ && play_) {
                play_.reset();
                play_gs_ = nullptr;
            }
            publish();
            break;
        case FireClass::PlayMap:
            verdict = on_play(playable(fire.level), fire, probe);
            break;
        case FireClass::PlayStock:
            verdict = on_play(std::nullopt, fire, probe);
            break;
    }
    if (!verdict.block) sample_json(binding(fire.gs), probe);
    return verdict;
}

// Section 8.3. Withdraw the closing map, wait out every lookup that could still read the old table,
// then look at what the withdrawn maps served that is still resident.
Verdict LevelSession::on_play(std::optional<std::size_t> x, const Fire& fire, ResidencyProbe& probe) {
    prearm_open_ = false;
    const bool same = x && play_ == x;
    if (!same) {
        play_.reset();
        play_gs_ = nullptr;
    }
    publish();
    probe.barrier();

    const std::vector<std::uint64_t> chain = x ? maps_[*x].chain : fire_chain(fire.level, std::nullopt);
    std::vector<std::uint64_t> reads;
    for (std::uint64_t level : chain) {
        if (const StockLevel* s = stock(level)) reads.insert(reads.end(), s->json_reads.begin(), s->json_reads.end());
    }

    std::vector<RowRef> resident, unknown;
    std::vector<std::pair<std::size_t, std::uint64_t>> resident_scripts;
    std::size_t own_resident = 0;
    for (std::size_t m = 0; m < maps_.size(); ++m) {
        Map& map = maps_[m];
        const bool live = std::find(published_.begin(), published_.end(), m) != published_.end();
        if (live && !(same && m == *x)) continue;
        if (map.redirects && map.redirects->any_served()) {
            const auto rows = map.redirects->rows();
            for (std::uint32_t i = 0; i < rows.size(); ++i) {
                if (map.redirects->served(i).load(std::memory_order_relaxed) == 0) continue;
                log_keyed(map, i, 1, true);
                Residency r = probe.resource(rows[i]);
                if (r == Residency::Released && json_held_.count({m, i})) {
                    if (!probe.json_entry(rows[i].name)) {
                        json_held_.erase({m, i});
                    } else if (contains(reads, rows[i].name)) {
                        r = Residency::Resident;
                    } else {
                        log("loader.override.registry " + map.name + " key=" + hex(rows[i].name) + " held, not read by " +
                            label(fire.level));
                        continue;
                    }
                }
                if (live) {
                    own_resident += r == Residency::Resident;
                    continue;
                }
                if (r == Residency::Released) {
                    map.redirects->clear_if_served(i);
                } else {
                    (r == Residency::Resident ? resident : unknown).push_back({m, i});
                }
            }
        }
        if (live || x == m) continue;
        for (auto it = map.scripts.begin(); it != map.scripts.end();) {
            const Residency r = it->second.empty() ? probe.program(it->first) : probe.module(it->second);
            if (r == Residency::Released) {
                it = map.scripts.erase(it);
                continue;
            }
            if (r == Residency::Resident) resident_scripts.push_back({m, it->first});
            else unknown.push_back({m, UINT32_MAX});
            ++it;
        }
    }
    if (same) log("loader.override.resident " + maps_[*x].name + " " + std::to_string(own_resident));

    std::vector<RowRef> conflicts;
    for (const RowRef& ref : resident) {
        const OverrideRow& row = maps_[ref.first].redirects->rows()[ref.second];
        const auto* want = expected_sha(row.type, row.name, x, chain);
        if (!want || *want != row.sha) conflicts.push_back(ref);
    }

    const auto block = [&](BlockInfo::Kind kind, const std::vector<RowRef>& rows, std::size_t scripts) {
        Verdict v;
        v.block = true;
        v.info.kind = kind;
        v.info.level = fire.level;
        v.info.level_label = label(fire.level);
        v.info.target_is_map = x.has_value();
        v.info.resident = rows.size() + scripts;
        const std::size_t owner = rows.empty() ? resident_scripts.front().first : rows.front().first;
        v.info.played = maps_[owner].name;
        for (const RowRef& ref : rows) {
            if (v.info.sample.size() == kBlockSample) break;
            if (ref.second == UINT32_MAX) continue;
            const OverrideRow& row = maps_[ref.first].redirects->rows()[ref.second];
            v.info.sample.emplace_back(row.type, row.name);
        }
        for (std::size_t i = 0; i < scripts && v.info.sample.size() < kBlockSample; ++i)
            v.info.sample.emplace_back(0, resident_scripts[i].second);
        return v;
    };
    if (!unknown.empty()) return block(BlockInfo::Kind::Unknown, unknown, 0);
    if (!conflicts.empty() || !resident_scripts.empty())
        return block(BlockInfo::Kind::Conflict, conflicts, resident_scripts.size());

    if (x && maps_[*x].redirects) {
        const auto rows = maps_[*x].redirects->rows();
        std::size_t late = 0;
        for (std::uint32_t i = 0; i < rows.size(); ++i) {
            if (maps_[*x].redirects->served(i).load(std::memory_order_relaxed) == 0 &&
                probe.resource(rows[i]) == Residency::Resident) {
                ++late;
                log_keyed(maps_[*x], i, 2, false);
            }
        }
        if (late) log("loader.override.late " + maps_[*x].name + " " + std::to_string(late));
    }

    if (x && maps_[*x].merged) {
        play_ = x;
        play_gs_ = fire.gs;
    } else {
        play_.reset();
        play_gs_ = nullptr;
    }
    publish();
    return {};
}

// N1b(1): note which registry keys of the live maps have no entry yet, so on_fire_done can tell which
// ones this load registered from served bytes.
void LevelSession::sample_json(Binding& b, ResidencyProbe& probe) {
    for (std::size_t m : published_) {
        for (std::uint32_t r : maps_[m].json_rows) {
            if (!probe.json_entry(maps_[m].redirects->rows()[r].name)) b.json_absent.push_back({m, r});
        }
    }
}

void LevelSession::on_fire_done(const void* gs, ResidencyProbe& probe) {
    Exclusive hold(lock_);
    for (Binding& b : bindings_) {
        if (b.gs != gs) continue;
        for (const RowRef& ref : b.json_absent) {
            const Map& m = maps_[ref.first];
            const std::uint64_t key = m.redirects->rows()[ref.second].name;
            if (m.redirects->served(ref.second).load(std::memory_order_relaxed) != 0 && probe.json_entry(key) &&
                json_held_.insert(ref).second)
                log("loader.override.registered " + m.name + " key=" + hex(key));
        }
        b.json_absent.clear();
        b.in_progress = false;
        return;
    }
}

void LevelSession::unload_locked(const void* gs, std::uint64_t& level) {
    const auto it = std::find_if(bindings_.begin(), bindings_.end(), [&](const Binding& b) { return b.gs == gs; });
    if (it == bindings_.end()) return;
    if (it->in_progress) {
        level = std::exchange(it->pending_drop, 0);
        return;
    }
    level = it->level;
    if (play_gs_ == gs) {
        play_.reset();
        play_gs_ = nullptr;
    }
    bindings_.erase(it);
    if (!disabled_) publish();
}

std::uint64_t LevelSession::on_unload(const void* gs) noexcept {
    std::uint64_t level = 0;
    bool failed = false;
    {
        Exclusive hold(lock_);
        try {
            unload_locked(gs, level);
        } catch (...) {
            failed = true;
        }
    }
    if (failed) disable();
    return level;
}

void LevelSession::note_script_served(std::size_t map, std::uint64_t asset, const std::wstring& cache_path) {
    Exclusive hold(lock_);
    if (map >= maps_.size()) return;
    auto& scripts = maps_[map].scripts;
    if (std::none_of(scripts.begin(), scripts.end(), [&](const auto& s) { return s.first == asset; }))
        scripts.emplace_back(asset, cache_path);
}

std::uint32_t LevelSession::live_rank(std::size_t map) const noexcept {
    return map < maps_.size() ? live_rank_[map].load(std::memory_order_acquire) : 0;
}

std::optional<std::size_t> LevelSession::play_map() const noexcept {
    Shared hold(lock_);
    return play_;
}

void LevelSession::disable() noexcept {
    Exclusive hold(lock_);
    live_.store(nullptr, std::memory_order_seq_cst);
    for (std::size_t m = 0; m < maps_.size(); ++m) live_rank_[m].store(0, std::memory_order_release);
    if (disabled_) return;
    disabled_ = true;
    for (const Map& m : maps_) {
        if (m.scope == Scope::Process && m.replacement) continue;
        if ((m.redirects && m.redirects->any_served()) || !m.scripts.empty()) tainted_ = true;
    }
    taint_map_ = play_;
    if (play_) {
        taint_level_ = maps_[*play_].level;
        for (std::uint64_t a : maps_[*play_].inherits) {
            if (taint_chain_len_ == taint_chain_.size()) break;
            taint_chain_[taint_chain_len_++] = a;
        }
    }
}

std::optional<BlockInfo> LevelSession::disabled_fire_check(std::uint64_t level) const noexcept {
    Shared hold(lock_);
    if (!disabled_ || !tainted_ || level == taint_level_) return std::nullopt;
    for (std::size_t i = 0; i < taint_chain_len_; ++i) {
        if (taint_chain_[i] == level) return std::nullopt;
    }
    if (auto m = installed(level); m && maps_[*m].replacement && maps_[*m].scope == Scope::Process) return std::nullopt;
    const StockLevel* s = stock(level);
    if (s && s->role != StockRole::Play) return std::nullopt;

    BlockInfo info{};
    info.kind = BlockInfo::Kind::Unknown;
    info.level = level;
    info.target_is_map = installed(level).has_value();
    try {
        info.level_label = label(level);
        if (taint_map_) info.played = maps_[*taint_map_].name;
        log("loader.override.unknown reason=disabled level=" + info.level_label);
    } catch (...) {
    }
    return info;
}

}  // namespace echo::maploader
