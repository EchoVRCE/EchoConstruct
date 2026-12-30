#include <echo/assembler/vis_relations.hpp>

#include <echo/assembler/vis_gather.hpp>
#include <echo/document-model/document.hpp>
#include <echo/visbuild/vis_build.hpp>

#include <algorithm>

namespace echo {
namespace {

int resolved_rank(VisResolved r) {
    switch (r) {
        case VisResolved::Baked: return 0;
        case VisResolved::Zones: return 1;
        case VisResolved::Always: return 2;
    }
    return 2;
}

VisResolved resolved_of(visbuild::Resolved r) {
    switch (r) {
        case visbuild::Resolved::Baked: return VisResolved::Baked;
        case visbuild::Resolved::Zones: return VisResolved::Zones;
        case visbuild::Resolved::Always: return VisResolved::Always;
    }
    return VisResolved::Always;
}

}  // namespace

VisRelations vis_relations(const model::Document& doc, const StockFileFetch* files, const ScriptReach* scripts) {
    VisRelations out;
    const bool       rooms = scripts != nullptr && vis_hides_drawn_zone(doc.vis_zones);
    const VisScenery scenery = rooms ? vis_scenery(doc, nullptr, scripts, VisWallSource::None) : VisScenery{};
    Result<GatheredInputs> gathered = gather_build_inputs(doc, rooms ? vis_actor_bounds(doc, files) : ActorBounds{}, &scenery, files);
    if (!gathered.has_value()) {
        out.why = gathered.diagnostics().empty() ? std::string("the level's visibility could not be read") : gathered.diagnostics().front().message;
        return out;
    }
    visbuild::BuildOptions opt;
    opt.coverage = false;
    const visbuild::BuildInputs& in = gathered.value().inputs;
    Result<visbuild::VisPlan> planned = visbuild::plan_visibility(in, opt);
    if (!planned.has_value()) {
        out.why = planned.diagnostics().empty() ? std::string("the zones could not be planned") : planned.diagnostics().front().message;
        return out;
    }
    const visbuild::VisPlan& plan = planned.value();
    const std::size_t n = plan.rule_zones;
    out.zones.reserve(n);
    for (std::size_t i = 0; i < n; ++i) out.zones.push_back(plan.zones[i].id);
    out.sees = plan.sees;
    out.source.reserve(plan.sees_source.size());
    for (visbuild::SeesSource s : plan.sees_source) out.source.push_back(static_cast<VisSeesSource>(s));

    for (const visbuild::PlanObject& o : plan.objects) {
        if (o.obj.actor == ActorNameHash{}) continue;
        out.resolved.emplace_back(o.obj.actor, resolved_of(o.rule));
        if (o.rooms.empty()) continue;
        std::vector<model::VisZoneId> held_by;
        for (u32 z : o.rooms) held_by.push_back(plan.zones[z].id);
        out.in_rooms.emplace_back(o.obj.actor, std::move(held_by));
    }
    std::ranges::sort(out.in_rooms);
    out.in_rooms.erase(std::unique(out.in_rooms.begin(), out.in_rooms.end()), out.in_rooms.end());
    std::ranges::sort(out.resolved, [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first < b.first : resolved_rank(a.second) > resolved_rank(b.second);
    });
    out.resolved.erase(std::unique(out.resolved.begin(), out.resolved.end(), [](const auto& a, const auto& b) { return a.first == b.first; }),
                       out.resolved.end());

    // The planner's own reach (vis_build.cpp): the reachable box grown by the coverage margin.
    const f32 m = opt.cover.margin;
    const Aabb& r = in.roam ? *in.roam : in.reachable;
    if (r.hi.x >= r.lo.x && r.hi.y >= r.lo.y && r.hi.z >= r.lo.z) {
        Obb box;
        box.pos = {(r.lo.x + r.hi.x) * 0.5f, (r.lo.y + r.hi.y) * 0.5f, (r.lo.z + r.hi.z) * 0.5f};
        box.rot = Quat{};
        box.half = {(r.hi.x - r.lo.x) * 0.5f + m, (r.hi.y - r.lo.y) * 0.5f + m, (r.hi.z - r.lo.z) * 0.5f + m};
        out.reach = box;
    }
    return out;
}

}  // namespace echo
