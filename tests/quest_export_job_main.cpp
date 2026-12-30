#include <echo/quest/steps_script.hpp>
// Quest export P5: the headset pack writer and its guards (QUEST_EXPORT_DESIGN §5.5, §9.3). Corpus-free: a synthetic
// Boot stock manifest and a package assembled from a blank level. Each --mutant breaks one guard; its row must FAIL.
// With --corpus the export job itself runs (J, F, M) on an unedited stock level, against a stand-in install,
// writing only under the scratch folder; M needs --quest (the Quest packages, read only).
#include <windows.h>
#include <psapi.h>

#include <echo/assembler/canvas_stage.hpp>
#include <echo/assembler/package.hpp>
#include <echo/assembler/stages.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/json_resource.hpp>
#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/nevr_layout.hpp>
#include <echo/distribution/play.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/nevr/nevr_local.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/quest_overrides.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/quest_pack_mutant.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/quest_pack_writer.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/static_merge.hpp>
#include <echo/quest/texture_quest_encode.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/controller.hpp>
#include <ui/map_file_open.hpp>
#include <ui/map_templates.hpp>
#include <ui/play_job.hpp>
#include <ui/quest_report_page.hpp>
#include <ui/session.hpp>
#include <ui/views.hpp>
#include "elf_fixture.hpp"
#include "stock_fixture.hpp"
#include "../src/quest/emit_detail.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "scratch_guard.hpp"

using namespace echo;
namespace fs = std::filesystem;

namespace echo::ui {
void set_export_level_observer(std::function<void(std::string_view, const std::string&, const model::Document&)>);   // play_job.cpp, tests only
}

namespace {

int g_failed = 0;

void check(bool ok, const char* id, const std::string& what) {
    std::printf("%s %s: %s\n", ok ? "PASS" : "FAIL", id, what.c_str());
    if (!ok) ++g_failed;
}

std::string first_code(const Status& s) { return s.diagnostics().empty() ? std::string("ok") : s.diagnostics().front().code; }

// Every message and subject of `s`, for the real-names-never-hex checks.
std::string said_text(const Status& s) {
    std::string said;
    for (const Diagnostic& d : s.diagnostics()) said += d.message + " [" + d.subject + "] ";
    return said;
}

std::size_t longest_hex_run(std::string_view text) {
    std::size_t run = 0, longest = 0;
    for (const char ch : text) {
        run = std::isxdigit(static_cast<unsigned char>(ch)) ? run + 1 : 0;
        longest = std::max(longest, run);
    }
    return longest;
}

// The runner caps a run's commit (-MemCapGB); these lines say which stage holds it when a run is ended there.
void memory_line(std::string_view stage) {
    PROCESS_MEMORY_COUNTERS_EX m{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m)) return;
    std::printf("memory %.*s: commit %llu MB (peak %llu MB), working set %llu MB\n", static_cast<int>(stage.size()), stage.data(),
                static_cast<unsigned long long>(m.PrivateUsage >> 20), static_cast<unsigned long long>(m.PeakPagefileUsage >> 20),
                static_cast<unsigned long long>(m.WorkingSetSize >> 20));
}

std::string read_text(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void put_u32(std::vector<u8>& out, u32 v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i))); }
void put_u64(std::vector<u8>& out, u64 v) { for (int i = 0; i < 8; ++i) out.push_back(static_cast<u8>(v >> (8 * i))); }

constexpr u64 kStockId = 0x2b47aab238f60515ull;

// The P checks need a package with rows, not a level: a document with no component space or actor table never
// assembles, so the rows are sealed directly, under a real emitter's type and layout.
Result<Package> fixture_package() {
    const codecs::ResourceEmitter& emitter = codecs::level_info_emitter();
    const std::vector<u8>          bytes(64, 0xAB);
    BuilderState                   builder;
    builder.add(emitter.type, static_cast<ResourceNameHash>(0x50355061636B4649ull), emitter.layout, bytes);
    builder.add(emitter.type, static_cast<ResourceNameHash>(0x50355061636B4632ull), emitter.layout, bytes);
    return seal_package(builder);
}

// A screen and a script a map made itself are written beside its package. Until 5505fb822 only the rules files were
// handed to the Quest export, and both arrived empty.
void check_own_screen_and_script() {
    const std::vector<u8> screen(300, 0x5C), script_row(4, 0), rules(20, 0x7B);
    const u64 screen_type = canvas_resource_type(), script_type = script::kScriptResourceType,
              rules_type = static_cast<u64>(rad_hash(codecs::kJsonResourceType));
    Result<Package> package = fixture_package();
    if (!package.has_value()) return check(false, "OWN", "the fixture package seals");
    ui::BuiltMap built(std::move(package.value()), {});
    for (const Package::IndexEntry& e : built.package.index()) built.map.resources.push_back({static_cast<u64>(e.type), static_cast<u64>(e.name), {}});
    built.map.resources.push_back({screen_type, 0x51, screen});
    built.map.resources.push_back({script_type, 0x52, script_row});
    built.map.resources.push_back({rules_type, 0x53, rules});
    std::vector<quest::EmitRow> rows;
    for (const quest::MapRow& m : ui::rows_beside_package(built)) rows.push_back({m.type, m.name, {m.bytes.begin(), m.bytes.end()}});
    const std::size_t handed = rows.size();
    Result<std::vector<quest::emit::Unit>>    units = quest::emit::group_rows(std::move(rows));
    Result<std::vector<quest::EmitRow>> out = units.has_value() ? quest::emit::retype_units(std::move(units.value())) : Result<std::vector<quest::EmitRow>>(std::vector<quest::EmitRow>{});
    const auto carries = [&](u64 type, u64 name, const std::vector<u8>& bytes) {
        const std::optional<u64> android = quest::emit::android_type(type);
        return android && std::ranges::any_of(out.value(), [&](const quest::EmitRow& r) { return r.type == *android && r.name == name && r.bytes == bytes; });
    };
    check(handed == 3 && out.has_value() && carries(screen_type, 0x51, screen) && carries(script_type, 0x52, script_row) && carries(rules_type, 0x53, rules),
          "OWN", "a map's own screen, script and rules file reach the Quest rows with their content (" + std::to_string(handed) + " of 3 handed over)");
}

// Three stock rows in one frame of one part, and the record that closes it, as the Quest game's manifest has them.
std::vector<u8> stock_manifest_file(u64 shared_type, u64 shared_name) {
    dist::ManifestPayload p;
    p.variant = dist::ManifestVariant::Boot;
    p.manifest.package_count = 1;
    p.manifest.block_size = 0x80000;
    p.manifest.resources = {{0x1111, 0x1, 0, 0, 8, 16}, {0x2222, 0x2, 0, 8, 8, 16}, {shared_type, shared_name, 0, 16, 8, 16}};
    p.manifest.frames = {{0, 0, 40, 24}, {0, 40, 0, 0}};
    const std::vector<u8> payload = dist::write_manifest_payload(p);
    const std::vector<u8> frame = dist::zstd_raw_frame(payload);
    std::vector<u8> file{'Z', 'S', 'T', 'D'};
    put_u32(file, 16);
    put_u64(file, payload.size());
    put_u64(file, frame.size());
    file.insert(file.end(), frame.begin(), frame.end());
    return file;
}

constexpr const char* kJobMap = "qjob";
constexpr const char* kJobLevel = "mpl_arena_a";

struct JobRun {
    bool                     started = false;
    ui::TargetResult         pc, quest;
    std::vector<std::string> codes;   // every issue's code, and the start refusal's
    std::vector<std::string> issues;  // "code: message" of each of those
    std::vector<std::string> lines;
};

std::string joined(const std::vector<std::string>& codes) {
    std::string out;
    for (const std::string& c : codes) out += (out.empty() ? "" : ",") + c;
    return out.empty() ? std::string("none") : out;
}

bool has_code(const JobRun& run, std::string_view code) { return std::ranges::find(run.codes, code) != run.codes.end(); }

// The Export button's job, run to the end. poll() hands each update over once, so the target rows are kept as they come.
JobRun export_job(ui::EditorController& c, const fs::path& install, const fs::path& output, persist::ExportTargets targets,
                  const fs::path& quest_data, const fs::path& maps_root = {}, bool project_settings = false) {
    ui::JobRequest request;
    request.kind = ui::JobKind::Export;
    request.export_options.map_name = kJobMap;
    request.export_options.output = output;
    request.export_options.install_root = install;
    request.install_root = install;
    request.author = "quest_export_job_tests";
    request.copy_into_game = false;
    request.targets = targets;
    request.quest_data = quest_data;
    request.maps_root = maps_root;
    Status refused;
    if (project_settings) {   // the family cases: the project's host copy, through the shared request builder
        refused = ui::apply_project_export_settings(request, c.session().settings(), kJobMap, quest_data);
        request.targets = targets;
    }
    JobRun run;
    if (!refused.ok()) {
        for (const Diagnostic& d : refused.diagnostics()) {
            run.codes.push_back(d.code);
            run.issues.push_back(d.code + ": " + d.message);
        }
        return run;
    }
    std::unique_ptr<ui::PlayJob> job = ui::start_play_job(c, std::move(request), std::make_shared<ui::PlayMonitor>(), refused);
    for (const Diagnostic& d : refused.diagnostics()) {
        run.codes.push_back(d.code);
        run.issues.push_back(d.code + ": " + d.message);
        run.lines.push_back(d.message);
    }
    if (!job) return run;
    run.started = true;
    const auto drain = [&] {
        ui::JobUpdate update = job->poll();
        if (update.pc.status != ui::TargetStatus::NotAsked) run.pc = update.pc;
        if (update.quest.status != ui::TargetStatus::NotAsked) run.quest = update.quest;
        for (const ui::Issue& issue : update.issues) {
            run.codes.push_back(issue.code);
            run.issues.push_back(issue.code + ": " + issue.message);
        }
        for (const ui::JobLine& line : update.lines) run.lines.push_back(line.text);
    };
    while (!job->done()) {
        drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    drain();
    return run;
}

void print_lines(const JobRun& run) {
    for (const std::string& line : run.lines) std::printf("      %s\n", line.c_str());
}

void print_issues(const JobRun& run) {
    for (const std::string& issue : run.issues) std::printf("      issue %s\n", issue.c_str());
}

std::map<std::string, std::uintmax_t> tree_of(const fs::path& root) {
    std::map<std::string, std::uintmax_t> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code size_ec;
        const std::uintmax_t size = it->is_regular_file(size_ec) ? it->file_size(size_ec) : 0;
        files[path_utf8(it->path().lexically_relative(root))] = size;
    }
    return files;
}

