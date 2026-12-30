#include <ui/tube_assembly.hpp>
#include <ui/object_names.hpp>
#include <ui/app_jobs.hpp>

#include <echo/scripting/lift_stop.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>

#include <echo/document-model/kit.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/kit_insert.hpp>

#include <ui/controller.hpp>
#include <ui/game_names.hpp>
#include <ui/generated_content.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/graph_literals.hpp>
#include <ui/script_instances.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/views.hpp>

namespace echo::ui::tubes {
namespace {

Diagnostic diag(Severity s, std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{s, std::move(code), std::move(message), std::move(subject), std::nullopt};
}

std::optional<u64> parse_hex64(std::string_view s) {
    if (s.empty() || s.size() > 16) return std::nullopt;
    u64 v = 0;
    for (const char c : s) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return std::nullopt;
        v = (v << 4) | static_cast<u64>(d);
    }
    return v;
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= line.size(); ++i) {
        if (i == line.size() || line[i] == '\t') {
            cells.push_back(line.substr(start, i - start));
            start = i + 1;
        }
    }
    return cells;
}

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
f32  length(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

// World up is +Y (FWR-24 erratum: the engine's convention), so a turn is about Y.
Quat yaw_quat(f32 deg) {
    const f32 half = deg * 3.14159265358979f / 360.f;
    return {0.f, std::sin(half), 0.f, std::cos(half)};
}
Quat mul(Quat a, Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Vec3 rotate(Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t{2.f * (u.y * v.z - u.z * v.y), 2.f * (u.z * v.x - u.x * v.z), 2.f * (u.x * v.y - u.y * v.x)};
    return {v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
            v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}

const CsNameHash kExitWaypoint = static_cast<CsNameHash>(rad_hash("CR15NetAIWaypointCRWin10"));

struct ActorIndex {
    std::unordered_map<u32, std::size_t> by_id;
    std::unordered_map<u64, std::size_t> by_nodeid;
    std::unordered_map<u32, std::vector<u32>> children;
    explicit ActorIndex(const model::Document& doc) {
        for (std::size_t i = 0; i < doc.actors.size(); ++i) {
            const model::Actor& a = doc.actors[i];
            by_id.emplace(static_cast<u32>(a.id), i);
            by_nodeid.emplace(static_cast<u64>(a.nodeid), i);
            if (a.parent) children[static_cast<u32>(*a.parent)].push_back(static_cast<u32>(a.id));
        }
    }
};

bool owns(const model::Actor& a, CsNameHash system) {
    return std::ranges::any_of(a.components, [&](const model::ComponentInstance& c) { return c.system == system; });
}

// "blue_tube3" / "orange_tube3" as ARENA.TUBES names them (requirements.tsv).
std::optional<std::pair<Team, u32>> team_from_name(std::string_view name) {
    for (const auto& [prefix, team] : {std::pair{std::string_view{"blue_tube"}, Team::Blue}, std::pair{std::string_view{"orange_tube"}, Team::Orange}}) {
        if (!name.starts_with(prefix)) continue;
        u32 n = 0;
        std::size_t i = prefix.size();
        for (; i < name.size() && name[i] >= '0' && name[i] <= '9'; ++i) n = n * 10 + static_cast<u32>(name[i] - '0');
        if (i > prefix.size() && n > 0) return std::pair{team, n};
    }
    return std::nullopt;
}

}  // namespace

std::string_view team_name(Team t) noexcept { return t == Team::Blue ? "Blue" : "Orange"; }

Role role_of(const kits::Why& why) noexcept {
    switch (why.kind) {
        case kits::WhyKind::Root:
            if (why.role == kits::Role::Launcher) return Role::Launcher;
            if (why.role == kits::Role::SoundHost) return Role::SoundHost;
            return Role::Other;
        case kits::WhyKind::ChildOf: return Role::ChildOf;
        case kits::WhyKind::ParentOf: return Role::ParentOf;
        default: return Role::Other;
    }
}

Role role_of(std::string_view why) noexcept {
    if (why.starts_with("root:launcher")) return Role::Launcher;
    if (why.starts_with("root:sound-host")) return Role::SoundHost;
    if (why.starts_with("child-of")) return Role::ChildOf;
    if (why.starts_with("parent-of")) return Role::ParentOf;
    return Role::Other;
}

TubeData parse_tube_data(std::string_view text, std::string_view file) {
    TubeData out;
    u32 line_no = 0;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string_view line = text.substr(at, end - at);
        at = end + 1;
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') {
            if (end == text.size()) break;
            continue;
        }
        const std::string where = std::string(file) + ":" + std::to_string(line_no);
        const std::vector<std::string_view> c = split_tabs(line);
        if (c[0] == "kit" && c.size() == 3) {
            if (c[1].empty() || c[2].empty()) out.status.add(diag(Severity::Blocking, "TUBES.DATA.KIT", "A kit row needs a kit key and a reason.", where));
            else out.kits.emplace_back(c[1]);
        } else if (c[0] == "launcher" && c.size() == 3) {
            const std::optional<u64> script = parse_hex64(c[1]);
            if (!script || c[2].empty()) out.status.add(diag(Severity::Blocking, "TUBES.DATA.LAUNCHER", "A launcher row needs a script id and a reason.", where));
            else out.launchers.push_back(*script);
        } else if (c[0] == "shared" && c.size() == 4) {
            const std::optional<u64> member = parse_hex64(c[2]);
            if (c[1].empty() || !member || c[3].empty()) out.status.add(diag(Severity::Blocking, "TUBES.DATA.SHARED", "A shared row needs a kit, a member id and a reason.", where));
            else out.shared.push_back({std::string(c[1]), *member, std::string(c[3]), line_no});
        } else {
            out.status.add(diag(Severity::Blocking, "TUBES.DATA.ROW", "Each row is 'kit <kit> <why>', 'launcher <script> <why>' or 'shared <kit> <member> <why>'.", where));
        }
        if (end == text.size()) break;
    }
    if (out.kits.empty() && out.status.ok())
        out.status.add(diag(Severity::Blocking, "TUBES.DATA.NO_KIT", "The table names no tubes kit, so no tube member can be found.", std::string(file)));
    if (out.launchers.empty() && out.status.ok())
        out.status.add(diag(Severity::Blocking, "TUBES.DATA.NO_LAUNCHER", "The table names no launcher script, so no tube can be found.", std::string(file)));
    return out;
}

