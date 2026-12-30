#include <ui/probe_fit.hpp>
#include <ui/app_jobs.hpp>

#include <chrono>

#include <echo/foundation/id_name.hpp>

#include <ui/bake_job.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/job_failure.hpp>

namespace echo::ui::detail {
extern bool g_probe_empty_refuses;   // bake_job.cpp
}

namespace echo::ui {

Result<ProbeCoverage> check_probe_coverage(const ExportSnapshot& snapshot, bakes::ProbeProgress* progress) {
    Result<bakes::BakeInputs> in = gather_layout(snapshot);
    if (!in.ok()) return Result<ProbeCoverage>(std::vector<Diagnostic>(in.diagnostics().begin(), in.diagnostics().end()));
    ProbeCoverage out;
    const bakes::ProbeSet set = bakes::probe_set_of(in.value());
    Result<std::vector<bakes::CoverageIssue>> issues = bakes::probe_coverage(set, in.value(), progress);
    if (!issues.ok()) return Result<ProbeCoverage>(std::vector<Diagnostic>(issues.diagnostics().begin(), issues.diagnostics().end()));
    out.probes = static_cast<u32>(set.probes.size());
    out.issues = std::move(issues.value());
    out.warnings = bakes::coverage_warnings(out.issues);
    return out;
}

Result<bakes::ProbeSet> fit_probes_to_layout(const ExportSnapshot& snapshot, bakes::ProbeProgress* progress) {
    Result<bakes::BakeInputs> in = gather_layout(snapshot);
    if (!in.ok()) return Result<bakes::ProbeSet>(std::vector<Diagnostic>(in.diagnostics().begin(), in.diagnostics().end()));
    return bakes::fit_probe_set(in.value(), {}, progress);
}

Status add_reflection_probe_here(EditorController& controller, const ExportSnapshot& snapshot,
                                 const std::optional<SurfaceHit>& hit) {
    Status status;
    if (!hit) {
        status.add({Severity::Blocking, "UI.PROBE.NO_SURFACE",
                    "No reflection probe was added: there is no surface under the cursor, only sky. Right-click on the level.", {}, {}});
        return status;
    }
    bakes::ProbeSet current;
    if (const model::ProbeSetBody* body = bakes::document_probe_set(snapshot.document)) {
        current = bakes::probe_set_from_body(*body);
    } else {
        Result<bakes::BakeInputs> in = gather_layout(snapshot);
        if (!in.ok()) {
            for (const Diagnostic& d : in.diagnostics()) status.add(d);
            return status;
        }
        current = bakes::probe_set_of(in.value());
    }
    const Vec3 at{hit->point.x + hit->normal.x * kProbeSurfaceOffset, hit->point.y + hit->normal.y * kProbeSurfaceOffset,
                  hit->point.z + hit->normal.z * kProbeSurfaceOffset};
    Result<bakes::ProbeSet> added = bakes::with_probe_at(std::move(current), at);
    if (!added.ok()) {
        for (const Diagnostic& d : added.diagnostics()) status.add(d);
        return status;
    }
    const u32 row = static_cast<u32>(added.value().probes.size() - 1);
    status = controller.set_reflection_probes(added.value(), "Add reflection probe");
    if (status.ok()) {
        controller.select_scene_object(SceneObjectRef{SceneObjectRef::Type::ReflectionProbe, row, row});
        for (const Diagnostic& d : added.diagnostics()) status.add(d);   // BAKE.PROBE.NOT_FINITE's placement
    }
    return status;
}

Status place_fitted_probes(EditorController& controller, const bakes::ProbeSet& fitted) {
    Status status;
    if (detail::g_probe_empty_refuses) {
        status.add({Severity::Blocking, "BAKE.PROBE.EMPTY",
                    "The level has no reflection probes to bake. Use Fit reflection probes to layout, or add a probe, then "
                    "bake again.", {}, {}});
        return status;
    }
    const model::ProbeSetBody* own = bakes::document_probe_set(controller.session().document());
    if (own != nullptr && !own->placements.empty()) {
        status.add({Severity::Info, "BAKE.PROBE.EMPTY",
                    "Reflection probes were added while the bake ran, so the probes it fitted were not placed. Bake again "
                    "to capture yours.", {}, {}});
        return status;
    }
    const std::size_t n = fitted.probes.size();
    status = controller.set_reflection_probes(fitted, "Place reflection probes for the bake");
    if (status.ok()) {
        status.add({Severity::Warning, "BAKE.PROBE.EMPTY",
                    "The level had no reflection probes, so the bake placed " + std::to_string(n) + " reflection probe"
                        + (n == 1 ? "" : "s") + " to fit the layout and captured them. Undo removes them.",
                    {}, {}});
    }
    return status;
}

std::vector<ProbeIcon> probe_icons(const model::Document& document, const render::FlyCamera& camera, f32 width, f32 height,
                                   f32 radius, bool markers) {
    std::vector<ProbeIcon>     icons;
    const model::ProbeSetBody* body = bakes::document_probe_set(document);
    if (!markers || body == nullptr) return icons;
    const bakes::ProbeSet set = bakes::probe_set_from_body(*body);
    for (u32 row = 0; row < set.probes.size(); ++row) {
        const Vec3                      p = set.probes[row].position;
        const std::optional<ScreenRect> centre = projected_rect(camera, Aabb{p, p}, width, height);
        if (!centre) continue;
        const f32 x = centre->x0, y = centre->y0;
        if (const std::optional<ScreenRect> rect = clip_to_image({x - radius, y - radius, x + radius, y + radius}, width, height)) {
            icons.push_back({row, x, y, *rect});
        }
    }
    return icons;
}

std::optional<u32> probe_icon_at(std::span<const ProbeIcon> icons, f32 x, f32 y) {
    std::optional<u32> hit;
    f32                best = 0.f;
    for (const ProbeIcon& icon : icons) {
        if (x < icon.rect.x0 || x > icon.rect.x1 || y < icon.rect.y0 || y > icon.rect.y1) continue;
        const f32 d = (x - icon.x) * (x - icon.x) + (y - icon.y) * (y - icon.y);
        if (!hit || d < best) {
            hit = icon.row;
            best = d;
        }
    }
    return hit;
}

std::vector<u32> probes_in_box(std::span<const ProbeIcon> icons, ScreenRect box) {
    std::vector<std::optional<ScreenRect>> rects;
    rects.reserve(icons.size());
    for (const ProbeIcon& icon : icons) rects.push_back(icon.rect);
    std::vector<u32> rows;
    for (const u32 i : rects_in_box(rects, box)) rows.push_back(icons[i].row);
    return rows;
}

ProbeJob::ProbeJob(Kind kind, ExportSnapshot snapshot) : kind_(kind), progress_(std::make_shared<bakes::ProbeProgress>()) {
    if (kind == Kind::Fit) {
        fit_ = ui::app_async([snapshot = std::move(snapshot), progress = progress_]() -> Result<bakes::ProbeSet> {
            const foundation::ScopedIdNamer scope(snapshot_id_names(snapshot.document, snapshot.names),
                                                  game_name_source(std::make_shared<const NameTable>(snapshot.names)));
            try {
                return fit_probes_to_layout(snapshot, progress.get());
            } catch (...) {
                return Result<bakes::ProbeSet>(std::vector<Diagnostic>{job_failure("The reflection probe fit", "PROBE.FIT.FAILED")});
            }
        });
    } else {
        coverage_ = ui::app_async([snapshot = std::move(snapshot), progress = progress_]() -> Result<ProbeCoverage> {
            const foundation::ScopedIdNamer scope(snapshot_id_names(snapshot.document, snapshot.names),
                                                  game_name_source(std::make_shared<const NameTable>(snapshot.names)));
            try {
                return check_probe_coverage(snapshot, progress.get());
            } catch (...) {
                return Result<ProbeCoverage>(std::vector<Diagnostic>{job_failure("The reflection probe check", "PROBE.CHECK.FAILED")});
            }
        });
    }
}

bool ProbeJob::settled() const {
    const auto ready = [](const auto& f) { return !f.valid() || f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; };
    return ready(fit_) && ready(coverage_);
}

}  // namespace echo::ui
