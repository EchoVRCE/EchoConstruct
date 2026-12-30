#include <ui/vis_preview.hpp>

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include <echo/assembler/level_script_reach.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/document-model/document.hpp>
#include <ui/app_jobs.hpp>
#include <ui/controller.hpp>
#include <ui/map_copy.hpp>
#include <ui/quest_merge_stage.hpp>
#include <ui/vis_rooms.hpp>
#include <ui/script_export.hpp>
#include <ui/vis_rooms.hpp>

namespace echo::ui {
namespace {

VisPreviewSettings g_settings;
VisPreviewFaults   g_faults;

std::future<std::shared_ptr<const VisPreviewPlan>> start_plan(const EditorController& c, u64 generation) {
    static MapCopy copy(MapCopy::After::Dropped);
    std::function<VisPreviewPlan()> job = vis_preview_job(c, generation, copy);
    if (!job) return {};
    return app_async([job = std::move(job)] { return std::make_shared<const VisPreviewPlan>(job()); });
}

}  // namespace

const VisPreviewSettings& vis_preview_settings() { return g_settings; }
void set_vis_preview_settings(const VisPreviewSettings& settings) { g_settings = settings; }
void set_vis_preview_faults(const VisPreviewFaults& faults) { g_faults = faults; }

std::string_view vis_preview_display_name(VisPreviewDisplay display) noexcept {
    switch (display) {
        case VisPreviewDisplay::Off: return "off";
        case VisPreviewDisplay::Ghost: return "ghost";
        case VisPreviewDisplay::Hide: return "hide";
    }
    return "off";
}

std::optional<VisPreviewDisplay> parse_vis_preview_display(std::string_view name) noexcept {
    for (VisPreviewDisplay d : {VisPreviewDisplay::Off, VisPreviewDisplay::Ghost, VisPreviewDisplay::Hide})
        if (vis_preview_display_name(d) == name) return d;
    return std::nullopt;
}

std::string_view vis_ship_kind_name(VisShipKind kind) noexcept {
    switch (kind) {
        case VisShipKind::Stock: return "stock";
        case VisShipKind::Built: return "built";
        case VisShipKind::AllVisible: return "all_visible";
        default: return "none";
    }
}

namespace {

std::vector<bool> reachable_cells(const model::Document& doc, const VisPreviewPlan& plan) {
    const codecs::VisibilityResource& pvs = *plan.pvs();
    std::vector<bool>                 out(plan.first_cell.back(), true);
    const std::vector<VisShipVolume>& volumes = plan.shipped->volumes;
    if (volumes.size() + 1 != plan.first_cell.size()) return out;
    const auto of_game = [](const VisShipVolume& v) { return (v.zone & model::kVisStockZoneBit) != 0; };
    if (std::ranges::none_of(volumes, of_game)) return out;
    const auto volume_at = [&](u64 cell) {
        return static_cast<std::size_t>(std::ranges::upper_bound(plan.first_cell, cell) - plan.first_cell.begin()) - 1;
    };
    const auto shows_all = [&](u64 cell) {
        return std::ranges::all_of(plan.rows, [&](const VisPreviewRow& r) {
            const codecs::VisibilityCategory& category = pvs.categories[r.category];
            const u32                         bit = category.offset + r.index;
            return r.actor_slot == kVisPreviewNoActor || r.index >= category.count || bit / 32 >= pvs.string_words
                   || (pvs.bits[cell * pvs.string_words + bit / 32] >> (bit % 32) & 1) != 0;
        });
    };
    for (u64 cell = 0; cell < out.size(); ++cell) out[cell] = volumes[volume_at(cell)].zone != model::VisZoneId{} || !shows_all(cell);
    const std::vector<u64>        moved = added_or_moved(doc);
    const std::unordered_set<u64> placed(moved.begin(), moved.end());
    for (const model::Actor& a : doc.actors) {
        if (!placed.contains(static_cast<u64>(a.nodeid))) continue;
        const std::vector<u64> cells = codecs::visibility_cells_at(pvs, a.transform.pos);
        if (std::ranges::any_of(cells, [&](u64 cell) { return of_game(volumes[volume_at(cell)]); })) continue;
        for (u64 cell : cells) out[cell] = true;
    }
    return out;
}

}  // namespace

VisPreviewPlan make_vis_preview_plan(const model::Document& doc, const StockFileFetch* files, u64 generation, const ScriptReach* scripts) {
    VisPreviewPlan plan;
    plan.generation = generation;
    plan.shipped = std::make_shared<const VisShipReport>(plan_shipped_pvs(doc, files, scripts));
    if (const codecs::VisibilityResource* pvs = plan.pvs()) {
        plan.first_cell.reserve(pvs->grids.size() + 1);
        u64 cells = 0;
        for (const codecs::VisibilityGrid& g : pvs->grids) {
            plan.first_cell.push_back(cells);
            cells += static_cast<u64>(g.x) * g.y * g.z;
        }
        plan.first_cell.push_back(cells);
    }
    std::unordered_map<ActorNameHash, ActorId> by_nodeid;
    by_nodeid.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) by_nodeid.emplace(a.nodeid, a.id);
    const std::vector<VisShipRow> rows = vis_shipped_rows(doc);
    std::vector<std::optional<ActorId>> owners;
    owners.reserve(rows.size());
    for (const VisShipRow& r : rows) {
        const auto it = r.actor == ActorNameHash{} ? by_nodeid.end() : by_nodeid.find(r.actor);
        owners.push_back(it == by_nodeid.end() ? std::nullopt : std::optional<ActorId>(it->second));
        if (owners.back()) plan.gated_actors.push_back(*owners.back());
    }
    std::ranges::sort(plan.gated_actors);
    plan.gated_actors.erase(std::unique(plan.gated_actors.begin(), plan.gated_actors.end()), plan.gated_actors.end());
    plan.rows.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        VisPreviewRow row{rows[i].category, rows[i].index, kVisPreviewNoActor};
        if (owners[i]) row.actor_slot = static_cast<u32>(std::ranges::lower_bound(plan.gated_actors, *owners[i]) - plan.gated_actors.begin());
        plan.rows.push_back(row);
    }
    if (plan.pvs() != nullptr) plan.reachable = reachable_cells(doc, plan);
    return plan;
}

