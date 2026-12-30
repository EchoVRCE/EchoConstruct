#include <echo/assembler/vis_check.hpp>

#include <chrono>
#include <cstdio>

#include <echo/assembler/vis_gather.hpp>
#include <echo/document-model/document.hpp>
#include <echo/visbuild/segment_oracle.hpp>
#include <echo/visbuild/vis_build.hpp>
#include <echo/visbuild/vis_checks.hpp>

namespace echo {

struct VisCheckState {
    std::shared_ptr<const codecs::VisibilityResource> carried;
    model::VisZoneModel                               zones;
    std::vector<model::VisObjectRule>                 rules;
    visbuild::BuildInputs                             inputs;   // its stock, zones and rules are re-pointed by run_vis_check
    bool                                              pristine{};   // ships the carried bytes: nothing to check
};

namespace {

std::vector<VisShipFinding> ship_rows(const std::vector<visbuild::CheckFinding>& findings);

std::string joined(std::span<const Diagnostic> diags) {
    std::string out;
    for (const Diagnostic& d : diags) {
        if (d.severity != Severity::Blocking) continue;
        out += (out.empty() ? "" : "; ") + d.message;
    }
    return out.empty() ? "the planner refused" : out;
}

std::string point_text(Vec3 p) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "(%.2f, %.2f, %.2f)", p.x, p.y, p.z);
    return buf;
}

}  // namespace

Result<VisCheckInput> prepare_vis_check(const model::Document& doc, const StockFileFetch* files, const ScriptReach* scripts) {
    auto out = std::make_shared<VisCheckState>();
    out->pristine = visibility_edits(doc, files).empty() && !vis_zones_edited(doc.vis_zones) && doc.vis_rules.empty();
    const bool       rooms = scripts != nullptr && vis_hides_drawn_zone(doc.vis_zones);
    const VisScenery scenery = rooms ? vis_scenery(doc, nullptr, scripts, VisWallSource::None) : VisScenery{};
    Result<GatheredInputs> gathered = gather_build_inputs(doc, rooms ? vis_actor_bounds(doc, files) : ActorBounds{}, &scenery, files);
    if (!gathered.has_value()) return std::vector<Diagnostic>(gathered.diagnostics().begin(), gathered.diagnostics().end());
    out->carried = std::move(gathered.value().carried);
    out->inputs = std::move(gathered.value().inputs);
    out->zones = doc.vis_zones;
    out->rules = doc.vis_rules;
    return VisCheckInput{std::move(out)};
}

Result<VisCheckReport> run_vis_check(VisCheckInput& input, std::span<const Vec3> triangles, const VisCheckControl& control) {
    VisCheckState& in = *input.state;
    const auto t0 = std::chrono::steady_clock::now();
    VisCheckReport report;
    report.triangles = triangles.size() / 3;
    if (in.pristine) {
        report.kind = VisShipKind::Stock;
        return report;
    }
    in.inputs.stock = in.carried.get();
    in.inputs.zones = &in.zones;
    in.inputs.rules = in.rules;
    Result<visbuild::SegmentOracle> oracle = visbuild::SegmentOracle::build(triangles);
    if (!oracle.has_value()) return std::vector<Diagnostic>(oracle.diagnostics().begin(), oracle.diagnostics().end());

    const visbuild::BuildOptions options;
    std::optional<codecs::VisibilityResource> shipped;
    visbuild::VisPlan plan;
    Result<visbuild::VisPlan> planned = visbuild::plan_visibility(in.inputs, options);
    if (planned.has_value()) {
        Result<codecs::VisibilityResource> built = visbuild::encode_plan(planned.value(), options);
        if (built.has_value()) {
            plan = std::move(planned.value());
            shipped = std::move(built.value());
        } else {
            report.why = joined(built.diagnostics());
        }
    } else {
        report.why = joined(planned.diagnostics());
    }
    if (shipped) {
        report.kind = VisShipKind::Built;
    } else {
        // The fallback ships: ties and overrides decide nothing, but the region gate still decides what moves.
        report.kind = VisShipKind::AllVisible;
        shipped = codecs::all_visible_safe(in.carried.get(), in.inputs.counts);
        plan = {};
    }
    report.plan_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    visbuild::CheckStats stats;
    const visbuild::CheckControl counted{control.cancel, control.progress, &stats};
    Result<std::vector<visbuild::CheckFinding>> found =
        visbuild::run_vis_checks(plan, *shipped, in.inputs.reachable, oracle.value(), {}, counted);
    if (!found.has_value()) return std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end());
    report.findings = ship_rows(found.value());
    report.eyes = stats.eyes;
    report.views = stats.views;
    report.targets = stats.targets;
    report.subjects = stats.subjects;
    report.segments = stats.segments;
    report.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return report;
}

namespace {

std::vector<VisShipFinding> ship_rows(const std::vector<visbuild::CheckFinding>& findings) {
    std::vector<VisShipFinding> out;
    for (const visbuild::CheckFinding& f : findings) {
        VisShipFinding row{f.severity, f.code, f.text, f.actors, {}};
        for (model::VisZoneId z : f.zones) row.zones.push_back(z);
        row.suggestion = f.suggestion;
        row.fix = std::string(visbuild::check_fix_id(f.fix));
        if (f.witness) row.details.push_back("Seen from " + point_text((*f.witness)[0]) + " to " + point_text((*f.witness)[1]) + ".");
        if (f.fix == visbuild::CheckFix::AddZone)
            row.area = {f.area.pos.x, f.area.pos.y, f.area.pos.z, f.area.half.x, f.area.half.y, f.area.half.z};
        out.push_back(std::move(row));
    }
    return out;
}

}  // namespace

}  // namespace echo
