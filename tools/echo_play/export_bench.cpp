#include "batch.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <tuple>
#include <utility>

#include <echo/codecs/json_resource.hpp>
#include <echo/importers/carry.hpp>
#include <echo/document-model/game_rules.hpp>
#include <echo/persistence/project.hpp>
#include <ui/script_export.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/spec-registry/registry.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <ui/controller.hpp>
#include <ui/views.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_templates.hpp>
#include <ui/level_layers.hpp>
#include <ui/play_job.hpp>
#include <ui/session.hpp>
#include <ui/stock_lift_service.hpp>
#include <echo/codecs/cr_table.hpp>
#include <echo/distribution/level_family.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/scripting/graph.hpp>

#include "../../tests/stock_fixture.hpp"
#include "../../tests/scratch_guard.hpp"

namespace echo_play {
namespace {

using Clock = std::chrono::steady_clock;

std::filesystem::path sibling(const std::filesystem::path& out, const std::string& tag) {
    std::filesystem::path path = out;
    path.replace_filename(out.stem().string() + "." + tag + out.extension().string());
    return path;
}

// Writes the same MapFile twice; true if the two files are byte-identical.
bool write_twice(const echo::dist::MapFile& map, const echo::dist::StockIndex& stock, const std::filesystem::path& out, double seconds[2]) {
    const std::filesystem::path paths[2] = {out, sibling(out, "second")};
    for (int run = 0; run < 2; ++run) {
        const auto   started = Clock::now();
        echo::Status wrote = echo::dist::write_map_file(map, stock, paths[run]);
        seconds[run] = std::chrono::duration<double>(Clock::now() - started).count();
        for (const echo::Diagnostic& d : wrote.diagnostics()) std::printf("  %s %s\n", d.code.c_str(), d.message.c_str());
        if (!wrote.ok()) return false;
    }
    const auto a = echo::fs_bytes::read_all_bytes(paths[0]);
    const auto b = echo::fs_bytes::read_all_bytes(paths[1]);
    return a.has_value() && b.has_value() && a.value() == b.value();
}

}  // namespace

// Opens a stock level the way File > Open Level does and runs the Export button's path
// (export_session). Then every level file the corpus holds for that level -- what the export
// carries once carried files reach it -- goes through the same writer twice: the two files must be
// byte-identical, and the time is the writer's share of B9 at full size.
int run_export_bench(const std::filesystem::path& corpus_root, const std::string& level, const std::filesystem::path& out) {
    echo::ui::EditorSession session;
    // The editor's two name sources; without the recovered-level roster a level whose parent is
    // hash-only (dyson's) cannot be opened.
    const std::filesystem::path names = std::filesystem::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery";
    if (!session.load_names(names / "symbol_pool.txt").ok() || !session.add_level_roster(names / "level_names.json").ok()) {
        std::printf("NAMES-NOT-LOADED %s\n", names.string().c_str());
        return 1;
    }
    const auto opened_at = Clock::now();
    if (echo::Status opened = session.open_stock_level(corpus_root, level); !opened.ok()) {
        for (const echo::Diagnostic& d : opened.diagnostics()) std::printf("OPEN-REFUSED %s %s\n", d.code.c_str(), d.message.c_str());
        return 1;
    }
    std::printf("OPEN %s %.2f s\n", level.c_str(), std::chrono::duration<double>(Clock::now() - opened_at).count());

    const auto                          session_started = Clock::now();
    echo::Result<std::filesystem::path> exported =
        echo::ui::export_session(session, {level, sibling(out, "session")}, "echo_play export bench");
    const double session_time = std::chrono::duration<double>(Clock::now() - session_started).count();
    if (exported.has_value()) {
        std::printf("EXPORT-SESSION %s ok %.2f s -> %s\n", level.c_str(), session_time, exported.value().string().c_str());
    }
    for (const echo::Diagnostic& d : exported.diagnostics()) std::printf("EXPORT-SESSION %s %s\n", d.code.c_str(), d.message.c_str());

    std::vector<std::pair<echo::u64, std::vector<echo::u8>>> files;   // type hash, bytes
    std::error_code                                          ec;
    for (std::filesystem::directory_iterator it(corpus_root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::path file = it->path() / (level + ".bin");
        if (!std::filesystem::exists(file, ec)) continue;
        echo::Result<std::vector<echo::u8>> bytes = echo::fs_bytes::read_all_bytes(file);
        if (!bytes.has_value() || bytes.value().empty()) continue;
        // A folder is a type name ("CBVHResourceWin10") or, where the name is unknown, its hash.
        const std::string folder = it->path().filename().string();
        const echo::u64   type = folder.starts_with("0x") ? std::strtoull(folder.c_str() + 2, nullptr, 16)
                                                          : static_cast<echo::u64>(echo::rad_hash(folder));
        files.emplace_back(type, std::move(bytes.value()));
    }
    echo::dist::MapFile full;
    full.name = "emk2_bench";   // a custom name: the bench times the writer, not a replacement
    full.gametypes = {"Social_2.0"};
    std::size_t total = 0;
    for (const auto& [type, bytes] : files) {
        full.resources.push_back({type, static_cast<echo::u64>(echo::rad_hash(full.name)), bytes});
        total += bytes.size();
    }

    double     seconds[2]{};
    const echo::Result<echo::dist::StockIndex> stock = echo::testing::fixture_stock_index(out.parent_path() / "stock_fixture");
    if (!stock.has_value()) {
        std::printf("STOCK-FIXTURE-REFUSED %s\n", stock.diagnostics()[0].message.c_str());
        return 1;
    }
    const bool identical = write_twice(full, stock.value(), out, seconds);
    const auto written = echo::fs_bytes::read_all_bytes(out);
    std::printf("WRITER %s: %zu files, %zu bytes in, %zu bytes out, %.2f s then %.2f s, identical=%s sha256=%s\n", level.c_str(),
                files.size(), total, written.has_value() ? written.value().size() : 0, seconds[0], seconds[1],
                identical ? "yes" : "NO",
                written.has_value() ? echo::dist::digest_hex(echo::dist::Digest::Sha256, written.value()).c_str() : "-");
    const double median = (seconds[0] + seconds[1]) / 2;
    std::printf("BENCH B9 writer median=%.0fms budget=10000ms %s\n", 1000 * median, median <= 10.0 ? "PASS" : "FAIL");
    return identical && median <= 10.0 ? 0 : 1;
}

namespace {

// (type, name) -> FNV-1a of the bytes, to compare two exports row by row.
std::map<std::pair<echo::u64, echo::u64>, echo::u64> rows_of(const echo::dist::MapFile& map) {
    std::map<std::pair<echo::u64, echo::u64>, echo::u64> rows;
    for (const echo::dist::MapResource& r : map.resources) {
        echo::u64 h = 0xcbf29ce484222325ULL;
        for (echo::u8 b : r.bytes) h = (h ^ b) * 0x100000001b3ULL;
        rows[{r.type_hash, r.resource_hash}] = h;
    }
    return rows;
}

}  // namespace

int run_export_session_check_stand_in(const std::filesystem::path& corpus, const std::string& level, const std::filesystem::path& scratch) {
    namespace fs = std::filesystem;
    // The stand-in install ships the level's own stock rows, read straight from the corpus the way the
    // importer enumerates a level (every bucket holding <level>.bin), so no key comes from the exporter.
    const echo::u64                        level_hash = static_cast<echo::u64>(echo::rad_hash(level));
    const std::string                      hash_file = echo::dist::corpus_file_name(level_hash);
    std::vector<std::vector<echo::u8>>     bytes;
    std::vector<echo::dist::MountArtifact> rows;
    std::error_code                        ec;
    for (const fs::directory_entry& bucket : fs::directory_iterator(corpus, ec)) {
        if (!bucket.is_directory()) continue;
        fs::path file = bucket.path() / (level + ".bin");
        if (!fs::exists(file, ec)) file = bucket.path() / hash_file;
        if (!fs::exists(file, ec)) continue;
        const std::string bucket_name = bucket.path().filename().string();
        echo::u64         type = 0;
        if (bucket_name.starts_with("0x")) {
            std::from_chars(bucket_name.data() + 2, bucket_name.data() + bucket_name.size(), type, 16);
        } else {
            type = static_cast<echo::u64>(echo::rad_hash(bucket_name));
        }
        if (echo::dist::corpus_bucket_name(type) != bucket_name) {
            std::printf("STAND-IN-REFUSED the corpus bucket %s does not name a type hash\n", bucket_name.c_str());
            return 1;
        }
        echo::Result<std::vector<echo::u8>> read = echo::fs_bytes::read_all_bytes(file);
        if (!read.has_value()) {
            std::printf("STAND-IN-REFUSED cannot read %s\n", file.string().c_str());
            return 1;
        }
        bytes.push_back(std::move(read.value()));
        rows.push_back({type, level_hash, {}});
    }
    if (rows.empty()) {
        std::printf("STAND-IN-REFUSED no file of %s under %s\n", level.c_str(), corpus.string().c_str());
        return 1;
    }
    for (std::size_t i = 0; i < rows.size(); ++i) rows[i].bytes = bytes[i];
    std::printf("STAND-IN install ships %zu stock rows of %s\n", rows.size(), level.c_str());

    const fs::path dir = fs::path(scratch).concat("_stand_in");
    if (!echo::test::claim_scratch(dir, {corpus})) return 2;
    const echo::Result<echo::dist::StockIndex> stand_in = echo::testing::fixture_stock_index(dir, rows);
    if (!stand_in.has_value()) {
        for (const echo::Diagnostic& d : stand_in.diagnostics()) std::printf("REFUSED %s: %s %s\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
        return 1;
    }
    return run_export_session_check(corpus, level, scratch, dir / "install", false);
}

int run_export_as(const std::filesystem::path& corpus, const std::string& level, const std::string& map_name, const std::string& parent,
                  const std::filesystem::path& install, const std::filesystem::path& out_dir, const std::string& submode) {
    namespace fs = std::filesystem;
    const auto refused = [](std::string_view what, std::span<const echo::Diagnostic> diagnostics) {
        std::printf("EXPORT-AS-REFUSED %.*s\n", static_cast<int>(what.size()), what.data());
        for (const echo::Diagnostic& d : diagnostics) std::printf("  %s: %s %s\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
        return 1;
    };
    if (!echo::test::claim_scratch(out_dir, {corpus, install})) return 2;
    std::error_code ec;
    fs::create_directories(out_dir, ec);

    const fs::path          source = ECHO_SOURCE_DIR;
    echo::ui::EditorSession session;
    session.set_corpus(corpus);
    session.load_names(source / "recon" / "name_recovery" / "symbol_pool.txt");
    session.add_level_roster(source / "registry" / "level_roster.tsv");
    session.add_level_roster(source / "recon" / "name_recovery" / "level_names.json");
    if (!echo::kfclvl::is_valid_map_name(map_name)) {
        std::printf("EXPORT-AS-REFUSED '%s' is not a map name: use lowercase letters, digits and _, starting with a letter\n", map_name.c_str());
        return 1;
    }
    if (!submode.empty() && submode != echo::kfclvl::kSubmodePayload && submode != echo::kfclvl::kSubmodeCapturePoint) {
        std::printf("EXPORT-AS-REFUSED submode '%s' is not payload or capture_point\n", submode.c_str());
        return 1;
    }
    if (const echo::Status opened = session.open_stock_level(corpus, level); !opened.ok()) return refused("open " + level, opened.diagnostics());
    session.set_map_name(map_name);
    if (!parent.empty()) session.set_parent_level(parent);

    const echo::Result<echo::dist::StockIndex> stock = echo::dist::StockIndex::load(install, corpus);
    if (!stock.has_value()) return refused("stock index", stock.diagnostics());
    echo::ui::ExportOptions options;
    options.map_name = map_name;
    options.output = out_dir / (map_name + std::string(echo::kfclvl::kExtension));
    options.install_root = install;
    options.submode = submode;
    options.level_renames = echo::ui::stock_copy_renames(level, map_name);
    const echo::ui::ExportSnapshot snapshot = echo::ui::snapshot_for_export(session);
    const echo::Result<echo::ui::BuiltMap> built = echo::ui::build_map_file(snapshot, options, "echo_play");
    if (!built.has_value()) return refused("build " + map_name, built.diagnostics());
    if (const echo::Status wrote = echo::dist::write_map_file(built.value().map, stock.value(), options.output); !wrote.ok()) {
        return refused("write " + options.output.string(), wrote.diagnostics());
    }
    for (std::size_t i = 1; i < options.level_renames.size(); ++i) {
        const auto& [sub, copy] = options.level_renames[i];
        echo::ui::ExportOptions member;
        member.map_name = copy;
        member.output = out_dir / (copy + std::string(echo::kfclvl::kExtension));
        member.install_root = install;
        member.level_renames = options.level_renames;
        member.parent_outside_family = true;
        const echo::Result<echo::ui::BuiltMap> copied = echo::ui::build_family_copy(snapshot, sub, member, "echo_play");
        if (!copied.has_value()) return refused("build " + copy, copied.diagnostics());
        if (const echo::Status wrote = echo::dist::write_map_file(copied.value().map, stock.value(), member.output); !wrote.ok()) {
            return refused("write " + member.output.string(), wrote.diagnostics());
        }
        std::printf("EXPORT-AS-SUBLEVEL %s from %s under %s -> %s\n", copy.c_str(), sub.c_str(),
                    copied.value().map.parent.empty() ? "(root)" : copied.value().map.parent.c_str(), member.output.string().c_str());
    }
    for (const echo::Diagnostic& d : built.diagnostics()) {
        if (d.severity == echo::Severity::Warning) std::printf("  %s: %s\n", d.code.c_str(), d.message.c_str());
    }
    std::printf("EXPORT-AS %s from %s under %s, gametype %s, submode %s: %zu resources -> %s\n", map_name.c_str(), level.c_str(),
                built.value().map.parent.empty() ? "(root)" : built.value().map.parent.c_str(),
                built.value().map.gametypes.empty() ? "-" : built.value().map.gametypes.front().c_str(),
                built.value().map.submode.empty() ? "-" : built.value().map.submode.c_str(), built.value().map.resources.size(),
                options.output.string().c_str());
    return 0;
}

int run_export_edited(const std::filesystem::path& corpus, const std::string& recipe, const std::string& map_name,
                      const std::filesystem::path& game_folder, const std::filesystem::path& out_dir) {
    namespace fs = std::filesystem;
    const auto refused = [](std::string_view what, std::span<const echo::Diagnostic> diagnostics) {
        std::printf("EXPORT-EDITED-REFUSED %.*s\n", static_cast<int>(what.size()), what.data());
        for (const echo::Diagnostic& d : diagnostics) std::printf("  %s: %s %s\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
        return 1;
    };
    const auto print_issues = [](const echo::ui::EditorController& c) {
        for (const echo::model::ValidationIssue& i : c.validation().issues()) {
            if (i.severity != echo::Severity::Info) std::printf("  issue %s: %s\n", i.code.c_str(), i.message.c_str());
        }
    };
    const std::size_t colon = recipe.find(':');
    const std::string kind = recipe.substr(0, colon);
    const std::string subject = colon == std::string::npos ? std::string() : recipe.substr(colon + 1);
    if ((kind != "template" && kind != "blank" && kind != "no-static" && kind != "respawn" && kind != "copy" && kind != "red-fog" &&
         kind != "red-fog-template") || subject.empty()) {
        std::printf("EXPORT-EDITED-REFUSED the recipe is template:<key>, blank:<key>, respawn:<stock level>, copy:<stock level>, "
                    "red-fog:<stock level> or red-fog-template:<key>, not '%s'\n", recipe.c_str());
        return 2;
    }
    if (!echo::kfclvl::is_valid_map_name(map_name)) {
        std::printf("EXPORT-EDITED-REFUSED '%s' is not a map name: use lowercase letters, digits and _, starting with a letter\n", map_name.c_str());
        return 1;
    }
    const bool stand_in = game_folder == kStandInInstall;
    if (!echo::test::claim_scratch(out_dir, stand_in ? std::initializer_list<fs::path>{corpus} : std::initializer_list<fs::path>{corpus, game_folder})) {
        return 2;
    }
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    fs::path install = game_folder;
    if (stand_in) {
        echo::Result<fs::path> built = echo::testing::corpus_stand_in_install(out_dir / "stand_in", corpus);
        if (!built.has_value()) return refused("stand-in install", built.diagnostics());
        install = built.value();
    }

    const fs::path             source = ECHO_SOURCE_DIR;
    echo::ui::EditorController c;
    echo::ui::HeadlessOptions  sources;
    sources.corpus = corpus;
    sources.roster = source / "registry" / "level_roster.tsv";
    sources.symbol_pool = source / "recon" / "name_recovery" / "symbol_pool.txt";
    sources.level_names = source / "recon" / "name_recovery" / "level_names.json";
    c.session().set_corpus(corpus);
    echo::ui::load_headless_sources(c.session(), sources);
    echo::ui::EditOps ops;
    ops.remove = [](const echo::model::Document& d, std::span<const echo::ActorId> ids) { return echo::persist::author_delete(d, ids); };
    ops.add_template = [&c](const echo::model::Document& d, const echo::persist::ActorTemplate& copy, const echo::ui::Transform& at) {
        return echo::persist::author_add(d, copy, at, c.session().map_name());
    };
    ops.compound = [](std::vector<echo::persist::AuthoredCommand> parts, std::string label) {
        return echo::persist::author_compound(std::move(parts), std::move(label));
    };
    c.set_edit_ops(std::move(ops));

    // Dense red fog from 0 to 8 m, so an in-game frame shows at a glance whether the level's own fog applies.
    const auto set_red_fog = [&]() -> std::optional<int> {
        static constexpr std::pair<std::string_view, std::string_view> kRedFog[] = {
            {"fog.color", "1, 0, 0"},        {"fog.intensity", "4"},        {"fog.color_alpha", "1"},
            {"fog.start_depth", "0"},        {"fog.end_depth", "8"},        {"fog.start_height", "-1000"},
            {"fog.end_height", "1000"},      {"fog.start_color", "1, 1, 1"}, {"fog.start_color_alpha", "1"},
            {"fog.start_intensity", "1"},    {"fog.end_color", "1, 1, 1"},  {"fog.end_color_alpha", "1"},
            {"fog.end_intensity", "1"}};
        for (const auto& [label, text] : kRedFog) {
            const echo::model::Resource* look = c.look_resource();
            const auto* body = look == nullptr ? nullptr : std::get_if<echo::model::PostProcessBody>(&look->body);
            if (body == nullptr) return refused("red fog: the level has no look", {});
            const std::vector<echo::ui::InspectorRow> rows = echo::ui::inspect_look(body->raw);
            const auto row = std::ranges::find(rows, label, &echo::ui::InspectorRow::label);
            if (row == rows.end()) return refused("red fog: no look row " + std::string(label), {});
            const echo::Status set = c.commit_inspector_text(*row, text, echo::ActorId{}, -1);
            if (!set.ok()) return refused("red fog: " + std::string(label), set.diagnostics());
        }
        std::printf("EXPORT-EDITED red fog set on the look (%zu rows)\n", std::size(kRedFog));
        return std::nullopt;
    };
    if (kind == "template" || kind == "blank" || kind == "no-static" || kind == "red-fog-template") {
        const echo::Result<echo::ui::MapTemplate> shell = echo::ui::read_template(source / "data" / "templates" / (subject + ".tsv"));
        if (!shell.has_value()) return refused("template " + subject, shell.diagnostics());
        const echo::Status made = echo::ui::create_from_template(c, corpus, shell.value(), map_name, shell.value().parent);
        if (!c.session().is_open()) return refused("create from " + subject, made.diagnostics());
        if (kind == "red-fog-template")
            if (const std::optional<int> rc = set_red_fog()) return *rc;
        // As the New Map dialog makes a blank: backdrop None.
        if (kind == "blank" || kind == "no-static")
            if (const echo::Status none = c.set_backdrop_none(true); !none.ok()) return refused("backdrop None", none.diagnostics());
        if (kind == "no-static") {
            // Every static object the game lets go, as stock fission ships none: the goals and disc stay.
            const echo::CsNameHash static_instance = echo::codecs::system_of_type("CStaticInstanceModelCRWin10");
            std::vector<echo::ActorId> statics;
            for (const echo::model::Actor& a : c.document().actors) {
                const auto host = echo::persist::gameplay_host_status(c.document(), a);
                const bool is_static = std::ranges::any_of(a.components, [&](const echo::model::ComponentInstance& comp) {
                    return comp.system == static_instance;
                });
                if (is_static && !(host && host->required)) statics.push_back(a.id);
            }
            c.select(statics, echo::ui::SelectMode::Replace);
            if (const echo::Status deleted = c.delete_selected(); !deleted.ok() || statics.empty()) {
                return refused("delete the " + std::to_string(statics.size()) + " static objects", deleted.diagnostics());
            }
            std::printf("EXPORT-EDITED deleted %zu static objects\n", statics.size());
        }
    } else {
        if (const echo::Status opened = c.open_stock_level(corpus, subject); !opened.ok()) return refused("open " + subject, opened.diagnostics());
        c.session().set_map_name(map_name);
        if (kind == "red-fog")
            if (const std::optional<int> rc = set_red_fog()) return *rc;
        if (kind == "respawn") {
            std::vector<echo::ActorId> spawns;
            // mpl_arena_a's 10000 and 10100 are not team spawns and refuse to delete (VAL.SPAWN.DELETE).
            for (const echo::model::gameplay::Spawn& s : echo::model::gameplay::read_gameplay(c.document()).spawns) {
                if (s.id != 10000 && s.id != 10100) spawns.push_back(s.actor);
            }
            c.select(spawns, echo::ui::SelectMode::Replace);
            if (const echo::Status deleted = c.delete_selected(); !deleted.ok() || spawns.empty()) {
                return refused("delete the " + std::to_string(spawns.size()) + " spawn points", deleted.diagnostics());
            }
            const auto offer = std::ranges::find_if(c.validation().issues(), &echo::model::ValidationIssue::adds_spawns);
            if (offer == c.validation().issues().end()) {
                print_issues(c);
                std::printf("EXPORT-EDITED-REFUSED no issue offers Add spawn points after deleting all %zu spawn points\n", spawns.size());
                return 1;
            }
            std::printf("EXPORT-EDITED deleted %zu spawn points; %s: %s\n", spawns.size(), offer->code.c_str(), offer->message.c_str());
            const echo::Status fixed = c.add_missing_spawns(c.document().actors.front().transform.pos);
            for (const echo::Diagnostic& d : fixed.diagnostics()) std::printf("  add spawn points: %s: %s\n", d.code.c_str(), d.message.c_str());
            if (!fixed.ok()) return refused("Add spawn points", fixed.diagnostics());
            std::printf("EXPORT-EDITED Add spawn points left %zu spawn points\n", echo::model::gameplay::read_gameplay(c.document()).spawns.size());
        }
    }
    if (const echo::Status clean = c.refuse_on_validation_errors("Export"); !clean.ok()) {
        print_issues(c);
        return refused("validation", clean.diagnostics());
    }

    const echo::Result<echo::dist::StockIndex> stock = echo::dist::StockIndex::load(install, corpus);
    if (!stock.has_value()) return refused("stock index", stock.diagnostics());
    echo::ui::ExportOptions options;
    options.map_name = map_name;
    options.output = out_dir / (map_name + std::string(echo::kfclvl::kExtension));
    options.install_root = install;
    const echo::Result<echo::ui::BuiltMap> built =
        echo::ui::build_map_file(c.session(), options, "echo_play", echo::ui::script_provider(echo::ui::session_script_source(c.session(), c.session().graphs())));
    if (!built.has_value()) return refused("build " + map_name, built.diagnostics());
    if (const echo::Status wrote = echo::dist::write_map_file(built.value().map, stock.value(), options.output); !wrote.ok()) {
        return refused("write " + options.output.string(), wrote.diagnostics());
    }
    std::printf("EXPORT-EDITED %s from %s under %s, gametype %s: %zu resources -> %s\n", map_name.c_str(), recipe.c_str(),
                c.session().settings().parent_level_name.value_or("(root)").c_str(),
                built.value().map.gametypes.empty() ? "-" : built.value().map.gametypes.front().c_str(), built.value().map.resources.size(),
                options.output.string().c_str());
    return 0;
}

int run_export_session_check(const std::filesystem::path& corpus, const std::string& level, const std::filesystem::path& scratch,
                              const std::filesystem::path& install, bool force_replace_stock) {
    namespace fs = std::filesystem;
    int        failed = 0;
    const auto check = [&](bool ok, const std::string& what) {
        std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
        failed += !ok;
    };
    const auto print_refusal = [](std::span<const echo::Diagnostic> diagnostics) {
        for (const echo::Diagnostic& d : diagnostics) std::printf("       %s: %s %s\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
    };
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch, {corpus})) return 2;
    fs::create_directories(scratch, ec);
    std::printf("EXPORT-SESSION %s (corpus %s)\n", level.c_str(), corpus.string().c_str());

    const fs::path          source = ECHO_SOURCE_DIR;
    echo::ui::EditorSession session;
    session.set_corpus(corpus);
    session.load_names(source / "recon" / "name_recovery" / "symbol_pool.txt");
    session.add_level_roster(source / "registry" / "level_roster.tsv");
    session.add_level_roster(source / "recon" / "name_recovery" / "level_names.json");   // recovered names, e.g. mpl_combat_war_room
    const echo::Status opened = session.open_stock_level(corpus, level);
    check(opened.ok(), "opened the stock level " + level);
    if (!opened.ok()) {
        print_refusal(opened.diagnostics());
        return 1;
    }
    const echo::Result<echo::dist::StockIndex> stock = echo::dist::StockIndex::load(install, corpus);
    check(stock.has_value(), "loaded the stock index of " + install.string());
    if (!stock.has_value()) {
        print_refusal(stock.diagnostics());
        return 1;
    }
    const std::size_t files = session.stats().coverage.files_present;
    const std::size_t carried = session.carried().files.size();
    check(carried > 0, "the import carries " + std::to_string(carried) + " of " + std::to_string(files) + " files");

    // 1. Under a new name: an ADD map with every file, re-keyed, nothing left naming the stock level.
    const std::string clone = "emk2_clone_x";
    echo::ui::ExportOptions options;
    options.map_name = clone;
    options.output = scratch / (clone + ".kfclvl");
    options.install_root = install;
    echo::Result<echo::ui::BuiltMap> renamed = echo::ui::build_map_file(session, options, "echo_play");
    check(renamed.has_value(), "export under the new name " + clone + " is built");
    if (!renamed.has_value()) {
        print_refusal(renamed.diagnostics());
        return 1;
    }
    const echo::dist::MapFile& clone_map = renamed.value().map;
    const echo::u64            old_hash = static_cast<echo::u64>(echo::rad_hash(level));
    const echo::u64            new_hash = static_cast<echo::u64>(echo::rad_hash(clone));
    std::size_t hashes = 0, names = 0, keys = 0, new_keys = 0, adds = 0, new_hash_refs = 0;
    // A rename also ships rows no stock file is keyed by: re-keyed copies of scripts that name the level
    // (0b3c7e31), and for a combat level its own <map>_map_settings plus the CJsonConfigCR registering it (f8220be1).
    const echo::u64 json_type = static_cast<echo::u64>(echo::rad_hash(echo::codecs::kJsonResourceType));
    const echo::u64 config_type = static_cast<echo::u64>(echo::rad_hash(echo::codecs::kJsonConfigType));
    std::size_t level_files = 0, rename_rows = 0;
    for (const echo::dist::MapResource& r : clone_map.resources) {
        hashes += echo::importers::find_level_hash(r.bytes, old_hash).size();
        names += echo::importers::find_level_name(r.bytes, level).size();
        new_hash_refs += echo::importers::find_level_hash(r.bytes, new_hash).size();
        keys += r.resource_hash == old_hash;
        new_keys += r.resource_hash == new_hash;
        adds += !stock.value().contains(r.type_hash, r.resource_hash);
        if (r.resource_hash == new_hash && stock.value().contains(r.type_hash, old_hash)) {
            ++level_files;
        } else {
            rename_rows += r.type_hash == echo::script::kScriptResourceType || r.type_hash == json_type || r.type_hash == config_type;
        }
    }
    check(level_files == files && level_files + rename_rows == clone_map.resources.size(),
          "the clone holds " + std::to_string(level_files) + "/" + std::to_string(files) + " level files re-keyed, plus " +
              std::to_string(rename_rows) + " rows the rename adds (" + std::to_string(clone_map.resources.size()) + " rows)");
    check(adds == clone_map.resources.size(), "every row is an add");
    check(hashes == 0 && names == 0 && keys == 0,
          "0 stale references to " + level + ": hash in bytes " + std::to_string(hashes) + ", name in bytes " + std::to_string(names) +
              ", as a key " + std::to_string(keys));
    check(new_keys > 0 && new_hash_refs > 0, "re-keyed to the new name: " + std::to_string(new_keys) + " keys and " +
                                                std::to_string(new_hash_refs) + " embedded hashes are " + clone + "'s");
    const echo::Result<std::filesystem::path> written = echo::ui::export_session(session, options, "echo_play");
    check(written.has_value() && fs::file_size(options.output, ec) > 0, "export_session wrote " + options.output.string());
    if (!written.has_value()) print_refusal(written.diagnostics());

    // 2. Under its own name, then again after save, close and reopen: the same rows, carried files included.
    options.map_name.clear();
    options.output = scratch / (level + ".kfclvl");
    echo::Result<echo::ui::BuiltMap> before = echo::ui::build_map_file(session, options, "echo_play");
    check(before.has_value() && before.value().map.resources.size() == files &&
              stock.value().contains(before.value().map.resources.front().type_hash, before.value().map.resources.front().resource_hash),
          "export under its own name: every file, under the stock keys");
    if (!before.has_value()) {
        print_refusal(before.diagnostics());
        return 1;
    }
    auto before_rows = rows_of(before.value().map);

    // Format 2 (D2c R4): under its own stock name the file needs the acknowledgement.
    const echo::Result<std::filesystem::path> unacked = echo::ui::export_session(session, options, "echo_play");
    check(!unacked.has_value() && !unacked.diagnostics().empty() &&
              unacked.diagnostics()[0].code == echo::dist::export_codes::kReplacesStockNeedsAck,
          "export under the stock name without --force-replace-stock is refused (" +
              (unacked.diagnostics().empty() ? std::string("no diagnostic") : unacked.diagnostics()[0].message) + ")");
    options.force_replace_stock = force_replace_stock;
    const fs::path replacement_file = options.output;
    if (force_replace_stock) {
        // M7 ratchet: an unedited stock level re-exported as its own replacement ships no row, so the
        // export refuses it as changing nothing; any row it did ship is a re-serialisation delta.
        const echo::Result<std::filesystem::path> forced = echo::ui::export_session(session, options, "echo_play");
        const bool nothing_changed = !forced.has_value() && !forced.diagnostics().empty() &&
                                     forced.diagnostics()[0].code == echo::dist::export_codes::kNoChanges;
        if (forced.has_value()) {
            const echo::Result<std::string> manifest = echo::dist::read_map_manifest(replacement_file);
            if (manifest.has_value()) {
                (void)echo::fs_bytes::write_all_bytes(scratch / "replacement_manifest.json",
                                                      std::span(reinterpret_cast<const echo::u8*>(manifest.value().data()), manifest.value().size()));
            }
        }
        check(nothing_changed, "with --force-replace-stock, the unedited level ships 0 of " + std::to_string(files) +
                                   " rows (all equal stock, M7) and is refused as PLAY.EXPORT.NO_CHANGES");

        // An edited replacement: one rules value changed. Combat's map settings are the level's own file, so exactly
        // that file ships, as an override. Arena's rules file is global_mp's shared one (game_rules.cpp): the map ships
        // its own copy as an add, registered by a CJsonConfigCR row on a level actor, so the level's archive and
        // component space are the overrides.
        namespace rules = echo::model::rules;
        const bool combat = level.find("combat") != std::string::npos;
        session.set_rule_edits({{{combat ? rules::File::MapSettings : rules::File::ArenaRules,
                                  combat ? "capture_point|points_to_win" : "mercy_win_point_spread"},
                                 combat ? "100.0" : "15"}});
        options.gametype = combat ? "echo_combat" : "echo_arena";
        options.output = scratch / (level + ".edited.kfclvl");
        const echo::Result<std::filesystem::path> edited = echo::ui::export_session(session, options, "echo_play");
        if (!edited.has_value()) print_refusal(edited.diagnostics());
        const echo::Result<std::string> manifest = edited.has_value() ? echo::dist::read_map_manifest(options.output)
                                                                      : echo::Result<std::string>(std::vector<echo::Diagnostic>{});
        const std::string text = manifest.has_value() ? manifest.value() : std::string();
        const auto hex16 = [](std::string_view type_name) {
            char hex[24];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(echo::rad_hash(type_name)));
            return std::string(hex);
        };
        const std::multiset<std::string> wanted =
            combat ? std::multiset<std::string>{hex16(echo::codecs::kJsonResourceType)}
                   : std::multiset<std::string>{hex16(echo::registry::kArchiveType), hex16(echo::registry::kComponentSpaceType)};
        std::multiset<std::string> overridden;
        constexpr std::string_view kType = "{\"type\": \"";
        const std::size_t          list = text.find("\"overrides\": [");
        const std::size_t          list_end = list == std::string::npos ? list : text.find(']', list);
        for (std::size_t at = list == std::string::npos ? list : text.find(kType, list); at < list_end; at = text.find(kType, at + 1))
            overridden.insert(text.substr(at + kType.size(), 16));
        const std::size_t override_count = overridden.size();
        const bool warned = edited.has_value() && std::ranges::any_of(edited.diagnostics(), [](const echo::Diagnostic& d) {
                                return d.code == echo::dist::export_codes::kReplacesStock;
                            });
        check(edited.has_value() && text.find("\"replaces_stock\": true") != std::string::npos && overridden == wanted && warned,
              "edited replacement (" + std::string(combat ? "points to win 100" : "mercy lead 15") + "): replaces_stock true, " +
                  std::to_string(override_count) + " override(s) (want " + std::to_string(wanted.size()) +
                  (combat ? ": the map settings" : ": archive + component space") + "), PLAY.EXPORT.REPLACES_STOCK warning " +
                  (warned ? "shown" : "missing"));
        echo::Result<echo::ui::BuiltMap> edited_rows = echo::ui::build_map_file(session, options, "echo_play");
        if (edited_rows.has_value()) before_rows = rows_of(edited_rows.value().map);
        // The clone round trip below reopens the edited project, so its reference is the edited clone.
        echo::ui::ExportOptions clone_options = options;
        clone_options.map_name = clone;
        clone_options.output = scratch / (clone + ".kfclvl");
        clone_options.gametype.clear();
        const echo::Result<std::filesystem::path> edited_clone = echo::ui::export_session(session, clone_options, "echo_play");
        if (!edited_clone.has_value()) print_refusal(edited_clone.diagnostics());
        check(edited_clone.has_value(), "the edited clone exports");
    }

    const fs::path project = scratch / "reopen.emk2";
    check(session.save_project(project).ok(), "saved " + project.string());
    session.close();
    // A fresh session: nothing carries over but the saved project.
    // The shell installs the level roster at startup; opening a project validates its parent against it.
    const echo::Result<std::vector<echo::persist::RosterEntry>> roster = echo::persist::read_level_roster(source / "registry" / "level_roster.tsv");
    if (roster.has_value()) echo::persist::install_level_roster(roster.value());
    echo::ui::EditorSession reopened;
    reopened.set_corpus(corpus);
    reopened.load_names(source / "recon" / "name_recovery" / "symbol_pool.txt");
    reopened.add_level_roster(source / "registry" / "level_roster.tsv");
    reopened.add_level_roster(source / "recon" / "name_recovery" / "level_names.json");
    const echo::Status reopen = reopened.open_project(project);
    check(reopen.ok(), "reopened the project in a new session");
    if (!reopen.ok()) print_refusal(reopen.diagnostics());
    std::printf("  info the reopened session's carried set holds %zu files (the import report is not saved)\n",
                reopened.carried().files.size());
    echo::Result<echo::ui::BuiltMap> after = echo::ui::build_map_file(reopened, options, "echo_play");
    check(after.has_value(), "export after reopen is built");
    if (!after.has_value()) {
        print_refusal(after.diagnostics());
        return 1;
    }
    const auto  after_rows = rows_of(after.value().map);
    std::size_t same = 0;
    for (const auto& [key, hash] : before_rows) {
        const auto it = after_rows.find(key);
        same += it != after_rows.end() && it->second == hash;
    }
    check(after_rows.size() == before_rows.size() && same == before_rows.size(),
          "after reopen: " + std::to_string(after_rows.size()) + "/" + std::to_string(before_rows.size()) + " files, " + std::to_string(same) +
              " byte-identical to the export before the save");

    // Round trip: the files exported after save, close and reopen are byte-identical to the ones before.
    const auto same_file = [&](const fs::path& a, const fs::path& b) {
        const auto x = echo::fs_bytes::read_all_bytes(a);
        const auto y = echo::fs_bytes::read_all_bytes(b);
        return x.has_value() && y.has_value() && !x.value().empty() && x.value() == y.value();
    };
    if (force_replace_stock) {
        options.output = scratch / (level + ".edited.reopened.kfclvl");
        const echo::Result<std::filesystem::path> edited_again = echo::ui::export_session(reopened, options, "echo_play");
        if (!edited_again.has_value()) print_refusal(edited_again.diagnostics());
        check(edited_again.has_value() && same_file(scratch / (level + ".edited.kfclvl"), options.output),
              "edited replacement: export -> reopen -> export is byte-identical");
        options.gametype.clear();
    }
    options.map_name = clone;
    options.output = scratch / (clone + ".reopened.kfclvl");
    const echo::Result<std::filesystem::path> clone_again = echo::ui::export_session(reopened, options, "echo_play");
    if (!clone_again.has_value()) print_refusal(clone_again.diagnostics());
    check(clone_again.has_value() && same_file(scratch / (clone + ".kfclvl"), options.output), "clone: export -> reopen -> export is byte-identical");

    std::printf("EXPORT-SESSION %s (%d failed)\n", failed == 0 ? "PASS" : "FAIL", failed);
    return failed == 0 ? 0 : 1;
}

// D2c section 10.3 ratchet (M7 fidelity): every roster level, opened unedited and exported as its own
// replacement, ships no override. The rows re-serialisation still changes are listed in `deltas`
// (level, type, name, reason); a row missing from that file fails, and so does a listed row the
// export no longer produces, so the file can only shrink.
int run_export_ratchet(const std::filesystem::path& corpus, const std::filesystem::path& scratch, const std::filesystem::path& install,
                       const std::filesystem::path& deltas) {
    namespace fs = std::filesystem;
    using Row = std::tuple<std::string, std::string, std::string>;   // level, type, name (16 hex)
    int  failed = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
        failed += ok ? 0 : 1;
    };
    const fs::path source = ECHO_SOURCE_DIR;
    const auto     tab_cells = [](const std::string& line) {
        std::vector<std::string> cells;
        std::size_t              start = 0;
        for (std::size_t tab; (tab = line.find('\t', start)) != std::string::npos; start = tab + 1) cells.push_back(line.substr(start, tab - start));
        cells.push_back(line.substr(start));
        return cells;
    };
    const auto lines_of = [](const fs::path& file) {
        std::vector<std::string> lines;
        std::ifstream            in(file, std::ios::binary);
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty() && line.front() != '#') lines.push_back(std::move(line));
        }
        return lines;
    };
    std::vector<std::string> levels;
    for (const std::string& line : lines_of(source / "registry" / "level_roster.tsv")) {
        if (const auto cells = tab_cells(line); cells.size() >= 2) levels.push_back(cells[1]);
    }
    std::set<Row>                  expected;
    const std::vector<std::string> delta_lines = lines_of(deltas);
    check(fs::exists(deltas), "read " + deltas.string() + " (" + std::to_string(delta_lines.empty() ? 0 : delta_lines.size() - 1) + " rows)");
    for (std::size_t i = 1; i < delta_lines.size(); ++i) {   // the first line is the header
        if (const auto cells = tab_cells(delta_lines[i]); cells.size() >= 4) expected.insert({cells[0], cells[1], cells[2]});
    }
    std::printf("EXPORT-RATCHET %zu roster levels (corpus %s)\n", levels.size(), corpus.string().c_str());
    const echo::Result<std::vector<echo::persist::RosterEntry>> roster = echo::persist::read_level_roster(source / "registry" / "level_roster.tsv");
    if (roster.has_value()) echo::persist::install_level_roster(roster.value());

