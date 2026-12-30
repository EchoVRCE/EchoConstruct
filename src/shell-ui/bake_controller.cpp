#include <ui/bake_job.hpp>
#include <ui/app_jobs.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/job_failure.hpp>
#include <ui/unbaked_imports.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <unordered_map>
#include <future>
#include <iterator>
#include <thread>

#include <echo/bakes/bake.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/map_builder.hpp>
#include <ui/session.hpp>

namespace echo {
// placement_stage.cpp; bake_stage.hpp does not declare it yet.
std::vector<std::string> statics_needing_lightmap_rebake(const model::Document&);
}  // namespace echo

namespace echo::ui::detail {
bool g_lightuv_rebake_inline = false;   // bake6_tests' inline-rebake must-fail: the Export click bakes unfit rows itself
}  // namespace echo::ui::detail

namespace echo::ui {

// The Export click's share of a ship: the bound bake and what the controller has read. Stock rows past the UV pool
// are the job's to re-bake (bake_for_ship, on its worker inside its GPU hold), never the clicking thread's.
void fill_export_snapshot(ExportSnapshot& snapshot, const bakes::BakeState& bound,
                          const std::optional<bakes::LightingFingerprints>& bound_from,
                          const std::optional<bakes::LightingFingerprints>& stock, std::shared_ptr<BakeCache> cache,
                          const std::optional<BakeSupport>& support, BakePipeline* pipeline) {
    snapshot.bake = bound;
    snapshot.bake_from = bound_from;
    snapshot.stock_fingerprints = stock;
    snapshot.cache = std::move(cache);
    snapshot.bake_support = support;
    if (!detail::g_lightuv_rebake_inline || !pipeline || !snapshot.cache || statics_needing_lightmap_rebake(snapshot.document).empty()) return;
    render::BakeProgress progress;
    const std::atomic<bool> cancel{false};
    const Result<ShippedBake> early = bake_for_ship(snapshot, bakes::BakeQuality::Final, true, bakes::BakeParts{true, false, false},
                                                    *snapshot.cache, progress, cancel, *pipeline);
    if (!early.ok()) return;
    snapshot.bake = early.value().state;
    snapshot.bake_from = lighting_fingerprints(snapshot);
}

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kDebounce = std::chrono::milliseconds(250);
constexpr auto kStopWait = std::chrono::milliseconds(500);
constexpr std::size_t kRememberedStates = 4;

// Level-open lookup: gathers and keys like a bake, but only ever answers from the cache.
class CacheOnly final : public BakePipeline {
public:
    explicit CacheOnly(BakePipeline& inner) : inner_(inner) {}
    Result<bakes::BakeInputs> gather(const ExportSnapshot& s, bakes::BakeQuality q, const bakes::StockState& st) override {
        return inner_.gather(s, q, st);
    }
    bakes::BakeKeys keys(const bakes::BakeInputs& inputs) override { return inner_.keys(inputs); }
    Result<bakes::LightingArtifacts> bake_lighting(const bakes::BakeInputs&, render::BakeProgress&,
                                                   const std::atomic<bool>&) override {
        return Result<bakes::LightingArtifacts>(std::vector<Diagnostic>{not_cached()});
    }
    Result<bakes::ProbeArtifacts> bake_probes(const ExportSnapshot&, const bakes::BakeInputs&, const bakes::LightingArtifacts*,
                                              render::BakeProgress&, const std::atomic<bool>&) override {
        return Result<bakes::ProbeArtifacts>(std::vector<Diagnostic>{not_cached()});
    }

private:
    static Diagnostic not_cached() { return {Severity::Info, "BAKE.NOT_CACHED", "No cached bake.", {}, {}}; }
    BakePipeline& inner_;
};

struct Prewarm {
    std::atomic<bool> cancel{false};
    std::atomic<bool> finished{false};
    std::optional<Result<bakes::LightingFingerprints>> stock;   // set when read: not opened stock, or its light map fact
    std::optional<BakeSupport> support;                          // set when it was asked for
    std::optional<std::pair<bakes::LightingFingerprints, bakes::BakeState>> cached;
    std::thread worker;
};

bool same_parts(const bakes::BakeState& a, const bakes::BakeState& b) {
    return a.lighting == b.lighting && a.probes == b.probes;
}

bool matches(const bakes::LightingFingerprints& now, const bakes::LightingFingerprints& baked) {
    const bakes::StaleSummary s = bakes::compare(now, baked);
    return !s.lighting_stale && !s.probes_stale;
}

}  // namespace

