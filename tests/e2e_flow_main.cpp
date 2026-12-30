// E2E flow: runs a script of ec_* tool calls and editor gestures against one headless controller wired as the
// app wires it (map builder, bake controller over a scratch bake cache, content and script services).
// Usage: e2e_flow <corpus> <out_dir> <roster> <script> [--preset-mutant no-family-gametype] [--script-mutant drops-unchecked]
//   [--split-mutant ignore-gate] [--build-mutant map-rename-keeps-keys] [--checks-mutant unnamed-event-silent]
//   [--rekey-mutant ships-stock-unchanged] [--vis-mutant remap-edited]
//   [--build-mutant skip-value-cap|drop-value-part] [--content-mutant bound-by-component]
//   [--skip <tag>] [--with <tag>]
// Script lines: open blank|stock <stem> | call <tool> <json> | let <name> <path> | scoreboard <handle>
//   | screentext <handle> <element> <text> | save <file> | reload <file> | digest | echo <text> | sleep <ms>
//   | exportmap <file>  (EditorController::export_map through the real builder)
//   | kfclvl <gametype> (check_kfclvl.py passes the last export; its manifest lists <gametype> first and ships scripts)
//   | shippedpvs        (the last export's PVS follows VISZONES 5.10: the carried bytes for an unchanged level, else a
//                        built or all-visible PVS whose catch-all region holds a far point and every actor)
//   | issue <code>      (the last export raised <code>) | noblocking (it raised no Blocking issue)
//   | expect <path> <op> <value>  (op = != ~ !~ >= <=; ~ is "contains"; a path ending .# is the array's size; \n in value)
//   | blocking <n>      (ec_read validate, intent export, has n Blocking findings)
//   | netsplit          (last = the attached graphs' thread split: threads, host_sends, every_sends)
//   | checklist <file>  (last = {sheet}: the two-player test sheet as the Gamemode page builds it)
//   | mark <name> | same <name>  (the document's fingerprint now equals the one marked)
//   | canvastext <element> <text>  (a canvas edit on the open level sets <element>'s text to exactly <text>)
// exportmap sets last = {issues:[{code,severity,message}]}; jobexport sets last = the finished job's status.
// ${src} is the source tree, with forward slashes.
//   | undoall | redoall (ec_history one step at a time until nothing moves; last = {undone|redone})
// "@tag line" is dropped by --skip tag; "+tag line" runs only with --with tag (the must-fail variants).
// ${name} in a line is replaced by a `let` value; paths are dot-separated keys and indices into the last result.
// Any failed expectation prints FAIL and the run exits 1.

#include <echo/assembler/canvas_stage.hpp>
#include <echo/assembler/vis_gather.hpp>
#include <echo/assembler/visibility_faults.hpp>
#include <echo/assembler/visibility_policy.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/mcp/ec_tools.hpp>
#include <echo/mcp/json.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <ui/map_builder.hpp>
#include <ui/names.hpp>
#include <ui/play_job.hpp>
#include <ui/preflight.hpp>
#include <ui/script_export.hpp>
#include <ui/gamemode_presets.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/gamemode_view.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <ui/map_templates.hpp>
#include <ui/gated_insert.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/mp_checklist.hpp>
#include <ui/net_split.hpp>

#include "agent/agent_docs.hpp"
#include "agent/bridge.hpp"
#include "agent/content.hpp"
#include "agent/op_registry.hpp"
#include "agent/script_graphs.hpp"
#include "agent/tools.hpp"
#include "editors/canvas_editor.hpp"
#include "stock_fixture.hpp"

#include <miniz.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using namespace echo;
using namespace std::chrono_literals;
using mcp::Json;