    std::set<Row>   produced;
    std::error_code ec;
    fs::create_directories(scratch, ec);
    for (const std::string& level : levels) {
        const auto              started = Clock::now();
        echo::ui::EditorSession session;
        session.set_corpus(corpus);
        session.load_names(source / "recon" / "name_recovery" / "symbol_pool.txt");
        session.add_level_roster(source / "registry" / "level_roster.tsv");
        session.add_level_roster(source / "recon" / "name_recovery" / "level_names.json");
        const echo::Status opened = session.open_stock_level(corpus, level);
        if (!opened.ok()) {
            check(false, level + ": does not open (" + (opened.diagnostics().empty() ? std::string() : opened.diagnostics()[0].code) + ")");
            continue;
        }
        echo::ui::ExportOptions options;
        options.output = scratch / (level + ".kfclvl");
        options.install_root = install;
        options.force_replace_stock = true;
        const echo::Result<fs::path> written = echo::ui::export_session(session, options, "echo_play");
        std::size_t                  rows = 0;
        if (written.has_value()) {
            const echo::Result<std::string> manifest = echo::dist::read_map_manifest(options.output);
            const std::string               text = manifest.has_value() ? manifest.value() : std::string();
            const std::size_t               list = text.find("\"overrides\": [");
            const std::size_t               list_end = list == std::string::npos ? list : text.find(']', list);
            constexpr std::string_view      kType = "{\"type\": \"", kName = "\"name\": \"";
            for (std::size_t at = list == std::string::npos ? list : text.find(kType, list); at < list_end; at = text.find(kType, at + 1)) {
                const std::size_t name = text.find(kName, at);
                produced.insert({level, text.substr(at + kType.size(), 16), text.substr(name + kName.size(), 16)});
                ++rows;
            }
            check(manifest.has_value(), level + ": the forced export reads back");
            fs::remove(options.output, ec);
        } else if (written.diagnostics().empty() || written.diagnostics()[0].code != echo::dist::export_codes::kNoChanges) {
            check(false, level + ": the forced export is refused: " +
                             (written.diagnostics().empty() ? std::string("no diagnostic")
                                                            : written.diagnostics()[0].code + " " + written.diagnostics()[0].message));
            continue;
        }
        std::printf("  info %-28s %zu override(s)  %.1f s\n", level.c_str(), rows, std::chrono::duration<double>(Clock::now() - started).count());
    }
    for (const Row& row : produced) {
        check(expected.contains(row), std::get<0>(row) + " " + std::get<1>(row) + "." + std::get<2>(row) +
                                          (expected.contains(row) ? " is a listed delta" : " is an override not listed in the deltas file"));
    }
    for (const Row& row : expected) {
        if (!produced.contains(row)) {
            check(false, std::get<0>(row) + " " + std::get<1>(row) + "." + std::get<2>(row) + " is listed but no longer produced; remove it");
        }
    }
    std::printf("EXPORT-RATCHET %s (%zu overrides, %d failed)\n", failed == 0 ? "PASS" : "FAIL", produced.size(), failed);
    return failed == 0 ? 0 : 1;
}