u64 fingerprint_digest(const bakes::LightingFingerprints& f) {
    u64 h = 0xcbf29ce484222325ull;
    const auto mix = [&h](u64 v) {
        for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    };
    mix(f.instances.size());
    for (const bakes::InstanceFingerprint& i : f.instances) mix(static_cast<u64>(i.nodeid)), mix(i.hash);
    for (const u64 v : {f.lights, f.materials, f.volumes, f.probe_positions, f.calibration, f.probe_look}) mix(v);
    if (!f.kept.empty()) {   // no pins keeps the digests indexed before pins counted
        mix(f.kept.size());
        for (const u64 nodeid : f.kept) mix(nodeid);
    }
    if (f.layers != 0) mix(f.layers);   // the stock layer set keeps the digests indexed before layers counted
    if (f.backdrop != 0) mix(f.backdrop);
    return h;
}

struct BakeController::State {
    struct Baked {
        bakes::LightingFingerprints from;
        bakes::BakeState state;
    };

    EditorSession& session;
    render::PreviewRenderer& viewport;
    std::shared_ptr<BakeCache> cache;
    std::shared_ptr<BakePipeline> pipeline;
    bakes::BakeParts shipped_parts;

    std::optional<BakeSupport> support;   // read only once it decides the parts (bake_support_matters)

    // Until the support is read the level is taken to bake; the job reads it before baking anything.
    Result<bakes::BakeParts> resolved_parts() const {
        Result<bakes::BakeParts> parts = bake_parts_for(session.document(), shipped_parts, support.value_or(BakeSupport{true, {}}));
        if (parts.ok()) parts.value() = without_kept_light(parts.value(), session.lighting_source(), session.document());
        return parts;
    }
    bakes::BakeParts parts() const {
        const Result<bakes::BakeParts> r = resolved_parts();
        return r.ok() ? r.value() : bakes::BakeParts{};
    }
    std::optional<bakes::BakeParts> verdict_parts;   // parts(), for the verdict of every frame; unset once they may differ

    bakes::BakeState bound;
    u64 bound_generation{};                                 // the session's open this state was bound under
    std::optional<bakes::LightingFingerprints> bound_from;   // unset: every bound part is stock
    std::unordered_map<u64, Aabb> seen_bounds;              // by nodeid: each static's mesh box as last drawn
    std::deque<Baked> remembered;                           // newest first; undo back to one is free
    std::optional<Baked> finished;                          // a job's state, bound even if the map moved on

    std::optional<bakes::LightingFingerprints> stock;
    std::optional<Diagnostic> stock_error;
    std::optional<bakes::LightingFingerprints> now;
    std::vector<ActorId> opened_imports;   // ascending: in the map when it opened, so perhaps lit already
    std::optional<Clock::time_point> debounce_until;

    std::unique_ptr<BakeJob> job;
    bakes::LightingFingerprints job_from;
    bool job_for_old_level{};
    std::optional<Clock::time_point> job_stopped_at;        // when stop_job was asked for
    std::vector<std::unique_ptr<BakeJob>> ending_jobs;      // stopped, but inside a step that can't be interrupted
    std::optional<Diagnostic> failure;
    std::optional<bakes::BakeState> refused_bind;   // tried once; binding it again would only fail again
    // A bind building and uploading on a worker; bound once it lands. Edited: the level changed under
    // the worker's copy of it, so it is built again. Retired ones finish in the background.
    std::unique_ptr<PendingBind> pending_bind;
    bakes::BakeState pending_target;
    std::optional<bakes::LightingFingerprints> pending_from;
    bool pending_edited{};
    std::vector<std::unique_ptr<PendingBind>> retired_binds;
    std::vector<std::future<void>> index_writes;   // remember()'s cache index appends; waited for on teardown
    std::string viewport_note;                      // bound, but the viewport cannot show it (BAKE.UNBUILT)
    std::optional<std::string> no_dxr;
    std::string cache_warning;
    std::shared_ptr<const bakes::ProbeSet> fitted_probes;   // take_fitted_probes

    bool was_open{};
    std::string opened_level;
    std::filesystem::path opened_corpus;
    u64 opened_generation{};
    std::shared_ptr<Prewarm> prewarm;
    std::shared_ptr<Prewarm> lookup;                        // an edit's lookup in the cache's baked-from index
    bool lookup_wanted{};
    bakes::FingerprintMemo fingerprint_memo;   // keeps the resource walk off the debounced tick after a move
    std::vector<std::shared_ptr<Prewarm>> retired;

    State(EditorSession& s, render::PreviewRenderer& v, std::shared_ptr<BakeCache> c, std::shared_ptr<BakePipeline> p,
          bakes::BakeParts e)
        : session(s), viewport(v), cache(std::move(c)), pipeline(std::move(p)), shipped_parts(e) {}

