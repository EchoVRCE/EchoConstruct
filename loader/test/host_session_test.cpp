#include "host_session_test.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "host_redirect_test.hpp"
#include "level_session.hpp"
#include "origin_log.hpp"
#include "stock_levels.hpp"

namespace {

namespace ml = echo::maploader;
using u64 = std::uint64_t;
using ml::FireClass;
using ml::Origin;

SessionTally g_tally;

void expect(bool ok, const std::string& what) {
    ++g_tally.checks;
    if (!ok) {
        ++g_tally.failures;
        std::printf("\n  FAIL: %s\n", what.c_str());
    }
}

constexpr u64 kRoot = 0x43934C379CF1E366ULL;
constexpr u64 kGlobalMp = 0x3F9915D3001DC28EULL;
constexpr u64 kMenu = 0xAC360E41E4EDE056ULL;
constexpr u64 kInGame = 0x4D82118C7C91B6BBULL;
constexpr u64 kArena = 0x576ED3F8428EBC4BULL;
constexpr u64 kB2 = 0xD09AFD15B1C75C04ULL;          // mpl_lobby_b2, host of the two lobby sections
constexpr u64 kBArena = 0x6DAA00A6D33D44B7ULL;      // mpl_lobby_b_arena
constexpr u64 kBCombat = 0xCB9977F7FC2B4526ULL;     // mpl_lobby_b_combat
constexpr u64 kWarRoom = 0x08A1AF9E108DEF0BULL;
constexpr u64 kGauss = 0x43E2DA7A0C623A19ULL;
constexpr u64 kDyson = 0x43E2DA7914642604ULL;
constexpr u64 kSection01a = 0xBE0FF249E3C43783ULL;
constexpr u64 kCelebration = 0xE1A3AE700140D9D5ULL;
constexpr u64 kArenaSettings = 0x9F471C0546F179F1ULL;   // mpl_arena_a_map_settings: read by arena_a only
constexpr u64 kArenaRules = 0x12220D7A60D8F9C3ULL;      // mp_arena_rules

constexpr u64 kT = 0x1111;
constexpr u64 kJson = 0x607D858C90268F9AULL;             // CJsonResourceWin10
constexpr u64 kK1 = 0xA1;
constexpr u64 kCustomA = 0xC0570A0000000001ULL, kCustomB = 0xC0570A0000000002ULL, kCustomC = 0xC0570A0000000003ULL,
              kCustomD = 0xC0570A0000000004ULL, kCustomE = 0xC0570A0000000005ULL;

struct Row {
    u64          type, name, alias;
    std::uint8_t sha;
};
struct MapSpec {
    std::string      name;
    u64              level;
    u64              parent = kGlobalMp;
    u64              clone = 0;
    std::vector<Row> rows;
};

class FakeProbe final : public ml::ResidencyProbe {
public:
    std::set<std::pair<u64, u64>> resident, unknown;
    std::set<u64>                 json;          // keys with a registry entry
    std::set<std::wstring>        modules;
    std::shared_mutex*            engine_lock = nullptr;
    bool                          barrier_works = true;
    int                           barriers = 0;

    void barrier() override {
        ++barriers;
        if (engine_lock && barrier_works) {
            engine_lock->lock_shared();
            engine_lock->unlock_shared();
        }
    }
    ml::Residency resource(const ml::OverrideRow& row) override {
        if (unknown.count({row.type, row.name})) return ml::Residency::Unknown;
        return resident.count({row.type, row.name}) ? ml::Residency::Resident : ml::Residency::Released;
    }
    const void* json_entry(u64 key) override { return json.count(key) ? reinterpret_cast<const void*>(key | 1) : nullptr; }
    ml::Residency module(const std::wstring& path) override {
        return modules.count(path) ? ml::Residency::Resident : ml::Residency::Released;
    }
    ml::Residency program(u64) override { return ml::Residency::Released; }
};

const void* gs(int n) { return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0x10000 * n)); }

struct World {
    std::vector<ml::InstalledMap>                  maps;
    std::vector<std::unique_ptr<ml::MapRedirects>> tables;
    std::atomic<const ml::LiveTable*>              live{nullptr};
    std::vector<std::string>                       lines;
    std::unique_ptr<ml::LevelSession>              session;
    FakeProbe                                      probe;

