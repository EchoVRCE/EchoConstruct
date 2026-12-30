#include "component_suggestions.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <imgui.h>

#include <echo/codecs/emitters.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/app_jobs.hpp>
#include <ui/inspect.hpp>
#include <ui/views.hpp>

#include "object_templates.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "viewport_tools.hpp"

#include <ui/screen_kinds.hpp>

namespace echo::shell {
namespace {

constexpr u32 kRequiredPercent = 90;
constexpr u32 kOftenPercent = 50;
constexpr u32 kMinStockActors = 5;   // below this a share says nothing about the type
constexpr int kMaxShownRows = 8;
constexpr int kCacheFormat = 2;

struct CuratedKind {
    std::string_view type_name;
    std::string_view description;
    std::string_view why_not_alone{};
};

// Priority order: the first of these an object carries names its kind.
constexpr CuratedKind kCuratedKinds[] = {
    {"CR15SpawnPointCR", "Where players appear when they join or respawn."},
    {"CR15FlagBaseCR", "A team's goal: a score counts when the disc goes through it."},
    {"CR15FrisbeeCR", "The disc players throw, pass and score with."},
    {"CR15NetCaptureVolumeCR", "A zone a team scores by holding."},
    {"CR15NetPayloadCR", "The payload cart teams push along its track."},
    {"CR15NetTrackMoverCR", "Moves the payload cart along its track points."},
    {"CR15TrackPointCR", "One point on a payload track."},
    {"CR15FlagCR", "A flag players pick up and carry."},
    {"CR15KillVolCR", "Kills players who enter it, such as the space below the arena."},
    {"CCheckpointCR", "A checkpoint players pass through."},
    {"CR15ButtonInteractCR", "A button players press to set off events."},
    {"CSharedCanvasUICR", "A screen every player sees the same way."},
    {"CCanvasUICR", "A screen that shows a UI page."},
    // Stock has 120 guns in one pool that arms players as they join. None can be picked up.
    {"CR15NetGunCR", "A gun a player holds in a combat match.",
     "A gun placed by itself does nothing in an arena match as far as we know."},
    {"CR15NetAutoTargetCR", "A turret that aims and fires on its own."},
    {"CR15PlatformCR", "A platform that moves along a path."},
    {"CPlatformCR", "A platform that moves along a path."},
    {"CR15NetSpectatorCameraCR", "A camera position spectators watch from."},
    {"CEventCR", "A volume that sends events when players enter or leave it."},
    {"CR15TriggerCR", "The buttons in a player's hands that set off grenades in a combat match.",
     "A hand trigger does nothing in an arena match as far as we know. For a place that notices players, use Trigger zone."},
    {"CR15SyncGrabCR", "An object players can grab, kept in step for everyone."},
    {"CR15NetPhysicsCR", "An object that moves with physics, kept in step for everyone."},
    {"CScriptCR", "Runs a script."},
    {"CSoundCR", "Plays a sound from this spot."},
    {"CAmbientSoundCR", "Plays background sound around this spot."},
    {"CParticleEffectCR", "Plays a particle effect, such as sparks or smoke."},
    {"CDecalCR", "Projects a decal onto nearby surfaces."},
    {"CStaticInstanceModelCR", "A prop: a mesh placed in the level."},
    {"CInstanceModelCR", "A mesh drawn as one of many copies."},
    {"CModelCR", "A mesh that can move or animate."},
};

// Bodies that move when touched or hit. Census-only: never a kind, checked only for net physics.
constexpr std::string_view kMotionKinds[] = {"CR15TouchInteractCR", "CR15BounceCR"};
constexpr std::string_view kNetPhysicsType = "CR15NetPhysicsCR";

// Ranks leave room after each curated row: the screen kinds kCuratedKinds does not list follow the canvas.
constexpr std::size_t kRankStep = 16;
constexpr std::size_t kNotCurated = std::size(kCuratedKinds) * kRankStep;
static_assert(kRankStep > 1 + 9, "every screen kind needs its own rank after the canvas");

const ui::ScreenKind* screen_kind_of(u64 system) {
    const ui::inspect::ComponentEditor* editor = ui::inspect::editor_for(static_cast<CsNameHash>(system));
    return editor != nullptr ? ui::screen_kind_for(editor->type_name) : nullptr;
}

std::size_t screen_rank(const ui::ScreenKind& screen) {
    std::size_t canvas_row = 0;
    while (canvas_row < std::size(kCuratedKinds) && kCuratedKinds[canvas_row].type_name != "CCanvasUICR") ++canvas_row;
    const std::span<const ui::ScreenKind> screens = ui::screen_kinds();
    return canvas_row * kRankStep + 1 + static_cast<std::size_t>(&screen - screens.data());
}

// One makeup of stock objects: the same components, and a model or not.
struct StockSet {
    std::vector<u64> systems;   // sorted, no repeats
    bool             mesh{};
    u32              count{};
    std::string      level;     // where the first one was seen
    u64              nodeid{};
};

struct SetTally {
    std::vector<StockSet>                             sets;
    std::unordered_map<u64, std::vector<std::size_t>> by_hash;   // full compare on lookup, so collisions only cost time
};

struct PairCounts {
    std::unordered_map<u64, u32>                          carriers;   // system -> stock actors with it
    std::unordered_map<u64, std::unordered_map<u64, u32>> together;   // system -> other system -> actors with both
};

struct Outcome {
    std::vector<StockSet> sets;
    std::size_t           levels{};
    std::size_t           failed{};
};

struct Companion {
    u64 system{};
    u32 percent{};   // floor, so 89.6% reads 89 and is not "required"
};

struct Suggestion {
    u64                system{};
    u64                because{};
    u32                percent{};
    const std::string* name{};
    const std::string* because_name{};
};

struct Task {
    std::atomic<bool>    cancel{false};
    std::future<Outcome> running;
    void stop() {
        cancel = true;
        if (running.valid()) running.wait();
    }
    ~Task() { stop(); }
};

struct State {
    std::filesystem::path corpus;
    std::size_t           level_count{};
    bool                  started{};
    bool                  ready{};
    std::string           unavailable;
    u64                   generation{};
    std::unordered_map<u64, std::vector<Companion>> companions;   // share >= kOftenPercent, addable systems only
    std::unordered_map<u64, std::string>            names;
    std::vector<ObjectKind>                         kinds;
    std::vector<ui::CensusKind>                     check_kinds;
    std::vector<MotionShare>                        motion;
    std::unordered_map<u64, std::size_t>            ranks;      // curated system -> its rank: kCuratedKinds row times kRankStep
    std::unordered_map<u64, u32>                    carriers;   // system -> stock actors with it
    CoverageCensus                                  coverage;
    std::set<std::pair<bool, std::vector<u64>>>     shipped;    // every makeup the game has: a model or not, and its systems

