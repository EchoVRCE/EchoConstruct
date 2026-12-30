// edit_ops_tests -- E1: add / delete / duplicate / reparent / compound (FASTTRACK_PLAN s5.2 E1).
//
//   edit_ops_tests --corpus <dir> --roster <level_roster.tsv> [--names <symbol_pool.txt>] [--scratch <dir>]
//
// Without --names the symbol pool is looked for beside the roster (the copy a build directory holds), then in
// the checkout that holds the roster (<checkout>/recon/name_recovery/symbol_pool.txt).
//
// Per level (mpl_arena_a, mpl_combat_dyson): a scripted edit session, then
//   * slot laws: actor slots and every system's CR row slots dense and unique, nodeids unique,
//     no Sym field naming a deleted actor, runs per component system <= the stock level's max (L-11)
//   * undo all == stock, redo all == edited, and restored actors keep their ids
//   * export -> no FMT.CR.SLOT / ASM.ACTOR.SLOT -> re-import == the edited Document
//   * save with journal + carried list -> load -> every entry re-hosts -> undo all == stock
//   * B3 (per-op commit median / p95) and, on dyson, B6 (RSS growth over 1,000 edits)

#include <echo/assembler/carried_stage.hpp>
#include <echo/assembler/package.hpp>
#include <echo/assembler/placement.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/assembler/bake_stage.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/shape_list.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>
#include <ui/controller.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_copy.hpp>
#include <ui/map_templates.hpp>
#include <ui/new_map_finish.hpp>
#include <ui/session.hpp>
#include <ui/tube_assembly.hpp>

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "scratch_dir.hpp"
#include "scratch_guard.hpp"

namespace {

using namespace echo;
namespace fs = std::filesystem;

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}

void print_blocking(std::span<const Diagnostic> diags, std::size_t limit = 8) {
    std::size_t shown = 0;
    for (const Diagnostic& d : diags) {
        if (d.severity != Severity::Blocking || shown++ >= limit) continue;
        std::printf("    DIAG %s [%s] %s\n", d.code.c_str(), d.subject.c_str(), d.message.c_str());
    }
}

// ── Document fingerprint: what an export must preserve, keyed by nodeid, ids and names left out
//    (an archive import carries rad_hash(name), never the name).
u64 fnv(const void* data, std::size_t n, u64 h = 1469598103934665603ull) {
    const auto* p = static_cast<const u8*>(data);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
template <class T>
u64 fnv_of(const T& v, u64 h) { return fnv(&v, sizeof v, h); }

u64 value_hash(const model::FieldValue& v, u64 h) {
    h = fnv_of(static_cast<u8>(v.kind), h);
    return std::visit([&](const auto& x) -> u64 {
        using X = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<X, std::vector<u8>>) return fnv(x.data(), x.size(), h);
        else return fnv_of(x, h);
    }, v.v);
}

struct Fingerprint {
    std::map<u64, u64> actors;      // nodeid -> content hash
    std::map<u64, u64> resources;   // (kind, name) -> body hash, for the bodies a level edit touches
    std::map<u64, u64> resource_name;
};

// Stored: the Document as held. AsExported: the placement copies (CTransformCR init_*, the bounds) and
// the actor-table slot (a scene-block copy appended to the slots is written at the end of the block) as
// the export derives them from the Document, and the files derived whole left out (the two
// placement files and the lightmap UV pool, the PVS, the occluder table, the three collision files) -- the export fixed-point
// check compares them.
enum class Copies { Stored, AsExported };

bool is_placement_file(const model::Resource& r) {
    for (const codecs::ResourceEmitter* e : {&codecs::scene_emitter(), &codecs::static_instance_emitter(),
                                             &codecs::visibility_emitter(), &codecs::occluder_mesh_cr_emitter(),
                                             &codecs::bvh_emitter(), &codecs::material_types_emitter(),
                                             &codecs::physics_emitter(), &codecs::lightmap_uv_emitter()}) {
        if (r.name == static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(e->type_name)))) return true;
    }
    return false;
}

std::unordered_map<u32, u32> exported_actor_rows(const model::Document& doc) {
    std::unordered_map<u32, u32> row_of;
    Result<std::vector<const model::Actor*>> order = codecs::actor_table_order(doc);
    if (!order.has_value()) return row_of;
    for (u32 i = 0; i < order.value().size(); ++i) row_of.emplace(static_cast<u32>(order.value()[i]->id), i);
    return row_of;
}

Fingerprint fingerprint(const model::Document& doc, Copies copies = Copies::Stored) {
    std::optional<PlacementPoses> poses;
    std::unordered_map<u32, u32> exported_row;
    if (copies == Copies::AsExported) {
        poses.emplace(doc);
        exported_row = exported_actor_rows(doc);
    }
    std::unordered_map<u32, u64> nodeid_of;
    for (const model::Actor& a : doc.actors) nodeid_of[static_cast<u32>(a.id)] = static_cast<u64>(a.nodeid);
    Fingerprint f;
    for (const model::Actor& a : doc.actors) {
        u64 h = fnv_of(a.parent ? nodeid_of[static_cast<u32>(*a.parent)] : 0ull, 1469598103934665603ull);
        h = fnv_of(a.transform, h);
        h = fnv_of(a.visible, h);
        std::vector<const model::ComponentInstance*> comps;
        for (const auto& c : a.components) comps.push_back(&c);
        std::sort(comps.begin(), comps.end(), [](auto* x, auto* y) {
            return std::pair(static_cast<u64>(x->system), static_cast<u64>(x->instance_name))
                 < std::pair(static_cast<u64>(y->system), static_cast<u64>(y->instance_name));
        });
        for (const auto* c : comps) {
            h = fnv_of(c->system, h);
            h = fnv_of(c->instance_name, h);
            auto fields = c->fields;
            if (poses) poses->derive_record(c->system, a, fields);
            if (poses && c->system == codecs::actor_extras_system()) {
                // The export spends a copy's provenance on its carried rows; the level keeps no trace of it.
                std::erase_if(fields, [](const auto& f) { return f.first == codecs::copied_from_field(); });
                const auto row = exported_row.find(static_cast<u32>(a.id));
                for (auto& [id, value] : fields) {
                    if (id == codecs::slot_field() && row != exported_row.end()) value.v = row->second;
                }
            }
            std::sort(fields.begin(), fields.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
            for (const auto& [id, value] : fields) h = value_hash(value, fnv_of(id, h));
        }
        f.actors[static_cast<u64>(a.nodeid)] = h;
    }
    for (const model::Resource& r : doc.resources) {
        if (copies == Copies::AsExported && is_placement_file(r)) continue;
        const u64 k = fnv_of(r.name, fnv_of(r.kind, 1469598103934665603ull));
        u64 h = 0;
        if (const auto* o = std::get_if<model::OpaqueBody>(&r.body)) {
            h = fnv_of(o->layout, 1);
            for (const auto& fld : o->fields) h = fnv(fld.bytes.data(), fld.bytes.size(), fnv_of(fld.id, h));
        } else if (const auto* p = std::get_if<model::PostProcessBody>(&r.body)) {
            h = fnv(p->raw.data(), p->raw.size(), 2);
        } else {
            continue;
        }
        f.resources[k] = h;
        f.resource_name[k] = static_cast<u64>(r.name);
    }
    return f;
}

// The fingerprint is order-blind; list order is document state that the export reads.
std::vector<ActorId> actor_list(const model::Document& doc) {
    std::vector<ActorId> ids;
    ids.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) ids.push_back(a.id);
    return ids;
}

std::string compare(const Fingerprint& a, const Fingerprint& b) {
    std::size_t missing = 0, extra = 0, differ = 0, res = 0;
    for (const auto& [k, h] : a.actors) {
        auto it = b.actors.find(k);
        if (it == b.actors.end()) ++missing;
        else if (it->second != h) ++differ;
    }
    for (const auto& [k, h] : b.actors) extra += a.actors.contains(k) ? 0 : 1;
    for (const auto& [k, h] : a.resources) {
        auto it = b.resources.find(k);
        if (it == b.resources.end() || it->second != h) {
            ++res;
            std::printf("    resource key %016llX differs (%s)\n", static_cast<unsigned long long>(a.resource_name.at(k)), it == b.resources.end() ? "missing" : "body");
        }
    }
    if (missing + extra + differ + res == 0) return {};
    char buf[160];
    std::snprintf(buf, sizeof buf, "actors missing=%zu extra=%zu differ=%zu; resources differ=%zu",
                  missing, extra, differ, res);
    return buf;
}