    explicit World(const std::vector<MapSpec>& specs, std::optional<std::size_t> prearm = {}, bool merge = true) {
        std::vector<ml::MapRedirects*> redirects;
        for (std::size_t i = 0; i < specs.size(); ++i) {
            ml::InstalledMap m;
            m.file_name = specs[i].name + ".kfclvl";
            m.manifest.name = specs[i].name;
            m.manifest.level_hash = specs[i].level;
            m.manifest.parent_hash = specs[i].parent;
            m.manifest.clone_source_hash = specs[i].clone;
            m.manifest.replaces_stock = std::any_of(ml::kStockLevels.begin(), ml::kStockLevels.end(),
                                                    [&](const ml::StockLevel& s) { return s.hash == specs[i].level; });
            maps.push_back(std::move(m));
            std::vector<ml::OverrideRow> rows;
            for (const Row& r : specs[i].rows) {
                ml::OverrideRow o{r.type, r.name, r.alias, {}};
                o.sha.fill(r.sha);
                rows.push_back(o);
            }
            tables.push_back(rows.empty() ? nullptr : std::make_unique<ml::MapRedirects>(i, rows, std::vector<ml::ConfigSwap>{}));
            redirects.push_back(tables.back().get());
        }
        session = std::make_unique<ml::LevelSession>(maps, redirects, ml::kStockLevels, prearm, live,
                                                     [this](std::string_view l) { lines.emplace_back(l); });
        for (std::size_t i = 0; merge && i < specs.size(); ++i) session->on_adds_merged(i, true);
    }
    ml::Verdict begin(u64 level, Origin o, int g) { return session->on_fire({level, o, gs(g)}, probe); }
    ml::Verdict fire(u64 level, Origin o, int g) {
        ml::Verdict v = begin(level, o, g);
        if (!v.block) session->on_fire_done(gs(g), probe);
        return v;
    }
    u64 serve(u64 type, u64 name) {
        const ml::LiveTable* t = live.load(std::memory_order_acquire);
        return t ? t->redirect(type, name) : 0;
    }
    bool logged(std::string_view needle) const {
        return std::any_of(lines.begin(), lines.end(), [&](const std::string& l) { return l.find(needle) != std::string::npos; });
    }
    const std::string& last_live() const {
        static const std::string none;
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
            if (it->rfind("loader.live ", 0) == 0) return *it;
        }
        return none;
    }
};

MapSpec custom(std::string name, u64 level, std::uint8_t k1_sha, u64 alias = 0xAA) {
    return {std::move(name), level, kGlobalMp, 0, {{kT, kK1, alias, k1_sha}}};
}

void test_roles_table() {
    const auto& t = ml::kStockLevels;
    expect(t.size() == 32, "32 stock levels");
    expect(std::is_sorted(t.begin(), t.end(), [](const auto& a, const auto& b) { return a.hash < b.hash; }), "sorted by hash");
    int roots = 0;
    for (const ml::StockLevel& s : t) {
        roots += s.parent == 0;
        expect(!s.name.empty() && s.scope == echo::levels::replacement_scope(s.role), std::string(s.name) + ": scope follows role");
        expect(s.parent == 0 || std::any_of(t.begin(), t.end(), [&](const auto& p) { return p.hash == s.parent; }),
               std::string(s.name) + ": parent is a roster level");
        expect(!s.json_reads.empty(), std::string(s.name) + ": reads at least its own map settings");
    }
    expect(roots == 1, "one root");
    const auto role = [&](u64 h) {
        for (const auto& s : t)
            if (s.hash == h) return s.role;
        return ml::StockRole::Play;
    };
    expect(role(kRoot) == ml::StockRole::Session && role(kGlobalMp) == ml::StockRole::Session &&
               role(kMenu) == ml::StockRole::Session && role(kInGame) == ml::StockRole::Session,
           "root, global_mp, mnu_master, 0x4D82 are session");
    expect(role(kWarRoom) == ml::StockRole::Parent && role(kSection01a) == ml::StockRole::SubLevel &&
               role(kCelebration) == ml::StockRole::SubLevel && role(kArena) == ml::StockRole::Play && role(kGauss) == ml::StockRole::Play,
           "war_room parent, sections and celebration rooms sub-levels, arena and gauss play");
    for (const auto& s : t) {
        if (s.hash == kGlobalMp) expect(std::count(s.json_reads.begin(), s.json_reads.end(), kArenaRules) == 1, "global_mp registers mp_arena_rules (corpus CR)");
        if (s.hash == kArena) expect(std::count(s.json_reads.begin(), s.json_reads.end(), kArenaSettings) == 1, "arena_a reads its map settings");
    }
}