namespace {

fs::path g_corpus, g_out, g_roster, g_install;
int      g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

struct LastExport {
    fs::path               file;
    ui::ExportOptions      options;
    std::vector<ui::Issue> issues;
};

std::string run_captured(const std::string& command, int& rc) {
    std::string out;
    FILE*       pipe = _popen(("\"" + command + " 2>&1\"").c_str(), "r");
    if (pipe == nullptr) {
        rc = -1;
        return out;
    }
    char buffer[512];
    while (std::fgets(buffer, sizeof buffer, pipe) != nullptr) out += buffer;
    rc = _pclose(pipe);
    return out;
}

std::optional<Json> package_manifest(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    const std::vector<char> package((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    mz_zip_archive zip{};
    if (package.empty() || !mz_zip_reader_init_mem(&zip, package.data(), package.size(), 0)) return std::nullopt;
    std::size_t size = 0;
    void*       bytes = mz_zip_reader_extract_file_to_heap(&zip, "manifest.json", &size, 0);
    std::optional<Json> manifest;
    if (bytes != nullptr) manifest = Json::parse(std::string_view(static_cast<const char*>(bytes), size));
    mz_free(bytes);
    mz_zip_reader_end(&zip);
    return manifest;
}

void check_package(const LastExport& last, const std::string& gametype, const ui::EditorController& c) {
    int               rc = 0;
    const std::string checker = (fs::path(ECHO_SOURCE_DIR) / "tools" / "echo_play" / "check_kfclvl.py").string();
    const std::string report = run_captured("python \"" + checker + "\" \"" + last.file.string() + "\"", rc);
    std::printf("%s", report.c_str());
    check(rc == 0, "check_kfclvl passes " + last.file.filename().string());
    const std::optional<Json> manifest = package_manifest(last.file);
    const Json* listed = manifest ? manifest->find("gametypes") : nullptr;
    const std::string first = listed != nullptr && listed->is_array() && listed->size() > 0 && (*listed)[std::size_t{0}].is_string() ? (*listed)[std::size_t{0}].as_string() : "";
    check(first == gametype, "the package lists " + gametype + " first (it lists '" + first + "')");
    const Json* scripts = manifest ? manifest->find("scripts") : nullptr;
    // Every graph the level attaches ships as its own module, keyed by the asset its script row names. Under a new name
    // each stock script whose immediates name the level, or a stock level the copy renames, ships as the map's re-keyed
    // copy (dyson's level script and spectator minimap): the stock rules stay on beside the mode (augment, not replace).
    // That set is read from the stock DLLs here, not taken from the builder. Nothing else ships.
    const auto hex = [](u64 v) {
        char text[17];
        std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
        return std::string(text);
    };
    std::set<std::string> attached, rekeyed, shipped;
    const std::string&    level = c.session().settings().level_name;
    const std::string&    map   = last.options.map_name;
    if (map != level) {
        std::vector<u64> stock_names{static_cast<u64>(rad_hash(level))};
        for (const auto& [stock, copy] : ui::shipped_level_renames(c.document(), level, map)) stock_names.push_back(static_cast<u64>(rad_hash(stock)));
        for (const u64 asset : script::script_assets(c.document())) {
            const Result<std::optional<std::vector<u8>>> dll = script::stock_script_dll(g_corpus, asset);
            if (!dll.has_value() || !dll.value()) continue;
            const bool names_level = std::ranges::any_of(stock_names, [&](u64 name) {
                const Result<script::LevelHashScan> scan = script::scan_level_hash(*dll.value(), name, hex(asset));
                return scan.has_value() && !scan.value().immediates.empty();
            });
            const Result<keys::MapScopedKey> key = keys::map_scoped(map, "rekeyed/" + hex(asset));
            if (names_level && key.has_value()) rekeyed.insert(hex(static_cast<u64>(key.value().hash)));
        }
    }
    if (c.session().graphs()) {
        for (const script::Attached& a : script::attached_scripts(c.document(), *c.session().graphs(), last.options.map_name)) {
            if (a.graph) attached.insert(hex(a.asset));
        }
    }
    for (std::size_t i = 0; scripts != nullptr && scripts->is_array() && i < scripts->size(); ++i) {
        if ((*scripts)[i]["asset"].is_string()) shipped.insert((*scripts)[i]["asset"].as_string());
    }
    std::set<std::string> expected = attached;
    expected.insert(rekeyed.begin(), rekeyed.end());
    std::string shipped_list, attached_list, rekeyed_list;
    for (const std::string& s : shipped) shipped_list += " " + s;
    for (const std::string& a : attached) attached_list += " " + a;
    for (const std::string& r : rekeyed) rekeyed_list += " " + r;
    check(!attached.empty() && shipped == expected,
          last.file.filename().string() + " ships exactly the mode's compiled scripts and the level's re-keyed stock scripts (shipped:" +
              shipped_list + "; attached:" + attached_list + "; re-keyed:" + rekeyed_list + ")");
}

constexpr Vec3 kFarOutside{9.0e4f, -4.0e4f, 7.5e4f};   // outside every stock region

std::string_view ship_kind_name(VisShipKind kind) {
    switch (kind) {
        case VisShipKind::None: return "none";
        case VisShipKind::Stock: return "stock";
        case VisShipKind::Built: return "built";
        case VisShipKind::AllVisible: return "all-visible";
    }
    return "?";
}

// A room no region holds draws black, so an edited level's PVS must keep the catch-all region: a far point and every
// actor lie in a region. An unchanged level ships its carried bytes verbatim.
void check_shipped_pvs(const ui::EditorController& c, const LastExport& last) {
    const Result<ui::BuiltMap> built = ui::build_map_file(ui::snapshot_for_export(c.session()), last.options, "e2e_flow");
    const u64 visibility_type = static_cast<u64>(codecs::visibility_emitter().type);
    std::vector<const dist::MapResource*> rows;
    if (built.has_value()) {
        for (const dist::MapResource& r : built.value().map.resources)
            if (r.type_hash == visibility_type) rows.push_back(&r);
    }
    const VisShipKind kind = plan_shipped_pvs(c.document()).kind;
    const std::string what = last.file.filename().string() + " ships the VISZONES 5.10 PVS (" + std::string(ship_kind_name(kind)) + ", "
                             + std::to_string(rows.size()) + " visibility rows)";
    if (rows.size() != 1) return check(false, what);
    const Result<codecs::VisibilityResource> pvs = codecs::decode_visibility_resource(rows.front()->bytes);
    if (!pvs.has_value()) return check(false, what + ": the PVS does not decode");
    if (kind == VisShipKind::Stock) {
        const std::optional<codecs::VisibilityResource> carried = vis_carried_pvs(c.document());
        return check(carried && std::ranges::equal(rows.front()->bytes, codecs::encode_visibility_resource(*carried)), what + ": the carried bytes verbatim");
    }
    const bool catch_all = !codecs::visibility_regions_at(pvs.value(), kFarOutside).empty();
    std::size_t black = 0;
    for (const model::Actor& a : c.document().actors) {
        const Vec3 p = a.transform.pos;
        if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && codecs::visibility_regions_at(pvs.value(), p).empty()) ++black;
    }
    const bool cells_match = kind == VisShipKind::Built ? pvs.value().cell_count() > 0 : pvs.value().cell_count() == 0;
    check((kind == VisShipKind::Built || kind == VisShipKind::AllVisible) && cells_match && catch_all && black == 0,
          what + ": " + std::to_string(pvs.value().cell_count()) + " cells, catch-all region " + (catch_all ? "kept" : "missing") + ", "
              + std::to_string(black) + " actors in no region");
}

bool raised(const LastExport& last, std::string_view code) {
    return std::ranges::any_of(last.issues, [&](const ui::Issue& i) { return i.code == code; });
}

struct Rig {
    ui::EditorController           c;
    mcp::MainQueue                 queue;
    std::unique_ptr<agent::Bridge> bridge;
    std::vector<mcp::ToolDef>      tools;
    render::PreviewPtr                       viewport;
    std::unique_ptr<ui::BakeController>      bake;

    void pump(std::chrono::milliseconds budget) {
        bridge->pump(c, budget);
        if (bake) bake->tick();
    }

    Json call(std::string_view name, const std::string& args) {
        mcp::CallContext ctx;
        ctx.session = "e2e";
        ctx.client  = "e2e_flow";
        ctx.scopes  = mcp::Read | mcp::Edit | mcp::Jobs;
        const mcp::ToolDef* t = nullptr;
        for (const mcp::ToolDef& d : tools) {
            if (d.name == name) t = &d;
        }
        if (t == nullptr) return Json::parse(R"({"is_error":true,"error":"no such tool"})").value_or(Json::object());
        std::future<mcp::ToolResult> pending = std::async(std::launch::async, [t, ctx, args] { return t->call(ctx, args); });
        while (pending.wait_for(1ms) != std::future_status::ready) pump(2ms);
        const mcp::ToolResult r = pending.get();
        Json out = Json::parse(r.json).value_or(Json::object());
        if (r.is_error) out.set("is_error", true);
        return out;
    }
};

void wire(Rig& r) {
    const fs::path root = g_roster.parent_path().parent_path();
    ui::HeadlessOptions options;
    options.corpus      = g_corpus;
    options.roster      = g_roster;
    options.symbol_pool = root / "recon" / "name_recovery" / "symbol_pool.txt";
    options.level_names = root / "recon" / "name_recovery" / "level_names.json";
    r.c.session().set_corpus(g_corpus);
    ui::load_headless_sources(r.c.session(), options);
    ui::EditOps ops;
    ops.remove    = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.duplicate = [&r](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, r.c.session().map_name()); };
    ops.compound  = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
    ops.reparent  = [](const model::Document& d, std::span<const ActorId> ids, ActorId parent) { return persist::author_reparent(d, ids, parent); };
    ops.add_template = [&r](const model::Document& d, const persist::ActorTemplate& copy, const ui::Transform& at) {
        return persist::author_add(d, copy, at, r.c.session().map_name());
    };
    r.c.set_edit_ops(std::move(ops));
}

void attach(Rig& r) {
    r.bridge = std::make_unique<agent::Bridge>(r.c, r.queue);
    mcp::EcToolHooks hooks;
    hooks.main = &r.queue;
    agent::install_agent_hooks(hooks, *r.bridge);
    agent::install_docs_hook(hooks, [&r](const mcp::CallContext&, std::string_view args) {
        return agent::gated(*r.bridge, agent::docs().call(args), agent::NameOn::Main);
    });
    hooks.docs_hash = agent::docs().hash;
    r.tools = mcp::make_ec_tools(std::move(hooks));
}

template <class R>
Status to_status(const R& r) {
    Status s;
    for (const Diagnostic& d : r.diagnostics()) s.add(d);
    return s;
}

std::string status_text(const Status& s) {
    std::string out = s.ok() ? "ok" : "REFUSED";
    for (const Diagnostic& d : s.diagnostics()) out += " | " + d.code + ": " + d.message;
    return out;
}

const Json* walk(const Json& from, const std::string& path) {
    const Json*        at = &from;
    std::istringstream parts(path);
    std::string        key;
    while (std::getline(parts, key, '.')) {
        if (at->is_array() && !key.empty() && std::isdigit(static_cast<unsigned char>(key[0]))) {
            const std::size_t i = std::stoul(key);
            if (i >= at->size()) return nullptr;
            at = &(*at)[i];
        } else {
            at = at->find(key);
            if (at == nullptr) return nullptr;
        }
    }
    return at;
}

const model::Actor* actor_of(const model::Document& d, const std::string& handle) {
    const bool literal = handle.starts_with("actor:");
    for (const model::Actor& a : d.actors) {
        if (literal ? ui::gamemode::actor_literal(a) == handle.substr(0, 22) : agent::handle_of(a) == handle) return &a;
    }
    return nullptr;
}

std::string digest(const ui::EditorController& c) {
    const model::mode::ModeSpec spec = c.mode();
    std::ostringstream          out;
    out << "actors=" << c.document().actors.size() << " mode_parts=" << spec.parts.size() << " preset='" << spec.preset << "' template='"
        << spec.template_key << "' name='" << spec.name << "'";
    for (const auto& p : spec.parts) {
        out << "\n  part " << p.id << ' ' << p.pattern;
        // Hashed as spelled: a saved and reopened literal splits into text and ids at another place, so it shows differently.
        for (const model::mode::PartArg& a : p.args) out << ' ' << a.name << '=' << std::hash<foundation::KeyText>{}(a.literal);
    }
    for (const model::CanvasFieldEdit& e : c.document().canvas_edits) {
        out << "\n  canvas_edit asset=" << std::hex << e.asset << " source=" << e.source << std::dec << ' ' << e.element << ' ' << e.path
            << " bytes=" << e.value.size();
    }
    for (const model::Actor& a : c.document().actors) {
        if (const u64 shown = persist::actor_shown_canvas(a, 0); shown != 0) {
            out << "\n  shows " << std::hex << static_cast<u64>(a.nodeid) << " -> " << shown << std::dec;
            for (const model::ComponentInstance& comp : a.components) {
                out << "\n    sys=" << std::hex << static_cast<u64>(comp.system) << " inst=" << static_cast<u64>(comp.instance_name);
                for (const auto& [field, value] : comp.fields) {
                    if (field == FieldId{21} && std::holds_alternative<Symbol64>(value.v)) out << " f21=" << static_cast<u64>(std::get<Symbol64>(value.v));
                }
                out << std::dec;
            }
        }
    }
    return out.str();
}

std::string fingerprint(const ui::EditorController& c) {
    std::ostringstream out;
    out << digest(c);
    const model::mode::ModeSpec spec = c.mode();
    out << "\n  family=" << spec.family << " gametypes=";
    for (const std::string& g : spec.gametypes) out << g << ',';
    for (const model::Actor& a : c.document().actors) {
        std::size_t fields = 0;
        for (const model::ComponentInstance& comp : a.components) fields += comp.fields.size();
        out << "\n  " << agent::handle_of(a) << " components=" << a.components.size() << " fields=" << fields;
    }
    if (c.session().graphs()) {
        for (const script::Attached& a : script::attached_scripts(c.document(), *c.session().graphs(), c.session().export_map_name())) {
            // An authored graph's asset is keyed by the map name, which a save under a new project name changes.
            if (a.graph) out << "\n  script graph=" << *a.graph;
            else out << "\n  script asset=" << std::hex << a.asset << std::dec << " graph=-";
        }
    }
    return out.str();
}

// The fingerprint's lines as a sorted multiset: a reopened level may list its objects in another order.
std::vector<std::string> sorted_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream       in(text);
    for (std::string line; std::getline(in, line);) lines.push_back(std::move(line));
    std::ranges::sort(lines);
    return lines;
}