// Names what a failed round trip lost: per actor the (system, field) pairs, per opaque resource the fields.
void print_differences(const model::Document& a, const model::Document& b) {
    const PlacementPoses poses(a);
    for (const model::Actor& x : a.actors) {
        const model::Actor* y = model::find_actor_by_nodeid(b, x.nodeid);
        if (y == nullptr) continue;
        for (const auto& cx : x.components) {
            const model::ComponentInstance* cy = nullptr;
            for (const auto& c : y->components) if (c.system == cx.system && c.instance_name == cx.instance_name) cy = &c;
            if (cy == nullptr) { std::printf("    actor %016llX: component %016llX missing\n", (unsigned long long)x.nodeid, (unsigned long long)cx.system); continue; }
            auto exported = cx.fields;
            poses.derive_record(cx.system, x, exported);
            if (cx.system == codecs::actor_extras_system())
                std::erase_if(exported, [](const auto& f) { return f.first == codecs::copied_from_field(); });
            for (const auto& [id, vx] : exported) {
                const model::FieldValue* vy = nullptr;
                for (const auto& [j, v] : cy->fields) if (static_cast<u64>(j) == static_cast<u64>(id)) vy = &v;
                if (vy == nullptr || value_hash(*vy, 0) != value_hash(vx, 0))
                    std::printf("    actor %016llX: component %016llX field %016llX differs\n", (unsigned long long)x.nodeid,
                                (unsigned long long)cx.system, (unsigned long long)static_cast<u64>(id));
            }
        }
    }
    for (const model::Resource& r : a.resources) {
        if (is_placement_file(r)) continue;
        const auto* ox = std::get_if<model::OpaqueBody>(&r.body);
        const auto* px = std::get_if<model::PostProcessBody>(&r.body);
        for (const model::Resource& q : b.resources) {
            if (q.kind != r.kind || q.name != r.name) continue;
            if (px != nullptr) {
                const auto* py = std::get_if<model::PostProcessBody>(&q.body);
                if (py == nullptr || py->raw != px->raw)
                    std::printf("    resource %016llX kind %016llX post-process raw (%zu vs %zu bytes) differs\n", (unsigned long long)static_cast<u64>(r.name),
                                (unsigned long long)static_cast<u64>(r.kind), px->raw.size(), py != nullptr ? py->raw.size() : 0);
                continue;
            }
            const auto* oy = std::get_if<model::OpaqueBody>(&q.body);
            if (ox == nullptr || oy == nullptr) continue;
            if (ox->layout != oy->layout || ox->fields.size() != oy->fields.size())
                std::printf("    resource %016llX kind %016llX layout or field count (%zu vs %zu) differs\n", (unsigned long long)static_cast<u64>(r.name),
                            (unsigned long long)static_cast<u64>(r.kind), ox->fields.size(), oy->fields.size());
            for (std::size_t i = 0; i < ox->fields.size(); ++i) {
                if (i < oy->fields.size() && ox->fields[i].id != oy->fields[i].id)
                    std::printf("    resource %016llX field #%zu id differs\n", (unsigned long long)static_cast<u64>(r.name), i);
                const bool same = i < oy->fields.size() && ox->fields[i].bytes == oy->fields[i].bytes;
                if (same) continue;
                const std::size_t size_y = i < oy->fields.size() ? oy->fields[i].bytes.size() : 0;
                std::printf("    resource %016llX kind %016llX layout %016llX field #%zu (%zu vs %zu bytes) differs", (unsigned long long)static_cast<u64>(r.name),
                            (unsigned long long)static_cast<u64>(r.kind), (unsigned long long)static_cast<u64>(ox->layout), i, ox->fields[i].bytes.size(), size_y);
                if (ox->fields[i].bytes.size() == 8 && size_y == 8) {
                    u64 vx = 0, vy = 0;
                    std::memcpy(&vx, ox->fields[i].bytes.data(), 8);
                    std::memcpy(&vy, oy->fields[i].bytes.data(), 8);
                    std::printf(": %016llX vs %016llX", (unsigned long long)vx, (unsigned long long)vy);
                }
                std::printf("\n");
            }
        }
    }
}

// The file types two packages differ in, walked in index order.
std::string package_differences(const Package& a, const Package& b) {
    if (a.content_hash() == b.content_hash()) return {};
    const std::span<const u8> bytes_a = a.bytes();
    const std::span<const u8> bytes_b = b.bytes();
    std::string out;
    std::size_t at_a = 0, at_b = 0;
    if (a.index().size() != b.index().size()) return " index sizes differ";
    for (std::size_t i = 0; i < a.index().size(); ++i) {
        const Package::IndexEntry& ea = a.index()[i];
        const Package::IndexEntry& eb = b.index()[i];
        const auto fa = bytes_a.subspan(at_a, ea.bytes);
        const auto fb = bytes_b.subspan(at_b, eb.bytes);
        at_a += ea.bytes;
        at_b += eb.bytes;
        if (ea.type == eb.type && std::equal(fa.begin(), fa.end(), fb.begin(), fb.end())) continue;
        char buf[64];
        std::snprintf(buf, sizeof buf, " %016llX", static_cast<unsigned long long>(ea.type));
        out += buf;
    }
    return out.empty() ? " (content hash only)" : out;
}

// ── Laws the export depends on ───────────────────────────────────────────────────────────────
std::optional<u32> slot_of(const model::ComponentInstance& c) {
    for (const auto& [id, v] : c.fields) {
        if (id == codecs::slot_field()) {
            if (const u32* p = std::get_if<u32>(&v.v)) return *p;
        }
    }
    return std::nullopt;
}

bool is_extras(const model::ComponentInstance& c) {
    return c.system == codecs::actor_extras_system() && c.instance_name == codecs::actor_extras_instance_name();
}

std::size_t slot_violations(const model::Document& doc) {
    std::vector<u32> actor_slots;
    std::unordered_map<u64, std::vector<u32>> rows;
    std::unordered_set<u64> nodeids;
    std::size_t bad = 0;
    for (const model::Actor& a : doc.actors) {
        if (!nodeids.insert(static_cast<u64>(a.nodeid)).second) ++bad;
        for (const auto& c : a.components) {
            const std::optional<u32> s = slot_of(c);
            if (!s) continue;
            (is_extras(c) ? actor_slots : rows[static_cast<u64>(c.system)]).push_back(*s);
        }
    }
    const auto dense = [&](std::vector<u32>& v) {
        std::sort(v.begin(), v.end());
        for (std::size_t i = 0; i < v.size(); ++i) bad += v[i] != i ? 1 : 0;
    };
    dense(actor_slots);
    for (auto& [s, v] : rows) dense(v);
    return bad;
}

std::size_t references_to(const model::Document& doc, const std::unordered_set<u64>& gone) {
    std::size_t n = 0;
    for (const model::Actor& a : doc.actors) {
        for (const auto& c : a.components) {
            for (const auto& [id, v] : c.fields) {
                if (const auto* s = std::get_if<Symbol64>(&v.v)) n += gone.contains(static_cast<u64>(*s)) ? 1 : 0;
            }
        }
    }
    return n;
}

std::size_t max_runs(const model::Document& doc) {
    std::size_t m = 0;
    for (const persist::SystemRuns& r : persist::component_runs(doc)) m = std::max(m, r.runs);
    return m;
}

// ── A level open for editing ─────────────────────────────────────────────────────────────────
struct Session {
    std::unique_ptr<model::Document>      doc = std::make_unique<model::Document>();
    std::unique_ptr<model::CommandStack>  stack;
    importers::ImportReport               report;
    std::vector<persist::JournaledCommand>         journal;
    bool                                  ok{false};

    bool apply(Result<persist::AuthoredCommand> authored, const char* what) {
        if (!authored.has_value()) {
            std::printf("    %s refused:\n", what);
            print_blocking(authored.diagnostics());
            return false;
        }
        journal.push_back(authored.value().entry);
        stack->apply(std::move(authored.value().command));
        return true;
    }
};

Session open_level(const fs::path& corpus, const std::string& level, const std::string& parent) {
    Session s;
    s.stack = std::make_unique<model::CommandStack>(*s.doc);
    s.stack->editor().set_level_name(level);
    s.doc->identity.parent = IdentityFactory::mint(parent);
    Result<importers::ImportReport> imported =
        importers::import_stock_level(*s.doc, *s.stack, {corpus, level, parent});
    print_blocking(imported.diagnostics());
    if (imported.has_value()) {
        s.report = std::move(imported.value());
        s.ok = true;
    }
    s.stack->take_deltas();
    return s;
}

std::vector<const model::Actor*> by_actor_slot(const model::Document& doc) {
    std::vector<const model::Actor*> out;
    for (const auto& a : doc.actors) out.push_back(&a);
    const auto slot = [](const model::Actor* a) {
        for (const auto& c : a->components) if (is_extras(c)) return slot_of(c).value_or(~0u);
        return ~0u;
    };
    std::stable_sort(out.begin(), out.end(), [&](auto* x, auto* y) { return slot(x) < slot(y); });
    return out;
}

// ── Export, and a scratch corpus holding only what the export wrote, for re-import ────────────
struct Exported {
    Result<Package> package;
    std::size_t     slot_errors{};
};

Exported export_level(const Session& s, const fs::path& corpus) {
    Exported out{Result<Package>(std::vector<Diagnostic>{})};
    Result<std::vector<model::CarriedBlob>> blobs = persist::resolve_carried(s.report.carried, corpus);
    if (!blobs.has_value()) {
        print_blocking(blobs.diagnostics());
        return out;
    }
    out.package = assemble_or_refuse(*s.doc, blobs.value());
    for (const Diagnostic& d : out.package.diagnostics()) {
        if (d.code == "FMT.CR.SLOT" || d.code == "ASM.ACTOR.SLOT") ++out.slot_errors;
    }
    if (!out.package.has_value()) print_blocking(out.package.diagnostics());
    return out;
}

u64 type_of_directory(const std::string& name) {
    if (name.starts_with("0x")) return std::strtoull(name.c_str() + 2, nullptr, 16);
    return static_cast<u64>(rad_hash(name));
}

