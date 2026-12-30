// File > "Save a copy for EchoConstruct 0.2..." and version.save_copy (FW 2.7 J2; rev 6 K1-K3, K5; rev 7 L1-L3; 7.1 M1).
// Steps 1-4 write nothing, so every refusal leaves the folder exactly as it was.
#include <ui/v02_copy.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_map>

#include <echo/persistence/minted_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/kept_bakes.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/names.hpp>
#include <ui/project_sidecars.hpp>
#include <ui/publish_info.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>
#include <ui/object_names.hpp>
#include <ui/project_assets.hpp>

namespace echo::ui {
namespace {

std::filesystem::path beside(const std::filesystem::path& map, std::string_view name) { return std::filesystem::path(map) += "." + std::string(name); }

// 0.2 has one map info per folder. True: the one in the copy's folder isn't from an earlier copy of this map.
bool folder_info_is_anothers(const std::filesystem::path& copy) {
    for (const std::string_view name : {kPublishInfoFile, kThumbnailFile}) {
        std::error_code ec;
        if (!std::filesystem::exists(copy.parent_path() / name, ec)) continue;
        const auto there = fs_bytes::read_all_bytes(copy.parent_path() / name);
        const auto earlier = fs_bytes::read_all_bytes(beside(copy, name));
        if (!there.has_value() || !earlier.has_value() || there.value() != earlier.value()) return true;
    }
    return false;
}

// The map info and the list of own materials, under the names 0.2 reads.
std::error_code write_parts_for_02(const std::filesystem::path& copy, bool with_info) {
    std::error_code ec;
    const auto put = [&ec](const std::filesystem::path& from, const std::filesystem::path& to) {
        std::error_code missing;
        if (!ec && std::filesystem::exists(from, missing)) std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, ec);
    };
    const std::filesystem::path materials = std::filesystem::path(copy) += ".materials";
    std::error_code missing;
    if (!std::filesystem::exists(materials, missing)) put(material_ledger_path(copy), materials);
    if (with_info) {
        std::filesystem::remove(copy.parent_path() / kThumbnailFile, missing);
        for (const std::string_view name : {kPublishInfoFile, kThumbnailFile}) put(beside(copy, name), copy.parent_path() / name);
    }
    return ec;
}

namespace md = model::mode;
using Subject = model::FeatureOrigin::Subject;
using gamemode::BuildPlan;
using gamemode::graph_body_hash;
using gamemode::mode_graph_name;
using gamemode::mode_starter_library;
using gamemode::plan_mode_graph;

bool same_schema(SchemaVersion a, SchemaVersion b) noexcept { return a.major == b.major && a.minor == b.minor; }

ModeCopyRebuilder        g_registered_rebuilder = nullptr;
ModeCopyRebuilder        g_test_rebuilder = nullptr;
detail::V02CopyUiMutant  g_mutant = detail::V02CopyUiMutant::None;

Status refusal(const char* code, std::string text) {
    Status s;
    s.add({Severity::Blocking, code, std::move(text), {}, {}});
    return s;
}

std::string actor_name(const model::Document& doc, u64 nodeid) {
    for (const model::Actor& a : doc.actors)
        if (static_cast<u64>(a.nodeid) == nodeid) return shown_object_name(a);
    return {};
}

// The use naming a record's subject, from the open map's own scan: its `what` is the real name and feature title.
const evidence::GateUse* use_for_gate(std::span<const evidence::GateUse> uses, std::string_view gate) {
    for (const evidence::GateUse& u : uses)
        if (u.gate == gate) return &u;
    return nullptr;
}

// persist names the feature by its gate key, the subject of its refusal; the user sees the real name instead.
Status reworded(std::span<const Diagnostic> refused, std::span<const evidence::GateUse> uses) {
    Status s;
    for (Diagnostic d : refused) {
        if (const evidence::GateUse* u = use_for_gate(uses, d.subject)) {
            const std::string key = "'" + persistence::shown_actor_name(d.subject) + "'";
            if (const std::size_t at = d.message.find(key); at != std::string::npos) d.message.replace(at, key.size(), u->what);
        }
        s.add(std::move(d));
    }
    return s;
}

bool has_resource(const model::Document& doc, u64 key) {
    return std::ranges::any_of(doc.resources, [&](const model::Resource& r) { return static_cast<u64>(r.name) == key; });
}

// The seam's GateUse does not say which record subject it came from. A use counts as an object or resource only when
// that is proven (it names actors, or the copy holds a live Resource record of its gate); every other use, a mode
// scanner's use with empty `parts` included, is a mode use (v02_copy.hpp). A mode part's use lists its parts, and a
// ModeGraph use is the one the seam names after its record's graph (evidence_gate.cpp).
bool is_object_use(const evidence::GateUse& u, const model::Document& doc) {
    if (!u.parts.empty()) return false;
    const auto names_mode_graph = [&](const model::FeatureOrigin& r) {
        return r.subject == Subject::ModeGraph && r.gate == u.gate && u.what == "graph '" + r.graph + "'";
    };
    if (std::ranges::any_of(doc.feature_origins, names_mode_graph)) return false;
    if (!u.actors.empty()) return true;
    return std::ranges::any_of(doc.feature_origins, [&](const model::FeatureOrigin& r) {
        return r.subject == Subject::Resource && r.gate == u.gate && has_resource(doc, r.key);
    });
}

// The feature title the seam shows ("volume:push" -> "push volume", "tubes.move_whole" -> "tubes: move whole"). A local
// copy of evidence_gate.cpp's gate_title until the seam exports it (FW-RULINGS-REQUESTS.md).
std::string feature_title(std::string_view gate) {
    constexpr std::string_view kVolume = "volume:";
    std::string out;
    if (gate.starts_with(kVolume)) {
        out = std::string(gate.substr(kVolume.size())) + " volume";
    } else if (const std::size_t dot = gate.find('.'); dot != std::string_view::npos) {
        out = std::string(gate.substr(0, dot)) + ": " + std::string(gate.substr(dot + 1));
    } else {
        out = std::string(gate);
    }
    std::ranges::replace(out, '_', ' ');
    return out;
}

std::string mode_left_in_text(std::string_view part_or_feature, std::string_view graph) {
    return std::format("The copy could not take '{}' out of the mode's logic '{}'. In Map settings > Game mode, remove the part "
                       "and press Build, then save the copy.",
                       part_or_feature, graph);
}

std::optional<u64> body_hash_of(std::span<const persist::ScriptGraphText> texts, std::string_view name) {
    for (const persist::ScriptGraphText& t : texts) {
        if (t.name != name) continue;
        Result<script::AuthoredGraph> graph = script::parse_graph(t.text);
        if (!graph.has_value()) return std::nullopt;
        return graph_body_hash(graph.value());
    }
    return std::nullopt;
}

}  // namespace