std::vector<u8> file_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::size_t count_of(std::string_view text, std::string_view needle) {
    std::size_t n = 0;
    for (std::size_t at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + needle.size())) ++n;
    return n;
}

// J, F, M: the export job on an unedited stock level, against a stand-in install that carries a dummy echovr.exe.
// A stock level ships its own lighting, so the job runs without a BakeController; a blank map always bakes
// (bake_parts_for), which needs the GPU and the project's bake folder.
struct LevelPrint {
    std::size_t           actors{};
    u64                   names{};   // rad_hash of the sorted actor names, joined
    u64                   nodes{};   // rad_hash of the sorted actor nodeids: stock actors mostly have no name
    std::set<std::string> all;
};

LevelPrint level_print(const model::Document& doc) {
    LevelPrint p;
    std::set<u64> nodeids;
    for (const model::Actor& a : doc.actors) {
        p.all.insert(a.name);
        nodeids.insert(static_cast<u64>(a.nodeid));
    }
    std::string joined_nodes;
    for (u64 id : nodeids) joined_nodes += std::to_string(id) + ",";
    p.nodes = static_cast<u64>(rad_hash(joined_nodes));
    p.actors = doc.actors.size();
    std::string joined_names;
    for (const std::string& n : p.all) joined_names += n + "\n";
    p.names = static_cast<u64>(rad_hash(joined_names));
    return p;
}