TubeData load_tube_data(const std::filesystem::path& data_dir) {
    const std::filesystem::path path = data_dir / "objects" / "tube_shared.tsv";
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        TubeData out;
        out.status.add(diag(Severity::Blocking, "TUBES.DATA.MISSING", "The launch tube table is missing; reinstall the editor's data.", echo::path_utf8(path)));
        return out;
    }
    std::stringstream text;
    text << in.rdbuf();
    return parse_tube_data(text.str(), "data/objects/tube_shared.tsv");
}

std::unordered_set<u64> shared_pieces(const TubeData& data, const kits::Kit& kit, const model::Document& source) {
    std::unordered_set<u64> shared;
    const ActorIndex index(source);
    // The member and the parents it hangs under, itself first.
    const auto chain = [&](u64 member) {
        std::vector<u64> out;
        for (auto at = index.by_nodeid.find(member); at != index.by_nodeid.end();) {
            const model::Actor& a = source.actors[at->second];
            out.push_back(static_cast<u64>(a.nodeid));
            const auto up = a.parent ? index.by_id.find(static_cast<u32>(*a.parent)) : index.by_id.end();
            at = up == index.by_id.end() ? index.by_nodeid.end() : index.by_nodeid.find(static_cast<u64>(source.actors[up->second].nodeid));
        }
        return out;
    };
    for (const SharedRow& row : data.shared) {
        if (row.kit != kit.key) continue;
        for (const u64 link : chain(row.member)) shared.insert(link);
    }
    for (const kits::Member& m : kit.members) {
        if (std::ranges::any_of(chain(m.nodeid), [&](u64 link) { return shared.contains(link); })) shared.insert(m.nodeid);
    }
    return shared;
}

Result<kits::Kit> one_more_tube(const TubeData& data, const kits::Kit& kit, const model::Document& level, const model::Document& source) {
    Result<std::unordered_map<u64, u64>> names = persist::held_aliases(level);
    if (!names.has_value()) return std::vector<Diagnostic>(names.diagnostics().begin(), names.diagnostics().end());
    const std::unordered_set<u64> shared = shared_pieces(data, kit, source);
    const bool shared_here = std::ranges::any_of(data.shared, [&](const SharedRow& row) {
        return row.kit == kit.key && model::find_actor_by_nodeid(level, static_cast<ActorNameHash>(row.member)) != nullptr;
    });
    kits::Kit out = kit;
    if (shared_here) std::erase_if(out.members, [&](const kits::Member& m) { return shared.contains(m.nodeid); });
    for (kits::Member& m : out.members) {
        if (!shared.contains(m.nodeid)) m.naming = kits::Naming::Mint;
    }
    std::erase_if(out.aliases, [&](const auto& alias) { return names.value().contains(alias.first); });
    return out;
}

std::vector<ActorId> placed_tube(const model::Document& doc, ActorId piece) {
    const auto placed_as = [](const model::Actor& a) -> std::optional<u32> {
        if (!persistence::is_minted_name(a.name)) return std::nullopt;
        const std::optional<persistence::MintedName> name = persistence::parse_minted(a.name);
        return name && name->kit.text == kOneTubeKit ? std::optional(name->counter) : std::nullopt;
    };
    const model::Actor*      picked = model::find_actor(doc, piece);
    const std::optional<u32> tube = picked != nullptr ? placed_as(*picked) : std::nullopt;
    std::vector<ActorId>     out;
    if (!tube) return out;
    for (const model::Actor& a : doc.actors) {
        if (placed_as(a) == tube) out.push_back(a.id);
    }
    return out;
}