    ~State() {
        if (job) job->cancel();
        for (auto& p : retired) p->cancel = true;
        if (prewarm) prewarm->cancel = true;
        if (lookup) lookup->cancel = true;
        for (auto& p : retired) p->worker.join();
        if (prewarm) prewarm->worker.join();
        if (lookup) lookup->worker.join();
    }

    void stop_job() {
        job->cancel();
        if (!job_stopped_at) job_stopped_at = Clock::now();
    }

    // Compiling the lighting's shaders takes the driver seconds and can't be interrupted: such a run ends out of sight.
    // Returns true when the job left.
    bool let_stopped_job_end() {
        std::erase_if(ending_jobs, [](const std::unique_ptr<BakeJob>& j) { return j->done(); });
        if (!job || job->done() || !job_stopped_at || Clock::now() - *job_stopped_at < kStopWait) return false;
        ending_jobs.push_back(std::move(job));
        job_stopped_at.reset();
        job_for_old_level = false;
        return true;
    }

    void remember(Baked baked) {
        // The index is a file append: under a busy disk it has taken 134 ms, so it is written off the UI thread.
        if (cache) {
            index_writes.push_back(ui::app_async([cache = cache, digest = fingerprint_digest(baked.from),
                                                                   state = baked.state] { cache->note_baked_from(digest, state); }));
        }
        std::erase_if(remembered, [&](const Baked& b) { return b.from == baked.from; });
        remembered.push_front(std::move(baked));
        if (remembered.size() > kRememberedStates) remembered.pop_back();
    }

    void retire_prewarm() {
        if (!prewarm) return;
        prewarm->cancel = true;
        retired.push_back(std::move(prewarm));
    }

    // An edit that lands on a map baked before this open (deleting the imports added since, say):
    // the remembered states only hold this open's bakes, the cache's index holds every one it keeps.
    bool lookup_worthwhile() const {
        if (!cache || !now || !stock) return false;
        const bakes::BakeParts p = parts();
        if (!p.lighting && !p.probes) return false;
        const bakes::StockState st = bakes::stock_state(*now, *stock);
        if (st.lightmap_is_stock && st.probes_are_stock) return false;
        if (bound_from && matches(*now, *bound_from)) return false;
        return std::none_of(remembered.begin(), remembered.end(), [&](const Baked& b) { return matches(*now, b.from); });
    }

    void start_lookup() {
        lookup = std::make_shared<Prewarm>();
        lookup->worker = std::thread([warm = lookup.get(), cache = cache, from = *now]() mutable {
            try {
                bakes::BakeState hit = cache->find_baked_from(fingerprint_digest(from));
                if ((hit.lighting || hit.probes) && !warm->cancel) warm->cached.emplace(std::move(from), std::move(hit));
            } catch (...) {
                warm->cached.reset();   // an unreadable index entry is a miss: the map reads unbaked and can bake
            }
            warm->finished.store(true, std::memory_order_release);
        });
    }

    void retire_lookup() {
        if (!lookup) return;
        lookup->cancel = true;
        retired.push_back(std::move(lookup));
    }

    // Returns true when the lookup found a bake of the map it looked up.
    bool reap_lookup() {
        if (!lookup || !lookup->finished.load(std::memory_order_acquire)) return false;
        lookup->worker.join();
        const bool hit = lookup->cached.has_value();
        if (hit) remember({lookup->cached->first, lookup->cached->second});
        lookup.reset();
        return hit;
    }

    // Each drawn static's world mesh box (the union over its placements), remembered past a delete so the
    // neighbours of a removed static are measured from where it stood.
    std::vector<bakes::NodeBounds> static_bounds() {
        const render::LiveScene& live = viewport.live_scene();
        const render::SceneData& scene = live.scene();
        std::unordered_map<u64, Aabb> drawn;
        for (u32 placement = 0; placement < scene.placement_actor.size(); ++placement) {
            const u32 actor = scene.placement_actor[placement];
            if (actor == render::SceneData::kNoActor || actor >= scene.actor_nodeids.size()) continue;
            const Aabb b = live.world_bounds(placement);
            const auto [at, fresh] = drawn.try_emplace(scene.actor_nodeids[actor], b);
            if (fresh) continue;
            Aabb& box = at->second;
            box.lo = {std::min(box.lo.x, b.lo.x), std::min(box.lo.y, b.lo.y), std::min(box.lo.z, b.lo.z)};
            box.hi = {std::max(box.hi.x, b.hi.x), std::max(box.hi.y, b.hi.y), std::max(box.hi.z, b.hi.z)};
        }
        for (const auto& [nodeid, box] : drawn) seen_bounds[nodeid] = box;
        std::vector<bakes::NodeBounds> out;
        out.reserve(seen_bounds.size());
        for (const auto& [nodeid, box] : seen_bounds) out.push_back({ActorNameHash{nodeid}, box});
        std::sort(out.begin(), out.end(), [](const bakes::NodeBounds& a, const bakes::NodeBounds& b) { return a.nodeid < b.nodeid; });
        return out;
    }