std::string text_of(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::size_t ledger_rows_of_type(const fs::path& ledger, std::string_view type_name) {
    char type_hex[24];
    std::snprintf(type_hex, sizeof type_hex, "%016llx\t", static_cast<unsigned long long>(rad_hash(type_name)));
    std::ifstream in(ledger);
    std::size_t   count = 0;
    for (std::string line; std::getline(in, line);) count += line.starts_with(type_hex) ? 1 : 0;
    return count;
}

// The map's rules files (BuiltMap::rule_rows, written beside the package) are map-authored rows: a Both export ships
// them on Quest, so the Quest map's config redirect resolves and no QS.F15.RULES_PC_ONLY entry is left.
void run_rules_checks(ui::EditorController& c, const fs::path& scratch, const fs::path& install, const fs::path& quest_packages,
                      const fs::path& unedited_quest_dir) {
    std::error_code ec;
    ui::EditorSession&        session = c.session();
    const model::rules::Edits kept = session.rule_edits();
    session.set_rule_edits({{{model::rules::File::ArenaRules, "mercy_win_point_spread"}, "15"}});
    const fs::path out = scratch / "rules_out" / (std::string(kJobMap) + ".kfclvl");
    fs::create_directories(out.parent_path(), ec);
    const JobRun run = export_job(c, install, out, persist::ExportTargets{true, true}, quest_packages);
    session.set_rule_edits(kept);
    print_issues(run);
    const fs::path quest_dir = ui::quest_export_folder(out.parent_path(), kJobMap);
    check(run.pc.status == ui::TargetStatus::Written && run.quest.status == ui::TargetStatus::Written, "R0",
          "a Both export of the job map with an arena rule edit writes PC and Quest (" + joined(run.codes) + ")");
    const std::size_t json_rows = ledger_rows_of_type(quest_dir / "quest_ledger.tsv", codecs::kJsonResourceType);
    const std::size_t unedited_json_rows = ledger_rows_of_type(unedited_quest_dir / "quest_ledger.tsv", codecs::kJsonResourceType);
    check(json_rows > unedited_json_rows, "R1",
          "the Quest ledger lists the map's rules files: " + std::to_string(json_rows) + " CJsonResource rows, the unedited export " +
              std::to_string(unedited_json_rows));
    const std::string report = text_of(quest_dir / "quest_report.json");
    check(!report.empty() && report.find("QS.F15.RULES_PC_ONLY") == std::string::npos, "R2",
          "the Quest report has no QS.F15.RULES_PC_ONLY entry: the map's rules redirect resolves on Quest" +
              std::string(report.empty() ? " (no report)" : ""));
}

// QUEST-PARITY §3.10: a host family exports its copies for Quest too, each from its own stock level (cases A, B, C).
// The map is a copy of mpl_lobby_b_combat hosted by a custom mpl_lobby_b2, as a user makes one: a map opened from
// another level would bring that level's scripts into a family they never ran in.
void run_family_checks(ui::EditorController& c, const fs::path& scratch, const fs::path& corpus, const fs::path& install,
                       const fs::path& quest_packages) {
    std::error_code    ec;
    ui::EditorSession& session = c.session();
    memory_line("before the family map opens");
    const Status       opened = c.open_stock_level(corpus, "mpl_lobby_b_combat");
    check(opened.ok() && session.is_open(), "C0", "mpl_lobby_b_combat opens as the host family's map (" + first_code(opened) + ")");
    if (!opened.ok() || !session.is_open()) return;
    session.set_host("mpl_lobby_b2", "mpl_lobby_b_combat", "_custom");
    // C's Hide override: a top-level object the user duplicated, so it is named under this map and no copy of another
    // stock level holds it (mpl_lobby_b_combat has no named top-level actor of its own).
    // Duplicate as edit_wiring installs it in the editor.
    ui::EditOps ops;
    ops.duplicate = [&c](const model::Document& d, std::span<const ActorId> ids) {
        return persist::author_duplicate(d, ids, c.session().map_name(),
                                         [&c](const model::Actor& a) { return ui::copy_name_base(a, c.session().names()); });
    };
    c.set_edit_ops(std::move(ops));
    std::string hidden_name;
    std::string duplicate_refusal;
    decltype(model::Actor::nodeid) hidden_nodeid{};
    for (std::size_t i = 0; i < c.document().actors.size() && hidden_name.empty(); ++i) {
        const model::Actor& a = c.document().actors[i];
        if (a.parent || a.components.empty()) continue;
        std::set<decltype(model::Actor::nodeid)> before;
        for (const model::Actor& b : c.document().actors) before.insert(b.nodeid);
        const ActorId source[] = {a.id};
        const Status  duplicated = c.duplicate(source);
        if (!duplicated.ok()) {
            duplicate_refusal = first_code(duplicated);
            continue;
        }
        // A copy sits in the slot after its source, so it is found by its new nodeid, not by position.
        for (const model::Actor& copy : c.document().actors) {
            if (before.contains(copy.nodeid) || copy.parent || copy.name.empty()) continue;
            hidden_name = copy.name;
            hidden_nodeid = copy.nodeid;
            break;
        }
    }
    check(!hidden_name.empty(), "C0", "a duplicated top-level object gives the main map a named actor to hide (" +
                                        (hidden_name.empty() ? "duplicate: " + duplicate_refusal : hidden_name) + ")");
    if (hidden_name.empty()) return;
    model::QuestOverrides next = c.document().quest_overrides;
    next.actors.push_back({hidden_nodeid, model::QuestActorOverride::Kind::Hide, 0, 0});
    std::ranges::sort(next.actors, {}, [](const model::QuestActorOverride& o) { return std::pair(o.actor, o.kind); });
    check(c.submit_command(persist::author_set_quest_overrides(c.document(), std::move(next), "Hide on Quest"), "Hide on Quest").ok(), "C0",
          "the duplicated object is hidden on Quest (" + hidden_name + ")");
    std::map<std::string, LevelPrint> quest_prints, pc_prints;
    ui::set_export_level_observer([&](std::string_view half, const std::string& level, const model::Document& doc) {
        (half == "quest" ? quest_prints : pc_prints)[level] = level_print(doc);
        memory_line(std::string(half) + " level " + level);
    });

    const std::string quest_level = quest::quest_load_name(kJobMap, quest::QuestApk::Standard);
    const auto quest_file_of = [&](const fs::path& out) { return ui::quest_export_folder(out.parent_path(), kJobMap) / quest::quest_map_file_name(quest_level); };

    // C: Both. Each copy's Quest level is built from that copy's own document, not the main map's.
    const fs::path both = scratch / "family_both" / (std::string(kJobMap) + ".kfclvl");
    fs::create_directories(both.parent_path(), ec);
    memory_line("before the family Both export");
    const JobRun   both_run = export_job(c, install, both, persist::ExportTargets{true, true}, quest_packages, {}, true);
    memory_line("after the family Both export");
    check(both_run.pc.status == ui::TargetStatus::Written && both_run.quest.status == ui::TargetStatus::Written && pc_prints.size() >= 2, "C1",
          "a Both export of a host family writes PC and Quest and at least two copies (" + std::to_string(pc_prints.size()) + "; " +
              joined(both_run.codes) + ")");
    print_issues(both_run);
    if (both_run.quest.status != ui::TargetStatus::Written) print_lines(both_run);
    // The headset appends _lowspec to every level a region table or loader script asks for.
    if (const Result<quest::QuestMapContents> read = quest::read_quest_map_file(quest_file_of(both)); read.has_value()) {
        const u64   level_type = static_cast<u64>(rad_hash("CGameLevelResourceAndroid"));
        std::string missing;
        for (const auto& [level, print] : quest_prints) {
            const u64  loaded = static_cast<u64>(rad_hash(quest::quest_load_name(level, quest::QuestApk::Standard)));
            const bool held = std::ranges::any_of(read.value().adds.resources, [&](const dist::ResourceIndexEntry& r) {
                return r.type_hash == level_type && r.resource_hash == loaded;
            });
            if (!held) missing += " " + level;
        }
        check(missing.empty() && quest_prints.size() >= 3, "C10", "each of the family's " + std::to_string(quest_prints.size()) +
                                                                      " levels has a <name>_lowspec level row in the Quest map (missing:" + missing + ")");
    } else {
        check(false, "C10", "the family's Quest map reads back");
    }
    if (pc_prints.size() >= 2) {
        std::set<u64> copy_nodes;
        std::string   copy_sizes;
        for (const auto& [copy, pc] : pc_prints) {
            const auto quest_print = quest_prints.find(copy);
            check(quest_print != quest_prints.end() && quest_print->second.actors == pc.actors && quest_print->second.names == pc.names, "C2",
                  "the Quest level of " + copy + " is built from its own stock level: " + std::to_string(pc.actors) + " actors on PC, " +
                      (quest_print == quest_prints.end() ? std::string("no Quest level") : std::to_string(quest_print->second.actors) + " on Quest"));
            check(quest_print == quest_prints.end() || !quest_print->second.all.contains(hidden_name), "C3",
                  "the Quest level of " + copy + " holds no actor named like the hidden main-map actor " + hidden_name);
            copy_nodes.insert(pc.nodes);
            copy_sizes += (copy_sizes.empty() ? "" : ", ") + copy + ": " + std::to_string(pc.actors) + " actors, " +
                          std::to_string(pc.all.size()) + " distinct names";
        }
        // C2 holds each copy's Quest level to its PC level, so distinct PC actor sets mean distinct Quest levels too.
        check(copy_nodes.size() == pc_prints.size(), "C4",
              "the copies of different stock levels differ from each other on Quest and PC (" + copy_sizes + ")");
        const std::string family_report = text_of(quest_file_of(both).parent_path() / "quest_report.json");
        std::string       stand_in_line;
        if (const std::size_t at = family_report.find("mpl_lobby_b_combat, isn't on Quest"); at != std::string::npos) {
            const std::size_t begin = family_report.rfind('\n', at) + 1;   // npos + 1: the report's first line
            stand_in_line = family_report.substr(begin, family_report.find('\n', at) - begin);
        }
        check(stand_in_line.find("QS.F15.LEVEL_COUNTERPART") != std::string::npos ||
                  stand_in_line.find("QS.F15.CLONE_SOURCE_PC_ONLY") != std::string::npos,
              "C5", "the Quest report says what stands in for mpl_lobby_b_combat, which Quest does not ship (" +
                        (stand_in_line.empty() ? std::string("no entry") : stand_in_line) + ")");
        std::size_t main_levels = 0;
        for (const auto& [level, quest] : quest_prints) {
            if (pc_prints.contains(level)) continue;
            ++main_levels;
            check(!quest.all.contains(hidden_name), "C3", "the main Quest level " + level + " leaves out the hidden " + hidden_name);
        }
        check(main_levels == 1, "C3", "the Quest map holds one main level beside its copies (" + std::to_string(main_levels) + ")");
    }

    // A: Quest-only. The copies are still built and added to the Quest map.
    quest_prints.clear();
    pc_prints.clear();
    const fs::path quest_only = scratch / "family_quest_only" / (std::string(kJobMap) + ".kfclvl");
    fs::create_directories(quest_only.parent_path(), ec);
    const JobRun quest_run = export_job(c, install, quest_only, persist::ExportTargets{false, true}, quest_packages, {}, true);
    memory_line("after the family Quest-only export");
    const std::size_t copies = quest_prints.size() > 0 ? quest_prints.size() - 1 : 0;   // the main map is one of the levels
    check(quest_run.quest.status == ui::TargetStatus::Written && fs::is_regular_file(quest_file_of(quest_only), ec) && copies >= 2 &&
              !fs::exists(quest_only, ec),
          "A1", "a Quest-only export of a host family writes the Quest map with its copies' levels (" + std::to_string(copies) +
                    " copies) and no PC file (" + joined(quest_run.codes) + ")");
    if (quest_run.quest.status == ui::TargetStatus::Written)
        check(copies >= 2, "A1b", "the written Quest map holds its copies' levels beside the main level (" + std::to_string(copies) + " copies)");
    print_issues(quest_run);

    // B: one copy's PC file is held open; PC fails naming it, the Quest map is still written.
    quest_prints.clear();
    pc_prints.clear();
    const fs::path locked_dir = scratch / "family_locked";
    fs::create_directories(locked_dir, ec);
    const Result<ui::HostCopyPlan> plan = ui::host_copy_plan(session.settings(), kJobMap);
    const fs::path locked = locked_dir / ((plan.has_value() ? plan.value().host_copy : std::string("no_plan")) + ".kfclvl");
    (void)fs_bytes::write_all_bytes(locked, std::vector<u8>{0});
    const HANDLE   hold = CreateFileW(locked.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const fs::path locked_out = locked_dir / (std::string(kJobMap) + ".kfclvl");
    const JobRun   locked_run = export_job(c, install, locked_out, persist::ExportTargets{true, true}, quest_packages, {}, true);
    if (hold != INVALID_HANDLE_VALUE) CloseHandle(hold);
    memory_line("after the family locked-copy export");
    check(hold != INVALID_HANDLE_VALUE && has_code(locked_run, "PLAY.EXPORT_REPLACE") && locked_run.quest.status == ui::TargetStatus::Written &&
              fs::is_regular_file(quest_file_of(locked_out), ec),
          "B1", "a locked family copy fails PC with PLAY.EXPORT_REPLACE and the Quest map is still written (" + joined(locked_run.codes) + ")");
    if (has_code(locked_run, "PLAY.EXPORT_REPLACE"))
        check(locked_run.quest.status == ui::TargetStatus::Written && fs::is_regular_file(quest_file_of(locked_out), ec), "B1b",
              "after a copy's PLAY.EXPORT_REPLACE the export goes on and writes the Quest map");
    print_issues(locked_run);

    ui::set_export_level_observer({});
    session.set_host("", "");
}

// C6 (QUEST-AUDIT-R4 Q6-2): a map cloned from a level whose family Quest does not ship at all keeps its Quest map; only the
// clone source is left out, with a Dropped report entry. Against the real Quest roster, which ships no zz_ level.
void run_dropped_clone_source_checks(const fs::path& scratch, const fs::path& corpus, const fs::path& quest_packages) {
    const Result<std::shared_ptr<const quest::QuestExportContext>> ctx =
        quest::load_quest_export_context({quest_packages, corpus.parent_path(), ui::quest_export_cache_dir()});
    check(ctx.has_value(), "C6", std::string("the Quest data loads for the dropped-clone-source check (") +
                                     (ctx.has_value() || ctx.diagnostics().empty() ? "ok" : ctx.diagnostics().front().code.c_str()) + ")");
    if (!ctx.has_value()) return;
    const quest::QuestMapStock stock(*ctx.value());
    const std::string          no_family = "zz_qf2i_nofamily_arena";
    check(!stock.quest_level_name(no_family, quest::QuestApk::Standard) && !stock.quest_counterpart(no_family, quest::QuestApk::Standard),
          "C6", "Quest ships neither " + no_family + " nor a level of its family");

    const fs::path out = scratch / "dropped_clone_source" / "quest" / "qf2i_map_lowspec" / quest::quest_map_file_name("qf2i_map_lowspec");
    std::error_code ec;
    fs::create_directories(out.parent_path(), ec);
    Result<Package> one_level = fixture_package();
    check(one_level.has_value(), "C6", "a small level stands in for the map");
    if (!one_level.has_value()) return;
    std::vector<quest::QuestEmitOutput> levels;
    levels.push_back(quest::QuestEmitOutput{std::move(one_level.value()), {}, {}, {}});
    quest::QuestMapRequest request{out, {}, levels, {}, {}, ctx.value().get()};
    request.map.name = "qf2i_map";
    request.map.clone_source = no_family;
    dist::MapFile                       map;
    std::deque<std::vector<u8>>         renamed_rows;
    std::vector<quest::ConversionEntry> notes;
    const Status gathered = quest::gather_quest_map(request, stock, map, renamed_rows, &notes);
    const bool   dropped = notes.size() == 1 && notes[0].rule == "QS.F15.CLONE_SOURCE_PC_ONLY" && notes[0].step == quest::Step::Dropped &&
                         notes[0].original == no_family;
    std::string listed;
    for (const quest::ConversionEntry& e : notes) listed += (listed.empty() ? "" : ", ") + e.rule + " " + e.original;
    check(gathered.ok() && dropped && map.clone_source.empty(), "C6",
          "a clone source with no Quest family is left out with one Dropped entry, never refused (" + first_code(gathered) + "; " +
              (listed.empty() ? std::string("no entry") : listed) + "; clone source '" + map.clone_source + "')");
    if (!gathered.ok()) return;
    const Status wrote = dist::write_map_file(map, stock, quest::android_map_platform(), out);
    check(wrote.ok() && fs::file_size(out, ec) > 0, "C6", "the Quest map with no clone source is written (" + first_code(wrote) + ")");

    // C7 (QF2k, real names never hex): two family levels writing one key differently are refused, naming the row and
    // both levels.
    const codecs::ResourceEmitter&      emitter = codecs::level_info_emitter();
    const auto                          shared = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash("qf2k_shared_row")));
    std::vector<quest::QuestEmitOutput> family;
    for (const u8 fill : {u8{0xAB}, u8{0xCD}}) {
        BuilderState builder;
        builder.add(emitter.type, shared, emitter.layout, std::vector<u8>(64, fill));
        if (Result<Package> sealed = seal_package(builder); sealed.has_value())
            family.push_back(quest::QuestEmitOutput{std::move(sealed.value()), {}, {}, {}});
    }
    const std::vector<std::string> family_names{"qf2k_alpha_lowspec", "qf2k_beta_lowspec"};
    quest::QuestMapRequest         conflict{out, {}, family, {}, {}, ctx.value().get()};
    conflict.map.name = "qf2k_map";
    conflict.level_names = family_names;
    conflict.name_of = [&](u64 hash) { return hash == static_cast<u64>(shared) ? std::string("qf2k_shared_row") : std::string(); };
    const Status refused = quest::gather_quest_map(conflict, stock, map, renamed_rows, nullptr);
    std::string  said;
    for (const Diagnostic& d : refused.diagnostics()) said += d.message + " [" + d.subject + "] ";
    std::size_t hex_run = 0, longest_hex = 0;
    for (const char ch : said) {
        hex_run = std::isxdigit(static_cast<unsigned char>(ch)) ? hex_run + 1 : 0;
        longest_hex = std::max(longest_hex, hex_run);
    }
    check(family.size() == 2 && first_code(refused) == "QUEST.MAP.KEY_CONFLICT" && said.find("'qf2k_shared_row'") != std::string::npos &&
              said.find("qf2k_alpha_lowspec") != std::string::npos && said.find("qf2k_beta_lowspec") != std::string::npos && longest_hex < 8,
          "C7", "a family key conflict names the row and both levels, and no hash (" + first_code(refused) + ": " + said + ")");

    // C8 (QF2l, real names never hex): a row too large for a package part is named. Its 2 GiB is reserved address
    // space only: the size check refuses before any byte is read.
    constexpr std::size_t kHugeRow = 0x80000000ull;
    void* const huge = VirtualAlloc(nullptr, kHugeRow, MEM_RESERVE, PAGE_NOACCESS);
    const auto  huge_name = static_cast<u64>(rad_hash("qf2l_huge_row"));
    const dist::ShippedRow huge_row{static_cast<u64>(emitter.type), huge_name, std::span(static_cast<const u8*>(huge), huge ? kHugeRow : 0)};
    std::vector<dist::Member> huge_overlay;
    const Result<dist::BuiltPackage> too_large =
        quest::android_map_platform([&](u64 hash) { return hash == huge_name ? std::string("qf2l_huge_row") : std::string(); })
            .build_package(std::span(&huge_row, 1), huge_name, scratch, huge_overlay);
    const Status too_large_status = too_large.has_value() ? Status{} : Status(std::vector<Diagnostic>(too_large.diagnostics().begin(), too_large.diagnostics().end()));
    const std::string too_large_said = said_text(too_large_status);
    if (huge) VirtualFree(huge, 0, MEM_RELEASE);
    check(huge != nullptr && first_code(too_large_status) == "QUEST.MAP.TOO_LARGE" && too_large_said.find("'qf2l_huge_row'") != std::string::npos &&
              longest_hex_run(too_large_said) < 8,
          "C8", "a row too large for a part names the row, and no hash (" + first_code(too_large_status) + ": " + too_large_said + ")");

    // C9 (QF2l, real names never hex): with the Quest rows not loaded, the stock comparison names its row.
    const quest::QuestExportContext no_rows{};
    const auto                      unloaded_name = static_cast<u64>(rad_hash("qf2l_unloaded_row"));
    const quest::QuestMapStock      unloaded(no_rows, [&](u64 hash) { return hash == unloaded_name ? std::string("qf2l_unloaded_row") : std::string(); });
    const std::vector<u8>           some_bytes(16, 0x5A);
    const Result<bool>              compared = unloaded.same_bytes(static_cast<u64>(emitter.type), unloaded_name, some_bytes);
    const Status unloaded_status = compared.has_value() ? Status{} : Status(std::vector<Diagnostic>(compared.diagnostics().begin(), compared.diagnostics().end()));
    const std::string unloaded_said = said_text(unloaded_status);
    check(first_code(unloaded_status) == "QUEST.MAP.WRITE" && unloaded_said.find("'qf2l_unloaded_row'") != std::string::npos &&
              longest_hex_run(unloaded_said) < 8,
          "C9", "a stock row the unloaded Quest data cannot compare is named, and no hash (" + first_code(unloaded_status) + ": " + unloaded_said + ")");
}