void test_origin_log() {
    const std::uintptr_t base = 0x140000000;
    expect(ml::origin_of(base + 0x4FE454, base) == Origin::Parent && ml::origin_of(base + 0x100660, base) == Origin::Api &&
               ml::origin_of(base + 0x1B8C6D, base) == Origin::NetGame && ml::origin_of(base + 0x4FD533, base) == Origin::StateMask,
           "origin_of maps the pinned return sites");
    expect(ml::origin_of(base + 0x100772, base) == Origin::Untraced && ml::origin_of(0x1000, base) == Origin::Untraced,
           "other addresses are untraced");

    std::vector<std::string> lines;
    ml::OriginLog log([&](std::string_view l) { lines.emplace_back(l); });
    expect(log.take(kArena) == Origin::None, "no record: None");
    log.record(kWarRoom, Origin::Parent);
    expect(log.take(kWarRoom) == Origin::Parent, "a record is taken at its fire");
    expect(log.take(kWarRoom) == Origin::None, "and only once");
    log.record(kGauss, Origin::Parent);
    log.record(kGauss, Origin::Api);
    expect(lines.size() == 1 && lines[0].find("loader.origin.replaced") != std::string::npos, "a replaced unconsumed record is logged");
    expect(log.take(kGauss) == Origin::Api, "the newer record wins");
    // N3: a Parent request that never fired must not colour a later load that has no record of its own.
    log.record(kArena, Origin::Parent);
    log.drop(kArena);
    expect(log.take(kArena) == Origin::None, "a record is forgotten when its level's gamespace unloads (N3)");
    for (u64 h = 1; h <= ml::OriginLog::kCapacity + 1; ++h) log.record(0x5000 + h, Origin::StateMask);
    expect(log.take(0x5000 + ml::OriginLog::kCapacity + 1) == Origin::StateMask && log.take(0x5000 + 2) == Origin::StateMask,
           "a full log evicts the oldest entry, not the newest");
}

void test_classifier() {
    World w({custom("A", kCustomA, 1), {"CC", kCustomB, kWarRoom, 0, {{kT, 0xB1, 0xBB, 1}}},
             {"GC", kCustomC, kWarRoom, kGauss, {{kT, 0xC1, 0xCC, 1}}}, {"W", kWarRoom, kGlobalMp, 0, {{kT, 0xD1, 0xDD, 1}}}});
    const auto cls = [&](u64 level, Origin o) { return w.session->classify({level, o, gs(99)}); };
    expect(cls(kArena, Origin::Parent) == FireClass::Inherit && cls(kArena, Origin::StateMask) == FireClass::Inherit, "parent and state-mask origins inherit");
    expect(cls(kGlobalMp, Origin::NetGame) == FireClass::Session, "netgame is session");
    expect(cls(kCustomA, Origin::Api) == FireClass::PlayMap && cls(kCustomA, Origin::None) == FireClass::PlayMap, "an installed custom map is play-map");
    expect(cls(kMenu, Origin::Untraced) == FireClass::Session && cls(kRoot, Origin::None) == FireClass::Session, "session roles by the table");
    expect(cls(kArena, Origin::Untraced) == FireClass::PlayStock && cls(kArena, Origin::None) == FireClass::PlayStock,
           "untraced and none go through the role table (play)");
    expect(cls(kSection01a, Origin::Api) == FireClass::Inherit && cls(kWarRoom, Origin::Api) == FireClass::Inherit,
           "sub-level and parent roles inherit; a Load-scoped replacement is not play-map");
    expect(cls(0x1234, Origin::Api) == FireClass::PlayStock, "an unknown hash is play-stock");
    w.fire(kCustomC, Origin::Api, 1);
    expect(cls(kGauss, Origin::Api) == FireClass::Inherit, "the clone source inherits while the clone plays (N4)");
    expect(cls(kWarRoom, Origin::Untraced) == FireClass::Inherit, "the play map's parent inherits by chain");
    expect(cls(kArena, Origin::Api) == FireClass::Inherit && cls(kCustomA, Origin::Api) == FireClass::Inherit,
           "a level that loads beside the play map is its sub level, the game's or another map's");
    expect(cls(kMenu, Origin::Api) == FireClass::Session, "a menu beside it is still a session level");
    w.session->on_unload(gs(1));
    expect(cls(kArena, Origin::Api) == FireClass::PlayStock, "after the play map's unload an unrelated play level plays");
}

