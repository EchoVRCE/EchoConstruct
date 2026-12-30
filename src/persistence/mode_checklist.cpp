// Reading the mode checklist and counting it against a level (FROMSCRATCH_PLAN §10.6).
#include <echo/persistence/mode_checklist.hpp>
#include <echo/persistence/role_holders.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/foundation/primitives.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/stock_scripts.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace echo::persist {

// fixes-end-event-unread (fw_fixes_tests): the track walk does not read the end's completion event.
bool g_mutant_track_end_event_unread = false;

namespace {

bool g_ignore_waived = false;

constexpr std::string_view kCrSuffix = "CRWin10";
constexpr std::string_view kIdentitySelector = "identity:";
constexpr std::string_view kBalanceType = "CR15NetBalanceSettingsCRWin10";
constexpr std::string_view kScriptType = "CScriptCRWin10";
// The objective roles the kit closure stops at (K-5); the track pieces belong to a payload.
constexpr std::string_view kObjectiveTypes[] = {"CR15NetCaptureVolumeCRWin10", "CR15NetPayloadCRWin10"};
constexpr std::string_view kTrackMoverType = "CR15NetTrackMoverCRWin10", kTrackPointType = "CR15TrackPointCRWin10";
constexpr u64 kTrackEnd = ~0ull;
constexpr u32 kTrackFinalFlag = 0x10;   // ui::kTrackFinalFlag: the point the cart drives to
constexpr u32 kTeamSlots = 16;

Result<ModeChecklist> refuse(std::string code, std::string message) {
    return Result<ModeChecklist>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

std::vector<std::string> split(std::string_view line, char sep) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t at = line.find(sep, start);
        out.emplace_back(line.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start));
        if (at == std::string_view::npos) return out;
        start = at + 1;
    }
}

std::vector<std::string_view> lines_of(std::string_view text) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        out.push_back(line);
        start = end + 1;
    }
    return out;
}

bool parse_u64_hex(std::string_view s, u64& out) {
    if (s.size() != 16) return false;
    u64 v = 0;
    for (char c : s) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) return false;
        v = v << 4 | static_cast<u64>(d);
    }
    out = v;
    return true;
}

bool parse_u32(std::string_view s, u32& out) {
    if (s.empty() || s.size() > 9) return false;
    u32 v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<u32>(c - '0');
    }
    out = v;
    return true;
}