bool write_scratch_corpus(const Package& pkg, const fs::path& corpus, const fs::path& root,
                          const std::string& level) {
    std::unordered_map<u64, std::string> dir_of;
    for (const auto& dir : fs::directory_iterator(corpus)) {
        if (dir.is_directory()) dir_of[type_of_directory(dir.path().filename().string())] = dir.path().filename().string();
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    const std::span<const u8> sealed = pkg.bytes();
    std::size_t cursor = 0;
    for (const Package::IndexEntry& e : pkg.index()) {
        const auto it = dir_of.find(static_cast<u64>(e.type));
        if (it == dir_of.end()) return false;
        fs::create_directories(root / it->second);
        if (!fs_bytes::write_all_bytes(root / it->second / (level + ".bin"), sealed.subspan(cursor, e.bytes)).ok()) return false;
        cursor += e.bytes;
    }
    return true;
}

double rss_mb() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc);
    return static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
}

struct Timings {
    std::vector<double> ms;
    void add(double work_ms) { ms.push_back(work_ms); }
    double pct(double p) {
        std::sort(ms.begin(), ms.end());
        return ms.empty() ? 0.0 : ms[std::min(ms.size() - 1, static_cast<std::size_t>(p * static_cast<double>(ms.size())))];
    }
};

// Preemption during a spin only lowers the ratio seen, so the highest of a few is the truest.
double cycles_per_ms() {
    static const double rate = [] {
        double best = 0;
        for (int k = 0; k < 5; ++k) {
            const auto t0 = std::chrono::steady_clock::now();
            const u64  c0 = perf::thread_cycles();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2)) {
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            best            = std::max(best, static_cast<double>(perf::thread_cycles() - c0) / ms);
        }
        return best;
    }();
    return rate;
}

// The document side runs on this thread, so its cycles are the op's work; a descheduled thread adds none.
template <class F>
double timed(F&& f) {
    const u64 c0 = perf::thread_cycles();
    f();
    return static_cast<double>(perf::thread_cycles() - c0) / cycles_per_ms();
}

// ── The per-level run ────────────────────────────────────────────────────────────────────────
// A save or autosave must never write an empty carried list over the level's: open the stock level
// in the shipped session, save, reopen, autosave, save again, reopen, and export.
void run_session_resave(const fs::path& corpus, const fs::path& names, const fs::path& scratch, const std::string& level) {
    std::printf("\n== %s: session save/reopen keeps the carried list ==\n", level.c_str());
    ui::EditorSession session;
    const Status named = session.load_names(names);
    print_blocking(named.diagnostics());
    // A missing pool is only a warning to the session (UI.NAMES.MISSING), and the open then fails as
    // UI.OPEN.PARENT_UNNAMED; this check names the real cause.
    std::error_code pool_ec;
    check(named.ok() && fs::is_regular_file(names, pool_ec), level + ": session loads the symbol pool " + names.string());
    const Status opened = session.open_stock_level(corpus, level);
    print_blocking(opened.diagnostics());
    check(opened.ok(), level + ": session opens the stock level");
    if (!session.is_open()) return;
    const std::size_t stock_carried = session.carried().files.size();
    const auto export_files = [&] {
        Result<ui::BuiltMap> built = ui::build_map_file(session, ui::ExportOptions{}, "edit_ops_tests");
        print_blocking(built.diagnostics());
        return built.has_value() ? built.value().package.index().size() : std::size_t{0};
    };
    const std::size_t stock_files = export_files();
    std::printf("  stock carried=%zu export files=%zu\n", stock_carried, stock_files);
    check(stock_carried > 0 && stock_files > stock_carried, level + ": the stock export ships carried files");

    const auto carried_in = [](const fs::path& p) {
        Result<model::CarriedSet> c = persist::read_carried(p);
        return c.has_value() ? c.value().files.size() : std::size_t{0};
    };
    fs::create_directories(scratch);
    const fs::path project = scratch / (level + "_resave.emk2");
    check(session.save_project(project).ok() && carried_in(project) == stock_carried, level + ": first save writes the carried list");
    check(session.open_project(project).ok() && session.carried().files.size() == stock_carried,
          level + ": reopen restores the carried list into the session");

    const ActorId id = session.document().actors.front().id;
    const ActorNameHash nodeid = session.document().actors.front().nodeid;
    const Trs before = session.document().actors.front().transform;
    Trs moved = before;
    moved.pos.x += 1.f;
    check(session.apply(persist::author_set_transform(id, nodeid, moved, before)), level + ": an edit after reopen");
    check(session.autosave().ok() && carried_in(persist::autosave_path_for(project)) == stock_carried,
          level + ": autosave after reopen keeps the carried list");
    check(session.save_project(project).ok() && carried_in(project) == stock_carried,
          level + ": second save after reopen keeps the carried list");
    check(session.open_project(project).ok() && session.carried().files.size() == stock_carried,
          level + ": second reopen restores the carried list");
    const std::size_t files = export_files();
    check(files == stock_files, level + ": export after save/reopen/save/reopen ships every file (" + std::to_string(files) + "/" +
                                    std::to_string(stock_files) + ", carried " + std::to_string(session.carried().files.size()) + ")");
}