ModeCopyRebuilderRegistration::ModeCopyRebuilderRegistration(ModeCopyRebuilder rebuilder) {
    g_registered_rebuilder = rebuilder;
}

namespace detail {
void set_mode_copy_rebuilder_for_test(ModeCopyRebuilder rebuilder) { g_test_rebuilder = rebuilder; }
void set_v02_copy_ui_mutant(V02CopyUiMutant m) noexcept { g_mutant = m; }
}  // namespace detail

std::filesystem::path v02_copy_name(const EditorSession& session) {
    if (!session.project_path().empty()) return session.project_path().filename();
    return path_from_utf8((session.map_name().empty() ? session.settings().level_name : session.map_name()) + ".emk2");
}

Status save_v02_copy(EditorController& c, const std::filesystem::path& folder, bool dry_run, bool replace,
                     V02CopyReport* out) {
    const EditorSession&      session = c.session();
    const model::Document&    doc = session.document();
    const md::ModeSpec&       spec = session.mode_spec();
    const script::GraphStore* store = session.graphs().get();
    V02CopyReport             report;

    // Step 1: what is left out. FWR-4: the copy is an export, and without its damaged records it would ship the
    // gated content they named as plain.
    if (g_mutant != detail::V02CopyUiMutant::CopiesDamaged) {
        if (std::optional<Diagnostic> damaged = persist::damaged_origins_refusal(doc, "Save a copy for EchoConstruct 0.2")) {
            Status s;
            s.add(std::move(*damaged));
            return s;
        }
    }
    if (!session.mode_load_error().empty()) {
        return refusal("UI.V02COPY.MODE_UNREAD", "The game mode file did not load (" + session.mode_load_error()
                                                     + "), so the copy cannot tell which parts to leave out. Fix it and save first.");
    }
    const std::vector<evidence::GateUse> open_uses = evidence::unchecked_uses(doc, store, &spec);
    std::vector<u64> leave_out_actors, leave_out_resources;
    for (const model::FeatureOrigin& r : doc.feature_origins) {
        if (!evidence::record_is_use(r, doc, store)) continue;
        if (r.subject == Subject::Actor) leave_out_actors.push_back(r.key);
        if (r.subject == Subject::Resource) leave_out_resources.push_back(r.key);
    }
    md::ModeSpec                copy_spec = spec;
    std::set<u32, std::greater<>> left_parts;
    for (const evidence::GateUse& u : evidence::mode_uses(spec)) {
        left_parts.insert(u.parts.begin(), u.parts.end());
        if (!u.parts.empty()) report.parts.push_back(u.what);
    }
    for (const u32 index : left_parts)
        if (index < copy_spec.parts.size()) copy_spec.parts.erase(copy_spec.parts.begin() + index);

    if (g_mutant == detail::V02CopyUiMutant::KeepUsesUnscanned) leave_out_actors.clear();

    // Step 2: the document half.
    const std::vector<persist::JournaledCommand> journal = session.saved_journal();
    Result<persist::V02Copy> copied = persist::v02_copy(doc, journal, leave_out_actors, leave_out_resources);
    if (!copied.has_value()) return reworded(copied.diagnostics(), open_uses);
    persist::V02Copy& copy = copied.value();
    if (g_mutant == detail::V02CopyUiMutant::EditsOpenProject && !leave_out_actors.empty()) {
        std::vector<ActorId> ids;
        for (const model::Actor& a : doc.actors)
            if (std::ranges::find(leave_out_actors, static_cast<u64>(a.nodeid)) != leave_out_actors.end()) ids.push_back(a.id);
        (void)c.delete_actors(ids);
    }

    // Step 3: the mode half. Only the spec's own mode graph is ever rebuilt; any other recorded graph is user work.
    std::vector<persist::ScriptGraphText> texts = session.graph_texts();
    const std::optional<std::string> mode_graph =
        store ? mode_graph_name(spec, *store, session.export_map_name()) : std::nullopt;
    bool rebuild = false;
    for (const model::FeatureOrigin& r : copy.doc.feature_origins) {
        if (r.subject != Subject::ModeGraph || !evidence::record_is_use(r, copy.doc, store)) continue;
        if (!mode_graph || r.graph != *mode_graph) {
            const evidence::GateUse* u = use_for_gate(open_uses, r.gate);
            return refusal("UI.V02COPY.DETACHED",
                           std::format("The graph '{}' still holds logic built from '{}', which 0.2 does not have, and it "
                                       "no longer runs as the mode's logic. Delete the script '{}' in Library > Scripts, then "
                                       "save the copy.",
                                       r.graph, u ? u->what : r.gate, r.graph));
        }
        rebuild = true;
    }
    // Build planned from the live mode, whose family is the one the level plays as; the stored spec may still say social.
    md::ModeSpec planned = copy_spec;
    planned.family = c.mode().family;
    std::vector<u64> rebuilder_hashes;
    if (rebuild) {
        const ModeCopyRebuilder rebuilder = g_test_rebuilder ? g_test_rebuilder : g_registered_rebuilder;
        if (rebuilder == nullptr) {
            return refusal("UI.V02COPY.NO_REBUILDER", "The copy cannot take the unchecked parts out of the mode's logic '"
                                                          + *mode_graph + "': nothing can rebuild it in this build.");
        }
        const std::string        names[] = {*mode_graph};
        Result<ModeCopy> rebuilt = rebuilder(planned, copy.doc, *store, names);
        if (!rebuilt.has_value()) return Status(std::vector<Diagnostic>(rebuilt.diagnostics().begin(), rebuilt.diagnostics().end()));
        for (persist::ScriptGraphText& t : rebuilt.value().rebuilt) {
            if (t.name != *mode_graph) continue;
            for (persist::ScriptGraphText& mine : texts)
                if (mine.name == t.name) mine.text = std::move(t.text);
        }
        rebuilder_hashes = std::move(rebuilt.value().rebuilt_body_hashes);
    }
    // 2.7: no history once anything is left out. persist cut it for objects and resources; for mode parts and a
    // rewritten mode graph it is cut here, since an Undo replayed over the rebuilt graph would bring their logic back.
    if ((!left_parts.empty() || rebuild) && g_mutant != detail::V02CopyUiMutant::KeepsHistoryOnModeCut) {
        copy.keep_from   = journal.size();
        copy.history_cut = journal.empty() ? std::string() : persist::journal_entry_label(journal.back());
    }

    // Step 4: the final check, on exactly what step 5 writes, independent of the rebuilder.
    if (rebuild) {
        std::string why;
        const script::StarterLibrary* lib = mode_starter_library(&why);
        const script::NodeCatalog*    catalog = lib ? script_catalog(&why) : nullptr;
        if (catalog == nullptr) return refusal("GM.BUILD.CATALOG", why);
        Result<BuildPlan> plan = plan_mode_graph(planned, copy.doc, *lib, *catalog);
        if (!plan.has_value()) return Status(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
        const std::optional<u64> written = body_hash_of(texts, *mode_graph);
        const u64 compared = g_mutant == detail::V02CopyUiMutant::TrustRebuilderHash && !rebuilder_hashes.empty()
                                 ? rebuilder_hashes.front()
                                 : written.value_or(0);
        const bool is_plan = (written && compared == plan.value().body_hash)
                             || g_mutant == detail::V02CopyUiMutant::DischargeSkipsHash;
        if (is_plan && evidence::mode_uses(copy_spec).empty()) {
            std::erase_if(copy.doc.feature_origins, [&](const model::FeatureOrigin& r) {
                return r.subject == Subject::ModeGraph && r.graph == *mode_graph;
            });
        }
        copy_spec.built_body_hash = written.value_or(0);
    }
    if (store) {
        std::vector<std::string> text_names, store_names = store->names();
        for (const persist::ScriptGraphText& t : texts) text_names.push_back(t.name);
        std::ranges::sort(text_names);
        std::ranges::sort(store_names);
        if (text_names != store_names) {
            return refusal("UI.V02COPY.LEFT_IN", "The copy's graphs do not match the map's graphs, so the copy cannot "
                                                 "check them. Save the map, then save the copy.");
        }
    }
    if (g_mutant == detail::V02CopyUiMutant::EmptyRecordsBeforeScan) copy.doc.feature_origins.clear();
    const std::vector<evidence::GateUse> left_in = g_mutant == detail::V02CopyUiMutant::KeepUsesUnscanned
                                                       ? std::vector<evidence::GateUse>{}
                                                       : evidence::unchecked_uses(copy.doc, store, &copy_spec);
    if (!left_in.empty()) {
        Status s;
        for (const evidence::GateUse& u : left_in) {
            if (is_object_use(u, copy.doc)) {
                s.add({Severity::Blocking, "PRJ.V02COPY.LEFT_IN", "Delete " + u.what + ", then save the copy.", u.gate, {}});
            } else {
                s.add({Severity::Blocking, "UI.V02COPY.LEFT_IN", mode_left_in_text(u.what, mode_graph.value_or(u.gate)), u.gate, {}});
            }
        }
        return s;
    }
    // The scan returned no use, so no record is written (inert V records included).
    if (g_mutant != detail::V02CopyUiMutant::KeepRecordsUnstamped) copy.doc.feature_origins.clear();
    const std::span<const persist::JournaledCommand> kept = std::span(journal).subspan(copy.keep_from);
    const bool stamp_checked = g_mutant != detail::V02CopyUiMutant::KeepRecordsUnstamped
                               && g_mutant != detail::V02CopyUiMutant::SkipStampCheck;
    if (stamp_checked && !same_schema(persist::written_schema(copy.doc, kept), persist::kCurrentSchema)) {
        for (const model::Resource& r : copy.doc.resources) {
            const auto* edit = std::get_if<model::ModelEditBody>(&r.body);
            if (edit == nullptr || edit->lod_bands.empty()) continue;
            const std::string name = display_symbol(session.names(), &doc, static_cast<u64>(edit->base));
            return refusal("PRJ.V02COPY.STAMP", "EchoConstruct 0.2 has no detail levels, and this map changes those of the model '" + name
                                                    + "'. Undo that change, then save the copy. Nothing was written.");
        }
        return refusal("PRJ.V02COPY.STAMP", "The copy would still be stamped for this version of EchoConstruct, so 0.2 "
                                            "could not open it. Nothing was written.");
    }

    // Step 5: the warning, then the write.
    std::unordered_map<u64, const model::Actor*> kept_actors;
    for (const model::Actor& a : copy.doc.actors) kept_actors.emplace(static_cast<u64>(a.nodeid), &a);
    for (const evidence::GateUse& u : open_uses)
        if (u.parts.empty()) report.left_out.push_back(u.what);
    for (const model::Actor& a : doc.actors) {
        const u64 nodeid = static_cast<u64>(a.nodeid);
        if (kept_actors.contains(nodeid) || std::ranges::find(leave_out_actors, nodeid) != leave_out_actors.end()) continue;
        report.left_out.push_back("'" + shown_object_name(a) + "' (inside a left-out object)");
    }
    for (const std::string& part : report.parts)
        report.left_out.push_back(mode_graph ? part + ", and its logic in the mode's graph '" + *mode_graph + "'" : part);
    // One plain line per placement: a group's members (a push path's zones) share its gate and group id.
    using Placement = std::tuple<std::string, Subject, u64, u64>;   // gate, subject, group, key when alone
    std::map<Placement, std::vector<const model::FeatureOrigin*>> placements;
    for (const model::FeatureOrigin& r : doc.feature_origins) {
        if (r.subject == Subject::ModeGraph || evidence::record_is_use(r, doc, store)) continue;
        const bool in_copy = r.subject == Subject::Actor ? kept_actors.contains(r.key) : has_resource(copy.doc, r.key);
        if (in_copy) placements[{r.gate, r.subject, r.group, r.group == 0 ? r.key : 0}].push_back(&r);
    }
    for (const auto& [placement, members] : placements) {
        const model::FeatureOrigin& first =
            **std::ranges::min_element(members, {}, [](const model::FeatureOrigin* r) { return r->index; });
        const std::string title = feature_title(first.gate);
        const std::size_t n = members.size();
        if (first.subject == Subject::Resource) {
            report.plain.push_back(std::format("{}: {} added item{} kept as ordinary content", title, n, n == 1 ? "" : "s"));
            continue;
        }
        std::string line = n == 1 ? std::format("{} '{}' is kept as a plain object", title, actor_name(doc, first.key))
                                  : std::format("{} '{}' becomes {} plain objects", title, actor_name(doc, first.key), n);
        if (!first.graph.empty()) line += ", and its graph '" + first.graph + "' an ordinary script";
        report.plain.push_back(std::move(line));
    }
    if (!copy.history_cut.empty()) report.history_cut = "Undo history up to and including " + copy.history_cut + " is not kept";
    std::error_code ec;
    if (std::filesystem::is_directory(bake_cache_root(session), ec)) {
        report.left_out.push_back("Baked lighting is not copied. In 0.2, bake again (Bake, or Play with 'Bake before Play' "
                                  "on); until then Play and Export use the level's original lighting.");
    }

    const std::filesystem::path& project = session.project_path();
    const std::filesystem::path  copy_path = folder / v02_copy_name(session);
    if (!project.empty() && std::filesystem::equivalent(copy_path, project, ec)) {
        return refusal("UI.V02COPY.SAME_FILE", "Choose another folder: this would replace the map you are editing.");
    }
    for (const CustomSound& sound : session.custom_sounds().sounds) {
        report.left_out.push_back("Your own sound '" + sound.name + "': 0.2 can't play sounds of your own, so what plays it is silent there");
    }
    const bool keeps_folder_info = folder_info_is_anothers(copy_path);
    if (keeps_folder_info) {
        report.left_out.push_back("Map info (title, author, picture) is not copied: 0.2 keeps one per folder, and this folder has another "
                                  "map's. Choose an empty folder to copy it too.");
    }
    if (out) *out = report;
    if (dry_run) return {};
    if (std::filesystem::exists(copy_path, ec) && !replace) {
        return refusal("UI.V02COPY.EXISTS", path_utf8(copy_path) + " is already there. Replace it, or choose another folder.");
    }

    Status status = session.save_copy(copy.doc, kept, copy.history_cut, std::move(texts), copy_path);
    if (!status.ok()) return status;
    SessionSidecars session_part = session.save_sidecars();
    session_part.mode = session.mode_to_save(copy_spec);
    const EditorSidecars editor_part = c.save_sidecars(copy.doc);
    const Status written = write_project_sidecars(copy_path, &session_part, &editor_part, project.empty() ? nullptr : &project);
    for (const Diagnostic& d : written.diagnostics()) status.add(d);
    const Status info = carry_publish_info(project, copy_path);
    for (const Diagnostic& d : info.diagnostics()) status.add(d);
    if (const std::error_code failed = write_parts_for_02(copy_path, !keeps_folder_info)) {
        status.add(Diagnostic{Severity::Warning, "UI.V02COPY.PARTS", "The copy is saved, but its map info or its list of own materials could not be written: " + failed.message(), {}, {}});
    }
    return status;
}

}  // namespace echo::ui