void test_client_stock_custom_stock() {
    World w({custom("A", kCustomA, 1)});
    expect(!w.fire(kMenu, Origin::Api, 1).block && !w.live.load(), "boot: nothing live");
    w.fire(kGlobalMp, Origin::NetGame, 2);
    expect(!w.fire(kCustomA, Origin::Api, 3).block && w.session->play_map() == 0u, "A plays");
    const ml::LiveTable* a_table = w.live.load();
    expect(a_table && w.serve(kT, kK1) == 0xAA, "A's override is served");
    expect(w.fire(kWarRoom, Origin::Parent, 4).block == false && w.live.load() == a_table, "a parent load keeps A live");
    expect(w.fire(kCelebration, Origin::None, 5).block == false && w.live.load() == a_table, "a sub-level load keeps A live");
    expect(w.session->on_unload(gs(5)) == kCelebration && w.live.load() == a_table, "a sub-level unload leaves A live");
    expect(w.session->on_unload(gs(3)) == kCustomA && !w.live.load() && w.last_live() == "loader.live live=none",
           "A's unload withdraws it: live=none");
    expect(!w.fire(kArena, Origin::Api, 6).block, "stock after A with nothing resident continues");
    expect(!w.tables[0]->any_served(), "the released row's served bit is cleared by the sweep");
    w.session->on_unload(gs(6));
    expect(!w.fire(kCustomA, Origin::Api, 7).block && w.live.load() == a_table, "A again reuses its cached table");
    expect(w.probe.barriers == 3, "a barrier per play fire");
}

void test_server_conflicts() {
    {
        World w({custom("A", kCustomA, 1)});
        w.fire(kGlobalMp, Origin::NetGame, 1);
        w.fire(kCustomA, Origin::Api, 2);
        w.serve(kT, kK1);
        w.probe.resident.insert({kT, kK1});   // global_mp keeps the row
        w.fire(kInGame, Origin::Api, 3);
        expect(!w.live.load(), "a session fire withdraws the play map");
        const ml::Verdict v = w.fire(kArena, Origin::Api, 4);
        expect(v.block && v.info.kind == ml::BlockInfo::Kind::Conflict && v.info.played == "A" && !v.info.target_is_map &&
                   v.info.resident == 1 && v.info.sample.size() == 1 && v.info.sample[0] == std::pair(kT, kK1) &&
                   v.info.level_label == "mpl_arena_a",
               "server A -> 0x4D82 -> stock arena: block conflict naming A");
    }
    const auto a_then = [](MapSpec next, bool resident) {
        World w({custom("A", kCustomA, 1), std::move(next)});
        w.fire(kCustomA, Origin::Api, 1);
        w.serve(kT, kK1);
        if (resident) w.probe.resident.insert({kT, kK1});
        w.session->on_unload(gs(1));
        return w.fire(w.maps[1].manifest.level_hash, Origin::Api, 2);
    };
    expect(!a_then(custom("B", kCustomB, 1), true).block, "A -> B shipping identical K: continue (R1)");
    const ml::Verdict c = a_then(custom("C", kCustomC, 2), true);
    expect(c.block && c.info.played == "A" && c.info.target_is_map && c.info.level_label == "C", "A -> B shipping different K: block naming B");
    expect(a_then({"D", kCustomD, kGlobalMp, 0, {{kT, 0xD9, 0xDD, 1}}}, true).block, "A -> B not overriding K: block");
    expect(!a_then({"D", kCustomD, kGlobalMp, 0, {{kT, 0xD9, 0xDD, 1}}}, false).block, "A with nothing resident -> B: continue");

    World same({custom("A", kCustomA, 1)});
    same.fire(kCustomA, Origin::Api, 1);
    same.serve(kT, kK1);
    same.probe.resident.insert({kT, kK1});
    const ml::LiveTable* t = same.live.load();
    expect(!same.fire(kCustomA, Origin::Api, 2).block && same.live.load() == t && same.logged("loader.override.resident A 1"),
           "A -> A: continue, A stays published, its resident rows logged");
    same.session->on_unload(gs(2));
    same.session->on_unload(gs(1));
    expect(!same.fire(kCustomA, Origin::Api, 3).block, "A, unloaded, then A again: its own resident rows are expected");

    World unknown({custom("A", kCustomA, 1)});
    unknown.fire(kCustomA, Origin::Api, 1);
    unknown.serve(kT, kK1);
    unknown.probe.unknown.insert({kT, kK1});
    unknown.session->on_unload(gs(1));
    const ml::Verdict u = unknown.fire(kArena, Origin::Api, 2);
    expect(u.block && u.info.kind == ml::BlockInfo::Kind::Unknown && u.info.played == "A", "an unknown residency blocks as unknown");

    World script({custom("A", kCustomA, 1)});
    script.fire(kCustomA, Origin::Api, 1);
    script.session->note_script_served(0, 0x5C, L"cache\\a.dll");
    script.probe.modules.insert(L"cache\\a.dll");
    script.session->on_unload(gs(1));
    expect(script.fire(kArena, Origin::Api, 2).block, "a loaded override script blocks the next play level");
}