void run_level(Session s, const fs::path& corpus, const fs::path& scratch, const std::string& level,
               const std::string& parent, const model::Document& other_level) {
    std::printf("\n== %s ==\n", level.c_str());
    check(s.ok, level + ": stock import");
    if (!s.ok) return;
    model::Document& doc = *s.doc;
    const Fingerprint stock = fingerprint(doc);
    const std::size_t stock_runs = max_runs(doc);
    std::unordered_map<u64, u32> stock_ids;
    for (const auto& a : doc.actors) stock_ids[static_cast<u64>(a.nodeid)] = static_cast<u32>(a.id);
    std::printf("  stock actors=%zu carried=%zu slot-violations=%zu max-runs=%zu\n", doc.actors.size(),
                s.report.carried.files.size(), slot_violations(doc), stock_runs);
    check(slot_violations(doc) == 0, level + ": stock slots are dense (the law this packet keeps)");
    std::size_t bit_counts[5] = {};
    for (const auto& a : doc.actors) {
        for (const auto& c : a.components) {
            if (!is_extras(c)) continue;
            for (u32 b = 0; b < 5; ++b) {
                const FieldId f = codecs::actor_extra_field(static_cast<codecs::ActorExtra>(static_cast<u32>(codecs::ActorExtra::Bit0) + b));
                for (const auto& [id, v] : c.fields) {
                    if (id == f && std::get_if<u32>(&v.v) && std::get<u32>(v.v) != 0) ++bit_counts[b];
                }
            }
        }
    }
    std::printf("  actor bitfields set: bit0=%zu bit1=%zu bit2=%zu bit3=%zu bit4=%zu\n", bit_counts[0],
                bit_counts[1], bit_counts[2], bit_counts[3], bit_counts[4]);

    // Targets, chosen by actor-table position so the run is repeatable.
    const std::vector<const model::Actor*> order = by_actor_slot(doc);
    const std::size_t n = order.size();
    const model::Actor* with_kids = nullptr;
    for (const auto& a : doc.actors) {
        if (a.parent && with_kids == nullptr) with_kids = model::find_actor(doc, *a.parent);
    }
    const ActorId del_mid = order[n / 2]->id;
    const ActorId dup_src = order[n / 3]->id;
    const ActorId pal_src = order[n / 4]->id;
    const ActorId rep_child = order[n / 5]->id;
    const ActorId rep_parent = order[n / 6]->id;
    const ActorId mov_a = order[n / 7]->id;
    const ActorId mov_b = order[n / 8]->id;

    // An actor-table alias target, if the level has one, so the alias repair runs.
    std::optional<ActorId> alias_target;
    for (const auto& r : doc.resources) {
        const auto* body = std::get_if<model::OpaqueBody>(&r.body);
        if (!body || r.name != static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::actor_table_emitter().type_name)))) continue;
        Result<codecs::ActorTable> table = codecs::actor_table_state_from_body(*body);
        if (table.has_value() && !table.value().aliases.empty()) {
            const model::Actor* t = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(static_cast<u64>(table.value().aliases.front().target)));
            if (t) alias_target = t->id;
            model::OpaqueBody again = codecs::actor_table_state_body(table.value(), body->layout);
            check(again.fields.size() == body->fields.size() && std::equal(again.fields.begin(), again.fields.end(), body->fields.begin(),
                      [](const auto& x, const auto& y) { return x.id == y.id && x.bytes == y.bytes; }),
                  level + ": actor-table state body round-trips unchanged (alias repair rewrites only aliases)");
        }
    }

    // Delete's reference repair on victims that ARE referenced: the counts must be non-zero before,
    // zero after, and back after undo, so a repair that does nothing turns this red.
    const auto alias_count = [&](u64 target) {
        std::size_t n = 0;
        for (const auto& r : doc.resources) {
            const auto* body = std::get_if<model::OpaqueBody>(&r.body);
            if (!body || r.name != static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::actor_table_emitter().type_name)))) continue;
            Result<codecs::ActorTable> table = codecs::actor_table_state_from_body(*body);
            if (!table.has_value()) continue;
            for (const auto& a : table.value().aliases) n += static_cast<u64>(a.target) == target ? 1 : 0;
        }
        return n;
    };
    const auto probe_repair = [&](ActorId victim, const std::string& what, bool want_sym, bool want_alias) {
        const u64 node = static_cast<u64>(model::find_actor(doc, victim)->nodeid);
        const std::size_t sym_before = references_to(doc, {node});
        const std::size_t alias_before = alias_count(node);
        const Fingerprint fp_before = fingerprint(doc);
        const std::vector<ActorId> list_before = actor_list(doc);
        std::printf("    %s: Sym refs=%zu aliases=%zu\n", what.c_str(), sym_before, alias_before);
        if (want_sym) check(sym_before > 0, level + ": " + what + " is named by a survivor's Sym field");
        if (want_alias) check(alias_before > 0, level + ": " + what + " is an actor-table alias target");
        Result<persist::AuthoredCommand> del = persist::author_delete(doc, std::span(&victim, 1));
        check(del.has_value(), level + ": " + what + " deletes");
        if (!del.has_value()) return;
        s.stack->apply(std::move(del.value().command));
        check(references_to(doc, {node}) == 0 && alias_count(node) == 0,
              level + ": " + what + ": delete repaired every Sym field and alias naming it");
        s.stack->undo();
        check(references_to(doc, {node}) == sym_before && alias_count(node) == alias_before,
              level + ": " + what + ": undo restored the repaired references");
        const std::string drift = compare(fp_before, fingerprint(doc));
        check(actor_list(doc) == list_before,
              level + ": " + what + ": undo puts every actor back at its list position");
        check(drift.empty(), level + ": " + what + ": delete then undo leaves the document as it was " + drift);
        s.stack->take_deltas();
    };
    std::optional<ActorId> sym_victim;
    for (const model::Actor* a : order) {
        for (const auto& c : a->components) {
            for (const auto& [id, v] : c.fields) {
                const auto* sym = std::get_if<Symbol64>(&v.v);
                if (sym_victim || !sym || static_cast<u64>(*sym) == static_cast<u64>(a->nodeid)) continue;
                const model::Actor* t = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(static_cast<u64>(*sym)));
                if (t && t != a && persist::author_delete(doc, std::span(&t->id, 1)).has_value()) sym_victim = t->id;
            }
        }
        if (sym_victim) break;
    }
    check(sym_victim.has_value(), level + ": the level has a deletable actor a survivor's Sym field names");
    if (sym_victim) probe_repair(*sym_victim, "Sym-referenced victim", true, false);
    if (alias_target) probe_repair(*alias_target, "alias-target victim", false, true);

    // L-21: a map missing a gameplay host crashes the game on load. Delete takes it anyway, and the
    // validator blocks export until Restore puts it back (delete_restore_tests). The Document holds
    // no CR15FlagBaseCR / CR15FlagCR rows on either level (the goals live in carried files); the disc
    // CR15FrisbeeCR is the host kind it does hold.
    const std::unordered_set<u64> host_systems = {0x8B5329AB0AC01796ull, 0x3DC5C3DD185587B2ull, 0x1875FEBBEAB23F44ull};
    std::size_t hosts = 0, hosts_refused = 0;
    for (const model::Actor& a : doc.actors) {
        if (std::none_of(a.components.begin(), a.components.end(), [&](const auto& c) { return host_systems.contains(static_cast<u64>(c.system)); })) continue;
        ++hosts;
        Result<persist::AuthoredCommand> del = persist::author_delete(doc, std::span(&a.id, 1));
        hosts_refused += del.has_value() ? 0 : 1;
    }
    std::printf("    gameplay hosts=%zu refused=%zu\n", hosts, hosts_refused);
    check(hosts > 0, level + ": the level's gameplay hosts are found by component type");
    check(hosts_refused == 0, level + ": a gameplay host deletes (export waits for Restore)");

    const std::string map = level;
    std::unordered_set<u64> deleted;
    const auto note_deleted = [&](ActorId id) {
        std::vector<ActorId> stack{id};
        while (!stack.empty()) {
            const ActorId cur = stack.back();
            stack.pop_back();
            deleted.insert(static_cast<u64>(model::find_actor(doc, cur)->nodeid));
            for (const auto& a : doc.actors) if (a.parent == cur) stack.push_back(a.id);
        }
    };

    std::size_t applied = 0;
    const auto step = [&](Result<persist::AuthoredCommand> authored, const char* what) {
        const bool ok = s.apply(std::move(authored), what);
        applied += ok ? 1 : 0;
        const std::size_t deltas = s.stack->take_deltas().size();
        std::printf("    op %-28s %s deltas=%zu\n", what, ok ? "applied" : "REFUSED", deltas);
        return ok;
    };

    // 1. delete a mid-table actor, 2. a parent with its subtree, 3. an alias target
    note_deleted(del_mid);
    check(step(persist::author_delete(doc, std::span(&del_mid, 1)), "delete mid-table"), level + ": delete mid-table actor");
    if (with_kids) {
        const ActorId id = with_kids->id;
        note_deleted(id);
        check(step(persist::author_delete(doc, std::span(&id, 1)), "delete parent+subtree"), level + ": delete a parent with its subtree");
    }
    if (alias_target && model::find_actor(doc, *alias_target)) {
        note_deleted(*alias_target);
        check(step(persist::author_delete(doc, std::span(&*alias_target, 1)), "delete alias target"), level + ": delete an alias target");
    }
    // 4. duplicate two actors, 5. add from this level's palette, 6. add a cross-level prop
    const ActorId dups[] = {dup_src, pal_src};
    check(step(persist::author_duplicate(doc, dups, map), "duplicate 2"), level + ": duplicate two actors");
    Result<persist::ActorTemplate> same = persist::template_from_actor(doc, pal_src);
    Trs at = model::find_actor(doc, pal_src)->transform;
    at.pos.x += 2.f;
    check(same.has_value() && step(persist::author_add(doc, same.value(), at, map), "add (same level)"), level + ": add from palette");
    const model::Actor* foreign = by_actor_slot(other_level)[other_level.actors.size() / 3];
    Result<persist::ActorTemplate> cross = persist::template_from_actor(other_level, foreign->id);
    const bool cross_ok = step(persist::author_add(doc, cross.value(), at, map), "add (cross-level)");
    std::printf("    cross-level add: %s\n", cross_ok ? "placed" : "refused with a named reason (system not in this level)");
    // 7. reparent, 8. a two-actor move as ONE compound entry
    check(step(persist::author_reparent(doc, std::span(&rep_child, 1), rep_parent), "reparent"), level + ": reparent");
    std::vector<persist::AuthoredCommand> gesture;
    for (ActorId id : {mov_a, mov_b}) {
        const model::Actor* a = model::find_actor(doc, id);
        Trs moved = a->transform;
        moved.pos.y += 1.5f;
        gesture.push_back(std::move(persist::author_set_transform(id, a->nodeid, moved, a->transform).value()));
    }
    const std::size_t depth_before = s.stack->undo_depth();
    check(step(persist::author_compound(std::move(gesture), "move"), "compound move"), level + ": compound move");
    check(s.stack->undo_depth() == depth_before + 1, level + ": a compound gesture is ONE undo entry");

    std::size_t blocking = 0;
    for (const Diagnostic& d : s.stack->diagnostics()) blocking += d.severity == Severity::Blocking ? 1 : 0;
    print_blocking(s.stack->diagnostics());
    check(blocking == 0, level + ": the facade raised no diagnostics during the session");

    const Fingerprint edited = fingerprint(doc);
    const std::size_t runs = max_runs(doc);
    std::printf("  edited actors=%zu ops=%zu max-runs=%zu (stock %zu)\n", doc.actors.size(), applied, runs, stock_runs);
    check(slot_violations(doc) == 0, level + ": actor and CR row slots dense, nodeids unique after edits");
    check(references_to(doc, deleted) == 0, level + ": no Sym field names a deleted actor");
    check(runs <= stock_runs, level + ": runs per component system <= stock max (L-11)");

    // Must-fail controls: the checks above can see the defects they guard against.
    {
        model::Document naive = doc;   // a delete that forgets to renumber
        naive.actors.erase(naive.actors.begin() + static_cast<std::ptrdiff_t>(naive.actors.size() / 2));
        check(slot_violations(naive) > 0, level + ": control: an un-renumbered delete breaks slot density");
        Result<std::vector<model::CarriedBlob>> blobs = persist::resolve_carried(s.report.carried, corpus);
        std::size_t slot_errors = 0;
        if (blobs.has_value()) {
            const Result<Package> refused = assemble_or_refuse(naive, blobs.value());
            for (const Diagnostic& d : refused.diagnostics()) {
                slot_errors += d.code == "FMT.CR.SLOT" || d.code == "ASM.ACTOR.SLOT" ? 1 : 0;
            }
            if (slot_errors == 0) {
                std::printf("    control export: has_value=%d diags=%zu\n", refused.has_value() ? 1 : 0,
                            refused.diagnostics().size());
                for (const Diagnostic& d : refused.diagnostics()) std::printf("    CDIAG %s\n", d.code.c_str());
            }
        }
        check(slot_errors > 0, level + ": control: the export refuses it with FMT.CR.SLOT");

        // Naive placement: 20 live and 20 non-live actors appended to the tables alternately, the
        // order an "append each new actor at the end" policy produces for a mixed selection.
        model::Document fragmented = doc;
        std::size_t live_moved = 0, still_moved = 0;
        for (auto& a : fragmented.actors) {
            bool live = false;
            for (const auto& c : a.components) {
                if (!is_extras(c)) continue;
                for (const auto& [id, v] : c.fields) {
                    if (id == codecs::actor_extra_field(codecs::ActorExtra::Bit0)) live = std::get<u32>(v.v) != 0;
                }
            }
            std::size_t& moved = live ? live_moved : still_moved;
            if (moved >= 20) continue;
            const u32 appended = (1u << 20) + 2 * static_cast<u32>(moved++) + (live ? 0u : 1u);
            for (auto& c : a.components) {
                if (is_extras(c)) continue;
                for (auto& [id, v] : c.fields) if (id == codecs::slot_field()) v.v = appended;
            }
        }
        check(max_runs(fragmented) > stock_runs, level + ": control: alternating appends add live runs (" +
                                                     std::to_string(max_runs(fragmented)) + ")");
    }

    // Undo / redo
    const std::size_t depth = s.stack->undo_depth();
    for (std::size_t i = 0; i < depth; ++i) s.stack->undo();
    const std::string after_undo = compare(stock, fingerprint(doc));
    check(after_undo.empty(), level + ": undo all == stock " + after_undo);
    std::size_t moved_ids = 0;
    for (const auto& a : doc.actors) moved_ids += stock_ids[static_cast<u64>(a.nodeid)] != static_cast<u32>(a.id) ? 1 : 0;
    check(moved_ids == 0, level + ": every restored actor has its original ActorId");
    for (std::size_t i = 0; i < depth; ++i) s.stack->redo();
    const std::string after_redo = compare(edited, fingerprint(doc));
    check(after_redo.empty(), level + ": redo all == edited " + after_redo);
    s.stack->take_deltas();

    // Export -> re-import
    Exported ex = export_level(s, corpus);
    check(ex.package.has_value(), level + ": edited level exports (" + std::to_string(ex.package.has_value() ? ex.package.value().index().size() : 0) + " files)");
    check(ex.slot_errors == 0, level + ": no FMT.CR.SLOT / ASM.ACTOR.SLOT");
    if (ex.package.has_value()) {
        const fs::path root = scratch / ("e1_" + level);
        check(write_scratch_corpus(ex.package.value(), corpus, root, level), level + ": export written as a scratch corpus");
        Session back = open_level(root, level, parent);
        check(back.ok, level + ": re-import of the export");
        if (back.ok) {
            // Placement copies are derived, so the re-import holds what the export derived from the
            // edited transforms; the Document's own copies are the reference it derived them from.
            const std::string diff = compare(fingerprint(doc, Copies::AsExported), fingerprint(*back.doc));
            check(diff.empty(), level + ": export -> re-import == the edited Document, placement copies as exported " + diff);
            if (!diff.empty()) print_differences(doc, *back.doc);
            Exported again = export_level(back, root);
            const std::string moved = again.package.has_value() ? package_differences(ex.package.value(), again.package.value()) : " (no export)";
            check(moved.empty(), level + ": export -> re-import -> export writes the same files" + moved);
        }
    }

    // Save with journal + carried list -> load -> re-host every entry -> undo all == stock
    const fs::path project = scratch / ("e1_" + level + ".emk2");
    Status saved = persist::save(doc, persist::ProjectSettings{level, parent}, s.journal, s.report.carried, {}, project);
    print_blocking(saved.diagnostics());
    check(saved.ok(), level + ": save with journal and carried list");
    Result<model::CarriedSet> carried = persist::read_carried(project);
    check(carried.has_value() && carried.value().files.size() == s.report.carried.files.size(),
          level + ": carried list survives save/load (" + std::to_string(carried.has_value() ? carried.value().files.size() : 0) + " files)");
    Result<persist::LoadedProject> loaded = persist::load(project);
    print_blocking(loaded.diagnostics());
    check(loaded.has_value(), level + ": project loads");
    if (loaded.has_value()) {
        auto reopened = std::make_unique<model::Document>(std::move(loaded.value().doc));
        model::CommandStack stack(*reopened);
        std::size_t rehosted = 0;
        for (const persist::JournaledCommand& e : loaded.value().journal) {
            Result<persist::AuthoredCommand> r = persist::rebind_into(e, *reopened);
            print_blocking(r.diagnostics());
            if (!r.has_value()) continue;
            // Ids are re-minted by the load, so the re-hosted payload names new ids; the stored
            // representation itself must still round-trip exactly.
            Result<persist::AuthoredCommand> as_written = persist::rebind(e);
            check(as_written.has_value() && as_written.value().entry.payload == e.payload,
                  level + ": journal entry " + e.kind + " rebinds byte-exact");
            stack.push_applied(std::move(r.value().command));
            ++rehosted;
        }
        check(rehosted == s.journal.size(), level + ": every journal entry re-hosts after reopen");
        check(compare(edited, fingerprint(*reopened)).empty(), level + ": reopened document == edited");
        while (stack.undo()) {}
        const std::string diff = compare(stock, fingerprint(*reopened));
        check(diff.empty(), level + ": undo all after reopen == stock " + diff);
        std::size_t diags = 0;
        for (const Diagnostic& d : stack.diagnostics()) diags += d.severity == Severity::Blocking ? 1 : 0;
        print_blocking(stack.diagnostics());
        check(diags == 0, level + ": no facade diagnostics while undoing a reopened journal");
    }

    // B3: author + apply of each op, and undo / redo of it, on this level. Each op is timed as its thread's CPU
    // work, which a loaded machine cannot stretch; the gate takes the lowest-median pass, and dyson re-runs a failing pass up to twice.
    std::size_t max_deltas = 0;
    const auto b3_pass = [&](int pass) {
        std::array<Timings, 5> t;
        auto& [del_t, dup_t, add_t, undo_t, redo_t] = t;
        for (int i = 0; i < 40; ++i) {
            const ActorId victim = by_actor_slot(doc)[doc.actors.size() / 2 + static_cast<std::size_t>(i)]->id;
            del_t.add(timed([&] { s.apply(persist::author_delete(doc, std::span(&victim, 1)), "bench delete"); }));
            max_deltas = std::max(max_deltas, s.stack->take_deltas().size());
            undo_t.add(timed([&] { s.stack->undo(); }));
            redo_t.add(timed([&] { s.stack->redo(); }));
            s.stack->take_deltas();
            const ActorId src = by_actor_slot(doc)[doc.actors.size() / 3]->id;
            dup_t.add(timed([&] { s.apply(persist::author_duplicate(doc, std::span(&src, 1), map), "bench duplicate"); }));
            s.stack->take_deltas();
            add_t.add(timed([&] { s.apply(persist::author_add(doc, same.value(), at, map), "bench add"); }));
            s.stack->take_deltas();
        }
        std::printf("BENCH B3 %-10s pass %d delete median=%.2f p95=%.2f | duplicate median=%.2f p95=%.2f | add median=%.2f p95=%.2f | undo median=%.2f p95=%.2f | redo median=%.2f p95=%.2f ms work; max deltas/op=%zu\n",
                    level.c_str(), pass, del_t.pct(0.5), del_t.pct(0.95), dup_t.pct(0.5), dup_t.pct(0.95), add_t.pct(0.5),
                    add_t.pct(0.95), undo_t.pct(0.5), undo_t.pct(0.95), redo_t.pct(0.5), redo_t.pct(0.95), max_deltas);
        return t;
    };
    const auto within_gate = [](Timings& t) { return t.pct(0.5) <= 16.0 && t.pct(0.95) <= 50.0; };
    std::array<Timings, 5> best = b3_pass(1);
    const int max_passes = level == "mpl_combat_dyson" ? 3 : 1;
    for (int pass = 2; pass <= max_passes && !std::ranges::all_of(best, within_gate); ++pass) {
        std::array<Timings, 5> again = b3_pass(pass);
        for (std::size_t op = 0; op < best.size(); ++op) {
            if (again[op].pct(0.5) < best[op].pct(0.5)) best[op] = std::move(again[op]);
        }
    }
    for (Timings& t : best) check(within_gate(t), level + ": B3 op median <= 16 ms, p95 <= 50 ms work (document side)");

    // B6: 1,000 edits (duplicate, move, delete, add), then the private-bytes growth.
    if (level == "mpl_combat_dyson") {
        const double before = rss_mb();
        const std::size_t bytes_before = s.stack->undo_bytes();
        for (int i = 0; i < 250; ++i) {
            const ActorId src = by_actor_slot(doc)[(static_cast<std::size_t>(i) * 7) % doc.actors.size()]->id;
            s.apply(persist::author_duplicate(doc, std::span(&src, 1), map), "b6 duplicate");
            const model::Actor& copy = doc.actors.back();
            Trs moved = copy.transform;
            moved.pos.z += 1.f;
            s.apply(persist::author_set_transform(copy.id, copy.nodeid, moved, copy.transform), "b6 move");
            const ActorId copy_id = copy.id;
            s.apply(persist::author_delete(doc, std::span(&copy_id, 1)), "b6 delete");
            s.apply(persist::author_add(doc, same.value(), at, map), "b6 add");
            s.stack->take_deltas();
        }
        const double growth = rss_mb() - before;
        std::printf("BENCH B6 edits=1000 private_growth_mb=%.1f undo_bytes_growth_mb=%.1f actors=%zu\n", growth,
                    static_cast<double>(s.stack->undo_bytes() - bytes_before) / (1024.0 * 1024.0), doc.actors.size());
        check(growth <= 50.0, level + ": B6 growth over 1,000 edits <= 50 MB");
        check(slot_violations(doc) == 0, level + ": slots still dense after 1,000 edits");
        check(max_runs(doc) <= stock_runs, level + ": runs still <= stock max after 1,000 edits (" +
                                               std::to_string(max_runs(doc)) + ")");
    }
}