    ActorId                cached_actor{};
    u64                     cached_revision{};
    u64                     cached_generation{~u64{0}};
    std::size_t             cached_components{};
    std::vector<u64>        actor_systems;
    std::vector<Suggestion> rows;   // highest share first
    std::size_t             required{};
    std::string             warning;
};

Task        g_task;
State       g_state;
std::string g_mutant;

// census_selftest's arm reproducing the rules before REQCENSUS: kinds of under kMinStockActors stock objects are
// dropped, and so is a makeup whose every component is that rare.
bool old_rule() { return g_mutant == "old-rule"; }

// The system naming the kind of an object carrying `systems` (sorted): its best-ranked curated component, else the
// component the fewest stock objects carry, one on at least kMinStockActors when it has any.
std::optional<u64> kind_signature(const State& st, std::span<const u64> systems) {
    std::optional<u64> best;
    std::size_t        best_rank = kNotCurated;
    for (const u64 system : systems) {
        const auto rank = st.ranks.find(system);
        if (rank != st.ranks.end() && rank->second < best_rank) {
            best = system;
            best_rank = rank->second;
        }
    }
    if (best) return best;
    std::optional<u64> rarest;
    u32                fewest = UINT32_MAX, fewest_rare = UINT32_MAX;
    for (const u64 system : systems) {
        const auto found = st.carriers.find(system);
        if (found == st.carriers.end()) continue;
        const u32 carriers = found->second;
        if (carriers < kMinStockActors) {
            if (carriers < fewest_rare || (carriers == fewest_rare && system < *rarest)) {
                rarest = system;
                fewest_rare = carriers;
            }
        } else if (carriers < fewest || (carriers == fewest && system < *best)) {
            best = system;
            fewest = carriers;
        }
    }
    return best || old_rule() ? best : rarest;
}

std::string header_line(u64 key) {
    char line[64];
    std::snprintf(line, sizeof line, "echo-component-sets\t%d\t%016llx", kCacheFormat, static_cast<unsigned long long>(key));
    return line;
}

bool parse_number(std::string_view text, u64& out, int base) {
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), out, base);
    return ec == std::errc{} && end == text.data() + text.size();
}