std::function<VisPreviewPlan()> vis_preview_job(const EditorController& c, u64 generation, MapCopy& copy) {
    const VisPreviewStamp                  stamp = vis_preview_stamp(c);
    std::shared_ptr<const model::Document> doc = copy.next(c, stamp.publishes + stamp.side_edits);
    if (doc == nullptr) return {};
    const std::shared_ptr<script::GraphStore> graphs = c.session().graphs() ? snapshot_graphs(*c.session().graphs()) : nullptr;
    return [doc = std::move(doc), graphs, corpus = c.session().corpus(),
            map = c.session().export_map_name(), catalog = script_catalog(), generation] {
        const StockFileFetch files = vis_files(corpus, *doc, graphs.get(), map);
        std::optional<ScriptReach> scripts;
        if (vis_hides_drawn_zone(doc->vis_zones)) scripts = objects_scripts_change(*doc, graphs.get(), catalog, map, &files);
        return make_vis_preview_plan(*doc, corpus.empty() ? nullptr : &files, generation, scripts ? &*scripts : nullptr);
    };
}

std::vector<u64> vis_preview_cells_at(const VisPreviewPlan& plan, Vec3 p) {
    const codecs::VisibilityResource* pvs = plan.pvs();
    if (pvs == nullptr || pvs->volumes.empty()) return {};
    return codecs::visibility_cells_at(*pvs, p);
}

std::optional<std::vector<u64>> vis_preview_cells_of_zone(const VisPreviewPlan& plan, model::VisZoneId zone) {
    if (plan.pvs() == nullptr || zone == model::VisZoneId{}) return std::nullopt;
    const std::vector<VisShipVolume>& volumes = plan.shipped->volumes;
    std::vector<u64>                  cells;
    for (std::size_t v = 0; v < volumes.size() && v + 1 < plan.first_cell.size(); ++v) {
        if (volumes[v].zone != zone && std::ranges::find(volumes[v].in, zone) == volumes[v].in.end()) continue;
        for (u64 c = plan.first_cell[v]; c < plan.first_cell[v + 1]; ++c) cells.push_back(c);
    }
    if (cells.empty()) return std::nullopt;
    return cells;
}

VisPreviewView vis_preview_view(const VisPreviewPlan& plan, std::vector<u64> cells) {
    VisPreviewView view;
    std::ranges::sort(cells);
    cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
    view.cells = std::move(cells);
    const codecs::VisibilityResource* pvs = plan.pvs();
    view.all_visible = pvs == nullptr || pvs->volumes.empty();
    view.outside = !view.all_visible && view.cells.empty();
    for (u64 cell : view.cells) {
        const auto after = std::ranges::upper_bound(plan.first_cell, cell);
        if (after == plan.first_cell.begin()) continue;
        const u32 volume = static_cast<u32>(after - plan.first_cell.begin() - 1);
        if (view.volumes.empty() || view.volumes.back() != volume) view.volumes.push_back(volume);
    }
    // Containing volumes OR their strings; a camera in no volume sees nothing (VISZONES 3).
    view.row_visible.assign(plan.rows.size(), view.all_visible ? 1 : 0);
    std::vector<u8> actor_drawn(plan.gated_actors.size(), view.all_visible ? 1 : 0);
    if (!view.all_visible) {
        for (std::size_t i = 0; i < plan.rows.size(); ++i) {
            const VisPreviewRow& row = plan.rows[i];
            for (u64 cell : view.cells) {
                if (!codecs::visibility_bit(*pvs, cell, row.category, row.index)) continue;
                view.row_visible[i] = 1;
                if (row.actor_slot != kVisPreviewNoActor) actor_drawn[row.actor_slot] = 1;
                break;
            }
        }
    }
    view.gated_actors = static_cast<u32>(plan.gated_actors.size());
    for (std::size_t a = 0; a < actor_drawn.size(); ++a) {
        if (actor_drawn[a]) ++view.drawn_actors;
        else view.culled.push_back(plan.gated_actors[a]);
    }
    return view;
}