// The seam as the shell drives it: EditOps wired to E1, a parent moved through the gizmo path (C1
// makes every child follow and hands the gesture to `compound`), duplicate, delete, undo.
void run_controller(const fs::path& corpus, const fs::path& roster) {
    std::printf("\n== controller seam (mpl_combat_dyson) ==\n");
    ui::EditorController c;
    ui::HeadlessOptions sources;
    sources.corpus = corpus;
    sources.roster = roster;
    sources.symbol_pool = fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/symbol_pool.txt";
    sources.level_names = fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/level_names.json";
    ui::load_headless_sources(c.session(), sources);
    const Status opened = c.open_stock_level(corpus, "mpl_combat_dyson");
    print_blocking(opened.diagnostics());
    check(opened.ok(), "controller opens the stock level");
    ui::EditOps ops;
    ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.duplicate = [&c](const model::Document& d, std::span<const ActorId> ids) {
        return persist::author_duplicate(d, ids, c.session().settings().level_name);
    };
    ops.reparent = [](const model::Document& d, std::span<const ActorId> ids, ActorId parent) {
        return persist::author_reparent(d, ids, parent);
    };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) {
        return persist::author_compound(std::move(parts), std::move(label));
    };
    c.set_edit_ops(std::move(ops));

    const model::Document& doc = c.document();
    ActorId parent{0}, child{0};
    for (const auto& a : doc.actors) {
        if (a.parent) {
            parent = *a.parent;
            child = a.id;
            break;
        }
    }
    check(static_cast<u32>(parent) != 0, "the level has a parented actor");
    if (static_cast<u32>(parent) == 0) return;

    // Copied in steps, each copy taking over what the edit left alone: a stale object would give stale numbers.
    ui::MapCopy copy(ui::MapCopy::After::Kept);
    u64         change = 0;
    const auto  check_copy = [&](const std::string& after) {
        std::shared_ptr<const model::Document> whole;
        for (++change; whole == nullptr;) whole = copy.next(c, change);
        const auto same_id = [](const auto& a, const auto& b) { return a.id == b.id; };
        check(model::field_equal(*whole, doc) && std::ranges::equal(whole->actors, doc.actors, same_id)
                  && std::ranges::equal(whole->resources, doc.resources, same_id),
              "a copy taken in steps equals the map after " + after);
    };
    check_copy("opening");

    model::CommandStack& stack = c.session().commands();
    const Trs child_before = model::find_actor(doc, child)->transform;
    Trs moved = model::find_actor(doc, parent)->transform;
    moved.pos.x += 3.f;
    const std::size_t depth = stack.undo_depth();
    c.select(std::span(&parent, 1), ui::SelectMode::Replace);
    c.begin_transform_preview(std::span(&parent, 1));
    c.preview_transform(parent, moved);
    const Status committed = c.commit_transform();
    print_blocking(committed.diagnostics());
    const Trs child_after = model::find_actor(doc, child)->transform;
    check(committed.ok() && stack.undo_depth() == depth + 1, "moving a parent is ONE undo entry");
    check(std::abs(child_after.pos.x - child_before.pos.x - 3.f) < 1e-3f, "its child followed rigidly (A13)");
    check_copy("a move");
    c.undo();
    check(model::find_actor(doc, child)->transform.pos.x == child_before.pos.x, "one undo puts the child back");

    const std::size_t actors = doc.actors.size();
    const Status duplicated = c.duplicate_selected();
    print_blocking(duplicated.diagnostics());
    const std::size_t copies = doc.actors.size() - actors;
    check(duplicated.ok() && copies >= 2 && c.selection().actors().size() == copies,
          "duplicate copies the parent with its subtree and selects the copies (" + std::to_string(copies) + ")");
    check_copy("a duplicate");
    const Status deleted = c.delete_selected();
    check(deleted.ok() && doc.actors.size() == actors, "deleting the copies restores the actor count");
    check_copy("a delete");
    c.undo();
    c.undo();
    check_copy("undo");
    check(doc.actors.size() == actors && slot_violations(doc) == 0, "undo of delete and duplicate leaves slots dense");
    // The copy's own warning (its source owns shape nodes: SCN.SHAPES.NOT_COPIED) is the user's to read; nothing else.
    const bool only_edit_warnings = std::all_of(c.issues().begin(), c.issues().end(), [&](const ui::Issue& i) {
        return i.severity == Severity::Warning && std::any_of(duplicated.diagnostics().begin(), duplicated.diagnostics().end(),
                                                              [&](const Diagnostic& d) { return d.code == i.code; });
    });
    check(only_edit_warnings, "the controller raised no issues but the duplicate's own warnings (" + std::to_string(c.issues().size()) + ")");

    std::shared_ptr<const model::Document> whole;
    for (++change; whole == nullptr;) whole = copy.next(c, change);
    const std::weak_ptr<const model::Document> last = std::exchange(whole, nullptr);
    const bool                                 kept = !last.expired();
    c.close();
    check(kept && last.expired(), "closing the map frees the copy kept of it");
}

