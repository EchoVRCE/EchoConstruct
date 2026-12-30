// make_kits (FROMSCRATCH K2, plan §10.4): extracts kits from levels into data/kits/<key>.tsv and the mode
// checklist into data/modes/requirements.tsv, plus data/modes/parent_spawns.tsv (every stock level's spawn
// ids, a corpus census). A kit is described by a recipe (data/kits/recipes/<key>.tsv):
// the source level, its roots by role and selector, and the script filter, drops and requirement rows.
// Nothing here knows a stock nodeid; a recipe can name any level the corpus holds.
//
//   make_kits --corpus <dir> [--check] [--source <checkout>] [--recipes <dir, relative to the checkout>]
//             [--overlay output:<path>=<file>]...
//
// --check regenerates every output in memory and compares bytes with the committed files: STALE iff an
// output is missing, differs, or has no recipe. The committed outputs are the only state compared.
// --source reads and compares another checkout's data (the staleness test edits a copy).
// --overlay compares <file>'s bytes in place of one committed output (a must-fail run).
#include <echo/codecs/emitters.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/stream_sinks.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/persistence/kit_closure.hpp>
#include <echo/persistence/mode_checklist.hpp>
#include <echo/persistence/stock_scripts.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace echo;
namespace fs = std::filesystem;