std::string vis_preview_zone_label(const VisPreviewPlan& plan, const VisPreviewView& view) {
    if (view.all_visible) return "no culling";
    if (view.outside) return "outside every zone";
    std::string              label;
    std::vector<std::string> named;
    for (u32 v : view.volumes) {
        if (plan.shipped == nullptr || v >= plan.shipped->volumes.size()) continue;
        const std::string& name = plan.shipped->volumes[v].name;
        if (std::ranges::find(named, name) != named.end()) continue;
        label += (label.empty() ? "" : ", ") + name;
        named.push_back(name);
    }
    return label.empty() ? "a cell" : label;
}

VisPreviewStamp vis_preview_stamp(const EditorController& c) {
    const EditorController::Counters& now = c.counters();
    return {&c.document(), now.publishes, now.side_edits, c.session().graphs() ? c.session().graphs()->revision() : 0};
}

std::shared_ptr<const VisPreviewPlan> VisPreviewCache::get(const model::Document& doc, VisPreviewStamp stamp, const StockFileFetch* files, const ScriptReach* scripts) {
    if (plan_ != nullptr && (stamp == stamp_ || g_faults.stale_plan)) return plan_;
    plan_ = std::make_shared<const VisPreviewPlan>(make_vis_preview_plan(doc, files, ++generation_, scripts));
    stamp_ = stamp;
    return plan_;
}

std::shared_ptr<const VisPreviewPlan> vis_preview_plan_of(const EditorController& c) {
    static std::mutex      mutex;
    static VisPreviewCache cache;
    const std::filesystem::path& corpus = c.session().corpus();
    const StockFileFetch files = vis_files(corpus, c.document(), c.session().graphs().get(), c.session().export_map_name());
    std::lock_guard lock(mutex);
    return cache.get(c.document(), vis_preview_stamp(c), corpus.empty() ? nullptr : &files, vis_scripts_of(c).get());
}

bool VisPreviewService::reset() {
    const bool had = view_.has_value();
    work_.clear();
    view_.reset();
    updating_ = false;
    pinned_missing_ = false;
    return had;
}

VisPreviewService::Stamp VisPreviewService::stamp_of(const EditorController& c) {
    return {vis_preview_stamp(c), c.document_generation(), c.session().graphs() ? c.session().graphs()->revision() : 0};
}

bool VisPreviewService::update(const EditorController& c, Vec3 eye, Clock::time_point now) {
    const VisPreviewSettings& settings = vis_preview_settings();
    if (settings.display == VisPreviewDisplay::Off) return reset();
    const Stamp stamp = stamp_of(c);
    const bool  other_map = stamp.edit.doc != stamp_.edit.doc || stamp.generation != stamp_.generation;
    const bool  dropped = other_map && reset();
    stamp_ = stamp;
    const std::shared_ptr<const VisPreviewPlan> plan = work_.tick(stamp, now, [&] { return start_plan(c, ++plans_started_); });
    updating_ = work_.updating(stamp);
    if (plan == nullptr) return dropped;

    std::vector<u64> cells;
    pinned_missing_ = false;
    if (settings.pinned) {
        std::optional<std::vector<u64>> of = vis_preview_cells_of_zone(*plan, *settings.pinned);
        pinned_missing_ = !of.has_value();
        if (of) cells = std::move(*of);
    } else {
        cells = vis_preview_cells_at(*plan, eye);
        std::ranges::sort(cells);
        cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
    }
    if (view_ && view_generation_ == plan->generation && view_pinned_ == settings.pinned && view_->cells == cells) return dropped;
    std::optional<VisPreviewView> before = std::move(view_);
    view_ = vis_preview_view(*plan, std::move(cells));
    // A pinned zone the export does not ship masks nothing; the HUD says why.
    if (pinned_missing_) view_->culled.clear();
    view_generation_ = plan->generation;
    view_pinned_ = settings.pinned;
    return !before || before->culled != view_->culled;
}

VisPreviewService& viewport_vis_preview() {
    static VisPreviewService service;
    return service;
}

std::string vis_preview_hud_text(const VisPreviewService& service) {
    const VisPreviewView* view = service.view();
    if (vis_preview_settings().display == VisPreviewDisplay::Off) return "Visibility preview is off";
    if (view == nullptr || service.plan() == nullptr) return "Working out what the game draws from here...";
    const VisPreviewPlan& plan = *service.plan();
    std::string text;
    if (service.pinned_missing()) text = "The pinned zone is not in the culling the export ships";
    else if (view->all_visible) text = "No culling: the game draws all " + std::to_string(view->gated_actors) + " objects from everywhere";
    else if (view->outside) text = "Outside every zone: the game draws nothing from here";
    else
        text = "From " + vis_preview_zone_label(plan, *view) + ": " + std::to_string(view->drawn_actors) + " of " + std::to_string(view->gated_actors) +
               " objects drawn";
    if (service.updating()) text += " (updating)";
    return text;
}

}  // namespace echo::ui