void run_job_checks(const fs::path& scratch, const fs::path& corpus, const fs::path& roster, const fs::path& quest_packages, bool family_only) {
    std::error_code ec;
    const fs::path names = roster.parent_path().parent_path() / "recon/name_recovery/symbol_pool.txt";
    ui::EditorController c;
    ui::EditorSession&   session = c.session();
    (void)session.load_names(names);
    (void)session.add_level_roster(names.parent_path() / "level_names.json");
    session.set_corpus(corpus);
    const fs::path stand_in = scratch / "job_stock_fixture";
    check(echo::testing::fixture_stock_index(stand_in).has_value(), "J0", "a stand-in game install for the export");
    const fs::path install = stand_in / "install";
    (void)fs_bytes::write_all_bytes(install / "echovr.exe", std::vector<u8>{0});
    if (family_only) {
        if (quest_packages.empty()) check(false, "C0", "--family needs --quest <Quest packages>");
        else run_family_checks(c, scratch, corpus, install, quest_packages);
        return;
    }
    const Status made = c.open_stock_level(corpus, kJobLevel);
    check(made.ok() && session.is_open(), "J0", std::string(kJobLevel) + " opens as the job's map (" + first_code(made) + ")");
    if (!made.ok() || !session.is_open()) return;

    const fs::path no_quest_data = scratch / "no_quest_data";   // never created: the Quest half fails reading it
    const std::map<std::string, std::uintmax_t> install_before = tree_of(install);

    const fs::path pc_only = scratch / "pc_only" / (std::string(kJobMap) + ".kfclvl");
    fs::create_directories(pc_only.parent_path(), ec);
    const JobRun reference = export_job(c, install, pc_only, persist::ExportTargets{true, false}, {});
    const std::vector<u8> reference_bytes = file_bytes(pc_only);
    check(reference.pc.status == ui::TargetStatus::Written && !reference_bytes.empty(), "J0",
          "a PC-only export writes the reference PC file (" + joined(reference.codes) + ")");
    if (reference_bytes.empty()) print_lines(reference);

    // J1 (quest-output-into-install): an export folder inside the game install is refused
    // before the Quest half reads anything, and nothing under the install changes.
    const fs::path into_install = install / "maps" / (std::string(kJobMap) + ".kfclvl");
    const JobRun   aimed = export_job(c, install, into_install, persist::ExportTargets{false, true}, no_quest_data);
    check(aimed.quest.status == ui::TargetStatus::Failed && has_code(aimed, "QUEST.WRITE.INSIDE_QUEST_DATA") && tree_of(install) == install_before,
          "J1", "a Quest export aimed into the game install is refused and the install is unchanged (" + joined(aimed.codes) + ")");

    // J2: an export folder outside the install is not taken for the install; the Quest half goes on to read its data.
    // The mutant aims the job's pack into the install: the guard must be what refuses it.
    const fs::path outside = scratch / "outside" / (std::string(kJobMap) + ".kfclvl");
    fs::create_directories(outside.parent_path(), ec);
    const JobRun normal = export_job(c, install, outside, persist::ExportTargets{false, true}, no_quest_data);
    check(normal.started && !has_code(normal, "QUEST.WRITE.INSIDE_QUEST_DATA") && tree_of(install) == install_before,
          "J2", "a Quest export to a scratch folder is not refused as a write into the install, and the install is unchanged ("
                    + joined(normal.codes) + ")");

    // F (quest-failure-removes-pc): Both, with a Quest half that fails; the PC file stays, byte for byte.
    const fs::path both = scratch / "both_fail" / (std::string(kJobMap) + ".kfclvl");
    fs::create_directories(both.parent_path(), ec);
    const JobRun failed = export_job(c, install, both, persist::ExportTargets{true, true}, no_quest_data);
    check(failed.pc.status == ui::TargetStatus::Written && fs::is_regular_file(both, ec) && file_bytes(both) == reference_bytes,
          "F1", "a failed Quest half leaves the PC file written and byte-identical to the PC-only export (" + joined(failed.codes) + ")");
    const std::string quest_level = quest::quest_load_name(kJobMap, quest::QuestApk::Standard);
    const fs::path    failed_quest = ui::quest_export_folder(both.parent_path(), kJobMap) / quest::quest_map_file_name(quest_level);
    check(failed.quest.status == ui::TargetStatus::Failed && !fs::exists(failed_quest, ec) && !fs::exists(fs::path(failed_quest).concat(L".partial"), ec)
              && !fs::exists(failed_quest.parent_path() / quest::content_pack_file_name(kJobMap), ec),
          "F2", "the Quest row says Failed and no map file, pack or .partial is left");

    // M (maps-index-lists-quest): an export folder holding both outputs; the PC maps index lists only the PC map.
    if (quest_packages.empty()) {
        std::printf("SKIP M: needs --quest <Quest packages>\n");
        return;
    }
    const fs::path out = scratch / "both_out" / (std::string(kJobMap) + ".kfclvl");
    const fs::path quest_file = ui::quest_export_folder(out.parent_path(), kJobMap) / quest::quest_map_file_name(quest_level);
    fs::create_directories(out.parent_path(), ec);
    const JobRun written = export_job(c, install, out, persist::ExportTargets{true, true}, quest_packages);
    check(written.pc.status == ui::TargetStatus::Written && written.quest.status == ui::TargetStatus::Written && fs::is_regular_file(out, ec)
              && fs::is_regular_file(quest_file, ec) && written.quest.path == quest_file
              && fs::is_regular_file(quest_file.parent_path() / quest::content_pack_file_name(kJobMap), ec),
          "M0", "a Both export writes <out>\\<map>.kfclvl, <map>_lowspec.quest.kfclvl and the headset's content-<map>.zip ("
                    + joined(written.codes) + ")");
    if (written.quest.status != ui::TargetStatus::Written) print_lines(written);
    const auto unconverted = std::ranges::count_if(written.lines, [](const std::string& l) { return l.find(" was not converted: ") != std::string::npos; });
    check(unconverted == 0, "M0b", "an unedited stock level converts every texture; none falls back to the Quest default (" + std::to_string(unconverted) + " did)");
    const std::string page = text_of(quest_file.parent_path() / ui::kQuestReportFile);
    check(!page.empty() && longest_hex_run(page) < 8 && page.find("QS.") == std::string::npos && page.find("unnamed") == std::string::npos, "R3",
          "the report page of a stock level has real names only: no hash, no rule code, no \"unnamed\"");
    const std::string to_know = page.substr(0, page.find("## Normal"));
    std::size_t       lines = 0;
    for (std::size_t at = to_know.find("\n- "); at != std::string::npos; at = to_know.find("\n- ", at + 1)) ++lines;
    check(lines > 0 && lines <= 15, "R4", "an unedited stock level's report has at most 15 lines to read (" + std::to_string(lines) + ")");
    check(file_bytes(out) == reference_bytes, "M5", "the PC file of a Both export is byte-identical to the PC-only export");

    // M4 (quest-map-pc-level-name, quest-map-keeps-pc-row): the Quest package is its own: level <map>_lowspec, no PC row.
    if (Result<quest::QuestMapContents> read = quest::read_quest_map_file(quest_file); read.has_value()) {
        const std::vector<std::string> container = quest::verify_map_container(read.value());
        const u64  pc_level = static_cast<u64>(rad_hash(kJobMap));
        const bool pc_named = std::ranges::any_of(read.value().adds.resources, [&](const dist::ResourceIndexEntry& r) { return r.resource_hash == pc_level; });
        check(container.empty() && !pc_named && read.value().package == static_cast<u64>(rad_hash(quest_level)), "M4",
              "the Quest map file holds no PC row and no row under the PC level's name; its level is " + quest_level + " ("
                  + (container.empty() ? std::string(pc_named ? "a row keeps the PC level name" : "clean") : container.front()) + ")");
        // M6: no row anywhere in the package holds the PC level's hash (stock _lowspec twins hold it 0 times).
        Result<quest::QuestSource> stock = quest::QuestSource::open(quest_packages);
        if (stock.has_value()) {
            const auto stock_data = std::make_shared<const quest::QuestSource>(std::move(stock.value()));
            const auto contents = std::make_shared<const quest::QuestMapContents>(std::move(read.value()));
            const std::vector<std::string> own = quest::verify_map_own_level(*quest::map_file_source(stock_data, contents), *contents);
            check(own.empty(), "M6", "no row of the Quest package holds the PC level hash (" + (own.empty() ? std::string("clean") : own.front()) + ")");
        } else {
            check(false, "M6", "the Quest data opens");
        }
    } else {
        check(false, "M4", "the Quest map file reads back as a map file");
    }

    // M1: the whole output tree, the Quest file included, copied flat into a PC maps folder.
    const fs::path lroot = scratch / "lroot";
    fs::create_directories(lroot / "maps", ec);
    for (fs::recursive_directory_iterator it(out.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) fs::copy_file(it->path(), lroot / "maps" / it->path().filename(), fs::copy_options::overwrite_existing, ec);
    }
    const Status indexed = nevr::write_maps_index(lroot, {{std::string(kJobMap) + ".kfclvl", nevr::MapSource::Export}});
    const std::string index = read_text(lroot / std::wstring(nevr_layout::kMapsIndexFile));
    check(indexed.ok() && count_of(index, "\"file\": ") == 1 && index.find("\"maps/" + std::string(kJobMap) + ".kfclvl\"") != std::string::npos,
          "M1", "the PC maps index lists the PC map and nothing of the Quest output (" + std::to_string(count_of(index, "\"file\": "))
                    + " maps listed)");

    // M2 (quest-into-pc-maps): the PC file aimed into a PC maps folder; PC writes, Quest refuses and writes nothing there.
    const fs::path lroot_m2 = scratch / "lroot_m2";
    const fs::path in_maps = lroot_m2 / "maps" / (std::string(kJobMap) + ".kfclvl");
    fs::create_directories(in_maps.parent_path(), ec);
    const JobRun guarded = export_job(c, install, in_maps, persist::ExportTargets{true, true}, quest_packages, lroot_m2);
    check(guarded.pc.status == ui::TargetStatus::Written && guarded.quest.status == ui::TargetStatus::Failed
              && has_code(guarded, "QUEST.WRITE.INSIDE_PC_MAPS") && !fs::exists(ui::quest_export_folder(in_maps.parent_path(), kJobMap), ec),
          "M2", "a Both export into a PC maps folder writes PC and refuses Quest (" + joined(guarded.codes) + ")");

    // M3 (install-takes-quest-map): the install step never copies a Quest file into a maps folder.
    const Result<fs::path> installed = dist::install_map_files(std::span(&quest_file, 1), scratch / "m3_maps");
    check(!installed.has_value() && !installed.diagnostics().empty() && installed.diagnostics().front().code == "PLAY.INSTALL.QUEST_MAP",
          "M3", "install_map_files refuses the Quest map file (" + (installed.diagnostics().empty() ? std::string("none") : installed.diagnostics().front().code) + ")");
    // M2 (nothing is converted twice): exporting the unchanged level again encodes no texture;
    // every one comes from the persistent cache the first export filled.
    quest::QuestEncodeCache& cache = ui::quest_texture_cache();
    const std::size_t hits_before = cache.hits(), misses_before = cache.misses();
    const fs::path again = scratch / "again" / "maps" / (std::string(kJobMap) + ".kfclvl");
    fs::create_directories(again.parent_path(), ec);
    const auto again_start = std::chrono::steady_clock::now();
    const JobRun second = export_job(c, install, again, persist::ExportTargets{true, true}, quest_packages);
    const double again_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - again_start).count();
    const std::size_t hits = cache.hits() - hits_before, misses = cache.misses() - misses_before;
    char took[32];
    std::snprintf(took, sizeof took, "%.1f s", again_s);
    check(second.quest.status == ui::TargetStatus::Written && hits > 0 && misses == 0, "M2",
          "a second Both export of the unchanged level takes every Quest texture from the cache (" + std::to_string(hits) + " hits, "
              + std::to_string(misses) + " misses, " + took + ")");

    memory_line("before the rules checks");
    run_rules_checks(c, scratch, install, quest_packages, ui::quest_export_folder(out.parent_path(), kJobMap));
    run_dropped_clone_source_checks(scratch, corpus, quest_packages);
}