namespace {

// Name -> size and write time of every file in `dir`: what an export without --install must leave alone.
std::map<std::string, std::string> maps_listing(const std::filesystem::path& dir) {
    std::map<std::string, std::string> listing;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        std::error_code item;
        const auto size = entry.is_regular_file(item) ? entry.file_size(item) : 0;
        listing[entry.path().filename().string()] =
            std::to_string(size) + "@" + std::to_string(entry.last_write_time(item).time_since_epoch().count());
    }
    return listing;
}

// The scriptasset of every CScriptCR record `level` ships; empty for a level with no script table.
std::optional<std::set<echo::u64>> stock_script_assets(const std::filesystem::path& corpus, const std::string& level) {
    std::set<echo::u64> assets;
    const std::filesystem::path file = echo::importers::corpus_file(corpus, "CScriptCRWin10", level);
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return assets;
    const echo::CsNameHash                 system = echo::codecs::system_of_type("CScriptCRWin10");
    const echo::codecs::CrEmitter*         emitter = echo::codecs::cr_emitter_for_system(system);
    const std::optional<echo::FieldId>     asset_field = echo::codecs::record_field_id(system, "scriptasset");
    echo::Result<std::vector<echo::u8>>    bytes = echo::fs_bytes::read_all_bytes(file);
    if (emitter == nullptr || !asset_field || !bytes.has_value()) return std::nullopt;
    echo::Result<echo::codecs::CrTable> table = echo::codecs::decode_cr_table(*emitter, bytes.value());
    if (!table.has_value()) return std::nullopt;
    for (const echo::codecs::ComponentRecord& record : table.value().records) {
        for (const auto& [id, value] : record.fields) {
            if (id != *asset_field) continue;
            if (const auto* symbol = std::get_if<echo::Symbol64>(&value.v)) assets.insert(static_cast<echo::u64>(*symbol));
            else if (const auto* number = std::get_if<echo::u64>(&value.v)) assets.insert(*number);
        }
    }
    return assets;
}