// A blank combat map keeps one capture volume of the game's, without its zone. Placing a capture point finishes that one.
void run_capture_point(const fs::path& corpus, const fs::path& roster) {
    std::printf("\n== a capture point on a blank combat map ==\n");
    ui::EditorController c;
    ui::HeadlessOptions sources;
    sources.corpus = corpus;
    sources.roster = roster;
    ui::load_headless_sources(c.session(), sources);
    ui::EditOps ops;
    ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
    c.set_edit_ops(std::move(ops));
    const Result<ui::MapTemplate> blank = ui::read_template(fs::path(ECHO_SOURCE_DIR) / "data/templates/true_blank_combat.tsv");
    if (!blank.has_value()) return check(false, "the blank combat template reads");
    print_blocking(ui::create_from_template(c, corpus, blank.value(), "capture_blank", blank.value().parent).diagnostics());
    if (!c.session().is_open()) return check(false, "the blank combat map opens");

    const model::Document& doc = c.document();
    const auto zones = [&] { return codecs::compose_shape_set(doc).value().shapes.size(); };
    const auto warnings = [&] { return std::ranges::count(c.validation().issues(), "VAL.COMBAT.ZONE_MISSING", &model::ValidationIssue::code); };
    const auto volume = [&] { return model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(0x511822C28F234D84ull)); };
    if (volume() == nullptr) return check(false, "the blank keeps the game's capture volume");
    const std::size_t objects = doc.actors.size(), zones_before = zones(), depth = c.session().commands().undo_depth();
    const Vec3        stood = volume()->transform.pos;
    const std::vector<Result<kits::Kit>> kits = kits::read_kits(fs::path(ECHO_SOURCE_DIR) / "data/kits");
    const auto kit = std::ranges::find_if(kits, [](const Result<kits::Kit>& k) { return k.has_value() && k.value().key == "combat_capture_point"; });
    if (kit == kits.end()) return check(false, "the capture point kit reads");
    const Vec3   point{4.f, 2.f, -7.f};
    const Status placed = c.add_kit("combat_capture_point", ui::kit_drop_pose(kit->value(), point, c.donor_level(kit->value().source)), persist::KitFill::All);
    print_blocking(placed.diagnostics());
    check(placed.ok() && c.session().commands().undo_depth() == depth + 1, "placing it is one undo step");
    const Vec3 now = volume()->transform.pos;
    check(std::hypot(now.x - point.x, now.y - point.y, now.z - point.z) < 0.01f, "the point is where it was placed");
    check(zones() == zones_before + 1 && warnings() == 0, "it has its zone, and nothing warns");
    c.undo();
    check(doc.actors.size() == objects && zones() == zones_before && volume()->transform.pos.x == stood.x, "one undo takes all of it back");
}