// D3: Play of an edited lobby section launches -level mpl_lobby_b2, which names no installed map, so
// nothing is pre-armed; the section's replacement must be live from b2's additive load of it.
void test_sublevel_under_host() {
    for (Origin o : {Origin::Api, Origin::Untraced, Origin::None, Origin::Parent, Origin::StateMask}) {
        const std::string origin = " (origin " + std::to_string(static_cast<int>(o)) + ")";
        World w({{"mpl_lobby_b_arena", kBArena, kGlobalMp, 0, {{kT, kK1, 0xAA, 1}}}});
        expect(!w.fire(kB2, Origin::Api, 1).block && w.serve(kT, kK1) == 0, "b2's own load serves nothing of b_arena's replacement" + origin);
        expect(!w.fire(kBArena, o, 2).block, "b2's load of b_arena continues" + origin);
        expect(w.serve(kT, kK1) == 0xAA && w.session->live_rank(0) != 0,
               "b2's additive load of b_arena serves the b_arena replacement" + origin);
        w.session->on_unload(gs(2));
        expect(w.serve(kT, kK1) == 0, "and withdraws it when b_arena's gamespace unloads" + origin);
    }
    World sibling({{"mpl_lobby_b_combat", kBCombat, kGlobalMp, 0, {{kT, kK1, 0xAA, 1}}}});
    sibling.fire(kB2, Origin::Api, 1);
    sibling.fire(kBArena, Origin::Untraced, 2);
    expect(sibling.serve(kT, kK1) == 0 && sibling.session->live_rank(0) == 0,
           "must-fail: rows keyed to the sibling b_combat are not picked up by b_arena's load");
}

void test_scoped_replacements() {
    {
        World w({{"W", kWarRoom, kGlobalMp, 0, {{kT, 0xD1, 0xDD, 7}}}});
        w.fire(kGauss, Origin::Api, 1);
        expect(!w.live.load(), "a stock combat alone has nothing live");
        w.fire(kWarRoom, Origin::Parent, 2);
        expect(w.serve(kT, 0xD1) == 0xDD, "W (war_room, Load) is live from its parent fire");
        w.probe.resident.insert({kT, 0xD1});
        w.session->on_unload(gs(2));
        expect(!w.live.load(), "W is withdrawn when its gamespace unloads");
        w.session->on_unload(gs(1));
        expect(!w.fire(kDyson, Origin::Api, 3).block, "W's resident key at a stock combat (war_room in chain): continue");
        const ml::Verdict v = w.fire(kArena, Origin::Api, 4);
        expect(v.block && v.info.played == "W", "W's resident key at a stock arena: block");
    }
    {
        // R7 / N2: a replacement of a play-role level is live, bound to that gamespace, when it loads as a parent.
        World w({{"CX", kCustomE, kGauss, 0, {{kT, 0xE1, 0xEE, 1}}}, {"RG", kGauss, kWarRoom, 0, {{kT, 0x61, 0x66, 1}}}});
        w.fire(kCustomE, Origin::Api, 1);
        w.fire(kGauss, Origin::Parent, 2);
        expect(w.serve(kT, 0xE1) == 0xEE && w.serve(kT, 0x61) == 0x66, "a play-role replacement loaded as a parent is live (R7)");
        w.session->on_unload(gs(2));
        expect(w.serve(kT, 0xE1) == 0xEE && w.serve(kT, 0x61) == 0, "and is withdrawn with that gamespace");
    }
    {
        World w({custom("A", kCustomA, 1, 0xAA), {"G", kGlobalMp, kRoot, 0, {{kT, kK1, 0x99, 9}, {kT, 0x92, 0x93, 9}}}});
        w.fire(kMenu, Origin::Api, 1);
        expect(w.serve(kT, kK1) == 0x99, "a global_mp replacement is live from the first merged fire (process scope)");
        w.fire(kCustomA, Origin::Api, 2);
        expect(w.serve(kT, kK1) == 0xAA && w.serve(kT, 0x92) == 0x93, "the play map wins an overlap in the merged table");
        w.probe.resident.insert({kT, kK1});
        w.session->on_unload(gs(2));
        expect(w.serve(kT, kK1) == 0x99, "A's unload leaves the process map live");
        const ml::Verdict v = w.fire(kArena, Origin::Api, 3);
        expect(v.block && v.info.played == "A", "stock after that play map expects the process map's bytes");
        expect(w.tables[1]->served(1).load() == 1, "the process map is never swept: its released row stays served");
    }
}