std::optional<model::StoredMode> mode_of(std::string_view token) {
    if (token == "arena") return model::StoredMode::Arena;
    if (token == "combat") return model::StoredMode::Combat;
    if (token == "social") return model::StoredMode::Social;
    return std::nullopt;
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Which actors (by nodeid) hold each CR table, from the Document's rows and the carried ones, and which
// actors host each switched-on script. One pass over the actors: the validator builds it on every edit.
using Counts = std::unordered_map<u64, u32>;

void count_in(Counts& counts, u64 key) { ++counts[key]; }
void count_out(Counts& counts, u64 key) {
    const auto it = counts.find(key);
    if (it != counts.end() && --it->second == 0) counts.erase(it);
}

std::optional<u64> script_asset(const codecs::CrEmitter& script, const model::ComponentInstance& row) {
    static const Result<model::FieldRef> ref = model::FieldAccess::resolve(script.system, "scriptasset");
    if (!ref.has_value()) return std::nullopt;
    const model::FieldValue* v = model::FieldAccess::read(row, ref.value());
    const u64* asset = v ? std::get_if<u64>(&v->v) : nullptr;
    return asset ? std::optional<u64>(*asset) : std::nullopt;
}

// The actors a script's actordata names (persist::script_actordata_targets); presence is checked when counted.
std::vector<u64> actordata_targets(const codecs::CrEmitter& script, const model::ComponentInstance& row) {
    static const Result<model::NestedFieldRef> actordata = model::NestedAccess::resolve(script.system, "actordata", "actor_name");
    std::vector<u64> targets;
    if (!actordata.has_value()) return targets;
    for (const model::FieldValue* value : model::NestedAccess::read(row, actordata.value())) {
        if (const auto* sym = std::get_if<Symbol64>(&value->v)) targets.push_back(static_cast<u64>(*sym));
        else if (const auto* raw = std::get_if<u64>(&value->v)) targets.push_back(*raw);
    }
    return targets;
}

std::optional<u64> held_u64(const model::FieldValue* value) {
    if (value == nullptr) return std::nullopt;
    if (const auto* sym = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*sym);
    if (const auto* raw = std::get_if<u64>(&value->v)) return *raw;
    return std::nullopt;
}

std::optional<u64> u64_field(const model::ComponentInstance& row, std::string_view name) {
    const Result<model::FieldRef> ref = model::FieldAccess::resolve(row.system, name);
    return ref.has_value() ? held_u64(model::FieldAccess::read(row, ref.value())) : std::nullopt;
}

u32 track_flags(const model::ComponentInstance& row) {
    const Result<model::FieldRef> ref = model::FieldAccess::resolve(row.system, "component_flags");
    if (!ref.has_value()) return 0;
    const model::FieldValue* value = model::FieldAccess::read(row, ref.value());
    if (value == nullptr) return 0;
    if (const auto* word = std::get_if<u32>(&value->v)) return *word;
    return static_cast<u32>(held_u64(value).value_or(0));
}

std::vector<u64> zone_keys(const codecs::CrEmitter& capture, const model::ComponentInstance& row) {
    static const Result<model::NestedFieldRef> shapes = model::NestedAccess::resolve(capture.system, "shapes", "shape.nodeid");
    std::vector<u64> keys;
    if (!shapes.has_value()) return keys;
    for (const model::FieldValue* value : model::NestedAccess::read(row, shapes.value())) {
        if (const std::optional<u64> key = held_u64(value)) keys.push_back(*key);
    }
    return keys;
}

void add_balance_files(const codecs::CrEmitter& balance, const model::ComponentInstance& row, std::vector<u64>& files) {
    static const Result<model::NestedFieldRef> names = model::NestedAccess::resolve(balance.system, "names", "name");
    if (!names.has_value()) return;
    for (const model::FieldValue* name : model::NestedAccess::read(row, names.value())) {
        if (const Symbol64* s = std::get_if<Symbol64>(&name->v)) files.push_back(static_cast<u64>(*s));
    }
}

std::unordered_set<u64> map_settings_keys(std::span<const std::string> levels) {
    std::unordered_set<u64> out;
    for (const std::string& name : levels) {
        if (Result<keys::LevelDerivedKey> key = keys::map_settings(name); key.has_value()) out.insert(static_cast<u64>(key.value().hash));
    }
    return out;
}

bool has_both_teams(std::span<const u32> ids) {
    const auto in = [&](u32 first) {
        return std::any_of(ids.begin(), ids.end(), [&](u32 id) { return id >= first && id < first + kTeamSlots; });
    };
    return in(0) && in(100);
}

// What the checklist counts, per actor and in totals. Totals are counted so that deleting one of two actors
// sharing a nodeid leaves the nodeid present. An edit adds and removes only the actors it touched.
class Census final : public model::ModeCensus {
public:
    Census(const ModeChecklist& checklist, std::span<const kits::CarriedSourceRow> carried,
           std::span<const std::string> map_settings_levels)
        : checklist_(checklist), map_settings_(map_settings_keys(map_settings_levels)) {
        for (const kits::CarriedSourceRow& row : carried) {
            const std::string type = row.table + std::string(kCrSuffix);
            carried_owners_[type].push_back(row.owner);
            carried_systems_[row.owner].push_back(static_cast<CsNameHash>(static_cast<u64>(rad_hash(type))));
        }
    }

    void add(const model::Actor& actor) override {
        const auto id = static_cast<u32>(actor.id);
        remove(actor.id);
        Entry e;
        e.nodeid = static_cast<u64>(actor.nodeid);
        e.identity = identity_of(actor);
        for (const model::ComponentInstance& c : actor.components) {
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(c.system);
            if (emitter == nullptr) continue;
            e.types.push_back(emitter->type_name);
            // A row in the actor's components is switched on; a parked (off) row is not here.
            if (emitter->type_name == kScriptType) {
                if (const std::optional<u64> asset = script_asset(*emitter, c)) e.scripts.push_back({*asset, actordata_targets(*emitter, c)});
            } else if (emitter->type_name == kBalanceType) {
                add_balance_files(*emitter, c, e.balance_files);
            } else if (emitter->type_name == kObjectiveTypes[0]) {
                const std::vector<u64> zones = zone_keys(*emitter, c);
                e.zones.insert(e.zones.end(), zones.begin(), zones.end());
            } else if (emitter->type_name == kTrackMoverType) {
                e.track_start = u64_field(c, "starttrackpoint.nodeid");
            } else if (emitter->type_name == kTrackPointType) {
                e.track_next = u64_field(c, "nexttrack.nodeid");
                e.track_final = (track_flags(c) & kTrackFinalFlag) != 0;
                e.track_event = u64_field(c, "completionevent").value_or(0);
            }
        }
        count_in(present_, e.nodeid);
        if (e.identity) count_in(identities_[*e.identity], e.nodeid);
        for (const std::string_view type : e.types) count_in(owners_of(type), e.nodeid);
        for (const Script& s : e.scripts) count_in(script_hosts_[s.asset], e.nodeid);
        for (const u64 file : e.balance_files) count_in(balance_files_, file);
        if (!e.scripts.empty()) script_actors_.insert(id);
        if (!e.zones.empty() || e.track_start || e.track_next) objective_links_.insert(id);
        entries_.emplace(id, std::move(e));
    }

    void remove(ActorId actor) override {
        const auto it = entries_.find(static_cast<u32>(actor));
        if (it == entries_.end()) return;
        const Entry& e = it->second;
        count_out(present_, e.nodeid);
        if (e.identity) {
            const auto held = identities_.find(*e.identity);
            count_out(held->second, e.nodeid);
            if (held->second.empty()) identities_.erase(held);
        }
        for (const std::string_view type : e.types) count_out(owners_of(type), e.nodeid);
        for (const Script& s : e.scripts) {
            const auto hosts = script_hosts_.find(s.asset);
            count_out(hosts->second, e.nodeid);
            if (hosts->second.empty()) script_hosts_.erase(hosts);
        }
        for (const u64 file : e.balance_files) count_out(balance_files_, file);
        script_actors_.erase(it->first);
        objective_links_.erase(it->first);
        entries_.erase(it);
    }

    // A role the checklist counts by identity (an identity: selector, from add_identity_roles) is held by that identity
    // alone: its table may be render-only, as the disc's trail is.
    void pick_role(std::string_view kit, std::string_view role, std::unordered_set<u64>& out) const {
        const auto is_role = [&](const RoleSelector& s) { return s.kit == kit && s.role == role; };
        const auto names_identity = [](const RoleSelector& s) { return s.selector.starts_with(kIdentitySelector); };
        const bool by_identity = !perf::mutant("role-by-table")
                              && std::ranges::any_of(checklist_.roles, [&](const RoleSelector& s) { return is_role(s) && names_identity(s); });
        for (const RoleSelector& s : checklist_.roles) {
            if (is_role(s) && names_identity(s) == by_identity) select(s.selector, out);
        }
    }

    void identity_holders(std::string_view identity, std::unordered_set<u64>& out) const {
        if (const auto it = identities_.find(identity); it != identities_.end()) {
            for (const auto& [nodeid, n] : it->second) out.insert(nodeid);
        }
    }

    model::ModeEvidence evidence(const model::ValidationContext& ctx) const override {
        const std::string_view parent_level = ctx.parent_level_name.value_or(std::string_view{});
        model::ModeEvidence out;
        out.parent_level = std::string(parent_level);
        const Result<keys::LevelDerivedKey> own = keys::map_settings(ctx.level_name);
        for (const auto& [file, n] : balance_files_) {
            out.lists_map_settings |= map_settings_.contains(file) || (own.has_value() && file == static_cast<u64>(own.value().hash));
        }
        std::unordered_set<u64> capture_volumes, payloads, balance_owners;
        owners(kObjectiveTypes[0], capture_volumes);
        owners(kObjectiveTypes[1], payloads);
        owners(kBalanceType, balance_owners);
        out.objectives = static_cast<u32>(capture_volumes.size() + payloads.size());
        if (const auto it = checklist_.parent_spawns.find(parent_level); it != checklist_.parent_spawns.end()) out.parent_spawn_ids = it->second;

        for (const ModeRequirement& r : checklist_.rows) {
            model::ModeRowResult row;
            if (!g_ignore_waived && std::ranges::find(ctx.waived_rows, r.id) != ctx.waived_rows.end()) continue;
            row.objective = r.objective;
            row.objective_present = r.objective == "capture_point" ? !capture_volumes.empty()
                                  : r.objective == "payload"       ? !payloads.empty()
                                                                    : true;
            row.mode = r.mode;
            row.id = r.id;
            row.kind = r.kind;
            row.subject = r.subject;
            row.sentence = r.sentence;
            row.kit = r.kit;
            row.severity = r.severity;
            row.min = r.min;
            u64 nodeid = 0;
            std::unordered_set<u64> found;
            if (r.kind == "role") {
                pick_role(r.kit, r.subject, found);
                row.have = static_cast<u32>(found.size());
            } else if (r.kind == "script") {
                select("script-hosts:" + r.subject, found);
                row.have = static_cast<u32>(found.size());
            } else if (r.kind == "identity") {
                identity_holders(r.subject, found);
                row.have = static_cast<u32>(found.size());
            } else if (r.kind == "balance-owner") {
                row.have = parse_u64_hex(r.subject, nodeid) && balance_owners.contains(nodeid) ? 1 : 0;
            } else if (r.kind == "level-fact") {
                const std::string_view want = std::string_view(r.subject).substr(std::string_view("parent=").size());
                row.have = parent_level == want ? 1 : 0;
                if (r.mode == model::StoredMode::Combat && out.team_spawn_parent.empty()) {
                    if (const auto it = checklist_.parent_spawns.find(want); it != checklist_.parent_spawns.end() && has_both_teams(it->second)) {
                        out.team_spawn_parent = std::string(want);
                    }
                }
            }
            out.rows.push_back(std::move(row));
        }
        objective_gaps(ctx, out.objective_gaps);
        return out;
    }

private:
    struct Script {
        u64              asset{};
        std::vector<u64> targets;
    };
    // A track link names a point by nodeid; 0 and the end sentinel name none.
    bool names_missing_point(std::optional<u64> link) const {
        return link && *link != 0 && *link != kTrackEnd && !present_.contains(*link);
    }

    // Delete unsets every link that named the deleted point, and the unset value is the end sentinel, so a deleted
    // point leaves a track that ends early rather than one naming a missing point. A whole track ends on its
    // IsFinalDestination point; a walk that stops anywhere else is cut (Kind::TrackCut on the cart or point it stops at).
    void track_cuts(std::vector<model::ObjectiveGap>& out) const {
        std::unordered_map<u64, const Entry*> points;
        for (const u32 id : objective_links_) {
            const Entry& e = entries_.at(id);
            if (e.track_next) points.try_emplace(e.nodeid, &e);
        }
        const auto stops = [](std::optional<u64> link) { return !link || *link == 0 || *link == kTrackEnd; };
        for (const u32 id : objective_links_) {
            const Entry& cart = entries_.at(id);
            if (!cart.track_start) continue;
            if (stops(cart.track_start)) {
                out.push_back({model::ObjectiveGap::Kind::TrackCut, cart.nodeid, kTrackEnd});
                continue;
            }
            std::unordered_set<u64> walked;
            for (u64 at = *cart.track_start; walked.insert(at).second;) {
                const auto point = points.find(at);
                if (point == points.end()) break;   // a missing point is TrackStart / TrackNext
                const Entry& p = *point->second;
                if (stops(p.track_next)) {
                    if (!p.track_final) out.push_back({model::ObjectiveGap::Kind::TrackCut, p.nodeid, kTrackEnd});
                    else if (p.track_event == 0 && !g_mutant_track_end_event_unread)
                        out.push_back({model::ObjectiveGap::Kind::TrackEndNoEvent, p.nodeid, 0});
                    break;
                }
                at = *p.track_next;
            }
        }
    }

    void objective_gaps(const model::ValidationContext& ctx, std::vector<model::ObjectiveGap>& out) const {
        using Kind = model::ObjectiveGap::Kind;
        for (const u32 id : objective_links_) {
            const Entry& e = entries_.at(id);
            if (ctx.shape_held) {
                for (const u64 zone : e.zones) {
                    if (!ctx.shape_held(zone)) out.push_back({Kind::CaptureZone, e.nodeid, zone});
                }
            }
            if (names_missing_point(e.track_start)) out.push_back({Kind::TrackStart, e.nodeid, *e.track_start});
            if (names_missing_point(e.track_next)) out.push_back({Kind::TrackNext, e.nodeid, *e.track_next});
        }
        track_cuts(out);
        std::ranges::sort(out, {}, [](const model::ObjectiveGap& g) { return std::tuple(g.nodeid, g.kind, g.target); });
    }
    struct Entry {
        u64                           nodeid{};
        std::vector<std::string_view> types;   // the emitter table's names, which outlive the census
        std::vector<Script>           scripts;
        std::vector<u64>              balance_files;
        std::optional<std::string>    identity;   // model::gameplay_identity: what the kits' Missing-only skip matches
        std::vector<u64>              zones;      // the capture volume's zone shapes
        std::optional<u64>            track_start, track_next;
        bool                          track_final{};
        u64                           track_event{};   // a track point's completionevent
    };

    // A carried row (a table the importer keeps without a layout) is still the actor's row in game, so it counts toward
    // which game-mode part the actor is: a disc whose flag row is carried is still the disc.
    std::optional<std::string> identity_of(const model::Actor& actor) const {
        std::optional<std::string> identity = model::gameplay_identity(actor);
        const auto carried = carried_systems_.find(static_cast<u64>(actor.nodeid));
        if (identity || carried == carried_systems_.end()) return identity;
        model::Actor with_carried = actor;
        for (const CsNameHash system : carried->second) {
            model::ComponentInstance row;
            row.system = system;
            with_carried.components.push_back(std::move(row));
        }
        return model::gameplay_identity(with_carried);
    }

    Counts& owners_of(std::string_view type_name) {
        const auto it = owners_.find(type_name);
        return it != owners_.end() ? it->second : owners_[std::string(type_name)];
    }

    // Component owners, and carried rows whose owner is still in the level.
    void owners(std::string_view type_name, std::unordered_set<u64>& out) const {
        if (const auto it = owners_.find(type_name); it != owners_.end()) {
            for (const auto& [nodeid, n] : it->second) out.insert(nodeid);
        }
        if (const auto it = carried_owners_.find(type_name); it != carried_owners_.end()) {
            for (const u64 nodeid : it->second) {
                if (present_.contains(nodeid)) out.insert(nodeid);
            }
        }
    }

    // The actors `selector` picks; recipes are checked by make_kits, so a malformed one picks nothing.
    void select(std::string_view selector, std::unordered_set<u64>& out) const {
        const std::size_t colon = selector.find(':');
        if (colon == std::string_view::npos) return;
        const std::string_view kind = selector.substr(0, colon), arg = selector.substr(colon + 1);
        u64 a = 0, b = 0;
        if (kind == "table") {
            owners(arg, out);
        } else if (kind == "script-hosts" && parse_u64_hex(arg, a)) {
            if (const auto it = script_hosts_.find(a); it != script_hosts_.end()) {
                for (const auto& [host, n] : it->second) out.insert(host);
            }
        } else if (kind == "script-targets" && arg.size() == 33 && parse_u64_hex(arg.substr(0, 16), a) && parse_u64_hex(arg.substr(17), b)) {
            for (const u32 id : script_actors_) {
                const Entry& e = entries_.at(id);
                if (e.nodeid != a) continue;
                for (const Script& s : e.scripts) {
                    if (s.asset != b) continue;
                    for (const u64 target : s.targets) {
                        if (target != a && present_.contains(target)) out.insert(target);
                    }
                }
            }
        } else if (kind == "actor" && parse_u64_hex(arg, a) && present_.contains(a)) {
            out.insert(a);
        } else if (kind == "identity") {
            identity_holders(arg, out);
        }
    }

    const ModeChecklist&                                 checklist_;
    std::unordered_set<u64>                              map_settings_;
    std::map<std::string, std::vector<u64>, std::less<>> carried_owners_;
    std::unordered_map<u64, std::vector<CsNameHash>>     carried_systems_;   // carried rows by owner
    std::unordered_map<u32, Entry>                       entries_;
    std::unordered_set<u32>                              script_actors_;
    std::unordered_set<u32>                              objective_links_;   // actors with zones or track links
    Counts                                               present_;
    std::map<std::string, Counts, std::less<>>           identities_;
    std::map<std::string, Counts, std::less<>>           owners_;
    std::unordered_map<u64, Counts>                      script_hosts_;
    Counts                                               balance_files_;
};

}  // namespace