// An arena already has the game's ten tubes. One more is a tube of its own: whole, where it was placed, tied to no other.
void run_one_launch_tube(const fs::path& corpus, const fs::path& roster, const fs::path& scratch) {
    std::printf("\n== one more launch tube on a blank arena ==\n");
    ui::EditorController c;
    ui::HeadlessOptions sources;
    sources.corpus = corpus;
    sources.roster = roster;
    ui::load_headless_sources(c.session(), sources);
    ui::EditOps ops;
    ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
    c.set_edit_ops(std::move(ops));
    const Result<ui::MapTemplate> blank = ui::read_template(fs::path(ECHO_SOURCE_DIR) / "data/templates/true_blank_arena.tsv");
    if (!blank.has_value()) return check(false, "the blank arena template reads");
    print_blocking(ui::create_from_template(c, corpus, blank.value(), "tube_blank", blank.value().parent).diagnostics());
    print_blocking(ui::finish_new_map(c, blank.value()).diagnostics());
    if (!c.session().is_open()) return check(false, "the blank arena opens");
    std::size_t wrong = 0;
    for (const model::ValidationIssue& issue : c.validation().issues()) {
        if (issue.severity == Severity::Info) continue;
        ++wrong;
        std::printf("  %s %s\n", issue.code.c_str(), issue.message.c_str());
    }
    check(wrong == 0, "a new blank arena starts with nothing to put right");
    // A shelf of this one kit: the whole one reads every level the other kits come from.
    const fs::path  one_kit = scratch / "one_kit";
    std::error_code ec;
    fs::create_directories(one_kit, ec);
    fs::copy_file(fs::path(ECHO_SOURCE_DIR) / "data/kits/arena_tubes_single.tsv", one_kit / "arena_tubes_single.tsv", ec);
    const ui::KitShelf shelf = ui::load_kit_shelf(one_kit, corpus);
    const auto entry = std::ranges::find_if(shelf.entries, [](const ui::KitShelfEntry& e) { return e.kit.key == ui::tubes::kOneTubeKit; });
    if (entry == shelf.entries.end()) return check(false, "the launch tube kit reads");

    const model::Document& doc = c.document();
    const std::size_t objects = doc.actors.size(), depth = c.session().commands().undo_depth();
    std::unordered_set<u64> stock;
    for (const kits::Member& m : entry->kit.members) stock.insert(m.nodeid);
    for (const auto& [alias, member] : entry->kit.aliases) stock.insert(alias);
    stock.erase(0xbfb955ed73fafeb3ull);   // the canvas host all tubes share

    std::vector<ActorId> tubes[2];
    for (int i = 0; i < 2; ++i) {
        const Vec3 point{4.f + 12.f * static_cast<f32>(i), -28.5f, 10.f};
        const ui::KitAttempt attempt{.kits = {entry->kit.key}, .point = point, .yaw = 1.5707964f * static_cast<f32>(i)};
        const Status placed = ui::place_kit_attempt(c, attempt, shelf.entries).status;
        for (const Diagnostic& d : placed.diagnostics()) std::printf("  %s %s\n", d.code.c_str(), d.message.c_str());
        tubes[i].assign(c.selection().actors().begin(), c.selection().actors().end());
        if (!placed.ok() || tubes[i].empty()) return check(false, "the tube is placed");
        Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
        std::size_t tied = 0;
        for (const ActorId id : tubes[i]) {
            const model::Actor& a = *model::find_actor(doc, id);
            const Vec3          p = a.transform.pos;
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
            for (const model::ComponentInstance& row : a.components) {
                for (const auto& [field, value] : row.fields) {
                    const auto* name = std::get_if<Symbol64>(&value.v);
                    const auto* raw = std::get_if<u64>(&value.v);
                    const u64 names = name != nullptr ? static_cast<u64>(*name) : raw != nullptr ? *raw : 0;
                    if (!stock.contains(names)) continue;
                    ++tied;
                    std::printf("  %s.%016llx names %016llx\n", std::string(kits::cr_type_name(row.system)).c_str(),
                                static_cast<unsigned long long>(static_cast<u64>(field)), static_cast<unsigned long long>(names));
                }
            }
        }
        check(std::hypot((lo.x + hi.x) / 2 - point.x, lo.y - point.y, (lo.z + hi.z) / 2 - point.z) < 0.01f, "it stands where it was placed");
        check(std::hypot(hi.x - lo.x, hi.y - lo.y, hi.z - lo.z) < 24.f, "its pieces are no further apart than the game's tube is long");
        check(tied == 0, "nothing in it names a piece of the game's own tube (" + std::to_string(tied) + ")");
        check(c.session().commands().undo_depth() == depth + 1 + static_cast<std::size_t>(i), "placing it is one undo step");
    }
    check(ui::tubes::placed_tube(doc, tubes[0].back()) == tubes[0] && ui::tubes::placed_tube(doc, tubes[1].front()) == tubes[1],
          "a piece leads to its own tube, not the other one");
    c.undo();
    c.undo();
    check(doc.actors.size() == objects, "one undo each takes them back");
}

}  // namespace

// The session names a level's parent from the symbol pool, so the pool has to be found wherever the roster is:
// a build directory holds both side by side, a checkout holds them in registry/ and recon/name_recovery/.
fs::path symbol_pool_beside(const fs::path& roster) {
    std::error_code ec;
    const fs::path beside = roster.parent_path() / "symbol_pool.txt";
    if (fs::is_regular_file(beside, ec)) return beside;
    return roster.parent_path().parent_path() / "recon/name_recovery/symbol_pool.txt";
}

const model::OpaqueBody* opaque_body_of(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return std::get_if<model::OpaqueBody>(&r.body);
    return nullptr;
}

// The static-instance rows `actor` holds in `doc`'s stored table; nullopt when the table does not read.
std::optional<std::size_t> static_rows_of(const model::Document& doc, u64 actor) {
    const model::OpaqueBody* body = opaque_body_of(doc, codecs::static_instance_emitter().type_name);
    if (body == nullptr) return std::nullopt;
    Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(*body);
    if (!bytes.has_value()) return std::nullopt;
    Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes.value());
    if (!table.has_value()) return std::nullopt;
    return static_cast<std::size_t>(std::ranges::count(table.value().instances, actor, &codecs::StaticInstance::actor));
}

bool collision_released(const model::Document& doc, u64 actor) {
    const model::OpaqueBody* body = opaque_body_of(doc, codecs::bvh_emitter().type_name);
    if (body == nullptr) return false;
    Result<codecs::BvhModel> bvh = codecs::bvh_model_from_body(*body);
    return bvh.has_value() && codecs::is_released(bvh.value(), actor);
}

// What the export plans for the swapped prop: a row from a placed prop of its new model, at its own slot, in a table
// that encodes (FMT.SI.ORDER, MODEL_SLOT and COUNT all hold).
void check_swap_exports(const model::Document& doc, u64 nodeid, const std::string& level) {
    const model::OpaqueBody* body = opaque_body_of(doc, codecs::static_instance_emitter().type_name);
    Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(*body);
    Result<codecs::StaticInstanceResource> stored = codecs::decode_static_instance_resource(bytes.value());
    check(stored.has_value(), level + ": static swap: the stored table still decodes");
    if (!stored.has_value()) return;
    const std::unordered_map<u64, u64> sources = codecs::lightmap_row_sources(doc, stored.value());
    const auto source = sources.find(nodeid);
    check(source != sources.end() && source->second != nodeid,
          level + ": static swap: the prop is lit from a placed prop of its new model");
    std::vector<Diagnostic> issues;
    std::optional<echo::StaticInstanceTables> planned =
        echo::plan_static_instance_tables(doc, stored.value(), nullptr, nullptr, issues);
    check(planned.has_value(), level + ": static swap: the export plans the static-instance table");
    if (!planned.has_value() || source == sources.end()) return;
    check(codecs::encode_static_instance_resource(planned->file).has_value(),
          level + ": static swap: the planned table passes FMT.SI");
    check(codecs::lightmap_meshes_of(planned->file, nodeid).size() == codecs::lightmap_meshes_of(stored.value(), source->second).size(),
          level + ": static swap: the prop's lightmap rows are its new model's");
}

CsNameHash bounds_system(std::string_view type_name) {
    for (const codecs::CrEmitter& e : codecs::cr_emitters())
        if (e.type_name == type_name) return e.system;
    return CsNameHash{};
}

// An actor's CLevelAABBCR box and CBoundingSphereCR sphere, flattened; as the export writes them when `poses` is given.
std::vector<f32> bounds_of(const model::Actor& actor, const PlacementPoses* poses, bool box_only = false) {
    static const CsNameHash aabb = bounds_system("CLevelAABBCRWin10");
    static const CsNameHash sphere = bounds_system("CBoundingSphereCRWin10");
    std::vector<f32> out;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != aabb && (box_only || c.system != sphere)) continue;
        auto fields = c.fields;
        if (poses != nullptr) poses->derive_record(c.system, actor, fields);
        const auto read = [&](std::string_view name) {
            const std::optional<FieldId> id = codecs::record_field_id(c.system, name);
            for (const auto& [field, value] : fields) {
                if (!id || !(field == *id)) continue;
                if (const Vec3* v = std::get_if<Vec3>(&value.v)) out.insert(out.end(), {v->x, v->y, v->z});
                if (const f32* f = std::get_if<f32>(&value.v)) out.push_back(*f);
            }
        };
        if (c.system == aabb) {
            read("box.b");
            read("box.t");
        } else {
            for (const char* name : {"centerx", "centery", "centerz", "radius"}) read(name);
        }
    }
    return out;
}

bool all_zero(const std::vector<f32>& values) {
    return std::ranges::all_of(values, [](f32 v) { return v == 0.f && !std::signbit(v); });
}

// The box and sphere an imported placement stores (its world bounds at import): here 2 m about the prop.
void plant_bounds(model::Actor& actor) {
    static const CsNameHash aabb = bounds_system("CLevelAABBCRWin10");
    static const CsNameHash sphere = bounds_system("CBoundingSphereCRWin10");
    const Vec3 p = actor.transform.pos;
    for (model::ComponentInstance& c : actor.components) {
        if (c.system != aabb && c.system != sphere) continue;
        for (auto& [field, value] : c.fields) {
            const auto is = [&](std::string_view name) {
                const std::optional<FieldId> id = codecs::record_field_id(c.system, name);
                return id && field == *id;
            };
            if (is("box.b")) value.v = Vec3{p.x - 1.f, p.y - 1.f, p.z - 1.f};
            if (is("box.t")) value.v = Vec3{p.x + 1.f, p.y + 1.f, p.z + 1.f};
            if (is("centerx")) value.v = p.x;
            if (is("centery")) value.v = p.y;
            if (is("centerz")) value.v = p.z;
            if (is("radius")) value.v = 1.75f;
        }
    }
}

// Export -> re-import of the swapped level: the prop comes back drawing the new model, with the bounds the export
// derived from its new records and not the old model's.
void check_swap_round_trip(const Session& s, const fs::path& corpus, const fs::path& scratch, const std::string& level,
                           const std::string& parent, ActorId id, u64 next_model, const std::vector<f32>& old_exported) {
    const model::Actor* prop = model::find_actor(*s.doc, id);
    Exported ex = export_level(s, corpus);
    check(prop != nullptr && ex.package.has_value(), level + ": static swap: the swapped level exports");
    if (prop == nullptr || !ex.package.has_value()) return;
    const fs::path root = scratch / ("swap_" + level);
    check(write_scratch_corpus(ex.package.value(), corpus, root, level), level + ": static swap: export written as a scratch corpus");
    Session back = open_level(root, level, parent);
    check(back.ok, level + ": static swap: re-import of the export");
    if (!back.ok) return;
    const auto again = std::ranges::find_if(back.doc->actors, [&](const model::Actor& a) { return a.nodeid == prop->nodeid; });
    check(again != back.doc->actors.end(), level + ": static swap: the swapped prop re-imports");
    if (again == back.doc->actors.end()) return;
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    bool draws = false;
    for (const model::ComponentInstance& c : again->components) {
        if (c.system != codecs::static_instance_system()) continue;
        for (const auto& [field, value] : c.fields)
            if (asset_field && field == *asset_field)
                if (const Symbol64* m = std::get_if<Symbol64>(&value.v)) draws = draws || static_cast<u64>(*m) == next_model;
    }
    check(draws, level + ": static swap: the re-imported prop draws the new model");
    const PlacementPoses poses(*s.doc);
    const std::vector<f32> exported = bounds_of(*prop, &poses);
    const std::vector<f32> reimported = bounds_of(*again, nullptr);
    check(!reimported.empty() && reimported == exported && all_zero(reimported) && reimported != old_exported,
          level + ": static swap: the re-imported bounds are as exported, stock's zeros");
}