    // A level opened (or the session closed): forget the old level's sets and read the new one's.
    void level_changed() {
        retire_bind();
        bound = {};
        bound_from.reset();
        seen_bounds.clear();
        retire_prewarm();
        retire_lookup();
        lookup_wanted = false;
        fingerprint_memo = {};
        stock.reset();
        stock_error.reset();
        now.reset();
        opened_imports.clear();
        failure.reset();
        finished.reset();
        remembered.clear();
        refused_bind.reset();
        if (!viewport_note.empty()) {   // the viewport never showed it, so the new level starts unbound
            bound = {};
            bound_from.reset();
            viewport_note.clear();
        }
        support.reset();
        verdict_parts.reset();
        if (job) {
            stop_job();
            job_for_old_level = true;
        }
        debounce_until = Clock::now();
        if (!session.is_open()) return;
        opened_imports = unbaked_import_actors(session.document(), bakes::LightingFingerprints{}, std::nullopt);

        // A map made from a template names itself and opens unedited too, but its stock is its parent level.
        const bool opened_stock = session.history_size() == 0 && session.project_path().empty() && !session.edited()
                                  && session.map_name().empty();
        if (opened_stock) stock = bakes::fingerprints_of(session.document());
        // Opened stock still reads its light map: one with no baked page (Quest data ships none) is never baked.
        start_prewarm(!opened_stock, bake_support_matters(session.document(), shipped_parts), opened_stock);
    }

    // Reads the level's stock set (or only the light map fact of the one it opened with) and whether it can bake,
    // as asked, then looks the map up in the cache.
    void start_prewarm(bool read_stock, bool read_support, bool read_light_map = false) {
        auto warm = std::make_shared<Prewarm>();
        ExportSnapshot snapshot = snapshot_for_export(session);
        warm->worker = std::thread([warm = warm.get(), snapshot = std::move(snapshot), pipeline = pipeline, cache = cache,
                                    shipped = shipped_parts, read_stock, read_support, read_light_map, known = stock]() mutable {
            foundation::ScopedIdNamer names(snapshot_id_names(snapshot.document, snapshot.names),
                                            game_name_source(std::make_shared<const NameTable>(snapshot.names)));
            try {
                // Each step opens the level again and cannot be cancelled inside, so teardown waits for one at most.
                if (read_support && !warm->cancel) warm->support = pipeline->support(snapshot);
                if (read_stock && !warm->cancel) warm->stock = pipeline->stock_fingerprints(snapshot);
                if (read_light_map && known && !warm->cancel) {
                    known->lightmap_empty = pipeline->light_map_empty(snapshot);
                    warm->stock = *known;
                }
                const std::optional<bakes::LightingFingerprints> stock_set =
                    warm->stock ? (warm->stock->ok() ? std::optional(warm->stock->value()) : std::nullopt) : known;
                const Result<bakes::BakeParts> resolved =
                    bake_parts_for(snapshot.document, shipped, warm->support.value_or(BakeSupport{true, {}}));
                const bakes::BakeParts parts = resolved.ok() ? without_kept_light(resolved.value(), snapshot.level, snapshot.document)
                                                             : bakes::BakeParts{};
                if (stock_set && (parts.lighting || parts.probes) && cache && !warm->cancel) {
                    snapshot.stock_fingerprints = *stock_set;
                    CacheOnly lookup(*pipeline);
                    render::BakeProgress progress;
                    Result<bakes::BakeState> hit =
                        ensure_bake(snapshot, bakes::BakeQuality::Preview, parts, *cache, progress, warm->cancel, lookup);
                    if (hit.ok() && (hit.value().lighting || hit.value().probes)) {
                        warm->cached.emplace(lighting_fingerprints(snapshot), hit.value());
                    }
                }
            } catch (...) {
                warm->cached.reset();
                if (read_stock && !warm->stock) {
                    warm->stock = Result<bakes::LightingFingerprints>(
                        std::vector<Diagnostic>{job_failure("Reading the level's original lighting", "BAKE.NO_STOCK")});
                }
            }
            // Freed before `finished`: reap_prewarm's join would otherwise wait for this teardown (a 5-15 ms UI tick).
            snapshot = ExportSnapshot{};
            known.reset();
            pipeline.reset();
            cache.reset();
            warm->finished.store(true, std::memory_order_release);
        });
        prewarm = std::move(warm);
    }