using QuestRows = std::map<std::pair<u64, u64>, std::vector<u8>>;

std::optional<QuestRows> quest_rows(const fs::path& quest_packages, const fs::path& quest_file) {
    const Result<quest::QuestMapContents>           map = quest::read_quest_map_file(quest_file);
    const Result<std::unique_ptr<quest::RowSource>> source = quest::open_map_file_source(quest_packages, quest_file);
    if (!map.has_value() || !source.has_value()) return std::nullopt;
    QuestRows rows;
    for (const dist::ResourceIndexEntry& e : map.value().adds.resources) {
        Result<std::vector<u8>> bytes = source.value()->read(e.type_hash, e.resource_hash);
        if (!bytes.has_value()) return std::nullopt;
        rows.emplace(std::pair(e.type_hash, e.resource_hash), std::move(bytes.value()));
    }
    return rows;
}

// The types that differ, each printed with its counts.
std::set<u64> print_differences(const QuestRows& before, const QuestRows& after) {
    struct Counts { std::size_t missing{}, added{}, changed{}; };
    std::map<u64, Counts> by_type;
    for (const auto& [key, bytes] : before) {
        const auto same = after.find(key);
        if (same == after.end()) ++by_type[key.first].missing;
        else if (same->second != bytes) ++by_type[key.first].changed;
    }
    for (const auto& [key, bytes] : after)
        if (!before.contains(key)) ++by_type[key.first].added;
    std::set<u64> types;
    for (const auto& [type, n] : by_type) {
        std::printf("      type %016llX: %zu missing, %zu new, %zu changed\n", static_cast<unsigned long long>(type), n.missing, n.added, n.changed);
        types.insert(type);
    }
    return types;
}