Result<ModeChecklist> parse_mode_checklist(std::string_view requirements_tsv,
                                           std::span<const std::pair<std::string, std::string>> recipes,
                                           std::string_view parent_spawns_tsv) {
    ModeChecklist out;
    const std::vector<std::string_view> req_lines = lines_of(requirements_tsv);
    const std::string kHeader = "mode\tobjective\tid\tkind\tsubject\tmin\tseverity\tsentence\tkit";
    if (req_lines.empty() || req_lines.front() != kHeader) {
        return refuse("MODE.DATA.HEADER", "requirements.tsv does not start with the header `" + kHeader + "`. " + std::string(echo::kits::damaged_kit_advice()));
    }
    static const std::set<std::string, std::less<>> kKinds{"role", "identity", "script", "level-fact", "balance-owner"};
    for (std::size_t i = 1; i < req_lines.size(); ++i) {
        if (req_lines[i].empty()) continue;
        const std::string where = "requirements.tsv line " + std::to_string(i + 1);
        const std::vector<std::string> c = split(req_lines[i], '\t');
        if (c.size() != 9) return refuse("MODE.DATA.ROW", where + " has " + std::to_string(c.size()) + " columns, not 9.");
        ModeRequirement r;
        const std::optional<model::StoredMode> mode = mode_of(c[0]);
        if (!mode) return refuse("MODE.DATA.ROW", where + " names the mode `" + c[0] + "`, not arena, combat or social.");
        r.mode = *mode;
        r.objective = c[1];
        r.id = c[2];
        r.kind = c[3];
        r.subject = c[4];
        if (!kKinds.contains(r.kind)) return refuse("MODE.DATA.ROW", where + " has the unknown kind `" + r.kind + "`.");
        if (r.kind == "level-fact" && !r.subject.starts_with("parent=")) {
            return refuse("MODE.DATA.ROW", where + ": this build checks only the parent= level fact, not `" + r.subject + "`.");
        }
        if (!parse_u32(c[5], r.min) || r.min == 0) return refuse("MODE.DATA.ROW", where + " has the minimum `" + c[5] + "`.");
        if (c[6] == "blocking") r.severity = Severity::Blocking;
        else if (c[6] == "warning") r.severity = Severity::Warning;
        else return refuse("MODE.DATA.ROW", where + " has the severity `" + c[6] + "`, not blocking or warning.");
        r.sentence = c[7];
        r.kit = c[8];
        if (r.id.empty() || r.sentence.empty() || r.kit.empty()) return refuse("MODE.DATA.ROW", where + " leaves the id, sentence or kit empty.");
        out.rows.push_back(std::move(r));
    }
    for (const auto& [kit, text] : recipes) {
        for (const std::string_view line : lines_of(text)) {
            if (line.starts_with("source\t")) out.kit_sources.emplace_back(line.substr(7));
            if (!line.starts_with("root\t")) continue;
            const std::vector<std::string> c = split(line, '\t');
            if (c.size() < 3) return refuse("MODE.DATA.RECIPE", "recipe " + kit + " has a `root` line with no selector.");
            out.roles.push_back({kit, c[1], c[2]});
        }
    }
    for (const ModeRequirement& r : out.rows) {
        if (r.kind != "role") continue;
        const bool known = std::any_of(out.roles.begin(), out.roles.end(), [&](const RoleSelector& s) { return s.kit == r.kit && s.role == r.subject; });
        if (!known) return refuse("MODE.DATA.ROLE", "requirement " + r.id + " counts the role " + r.subject + ", which recipe " + r.kit + " never roots.");
    }
    const std::vector<std::string_view> spawn_lines = lines_of(parent_spawns_tsv);
    for (std::size_t i = 0; i < spawn_lines.size(); ++i) {
        if (spawn_lines[i].empty() || spawn_lines[i].front() == '#' || spawn_lines[i].starts_with("level\t")) continue;
        const std::vector<std::string> c = split(spawn_lines[i], '\t');
        const std::string where = "parent_spawns.tsv line " + std::to_string(i + 1);
        if (c.size() != 2 || c[0].empty()) return refuse("MODE.DATA.SPAWNS", where + " is not `level<TAB>ids`.");
        std::vector<u32>& ids = out.parent_spawns[c[0]];
        for (const std::string& id : split(c[1], ',')) {
            u32 v = 0;
            if (!parse_u32(id, v)) return refuse("MODE.DATA.SPAWNS", where + " has the spawn id `" + id + "`.");
            ids.push_back(v);
        }
    }
    return out;
}