namespace {

struct Failure { std::string code, message; };

[[noreturn]] void die(const Failure& f) {
    std::printf("FAIL %s: %s\n", f.code.c_str(), f.message.c_str());
    std::exit(2);
}

std::string read_bytes(const fs::path& path, bool* ok = nullptr) {
    std::ifstream in(path, std::ios::binary);
    if (ok != nullptr) *ok = static_cast<bool>(in);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// .gitattributes checks the outputs out LF; a worktree checked out before that rule holds CRLF, so compare content.
std::string normalized_text(std::string bytes) {
    const std::size_t probe = std::min<std::size_t>(bytes.size(), 8000);
    if (std::memchr(bytes.data(), '\0', probe) != nullptr) return bytes;   // git's binary test
    std::string out;
    out.reserve(bytes.size());
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n') continue;
        out += bytes[i];
    }
    return out;
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

bool parse_hex16(std::string_view s, u64& out) {
    if (s.size() != 16) return false;
    for (const char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    out = std::stoull(std::string(s), nullptr, 16);
    return true;
}

std::vector<std::string> split(std::string_view text, char sep) {
    std::vector<std::string> out;
    std::size_t start = 0;
    for (;;) {
        const std::size_t at = text.find(sep, start);
        out.emplace_back(text.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start));
        if (at == std::string_view::npos) return out;
        start = at + 1;
    }
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// A path under `root` as "rel/with/slashes", lowercased; empty when outside.
std::string relative_key(const fs::path& path, const fs::path& root) {
    std::string p = lower(echo::generic_path_utf8(path));
    std::string r = lower(echo::generic_path_utf8(root));
    if (!r.empty() && r.back() != '/') r += '/';
    return p.starts_with(r) ? p.substr(r.size()) : std::string();
}

// ── Recipes ──────────────────────────────────────────────────────────────────────────────────────────

struct RootSpec { kits::Role role{}; std::string selector; bool reparent{false}; bool placed{false}; };
struct Requirement { std::string mode, id, kind, subject, min, severity, sentence; };

struct Recipe {
    fs::path                                   file;
    kits::Kit                                  meta;   // the recipe's own fields; members etc. stay empty
    std::vector<RootSpec>                      roots;
    std::vector<std::pair<u64, u64>>           scripts;
    std::vector<std::string>                   parent_provided;
    std::vector<std::pair<std::string, std::string>> drops;   // (selector, evidence)
    std::vector<std::pair<u64, kits::Naming>>  balance_naming;
    std::vector<Requirement>                   requirements;
};

bool parse_mode(std::string_view s, kits::KitMode& out) {
    static const std::pair<std::string_view, kits::KitMode> kModes[] = {
        {"arena", kits::KitMode::Arena}, {"combat", kits::KitMode::Combat}, {"social", kits::KitMode::Social}, {"any", kits::KitMode::Any}};
    for (const auto& [token, mode] : kModes) {
        if (s == token) { out = mode; return true; }
    }
    return false;
}

std::string_view mode_token(kits::KitMode m) {
    switch (m) {
        case kits::KitMode::Arena: return "arena";
        case kits::KitMode::Combat: return "combat";
        case kits::KitMode::Social: return "social";
        case kits::KitMode::Any: return "any";
    }
    return "any";
}

Recipe parse_recipe(const fs::path& file, const std::string& text) {
    Recipe r;
    r.file = file;
    std::set<std::string> singular;
    bool have_mode = false;
    std::size_t number = 0;
    for (const std::string& raw : split(normalized_text(text), '\n')) {
        ++number;
        if (raw.empty() || raw[0] == '#') continue;
        const std::vector<std::string> c = split(raw, '\t');
        const std::string where = echo::path_utf8(file.filename()) + ":" + std::to_string(number);
        const auto bad = [&](const std::string& what) { die({"KIT.RECIPE.PARSE", where + ": " + what}); };
        const auto want = [&](std::size_t lo, std::size_t hi) {
            if (c.size() < lo || c.size() > hi) bad("`" + c[0] + "` takes " + std::to_string(lo - 1) + (hi > lo ? "-" + std::to_string(hi - 1) : "") + " columns");
        };
        const auto hex = [&](const std::string& s) {
            u64 v{};
            if (!parse_hex16(s, v)) bad("`" + s + "` is not 16 lowercase hex digits");
            return v;
        };
        static const std::set<std::string> kSingular{"key", "title", "description", "source", "mode", "objective",
                                                     "parent", "gametype", "rules_source", "required_level_name"};
        if (kSingular.contains(c[0]) && !singular.insert(c[0]).second) bad("`" + c[0] + "` appears twice");
        const std::string& rec = c[0];
        kits::Kit& k = r.meta;
        if (rec == "key") { want(2, 2); k.key = c[1]; }
        else if (rec == "title") { want(2, 2); k.title = c[1]; }
        else if (rec == "description") { want(2, 2); k.description = c[1]; }
        else if (rec == "source") { want(2, 2); k.source = c[1]; }
        else if (rec == "objective") { want(2, 2); k.objective = c[1]; }
        else if (rec == "mode") { want(2, 2); if (!parse_mode(c[1], k.mode)) bad("unknown mode `" + c[1] + "`"); have_mode = true; }
        else if (rec == "requires") { want(2, 2); k.requires_kits.push_back(c[1]); }
        else if (rec == "parent") { want(2, 2); k.parent = c[1]; }
        else if (rec == "gametype") { want(2, 2); k.gametype = c[1]; }
        else if (rec == "rules_source") { want(2, 2); k.rules_source = c[1]; }
        else if (rec == "required_level_name") { want(2, 2); k.required_level_name = c[1]; }
        else if (rec == "root") {
            want(3, 5);
            const std::optional<kits::Role> role = kits::role_from_token(c[1]);
            if (!role) bad("unknown role `" + c[1] + "`");
            RootSpec spec{*role, c[2]};
            for (std::size_t i = 3; i < c.size(); ++i) {
                if (c[i] == "reparent" && !spec.reparent) spec.reparent = true;
                else if (c[i] == "placed" && !spec.placed) spec.placed = true;
                else bad("a `root` flag can only be `reparent` or `placed`, each once");
            }
            r.roots.push_back(std::move(spec));
        }
        else if (rec == "script") { want(3, 3); r.scripts.emplace_back(hex(c[1]), hex(c[2])); }
        else if (rec == "parent_provided") { want(2, 2); r.parent_provided.push_back(c[1]); }
        else if (rec == "drop") { want(3, 3); r.drops.emplace_back(c[1], c[2]); }
        else if (rec == "balance_naming") {
            want(3, 3);
            if (c[2] != "keep" && c[2] != "mint") bad("naming must be keep or mint");
            r.balance_naming.emplace_back(hex(c[1]), c[2] == "mint" ? kits::Naming::Mint : kits::Naming::Keep);
        }
        else if (rec == "require") {
            want(8, 8);
            static const std::set<std::string> kKinds{"role", "identity", "script", "level-fact", "balance-owner"};
            static const std::set<std::string> kSeverities{"blocking", "warning", "info"};
            kits::KitMode mode{};
            if (!parse_mode(c[1], mode) || mode == kits::KitMode::Any) bad("a requirement's mode is arena, combat or social");
            if (!kKinds.contains(c[3])) bad("unknown requirement kind `" + c[3] + "`");
            if (c[5].empty() || c[5].find_first_not_of("0123456789") != std::string::npos) bad("min must be a count");
            if (!kSeverities.contains(c[6])) bad("severity is blocking, warning or info");
            if (c[7].empty()) bad("a requirement needs its sentence");
            r.requirements.push_back({c[1], c[2], c[3], c[4], c[5], c[6], c[7]});
        }
        else bad("unknown record `" + rec + "`");
    }
    if (r.meta.key != echo::path_utf8(file.stem())) die({"KIT.RECIPE.PARSE", echo::path_utf8(file) + ": `key` must equal the file name"});
    if (r.meta.source.empty() || !have_mode || r.roots.empty()) die({"KIT.RECIPE.PARSE", echo::path_utf8(file) + ": a recipe needs source, mode and at least one root"});
    return r;
}

// ── Source levels ────────────────────────────────────────────────────────────────────────────────────

struct Level {
    std::unique_ptr<model::Document>     doc = std::make_unique<model::Document>();
    std::unique_ptr<model::CommandStack> stack;
    std::vector<kits::CarriedSourceRow>  carried;
};

std::string roster_parent(const std::string& roster_text, const std::string& level, bool& found) {
    found = false;
    for (const std::string& raw : split(roster_text, '\n')) {
        if (raw.empty() || raw[0] == '#') continue;
        const std::vector<std::string> c = split(raw, '\t');
        if (c.size() >= 4 && c[1] == level) { found = true; return c[3]; }
    }
    return {};
}

std::vector<std::string> roster_levels(const std::string& roster_text) {
    std::vector<std::string> names;
    for (const std::string& raw : split(roster_text, '\n')) {
        if (raw.empty() || raw[0] == '#') continue;
        const std::vector<std::string> c = split(raw, '\t');
        if (c.size() >= 2 && !c[1].empty()) names.push_back(c[1]);
    }
    return names;
}

// The level's Document alone; open_level adds its carried rows.
Level import_level(const fs::path& corpus, const std::string& roster_text, const std::string& name, importers::ImportReport* report_out) {
    bool known = false;
    const std::string parent = roster_parent(roster_text, name, known);
    if (!known) die({"KIT.SOURCE.UNKNOWN", "the roster has no level `" + name + "`; add it to registry/level_roster.tsv or fix the recipe"});
    Level level;
    level.stack = std::make_unique<model::CommandStack>(*level.doc);
    level.stack->editor().set_level_name(name);
    level.doc->identity.parent = parent.empty() ? IdentityFactory::null_token() : IdentityFactory::mint(parent);
    Result<importers::ImportReport> report = importers::import_stock_level(*level.doc, *level.stack, {corpus, name, parent});
    if (!report.has_value()) {
        const Diagnostic& d = report.diagnostics().front();
        die({d.code, name + ": " + d.message});
    }
    if (report_out != nullptr) *report_out = std::move(report.value());
    return level;
}

Level open_level(const fs::path& corpus, const std::string& roster_text, const std::string& name) {
    importers::ImportReport report;
    Level level = import_level(corpus, roster_text, name, &report);
    Result<std::vector<kits::CarriedSourceRow>> carried = persist::carried_source_rows(report.carried, corpus);
    if (!carried.has_value()) die({carried.diagnostics().front().code, name + ": " + carried.diagnostics().front().message});
    level.carried = std::move(carried.value());
    return level;
}

std::vector<u64> owners_of(const Level& level, std::string_view type_name) {
    std::vector<u64> out;
    for (const model::Actor& a : level.doc->actors) {
        for (const model::ComponentInstance& c : a.components) {
            const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
            if (e != nullptr && e->type_name == type_name) { out.push_back(static_cast<u64>(a.nodeid)); break; }
        }
    }
    const std::string_view suffix = "CRWin10";
    if (type_name.ends_with(suffix)) {
        const std::string_view table = type_name.substr(0, type_name.size() - suffix.size());
        for (const kits::CarriedSourceRow& row : level.carried) {
            if (row.table == table && std::find(out.begin(), out.end(), row.owner) == out.end()) out.push_back(row.owner);
        }
    }
    return out;
}

std::vector<u64> script_hosts(const Level& level, u64 asset) {
    std::vector<u64> out;
    for (const persist::ScriptRow& row : persist::script_rows(*level.doc)) {
        if (row.asset != asset) continue;
        const u64 host = static_cast<u64>(model::find_actor(*level.doc, row.actor)->nodeid);
        if (std::find(out.begin(), out.end(), host) == out.end()) out.push_back(host);
    }
    return out;
}

using LevelCache = std::map<std::string, Level>;

std::vector<std::string> shared_with_levels(const std::string& selector) {
    return split(selector.substr(std::string_view("shared-with:").size()), ',');
}

// Selectors: actor:<nodeid>  table:<CR type>  script-hosts:<asset>  script-targets:<host>:<asset>
//            shared-with:<level>[,<level>...] (the source actors whose nodeid every listed level also holds)
std::vector<u64> resolve(const Recipe& r, const std::string& selector, const LevelCache& levels) {
    const Level& source = levels.at(r.meta.source);
    const auto bad = [&](const std::string& what) { die({"KIT.RECIPE.SELECTOR", echo::path_utf8(r.file.filename()) + ": `" + selector + "` " + what}); };
    const auto hex = [&](const std::string& s) {
        u64 v{};
        if (!parse_hex16(s, v)) bad("names `" + s + "`, which is not 16 lowercase hex digits");
        return v;
    };
    const std::size_t colon = selector.find(':');
    if (colon == std::string::npos) bad("has no kind");
    const std::string kind = selector.substr(0, colon);
    const std::string arg = selector.substr(colon + 1);
    std::vector<u64> out;
    if (kind == "actor") {
        const u64 n = hex(arg);
        if (model::find_actor_by_nodeid(*source.doc, static_cast<ActorNameHash>(n)) == nullptr) bad("names no actor of " + r.meta.source);
        out.push_back(n);
    } else if (kind == "table") {
        out = owners_of(source, arg);
    } else if (kind == "script-hosts") {
        out = script_hosts(source, hex(arg));
    } else if (kind == "script-targets") {
        const std::vector<std::string> parts = split(arg, ':');
        if (parts.size() != 2) bad("takes <host>:<asset>");
        out = persist::script_actordata_targets(*source.doc, hex(parts[0]), hex(parts[1]));
    } else if (kind == "shared-with") {
        const std::vector<std::string> others = shared_with_levels(selector);
        for (const model::Actor& a : source.doc->actors) {
            const bool everywhere = std::all_of(others.begin(), others.end(), [&](const std::string& other) {
                return model::find_actor_by_nodeid(*levels.at(other).doc, a.nodeid) != nullptr;
            });
            if (everywhere) out.push_back(static_cast<u64>(a.nodeid));
        }
        std::sort(out.begin(), out.end());
    } else {
        bad("has an unknown kind");
    }
    if (out.empty()) bad("selects nothing in " + r.meta.source);
    return out;
}

// ── Extraction ───────────────────────────────────────────────────────────────────────────────────────

kits::Kit extract(const Recipe& r, const LevelCache& levels) {
    const Level& source = levels.at(r.meta.source);
    std::vector<kits::ClosureRoot> roots;
    std::unordered_set<u64> rooted;
    for (const RootSpec& spec : r.roots) {
        for (const u64 n : resolve(r, spec.selector, levels)) {
            if (rooted.insert(n).second) roots.push_back({n, spec.role, spec.reparent, spec.placed});
        }
    }
    kits::ClosureOptions options;
    options.scripts = r.scripts;
    for (const std::string& s : r.parent_provided) {
        for (const u64 n : resolve(r, s, levels)) options.parent_provided.push_back(n);
    }
    for (const auto& [selector, evidence] : r.drops) {
        for (const u64 n : resolve(r, selector, levels)) options.declared_drops.emplace_back(n, evidence);
    }
    options.carried = source.carried;

    Result<kits::Closure> closure = persist::kit_closure(*source.doc, roots, options);
    if (!closure.has_value()) die({closure.diagnostics().front().code, r.meta.key + ": " + closure.diagnostics().front().message});
    const kits::Closure& c = closure.value();
    bool refused = false;
    for (const kits::CarriedRow& row : c.carried_rows) {
        std::printf("FAIL KIT.CARRIED_ROW: %s: member %s owns %s, which has no layout and emitter\n", r.meta.key.c_str(), hex16(row.owner).c_str(), row.table.c_str());
        refused = true;
    }
    for (const kits::UnclassifiedRef& ref : c.unclassified) {
        std::printf("FAIL KIT.UNCLASSIFIED: %s: %s.%s names %s, which is not a member, an identity, parent-provided or a declared drop\n",
                    r.meta.key.c_str(), hex16(ref.from).c_str(), ref.field.c_str(), hex16(ref.target).c_str());
        refused = true;
    }
    if (refused) die({"KIT.CLOSURE.REFUSED", r.meta.key + ": add the reference to the recipe as a root or a declared drop, or give the table a layout"});

    kits::Kit k = r.meta;
    for (const kits::ClosureMember& m : c.members) k.members.push_back({m.nodeid, m.naming, m.pose, m.why, m.identity});
    k.aliases = c.aliases;
    k.scripts = c.scripts;
    k.drops = c.drops;
    k.scene_rows = c.scene_rows;
    k.root_shapes = c.root_shapes;
    k.balance_owners = c.balance_owners;
    for (const auto& [nodeid, naming] : r.balance_naming) {
        const auto owner = std::find_if(k.balance_owners.begin(), k.balance_owners.end(), [&](const kits::BalanceOwner& b) { return b.nodeid == nodeid; });
        if (owner == k.balance_owners.end()) die({"KIT.RECIPE.BALANCE", r.meta.key + ": balance_naming names " + hex16(nodeid) + ", which is not one of the kit's balance owners"});
        owner->naming = naming;
        for (kits::Member& m : k.members) {
            if (m.nodeid == nodeid) m.naming = naming;   // insertion names a listed owner by its member row
        }
    }

    // The anchor: the centroid of the Placed roots at floor height (all roots when none is Placed, the gun
    // pool's case), with no rotation. Roots are read at their stored transform, as insertion places them.
    // A root the recipe marks `placed` rides along without moving the anchor off the objective itself.
    std::unordered_map<u64, kits::Pose> pose_of;
    for (const kits::ClosureMember& m : c.members) pose_of.emplace(m.nodeid, m.pose);
    const auto anchors = [&](const kits::ClosureRoot& root) { return pose_of[root.nodeid] == kits::Pose::Placed && !root.placed; };
    const bool any_placed = std::any_of(roots.begin(), roots.end(), anchors);
    double sx = 0, sz = 0;
    f32 floor = 0;
    int n = 0;
    for (const kits::ClosureRoot& root : roots) {
        if (any_placed && !anchors(root)) continue;
        const model::Actor* a = model::find_actor_by_nodeid(*source.doc, static_cast<ActorNameHash>(root.nodeid));
        sx += a->transform.pos.x;
        sz += a->transform.pos.z;
        floor = n == 0 ? a->transform.pos.y : std::min(floor, a->transform.pos.y);
        ++n;
    }
    k.anchor = Trs{};
    k.anchor.pos = {static_cast<f32>(sx / n), floor, static_cast<f32>(sz / n)};
    return k;
}

// The required kit's pieces stand in `level` exactly as in its own level (same local pose, same parent), so
// the two levels share its frame: the gun pool is parked at one pose in every combat level. More than half of
// its members must be there, so a level holding a stray copy of one piece does not count.
bool shares_frame(const kits::Kit& required, const model::Document& own_level, const model::Document& level) {
    const auto parent_nodeid = [](const model::Document& doc, const model::Actor& a) {
        return a.parent ? static_cast<u64>(model::find_actor(doc, *a.parent)->nodeid) : 0;
    };
    std::size_t found = 0;
    for (const kits::Member& m : required.members) {
        const model::Actor* here = model::find_actor_by_nodeid(level, static_cast<ActorNameHash>(m.nodeid));
        if (here == nullptr) continue;
        const model::Actor* there = model::find_actor_by_nodeid(own_level, static_cast<ActorNameHash>(m.nodeid));
        const Trs& a = here->transform;
        const Trs& b = there->transform;
        if (a.pos.x != b.pos.x || a.pos.y != b.pos.y || a.pos.z != b.pos.z || a.rot.x != b.rot.x || a.rot.y != b.rot.y
            || a.rot.z != b.rot.z || a.rot.w != b.rot.w || a.scale.x != b.scale.x || a.scale.y != b.scale.y || a.scale.z != b.scale.z
            || parent_nodeid(level, *here) != parent_nodeid(own_level, *there)) {
            return false;
        }
        ++found;
    }
    return found * 2 > required.members.size();
}

// K-14: a requires-kit is inserted with its parent kit's `at`, so a parent whose frame its level shares (the
// same source level, or one holding the parent's pieces at the same poses) lends it its anchor and both take one
// rigid placement: the tubes stay with the goals, the chassis zones keep their place beside the gun pool. With
// several, the last one wins, as insertion takes the last required kit's instance. Any other parent shares no
// coordinates.
Trs shared_anchor(const std::string& key, const std::map<std::string, kits::Kit>& kits_by_key, const LevelCache& levels,
                  std::size_t depth = 0) {
    const kits::Kit& k = kits_by_key.at(key);
    if (depth > kits_by_key.size()) die({"KIT.RECIPE.REQUIRES", key + ": the requires records form a cycle"});
    Trs anchor = k.anchor;
    for (const std::string& required : k.requires_kits) {
        const kits::Kit& parent = kits_by_key.at(required);
        if (parent.source == k.source || shares_frame(parent, *levels.at(parent.source).doc, *levels.at(k.source).doc)) {
            anchor = shared_anchor(required, kits_by_key, levels, depth + 1);
        }
    }
    return anchor;
}

int requirement_count(const kits::Kit& k, const Requirement& q) {
    int count = 0;
    if (q.kind == "role") {
        const std::optional<kits::Role> role = kits::role_from_token(q.subject);
        for (const kits::Member& m : k.members) count += role && kits::root_role(m.why) == role;
    } else if (q.kind == "identity") {
        for (const kits::Member& m : k.members) count += m.identity == q.subject;
    } else if (q.kind == "script") {
        for (const kits::Script& s : k.scripts) count += hex16(s.asset) == q.subject;
    } else if (q.kind == "balance-owner") {
        for (const kits::BalanceOwner& b : k.balance_owners) count += hex16(b.nodeid) == q.subject;
    } else if (q.kind == "level-fact") {
        const std::size_t eq = q.subject.find('=');
        const std::string fact = q.subject.substr(0, eq), value = eq == std::string::npos ? "" : q.subject.substr(eq + 1);
        const std::optional<std::string> actual = fact == "parent" ? k.parent : fact == "gametype" ? k.gametype
                                                : fact == "rules_source" ? k.rules_source : fact == "required_level_name" ? k.required_level_name
                                                : std::optional<std::string>{};
        if (fact != "parent" && fact != "gametype" && fact != "rules_source" && fact != "required_level_name") return -1;
        count = actual == value;
    }
    return count;
}

std::string requirements_text(const std::vector<Recipe>& recipes, const std::map<std::string, kits::Kit>& kits_by_key) {
    std::string out = "mode\tobjective\tid\tkind\tsubject\tmin\tseverity\tsentence\tkit\n";
    std::set<std::pair<std::string, std::string>> ids;
    for (const Recipe& r : recipes) {
        const kits::Kit& k = kits_by_key.at(r.meta.key);
        for (const Requirement& q : r.requirements) {
            const std::string where = r.meta.key + " requirement " + q.id;
            if (k.mode != kits::KitMode::Any && q.mode != mode_token(k.mode)) die({"KIT.REQUIREMENT.MODE", where + ": the kit is a " + std::string(mode_token(k.mode)) + " kit"});
            if (!ids.emplace(q.mode, q.id).second) die({"KIT.REQUIREMENT.DUPLICATE", where + ": the id is taken for mode " + q.mode});
            const int have = requirement_count(k, q);
            if (have < 0) die({"KIT.REQUIREMENT.FACT", where + ": a level-fact subject is parent=, gametype=, rules_source= or required_level_name="});
            if (have < std::stoi(q.min)) die({"KIT.REQUIREMENT.UNMET", where + ": the kit itself holds " + std::to_string(have) + " of " + q.min + " " + q.kind + " " + q.subject});
            out += q.mode + "\t" + k.objective + "\t" + q.id + "\t" + q.kind + "\t" + q.subject + "\t" + q.min + "\t" + q.severity + "\t" + q.sentence + "\t" + k.key + "\n";
        }
    }
    return out;
}

using Overlay = std::map<std::string, fs::path>;   // committed output key -> the file compared in its place

using Writer = std::function<void(std::ostream&)>;

void write_file(const fs::path& path, const Writer& write) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    write(out);
    if (!out) die({"KIT.WRITE", "cannot write " + echo::path_utf8(path)});
}

// parse(write(k)) gives k back: the kit parsed from a kit file's text writes that text again.
bool round_trips(const std::string& text) {
    const Result<kits::Kit> back = kits::parse_kit(text);
    if (!back.has_value()) return false;
    foundation::SameBytes same(text);
    kits::write_kit(same, back.value());
    return same.same();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
#ifdef ECHO_SOURCE_DIR
    fs::path source_dir = ECHO_SOURCE_DIR;
#else
    fs::path source_dir;   // a release build knows no checkout: --source, or each of --roster --kits --modes
#endif
    fs::path corpus, roster, kits_dir, modes_dir, recipes_dir;
    bool check = false;
    Overlay overlay;
    for (int i = 1; i < argc; ++i) {
        const std::string a = echo::path_utf8(argv[i]);
        const auto next = [&]() -> std::string {
            if (i + 1 >= argc) die({"KIT.ARGS", a + " needs a value"});
            return echo::path_utf8(argv[++i]);
        };
        if (a == "--check") check = true;
        else if (a == "--corpus") corpus = echo::path_from_utf8(next());
        else if (a == "--roster") roster = echo::path_from_utf8(next());
        else if (a == "--kits") kits_dir = echo::path_from_utf8(next());
        else if (a == "--recipes") recipes_dir = echo::path_from_utf8(next());
        else if (a == "--modes") modes_dir = echo::path_from_utf8(next());
        else if (a == "--source") source_dir = echo::path_from_utf8(next());
        else if (a == "--overlay") {
            const std::string v = next();
            const std::string_view kind = "output:";
            const std::size_t eq = v.find('=');
            if (eq == std::string::npos || !v.starts_with(kind)) die({"KIT.ARGS", "--overlay takes output:<path>=<file>"});
            overlay[lower(v.substr(kind.size(), eq - kind.size()))] = echo::path_from_utf8(v.substr(eq + 1));
        } else die({"KIT.ARGS", "unknown argument " + a + " (make_kits --corpus <dir> [--check] [--source <checkout>] [--recipes <dir>] [--overlay output:<path>=<file>])"});
    }
    if (corpus.empty()) die({"KIT.ARGS", "--corpus <dir> is required"});
    if (source_dir.empty() && (roster.empty() || kits_dir.empty() || modes_dir.empty()))
        die({"KIT.ARGS", "--source <checkout>, or each of --roster <file> --kits <dir> --modes <dir>, is required"});
    if (roster.empty()) roster = source_dir / "registry" / "level_roster.tsv";
    if (kits_dir.empty()) kits_dir = source_dir / "data" / "kits";
    if (modes_dir.empty()) modes_dir = source_dir / "data" / "modes";
    const auto key_of = [&](const fs::path& p) {
        const std::string k = relative_key(p, source_dir);
        return k.empty() ? lower(echo::generic_path_utf8(p)) : k;
    };

    bool roster_ok = false;
    const std::string roster_text = normalized_text(read_bytes(roster, &roster_ok));
    if (!roster_ok) die({"KIT.ARGS", "cannot read the roster " + echo::path_utf8(roster)});

    std::vector<fs::path> recipe_files;
    if (recipes_dir.empty()) recipes_dir = kits_dir / "recipes";
    if (recipes_dir.is_relative()) recipes_dir = source_dir / recipes_dir;
    for (const auto& e : fs::directory_iterator(recipes_dir)) {
        if (e.path().extension() == ".tsv") recipe_files.push_back(e.path());
    }
    std::sort(recipe_files.begin(), recipe_files.end());
    std::vector<Recipe> recipes;
    for (const fs::path& f : recipe_files) recipes.push_back(parse_recipe(f, read_bytes(f)));
    std::set<std::string> keys;
    for (const Recipe& r : recipes) keys.insert(r.meta.key);
    for (const Recipe& r : recipes) {
        for (const std::string& req : r.meta.requires_kits) {
            if (!keys.contains(req)) die({"KIT.RECIPE.REQUIRES", r.meta.key + " requires `" + req + "`, which has no recipe"});
        }
    }

    LevelCache levels;
    const auto need = [&](const std::string& name) {
        if (!levels.contains(name)) levels.emplace(name, open_level(corpus, roster_text, name));
    };
    for (const Recipe& r : recipes) {
        need(r.meta.source);
        for (const RootSpec& s : r.roots) {
            if (s.selector.starts_with("shared-with:")) for (const std::string& other : shared_with_levels(s.selector)) need(other);
        }
    }

    std::map<std::string, Writer> outputs;   // repo key -> its writer
    std::set<std::string> kit_outputs;
    std::map<std::string, fs::path> output_paths;
    std::map<std::string, kits::Kit> kits_by_key;
    for (const Recipe& r : recipes) kits_by_key.emplace(r.meta.key, extract(r, levels));
    for (const Recipe& r : recipes) kits_by_key.at(r.meta.key).anchor = shared_anchor(r.meta.key, kits_by_key, levels);
    for (const Recipe& r : recipes) {
        const kits::Kit& k = kits_by_key.at(r.meta.key);
        const fs::path path = kits_dir / (k.key + ".tsv");
        outputs[key_of(path)] = [&k](std::ostream& out) { kits::write_kit(out, k); };
        kit_outputs.insert(key_of(path));
        output_paths[key_of(path)] = path;
        std::printf("kit %-22s %4zu members  %3zu scripts  %2zu drops  %2zu balance owners  from %s\n", k.key.c_str(), k.members.size(),
                    k.scripts.size(), k.drops.size(), k.balance_owners.size(), k.source.c_str());
    }
    const fs::path requirements_path = modes_dir / "requirements.tsv";
    outputs[key_of(requirements_path)] = [text = requirements_text(recipes, kits_by_key)](std::ostream& out) { out << text; };
    output_paths[key_of(requirements_path)] = requirements_path;

    // Every stock level's spawn ids: a combat map counts its declared parent's spawns.
    std::vector<std::pair<std::string, std::vector<u32>>> spawn_census;
    for (const std::string& name : roster_levels(roster_text)) {
        const auto cached = levels.find(name);
        spawn_census.emplace_back(name, persist::spawn_ids(cached != levels.end() ? *cached->second.doc
                                                                                  : *import_level(corpus, roster_text, name, nullptr).doc));
    }
    const fs::path parent_spawns_path = modes_dir / "parent_spawns.tsv";
    outputs[key_of(parent_spawns_path)] = [text = persist::parent_spawns_text(std::move(spawn_census))](std::ostream& out) { out << text; };
    output_paths[key_of(parent_spawns_path)] = parent_spawns_path;

    // A kit file with no recipe is a make_kits output whose recipe was removed.
    std::vector<fs::path> orphans;
    for (const auto& e : fs::directory_iterator(kits_dir)) {
        if (e.path().extension() != ".tsv" || outputs.contains(key_of(e.path()))) continue;
        if (read_bytes(e.path()).starts_with("kit\t")) orphans.push_back(e.path());
    }

    if (!check) {
        for (const auto& [key, write] : outputs) write_file(output_paths.at(key), write);
        for (const std::string& key : kit_outputs) {
            if (!round_trips(read_bytes(output_paths.at(key)))) die({"KIT.GRAMMAR.ROUNDTRIP", key + ": parse(write(k)) does not give k back"});
        }
        for (const fs::path& f : orphans) fs::remove(f);
        std::printf("make_kits: wrote %zu kits, %s and %s\n", kits_by_key.size(), echo::path_utf8(requirements_path).c_str(),
                    echo::path_utf8(parent_spawns_path).c_str());
        return 0;
    }

    int stale = 0;
    for (const auto& [key, write] : outputs) {
        bool ok = false;
        const auto overlaid = overlay.find(key);
        const std::string committed = normalized_text(read_bytes(overlaid == overlay.end() ? output_paths.at(key) : overlaid->second, &ok));
        if (!ok) { std::printf("STALE output %s: missing\n", key.c_str()); ++stale; continue; }
        foundation::SameBytes same(committed);
        write(same);
        if (!same.same()) { std::printf("STALE output %s: differs from a regeneration\n", key.c_str()); ++stale; }
        else if (kit_outputs.contains(key) && !round_trips(committed)) die({"KIT.GRAMMAR.ROUNDTRIP", key + ": parse(write(k)) does not give k back"});
    }
    for (const fs::path& f : orphans) { std::printf("STALE output %s: no recipe makes it\n", key_of(f).c_str()); ++stale; }
    if (stale > 0) {
        std::printf("make_kits --check: STALE (%d); run make_kits --corpus <dir> and commit data/kits and data/modes\n", stale);
        return 1;
    }
    std::printf("make_kits --check: clean (%zu kits, %zu outputs)\n", kits_by_key.size(), outputs.size());
    return 0;
}