// How fixed scenery is drawn on Quest: what the merge joins and simplifies, and what follows from that.
bool is_scenery(u64 type) {
    static const std::set<u64> types = [] {
        std::set<u64> out;
        for (const char* name : {"CArchiveResourceAndroid", "CGInstancedModelResourceAndroid", "CGInstancedModelResourceAndroidGPU", "CGMaterialResourceAndroid",
                                 "CGStaticInstanceResourceAndroid", "CGStaticInstanceResourceAndroidGPU", "CGTextureResourceAndroid", "CGTextureResourceAndroidGPU",
                                 "CGTextureStreamingResourceAndroid", "CGVisibilityResourceAndroid", "CStaticInstanceModelCRAndroid", "RawTexturePackfileAndroid"})
            out.insert(static_cast<u64>(rad_hash(name)));
        return out;
    }();
    return types.contains(type);
}

// The triangles the report gives for the heaviest spot, after the merge.
std::optional<u32> heaviest_spot(const fs::path& quest_file) {
    const std::string report = read_text(quest_file.parent_path() / "quest_report.json");
    std::smatch       found;
    if (!std::regex_search(report, found, std::regex("triangles in the heaviest spot: [0-9]+ before, ([0-9]+) after"))) return std::nullopt;
    return static_cast<u32>(std::stoul(found[1].str()));
}

