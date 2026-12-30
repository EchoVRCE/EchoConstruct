#include <echo/visbuild/vis_checks.hpp>

#include <algorithm>
#include <cmath>
#include <map>

namespace echo::visbuild {
namespace {

CheckFaults g_check_faults;

struct Rng {
    u64 state;
    u64 next() {
        state += 0x9e3779b97f4a7c15ull;
        u64 z = state;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    f32 signed_unit() { return static_cast<f32>(static_cast<double>(next() >> 11) / 9007199254740992.0 * 2.0 - 1.0); }
};

Vec3 rotated(const Quat& q, Vec3 v) {
    const Vec3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z),
            v.z + q.w * t.z + (q.x * t.y - q.y * t.x)};
}

Vec3 point_in(const Obb& b, Rng& rng) {
    const Vec3 local{b.half.x * rng.signed_unit(), b.half.y * rng.signed_unit(), b.half.z * rng.signed_unit()};
    const Vec3 r = rotated(b.rot, local);
    return {b.pos.x + r.x, b.pos.y + r.y, b.pos.z + r.z};
}

Obb obb_of(const codecs::VisibilityBox& b) { return {b.centre, b.rotation, b.half}; }
OraclePoint oracle_point(Vec3 v) { return {v.x, v.y, v.z}; }

// Eyes in the same cells read the same flags, so every PVS question is asked once per view, not once per eye.
struct View {
    std::vector<u64>  cells;
    std::vector<u64>  regions;   // bitset over category-3 indices visible from these cells
    std::vector<Vec3> eyes;
};

constexpr i32 kUnknown = -2, kNone = -1;

class Checker {
public:
    Checker(const VisPlan& plan, const codecs::VisibilityResource& shipped, Aabb reachable, const SegmentOracle& oracle,
            const CheckSettings& settings, const CheckControl& control)
        : plan_(plan), shipped_(shipped), reachable_(reachable), oracle_(oracle), settings_(settings), control_(control),
          region_words_((shipped.regions.size() + 63) / 64) {}

    Result<std::vector<CheckFinding>> run() {
        const bool finished = run_all();
        if (control_.stats != nullptr) *control_.stats = stats_;
        if (!finished)
            return std::vector<Diagnostic>{{Severity::Blocking, "VIS.CHECK_CANCELLED", "the visibility check was cancelled", "visibility", std::nullopt}};
        return std::move(out_);
    }

private:
    bool run_all() {
        if (!place_views() || !place_targets()) return false;
        std::vector<const PlanObject*> movers, tied;
        for (const PlanObject& p : plan_.objects) {
            if (p.obj.dynamic && p.obj.category == codecs::kActorCategory && !p.obj.open) movers.push_back(&p);
            if (p.rule == Resolved::Zones) tied.push_back(&p);
        }
        std::vector<std::pair<u32, u32>> hides;
        const u32 n = plan_.rule_zones;
        for (u32 a = 0; a < n; ++a) {
            for (u32 b = 0; b < n; ++b) {
                const std::size_t at = std::size_t{a} * n + b;
                if (a != b && at < plan_.sees.size() && plan_.sees_source[at] == SeesSource::Override && plan_.sees[at] == 0) hides.push_back({a, b});
            }
        }
        total_ = 1 + movers.size() + tied.size() + hides.size();
        stats_.subjects = static_cast<u32>(1 + movers.size());

        if (!escape(nullptr)) return false;
        for (const PlanObject* p : movers)
            if (!escape(p)) return false;
        for (const PlanObject* p : tied)
            if (!tie(*p)) return false;
        for (const auto& [a, b] : hides)
            if (!hide(a, b)) return false;
        return true;
    }

    bool stop() const { return control_.cancel != nullptr && control_.cancel->load(); }
    bool step() {
        ++done_;
        if (control_.progress) control_.progress(static_cast<double>(done_) / static_cast<double>(total_));
        return !stop();
    }

    bool place_views() {
        Rng rng{settings_.seed};
        std::map<std::vector<u64>, u32> by_cells;
        const auto add_eye = [&](Vec3 at) {
            std::vector<u64> cells = shipped_.volumes.empty() ? std::vector<u64>{} : codecs::visibility_cells_at(shipped_, at);
            // An eye in no cell is a coverage hole (VZ2F's check), not something these checks can attribute.
            if (!shipped_.volumes.empty() && cells.empty()) return;
            ++stats_.eyes;
            const auto [it, fresh] = by_cells.try_emplace(std::move(cells), static_cast<u32>(views_.size()));
            if (fresh) views_.push_back(new_view(it->first));
            views_[it->second].eyes.push_back(at);
        };
        for (u32 z = 0; z < plan_.zones.size(); ++z) {
            if (stop()) return false;
            const u32 count = z < plan_.rule_zones ? settings_.eyes_per_zone : 1;
            for (u32 k = 0; k < count; ++k) add_eye(point_in(obb_of(plan_.zones[z].box), rng));
        }
        for (const Vec3& p : grid()) add_eye(p);
        stats_.views = static_cast<u32>(views_.size());
        return !stop();
    }