std::string member_name(const model::Document& doc, ActorId id) {
    for (const model::Actor& a : doc.actors) {
        if (a.id == id) return shown_object_name(a);
    }
    return "an object that no longer exists";
}

Assembly assemble(const AssemblyInput& in) {
    Assembly out;
    const model::Document& doc = in.doc;
    const ActorIndex index(doc);
    std::unordered_map<u32, const KitMember*> member_of;
    for (const KitMember& m : in.members) member_of.emplace(static_cast<u32>(m.actor), &m);
    const auto position = [&](u32 id) { return doc.actors[index.by_id.at(id)].transform.pos; };

    // Rule 0: listed shared members, before anything else; they never wait for lifts.
    std::unordered_set<u32> shared;
    if (!detail::g_mutant_shared_nearest) {
        for (const SharedRow& row : in.data.shared) {
            for (const KitMember& m : in.members) {
                if (m.kit != row.kit || m.member != row.member) continue;
                if (shared.insert(static_cast<u32>(m.actor)).second) out.shared_why.emplace(static_cast<u32>(m.actor), row.why);
            }
        }
    }

    // Rule 1: one tube per launcher host, read from the document's script rows (no lift needed).
    std::vector<u32> seeds;
    for (const u64 launcher : in.data.launchers) {
        for (const auto& v : script::script_instances_of(doc, launcher)) {
            const u32 host = static_cast<u32>(v.host);
            if (index.by_id.contains(host) && std::ranges::find(seeds, host) == seeds.end()) seeds.push_back(host);
        }
    }
    if (seeds.empty()) return out;
    std::ranges::sort(seeds, [&](u32 a, u32 b) { return index.by_id.at(a) < index.by_id.at(b); });

    std::unordered_map<u32, std::vector<std::size_t>> tubes_of;   // actor -> every tube a rule put it in
    const auto join = [&](u32 actor, std::size_t tube) {
        if (shared.contains(actor)) return false;
        std::vector<std::size_t>& in_tubes = tubes_of[actor];
        if (std::ranges::find(in_tubes, tube) != in_tubes.end()) return false;
        in_tubes.push_back(tube);
        return true;
    };
    for (std::size_t t = 0; t < seeds.size(); ++t) join(seeds[t], t);

    // Rule 2: the seed's ancestors and descendants that are tubes-kit members.
    for (std::size_t t = 0; t < seeds.size(); ++t) {
        for (std::optional<ActorId> up = doc.actors[index.by_id.at(seeds[t])].parent; up; up = doc.actors[index.by_id.at(static_cast<u32>(*up))].parent) {
            if (!index.by_id.contains(static_cast<u32>(*up))) break;
            if (member_of.contains(static_cast<u32>(*up))) join(static_cast<u32>(*up), t);
        }
        std::vector<u32> down{seeds[t]};
        while (!down.empty()) {
            const u32 at = down.back();
            down.pop_back();
            if (const auto kids = index.children.find(at); kids != index.children.end()) {
                for (const u32 kid : kids->second) {
                    if (member_of.contains(kid)) join(kid, t);
                    down.push_back(kid);
                }
            }
        }
    }

    // Rule 3: tubes-kit members named by literal in scripts hosted on the tube's members, to closure.
    out.lifts_in = in.script_refs != nullptr && in.kit_read;
    if (out.lifts_in) {
        for (std::size_t t = 0; t < seeds.size(); ++t) {
            std::vector<u32> work;
            for (const auto& [actor, in_tubes] : tubes_of)
                if (std::ranges::find(in_tubes, t) != in_tubes.end()) work.push_back(actor);
            while (!work.empty()) {
                const u32 host = work.back();
                work.pop_back();
                const auto refs = in.script_refs->find(host);
                if (refs == in.script_refs->end()) continue;
                for (const u64 name : refs->second) {
                    const auto named = index.by_nodeid.find(name);
                    if (named == index.by_nodeid.end()) continue;
                    const u32 actor = static_cast<u32>(doc.actors[named->second].id);
                    if (!member_of.contains(actor) && !detail::g_mutant_rule3_nonmember) continue;
                    if (join(actor, t)) work.push_back(actor);
                }
            }
        }
    }

    // Rule 4: remaining launcher and sound-host roots join a clearly nearest seed.
    for (const KitMember& m : in.members) {
        const u32 actor = static_cast<u32>(m.actor);
        if (shared.contains(actor) || tubes_of.contains(actor) || !index.by_id.contains(actor)) continue;
        if (m.role != Role::Launcher && m.role != Role::SoundHost) continue;
        f32 best = std::numeric_limits<f32>::max(), second = best;
        std::size_t best_tube = 0;
        for (std::size_t t = 0; t < seeds.size(); ++t) {
            const f32 d = length(sub(position(actor), position(seeds[t])));
            if (d < best) {
                second = best;
                best = d;
                best_tube = t;
            } else if (d < second) {
                second = d;
            }
        }
        if (best < kNearestMaxMetres && best < kNearestMaxFraction * second) join(actor, best_tube);
    }

    // Rule 5: a member two tubes claim is shared by both and moved by neither.
    for (const auto& [actor, in_tubes] : tubes_of) {
        if (in_tubes.size() > 1 && shared.insert(actor).second) out.shared_why.emplace(actor, "Two tubes' scripts or hierarchy both reach it, so it belongs to both.");
    }

    // Team and number: from the seed's name, else from its side of the level's mirror plane.
    Vec3 centre{};
    Vec3 lo{std::numeric_limits<f32>::max(), 0.f, std::numeric_limits<f32>::max()}, hi{-lo.x, 0.f, -lo.z};
    for (const u32 s : seeds) {
        const Vec3 p = position(s);
        centre = add(centre, p);
        lo = {std::min(lo.x, p.x), 0.f, std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), 0.f, std::max(hi.z, p.z)};
    }
    centre = {centre.x / static_cast<f32>(seeds.size()), 0.f, centre.z / static_cast<f32>(seeds.size())};
    const bool long_x = hi.x - lo.x >= hi.z - lo.z;
    out.tubes.resize(seeds.size());
    std::vector<std::size_t> unnamed;
    for (std::size_t t = 0; t < seeds.size(); ++t) {
        Tube& tube = out.tubes[t];
        tube.seed = static_cast<ActorId>(seeds[t]);
        if (const auto named = team_from_name(doc.actors[index.by_id.at(seeds[t])].name)) {
            tube.team = named->first;
            tube.index = named->second;
        } else {
            const Vec3 p = position(seeds[t]);
            tube.team = (long_x ? p.x - centre.x : p.z - centre.z) < 0.f ? Team::Blue : Team::Orange;
            unnamed.push_back(t);
        }
    }
    std::ranges::sort(unnamed, [&](std::size_t a, std::size_t b) {
        const Vec3 pa = position(seeds[a]), pb = position(seeds[b]);
        return long_x ? pa.z < pb.z : pa.x < pb.x;
    });
    for (const std::size_t t : unnamed) {
        u32 n = 1;
        while (std::ranges::any_of(out.tubes, [&](const Tube& o) { return &o != &out.tubes[t] && o.team == out.tubes[t].team && o.index == n; })) ++n;
        out.tubes[t].index = n;
    }

    for (std::size_t t = 0; t < seeds.size(); ++t) out.tubes[t].members.push_back(static_cast<ActorId>(seeds[t]));
    // FWR-68: a copy's tubes.move_whole record has no identity a rebuild can find once its launcher script is removed.
    for (std::size_t t = 0; t < seeds.size(); ++t) {
        if (member_of.contains(seeds[t]) || detail::g_mutant_copied_seed_moves) continue;
        out.tubes[t].refusal_code = "TUBES.NOT_KIT_LAUNCHER";
        out.tubes[t].move_refusal = member_name(doc, static_cast<ActorId>(seeds[t])) +
                                    " runs the launcher script but is not part of a tubes kit (a copy, or placed another way), so its tube "
                                    "cannot be moved as one. Move and Turn here act on the selected object only.";
    }
    // Overlapping tube kits (arena_tubes and arena_tubes_single) both hold the same arena actors: each actor counts once.
    std::unordered_set<u32> listed;
    for (const KitMember& m : in.members) {
        const u32 actor = static_cast<u32>(m.actor);
        if (!shared.contains(actor) && !tubes_of.contains(actor) && listed.insert(actor).second) out.unassigned.push_back(m.actor);
    }
    // A tube holds exactly what the rules joined to it, so each rule's own guard decides membership.
    for (const model::Actor& a : doc.actors) {
        const u32 actor = static_cast<u32>(a.id);
        const auto it = tubes_of.find(actor);
        if (it == tubes_of.end() || shared.contains(actor)) continue;
        const std::size_t t = it->second.front();
        if (seeds[t] != actor) out.tubes[t].members.push_back(a.id);
    }
    for (std::size_t t = 0; t < out.tubes.size(); ++t) {
        Tube& tube = out.tubes[t];
        for (const ActorId id : tube.members) {
            out.tube_of.emplace(static_cast<u32>(id), t);
            const model::Actor& a = doc.actors[index.by_id.at(static_cast<u32>(id))];
            if (!tube.exit && owns(a, kExitWaypoint)) tube.exit = id;
            if (!tube.platform && model::has_platform_rows(a)) tube.platform = id;
        }
    }
    for (const u32 s : shared) {
        out.shared.push_back(static_cast<ActorId>(s));
        if (!out.tube_of.contains(s) && !out.tubes.empty()) out.tube_of.emplace(s, 0);
    }
    std::ranges::sort(out.shared, {}, [](ActorId id) { return static_cast<u32>(id); });

    if (in.kit_read && !in.kit_problems.empty()) {
        std::string why;
        for (const std::string& p : in.kit_problems) why += (why.empty() ? "" : "; ") + p;
        out.refusal_code = "TUBES.KIT_UNREADABLE";
        out.move_refusal = "The tube kit could not be read: " + why + ". Move and Turn here act on the selected object only.";
    } else if (!in.kit_read || in.script_refs == nullptr) {
        out.refusal_code = "TUBES.NOT_READY";
        out.move_refusal = "Reading the tube scripts... The whole tube can be moved once they are read.";
    } else if (!in.unreadable.empty()) {
        std::string names;
        for (const std::string& n : in.unreadable) names += (names.empty() ? "" : ", ") + n;
        out.refusal_code = "TUBES.UNREADABLE";
        out.move_refusal = "A script on this tube could not be read: " + names + "; the tube cannot be moved as one.";
    } else if (!out.unassigned.empty()) {
        // FWR-14: rules 0-5 cannot tell this level's tubes apart; act on the selected object only, and say why.
        out.refusal_code = "TUBES.NOT_GROUPED";
        out.move_refusal = std::to_string(out.unassigned.size()) + " of the tube kit's objects, such as " +
                           member_name(doc, out.unassigned.front()) +
                           ", belong to no single tube (listed under \"Not in any tube\"), so the tube cannot be moved as one. "
                           "Move and Turn here act on the selected object only.";
    }
    if (detail::g_mutant_move_before_lifts && out.refusal_code == "TUBES.NOT_READY") {
        out.refusal_code.clear();
        out.move_refusal.clear();
    }
    return out;
}