namespace {

// A root role whose kit member carries a gameplay identity the checklist counts (the disc member is "the disc", which
// ARENA.DISC counts) is counted by that identity: Census::pick_role reads this identity: selector, not the table.
void add_identity_roles(ModeChecklist& checklist, const std::string& kit, const kits::Kit& built) {
    for (const kits::Member& m : built.members) {
        const std::optional<kits::Role> role = kits::root_role(m.why);
        if (!role || !m.identity) continue;
        const bool counted = std::ranges::any_of(checklist.rows, [&](const ModeRequirement& r) {
            return r.kit == kit && r.kind == "identity" && r.subject == *m.identity;
        });
        if (!counted) continue;
        RoleSelector by_identity{kit, std::string(kits::role_token(*role)), std::string(kIdentitySelector) + *m.identity};
        const bool known = std::ranges::any_of(checklist.roles, [&](const RoleSelector& s) {
            return s.kit == by_identity.kit && s.role == by_identity.role && s.selector == by_identity.selector;
        });
        if (!known) checklist.roles.push_back(std::move(by_identity));
    }
}

}  // namespace

Result<ModeChecklist> load_mode_checklist(const std::filesystem::path& kits_dir) {
    const std::filesystem::path modes = kits_dir.parent_path() / "modes";
    const std::filesystem::path requirements = modes / "requirements.tsv";
    if (!std::filesystem::is_regular_file(requirements)) return refuse("MODE.DATA.MISSING", echo::path_utf8(requirements) + " is missing. " + std::string(echo::kits::damaged_kit_advice()));
    std::vector<std::pair<std::string, std::string>> recipes;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(kits_dir / "recipes", ec)) {
        if (entry.path().extension() == ".tsv") recipes.emplace_back(echo::path_utf8(entry.path().stem()), read_text(entry.path()));
    }
    std::sort(recipes.begin(), recipes.end());
    Result<ModeChecklist> parsed = parse_mode_checklist(read_text(requirements), recipes, read_text(modes / "parent_spawns.tsv"));
    if (!parsed.has_value()) return parsed;
    ModeChecklist checklist = std::move(parsed.value());
    for (const auto& [kit, text] : recipes) {
        const std::filesystem::path file = kits_dir / (kit + ".tsv");
        if (!std::filesystem::is_regular_file(file)) continue;   // make_kits has not built this recipe: its roles count by selector
        const Result<kits::Kit> built = kits::parse_kit(read_text(file));
        // An unreadable kit file is refused by its own kit (KIT.FILE), so it must not block every other kit: its
        // roles count by selector, as an unbuilt recipe's do.
        if (!built.has_value()) continue;
        add_identity_roles(checklist, kit, built.value());
    }
    return checklist;
}