    // Returns true when anything the status reads changed.
    bool reap_prewarm() {
        std::erase_if(retired, [](const std::shared_ptr<Prewarm>& p) {
            if (!p->finished.load(std::memory_order_acquire)) return false;
            p->worker.join();
            return true;
        });
        if (!prewarm || !prewarm->finished.load(std::memory_order_acquire)) return false;
        prewarm->worker.join();
        if (prewarm->stock) foundation::fill_names(*prewarm->stock);
        if (prewarm->support) {
            support = std::move(prewarm->support);
            verdict_parts.reset();
        }
        if (prewarm->stock && prewarm->stock->ok()) {
            stock = prewarm->stock->value();
        } else if (prewarm->stock) {
            const auto diags = prewarm->stock->diagnostics();
            stock_error = diags.empty() ? Diagnostic{Severity::Blocking, "BAKE.NO_STOCK",
                                                     "The level's original lighting could not be read.", {}, {}}
                                        : diags.front();
        }
        if (prewarm->cached) remember({prewarm->cached->first, prewarm->cached->second});
        prewarm.reset();
        return true;
    }

    bool reap_job() {
        if (!job || !job->done()) return false;
        std::optional<Result<bakes::BakeState>> result = job->take_result();
        job.reset();
        job_stopped_at.reset();
        cache_warning.clear();
        if (std::exchange(job_for_old_level, false) || !result) return true;
        if (result->ok()) {
            for (const Diagnostic& d : result->diagnostics()) {
                if (d.severity == Severity::Warning) cache_warning = d.message;
            }
            fitted_probes = std::exchange(result->value().fitted_probes, nullptr);
            Baked baked{result->value().covers ? *result->value().covers : job_from, result->value()};
            remember(baked);
            finished = std::move(baked);
            return true;
        }
        const auto diags = result->diagnostics();
        const Diagnostic* first = nullptr;
        for (const Diagnostic& d : diags) {
            if (d.severity == Severity::Blocking) {
                first = &d;
                break;
            }
        }
        if (first && first->code == "BAKE.CANCELLED") return true;   // the bound state is untouched
        if (!first) {
            failure = Diagnostic{Severity::Blocking, "BAKE.FAILED",
                                 diags.empty() || diags.front().message.empty()
                                     ? std::string("The bake stopped without giving a reason. Your map is unchanged; try again.")
                                     : diags.front().message,
                                 {}, {}};
        } else if (first->code == "BAKE.NO_DXR") {
            no_dxr = first->message;
        } else {
            failure = *first;
        }
        return true;
    }

    void retire_bind() {
        if (pending_bind) retired_binds.push_back(std::move(pending_bind));
        pending_from.reset();
    }

    void start_bind(const bakes::BakeState& target, std::optional<bakes::LightingFingerprints> from) {
        pending_bind = pipeline->begin_bind(viewport, target);
        if (!pending_bind) {
            finish_bind(pipeline->bind(viewport, target), target, std::move(from));
            return;
        }
        pending_target = target;
        pending_from = std::move(from);
        pending_edited = false;
    }

    void bind(const bakes::BakeState& target, std::optional<bakes::LightingFingerprints> from) {
        if (pending_bind && same_parts(target, pending_target)) {
            pending_from = std::move(from);
            return;
        }
        retire_bind();
        if (same_parts(target, bound)) {
            bound_from = std::move(from);
            return;
        }
        if (refused_bind && same_parts(target, *refused_bind)) return;
        start_bind(target, std::move(from));
    }