    View new_view(const std::vector<u64>& cells) const {
        View v{cells, std::vector<u64>(region_words_), {}};
        for (u32 r = 0; r < shipped_.regions.size(); ++r)
            if (seen(cells, codecs::kRegionCategory, r)) v.regions[r / 64] |= u64{1} << (r % 64);
        return v;
    }

    bool place_targets() {
        targets_ = grid();
        stats_.targets = static_cast<u32>(targets_.size());
        gate_.resize(targets_.size() * views_.size());
        for (std::size_t t = 0; t < targets_.size(); ++t) {
            if (stop()) return false;
            const std::vector<u64> meeting = regions_meeting(targets_[t]);
            for (std::size_t v = 0; v < views_.size(); ++v) gate_[t * views_.size() + v] = gate_open(views_[v], meeting);
        }
        witness_.assign(targets_.size() * views_.size(), kUnknown);
        return true;
    }

    std::vector<Vec3> grid() const {
        std::vector<Vec3> out;
        const u32 g = std::max(settings_.reach_grid, 1u);
        const auto at = [g](f32 lo, f32 hi, u32 i) { return lo + (hi - lo) * (static_cast<f32>(i) + 0.5f) / static_cast<f32>(g); };
        for (u32 i = 0; i < g; ++i)
            for (u32 j = 0; j < g; ++j)
                for (u32 k = 0; k < g; ++k)
                    out.push_back({at(reachable_.lo.x, reachable_.hi.x, i), at(reachable_.lo.y, reachable_.hi.y, j), at(reachable_.lo.z, reachable_.hi.z, k)});
        return out;
    }

    bool seen(const std::vector<u64>& cells, std::size_t category, u32 index) const {
        if (shipped_.volumes.empty()) return true;
        return std::ranges::any_of(cells, [&](u64 cell) { return codecs::visibility_bit(shipped_, cell, category, index); });
    }

    // The regions a spawned object's bound sphere at `at` meets.
    std::vector<u64> regions_meeting(Vec3 at) const {
        std::vector<u64> out(region_words_);
        const Sphere s{at, settings_.probe_radius};
        for (u32 r = 0; r < shipped_.regions.size(); ++r)
            if (region_meets(shipped_.regions[r], s)) out[r / 64] |= u64{1} << (r % 64);
        return out;
    }

    // dynamic_drawn's region gate: a region visible from the view meets the object.
    static bool gate_open(const View& v, const std::vector<u64>& meeting) {
        for (std::size_t w = 0; w < meeting.size(); ++w)
            if ((v.regions[w] & meeting[w]) != 0) return true;
        return false;
    }

    bool witnessed(Vec3 eye, Vec3 at) {
        if (g_check_faults.no_witness) return false;
        ++stats_.segments;
        return oracle_.clear(oracle_point(eye), oracle_point(at));
    }

    i32 first_clear(const View& v, Vec3 at) {
        for (std::size_t i = 0; i < v.eyes.size(); ++i)
            if (witnessed(v.eyes[i], at)) return static_cast<i32>(i);
        return kNone;
    }

    // Every subject asks the same (view, grid target) question; the oracle answers it once.
    const Vec3* grid_witness(std::size_t v, std::size_t t) {
        i32& w = witness_[t * views_.size() + v];
        if (w == kUnknown) w = first_clear(views_[v], targets_[t]);
        return w == kNone ? nullptr : &views_[v].eyes[static_cast<std::size_t>(w)];
    }

    // A rule zone holding `p` that does not see any of `tie`, else any rule zone holding it.
    std::optional<u32> hiding_zone(Vec3 p, const std::vector<u32>& tie) const {
        std::optional<u32> any;
        for (u32 z : zones_at(plan_, p)) {
            if (z >= plan_.rule_zones) continue;
            if (!any) any = z;
            const bool sees_tie = std::ranges::any_of(tie, [&](u32 t) { return t < plan_.rule_zones && plan_.sees[std::size_t{z} * plan_.rule_zones + t] != 0; });
            if (!sees_tie) return z;
        }
        return any;
    }

    std::string zone_name(u32 z) const {
        const std::string& name = plan_.zones[z].name;
        return name.empty() ? "zone " + std::to_string(z) : "zone \"" + name + "\"";
    }