// Every stock script `stock` runs that names another family level ships in `written` only as its rebuild: the lift
// is complete (the editor hands one back only for an identical recompile verdict), the rebuild ships under the copy's
// map-scoped graph id naming every other copy it renames, and the stock script itself is not shipped.
bool rebuilt_scripts_verified(const std::filesystem::path& corpus, const std::string& stock, const std::string& copy,
                              const std::filesystem::path& written, std::span<const std::pair<std::string, std::string>> renames) {
    const auto refused = [&](const std::string& why) {
        std::printf("EXPORT-HOST-COPY-REFUSED %s: %s\n", copy.c_str(), why.c_str());
        return false;
    };
    const std::optional<std::set<echo::u64>> assets = stock_script_assets(corpus, stock);
    if (!assets) return refused("the script table of " + stock + " cannot be read");
    echo::Result<std::map<std::string, std::vector<echo::u8>>> members = echo::dist::read_map_scripts(written);
    if (!members.has_value()) return refused("its scripts cannot be read: " + members.diagnostics().front().message);
    std::map<echo::u64, const std::vector<echo::u8>*> shipped;
    for (const auto& [member, dll] : members.value()) {
        const std::string_view hex = std::string_view(member).substr(echo::kfclvl::kOverlayScriptsDir.size(), 16);
        echo::u64 asset = 0;
        std::from_chars(hex.data(), hex.data() + hex.size(), asset, 16);
        shipped[asset] = &dll;
    }
    const echo::u64 stock_hash = static_cast<echo::u64>(echo::rad_hash(stock));
    for (const echo::u64 asset : *assets) {
        echo::Result<std::optional<echo::script::LevelScriptDll>> run = echo::script::level_script_dll(corpus, asset);
        if (!run.has_value()) return refused("stock script " + echo::script::hex64(asset) + " cannot be read");
        if (!run.value()) continue;
        const auto names_other = [&](const std::pair<std::string, std::string>& rename) {
            const echo::u64 level = static_cast<echo::u64>(echo::rad_hash(rename.first));
            return level != stock_hash && echo::ui::script_names_level(run.value()->dll, level);
        };
        if (std::ranges::none_of(renames, names_other)) continue;
        const echo::script::StockLift lift = echo::ui::lift_stock_script_now(corpus, asset);
        if (!lift.complete()) return refused(echo::script::hex64(asset) + " has no verified lift: " + lift.reason);
        const echo::u64 rebuilt = static_cast<echo::u64>(echo::keys::map_scoped(copy, echo::ui::family_loader_graph(asset)).value().hash);
        const auto found = shipped.find(rebuilt);
        if (found == shipped.end()) return refused("the rebuild " + echo::script::hex64(rebuilt) + " of " + echo::script::hex64(asset) + " is not shipped");
        if (shipped.contains(asset)) return refused("the stock script " + echo::script::hex64(asset) + " is shipped");
        std::string named;
        for (const auto& rename : renames) {
            if (!names_other(rename)) continue;
            if (!echo::ui::script_names_level(*found->second, static_cast<echo::u64>(echo::rad_hash(rename.second)))) {
                return refused("the rebuild of " + echo::script::hex64(asset) + " does not name " + rename.second);
            }
            named += " " + rename.second;
        }
        std::printf("EXPORT-HOST-COPY-SCRIPT %s ships %s, the verified rebuild of stock %s, naming%s\n", copy.c_str(),
                    echo::script::hex64(rebuilt).c_str(), echo::script::hex64(asset).c_str(), named.c_str());
    }
    return true;
}

}  // namespace

