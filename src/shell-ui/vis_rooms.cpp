#include <ui/vis_rooms.hpp>

#include <echo/assembler/level_script_reach.hpp>
#include <echo/assembler/visibility_policy.hpp>
#include <echo/distribution/install_detect.hpp>
#include <ui/app_jobs.hpp>
#include <ui/collision_overlay.hpp>
#include <ui/script_export.hpp>

#include <algorithm>
#include <chrono>
#include <mutex>

namespace echo::ui {
namespace {

std::string zone_name(const model::Document& doc, model::VisZoneId id) {
    const auto at = std::ranges::find(doc.vis_zones.user, id, &model::VisUserZone::id);
    return at == doc.vis_zones.user.end() ? std::string("a deleted zone") : at->name;
}

struct OpenPairsKey {
    VisPreviewStamp edit;
    u64             graphs{};
    bool            operator==(const OpenPairsKey&) const = default;
};
struct OpenPairs {
    std::mutex                            mutex;   // guards all but `generation`
    std::optional<OpenPairsKey>           key;     // the edit `pairs` was found for
    std::vector<VisZonePair>              pairs;
    std::future<std::vector<VisZonePair>> job;
    EditorController::DocumentSnapshot    copy;    // the job's, written over by the next one
    std::atomic<u64>                      generation{0};
};
OpenPairs g_open;

std::vector<Vec3> corners_of(const EditorController::CollisionBodies& bodies, std::shared_ptr<const EditorController::CollisionDecode> decode) {
    std::vector<Vec3> out;
    for (const codecs::Triangle& t : collision_surface(read_collision(bodies, std::move(decode)))) out.insert(out.end(), t.begin(), t.end());
    return out;
}

}  // namespace

std::shared_ptr<const ScriptReach> vis_scripts_of(const EditorController& c) {
    if (!vis_hides_drawn_zone(c.document().vis_zones)) return nullptr;
    static std::mutex                         mutex;
    static ContentStamp                       stamp;   // where an object stands changes nothing a script does
    static u64                                graphs_revision;
    static std::shared_ptr<const ScriptReach> reach;
    const script::GraphStore* graphs = c.session().graphs().get();
    const u64                 revision = graphs != nullptr ? graphs->revision() : 0;
    std::lock_guard           lock(mutex);
    if (reach != nullptr && stamp == c.content_stamp() && graphs_revision == revision) return reach;
    const std::filesystem::path& corpus = c.session().corpus();
    const StockFileFetch files = [&corpus](u64 type, u64 key, std::vector<u8>& out) { return dist::read_corpus_file(corpus, type, key, out); };
    reach = std::make_shared<const ScriptReach>(objects_scripts_change(c.document(), graphs, script_catalog(), c.session().export_map_name(), &files));
    stamp = c.content_stamp();
    graphs_revision = revision;
    return reach;
}

StockFileFetch vis_files(const std::filesystem::path& corpus, const model::Document& doc, const script::GraphStore* graphs, std::string_view map) {
    return with_own_scripts([corpus](u64 type, u64 key, std::vector<u8>& out) { return dist::read_corpus_file(corpus, type, key, out); },
                            still_own_scripts(doc, graphs, map), own_scripts_reach(doc, graphs, script_catalog(), map));
}

std::shared_ptr<VisRoomsRun> start_vis_rooms(const EditorController& c, Status& refused) {
    if (c.document().vis_zones.user.size() < 2) {
        refused = Status(std::vector<Diagnostic>{{Severity::Blocking, "VIS.ROOMS.TOO_FEW", "Draw at least two visibility zones first.", {}, {}}});
        return nullptr;
    }
    // The worker holds a raw pointer: the future waits for it before the flag goes.
    auto run = std::make_shared<VisRoomsRun>();
    run->stamp = vis_preview_stamp(c);
    const std::shared_ptr<script::GraphStore> graphs = c.session().graphs() ? snapshot_graphs(*c.session().graphs()) : nullptr;
    run->report = app_async([self = run.get(), doc = std::make_shared<const model::Document>(c.document()), graphs, corpus = c.session().corpus(),
                             map = c.session().export_map_name(), catalog = script_catalog(), bodies = c.collision_bodies(),
                             decode = c.cached_collision_decode()]() mutable -> Result<VisRoomsReport> {
        const StockFileFetch files = vis_files(corpus, *doc, graphs.get(), map);
        const ScriptReach    scripts = objects_scripts_change(*doc, graphs.get(), catalog, map, &files);
        std::vector<Vec3>    triangles;
        if (bodies && vis_hides_drawn_zone(doc->vis_zones)) triangles = corners_of(*bodies, std::move(decode));
        return vis_rooms_report(*doc, &files, scripts, triangles, &self->cancel);
    });
    return run;
}

Result<persist::AuthoredCommand> author_vis_pairs(const model::Document& doc, std::span<const VisZonePair> pairs, std::optional<model::VisSees> state) {
    const auto refused = [](std::string code, std::string message) {
        return Result<persist::AuthoredCommand>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
    };
    if (pairs.empty()) return refused("VIS.MODEL.MISSING_ZONE", "no pair of zones is chosen");
    model::VisZoneModel next = doc.vis_zones;
    const auto set = [&](model::VisZoneId from, model::VisZoneId to) {
        std::erase_if(next.sees, [&](const model::VisSeesOverride& s) { return s.from == from && s.to == to; });
        if (state) next.sees.push_back({from, to, *state});
    };
    for (const VisZonePair& p : pairs) {
        if (p.a == p.b) return refused("VIS.MODEL.SELF_SEES", "a zone always sees itself");
        set(p.a, p.b);
        set(p.b, p.a);
    }
    std::ranges::sort(next.sees, {}, [](const model::VisSeesOverride& s) { return std::pair{s.from, s.to}; });
    const char* label = !state ? "Reset what zones see" : *state == model::VisSees::See ? "Zones see each other" : "Zones hide each other";
    return persist::author_set_vis_zones(doc, std::move(next), label);
}

std::vector<VisZonePair> open_pairs_of(const EditorController& c, bool wait) {
    const std::shared_ptr<const ScriptReach> scripts = vis_scripts_of(c);
    if (scripts == nullptr) return {};
    const script::GraphStore* graphs = c.session().graphs().get();
    const OpenPairsKey        key{vis_preview_stamp(c), graphs != nullptr ? graphs->revision() : 0};
    std::shared_ptr<const model::Document> doc;
    {
        std::lock_guard lock(g_open.mutex);
        if (g_open.key == key) return g_open.pairs;
        if (!wait && g_open.job.valid() && g_open.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return {};
        if (std::optional<EditorController::ShippedCollisionInput> input = c.shipped_collision_input(g_open.copy)) doc = std::move(input->document);
    }
    if (doc == nullptr) return {};
    auto find = [scripts, key, doc = std::move(doc), corpus = c.session().corpus(),
                 bodies = c.collision_bodies(), decode = c.cached_collision_decode(),
                 snapshot = graphs != nullptr ? snapshot_graphs(*graphs) : nullptr, map = c.session().export_map_name()]() mutable {
        const StockFileFetch files = vis_files(corpus, *doc, snapshot.get(), map);
        std::vector<Vec3> triangles;
        if (bodies) triangles = corners_of(*bodies, decode);
        std::vector<VisZonePair> pairs = vis_open_pairs(*doc, corpus.empty() ? nullptr : &files, *scripts, triangles);
        doc.reset();   // so the next copy is written over this one
        std::lock_guard          lock(g_open.mutex);
        g_open.key = key;
        g_open.pairs = pairs;
        ++g_open.generation;
        return pairs;
    };
    if (wait) return find();
    std::lock_guard lock(g_open.mutex);
    g_open.job = app_async(std::move(find));
    return {};
}

u64 open_pairs_generation() noexcept { return g_open.generation; }

std::string vis_open_pair_warning(const model::Document& doc, const VisZonePair& p) {
    const std::string from = zone_name(doc, p.a), to = zone_name(doc, p.b);
    return "Players can see from " + from + " into " + to + ", so they will notice things in " + to + " missing. Let " + from + " see it, or close the opening.";
}

}  // namespace echo::ui