    bool escape(const PlanObject* p) {
        std::vector<char> bit_seen(views_.size(), 1);
        if (p)
            for (std::size_t v = 0; v < views_.size(); ++v) bit_seen[v] = seen(views_[v].cells, codecs::kActorCategory, p->obj.index);
        // Drawn by its bit from every view, an object vanishes only where the region gate hides the spawned subject,
        // which the spawned subject already reports; only its own position is left to test.
        const bool gate_only = p != nullptr && std::ranges::all_of(bit_seen, [](char b) { return b != 0; });
        if (!gate_only) {
            for (std::size_t t = 0; t < targets_.size(); ++t) {
                if (stop()) return false;
                for (std::size_t v = 0; v < views_.size(); ++v) {
                    if (bit_seen[v] && gate_[t * views_.size() + v]) continue;
                    if (const Vec3* eye = grid_witness(v, t)) {
                        report_escape(p, *eye, targets_[t], false);
                        return step();
                    }
                }
            }
        }
        if (p) {
            const Vec3 at = p->obj.bounds.pos;
            const std::vector<u64> meeting = regions_meeting(at);
            for (std::size_t v = 0; v < views_.size(); ++v) {
                if (bit_seen[v] && gate_open(views_[v], meeting)) continue;
                if (const i32 e = first_clear(views_[v], at); e != kNone) {
                    report_escape(p, views_[v].eyes[static_cast<std::size_t>(e)], at, gate_only);
                    return step();
                }
            }
        }
        return step();
    }

    void report_escape(const PlanObject* p, Vec3 eye, Vec3 t, bool gate_only) {
        CheckFinding f;
        f.code = "VIS.DYNAMIC_ESCAPES";
        f.severity = Severity::Warning;
        f.witness = std::array<Vec3, 2>{eye, t};
        if (p != nullptr && p->obj.actor != ActorNameHash{}) f.actors.push_back(p->obj.actor);
        if (p == nullptr || gate_only) {
            f.text = p == nullptr ? "a moving object (the disc, a player or something launched) can reach a place where no visible region holds it, so it vanishes there"
                                  : "a moving object starts where no visible region holds it, so it vanishes there";
            f.suggestion = "Add a zone covering the area where it vanishes";
            f.fix = CheckFix::AddZone;
            f.area = Obb{t, {}, {2, 2, 2}};
            out_.push_back(std::move(f));
            return;
        }
        for (u32 z : p->tie) f.zones.push_back(plan_.zones[z].id);
        if (p->rule == Resolved::Zones) {
            std::string names;
            for (u32 z : p->tie) names += (names.empty() ? "" : ", ") + zone_name(z);
            f.text = "a moving object tied to " + names + " can go where those zones are not seen, so it vanishes there";
            f.suggestion = "Make it always visible, or enlarge " + names + " to hold everywhere it can go";
        } else {
            f.text = "a moving object can reach a place where the level's visibility does not draw it, so it vanishes there";
            f.suggestion = "Make it always visible";
        }
        f.fix = f.actors.empty() ? CheckFix::None : CheckFix::MakeAlways;
        out_.push_back(std::move(f));
    }

    // The gather gives an actor of unknown size the whole reachable span as its half extent; it stands at its centre.
    Obb tie_target(const BuildObject& o) const {
        const Vec3 span{reachable_.hi.x - reachable_.lo.x, reachable_.hi.y - reachable_.lo.y, reachable_.hi.z - reachable_.lo.z};
        if (o.bounds.half.x >= span.x && o.bounds.half.y >= span.y && o.bounds.half.z >= span.z) return {o.bounds.pos, {}, {0.25f, 0.25f, 0.25f}};
        return o.bounds;
    }