bool parse_set(std::string_view line, StockSet& set) {
    std::string_view fields[6];
    std::size_t      count = 0;
    while (count < 6) {
        const std::size_t tab = line.find('\t');
        fields[count++] = line.substr(0, tab);
        if (tab == std::string_view::npos) break;
        line.remove_prefix(tab + 1);
    }
    u64 n = 0, mesh = 0;
    if (count != 6 || fields[0] != "s" || !parse_number(fields[1], n, 10) || !parse_number(fields[2], mesh, 10) ||
        !parse_number(fields[3], set.nodeid, 16) || fields[4].empty() || fields[5].empty()) {
        return false;
    }
    set.count = static_cast<u32>(n);
    set.mesh = mesh != 0;
    set.level = std::string(fields[4]);
    for (std::string_view rest = fields[5]; !rest.empty();) {
        const std::size_t comma = rest.find(',');
        u64 system = 0;
        if (!parse_number(rest.substr(0, comma), system, 16)) return false;
        set.systems.push_back(system);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
    }
    return std::is_sorted(set.systems.begin(), set.systems.end());
}

bool read_cache(const std::filesystem::path& file, u64 key, std::vector<StockSet>& sets) {
    std::ifstream in(file, std::ios::binary);
    std::string   line;
    if (!in || !std::getline(in, line) || line != header_line(key)) return false;
    while (std::getline(in, line)) {
        StockSet set;
        if (!parse_set(line, set)) {
            sets.clear();
            return false;
        }
        sets.push_back(std::move(set));
    }
    return !sets.empty();
}

void write_cache(const std::filesystem::path& file, u64 key, const std::vector<StockSet>& sets) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::filesystem::path partial = file;
    partial += ".partial";
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out << header_line(key) << '\n';
        char field[48];
        for (const StockSet& set : sets) {
            std::snprintf(field, sizeof field, "s\t%u\t%d\t%016llx\t", set.count, set.mesh ? 1 : 0,
                          static_cast<unsigned long long>(set.nodeid));
            out << field << set.level << '\t';
            for (std::size_t i = 0; i < set.systems.size(); ++i) {
                std::snprintf(field, sizeof field, i == 0 ? "%016llx" : ",%016llx", static_cast<unsigned long long>(set.systems[i]));
                out << field;
            }
            out << '\n';
        }
        if (!out) {
            out.close();
            std::filesystem::remove(partial, ec);
            return;
        }
    }
    std::filesystem::rename(partial, file, ec);
    if (ec) std::filesystem::remove(partial, ec);
}

u64 set_hash(const std::vector<u64>& systems, bool mesh) {
    u64 h = mesh ? 0x9e3779b97f4a7c15ull : 0xcbf29ce484222325ull;
    for (const u64 system : systems) h = (h ^ system) * 0x100000001b3ull + 0x7f4a7c15ull;
    return h;
}

void count_level(const model::Document& doc, const std::string& level, SetTally& tally) {
    std::vector<u64> systems;
    for (const model::Actor& actor : doc.actors) {
        systems.clear();
        for (const model::ComponentInstance& c : actor.components) systems.push_back(static_cast<u64>(c.system));
        if (systems.empty()) continue;
        std::sort(systems.begin(), systems.end());
        systems.erase(std::unique(systems.begin(), systems.end()), systems.end());
        const bool                mesh = ui::actor_model_asset(actor) != 0;
        std::vector<std::size_t>& bucket = tally.by_hash[set_hash(systems, mesh)];
        const auto same = std::find_if(bucket.begin(), bucket.end(), [&](std::size_t i) {
            return tally.sets[i].mesh == mesh && tally.sets[i].systems == systems;
        });
        if (same != bucket.end()) {
            ++tally.sets[*same].count;
            continue;
        }
        bucket.push_back(tally.sets.size());
        tally.sets.push_back({systems, mesh, 1, level, static_cast<u64>(actor.nodeid)});
    }
}

Outcome count_stock_levels(const std::filesystem::path& corpus, const std::vector<std::string>& levels,
                           const std::filesystem::path& cache_file, const std::atomic<bool>& cancel) {
    Outcome   out;
    const u64 key = importers::palette_cache_key(corpus, levels, importers::running_build_identity());
    if (read_cache(cache_file, key, out.sets)) {
        out.levels = levels.size();
        return out;
    }
    SetTally tally;
    for (const std::string& level : levels) {
        if (cancel) return {};
        Result<std::unique_ptr<importers::LoadedLevel>> loaded = importers::import_level_document(corpus, level, false);
        if (!loaded.has_value() || !loaded.value()) {
            ++out.failed;
            continue;
        }
        ++out.levels;
        count_level(loaded.value()->doc, level, tally);
    }
    out.sets = std::move(tally.sets);
    // A level that failed to read is retried next start rather than cached as absent.
    if (out.failed == 0 && out.levels > 0) write_cache(cache_file, key, out.sets);
    return out;
}

PairCounts pair_counts(const std::vector<StockSet>& sets) {
    PairCounts counts;
    for (const StockSet& set : sets) {
        for (const u64 a : set.systems) {
            counts.carriers[a] += set.count;
            std::unordered_map<u64, u32>& row = counts.together[a];
            for (const u64 b : set.systems) {
                if (b != a) row[b] += set.count;
            }
        }
    }
    return counts;
}