void test_prearm_and_failed_adds() {
    {
        World w({custom("A", kCustomA, 1)}, 0);
        w.fire(kMenu, Origin::Api, 1);
        expect(w.serve(kT, kK1) == 0xAA, "-level A: live from the first merged fire");
        w.fire(kGlobalMp, Origin::NetGame, 2);
        expect(w.serve(kT, kK1) == 0xAA, "a session fire inside the pre-arm window keeps it");
        const ml::LiveTable* t = w.live.load();
        expect(!w.fire(kCustomA, Origin::Api, 3).block && w.live.load() == t, "its own play fire continues (M -> M)");
        w.fire(kInGame, Origin::Api, 4);
        expect(!w.live.load(), "after the window a session fire withdraws it");
    }
    {
        World w({custom("A", kCustomA, 1)}, 0, false);
        w.session->on_adds_merged(0, false);
        w.fire(kMenu, Origin::Api, 1);
        expect(!w.fire(kCustomA, Origin::Api, 2).block && !w.live.load() && !w.session->play_map(),
               "a map whose adds did not merge is never live");
        expect(w.logged("loader.session A not live: its package did not mount"), "and says so");
    }
}

void test_reused_gamespace() {
    World w({{"W", kWarRoom, kGlobalMp, 0, {{kT, 0xD1, 0xDD, 1}}}});
    w.fire(kWarRoom, Origin::Parent, 1);
    expect(w.serve(kT, 0xD1) == 0xDD, "W bound to gs 1");
    w.begin(kCelebration, Origin::StateMask, 1);
    expect(!w.live.load(), "a new load on the same gamespace drops its previous binding (F14c)");
    expect(w.session->on_unload(gs(1)) == kWarRoom, "the in-progress unload is ignored and names the previous level for OriginLog::drop");
    w.session->on_fire_done(gs(1), w.probe);
    expect(w.session->on_unload(gs(1)) == kCelebration, "after the fire, an unload returns the current level");
    expect(w.session->on_unload(gs(1)) == 0, "an unknown gamespace returns 0");
}

void test_json_registry() {
    const auto run = [](bool entry_before, bool entry_gone) {
        World w({{"A", kCustomA, kGlobalMp, 0, {{kJson, kArenaSettings, 0xAB, 1}}}});
        if (entry_before) w.probe.json.insert(kArenaSettings);
        w.begin(kCustomA, Origin::Api, 1);
        w.serve(kJson, kArenaSettings);
        w.probe.json.insert(kArenaSettings);
        w.session->on_fire_done(gs(1), w.probe);
        w.session->on_unload(gs(1));
        const bool gauss = w.fire(kGauss, Origin::Api, 2).block;
        w.session->on_unload(gs(2));
        if (entry_gone) w.probe.json.erase(kArenaSettings);
        const bool arena = w.fire(kArena, Origin::Api, 3).block;
        return std::tuple(gauss, arena, w.logged("loader.override.registered A"), w.tables[0]->any_served());
    };
    const auto [gauss, arena, registered, served] = run(false, false);
    expect(registered, "a key this load registered from served bytes is recorded (N1b)");
    expect(!gauss, "a registry-held key not read by the incoming chain: continue (N1)");
    expect(arena, "a registry-held key read by the incoming level: block");
    const auto [g2, a2, r2, s2] = run(false, true);
    expect(!a2 && !s2, "the registry entry gone: released and cleared");
    const auto [g3, a3, r3, s3] = run(true, false);
    expect(!r3 && !a3, "an entry that existed before the fire was a stock registrant: never a conflict");
    (void)g2, (void)r2, (void)g3, (void)s3, (void)served;
}