    bool tie(const PlanObject& p) {
        std::vector<const View*> hidden;
        for (const View& v : views_)
            if (!seen(v.cells, p.obj.category, p.obj.index)) hidden.push_back(&v);
        std::string names;
        for (u32 z : p.tie) names += (names.empty() ? "" : ", ") + zone_name(z);
        const auto finding = [&](std::string code) {
            CheckFinding f;
            f.code = std::move(code);
            f.severity = Severity::Warning;
            if (p.obj.actor != ActorNameHash{}) f.actors.push_back(p.obj.actor);
            for (u32 z : p.tie) f.zones.push_back(plan_.zones[z].id);
            return f;
        };
        if (hidden.empty()) {
            if (g_check_faults.no_idle) return step();
            CheckFinding f = finding("VIS.TIE_IDLE");
            f.text = "an object tied to " + names + " is drawn from everywhere checked, so the tie hides nothing";
            f.suggestion = "Tie it to a smaller zone, or set it back to Auto";
            out_.push_back(std::move(f));
            return step();
        }
        if (p.obj.dynamic) return step();   // a moving tied object is DYNAMIC_ESCAPES' case
        Rng rng{settings_.seed ^ (static_cast<u64>(p.obj.category) << 32 | p.obj.index)};
        const Obb target = tie_target(p.obj);
        for (const View* view : hidden) {
            for (const Vec3& eye : view->eyes) {
                if (stop()) return false;
                for (u32 k = 0; k < settings_.targets_per_eye; ++k) {
                    const Vec3 t = point_in(target, rng);
                    if (!witnessed(eye, t)) continue;
                    CheckFinding f = finding("VIS.TIE_WITNESS");
                    f.witness = std::array<Vec3, 2>{eye, t};
                    const std::optional<u32> from = hiding_zone(eye, p.tie);
                    const std::optional<u32> to = p.tie.empty() ? std::nullopt : std::optional<u32>(p.tie.front());
                    if (from && to && *to < plan_.rule_zones) {
                        f.text = "an object tied to " + names + " can be seen from " + zone_name(*from) + ", which hides it there";
                        f.suggestion = "Let " + zone_name(*from) + " see " + zone_name(*to) + ", or make the object always visible";
                        f.zones = {plan_.zones[*from].id, plan_.zones[*to].id};
                        f.fix = CheckFix::SeeZone;
                    } else {
                        f.text = "an object tied to " + names + " can be seen from a place that hides it";
                        f.suggestion = "Make the object always visible";
                        f.fix = f.actors.empty() ? CheckFix::None : CheckFix::MakeAlways;
                    }
                    out_.push_back(std::move(f));
                    return step();
                }
            }
        }
        return step();
    }

    bool hide(u32 a, u32 b) {
        const bool holds_objects = std::ranges::any_of(plan_.objects, [b](const PlanObject& p) {
            return (p.rule == Resolved::Zones && std::ranges::find(p.tie, b) != p.tie.end()) || std::ranges::find(p.rooms, b) != p.rooms.end();
        });
        CheckFinding f;
        f.severity = Severity::Warning;
        f.zones = {plan_.zones[a].id, plan_.zones[b].id};
        if (!holds_objects) {
            if (g_check_faults.no_idle) return step();
            f.code = "VIS.HIDE_IDLE";
            f.text = zone_name(a) + " is set not to see " + zone_name(b) + ", but no still object stands wholly inside " + zone_name(b) + ", so it hides nothing";
            f.suggestion = "Make " + zone_name(b) + " larger so that it holds its objects, or let " + zone_name(a) + " see it";
            f.fix = CheckFix::ResetSees;
            out_.push_back(std::move(f));
            return step();
        }
        if (g_check_faults.no_witness) return step();
        const std::optional<std::array<Vec3, 2>> seen =
            oracle_.clear_segment(obb_of(plan_.zones[a].box), obb_of(plan_.zones[b].box), settings_.zone_samples, settings_.seed ^ (u64{a} << 32 | b));
        if (seen) {
            f.code = "VIS.HIDE_WITNESS";
            f.text = zone_name(a) + " is set not to see " + zone_name(b) + ", but there is an opening between them, so players will notice things in " + zone_name(b) + " missing";
            f.suggestion = "Reset the rule to derived, or let " + zone_name(a) + " see " + zone_name(b);
            f.fix = CheckFix::ResetSees;
            f.witness = seen;
            out_.push_back(std::move(f));
        }
        return step();
    }

    const VisPlan&                     plan_;
    const codecs::VisibilityResource&  shipped_;
    Aabb                               reachable_;
    const SegmentOracle&               oracle_;
    const CheckSettings&               settings_;
    const CheckControl&                control_;
    std::size_t                        region_words_;
    std::vector<View>                  views_;
    std::vector<Vec3>                  targets_;
    std::vector<char>                  gate_;      // [target * views + view]: the region gate lets a spawned object show
    std::vector<i32>                   witness_;   // [target * views + view]: grid_witness' cache
    std::vector<CheckFinding>          out_;
    CheckStats                         stats_;
    std::size_t                        total_{1}, done_{};
};

}  // namespace

std::string_view check_fix_id(CheckFix fix) noexcept {
    switch (fix) {
        case CheckFix::MakeAlways: return "vis_make_always";
        case CheckFix::SeeZone: return "vis_see_zone";
        case CheckFix::ResetSees: return "vis_reset_sees";
        case CheckFix::AddZone: return "vis_add_zone";
        case CheckFix::None: break;
    }
    return {};
}

void set_check_faults(const CheckFaults& faults) { g_check_faults = faults; }

Result<std::vector<CheckFinding>> run_vis_checks(const VisPlan& plan, const codecs::VisibilityResource& shipped, Aabb reachable,
                                                 const SegmentOracle& oracle, const CheckSettings& settings, const CheckControl& control) {
    return Checker(plan, shipped, reachable, oracle, settings, control).run();
}

}  // namespace echo::visbuild