int run_export_host_copy(const std::filesystem::path& corpus, const std::string& host, const std::string& section,
                         const std::string& suffix, const std::filesystem::path& game_folder, const std::filesystem::path& out_dir,
                         bool copy_into_game) {
    namespace fs = std::filesystem;
    const auto refused = [](std::string_view what, std::span<const echo::Diagnostic> diagnostics) {
        std::printf("EXPORT-HOST-COPY-REFUSED %.*s\n", static_cast<int>(what.size()), what.data());
        for (const echo::Diagnostic& d : diagnostics) std::printf("  %s: %s %s\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
        return 1;
    };
    const bool stand_in = game_folder == kStandInInstall;
    if (stand_in && copy_into_game) {
        std::printf("EXPORT-HOST-COPY-REFUSED --install needs a game folder, not %s\n", kStandInInstall);
        return 2;
    }
    if (!echo::test::claim_scratch(out_dir, stand_in ? std::initializer_list<fs::path>{corpus} : std::initializer_list<fs::path>{corpus, game_folder})) {
        return 2;
    }
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    fs::path install = game_folder;
    if (stand_in) {
        echo::Result<fs::path> built = echo::testing::corpus_stand_in_install(out_dir / "stand_in", corpus);
        if (!built.has_value()) return refused("stand-in install", built.diagnostics());
        install = built.value();
    }

    const fs::path          source = ECHO_SOURCE_DIR;
    echo::ui::EditorSession session;
    session.set_corpus(corpus);
    session.load_names(source / "recon" / "name_recovery" / "symbol_pool.txt");
    session.add_level_roster(source / "registry" / "level_roster.tsv");
    session.add_level_roster(source / "recon" / "name_recovery" / "level_names.json");
    const std::string map_name = section + suffix;
    if (!echo::kfclvl::is_valid_map_name(map_name)) {
        std::printf("EXPORT-HOST-COPY-REFUSED '%s' is not a map name\n", map_name.c_str());
        return 1;
    }
    if (const echo::Status opened = session.open_stock_level(corpus, section); !opened.ok()) return refused("open " + section, opened.diagnostics());
    session.set_map_name(map_name);
    session.set_host(host, section, suffix);
    echo::Result<echo::ui::HostCopyPlan> plan = echo::ui::host_copy_plan(session.settings(), map_name);
    if (!plan.has_value()) return refused("plan " + map_name, plan.diagnostics());

    echo::ui::JobRequest request;
    request.kind = echo::ui::JobKind::Export;
    request.gametype = std::string(echo::dist::host_gametype(static_cast<echo::u64>(echo::rad_hash(host))));
    request.export_options = {map_name, out_dir / (map_name + std::string(echo::kfclvl::kExtension)), request.gametype};
    request.export_options.install_root = install;
    request.export_options.level_renames = plan.value().renames;
    request.install_root = install;
    request.copy_into_game = copy_into_game;
    request.author = "echo_play";
    request.host_copy = plan.value();
    const fs::path maps = echo::dist::maps_folder(install);
    const std::map<std::string, std::string> maps_before = maps_listing(maps);
    echo::ui::PlayJob job(echo::ui::snapshot_for_export(session), std::move(request), std::make_shared<echo::ui::PlayMonitor>());
    std::vector<echo::Diagnostic> issues;
    const auto drain = [&] {
        const echo::ui::JobUpdate update = job.poll();
        for (const echo::ui::JobLine& line : update.lines) std::printf("  %.*s: %s\n", static_cast<int>(line.source.size()), line.source.data(), line.text.c_str());
        for (const echo::ui::Issue& issue : update.issues) issues.push_back({issue.severity, issue.code, issue.message, {}, {}});
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(20);
    while (job.stage() != echo::ui::JobStage::Finished && job.stage() != echo::ui::JobStage::Failed && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        drain();
    }
    drain();
    if (job.stage() != echo::ui::JobStage::Finished) return refused("export " + map_name, issues);
    if (!copy_into_game && maps_listing(maps) != maps_before) {
        std::printf("EXPORT-HOST-COPY-REFUSED nevr's maps folder %s changed although --install was not given\n", maps.string().c_str());
        return 1;
    }
    std::vector<std::pair<std::string, std::string>> members{{section, map_name}, {plan.value().host, plan.value().host_copy}};
    members.insert(members.end(), plan.value().siblings.begin(), plan.value().siblings.end());
    for (const auto& [stock, copy] : members) {
        const fs::path written = out_dir / (copy + std::string(echo::kfclvl::kExtension));
        if (!fs::exists(written)) {
            std::printf("EXPORT-HOST-COPY-REFUSED %s was not written\n", written.string().c_str());
            return 1;
        }
        std::printf("EXPORT-HOST-COPY %s from %s -> %s\n", copy.c_str(), stock.c_str(), written.string().c_str());
        if (!rebuilt_scripts_verified(corpus, stock, copy, written, plan.value().renames)) return 1;
    }
    std::printf("EXPORT-HOST-COPY play -level %s -gametype %s\n", plan.value().host_copy.c_str(),
                std::string(echo::dist::host_gametype(static_cast<echo::u64>(echo::rad_hash(host)))).c_str());
    return 0;
}

int run_host_copy_census(const std::filesystem::path& corpus, const std::filesystem::path& out_tsv) {
    namespace fs = std::filesystem;
    using echo::model::gameplay::Mode;
    const fs::path roles_path = fs::path(ECHO_SOURCE_DIR) / "registry" / "level_session_roles.tsv";
    std::ifstream  roles(roles_path);
    if (!roles) {
        std::printf("HOST-COPY-CENSUS-REFUSED cannot read %s\n", roles_path.string().c_str());
        return 1;
    }
    struct Row {
        std::string level, role;
        echo::u64   parent{};
    };
    std::vector<Row>                 rows;
    std::map<echo::u64, std::string> name_of;
    for (std::string line; std::getline(roles, line);) {
        if (line.empty() || line.front() == '#' || line.starts_with("level_hash")) continue;
        std::array<std::string, 4> cols;   // level_hash, name, role, parent_hash
        std::size_t                at = 0;
        for (std::string& col : cols) {
            const std::size_t tab = line.find('\t', at);
            col = line.substr(at, tab == std::string::npos ? std::string::npos : tab - at);
            at = tab == std::string::npos ? line.size() : tab + 1;
        }
        echo::u64 hash = 0;
        echo::u64 parent = 0;
        std::from_chars(cols[0].data(), cols[0].data() + cols[0].size(), hash, 16);
        std::from_chars(cols[3].data(), cols[3].data() + cols[3].size(), parent, 16);
        name_of[hash] = cols[1];
        rows.push_back({cols[1], cols[2], parent});
    }
    std::ofstream out(out_tsv, std::ios::binary);
    if (!out) {
        std::printf("HOST-COPY-CENSUS-REFUSED cannot write %s\n", out_tsv.string().c_str());
        return 1;
    }
    const auto append = [](std::string& list, std::string_view item, std::string_view sep) {
        if (!list.empty()) list += sep;
        list += item;
    };
    out << "level\trole\tmode\tobjectives\tsub_levels\tcopy\tlevel_naming_scripts\n";
    std::size_t hosts = 0;
    std::size_t refused_hosts = 0;
    for (const Row& row : rows) {
        const auto                parent = name_of.find(row.parent);
        const std::optional<Mode> mode = echo::ui::stock_family_mode(row.level, parent == name_of.end() ? std::string() : parent->second);
        const char* mode_text = !mode ? "-" : *mode == Mode::Arena ? "arena" : *mode == Mode::Combat ? "combat" : "social";
        std::string objectives;
        for (const auto& [type, label] : {std::pair{"CR15NetCaptureVolumeCRWin10", "capture_point"}, std::pair{"CR15NetPayloadCRWin10", "payload"}}) {
            std::error_code ec;
            if (fs::exists(echo::importers::corpus_file(corpus, type, row.level), ec)) append(objectives, label, ",");
        }
        const echo::Result<echo::dist::LevelFamily> family = echo::dist::level_family(static_cast<echo::u64>(echo::rad_hash(row.level)));
        std::string                                 sub_levels;
        if (family.has_value()) {
            for (echo::u64 child : family.value().children) append(sub_levels, name_of[child], ",");
        }
        std::string verdict;
        std::string scripts;
        if (row.role == "sublevel" && family.has_value() && family.value().host) {
            verdict = "copied with its host " + name_of[*family.value().host];
        } else if (sub_levels.empty()) {
            verdict = row.role == "play" ? "plain copy (no sub-levels to rename)" : "not a play level";
        } else {
            ++hosts;
            const echo::Result<std::vector<echo::ui::HostCopyScript>> named = echo::ui::host_copy_scripts(corpus, row.level);
            if (named.has_value()) {
                for (const echo::ui::HostCopyScript& s : named.value()) {
                    const echo::script::StockLift lift = echo::ui::lift_stock_script_now(corpus, s.asset);
                    const std::string state = lift.complete() ? "verified" : lift.reason.substr(0, lift.reason.find('\n'));
                    append(scripts, echo::script::hex64(s.asset) + " (run by " + s.runner + ", names " + s.names + "): " + state, "; ");
                }
            }
            const std::optional<echo::Diagnostic> refused = echo::ui::host_copy_script_refusal(corpus, row.level);
            verdict = refused ? "refused " + refused->code + ": " + refused->message.substr(0, refused->message.find('\n')) : "works";
            if (refused) ++refused_hosts;
        }
        out << row.level << '\t' << row.role << '\t' << mode_text << '\t' << (objectives.empty() ? "-" : objectives) << '\t'
            << (sub_levels.empty() ? "-" : sub_levels) << '\t' << verdict << '\t' << (scripts.empty() ? "-" : scripts) << '\n';
        std::printf("HOST-COPY-CENSUS %s (%s, %s): %s\n", row.level.c_str(), mode_text, objectives.empty() ? "-" : objectives.c_str(), verdict.c_str());
    }
    std::printf("HOST-COPY-CENSUS %zu levels, %zu hosts, %zu refused -> %s\n", rows.size(), hosts, refused_hosts, out_tsv.string().c_str());
    return refused_hosts == 0 ? 0 : 1;
}

}  // namespace echo_play