void test_disable() {
    World w({custom("A", kCustomA, 1)});
    w.fire(kCustomA, Origin::Api, 1);
    w.serve(kT, kK1);
    w.session->disable();
    expect(!w.live.load(), "disable publishes nothing");
    expect(!w.session->disabled_fire_check(kGlobalMp) && !w.session->disabled_fire_check(kCelebration),
           "own ancestors and sub-levels do not block while disabled");
    const auto b = w.session->disabled_fire_check(kArena);
    expect(b && b->kind == ml::BlockInfo::Kind::Unknown && b->played == "A", "a stock play level blocks while tainted");
    expect(!w.fire(kArena, Origin::Api, 2).block && !w.live.load(), "a disabled session never republishes");

    World clean({custom("A", kCustomA, 1)});
    clean.fire(kCustomA, Origin::Api, 1);
    clean.session->disable();
    expect(!clean.session->disabled_fire_check(kArena), "untainted: no block");
}

// Design 12.1 5b: an exclusive holder of the engine lock that read the old table finishes its lookup,
// served store and resident insert before the sweep looks.
bool race_blocks(bool barrier_works) {
    World w({custom("A", kCustomA, 1)});
    std::shared_mutex engine;
    w.probe.engine_lock = &engine;
    w.probe.barrier_works = barrier_works;
    w.fire(kCustomA, Origin::Api, 1);
    w.session->on_unload(gs(1));
    w.fire(kCustomA, Origin::Api, 2);   // A live again, nothing served yet
    std::atomic<bool> entered{false};
    std::thread holder([&] {
        engine.lock();
        const ml::LiveTable* old = w.live.load(std::memory_order_acquire);
        entered = true;
        while (w.live.load(std::memory_order_acquire) == old) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        old->redirect(kT, kK1);
        w.probe.resident.insert({kT, kK1});
        engine.unlock();
    });
    while (!entered) std::this_thread::yield();
    w.session->on_unload(gs(2));   // withdraw A (publishes null); the holder may now proceed
    const bool blocked = w.fire(kArena, Origin::Api, 3).block;
    holder.join();
    return blocked;
}

void test_race() {
    expect(race_blocks(true), "a lookup that read the old table is waited out and its row blocks");
    expect(!race_blocks(false), "without the barrier the same interleaving is missed (the check can fail)");
}

void test_concurrent_readers() {
    World w({custom("A", kCustomA, 1, 0xA0), custom("B", kCustomB, 1, 0xB0), {"W", kWarRoom, kGlobalMp, 0, {{kT, kK1, 0xD0, 1}, {kT, 0xD1, 0xDD, 1}}}});
    std::atomic<bool> stop{false};
    std::atomic<long> reads{0}, bad{0};
    std::atomic<int>  started{0};   // readers that have read a published table at least once
    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&] {
            bool counted = false;
            while (!stop.load(std::memory_order_relaxed)) {
                const ml::LiveTable* t = w.live.load(std::memory_order_acquire);
                if (!t) continue;
                if (!counted) {
                    counted = true;
                    ++started;
                }
                const u64 a = t->redirect(kT, kK1);
                const u64 d = t->redirect(kT, 0xD1);
                if ((a != 0xA0 && a != 0xB0 && a != 0xD0) || (d != 0 && d != 0xDD) || t->redirect(kT, 0x7777) != 0) ++bad;
                ++reads;
            }
        });
    }
    std::set<const ml::LiveTable*> tables;
    bool blocked = false;
    for (int i = 0; i < 2000; ++i) {
        const u64 map = i % 2 ? kCustomA : kCustomB;
        blocked |= w.fire(map, Origin::Api, 1).block;
        tables.insert(w.live.load());
        // Start latch: under load the readers may get no slice before the loop ends, so the first
        // published table stays up until each of them has read it.
        if (i == 0 && w.live.load() != nullptr) {
            while (started.load() < 3) std::this_thread::yield();
        }
        blocked |= w.fire(kWarRoom, Origin::Parent, 2).block;
        tables.insert(w.live.load());
        w.session->on_unload(gs(2));
        w.session->on_unload(gs(1));
        blocked |= w.fire(kArena, Origin::Api, 3).block;
        w.fire(kWarRoom, Origin::Untraced, 4);
        tables.insert(w.live.load());
        w.session->on_unload(gs(4));
        w.session->on_unload(gs(3));
    }
    stop = true;
    for (auto& t : readers) t.join();
    expect(!blocked, "8000 transitions with nothing resident never block");
    expect(bad == 0, "every concurrent read saw a whole published table (" + std::to_string(bad.load()) + " bad of " +
                         std::to_string(reads.load()) + ")");
    expect(started == 3 && reads >= 3, "every reader read a published table (" + std::to_string(started.load()) +
                                            " started)");
    expect(tables.size() == 5, "five distinct live sets, each built once and reused (got " + std::to_string(tables.size()) + ")");
    std::printf("[%ld concurrent reads, %ld torn] ", reads.load(), bad.load());
}