const Tube* tube_for(const Assembly& a, ActorId id) {
    const auto it = a.tube_of.find(static_cast<u32>(id));
    return it == a.tube_of.end() ? nullptr : &a.tubes[it->second];
}

bool is_shared(const Assembly& a, ActorId id) {
    return std::ranges::binary_search(a.shared, static_cast<u32>(id), {}, [](ActorId v) { return static_cast<u32>(v); });
}

std::vector<WholeMove> whole_tube_moves(const model::Document& doc, const Assembly& a, const Tube& tube, Vec3 offset, f32 yaw_deg) {
    const ActorIndex index(doc);
    std::unordered_set<u32> moving;
    for (const ActorId id : tube.members) moving.insert(static_cast<u32>(id));
    if (detail::g_mutant_shared_moved)
        for (const ActorId id : a.shared) moving.insert(static_cast<u32>(id));
    if (const auto own = a.tube_of.find(static_cast<u32>(tube.seed)); detail::g_mutant_cross_group && own != a.tube_of.end() && a.tubes.size() > 1)
        for (const ActorId id : a.tubes[(own->second + 1) % a.tubes.size()].members) moving.insert(static_cast<u32>(id));
    const auto seed_at = index.by_id.find(static_cast<u32>(tube.seed));
    if (seed_at == index.by_id.end()) return {};
    const Vec3 pivot = doc.actors[seed_at->second].transform.pos;
    const Quat turn  = yaw_quat(yaw_deg);
    std::vector<WholeMove> out;
    for (const u32 id : moving) {
        const auto at = index.by_id.find(id);
        if (at == index.by_id.end()) continue;
        const model::Actor& actor = doc.actors[at->second];
        if (actor.parent && moving.contains(static_cast<u32>(*actor.parent))) continue;   // carried by its parent
        Trs after = actor.transform;
        after.pos = add(add(pivot, rotate(turn, sub(actor.transform.pos, pivot))), offset);
        after.rot = mul(turn, actor.transform.rot);
        out.push_back({actor.id, actor.transform, after});
    }
    std::ranges::sort(out, {}, [](const WholeMove& m) { return static_cast<u32>(m.id); });
    return out;
}