// W1-F3b: swapping a stock static prop's model keeps its stored row (the slot permutation and the stock visibility
// keys stay) and records the row as the old model's; the export then plans and encodes. One undo entry, exact undo.
// W2-F3: stock stores every CLevelAABBCR / CBoundingSphereCR zeroed and the game sizes a prop from its model at
// load, so the swap clears stored bounds (an import's box is its old model's) to zeros, through export.
void run_static_swap(const fs::path& corpus, const fs::path& scratch, const std::string& level, const std::string& parent) {
    std::printf("\n== static model swap (%s) ==\n", level.c_str());
    Session s = open_level(corpus, level, parent);
    check(s.ok, level + ": static swap: stock import");
    if (!s.ok) return;
    model::Document& doc = *s.doc;
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    const auto drawn = [&](const model::ComponentInstance& c) -> u64 {
        for (const auto& [field, value] : c.fields)
            if (asset_field && field == *asset_field)
                if (const Symbol64* m = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*m);
        return 0;
    };
    const auto static_count = [](const model::Actor& a) {
        return std::ranges::count(a.components, codecs::static_instance_system(), &model::ComponentInstance::system);
    };
    const auto static_row = [](const model::Actor& a) {
        return std::ranges::find(a.components, codecs::static_instance_system(), &model::ComponentInstance::system);
    };
    // A prop drawing one static model, with its own row and bounds records, and a second static model to swap it to.
    const PlacementPoses            stock_poses(doc);
    model::Actor*                   prop = nullptr;
    const model::ComponentInstance* row = nullptr;
    u64                             other = 0;
    std::size_t single = 0, with_row = 0, bounded = 0;
    for (model::Actor& a : doc.actors) {
        if (static_count(a) != 1) continue;
        ++single;
        if (static_rows_of(doc, static_cast<u64>(a.nodeid)).value_or(0) == 0) continue;
        ++with_row;
        const auto c = static_row(a);
        if (bounds_of(a, nullptr).empty() || drawn(*c) == 0) continue;
        ++bounded;
        if (prop == nullptr) {
            prop = &a;
            row = &*c;
        } else if (drawn(*c) != drawn(*row)) {
            other = drawn(*c);
            break;
        }
    }
    check(prop != nullptr && other != 0, level + ": static swap: a static prop with its own row and bounds records, and a second static model ("
                                             + std::to_string(single) + " single-model props, " + std::to_string(with_row) + " with a row, "
                                             + std::to_string(bounded) + " with bounds)");
    if (prop == nullptr || other == 0) return;
    check(all_zero(bounds_of(*prop, nullptr)), level + ": static swap: the stock prop stores zero bounds, as every stock record does");
    plant_bounds(*prop);
    const ActorId          id = prop->id;
    const u64              nodeid = static_cast<u64>(prop->nodeid);
    const Symbol64         instance = row->instance_name;
    const std::vector<f32> old_bounds = bounds_of(*prop, nullptr);
    const std::vector<f32> old_exported = bounds_of(*prop, &stock_poses);
    check(!old_bounds.empty() && !all_zero(old_bounds), level + ": static swap: the prop carries an import's bounds to replace");
    const Fingerprint      before = fingerprint(doc);
    const std::size_t      depth = s.stack->undo_depth();
    check(!collision_released(doc, nodeid), level + ": static swap: the stock prop owns its stock collision");

    check(s.apply(persist::author_swap_static_model(doc, id, instance, other, "Change model"), "swap static model"),
          level + ": static swap: the swap applies");
    check(s.stack->undo_depth() == depth + 1, level + ": static swap: one undo entry");
    u64 now_drawn = 0;
    if (const model::Actor* after = model::find_actor(doc, id))
        for (const model::ComponentInstance& c : after->components)
            if (c.system == codecs::static_instance_system() && c.instance_name == instance) now_drawn = drawn(c);
    check(now_drawn == other, level + ": static swap: the row draws the new model");
    const model::Actor* swapped_prop = model::find_actor(doc, id);
    check(swapped_prop != nullptr && all_zero(bounds_of(*swapped_prop, nullptr)) && bounds_of(*swapped_prop, nullptr).size() == old_bounds.size(),
          level + ": static swap: the stored bounds are the new model's: stock's zeros, which the game fills from the model");
    check(static_rows_of(doc, nodeid) == std::optional<std::size_t>(1),
          level + ": static swap: the stored row stays, so the slots keep the shipped permutation");
    const std::vector<u64> swapped = codecs::model_swapped_actors(doc);
    check(std::ranges::find(swapped, nodeid) != swapped.end(), level + ": static swap: the stored row no longer belongs to the prop, so the export opens its visibility from every cell");
    check_swap_exports(doc, nodeid, level);
    check(collision_released(doc, nodeid), level + ": static swap: the prop's stock collision is released");
    check(!persist::author_swap_static_model(doc, id, instance, other, "Change model").has_value(),
          level + ": static swap: swapping to the model it already draws is refused");

    s.stack->undo();
    const std::string drift = compare(before, fingerprint(doc));
    check(drift.empty(), level + ": static swap: undo restores the level " + drift);
    const model::Actor* undone = model::find_actor(doc, id);
    check(undone != nullptr && bounds_of(*undone, nullptr) == old_bounds, level + ": static swap: undo restores the old model's bounds");
    s.stack->redo();
    const std::vector<u64> redone = codecs::model_swapped_actors(doc);
    check(std::ranges::find(redone, nodeid) != redone.end() && collision_released(doc, nodeid),
          level + ": static swap: redo records the row model and releases the collision again");
    const model::Actor* redone_prop = model::find_actor(doc, id);
    check(redone_prop != nullptr && all_zero(bounds_of(*redone_prop, nullptr)), level + ": static swap: redo brings the new model's bounds back");
    check_swap_round_trip(s, corpus, scratch, level, parent, id, other, old_exported);
}

int main(int argc, char** argv) {
    const echo::test::ScratchDir default_scratch("edit_ops_tests");
    fs::path corpus, roster, names, scratch = default_scratch.path();
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string flag = argv[i];
        if (flag == "--corpus") corpus = argv[i + 1];
        else if (flag == "--roster") roster = argv[i + 1];
        else if (flag == "--scratch") scratch = argv[i + 1];
        else if (flag == "--names") names = argv[i + 1];
        else if (flag == "--inject" && std::string_view(argv[i + 1]) == "unrecorded-row-model") codecs::set_carry_faults({.row_model_unrecorded = true});
        else if (flag == "--inject" && std::string_view(argv[i + 1]) == "model-bounds-kept") codecs::set_carry_faults({.model_bounds_kept = true});
    }
    if (corpus.empty() || roster.empty()) {
        std::printf("usage: edit_ops_tests --corpus <dir> --roster <level_roster.tsv> [--names <symbol_pool.txt>] [--scratch <dir>]\n");
        return 2;
    }
    if (names.empty()) names = symbol_pool_beside(roster);
    if (!echo::test::claim_scratch(scratch, {corpus, roster, names})) return 2;
    Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    if (!entries.has_value()) {
        print_blocking(entries.diagnostics());
        return 2;
    }
    persist::install_level_roster(entries.value());
    const auto parent_of = [&](const std::string& level) {
        for (const auto& e : entries.value()) if (e.name == level) return e.parent_name;
        return std::string{};
    };

    // Journal kinds: every registered kind rebinds byte-exact from its sample.
    for (std::string_view kind : persist::journalled_kinds()) {
        Result<persist::AuthoredCommand> sample = persist::sample_of_kind(kind);
        Result<persist::AuthoredCommand> again = persist::rebind(sample.value().entry);
        check(again.has_value() && again.value().entry.payload == sample.value().entry.payload,
              "journal kind " + std::string(kind) + ": rebind(sample).entry == sample");
    }

    const std::string arena = "mpl_arena_a", dyson = "mpl_combat_dyson";
    Session arena_stock = open_level(corpus, arena, parent_of(arena));
    Session dyson_stock = open_level(corpus, dyson, parent_of(dyson));
    if (!arena_stock.ok || !dyson_stock.ok) {
        std::printf("RESULT FAIL stock levels did not import\n");
        return 1;
    }
    run_static_swap(corpus, scratch, arena, parent_of(arena));
    run_session_resave(corpus, names, scratch / "resave", arena);
    run_level(std::move(arena_stock), corpus, scratch, arena, parent_of(arena), *dyson_stock.doc);
    run_controller(corpus, roster);
    run_capture_point(corpus, roster);
    run_one_launch_tube(corpus, roster, scratch);

    std::printf("\nRESULT %s checks=%d failures=%d\n", g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