std::string display_name(u64 system) {
    if (const ui::inspect::ComponentEditor* editor = ui::inspect::editor_for(static_cast<CsNameHash>(system))) {
        return std::string(editor->title);
    }
    model::ComponentInstance probe;
    probe.system = static_cast<CsNameHash>(system);
    return ui::component_display_name(probe);
}

const std::string& name_of(State& st, u64 system) {
    auto it = st.names.find(system);
    if (it == st.names.end()) it = st.names.emplace(system, display_name(system)).first;
    return it->second;
}

std::string kind_summary(const ObjectKind& kind) {
    std::string text = "Required: ";
    for (std::size_t i = 0; i < kind.required.size(); ++i) {
        if (i > 0) text += ", ";
        text += kind.required[i].name;
    }
    text += ".";
    if (!kind.typical.empty()) {
        text += " Usually also: ";
        for (std::size_t i = 0; i < kind.typical.size(); ++i) {
            if (i > 0) text += ", ";
            text += kind.typical[i].name + " (" + std::to_string(kind.typical[i].percent) + "%)";
        }
        text += ".";
    }
    text += " Seen on " + std::to_string(kind.stock_count) + " stock objects; the new object copies the values of one in " +
            kind.example_level + ".";
    return text;
}

std::vector<ObjectKind> derive_kinds(State& st, const std::vector<StockSet>& sets, const PairCounts& counts,
                                     const std::unordered_set<u64>& addable) {
    st.ranks.clear();
    for (const auto& [system, carriers] : counts.carriers) {
        const ui::inspect::ComponentEditor* editor = ui::inspect::editor_for(static_cast<CsNameHash>(system));
        if (editor == nullptr) continue;
        for (std::size_t i = 0; i < std::size(kCuratedKinds); ++i) {
            if (kCuratedKinds[i].type_name == editor->type_name) {
                st.ranks.emplace(system, i * kRankStep);
                break;
            }
        }
        if (const ui::ScreenKind* screen = ui::screen_kind_for(editor->type_name); screen != nullptr) {
            st.ranks.emplace(system, screen_rank(*screen));
        }
    }
    const auto rank_of = [&](u64 system) {
        const auto found = st.ranks.find(system);
        return found == st.ranks.end() ? kNotCurated : found->second;
    };
    const auto signature = [&](const StockSet& set) { return kind_signature(st, set.systems); };

    struct Tally {
        u32                             members{};
        std::unordered_map<u64, u32>    with;
        std::vector<const StockSet*>    sets;
    };
    std::unordered_map<u64, Tally> tallies;
    for (const StockSet& set : sets) {
        const std::optional<u64> kind = signature(set);
        if (!kind) continue;
        Tally& tally = tallies[*kind];
        tally.members += set.count;
        for (const u64 system : set.systems) tally.with[system] += set.count;
        tally.sets.push_back(&set);
    }

    const u64  script = static_cast<u64>(codecs::system_of_type("CScriptCRWin10"));
    const auto by_share = [](const ComponentNeed& a, const ComponentNeed& b) {
        return a.percent != b.percent ? a.percent > b.percent : a.name < b.name;
    };
    std::vector<ObjectKind> kinds;
    for (const auto& [system, tally] : tallies) {
        // A kind of one or two stock objects is still placeable (the settings screens have no more): its template
        // copies one of them, which is what copying by hand would do.
        if (old_rule() && tally.members < kMinStockActors && screen_kind_of(system) == nullptr) continue;
        ObjectKind kind;
        kind.system = static_cast<CsNameHash>(system);
        kind.name = name_of(st, system);
        kind.stock_count = tally.members;
        for (const auto& [other, with] : tally.with) {
            const u32 percent = static_cast<u32>(u64{with} * 100 / tally.members);
            if (percent < kOftenPercent) continue;
            ComponentNeed need{static_cast<CsNameHash>(other), name_of(st, other), percent, addable.contains(other)};
            // A script is one object's own work (the disc's rules, a toy's sounds), so no kind lacks something without one.
            const bool required = percent >= kRequiredPercent && (other == system || other != script);
            (required ? kind.required : kind.typical).push_back(std::move(need));
        }
        std::sort(kind.required.begin(), kind.required.end(), by_share);
        std::sort(kind.typical.begin(), kind.typical.end(), by_share);

        const auto carries_required = [&](const StockSet& set) {
            return std::all_of(kind.required.begin(), kind.required.end(), [&](const ComponentNeed& need) {
                return std::binary_search(set.systems.begin(), set.systems.end(), static_cast<u64>(need.system));
            });
        };
        const auto better = [](const StockSet* a, const StockSet* b) {
            if (b == nullptr) return true;
            if (a->count != b->count) return a->count > b->count;
            return std::tie(a->level, a->nodeid) < std::tie(b->level, b->nodeid);
        };
        const StockSet* example = nullptr;
        for (const StockSet* set : tally.sets) {
            if (carries_required(*set) && better(set, example)) example = set;
        }
        // No single makeup carries every required component: the commonest one, and Make this object a fills the rest.
        if (example == nullptr) {
            for (const StockSet* set : tally.sets) {
                if (better(set, example)) example = set;
            }
        }
        kind.needs_mesh = example->mesh;
        kind.example_level = example->level;
        kind.example_nodeid = example->nodeid;
        const std::size_t rank = rank_of(system);
        const ui::ScreenKind* screen = screen_kind_of(system);
        kind.description = rank < kNotCurated && rank % kRankStep == 0
                               ? std::string(kCuratedKinds[rank / kRankStep].description)
                           : screen != nullptr
                               ? std::string(screen->description)
                               : "Stock objects built around " + kind.name + " (" + std::to_string(kind.stock_count) +
                                     " in the stock levels).";
        if (rank < kNotCurated && rank % kRankStep == 0) kind.why_not_alone = kCuratedKinds[rank / kRankStep].why_not_alone;
        kind.summary = kind_summary(kind);
        kind.curated = rank < kNotCurated;
        kinds.push_back(std::move(kind));
    }
    std::sort(kinds.begin(), kinds.end(), [&](const ObjectKind& a, const ObjectKind& b) {
        const std::size_t ra = rank_of(static_cast<u64>(a.system)), rb = rank_of(static_cast<u64>(b.system));
        if (ra != rb) return ra < rb;
        if (a.stock_count != b.stock_count) return a.stock_count > b.stock_count;
        return a.name < b.name;
    });
    return kinds;
}