    // Returns true when a pending bind landed.
    bool reap_bind() {
        std::erase_if(retired_binds, [](const std::unique_ptr<PendingBind>& b) { return b->ready(); });
        std::erase_if(index_writes, [](const std::future<void>& w) { return w.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
        if (!pending_bind || !pending_bind->ready()) return false;
        std::unique_ptr<PendingBind> landed = std::move(pending_bind);
        if (pending_edited) {
            start_bind(pending_target, std::move(pending_from));
            return !pending_bind;
        }
        const Status status = landed->install();
        finish_bind(status, pending_target, std::move(pending_from));
        return true;
    }

    void finish_bind(const Status& status, const bakes::BakeState& target, std::optional<bakes::LightingFingerprints> from) {
        const bool unbuilt = !status.diagnostics().empty() && status.diagnostics().front().code == "BAKE.UNBUILT";
        if (!status.ok() && !unbuilt) {
            refused_bind = target;
            failure = status.diagnostics().empty()
                          ? Diagnostic{Severity::Blocking, "BAKE.FAILED", "The viewport could not show the bake.", {}, {}}
                          : status.diagnostics().front();
            return;
        }
        // An unbuilt viewport still binds: the bake is sound, and Export and Play ship the bound state.
        viewport_note = unbuilt && (target.lighting || target.probes) ? status.diagnostics().front().message : std::string();
        refused_bind.reset();
        bound = target;
        bound_generation = session.generation();
        bound_from = std::move(from);
    }

    BakeStatus refresh() {
        BakeStatus status;
        if (!session.is_open()) {
            status.text = "No level open";
            return status;
        }
        // Known before the check below is done: the viewport lights such a map evenly from its first frame.
        status.custom_map = status.blank_map = codecs::stock_world_removed(session.document());
        if (!stock) {
            const std::vector<ActorId> imports = unbaked_import_actors(session.document(), bakes::LightingFingerprints{}, std::nullopt);
            std::ranges::set_difference(imports, opened_imports, std::back_inserter(status.unbaked_imports));
            if (stock_error) {
                status.badge = LightingBadge::Failed;
                status.text = stock_error->message;
            } else {
                status.text = "Reading the level's original lighting to check it is current";
            }
            return status;
        }
        if (!now) {
            status.text = "Checking the lighting";
            return status;
        }
        // Deleting a level's whole world makes it blank, and then its support decides the parts.
        if (!support && !prewarm && bake_support_matters(session.document(), shipped_parts)) start_prewarm(false, true);
        const bakes::StockState st = bakes::stock_state(*now, *stock);

        // The state the map should show: one baked from exactly this map, else the job that just
        // finished, else whatever is bound (labelled stale below). A stock part always shows stock.
        bakes::BakeState target = pending_bind ? pending_target : bound;
        std::optional<bakes::LightingFingerprints> from = pending_bind ? pending_from : bound_from;
        if (auto it = std::find_if(remembered.begin(), remembered.end(),
                                   [&](const Baked& b) { return matches(*now, b.from); });
            it != remembered.end()) {
            target = it->state;
            from = it->from;
        } else if (finished) {
            target = finished->state;
            from = finished->from;
        }
        finished.reset();
        if (st.lightmap_is_stock) target.lighting = nullptr;
        if (st.probes_are_stock) target.probes = nullptr;
        if (!target.lighting && !target.probes) from.reset();
        bind(target, std::move(from));

        std::vector<bakes::InstanceBakeState> surfaces = surface_states_of(*now, *stock, bound_from, bound, static_bounds());
        const bool keeps = keeps_game_light(session.lighting_source(), session.document());
        bakes::StaleSummary stale = shipped_staleness(*now, *stock, bound_from, bound, surfaces);
        if (keeps && !parts().probes) stale.probes_stale = stale.look_changed = false;
        const bool unsupported = support && !support->lighting;
        status = stale_status(stale, parts(), bound, unsupported ? std::string_view(support->reason) : std::string_view(),
                              codecs::stock_world_removed(session.document()));
        status.blank_map = codecs::stock_world_removed(session.document());
        status.keeps_game_light = keeps;
        if (keeps && status.badge == LightingBadge::Uncalibrated) {
            status.badge = LightingBadge::Current;
            status.text = kKeepsGameLightText;
        }
        status.changed_from_stock = bakes::compare(*now, *stock).changed_instances;
        if (unsupported) status.unsupported = support->reason;
        status.unbaked_imports = unbaked_import_actors(session.document(), *now, bound.lighting ? bound_from : std::nullopt, *stock);
        status.surfaces = std::move(surfaces);
        const Result<bakes::BakeParts> resolved = resolved_parts();
        if (!resolved.ok()) {
            status.badge = LightingBadge::Failed;
            status.text = resolved.diagnostics().front().message;
            status.can_bake = false;
        } else if (failure) {
            status.badge = LightingBadge::Failed;
            status.text = failure->message;
            status.failure_code = failure->code;
        } else if (no_dxr && status.can_bake) {
            status.badge = LightingBadge::NoDxr;
            status.text = *no_dxr;
            status.can_bake = false;
        } else if (!cache_warning.empty() && !status.stale.lighting_stale && !status.stale.probes_stale) {
            status.text += " (" + cache_warning + ")";
        }
        if (!failure && !viewport_note.empty()) status.text += " " + viewport_note;
        return status;
    }
};

BakeController::BakeController(EditorSession& session, render::PreviewRenderer& viewport,
                               std::shared_ptr<BakeCache> cache)
    : BakeController(session, viewport, std::move(cache), editor_bake_pipeline(&session), bakes::kShippedBakeParts) {}

BakeController::BakeController(EditorSession& session, render::PreviewRenderer& viewport,
                               std::shared_ptr<BakeCache> cache, std::shared_ptr<BakePipeline> pipeline,
                               bakes::BakeParts enabled)
    : state_(std::make_unique<State>(session, viewport, std::move(cache), std::move(pipeline), enabled)) {
    status_.text = "No level open";
}

BakeController::~BakeController() = default;

void BakeController::on_document_changed() {
    state_->fingerprint_memo = {};
    state_->debounce_until = Clock::now() + kDebounce;
    state_->verdict_parts.reset();
    if (state_->pending_bind) state_->pending_edited = true;
}

void BakeController::on_document_changed(std::span<const model::SceneDelta> edits) {
    bakes::forget_edited(state_->fingerprint_memo, state_->session.document(), edits);
    state_->debounce_until = Clock::now() + kDebounce;
    state_->verdict_parts.reset();
    if (state_->pending_bind) state_->pending_edited = true;
}

void BakeController::tick() {
    State& s = *state_;
    bool dirty = false;
    const bool open = s.session.is_open();
    if (open != s.was_open || (open && (s.session.settings().level_name != s.opened_level
                                        || s.session.corpus() != s.opened_corpus
                                        || s.session.generation() != s.opened_generation))) {
        s.was_open = open;
        s.opened_generation = s.session.generation();
        s.opened_level = open ? s.session.settings().level_name : std::string();
        s.opened_corpus = open ? s.session.corpus() : std::filesystem::path();
        s.level_changed();
        dirty = true;
    }
    dirty |= s.reap_prewarm();
    dirty |= s.reap_job();
    dirty |= s.let_stopped_job_end();
    dirty |= s.reap_bind();
    dirty |= s.reap_lookup();
    if (s.debounce_until && Clock::now() >= *s.debounce_until && open) {
        s.debounce_until.reset();
        s.now = lighting_fingerprints(s.session, s.fingerprint_memo);
        s.retire_lookup();
        s.lookup_wanted = true;
        dirty = true;
    }
    if (dirty) status_ = s.refresh();
    if (s.lookup_wanted && open && s.stock) {
        s.lookup_wanted = false;
        if (s.lookup_worthwhile()) s.start_lookup();
    }
    if (s.job) {
        const BakeJob::Poll poll = s.job->poll();
        status_.badge = LightingBadge::Baking;
        status_.progress = poll.fraction;
        status_.text = poll.text;
        status_.stopping = s.job->cancelled();
        status_.stage = poll.stage < std::size(kBakeStageNames) ? std::optional(static_cast<BakeStage>(poll.stage)) : std::nullopt;
        status_.can_bake = false;
    } else if (s.pending_bind) {
        // The bake is done but not on screen yet: it still reads as baking, so nothing calls it stale.
        status_.badge = LightingBadge::Baking;
        status_.progress = 1.f;
        status_.text = "Showing the bake";
        status_.stopping = false;
        status_.stage.reset();
        status_.can_bake = false;
    } else {
        status_.progress.reset();
        status_.stage.reset();
        status_.stopping = false;
    }
}

const BakeStatus& BakeController::status() const noexcept { return status_; }

model::BakeDelta BakeController::verdict() const {
    if (!state_->verdict_parts) state_->verdict_parts = parts();
    static const BakeStatus kUnchecked;
    return bake_delta_of(state_->debounce_until ? kUnchecked : status_, *state_->verdict_parts);
}

Status BakeController::request(BakeRequest request) {
    State& s = *state_;
    const auto refuse = [](std::string message) {
        return Status({{Severity::Blocking, "BAKE.REFUSED", std::move(message), {}, {}}});
    };
    if (s.job) return refuse("A bake is already running. Wait for it to finish or cancel it.");
    if (!s.ending_jobs.empty()) return refuse("The run you stopped is still ending. Try again in a moment.");
    if (!s.session.is_open()) return refuse("Open a level before baking its lighting.");
    if (std::optional<Diagnostic> loading = layers_loading(s.session.layer_load_in_flight(), "The bake")) return Status({*loading});
    const auto no_dxr = [](std::string message) { return Status({{Severity::Blocking, "BAKE.NO_DXR", std::move(message), {}, {}}}); };
    if (s.no_dxr) return no_dxr(*s.no_dxr);
    if (s.support && s.support->no_dxr) return no_dxr(no_dxr_bake_text());
    if (std::optional<Diagnostic> refusal = parts_refusal()) return Status({*refusal});
    if (!s.parts().lighting && !s.parts().probes) {
        if (s.support && !s.support->lighting) return refuse(unsupported_level_text(s.support->reason) + ".");
        return refuse("Lighting can't be re-baked yet - this export uses the original level's lighting and reflections.");
    }
    if (!s.stock) {
        return refuse(s.stock_error ? s.stock_error->message
                                    : "The level's original lighting is still being read. Try again in a moment.");
    }
    if (s.debounce_until || !s.now) {
        s.debounce_until.reset();
        s.now = lighting_fingerprints(s.session, s.fingerprint_memo);
    }
    ExportSnapshot snapshot = snapshot_for_export(s.session);
    // Stand-ins an encoder is compressing are waited for in the job; ones nothing will finish refuse here.
    if (std::optional<Diagnostic> stuck = texture_stand_ins_stuck(snapshot)) return Status({*stuck});
    fill_snapshot(snapshot);
    s.job_from = *s.now;
    s.failure.reset();
    // Not s.parts(): before the pre-warm delivers the support those are narrowed by a stand-in that drops
    // volumes and reflections. The job narrows the shipped parts by the real support (the snapshot's, or read).
    s.job = std::make_unique<BakeJob>(std::move(snapshot), request, s.cache, s.pipeline, s.shipped_parts);
    status_.badge = LightingBadge::Baking;
    status_.progress = 0.f;
    status_.text = kBakeStageNames[kStageGather];
    status_.stage = kStageGather;
    status_.stopping = false;
    status_.can_bake = false;
    return Status{};
}

bool BakeController::cancel() {
    if (!state_->job) return false;
    state_->stop_job();
    status_.stopping = true;
    return true;
}

// A state bound under an earlier open belongs to the level that was replaced; until tick() notices,
// the new level's viewport builds as it opens.
bakes::BakeState BakeController::bound() const {
    return state_->bound_generation == state_->session.generation() ? state_->bound : bakes::BakeState{};
}

bool BakeController::has_bound_lighting() const noexcept {
    return state_->bound_generation == state_->session.generation() && state_->bound.lighting != nullptr;
}

Status BakeController::carry_bound_to(BakeCache& to) const {
    const State& s = *state_;
    if (!s.bound_from || s.bound_generation != s.session.generation() || !s.session.is_open()) return Status{};
    if (!matches(lighting_fingerprints(s.session), *s.bound_from)) return Status{};
    if (s.bound.lighting) {
        Status stored = to.store(*s.bound.lighting);
        if (!stored.ok()) return stored;
    }
    if (s.bound.probes) {
        Status stored = to.store(*s.bound.probes);
        if (!stored.ok()) return stored;
    }
    to.note_baked_from(fingerprint_digest(*s.bound_from), s.bound);
    return Status{};
}

void BakeController::fill_snapshot(ExportSnapshot& snapshot) const {
    fill_export_snapshot(snapshot, state_->bound, state_->bound_from, state_->stock, state_->cache, state_->support, state_->pipeline.get());
}

bool BakeController::prewarming() const noexcept { return state_->prewarm != nullptr; }

bool BakeController::reading_stock() const noexcept {
    const State& s = *state_;
    if (!s.session.is_open()) return false;
    const bool opened_since_tick = s.opened_generation != s.session.generation();
    return opened_since_tick || (s.prewarm && !s.stock && !s.stock_error);
}

const std::optional<Diagnostic>& BakeController::stock_problem() const noexcept { return state_->stock_error; }

bool BakeController::still_ending() const noexcept { return !state_->ending_jobs.empty(); }

bool BakeController::looking_up() const noexcept { return state_->lookup != nullptr; }

bool BakeController::finding_lighting() const noexcept {
    const State& s = *state_;
    return s.opened_generation == s.session.generation() && (s.prewarm || s.lookup);
}

bakes::BakeParts BakeController::parts() const noexcept { return state_->parts(); }

const std::optional<BakeSupport>& BakeController::support() const noexcept { return state_->support; }

std::optional<Diagnostic> BakeController::parts_refusal() const {
    if (!state_->session.is_open()) return std::nullopt;
    const Result<bakes::BakeParts> resolved = state_->resolved_parts();
    if (resolved.ok()) return std::nullopt;
    return resolved.diagnostics().front();
}

const std::shared_ptr<BakePipeline>& BakeController::pipeline() const noexcept { return state_->pipeline; }

std::shared_ptr<const bakes::ProbeSet> BakeController::take_fitted_probes() { return std::exchange(state_->fitted_probes, nullptr); }

}  // namespace echo::ui