std::vector<u32> spawn_ids(const model::Document& doc) {
    std::vector<u32> ids;
    for (const model::gameplay::Spawn& s : model::gameplay::read_gameplay(doc).spawns) ids.push_back(s.id);
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::string parent_spawns_text(std::vector<std::pair<std::string, std::vector<u32>>> rows) {
    std::erase_if(rows, [](const auto& row) { return row.second.empty(); });
    std::sort(rows.begin(), rows.end());
    std::string out = "# The spawn ids each stock level holds: make_kits' corpus census (make_kits --check compares it). A combat\n"
                      "# map counts its parent's spawns in its shared pool (FROMSCRATCH K7).\nlevel\tspawn_ids\n";
    for (const auto& [name, ids] : rows) {
        out += name + "\t";
        for (std::size_t i = 0; i < ids.size(); ++i) out += (i ? "," : "") + std::to_string(ids[i]);
        out += "\n";
    }
    return out;
}

void plant_ignore_waived_for_test(bool on) { g_ignore_waived = on; }

std::unique_ptr<model::ModeCensus> mode_census(const ModeChecklist& checklist, std::span<const kits::CarriedSourceRow> carried,
                                               std::span<const std::string> map_settings_levels) {
    return std::make_unique<Census>(checklist, carried, map_settings_levels);
}

namespace {

std::vector<RoleCount> required_roles(const ModeChecklist& checklist, std::string_view kit) {
    std::vector<RoleCount> out;
    const auto counted = [&](std::string_view role, u32 min) {
        const auto it = std::ranges::find(out, role, &RoleCount::role);
        if (it == out.end()) out.push_back({std::string(role), min, {}});
        else it->min = std::max(it->min, min);
    };
    for (const ModeRequirement& r : checklist.rows) {
        if (r.kit != kit) continue;
        for (const RoleSelector& s : checklist.roles) {
            if (s.kit != kit) continue;
            if ((r.kind == "role" && s.role == r.subject) || (r.kind == "script" && s.selector == "script-hosts:" + r.subject)) counted(s.role, r.min);
        }
    }
    return out;
}

void pick_holders(const ModeChecklist& checklist, std::string_view kit, const model::Document& doc,
                  std::span<const kits::CarriedSourceRow> carried, std::vector<RoleCount>& roles) {
    if (roles.empty()) return;
    Census census(checklist, carried, {});
    for (const model::Actor& a : doc.actors) census.add(a);
    for (RoleCount& role : roles) {
        census.pick_role(kit, role.role, role.holders);
    }
}

}  // namespace

std::vector<RoleCount> counted_roles(const ModeChecklist& checklist, std::string_view kit, const model::Document& doc,
                                     std::span<const kits::CarriedSourceRow> carried) {
    std::vector<RoleCount> out = required_roles(checklist, kit);
    pick_holders(checklist, kit, doc, carried, out);
    return out;
}

std::vector<std::vector<RoleCount>> held_roles(const ModeChecklist& checklist, std::span<const std::string_view> kits, const model::Document& doc,
                                               std::span<const kits::CarriedSourceRow> carried) {
    Census census(checklist, carried, {});
    for (const model::Actor& a : doc.actors) census.add(a);
    std::vector<std::vector<RoleCount>> out;
    for (const std::string_view kit : kits) {
        std::vector<RoleCount>& roles = out.emplace_back(required_roles(checklist, kit));
        for (const RoleSelector& s : checklist.roles) {
            if (s.kit == kit && std::ranges::find(roles, s.role, &RoleCount::role) == roles.end()) roles.push_back({s.role, 0, {}});
        }
        for (RoleCount& role : roles) census.pick_role(kit, role.role, role.holders);
    }
    return out;
}

model::StoredMode level_mode(const model::Document& doc, std::span<const std::string> map_settings_levels) {
    if (doc.level.mode != model::StoredMode::Unset) return doc.level.mode;
    const std::unordered_set<u64> settings = map_settings_keys(map_settings_levels);
    bool lists_map_settings = false;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& c : a.components) {
            const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
            if (e == nullptr || e->type_name != kBalanceType) continue;
            std::vector<u64> files;
            add_balance_files(*e, c, files);
            lists_map_settings |= std::any_of(files.begin(), files.end(), [&](u64 f) { return settings.contains(f); });
        }
    }
    return model::inferred_mode(!model::gameplay::read_gameplay(doc).goals.empty(), lists_map_settings);
}

}  // namespace echo::persist