bool networked_system(CsNameHash system) {
    if (const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(system)) {
        return ui::networked_component_type(emitter->type_name);
    }
    const ui::inspect::ComponentEditor* editor = ui::inspect::editor_for(system);
    return editor != nullptr && ui::networked_component_type(editor->type_name);
}

std::string lowercase(std::string text) {
    for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

// Only curated kinds: past them a kind is its rarest component, and checking an object against that guess would
// ask ordinary props for a kind's parts.
void derive_checks(State& st, const PairCounts& counts, const std::unordered_set<u64>& addable) {
    for (const ObjectKind& kind : st.kinds) {
        if (!kind.curated) break;
        ui::CensusKind& check = st.check_kinds.emplace_back();
        check.system = kind.system;
        check.name = lowercase(kind.name);
        check.networked = networked_system(kind.system);
        for (const ComponentNeed& need : kind.required) {
            if (!need.addable) continue;
            check.required.push_back(need.system);
            check.names.push_back(need.name);
        }
    }
    const u64 net_physics = static_cast<u64>(codecs::system_of_type(kNetPhysicsType));
    for (const std::string_view type : kMotionKinds) {
        const u64 system = static_cast<u64>(codecs::system_of_type(type));
        if (system == 0) continue;
        const auto carriers = counts.carriers.find(system);
        if (carriers == counts.carriers.end()) {
            st.motion.push_back({static_cast<CsNameHash>(system), name_of(st, system), 0, 0});
            continue;
        }
        u32 with = 0;
        if (const auto row = counts.together.find(system); row != counts.together.end()) {
            if (const auto both = row->second.find(net_physics); both != row->second.end()) with = both->second;
        }
        const u32 percent = static_cast<u32>(u64{with} * 100 / carriers->second);
        st.motion.push_back({static_cast<CsNameHash>(system), name_of(st, system), carriers->second, percent});
        if (net_physics == 0 || !addable.contains(net_physics)) continue;
        if (carriers->second < kMinStockActors || percent < kRequiredPercent) continue;
        st.check_kinds.push_back({static_cast<CsNameHash>(system), lowercase(name_of(st, system)),
                                  {static_cast<CsNameHash>(net_physics)}, {name_of(st, net_physics)}, true});
    }
}

// Add Component's rows for an object carrying `systems` (sorted): each component's companions, then its kind's
// required components, so Add all required fills what the kind's Issues row names.
std::vector<Suggestion> suggestion_rows(const State& st, std::span<const u64> systems) {
    std::vector<Suggestion> rows;
    const auto offer = [&](u64 system, u64 because, u32 percent) {
        if (std::binary_search(systems.begin(), systems.end(), system)) return;
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const Suggestion& r) { return r.system == system; });
        if (row == rows.end()) {
            rows.push_back({system, because, percent});
        } else if (percent > row->percent) {
            row->percent = percent;
            row->because = because;
        }
    };
    for (const u64 system : systems) {
        const auto found = st.companions.find(system);
        if (found == st.companions.end()) continue;
        for (const Companion& c : found->second) offer(c.system, system, c.percent);
    }
    if (old_rule()) return rows;
    const std::optional<u64> kind = kind_signature(st, systems);
    const auto own = kind ? std::ranges::find_if(st.kinds, [&](const ObjectKind& k) { return static_cast<u64>(k.system) == *kind; })
                          : st.kinds.end();
    if (own == st.kinds.end()) return rows;
    for (const ComponentNeed& need : own->required) {
        if (need.addable) offer(static_cast<u64>(need.system), *kind, need.percent);
    }
    return rows;
}