// An exported PC map opened again holds PC files only: its Quest export must not ask for a Quest level's originals.
// Without edits it gives the project's Quest file byte for byte. With edits, objects, places and scripts are the same,
// but the opened map no longer knows which zones the edit added, so the merge counts them all and may simplify other
// objects than the project's export did.
void run_reopened_checks(const fs::path& scratch, const fs::path& corpus, const fs::path& roster, const fs::path& quest_packages, const std::string& level) {
    const fs::path stand_in = scratch / "reopened_stock_fixture", install = stand_in / "install";
    check(echo::testing::fixture_stock_index(stand_in).has_value(), "RE0", "a stand-in game install for the export");
    (void)fs_bytes::write_all_bytes(install / "echovr.exe", std::vector<u8>{0});
    ui::EditorController c;
    ui::HeadlessOptions  sources;
    sources.corpus = corpus;
    sources.roster = roster;
    sources.symbol_pool = roster.parent_path().parent_path() / "recon/name_recovery/symbol_pool.txt";
    sources.level_names = sources.symbol_pool.parent_path() / "level_names.json";
    c.session().set_corpus(corpus);
    ui::load_headless_sources(c.session(), sources);

    const auto export_as = [&](const std::string& folder, bool with_pc) {
        const fs::path  pc = scratch / "reopened" / folder / (std::string(kJobMap) + ".kfclvl");
        std::error_code ec;
        fs::create_directories(pc.parent_path(), ec);
        const JobRun run = export_job(c, install, pc, persist::ExportTargets{with_pc, true}, quest_packages);
        const bool   written = run.quest.status == ui::TargetStatus::Written && (!with_pc || run.pc.status == ui::TargetStatus::Written);
        check(written, "RE1", folder + ": the Quest file is written (" + joined(run.codes) + ")");
        if (!written) print_issues(run);
        return std::pair(pc, run.quest.path);
    };
    const fs::path light_values = c.session().solved_lighting_dir();
    for (const std::string map : {"unedited", "edited"}) {
        const bool edited = map == "edited";
        // The editor's own light values add lamps to a level of the game, and that counts as an edit.
        c.session().set_solved_lighting_dir(edited ? light_values : fs::path());
        Status opened = c.open_stock_level(corpus, level);
        if (edited && opened.ok()) {
            // In the middle of the level: outside the game's own zones, a moved object has the project count every zone too.
            const model::Actor& actor = *std::ranges::min_element(c.document().actors, {}, [](const model::Actor& a) {
                const float from_middle = std::hypot(a.transform.pos.x, a.transform.pos.y, a.transform.pos.z);
                return from_middle == 0 ? std::numeric_limits<float>::max() : from_middle;   // at 0 stand the ones without a place
            });
            const std::array    ids{actor.id};
            std::array          to{actor.transform};
            to[0].pos.x += 1.0f;
            opened = c.move_actors(ids, to);
        }
        check(opened.ok(), "RE1", map + ": " + level + " opens (" + first_code(opened) + ")");
        if (!opened.ok()) return;
        const auto [exported, from_project] = export_as(map + "/project", true);
        const Status reopened = ui::open_map_file(c, exported, corpus);
        check(reopened.ok(), "RE1", map + ": the exported PC map opens (" + first_code(reopened) + ")");
        if (!reopened.ok()) return;
        const fs::path from_map = export_as(map + "/map_file", false).second;

        const std::optional<QuestRows> project = quest_rows(quest_packages, from_project), again = quest_rows(quest_packages, from_map);
        if (!project || !again || project->empty()) return check(false, "RE2", map + ": both Quest files read back");
        const std::set<u64> apart = print_differences(*project, *again);
        if (!edited) {
            check(apart.empty(), "RE2", "without edits the opened map's Quest file is the project's (" + std::to_string(project->size()) + " files)");
            continue;
        }
        check(std::ranges::all_of(apart, is_scenery), "RE2", "edited: objects, places, scripts and all else but the joined scenery are the project's");
        const std::optional<u32> before = heaviest_spot(from_project), after = heaviest_spot(from_map);
        check(before && after && *after <= std::max(*before, quest::MergeOptions{}.cell_triangle_target), "RE3",
              "edited: the heaviest spot stays within the project's or the merge's own target (" + std::to_string(before.value_or(0)) + ", "
                  + std::to_string(after.value_or(0)) + " triangles)");
    }

    const fs::path saved = scratch / "reopened" / "saved.emk2";
    Status         kept = c.save_project(saved);
    if (kept.ok()) kept = c.open_project(saved);
    check(kept.ok() && ui::is_map_file_stage(c.session().quest_stage()), "RE4",
          "saved as a project it still counts as a PC map's files (" + first_code(kept) + ")");
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // a run the runner ends keeps every line it printed
    if (argc < 2) {
        std::printf("usage: quest_export_job_tests <scratch> [--corpus <PC extract> --roster <tsv> [--quest <Quest packages> [--family]]]\n"
                    "       [--reopened <level of the game>]\n"
                    "       [--mutant backup-unconditional|replace-without-ack|stock-silent|zero-id|trust-backup-sha|\n"
                    "                 extended-manifest-only|quest-standin-silent|quest-texture-cache-off|\n"
                    "                 quest-output-into-install|quest-failure-removes-pc|maps-index-lists-quest|\n"
                    "                 quest-into-pc-maps|install-takes-quest-map]\n");
        return 2;
    }
    const fs::path scratch = fs::absolute(argv[1]);
    fs::path       corpus, roster, quest_packages;
    std::string    reopened;
    bool           family_only = false;   // the host family export: gigabytes and minutes, so never part of the other run
    for (int i = 2; i < argc; ++i) family_only = family_only || std::string_view(argv[i]) == "--family";
    for (int i = 2; i + 1 < argc; ++i) {
        const std::string a = argv[i], m = argv[i + 1];
        if (a == "--corpus") corpus = m;
        if (a == "--roster") roster = m;
        if (a == "--quest") quest_packages = m;
        if (a == "--reopened") reopened = m;
        if (a != "--mutant") continue;
        if (m == "quest-output-into-install" || m == "quest-failure-removes-pc" || m == "maps-index-lists-quest" || m == "quest-into-pc-maps" ||
            m == "install-takes-quest-map" || m == "quest-map-pc-level-name" || m == "quest-map-keeps-pc-row" || m == "quest-renames-pc-map" ||
            m == "quest-map-skips-self-words" || m == "quest-family-after-pc-return" || m == "pc-copy-failure-returns-early" ||
            m == "family-quest-main-snapshot" || m == "rules-rows-pc-only" || m == "quest-map-conflict-hex" ||
            m == "quest-map-too-large-hex" || m == "quest-pack-stock-hex" || m == "quest-map-unloaded-hex")
            perf::set_mutants(m);
        if (m == "replace-without-ack") quest::set_quest_pack_mutant(quest::QuestPackMutant::ReplaceWithoutAck);
        if (m == "stock-silent") quest::set_quest_pack_mutant(quest::QuestPackMutant::SilentStockSentence);
        if (m == "zero-id") quest::set_quest_pack_mutant(quest::QuestPackMutant::AcceptZeroId);
        if (m == "extended-manifest-only") quest::set_quest_pack_mutant(quest::QuestPackMutant::ExtendedManifestOnly);
        if (m == "quest-standin-silent" || m == "quest-texture-cache-off") perf::set_mutants(m);
    }
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch, {corpus, roster, quest_packages})) return 2;
    (void)fs_bytes::write_all_bytes(scratch / ".echoconstruct-scratch", {});

    check_own_screen_and_script();
    Result<Package> package = fixture_package();
    check(package.has_value() && !package.value().index().empty(), "setup", "a sealed two-row package stands in for the Quest rows");
    if (!package.has_value() || package.value().index().empty()) {
        for (const Diagnostic& d : package.diagnostics()) std::printf("  %s: %s\n", d.code.c_str(), d.message.c_str());
        return 1;
    }
    const auto& first = package.value().index().front();
    const u64   shared_type = static_cast<u64>(first.type), shared_name = static_cast<u64>(first.name);

    std::vector<quest::QuestEmitOutput> levels;
    levels.push_back(quest::QuestEmitOutput{std::move(package.value()), {}, {}, {}});
    levels[0].stock_replaced.push_back({{shared_type, shared_name}, {shared_type, shared_name}});
    const std::vector<u8> stock = stock_manifest_file(shared_type, shared_name);
    const fs::path        forbidden = scratch / "quest_data";
    fs::create_directories(forbidden, ec);
    const std::vector<fs::path> roots{forbidden};

    quest::QuestPackRequest request;
    request.out_file = scratch / "own.zip";
    request.pack_id = "p5_pack_fixture";
    request.version = "1";
    request.stock_manifest = stock;
    request.levels = levels;
    request.forbidden_roots = roots;
    request.stock_manifest_id = kStockId;

    // P1: the pack's layout and its manifest.
    const Status wrote = quest::write_quest_pack(request);
    const fs::path opened = scratch / "own";
    const Result<quest::ContentPack> own = quest::unpack_content_pack(request.out_file, opened);
    check(wrote.ok() && own.has_value() && own.value().files.size() == 2 && fs::is_regular_file(opened / quest::package_member(kStockId, 1), ec)
              && !fs::exists(fs::path(request.out_file).concat(L".partial"), ec),
          "P1", "the pack holds the manifest and part _1, and no .partial is left (" + first_code(wrote) + ")");
    std::vector<u8> ours;
    if (std::ifstream in(opened / quest::manifest_member(kStockId), std::ios::binary); in) ours.assign(std::istreambuf_iterator<char>(in), {});
    const Result<quest::ManifestFile>   unwrapped = quest::unwrap_manifest_file(ours);
    const Result<dist::ManifestPayload> decoded =
        unwrapped.has_value() ? dist::read_manifest_payload(unwrapped.value().payload, platform::Platform::Android)
                              : Result<dist::ManifestPayload>(std::vector<Diagnostic>{});
    const std::size_t want_rows = 3 + levels[0].package.index().size() - 1;
    bool repointed = false;
    if (decoded.has_value()) {
        for (const dist::ResourceIndexEntry& e : decoded.value().manifest.resources)
            if (e.type_hash == shared_type && e.resource_hash == shared_name) repointed = e.frame_index == 2;
    }
    check(decoded.has_value() && decoded.value().variant == dist::ManifestVariant::Boot && decoded.value().manifest.package_count == 2
              && decoded.value().manifest.resources.size() == want_rows && repointed && decoded.value().manifest.resources[0].frame_index == 0,
          "P1", "the manifest decodes as Android Boot with 2 parts, our rows appended once and the replaced stock row repointed ("
                    + std::to_string(decoded.has_value() ? decoded.value().manifest.resources.size() : 0) + " rows, want "
                    + std::to_string(want_rows) + ")");

    // P3: pack.json names the game manifest the pack was made from.
    const std::string stock_sha = dist::digest_hex(dist::Digest::Sha256, stock);
    check(own.has_value() && own.value().base_manifests == std::map<std::string, std::string>{{"2b47aab238f60515", stock_sha}}, "P3",
          "pack.json carries the sha256 of the game manifest it was made from");

    // P4: replacing a stock Quest level needs the Replace / Cancel answer.
    quest::QuestPackRequest replace = request;
    replace.out_file = scratch / "replace.zip";
    replace.replace_level = "mpl_arena_a_lowspec";
    const Status unasked = quest::write_quest_pack(replace);
    check(first_code(unasked) == "QUEST.PACK.REPLACE_NEEDS_ACK" && !fs::exists(replace.out_file, ec),
          "P4", "a pack that replaces a stock level without the answer is refused and writes nothing (" + first_code(unasked) + ")");
    replace.acknowledged = true;
    const Status asked = quest::write_quest_pack(replace);
    const Result<quest::ContentPack> replacing = quest::unpack_content_pack(replace.out_file, scratch / "replace");
    check(asked.ok() && replacing.has_value() && replacing.value().replaces_level == "mpl_arena_a_lowspec",
          "P4", "with the answer it is written and pack.json says what it replaces (" + first_code(asked) + ")");

    // P4b: the map's rows take the replaced level's name, so every table of that level is ours; without one it is refused.
    const codecs::ResourceEmitter& info = codecs::level_info_emitter();
    const u64 map_hash = static_cast<u64>(rad_hash("p4_map")), arena_hash = static_cast<u64>(rad_hash("mpl_arena_a_lowspec"));
    BuilderState builder;
    builder.add(info.type, static_cast<ResourceNameHash>(map_hash), info.layout, std::vector<u8>(64, 0xCD));
    Result<Package>                     map_rows = seal_package(builder);
    std::vector<quest::QuestEmitOutput> in_place;
    if (map_rows.has_value()) in_place.push_back(quest::QuestEmitOutput{std::move(map_rows.value()), {}, {}, {}});
    const std::vector<u8> arena_stock = stock_manifest_file(shared_type, arena_hash);
    replace.levels = in_place;
    replace.level_name = "p4_map";
    replace.stock_manifest = arena_stock;
    replace.out_file = scratch / "nothing.zip";
    const Status nothing = quest::write_quest_pack(replace);
    check(first_code(nothing) == "QUEST.PACK.REPLACES_NOTHING", "P4b", "replacing a level the Quest data does not have is refused (" + first_code(nothing) + ")");
    if (!in_place.empty()) in_place[0].stock_replaced.push_back({{shared_type, arena_hash}, {shared_type, map_hash}});
    replace.out_file = scratch / "in_place.zip";
    const Status    placed = quest::write_quest_pack(replace);
    std::vector<u8> placed_file;
    const Result<quest::ContentPack> placed_pack = quest::unpack_content_pack(replace.out_file, scratch / "in_place");
    if (std::ifstream in(scratch / "in_place" / quest::manifest_member(kStockId), std::ios::binary); placed_pack.has_value() && in) placed_file.assign(std::istreambuf_iterator<char>(in), {});
    const Result<quest::ManifestFile> placed_payload = quest::unwrap_manifest_file(placed_file);
    bool one_arena_row = false;
    if (placed_payload.has_value()) {
        const Result<dist::ManifestPayload> read = dist::read_manifest_payload(placed_payload.value().payload, platform::Platform::Android);
        one_arena_row = read.has_value() && read.value().manifest.resources.size() == 3 && read.value().manifest.resources[2].resource_hash == arena_hash
                     && read.value().manifest.resources[2].frame_index == 2;
    }
    check(placed.ok() && one_arena_row, "P4b", "the map's row takes the replaced level's name and its place in the manifest (" + first_code(placed) + ")");

    // P5: the sentence the card, the agent and the job log show.
    const std::string sentence = quest::quest_stock_replacement_message(std::string_view("mpl_arena_a_lowspec"), 12);
    check(sentence == "Replaces mpl_arena_a_lowspec on your headset.", "P5", "the stock replacement sentence names the level: \"" + sentence + "\"");
    check(quest::quest_stock_replacement_message(std::nullopt, 0).empty()
              && quest::quest_stock_replacement_message(std::nullopt, 1) == "1 stock row changes for every level.",
          "P5", "an own-name map with no stock rows gets no sentence; one with stock rows still gets the second sentence");

    // P6: never inside the Quest data, and never for an unknown stock manifest.
    quest::QuestPackRequest inside = request;
    inside.out_file = forbidden / "x.zip";
    const Status refused_inside = quest::write_quest_pack(inside);
    check(first_code(refused_inside) == "QUEST.WRITE.INSIDE_QUEST_DATA" && !fs::exists(inside.out_file, ec), "P6",
          "a pack aimed inside the Quest data is refused (" + first_code(refused_inside) + ")");
    quest::QuestPackRequest no_id = request;
    no_id.out_file = scratch / "noid.zip";
    no_id.stock_manifest_id = 0;
    const Status refused_id = quest::write_quest_pack(no_id);
    check(first_code(refused_id) == "QUEST.PACK.STOCK_MISMATCH" && !fs::exists(no_id.out_file, ec), "P6",
          "a pack with no stock manifest id is refused (" + first_code(refused_id) + ")");

    // P8: a level loads stock rows of every Quest manifest (mpl_arena_a's voice bank is not in the one the pack
    // extends); a row no manifest holds is still refused.
    constexpr quest::AssetKey kOtherManifestRow{0xD9952DD5B4F69AECull, 0x12220D7E7ADDFFD5ull};
    std::vector<quest::QuestEmitOutput> loads_other;
    if (Result<Package> p = fixture_package(); p.has_value()) loads_other.push_back(quest::QuestEmitOutput{std::move(p.value()), {}, {}, {}});
    if (!loads_other.empty()) {
        loads_other[0].stock_replaced = levels[0].stock_replaced;
        loads_other[0].quest_load_list.push_back(kOtherManifestRow);
    }
    quest::QuestPackRequest other = request;
    other.levels = loads_other;
    other.out_file = scratch / "unheld.zip";
    const Status unheld = quest::write_quest_pack(other);
    check(first_code(unheld) == "QUEST.PACK.STOCK_MISMATCH" && !fs::exists(other.out_file, ec), "P8",
          "a level loading a row no Quest manifest holds is refused (" + first_code(unheld) + ")");
    other.out_file = scratch / "held.zip";
    other.stock_holds = [&](u64 type, u64 name) { return quest::AssetKey{type, name} == kOtherManifestRow; };
    const Status held = quest::write_quest_pack(other);
    check(held.ok() && fs::is_regular_file(other.out_file, ec), "P8",
          "a level loading a row another Quest manifest holds is written (" + first_code(held) + ")");

    // P9 (QF2l, real names never hex): STOCK_MISMATCH names the stock row a level loads, and the stock manifest.
    quest::QuestPackRequest named_unheld = request;
    named_unheld.levels = loads_other;
    named_unheld.out_file = scratch / "named_unheld.zip";
    named_unheld.name_of = [&](u64 hash) { return hash == kOtherManifestRow.second ? std::string("qf2l_voice_bank") : std::string(); };
    const Status      unheld_named = quest::write_quest_pack(named_unheld);
    const std::string unheld_said = said_text(unheld_named);
    check(first_code(unheld_named) == "QUEST.PACK.STOCK_MISMATCH" && unheld_said.find("'qf2l_voice_bank'") != std::string::npos &&
              longest_hex_run(unheld_said) < 8,
          "P9", "an unheld stock row is named, and no hash (" + first_code(unheld_named) + ": " + unheld_said + ")");
    const std::vector<u8>   not_a_manifest{'n', 'o', 't', ' ', 'z', 's', 't', 'd'};
    quest::QuestPackRequest undecodable = request;
    undecodable.out_file = scratch / "undecodable.zip";
    undecodable.stock_manifest = not_a_manifest;
    undecodable.stock_manifest_name = "the Quest game's main manifest";
    const Status undecoded = quest::write_quest_pack(undecodable);
    const std::string undecoded_subject = undecoded.diagnostics().empty() ? std::string() : undecoded.diagnostics().front().subject;
    check(first_code(undecoded) == "QUEST.PACK.STOCK_MISMATCH" && undecoded_subject == "the Quest game's main manifest",
          "P9", "a stock manifest that does not decode is named, never by its id (" + first_code(undecoded) + ": " + said_text(undecoded) + ")");

    // P9: the headset loads every stock manifest, so a pack row keyed like a row of another manifest would put two rows
    // under one key; replacing such a row cannot work either, as the pack rewrites only the manifest it extends.
    std::vector<quest::QuestEmitOutput> shadows;
    if (Result<Package> p = fixture_package(); p.has_value()) shadows.push_back(quest::QuestEmitOutput{std::move(p.value()), {}, {}, {}});
    if (shadows.empty() || shadows[0].package.index().size() < 2) {
        check(false, "P9", "the fixture package has a second row");
    } else {
        const auto&           second = shadows[0].package.index()[1];
        const quest::AssetKey other_row{static_cast<u64>(second.type), static_cast<u64>(second.name)};
        shadows[0].stock_replaced = levels[0].stock_replaced;
        quest::QuestPackRequest shadow = request;
        shadow.levels = shadows;
        shadow.out_file = scratch / "shadow.zip";
        shadow.stock_holds = [&](u64 type, u64 name) { return quest::AssetKey{type, name} == other_row; };
        const Status shadowed = quest::write_quest_pack(shadow);
        check(first_code(shadowed) == "QUEST.PACK.KEY_CONFLICT" && !fs::exists(shadow.out_file, ec), "P9",
              "a pack row keyed like a row of another Quest manifest is refused (" + first_code(shadowed) + ")");
        shadows[0].stock_replaced.push_back({other_row, other_row});
        shadow.out_file = scratch / "replace_other.zip";
        const Status replaced_other = quest::write_quest_pack(shadow);
        check(first_code(replaced_other) == "QUEST.PACK.KEY_CONFLICT" && !fs::exists(shadow.out_file, ec), "P9b",
              "a level replacing a row of another Quest manifest is refused (" + first_code(replaced_other) + ")");
    }

    // S1: a texture the Quest half could not convert ships with the Quest default standing in, and says so by name.
    quest::ConversionReport standin_report;
    quest::ConversionEntry  unreadable;
    unreadable.step = quest::Step::Dropped;
    unreadable.rule = "QS.TEX.UNREADABLE";
    unreadable.family = "F7";
    unreadable.subject = "0x5354414E44494E31";
    unreadable.original = unreadable.subject;
    unreadable.reason = "BC7 block mode 9 is not a valid mode";
    unreadable.severity = Severity::Warning;
    for (const quest::FamilyType& t : quest::quest_family_types())
        if (!t.sidecar && t.name == "cgtextureresource") unreadable.type = t.win10;
    unreadable.name = 0x5354414E44494E31ull;
    const Status added = standin_report.add(unreadable);
    const std::vector<std::string> standin_lines = ui::quest_unconverted_texture_lines(standin_report);
    check(added.ok() && standin_lines.size() == 1 && standin_lines.front().find(unreadable.subject) != std::string::npos
              && standin_lines.front().find("Quest default texture stands in") != std::string::npos,
          "S1", "a Quest stand-in texture gets a warning line naming it (" + std::to_string(standin_lines.size()) + " lines"
                    + (standin_lines.empty() ? std::string() : ": " + standin_lines.front()) + ")");

    // P7: a row under a stock key that the emitter did not report as replaced would change stock silently.
    std::vector<quest::QuestEmitOutput> unmarked;
    Result<Package> again = fixture_package();
    if (again.has_value()) unmarked.push_back(quest::QuestEmitOutput{std::move(again.value()), {}, {}, {}});
    quest::QuestPackRequest silent = request;
    silent.out_file = scratch / "unmarked.zip";
    silent.levels = unmarked;
    const Status refused_silent = quest::write_quest_pack(silent);
    check(first_code(refused_silent) == "QUEST.PACK.KEY_CONFLICT" && !fs::exists(silent.out_file, ec), "P7",
          "a stock-keyed row not listed as replaced is refused (" + first_code(refused_silent) + ")");

    // P10: a script with exports of its own goes in only when the export made it from one of the Quest game's scripts.
    constexpr u64       kScriptName = 0x5343524950545F31ull;
    test_elf::Image     module;
    module.second_export = true;
    const u64                     script_type = platform::retype(script::kStreamingScriptType, platform::Platform::Android).value_or(0);
    const Result<std::vector<u8>> script_row = script::wrap_quest_script({}, test_elf::build(module), "test", script::QuestElfCheck::Header);
    std::vector<quest::QuestEmitOutput> scripted;
    BuilderState                        script_rows;
    if (script_row.has_value()) script_rows.add(static_cast<ResourceTypeHash>(script_type), static_cast<ResourceNameHash>(kScriptName), info.layout, script_row.value());
    if (Result<Package> p = seal_package(script_rows); p.has_value()) scripted.push_back(quest::QuestEmitOutput{std::move(p.value()), {}, {}, {}});
    quest::QuestPackRequest scripts = request;
    scripts.levels = scripted;
    scripts.out_file = scratch / "foreign_script.zip";
    const Status foreign = quest::write_quest_pack(scripts);
    const u64    from_game[]{kScriptName};
    scripts.out_file = scratch / "game_script.zip";
    scripts.game_scripts = from_game;
    const Status of_game = quest::write_quest_pack(scripts);
    check(first_code(foreign) == "SCR.BUILD.ELF_EXPORTS" && !fs::exists(scratch / "foreign_script.zip", ec) && of_game.ok(), "P10",
          "a script that exports more than setup_bindings is refused (" + first_code(foreign) + "), a changed copy of the game's own is not (" + first_code(of_game) + ")");

    // P11: a script given as a program goes in as scripts/<id>.ecsp and not as a library, a pack never holds both kinds, and
    // the checker names a step the Quest game lacks. The switch itself is off.
    const std::vector<u8> program{'E', 'C', 'S', 'P'};
    scripts.out_file = scratch / "program.zip";
    scripts.game_scripts = {};
    scripts.programs.emplace(kScriptName, program);
    const Status                     as_program = quest::write_quest_pack(scripts);
    const Result<quest::ContentPack> script_pack = quest::unpack_content_pack(scripts.out_file, scratch / "program");
    const bool only_program = script_pack.has_value() && script_pack.value().files.contains(quest::program_member(kScriptName))
                           && !script_pack.value().files.contains(quest::library_member(kScriptName));
    std::string both = script_pack.has_value() ? quest::content_pack_json(script_pack.value()) : std::string();
    if (const std::size_t at = both.find("    \"" + quest::program_member(kScriptName)); at != std::string::npos)
        both.insert(at, "    \"" + quest::library_member(kScriptName) + "\": {\"sha256\": \"" + std::string(64, 'a') + "\", \"size\": 4},\n");
    const Result<quest::ContentPack> mixed = quest::parse_content_pack(both);
    const std::string why_mixed = mixed.has_value() ? std::string("taken") : mixed.diagnostics().front().message;
    check(!quest::scripts_as_programs() && as_program.ok() && only_program && why_mixed.find("both") != std::string::npos
              && !quest::quest_program_refusal(program).empty(), "P11",
          "a script program goes in as a program only (" + first_code(as_program) + "), a pack with both kinds: " + why_mixed);

    if (!reopened.empty()) run_reopened_checks(scratch, corpus, roster, quest_packages, reopened);
    else if (!corpus.empty()) run_job_checks(scratch, corpus, roster, quest_packages, family_only);

    std::printf("%s: %d failed\n", g_failed ? "FAIL" : "PASS", g_failed);
    return g_failed ? 1 : 0;
}