f32 seed_yaw_deg(const model::Document& doc, const Tube& tube) {
    for (const model::Actor& a : doc.actors) {
        if (a.id != tube.seed) continue;
        const Vec3 fwd = rotate(a.transform.rot, {0.f, 0.f, 1.f});
        return std::atan2(fwd.x, fwd.z) * 180.f / 3.14159265358979f;
    }
    return 0.f;
}

std::optional<std::pair<Vec3, Vec3>> flight_points(const model::Document& doc, const Tube& tube) {
    if (!tube.platform) return std::nullopt;
    for (const model::Actor& a : doc.actors) {
        if (a.id != *tube.platform) continue;
        for (const model::ComponentInstance& row : a.components) {
            const model::PlatformPointFields* f = model::platform_point_fields_of(row.system);
            if (f == nullptr) continue;
            std::optional<Vec3> begin, end;
            for (const auto& [field, value] : row.fields) {
                if (const Vec3* v = std::get_if<Vec3>(&value.v)) {
                    if (field == f->begin) begin = *v;
                    if (field == f->end) end = *v;
                }
            }
            if (begin && end) return std::pair{*begin, *end};
        }
    }
    return std::nullopt;
}

// The controller's cached reading. The kit, its source level and the hosted lifts are read on worker threads.
namespace {

struct KitRead {
    std::vector<kits::Kit>                                           kits;
    std::map<std::string, std::unique_ptr<importers::LoadedLevel>>  sources;
    std::vector<std::string>                                        problems;
};
struct LiftRead { std::unordered_map<u64, std::shared_ptr<const script::AuthoredGraph>> graphs; };

struct Reader {
    std::mutex                 mutex;
    std::filesystem::path      corpus, kits;
    std::shared_future<std::shared_ptr<KitRead>> kit_job;
    std::vector<u64>           lift_assets;
    std::shared_future<std::shared_ptr<LiftRead>> lift_job;
    TubeData                   data;
    bool                       data_loaded{};
    u64                        generation{~u64{0}};
    u64                        revision{~u64{0}};
    bool                       ready_at_revision{};
    Assembly                   cached;
};
Reader& reader() {
    static Reader r;
    return r;
}

template <class T> bool done(const std::shared_future<T>& f) {
    return f.valid() && f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

std::shared_ptr<KitRead> read_tube_kits(std::filesystem::path corpus, TubeData data) {
    auto out = std::make_shared<KitRead>();
    for (Result<kits::Kit>& k : kits::read_kits(EditorController::kits_directory())) {
        if (!k.has_value()) continue;
        if (!is_tube_kit(data, k.value().key)) continue;
        if (!out->sources.contains(k.value().source)) {
            if (corpus.empty()) {
                out->problems.push_back("no game files are open, so the level " + k.value().source + " that " + k.value().title + " comes from cannot be read");
                continue;
            }
            Result<std::unique_ptr<importers::LoadedLevel>> level = importers::import_level_document(corpus, k.value().source);
            if (!level.has_value()) {
                out->problems.push_back("the level " + k.value().source + " that " + k.value().title + " comes from could not be read");
                continue;
            }
            out->sources.emplace(k.value().source, std::move(level.value()));
        }
        out->kits.push_back(std::move(k.value()));
    }
    return out;
}

std::shared_ptr<LiftRead> read_lifts(std::filesystem::path corpus, std::vector<u64> assets) {
    auto out = std::make_shared<LiftRead>();
    const script::ScopedLiftStop stoppable(app_closing);
    for (const u64 asset : assets) {
        if (app_closing) break;
        out->graphs.emplace(asset, literals::equivalent_stock_graph(corpus, asset));
    }
    return out;
}

}  // namespace

const Assembly& tube_assembly(const EditorController& c) {
    Reader& r = reader();
    const std::lock_guard lock(r.mutex);
    if (!r.data_loaded) {
        r.data = load_tube_data(EditorController::data_folder_with("objects"));
        r.data_loaded = true;
    }
    const std::filesystem::path& corpus = c.session().corpus();
    // A map can be open before the kits are made from the game's files.
    if (std::filesystem::path kits = available_kits_dir(); r.corpus != corpus || r.kits != kits || !r.kit_job.valid()) {
        r.corpus = corpus;
        r.kits = std::move(kits);
        r.generation = ~u64{0};
        r.kit_job = ui::app_async(read_tube_kits, corpus, r.data).share();
        r.lift_job = {};
        r.lift_assets.clear();
    }
    const bool kit_read = done(r.kit_job);
    const bool lifts_settled = kit_read && (r.lift_assets.empty() || done(r.lift_job));
    if (c.document_generation() == r.generation && c.object_revision() == r.revision && r.ready_at_revision == lifts_settled) return r.cached;

    const model::Document& doc = c.document();
    std::vector<KitMember> members;
    std::vector<std::string> problems;
    if (kit_read) {
        const KitRead& kr = *r.kit_job.get();
        problems = kr.problems;
        std::unordered_map<u64, ActorId> by_nodeid;
        for (const model::Actor& a : doc.actors) by_nodeid.emplace(static_cast<u64>(a.nodeid), a.id);
        for (const kits::Kit& kit : kr.kits) {
            const auto source = kr.sources.find(kit.source);
            if (source == kr.sources.end()) continue;
            Result<std::unordered_map<u64, ActorNameHash>> held = persist::held_members(doc, kit, source->second->doc);
            if (!held.has_value()) continue;
            for (const kits::Member& m : kit.members) {
                const auto at = held.value().find(m.nodeid);
                if (at == held.value().end()) continue;
                const auto actor = by_nodeid.find(static_cast<u64>(at->second));
                if (actor != by_nodeid.end()) members.push_back({actor->second, m.nodeid, role_of(m.why), kit.key});
            }
        }
    }

    // The scripts hosted on tube members: what the lifts must cover before rules 3 and 5 run.
    std::vector<u64> assets;
    for (const KitMember& m : members)
        for (const u64 asset : script::script_assets_on(doc, m.actor))
            if (std::ranges::find(assets, asset) == assets.end()) assets.push_back(asset);
    std::ranges::sort(assets);
    if (kit_read && assets != r.lift_assets) {
        r.lift_assets = assets;
        // The lifts name these scripts, which the document walk does not reach: the snapshot names them as the main thread does.
        const foundation::IdNamerSources names{snapshot_id_names(doc, c.session().names(), assets), game_name_source(c.session().names_shared())};
        r.lift_job = ui::app_async([names, corpus, assets] {
                         const foundation::ScopedIdNamer scope(names);
                         return read_lifts(corpus, assets);
                     }).share();
    }

    std::unordered_map<u32, std::vector<u64>> refs;
    std::vector<std::string> unreadable;
    const bool nothing_to_lift = kit_read && assets.empty();
    // Read the job once: it can finish before the stamp below, which would stamp this not-ready reading as settled.
    const bool lift_done = done(r.lift_job);
    const bool lifts_in = nothing_to_lift || (kit_read && lift_done && literals::lifts_ready(corpus, assets));
    if (lifts_in && !nothing_to_lift) {
        const LiftRead& lr = *r.lift_job.get();
        for (const KitMember& m : members) {
            for (const u64 asset : script::script_assets_on(doc, m.actor)) {
                const auto g = lr.graphs.find(asset);
                if (g == lr.graphs.end() || g->second == nullptr) {
                    const std::string name = script_display_name(asset);
                    if (std::ranges::find(unreadable, name) == unreadable.end()) unreadable.push_back(name);
                    continue;
                }
                for (const literals::LiteralActorRef& ref : literals::literal_actor_refs(*g->second))
                    refs[static_cast<u32>(m.actor)].push_back(ref.actor_name);
            }
        }
    }
    const AssemblyInput input{doc, members, r.data, lifts_in ? &refs : nullptr, std::move(unreadable), kit_read, std::move(problems)};
    r.cached = assemble(input);
    if (!r.data.status.ok()) {
        r.cached.refusal_code = "TUBES.DATA";
        r.cached.move_refusal = r.data.status.diagnostics().front().message + " (" + r.data.status.diagnostics().front().subject + ")";
    }
    r.generation        = c.document_generation();
    r.revision          = c.object_revision();
    r.ready_at_revision = kit_read && (r.lift_assets.empty() || lift_done);
    return r.cached;
}

Status move_one_object(EditorController& c, const Tube& tube, ActorId id, Vec3 offset, f32 yaw_deg) {
    Tube alone    = tube;
    alone.seed    = id;
    alone.members = {id};
    const std::vector<WholeMove> one = whole_tube_moves(c.document(), Assembly{}, alone, offset, yaw_deg);
    if (one.empty()) return {};
    return c.move_actors(std::span(&one.front().id, 1), std::span(&one.front().after, 1));
}

Status move_whole_tube(EditorController& c, const Tube& tube, Vec3 offset, f32 yaw_deg) {
    Status s;
    const Assembly& a = tube_assembly(c);
    if (!a.move_refusal.empty()) {
        s.add(diag(Severity::Blocking, a.refusal_code, a.move_refusal, member_name(c.document(), tube.seed)));
        return s;
    }
    if (const Tube* current = tube_for(a, tube.seed); current != nullptr && !current->move_refusal.empty()) {
        s.add(diag(Severity::Blocking, current->refusal_code, current->move_refusal, member_name(c.document(), tube.seed)));
        return s;
    }
    if (!evidence::feature_offered(feature_keys::kTubesMoveWhole)) {
        s.add(diag(Severity::Blocking, "TUBES.GATE", evidence::not_offered_why(feature_keys::kTubesMoveWhole), member_name(c.document(), tube.seed)));
        return s;
    }
    const model::Document& doc = c.document();
    const std::vector<WholeMove> moves = whole_tube_moves(doc, a, tube, offset, yaw_deg);
    for (const WholeMove& m : moves) {
        if (c.visibility().locked.contains(static_cast<u32>(m.id))) {
            s.add(diag(Severity::Blocking, "TUBES.LOCKED", member_name(doc, m.id) + " is locked; unlock it to move the whole tube.", member_name(doc, m.id)));
            return s;
        }
    }
    std::vector<ActorId> ids;
    std::vector<Trs>     to;
    std::vector<model::FeatureOrigin> records;
    const u64 group = [&] {
        for (const model::Actor& actor : doc.actors) if (actor.id == tube.seed) return static_cast<u64>(actor.nodeid);
        return u64{};
    }();
    for (const ActorId id : tube.members) {
        for (const model::Actor& actor : doc.actors) {
            if (actor.id != id) continue;
            records.push_back({model::FeatureOrigin::Subject::Actor, static_cast<u64>(actor.nodeid), std::string(feature_keys::kTubesMoveWhole), {}, group, 0,
                               evidence::carries(feature_keys::kTubesMoveWhole)});
        }
    }
    for (const WholeMove& m : moves) {
        ids.push_back(m.id);
        to.push_back(m.after);
    }
    const std::string label = "Move launch tube";
    if (detail::g_mutant_two_undos) {
        Status moved = c.move_actors(ids, to);
        std::optional<persist::AuthoredCommand> record_step = persist::author_set_feature_origins(c.document(), records, {}, label);
        if (!moved.ok() || !record_step) return moved;
        return c.submit_command(std::move(*record_step), label);
    }
    BatchScope one_step(c, label, false);   // a failed step returns with the scope open: it rolls back
    if (Status moved = c.move_actors(ids, to); !moved.ok()) return moved;
    if (std::optional<persist::AuthoredCommand> record_step = persist::author_set_feature_origins(c.document(), records, {}, label))
        if (Status recorded = c.submit_command(std::move(*record_step), label); !recorded.ok()) return recorded;
    if (!detail::g_mutant_scope_uncommitted) one_step.commit();
    return {};
}

Status set_flight_point(EditorController& c, const Tube& tube, bool end, Vec3 world) {
    Status s;
    const model::Document& doc = c.document();
    if (!evidence::feature_offered(feature_keys::kTubesFlightPath)) {
        s.add(diag(Severity::Blocking, "TUBES.GATE", evidence::not_offered_why(feature_keys::kTubesFlightPath), member_name(doc, tube.seed)));
        return s;
    }
    if (!tube.platform) {
        s.add(diag(Severity::Blocking, "TUBES.NO_PLATFORM", "This tube has no launcher platform to set a flight path on.", member_name(doc, tube.seed)));
        return s;
    }
    if (c.visibility().locked.contains(static_cast<u32>(*tube.platform))) {
        s.add(diag(Severity::Blocking, "TUBES.LOCKED", member_name(doc, *tube.platform) + " is locked; unlock it to edit the flight path.", member_name(doc, *tube.platform)));
        return s;
    }
    const model::Actor* platform = model::find_actor(doc, *tube.platform);
    if (platform == nullptr) {
        s.add(diag(Severity::Blocking, "TUBES.NO_PLATFORM", "This tube's launcher platform is no longer in the level.", member_name(doc, tube.seed)));
        return s;
    }
    const model::FeatureOrigin record{model::FeatureOrigin::Subject::Actor, static_cast<u64>(platform->nodeid), std::string(feature_keys::kTubesFlightPath), {}, 0, 0,
                                      evidence::carries(feature_keys::kTubesFlightPath)};
    std::vector<model::ComponentInstance> rows;
    for (const model::ComponentInstance& row : platform->components)
        if (model::platform_point_fields_of(row.system) != nullptr) rows.push_back(row);

    const std::string label = end ? "Move flight end" : "Move flight start";
    std::optional<BatchScope> one_step;   // a failed step returns with the scope open: it rolls back
    if (!detail::g_mutant_two_undos) one_step.emplace(c, label, false);
    for (model::ComponentInstance& row : rows) {
        const model::PlatformPointFields* f = model::platform_point_fields_of(row.system);
        for (auto& [field, value] : row.fields)
            if (Vec3* v = std::get_if<Vec3>(&value.v); v != nullptr && field == (end ? f->end : f->begin)) *v = world;
        Result<persist::AuthoredCommand> replace = persist::author_replace_component(c.document(), *tube.platform, row, label);
        if (!replace.has_value()) return Status(std::vector<Diagnostic>(replace.diagnostics().begin(), replace.diagnostics().end()));
        if (Status replaced = c.submit_command(std::move(replace.value()), label); !replaced.ok()) return replaced;
    }
    if (std::optional<persist::AuthoredCommand> step = persist::author_set_feature_origins(c.document(), std::span(&record, 1), {}, label))
        if (Status recorded = c.submit_command(std::move(*step), label); !recorded.ok()) return recorded;
    if (one_step && !detail::g_mutant_scope_uncommitted) one_step->commit();
    return {};
}

namespace {
ExitPushPathPlacer g_exit_push_path_placer = nullptr;
}  // namespace

void               set_exit_push_path_placer(ExitPushPathPlacer placer) noexcept { g_exit_push_path_placer = placer; }
ExitPushPathPlacer exit_push_path_placer() noexcept { return g_exit_push_path_placer; }

std::vector<Vec3> exit_push_path_points(const model::Document& doc, const Tube& tube) {
    if (!tube.exit) return {};
    const model::Actor* exit = model::find_actor(doc, *tube.exit);
    const model::Actor* seed = model::find_actor(doc, tube.seed);
    if (exit == nullptr || seed == nullptr) return {};
    const model::Actor& from  = detail::g_mutant_push_path_off_exit ? *seed : *exit;
    const Vec3          start = from.transform.pos;
    return {start, add(start, rotate(exit->transform.rot, {0.f, 0.f, 4.f}))};
}

Status add_exit_push_path(EditorController& c, const Tube& tube) {
    Status s;
    const std::vector<Vec3> points = exit_push_path_points(c.document(), tube);
    if (points.empty()) {
        s.add(diag(Severity::Blocking, "TUBES.NO_EXIT", "This tube has no exit waypoint to start a push path from.", member_name(c.document(), tube.seed)));
        return s;
    }
    if (g_exit_push_path_placer == nullptr) {
        s.add(diag(Severity::Blocking, "TUBES.NO_PLACER", "Push paths are placed by the editor window, and this host has none."));
        return s;
    }
    return g_exit_push_path_placer(c, points);
}

}  // namespace echo::ui::tubes