CoverageCensus derive_coverage(const State& st, const std::vector<StockSet>& sets) {
    CoverageCensus out;
    std::unordered_map<u64, std::size_t> row_of;
    const CsNameHash static_model = codecs::static_instance_system();
    u32 stock_objects = 0;
    for (const StockSet& set : sets) stock_objects += set.count;
    const auto universal = [&](CsNameHash system) {
        const auto found = st.carriers.find(static_cast<u64>(system));
        return found != st.carriers.end() && found->second == stock_objects;
    };
    for (const ObjectKind& kind : st.kinds) {
        row_of.emplace(static_cast<u64>(kind.system), out.kinds.size());
        KindCoverage& row = out.kinds.emplace_back();
        row.system = kind.system;
        row.name = kind.name;
        row.stock_objects = kind.stock_count;
        const bool draws_static = std::ranges::any_of(kind.required, [&](const ComponentNeed& need) { return need.system == static_model; });
        row.model_template = kind.needs_mesh && draws_static;
        row.stock_only = kind.needs_mesh && !draws_static;
        const u64                     own[] = {static_cast<u64>(kind.system)};
        const std::vector<Suggestion> offered = suggestion_rows(st, own);
        row.make_entry = true;
        for (const ComponentNeed& need : kind.required) {
            if (universal(need.system)) continue;
            if (!need.addable) {
                row.not_addable.push_back(need.name);
                row.make_entry = false;
                continue;
            }
            if (need.system == kind.system) continue;
            const bool listed = std::ranges::any_of(offered, [&](const Suggestion& s) {
                return s.system == static_cast<u64>(need.system) && s.percent >= kRequiredPercent;
            });
            if (!listed) row.not_offered.push_back(need.name);
        }
    }
    for (const StockSet& set : sets) {
        const std::optional<u64> kind = kind_signature(st, set.systems);
        const auto row = kind ? row_of.find(*kind) : row_of.end();
        if (row != row_of.end()) {
            ++out.kinds[row->second].makeups;
            continue;
        }
        ++out.uncovered_makeups;
        out.uncovered_objects += set.count;
        if (out.uncovered_examples.size() < 8) {
            std::string makeup;
            for (const u64 system : set.systems) makeup += (makeup.empty() ? "" : ", ") + display_name(system);
            out.uncovered_examples.push_back(set.level + ": an object with " + makeup);
        }
    }
    return out;
}

void adopt(State& st, Outcome out) {
    // The import's own bookkeeping, no component of the game: an open map drops it and nobody can add it.
    for (StockSet& set : out.sets) std::erase(set.systems, static_cast<u64>(codecs::actor_extras_system()));
    std::erase_if(out.sets, [](const StockSet& set) { return set.systems.empty(); });
    st.companions.clear();
    st.names.clear();
    st.kinds.clear();
    st.check_kinds.clear();
    st.motion.clear();
    st.ranks.clear();
    st.carriers.clear();
    st.coverage = {};
    st.shipped.clear();
    ++st.generation;
    if (out.levels == 0) {
        st.unavailable = "Suggestions are unavailable: no stock level could be read.";
        return;
    }
    const PairCounts counts = pair_counts(out.sets);
    st.carriers = counts.carriers;
    std::unordered_set<u64> addable;
    for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) addable.insert(static_cast<u64>(emitter.system));
    st.kinds = derive_kinds(st, out.sets, counts, addable);
    if (g_mutant == "drop-template") {
        const auto uncurated = std::ranges::find_if(st.kinds, [](const ObjectKind& kind) { return !kind.curated; });
        if (uncurated != st.kinds.end()) st.kinds.erase(uncurated);
    }
    std::unordered_set<u64> kind_systems;
    for (const ObjectKind& kind : st.kinds) kind_systems.insert(static_cast<u64>(kind.system));
    for (const auto& [system, carriers] : counts.carriers) {
        // A kind's own component gets its row however rare, so Add all required covers every kind.
        if (carriers < kMinStockActors && (old_rule() || !kind_systems.contains(system))) continue;
        const auto row = counts.together.find(system);
        if (row == counts.together.end()) continue;
        std::vector<Companion> list;
        for (const auto& [other, together] : row->second) {
            if (!addable.contains(other)) continue;
            const u32 percent = static_cast<u32>(u64{together} * 100 / carriers);
            if (percent >= kOftenPercent) list.push_back({other, percent});
        }
        if (!list.empty()) st.companions.emplace(system, std::move(list));
    }
    derive_checks(st, counts, addable);
    st.coverage = derive_coverage(st, out.sets);
    for (const StockSet& set : out.sets) st.shipped.emplace(set.mesh, set.systems);
    st.ready = true;
}