std::uint32_t __fastcall null_original(void*, u64, u64 name, u64, u64, void*, u64, void*) {
    return static_cast<std::uint32_t>(name);
}

void test_no_map_live_path() {
    World w({custom("A", kCustomA, 1), {"W", kWarRoom, kGlobalMp, 0, {{kT, 0xD1, 0xDD, 1}}}});
    w.fire(kMenu, Origin::Api, 1);
    w.fire(kGlobalMp, Origin::NetGame, 2);
    w.fire(kArena, Origin::Api, 3);
    w.fire(kInGame, Origin::Api, 4);
    expect(!w.live.load(), "installed maps that are not live publish null");
    constexpr int kCalls = 1000000;
    std::vector<double> runs;
    runs.reserve(5);
    volatile std::uint32_t sink = 0;
    const std::size_t before = host_allocation_count();
    for (int r = 0; r < 5; ++r) {
        std::uint32_t acc = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kCalls; ++i) acc += ml::redirected_lookup(w.live, null_original, nullptr, kT, static_cast<u64>(i), 0, 0, nullptr, 0, nullptr);
        runs.push_back(std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / kCalls);
        sink = sink + acc;
    }
    const std::size_t allocated = host_allocation_count() - before;
    expect(allocated == 0, "the no-map-live path allocates nothing (got " + std::to_string(allocated) + ")");
    std::sort(runs.begin(), runs.end());
    std::printf("[no map live %.2f ns] ", runs[2]);
#ifdef NDEBUG
    expect(runs[2] <= 10.0, "no map live: <= 10 ns per call");
#endif
}

// L1 (R2-2): keyed lines come from the session's scans, once per row, never from the lookup detour.
std::size_t count_lines(const World& w, std::string_view needle) {
    return static_cast<std::size_t>(std::count_if(w.lines.begin(), w.lines.end(),
                                                  [&](const std::string& l) { return l.find(needle) != std::string::npos; }));
}

void test_keyed_served_log() {
    constexpr u64 kK2 = 0xA2, kK3 = 0xA3;
    World w({{"A", kCustomA, kGlobalMp, 0, {{kT, kK1, 0xAA, 1}, {kT, kK2, 0xAB, 1}, {kT, kK3, 0xAC, 1}}}});
    w.fire(kCustomA, Origin::Api, 1);
    expect(w.serve(kT, kK1) == 0xAA, "K1 served");
    expect(w.serve(kT, kK1) == 0xAA, "K1 served twice");
    expect(count_lines(w, "loader.override.served") == 0, "the detour logs nothing: no line before a scan");
    w.probe.resident.insert({kT, kK1});
    w.probe.resident.insert({kT, kK2});   // resident, never served: late
    w.fire(kCustomA, Origin::Api, 2);     // A -> A: the sweep scans the live map
    w.fire(kCustomA, Origin::Api, 3);     // second scan
    expect(count_lines(w, "loader.override.served A ") == 1 &&
               w.logged("key=0x00000000000000A1 alias=0x00000000000000AA"),
           "a served row gives exactly one served line across two scans");
    expect(count_lines(w, "loader.override.late_key A") == 1 && w.logged("key=0x00000000000000A2"),
           "a late row gives exactly one late_key line");
    expect(!w.logged("key=0x00000000000000A3"), "control: a row neither served nor resident gets no line");
}

}  // namespace


SessionTally test_d2c_session() {
    g_tally = {};
    test_roles_table();
    test_origin_log();
    test_classifier();
    test_client_stock_custom_stock();
    test_server_conflicts();
    test_scoped_replacements();
    test_sublevel_under_host();
    test_prearm_and_failed_adds();
    test_reused_gamespace();
    test_json_registry();
    test_disable();
    test_race();
    test_concurrent_readers();
    test_no_map_live_path();
    test_keyed_served_log();
    return g_tally;
}