std::string value_at(const Json& from, const std::string& path) {
    if (path.ends_with("#")) {
        const Json* v = path == "#" ? &from : walk(from, path.substr(0, path.size() - 2));
        return v != nullptr && (v->is_array() || v->is_object()) ? std::to_string(v->size()) : "<missing>";
    }
    const Json* v = walk(from, path);
    if (v == nullptr) return "<missing>";
    if (v->is_string()) return v->as_string();
    if (v->is_number()) {
        const double d = v->as_number();
        return d == static_cast<double>(static_cast<long long>(d)) ? std::to_string(static_cast<long long>(d)) : v->dump();
    }
    return v->dump();
}

bool compare(const std::string& got, const std::string& op, const std::string& want) {
    if (op == "=") return got == want;
    if (op == "!=") return got != want;
    if (op == "~") return got.find(want) != std::string::npos;
    if (op == "!~") return got.find(want) == std::string::npos;
    char* end = nullptr;
    const double g = std::strtod(got.c_str(), &end);
    if (end == got.c_str()) return false;
    const double w = std::strtod(want.c_str(), nullptr);
    if (op == ">=") return g >= w;
    if (op == "<=") return g <= w;
    return false;
}

std::vector<ui::net::ThreadSplit> level_threads(const ui::EditorController& c, Json& rows) {
    std::vector<ui::net::ThreadSplit> threads;
    const script::GraphStore*         store = c.session().graphs().get();
    if (store == nullptr) return threads;
    const std::string family = ui::gamemode::request_family(c);
    for (const script::Attached& a : script::attached_scripts(c.document(), *store, c.session().export_map_name())) {
        const std::shared_ptr<const script::AuthoredGraph> graph = a.graph ? store->get(*a.graph) : nullptr;
        if (!graph) continue;
        for (ui::net::ThreadSplit& t : ui::net::thread_split(*graph, family, ui::gamemode::event_roles_text())) {
            Json row = Json::object();
            row.set("graph", *a.graph);
            row.set("entry", t.entry_title);
            row.set("host", static_cast<u64>(t.host_effects));
            row.set("every", static_cast<u64>(t.every_effects));
            rows.push(std::move(row));
            threads.push_back(std::move(t));
        }
    }
    return threads;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 5) return 2;
    std::set<std::string> skipped, with;
    for (int i = 5; i + 1 < argc; i += 2) {
        const std::string_view flag = argv[i], value = argv[i + 1];
        if (flag == "--skip") {
            skipped.emplace(value);
        } else if (flag == "--with") {
            with.emplace(value);
        } else if (flag == "--split-mutant" && value == "ignore-gate") {
            ui::net::detail::set_split_mutant(ui::net::detail::SplitMutant::IgnoreGate);
        } else if (flag == "--preset-mutant" && value == "no-family-gametype") {
            ui::gamemode::detail::set_preset_mutant(ui::gamemode::detail::PresetMutant::NoFamilyGametype);
        } else if (flag == "--build-mutant" && value == "map-rename-keeps-keys") {
            ui::gamemode::detail::set_build_mutant(ui::gamemode::detail::BuildMutant::MapRenameKeepsKeys);
        } else if (flag == "--build-mutant" && value == "map-rename-attaches-twice") {
            ui::gamemode::detail::set_build_mutant(ui::gamemode::detail::BuildMutant::RenameAttachesTwice);
        } else if (flag == "--checks-mutant" && value == "unnamed-event-silent") {
            ui::gamemode::detail::set_checks_mutant(ui::gamemode::detail::ChecksMutant::UnnamedEventSilent);
        } else if (flag == "--rekey-mutant" && value == "ships-stock-unchanged") {
            script::detail::set_rekey_mutant(script::detail::RekeyMutant::ShipsStockUnchanged);
        } else if (flag == "--vis-mutant" && value == "remap-edited") {
            set_visibility_faults({.remap_edited_levels = true});
        } else if (flag == "--build-mutant" && value == "skip-value-cap") {
            ui::gamemode::detail::set_build_mutant(ui::gamemode::detail::BuildMutant::SkipValueCap);
        } else if (flag == "--build-mutant" && value == "drop-value-part") {
            ui::gamemode::detail::set_build_mutant(ui::gamemode::detail::BuildMutant::DropValuePart);
        } else if (flag == "--content-mutant" && value == "bound-by-component") {
            agent::g_mutant_bound_by_component_only = true;
        } else if (flag == "--content-mutant" && value == "stock-copy-unmoved") {
            agent::g_mutant_stock_copy_unmoved = true;
        } else if (flag == "--script-mutant" && value == "drops-unchecked") {
            ui::set_script_export_mutant(detail::ScriptStageMutant::DropsUnchecked);
        } else {
            return std::printf("unknown mutant %s %s\n", argv[i], argv[i + 1]), 2;
        }
    }
    g_corpus = argv[1];
    g_out    = argv[2];
    g_roster = argv[3];
    std::ifstream script(argv[4]);
    fs::create_directories(g_out / "calls");
    const fs::path src = ECHO_SOURCE_DIR;

    const Result<dist::StockIndex> stand_in = echo::testing::fixture_stock_index(g_out / "stock_fixture");
    g_install = g_out / "stock_fixture" / "install";
    fs::create_directories(g_install / "maps");
    fs::create_directories(g_out / "project" / "Exports");
    std::printf("stand-in install: %s\n", stand_in.has_value() ? "ok" : "FAILED");

    static const Result<script::NodeCatalog> catalog =
        script::NodeCatalog::load(src / "tools" / "script-harness" / "catalog", src / "data" / "script_exit_pins.tsv");
    static std::optional<script::StarterLibrary> starters;
    if (catalog.ok()) {
        Result<script::StarterLibrary> loaded = script::load_starters(src / "data" / "templates" / "graphs", catalog.value());
        if (loaded.ok()) starters = std::move(loaded.value());
    }
    static Rig rig;
    agent::ContentServices services;
    services.starters       = [] { return starters ? &*starters : nullptr; };
    services.graphs         = [] { return static_cast<const script::GraphStore*>(rig.c.session().graphs().get()); };
    services.project_folder = [] { return g_out / "project" / "Exports"; };
    services.install_root   = [] { return g_install; };
    services.maps_root      = [] { return g_install / "maps"; };
    services.start_job      = [](ui::EditorController& c, ui::JobRequest request, Status& refused) {
        const auto monitor = std::make_shared<ui::PlayMonitor>();
        return rig.bake ? ui::start_play_job(c, std::move(request), monitor, refused, *rig.bake)
                        : ui::start_play_job(c, std::move(request), monitor, refused);
    };
    agent::set_content_services(std::move(services));
    // As the Play panel's graph_scripts_for_export, taken when the export runs rather than at startup.
    const ui::ScriptProvider level_graphs = [](const model::Document& d, std::string_view map_name) {
        return ui::script_provider(ui::session_script_source(rig.c.session(), ui::snapshot_graphs(*rig.c.session().graphs())))(d, map_name);
    };
    // The proof ledger as the app loads it (use_corpus): looked up per check, from the editor's data folder.
    ui::set_proof_corpus(g_corpus);
    ui::set_editor_script_proof([](const script::AuthoredGraph& graph, const script::GeneratedModule& module) {
        return ui::ledger_script_proof(ui::script_proof_ledger())(graph, module);
    });
    rig.c.set_map_builder(ui::make_map_builder({g_install, "e2e_flow", level_graphs}));
    agent::ScriptServices scripts;
    scripts.node_catalog = [] { return catalog.ok() ? &catalog.value() : nullptr; };
    scripts.map_name     = [](const ui::EditorController& c) { return c.session().export_map_name(); };
    agent::set_script_services(std::move(scripts));

    auto store = std::make_shared<ui::inspect::canvas::CanvasByteStore>();
    for (const auto& [id, file] : echo::canvas_files(g_corpus)) {
        std::ifstream in(file, std::ios::binary);
        if (in) store->emplace(id, std::vector<u8>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
    }
    std::printf("canvas store: %zu canvases\n", store->size());
    ui::inspect::canvas::set_canvas_store(store);

    wire(rig);
    std::map<std::string, std::string> vars, marks;
    std::map<std::string, std::size_t> value_readers;
    vars["src"] = src.generic_string();
    Json                               last;
    LastExport                         exported;
    Json                               job_warnings = Json::array(), job_unchecked = Json::array();
    int                                n = 0;
    std::string                        line;
    while (std::getline(script, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '@' || line[0] == '+') {
            const std::size_t tag_end = line.find(' ');
            const std::string tag     = line.substr(1, tag_end == std::string::npos ? std::string::npos : tag_end - 1);
            const bool        run     = line[0] == '@' ? !skipped.contains(tag) : with.contains(tag);
            if (!run) {
                std::printf("[-] skipped (%c%s)\n", line[0], tag.c_str());
                continue;
            }
            line = tag_end == std::string::npos ? "" : line.substr(tag_end + 1);
        }
        for (const auto& [k, v] : vars) {
            const std::string token = "${" + k + "}";
            for (std::size_t at; (at = line.find(token)) != std::string::npos;) line.replace(at, token.size(), v);
        }
        const std::size_t sp   = line.find(' ');
        const std::string verb = line.substr(0, sp);
        const std::string rest = sp == std::string::npos ? "" : line.substr(sp + 1);
        ++n;
        if (verb == "echo") {
            std::printf("\n## %s\n", rest.c_str());
        } else if (verb == "open") {
            Status s;
            if (rest == "blank") {
                const Result<ui::MapTemplate> t = ui::read_template(src / "data" / "templates" / "true_blank_arena.tsv");
                s = t.has_value() ? ui::create_from_template(rig.c, g_corpus, t.value(), "e2e_blank", t.value().parent) : to_status(t);
            } else {
                s = rig.c.open_stock_level(g_corpus, rest.substr(rest.find(' ') + 1));
            }
            std::printf("[%d] open %s: %s\n", n, rest.c_str(), status_text(s).c_str());
            if (!rig.bridge) attach(rig);
            if (!rig.bake && s.ok()) {
                Result<render::PreviewPtr> viewport = render::PreviewRenderer::create(render::PreviewOptions{});
                if (viewport.has_value()) {
                    rig.viewport = std::move(viewport.value());
                    rig.bake = std::make_unique<ui::BakeController>(rig.c.session(), *rig.viewport,
                                                                    std::make_shared<ui::BakeCache>(g_out / "bake_cache"));
                    // As app_main: every edit arms the bake's debounce, which reads the level's original lighting.
                    rig.c.subscribe([](std::span<const ui::SceneDelta> deltas) {
                        if (rig.bake) rig.bake->on_document_changed(deltas);
                    });
                    rig.bake->on_document_changed();
                }
                std::printf("[%d] bake controller: %s\n", n, rig.bake ? "real pipeline, scratch cache" : "NO VIEWPORT");
            }
        } else if (verb == "call") {
            const std::size_t s2   = rest.find(' ');
            const std::string tool = rest.substr(0, s2);
            // E_BUSY asks the caller to try again: a ready-made mode waits for its screen to load.
            const auto busy_until = std::chrono::steady_clock::now() + 60s;
            while (true) {
                last             = rig.call(tool, s2 == std::string::npos ? "{}" : rest.substr(s2 + 1));
                const Json* code = walk(last, "error.code");
                if (code == nullptr || !code->is_string() || code->as_string() != "E_BUSY" || std::chrono::steady_clock::now() > busy_until) break;
                for (int i = 0; i < 50; ++i) {
                    rig.pump(2ms);
                    std::this_thread::sleep_for(10ms);
                }
            }
            const std::string text = last.dump();
            std::ofstream(g_out / "calls" / (std::to_string(n) + "_" + tool + ".json"), std::ios::binary) << text;
            std::printf("[%d] %s %s%s\n", n, tool.c_str(), last["is_error"].as_bool() ? "ERROR " : "", text.substr(0, 700).c_str());
        } else if (verb == "let") {
            const std::size_t s2   = rest.find(' ');
            const std::string name = rest.substr(0, s2);
            const Json*       v    = walk(last, rest.substr(s2 + 1));
            vars[name]             = v == nullptr ? "<missing>" : v->is_string() ? v->as_string() : v->dump();
            std::printf("[%d] let %s = %s\n", n, name.c_str(), vars[name].c_str());
        } else if (verb == "scoreboard") {
            const model::Actor* a = actor_of(rig.c.document(), rest);
            if (a == nullptr) {
                std::printf("[%d] scoreboard: no actor %s\n", n, rest.c_str());
                continue;
            }
            const Result<ui::gamemode::ScoreboardMade> made = ui::gamemode::make_scoreboard(rig.c, a->id, ui::inspect::canvas::text_donor, ui::inspect::canvas::stock_canvas_bytes);
            std::printf("[%d] scoreboard %s: %s added=%zu stacked=%d\n", n, rest.c_str(), status_text(to_status(made)).c_str(),
                        made.has_value() ? made.value().added : 0, made.has_value() ? made.value().stacked : 0);
        } else if (verb == "screentext") {
            std::istringstream  in(rest);
            std::string         handle, element;
            in >> handle >> element;
            std::string text;
            std::getline(in, text);
            if (!text.empty() && text[0] == ' ') text.erase(0, 1);
            const model::Actor* a = actor_of(rig.c.document(), handle);
            if (a == nullptr) {
                std::printf("[%d] screentext: no actor %s\n", n, handle.c_str());
                continue;
            }
            // The canvas card names elements by symbol, as decode_canvas does.
            if (!element.starts_with("0x")) element = codecs::canvas_element_name(static_cast<u64>(rad_hash(element)));
            const std::optional<ui::gamemode::ScreenCanvas> row = ui::gamemode::screen_canvas_row(rig.c.document(), *a);
            Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_edits(
                rig.c.document(), a->id, {{script::ScreenKey(element).symbol, "text", model::canvas_text_bytes(text)}}, "Edit screen text", row ? row->row : 0);
            const Status s = cmd.has_value() ? rig.c.submit_command(std::move(cmd.value()), "Edit screen text") : to_status(cmd);
            std::printf("[%d] screentext %s %s: %s\n", n, handle.c_str(), element.c_str(), status_text(s).c_str());
        } else if (verb == "sleep") {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::stoi(rest));
            while (std::chrono::steady_clock::now() < until) rig.pump(5ms);
        } else if (verb == "exportmap") {
            ui::ExportOptions options;
            options.output       = g_out / rest;
            // The Play panel's Level name field sets the session's map name, and the graphs' script assets are keyed by it.
            options.map_name     = rig.c.session().export_map_name();
            options.install_root = g_install;
            fs::create_directories(options.output.parent_path());
            const std::size_t      before = rig.c.issues().size();
            const Result<fs::path> wrote = rig.c.export_map(options);
            std::printf("[%d] exportmap %s: %s\n", n, rest.c_str(), status_text(to_status(wrote)).c_str());
            exported = {wrote.has_value() ? wrote.value() : options.output, options, {}};
            exported.issues.assign(rig.c.issues().begin() + static_cast<std::ptrdiff_t>(before), rig.c.issues().end());
            for (const ui::Issue& i : exported.issues) {
                std::printf("    issue %s %s: %s\n", i.severity == Severity::Blocking ? "Blocking" : i.severity == Severity::Warning ? "Warning" : "Info",
                            i.code.c_str(), i.message.c_str());
            }
            check(wrote.has_value() && fs::exists(exported.file), "export_map writes " + rest + " through the real builder");
            Json rows = Json::array();
            for (const ui::Issue& i : exported.issues) {
                Json row = Json::object();
                row.set("code", i.code);
                row.set("severity", std::string(i.severity == Severity::Blocking ? "blocking" : i.severity == Severity::Warning ? "warning" : "info"));
                row.set("message", i.message);
                rows.push(std::move(row));
            }
            last = Json::object();
            last.set("issues", std::move(rows));
        } else if (verb == "jobexport") {
            // A user waits for the level to finish opening; the export bake needs the original lighting read.
            for (const auto ready_by = std::chrono::steady_clock::now() + 180s, debounced = std::chrono::steady_clock::now() + 500ms;
                 rig.bake && std::chrono::steady_clock::now() < ready_by &&
                 (std::chrono::steady_clock::now() < debounced || rig.bake->prewarming() || rig.bake->looking_up());) {
                rig.pump(20ms);
            }
            Json args = Json::object();
            args.set("op", "start");
            args.set("kind", "export");
            // "jobexport copy" is the Export question's Save as a copy: the map takes a name of its own.
            const bool copy = rest == "copy";
            if (copy) {
                args.set("stock", "copy");
            } else if (!rest.empty()) {
                args.set("map", rest);
            }
            const Json started = rig.call("ec_job", args.dump());
            std::printf("[%d] ec_job start %s\n", n, started.dump().substr(0, 900).c_str());
            const std::string status_args = std::string(R"({"op":"status","job":)") + started["job"].dump() + "}";
            Json status = started;
            for (const auto deadline = std::chrono::steady_clock::now() + 240s;
                 status["state"].is_string() && status["state"].as_string() == "running" && std::chrono::steady_clock::now() < deadline;) {
                rig.pump(50ms);
                status = rig.call("ec_job", status_args);
            }
            const Json log = rig.call("ec_job", std::string(R"({"op":"log","job":)") + started["job"].dump() + "}");
            std::printf("[%d] ec_job finished %s\n", n, log.dump().substr(0, 3000).c_str());
            const std::string map = rest.empty() || copy ? rig.c.session().export_map_name() : rest;
            if (copy) {
                check(started["copy_of"].is_string() && started["map"].is_string() && started["map"].as_string() == map && map != started["copy_of"].as_string(),
                      "export with stock copy renames the map to " + map + " " + started.dump().substr(0, 300));
            }
            ui::ExportOptions options;
            options.map_name     = map;
            options.output       = g_out / "project" / "Exports" / (map + ".kfclvl");
            options.install_root = g_install;
            exported      = {options.output, options, {}};
            job_warnings  = started["warnings"];
            job_unchecked = status["result"]["unchecked"];
            const bool done = status["state"].is_string() && status["state"].as_string() == "done";
            check(done && fs::exists(exported.file), "ec_job export finishes and writes " + exported.file.filename().string());
            last = status;
        } else if (verb == "unchecked") {
            // As content_jobs' unchecked_for: the parts the job's warning and result must both list, row for row.
            std::string ledger_status;
            ui::script_proof_ledger(&ledger_status);
            const std::vector<UncheckedPart> parts =
                ui::preview_unchecked(rig.c.document(), rig.c.session().graphs().get(), &rig.c.session().project_events(), exported.options.map_name);
            Json rows = Json::array();
            for (const UncheckedPart& p : parts) {
                Json row = Json::array();
                row.push(p.graph);
                row.push(static_cast<u64>(p.node));
                row.push(p.type);
                row.push(p.why);
                rows.push(std::move(row));
            }
            std::printf("[%d] proof ledger: %s; unchecked parts %s\n", n, ledger_status.empty() ? "loaded" : ledger_status.c_str(),
                        rows.dump().c_str());
            check(!parts.empty() || ledger_status.empty(),
                  "with no usable proof ledger every authored mode part reports unchecked (" + std::to_string(parts.size()) + " parts)");
            const bool warned = job_warnings.is_array() && job_warnings.size() == 1 && job_warnings[std::size_t{0}]["code"].is_string() &&
                                job_warnings[std::size_t{0}]["code"].as_string() == "SCR.UNCHECKED_PARTS" &&
                                job_warnings[std::size_t{0}]["unchecked"].dump() == rows.dump();
            check(parts.empty() ? job_warnings.is_array() && job_warnings.size() == 0 : warned,
                  "ec_job start warns SCR.UNCHECKED_PARTS with exactly the unchecked parts (" + job_warnings.dump().substr(0, 400) + ")");
            check(job_unchecked.dump() == rows.dump(), "the finished job's result lists the same unchecked parts (" + job_unchecked.dump() + ")");
        } else if (verb == "kfclvl") {
            check_package(exported, rest, rig.c);
        } else if (verb == "shippedpvs") {
            check_shipped_pvs(rig.c, exported);
        } else if (verb == "issue") {
            check(raised(exported, rest), "the export raised " + rest);
        } else if (verb == "noblocking") {
            check(std::ranges::none_of(exported.issues, [](const ui::Issue& i) { return i.severity == Severity::Blocking; }),
                  "the export raised no Blocking issue");
        } else if (verb == "save") {
            const Status saved = rig.c.save_project(g_out / rest);
            std::printf("[%d] save: %s\n", n, status_text(saved).c_str());
            check(saved.ok(), "the project saves as " + rest);
        } else if (verb == "attached") {
            std::istringstream in(rest);
            std::string        graph;
            std::size_t        want = 0;
            in >> graph >> want;
            std::size_t rows = 0;
            if (rig.c.session().graphs()) {
                for (const script::Attached& a : script::attached_scripts(rig.c.document(), *rig.c.session().graphs(), rig.c.session().export_map_name())) {
                    rows += a.graph == graph;
                }
            }
            check(rows == want, graph + " is attached " + std::to_string(want) + " time(s) on this map, found " + std::to_string(rows));
        } else if (verb == "boundby") {
            // boundby <screen> <element>: screen_elements lists the newest mode part in that element's bound_by, and on no other.
            std::istringstream in(rest);
            std::string        screen, element;
            in >> screen >> element;
            const auto&        parts  = rig.c.session().mode_spec().parts;
            const double       newest = parts.empty() ? -1.0 : static_cast<double>(parts.back().id);
            const Json         read   = rig.call("ec_read", R"({"reads":[{"k":"screen_elements","id":")" + screen + R"("}]})");
            const Json&        rows   = read["results"][std::size_t{0}]["value"]["rows"];
            std::size_t        on_element = 0, elsewhere = 0;
            for (std::size_t r = 0; rows.is_array() && r < rows.size(); ++r) {
                const Json& elements = rows[r]["elements"];
                for (std::size_t i = 0; elements.is_array() && i < elements.size(); ++i) {
                    const Json& ids  = elements[i]["bound_by"];
                    std::size_t hits = 0;
                    for (std::size_t k = 0; ids.is_array() && k < ids.size(); ++k) hits += ids[k].as_number(-2.0) == newest;
                    (elements[i]["name"].is_string() && elements[i]["name"].as_string() == element ? on_element : elsewhere) += hits;
                }
            }
            std::printf("[%d] boundby %s: part %.0f on it %zu, elsewhere %zu\n", n, element.c_str(), newest, on_element, elsewhere);
            check(on_element == 1 && elsewhere == 0, "screen_elements lists the newest part in the bound_by of " + element + " only (on it " +
                                                         std::to_string(on_element) + ", elsewhere " + std::to_string(elsewhere) + ")");
        } else if (verb == "valuereaders" || verb == "valueshown") {
            // valuereaders <key> counts the literals of the published value <key> (its net name's hash) in the attached
            // graphs; valueshown <key> requires more than that count, so the mode's own writers cannot stand in for the part.
            const script::PublishedValue* value = script::find_value(ui::gamemode::published_values_table(), rest);
            std::size_t readers = 0;
            if (value != nullptr && rig.c.session().graphs()) {
                const script::GraphStore& graphs = *rig.c.session().graphs();
                for (const script::Attached& a : script::attached_scripts(rig.c.document(), graphs, rig.c.session().export_map_name())) {
                    const std::shared_ptr<const script::AuthoredGraph> graph = a.graph ? graphs.get(*a.graph) : nullptr;
                    if (!graph) continue;
                    for (const script::GraphNode& node : graph->nodes) {
                        for (const auto& [port, lit] : node.literals) readers += lit.type == script::PinType::Symbol && lit.bits == value->hash;
                    }
                }
            }
            std::printf("[%d] %s %s: %zu literal(s)\n", n, verb.c_str(), rest.c_str(), readers);
            if (verb == "valuereaders") {
                value_readers[rest] = readers;
            } else {
                const std::size_t before = value_readers[rest];
                check(readers > before, "an attached mode graph reads the published value " + rest + " (" + std::to_string(readers) +
                                            " literal(s), " + std::to_string(before) + " before the part)");
            }
        } else if (verb == "reload") {
            std::printf("[%d] reload: %s\n", n, status_text(rig.c.open_project(g_out / rest)).c_str());
        } else if (verb == "digest") {
            std::printf("[%d] digest: %s\n", n, digest(rig.c).c_str());
        } else if (verb == "expect") {
            std::istringstream in(rest);
            std::string        path, op, want;
            in >> path >> op;
            std::getline(in, want);
            if (!want.empty() && want[0] == ' ') want.erase(0, 1);
            for (std::size_t at; (at = want.find("\\n")) != std::string::npos;) want.replace(at, 2, "\n");
            const std::string got = value_at(last, path);
            check(compare(got, op, want), "expect " + path + " " + op + " " + want + " (got '" + got.substr(0, 400) + "')");
        } else if (verb == "blocking") {
            last = rig.call("ec_read", R"({"reads":[{"k":"validate","intent":"export"}]})");
            std::size_t blocking = 0;
            std::string listed;
            const Json* findings = walk(last, "results.0.value.findings");
            for (std::size_t i = 0; findings != nullptr && findings->is_array() && i < findings->size(); ++i) {
                const Json&       f        = (*findings)[i];
                const std::string severity = f["severity"].as_string();
                std::printf("    finding %s %s: %s%s\n", severity.c_str(), f["code"].as_string().c_str(), f["message"].as_string().substr(0, 300).c_str(),
                            f.find("fix") ? (" [fix " + f["fix"].dump() + "]").c_str() : "");
                if (severity == "blocking") {
                    ++blocking;
                    listed += " " + f["code"].as_string();
                }
            }
            check(findings != nullptr && blocking == std::stoul(rest),
                  "validate (export) has " + rest + " Blocking finding(s) (" + std::to_string(blocking) + ":" + listed + ")");
        } else if (verb == "netsplit") {
            Json rows = Json::array();
            u64  host_sends = 0, every_sends = 0;
            for (const ui::net::ThreadSplit& t : level_threads(rig.c, rows)) {
                host_sends += (t.host_effects & ui::net::kAuthority) != 0;
                every_sends += (t.every_effects & ui::net::kAuthority) != 0;
            }
            last = Json::object();
            last.set("threads", std::move(rows));
            last.set("host_sends", host_sends);
            last.set("every_sends", every_sends);
            std::printf("[%d] netsplit %s\n", n, last.dump().substr(0, 1500).c_str());
        } else if (verb == "checklist") {
            Json                                   rows = Json::array();
            const std::vector<ui::net::ThreadSplit> threads = level_threads(rig.c, rows);
            std::vector<ui::net::NetFinding>        findings;
            for (const ui::PreflightFinding& f : ui::gamemode::gamemode_view(rig.c, rig.c.session().graphs().get()).issues) {
                if (ui::net::is_net_finding(f.code)) findings.push_back({f.code, f.message, f.graph, 0});
            }
            std::ostringstream sheet_out;
            ui::net::mp_checklist(sheet_out, rig.c.mode(), threads, findings, rig.c.last_package_digest(), rig.c.session().export_map_name());
            const std::string sheet = sheet_out.str();
            std::ofstream(g_out / rest, std::ios::binary) << sheet;
            last = Json::object();
            last.set("sheet", sheet);
            std::printf("[%d] checklist %s:\n%s\n", n, rest.c_str(), sheet.c_str());
        } else if (verb == "canvastext") {
            const std::size_t s2      = rest.find(' ');
            const std::string named   = rest.substr(0, s2);
            const u64         element = script::ScreenKey(named).symbol;
            const std::string text    = s2 == std::string::npos ? "" : rest.substr(s2 + 1);
            const bool        found   = std::ranges::any_of(rig.c.document().canvas_edits, [&](const model::CanvasFieldEdit& e) {
                return e.element == element && e.path == "text" && e.value == model::canvas_text_bytes(text);
            });
            check(found, "a canvas edit sets " + rest.substr(0, s2) + "'s text to '" + text + "'");
        } else if (verb == "mark") {
            marks[rest] = fingerprint(rig.c);
            std::printf("[%d] mark %s:\n%s\n", n, rest.c_str(), marks[rest].c_str());
        } else if (verb == "same") {
            const std::vector<std::string> then = sorted_lines(marks[rest]), now = sorted_lines(fingerprint(rig.c));
            std::vector<std::string>       lost, gained;
            std::ranges::set_difference(then, now, std::back_inserter(lost));
            std::ranges::set_difference(now, then, std::back_inserter(gained));
            for (std::size_t i = 0; i < lost.size() && i < 40; ++i) std::printf("    only at mark: %s\n", lost[i].c_str());
            for (std::size_t i = 0; i < gained.size() && i < 40; ++i) std::printf("    only now:     %s\n", gained[i].c_str());
            check(marks.contains(rest) && lost.empty() && gained.empty(),
                  "the document matches mark '" + rest + "' (parts, canvas edits, objects, attached scripts; " + std::to_string(lost.size()) +
                      " lines lost, " + std::to_string(gained.size()) + " gained)");
        } else if (verb == "undoall" || verb == "redoall") {
            const bool        undo = verb == "undoall";
            const std::string args = undo ? R"({"op":"undo","n":1})" : R"({"op":"redo","n":1})";
            u64               moved = 0;
            for (int guard = 0; guard < 1000; ++guard) {
                const Json step = rig.call("ec_history", args);
                if (step[undo ? "undone" : "redone"].as_number() < 1) break;
                ++moved;
            }
            last = Json::object();
            last.set(undo ? "undone" : "redone", moved);
            std::printf("[%d] %s: %llu steps\n", n, verb.c_str(), static_cast<unsigned long long>(moved));
        } else {
            std::printf("[%d] unknown verb %s\n", n, verb.c_str());
        }
        std::fflush(stdout);
    }
    std::printf("\n%s: %d failed\n", g_failures ? "FAIL" : "PASS", g_failures);
    // As stop_agent_server: a finished job's PlayJob reads play_job.cpp statics that unwind before g_jobs would,
    // and holds the bake controller dropped below.
    agent::clear_content_jobs();
    // The bake controller holds the session and the viewport; drop it before the statics it references unwind.
    rig.bake.reset();
    rig.viewport.reset();
    rig.bridge.reset();
    return g_failures ? 1 : 0;
}