// Starts the count on first use and again when the corpus or its level list changes; adopts a finished count.
void refresh(Shell& s) {
    State& st = g_state;
    if (g_task.running.valid()) {
        if (g_task.running.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        try {
            Outcome out = g_task.running.get();
            if (st.corpus == s.settings.corpus) adopt(st, std::move(out));
        } catch (const std::exception&) {
            st.unavailable = "Suggestions are unavailable: reading the stock levels failed.";
        }
    }
    if (s.settings.corpus.empty()) return;
    std::size_t named = 0;
    for (const ui::StockLevelEntry& e : s.levels) named += e.name.empty() ? 0 : 1;
    if (named == 0 || (st.started && st.corpus == s.settings.corpus && st.level_count == named)) return;

    std::vector<std::string> levels;
    levels.reserve(named);
    for (const ui::StockLevelEntry& e : s.levels) {
        if (!e.name.empty()) levels.push_back(e.name);
    }
    st.corpus = s.settings.corpus;
    st.level_count = named;
    st.started = true;
    st.ready = false;
    st.unavailable.clear();
    st.companions.clear();
    st.kinds.clear();
    ++st.generation;
    g_task.running = ui::app_async([corpus = st.corpus, levels = std::move(levels),
                                                     file = cache_dir() / "echo_editor_component_sets.tsv"] {
        return count_stock_levels(corpus, levels, file, g_task.cancel);
    });
}

// Recomputed only when the object, the document or the stock table changes, never per frame.
const std::vector<Suggestion>& suggestions_for(const Shell& s, const model::Actor& actor) {
    State& st = g_state;
    if (st.cached_actor == actor.id && st.cached_revision == s.doc_revision && st.cached_generation == st.generation &&
        st.cached_components == actor.components.size()) {
        return st.rows;
    }
    st.cached_actor = actor.id;
    st.cached_revision = s.doc_revision;
    st.cached_generation = st.generation;
    st.cached_components = actor.components.size();

    st.actor_systems.clear();
    for (const model::ComponentInstance& c : actor.components) st.actor_systems.push_back(static_cast<u64>(c.system));
    std::sort(st.actor_systems.begin(), st.actor_systems.end());
    st.actor_systems.erase(std::unique(st.actor_systems.begin(), st.actor_systems.end()), st.actor_systems.end());

    st.rows = suggestion_rows(st, st.actor_systems);
    for (Suggestion& row : st.rows) {
        row.name = &name_of(st, row.system);
        row.because_name = &name_of(st, row.because);
    }
    std::sort(st.rows.begin(), st.rows.end(), [](const Suggestion& a, const Suggestion& b) {
        return a.percent != b.percent ? a.percent > b.percent : *a.name < *b.name;
    });

    st.required = static_cast<std::size_t>(std::count_if(st.rows.begin(), st.rows.end(),
                                                         [](const Suggestion& r) { return r.percent >= kRequiredPercent; }));
    st.warning.clear();
    if (st.required > 0) {
        const Suggestion& top = st.rows.front();
        st.warning = "Stock objects with " + *top.because_name + " usually also have " + *top.name + " (" +
                     std::to_string(top.percent) + "%).";
        if (st.required > 1) {
            st.warning += " " + std::to_string(st.required - 1) + " more " + (st.required == 2 ? "is" : "are") +
                          " suggested under Add Component.";
        }
    }
    return st.rows;
}

}  // namespace

void refresh_stock_census(Shell& s) { refresh(s); }

void stop_stock_census() { g_task.stop(); }

CensusState stock_census_state() {
    if (g_state.ready) return CensusState::Ready;
    if (!g_state.unavailable.empty()) return CensusState::Unavailable;
    return g_task.running.valid() ? CensusState::Working : CensusState::NotStarted;
}

u64 stock_census_generation() { return g_state.generation; }

namespace {

std::vector<u64> systems_of(const model::Actor& actor) {
    std::vector<u64> systems;
    systems.reserve(actor.components.size());
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != codecs::actor_extras_system()) systems.push_back(static_cast<u64>(c.system));
    }
    std::sort(systems.begin(), systems.end());
    systems.erase(std::unique(systems.begin(), systems.end()), systems.end());
    return systems;
}

}  // namespace

bool game_ships_like(const model::Actor& actor) {
    return g_state.ready && g_state.shipped.contains({ui::actor_model_asset(actor) != 0, systems_of(actor)});
}

const ObjectKind* kind_of(const model::Actor& actor) {
    if (!g_state.ready) return nullptr;
    const std::optional<u64> kind = kind_signature(g_state, systems_of(actor));
    return kind ? requirements_for(static_cast<CsNameHash>(*kind)) : nullptr;
}

std::string requirements_text(const model::Actor& actor) {
    if (!g_state.ready) return "unknown until the stock census is read";
    const ObjectKind* kind = kind_of(actor);
    if (kind == nullptr) return "no stock kind carries its components";
    std::string text = lowercase(kind->name) + ": requires ";
    std::string lacks, not_addable;
    for (std::size_t i = 0; i < kind->required.size(); ++i) {
        const ComponentNeed& need = kind->required[i];
        text += (i == 0 ? "" : ", ") + need.name;
        const bool carried = std::ranges::any_of(actor.components, [&](const model::ComponentInstance& c) { return c.system == need.system; });
        if (carried) continue;
        std::string& list = need.addable ? lacks : not_addable;
        list += (list.empty() ? "" : ", ") + need.name;
    }
    text += lacks.empty() ? "; has every addable one" : "; lacks " + lacks;
    if (!not_addable.empty()) text += "; the editor cannot add " + not_addable;
    return text;
}

namespace detail {
}  // namespace detail

std::span<const ObjectKind> object_kinds() {
    return g_state.ready ? std::span<const ObjectKind>(g_state.kinds) : std::span<const ObjectKind>{};
}

std::span<const ui::CensusKind> census_check_kinds() {
    return g_state.ready ? std::span<const ui::CensusKind>(g_state.check_kinds) : std::span<const ui::CensusKind>{};
}

const ObjectKind* requirements_for(CsNameHash kind) {
    for (const ObjectKind& k : object_kinds()) {
        if (k.system == kind) return &k;
    }
    return nullptr;
}

void draw_suggested_components(Shell& s, const model::Actor& actor, ComponentStatusSink on_status) {
    refresh(s);
    const State& st = g_state;
    if (!st.ready) {
        if (g_task.running.valid()) {
            kit::TextDisabled("Working out suggestions from the stock levels...");
        } else if (!st.unavailable.empty()) {
            kit::TextDisabled(kit::format("%s", st.unavailable.c_str()));
        }
        return;
    }
    const std::vector<Suggestion>& rows = suggestions_for(s, actor);
    if (rows.empty()) return;

    kit::SubHeading("Suggested for this object");
    // An add re-enters the actor, so `actor` is not read again once one is made.
    const ActorId id = actor.id;
    if (st.required > 0) {
        char label[48];
        std::snprintf(label, sizeof label, "Add all required (%zu)", st.required);
        if (kit::Button(ui::shown_text(label), kit::Kind::Primary, kit::Size::Sm)) {
            std::vector<CsNameHash> adds;
            for (const Suggestion& row : rows) {
                if (row.percent >= kRequiredPercent) adds.push_back(static_cast<CsNameHash>(row.system));
            }
            on_status(s, s.controller.add_components(id, adds, "Add required components"));
            ImGui::CloseCurrentPopup();
            return;
        }
        kit::SetItemTooltip("Adds the parts almost every game object like this one has. One undo step adds them all.");
    }
    const int   shown = std::min(static_cast<int>(rows.size()), kMaxShownRows);
    for (int i = 0; i < shown; ++i) {
        const Suggestion& row = rows[static_cast<std::size_t>(i)];
        ImGui::PushID(i);
        const bool add = kit::Button("Add", kit::Kind::Secondary, kit::Size::Sm);
        ImGui::SameLine();
        if (row.percent >= kRequiredPercent) {
            kit::TextColored(to_vec4(tok::warn), kit::format("%s", row.name->c_str()));
        } else {
            kit::TextUnformatted(kit::text(row.name->c_str()));
        }
        ImGui::PopID();
        if (add) {
            const std::string name = *row.name;
            const Status status = add_component_with_required(s, id, static_cast<CsNameHash>(row.system), "Add " + name);
            on_status(s, status);
            ImGui::CloseCurrentPopup();
            return;
        }
    }
    if (static_cast<int>(rows.size()) > shown) {
        kit::TextDisabled(kit::format("%d more that fit less often.", static_cast<int>(rows.size()) - shown));
    }
    ImGui::Separator();
}

void draw_missing_component_warning(Shell& s, const model::Actor& actor) {
    refresh(s);
    if (!g_state.ready) return;
    suggestions_for(s, actor);
    if (g_state.warning.empty()) return;
    kit::BeginBanner(kit::Tone::Warn, ui::shown_text(g_state.warning.c_str()));
    kit::EndBanner();
}

}  // namespace echo::shell
