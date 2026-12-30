// project_export_tests <corpus> <level_names.json> <scratch> [--quest <Quest packages>] ([--ours] [--refused] <project.emk2>)...
//
// --ours: we made the next project ourselves, so the question about scripts by somebody else is answered with yes for it,
// in <scratch>/app_data. Without it such a project is refused, as in the editor.
// --quest: the next projects are exported for Quest too.
// --refused: the wire after an On Event of the Arena's disc script is cut first, which no program can hold: there is no
// PC map then, the message names the script, and the Quest map is made all the same. Needs --quest and an Arena map.
//
// --skip: the next project's file for game servers is skipped while it is being made; use a map with scripts, which take a while.
//
// Exports projects as the Export button does, without the editor's window: <scratch>/<map>/<map>.kfclvl and its server
// file. The map file must hold programs and no DLL. Run it on copies: opening a project may write beside it.
#include <echo/distribution/map_file_reader.hpp>
#include <echo/persistence/project.hpp>
#include <echo/persistence/stock_graph_edits.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/scripting/stock_edits.hpp>
#include <echo/scripting/stock_structure.hpp>
#include <echo/scripting/toolchain_install.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <ui/play_job.hpp>
#include <ui/script_export.hpp>
#include <ui/scripts_by_others.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

using namespace echo;
namespace fs = std::filesystem;

namespace {

constexpr u64 kArenaDiscScript = 0x38965d90a823f03full;
constexpr u64 kItsOnEvent = 0x14bd19c;

struct How {
    bool     ours{}, refused{}, skip{};
    fs::path quest;
};

bool check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    return ok;
}

void print(const Status& refused) {
    for (const Diagnostic& d : refused.diagnostics()) std::printf("      %s: %s\n", d.code.c_str(), d.message.c_str());
}

// Every file of the Quest export; false when there is no pack among them.
bool quest_files(const fs::path& folder) {
    bool            pack = false;
    std::error_code none;
    for (const auto& file : fs::recursive_directory_iterator(folder, none)) {
        if (!file.is_regular_file()) continue;
        std::printf("      %9llu  %s\n", static_cast<unsigned long long>(file.file_size()), file.path().lexically_relative(folder).string().c_str());
        pack |= file.path().extension() == ".zip" || file.path().extension() == ".nevrmap";
    }
    return pack;
}

// Every map file and headset pack of the export holds the hash of its one server file, or none if there is no such file.
bool names_server_file(const fs::path& folder) {
    std::string           hash;
    std::vector<fs::path> maps, packs;
    std::error_code       none;
    for (const auto& file : fs::recursive_directory_iterator(folder, none)) {
        const std::string name = file.path().filename().string();
        if (name.ends_with(".server.json")) hash = script::sha256_of_file(file.path()).value();
        if (name.ends_with(".kfclvl")) maps.push_back(file.path());
        if (name.ends_with(".zip")) packs.push_back(file.path());
    }
    std::printf("      server file: %s\n", hash.empty() ? "none" : hash.c_str());
    const std::string line = "\"" + std::string(kfclvl::kServerFileKey) + "\": \"";
    bool              ok = true;
    for (const fs::path& map : maps) {
        const Result<std::string> manifest = dist::read_map_manifest(map);
        const bool                named = manifest.has_value() && manifest.value().find(hash.empty() ? line : line + hash + "\"\n}\n") != std::string::npos;
        ok &= check(manifest.has_value() && named != hash.empty() && dist::read_map_rows(map).has_value(),
                    map.filename().string() + (hash.empty() ? " names no server file" : " names its server file"));
    }
    for (const fs::path& pack : packs) {
        const fs::path                   unpacked = folder / "unpacked";
        const Result<quest::ContentPack> read = quest::unpack_content_pack(pack, unpacked);
        ok &= check(read.has_value() && read.value().server_file_sha256 == hash, pack.filename().string() + " is whole and names the same server file");
        fs::remove_all(unpacked, none);
    }
    return ok;
}

bool export_project(const fs::path& corpus, const char* names, const fs::path& scratch, const fs::path& project, const How& how) {
    const std::string    map = project.stem().string();
    ui::EditorController c;
    (void)c.session().add_level_roster(names);
    c.session().set_corpus(corpus);
    if (const Status opened = c.open_project(project); !check(opened.ok(), map + " opens")) return print(opened), false;

    if (how.refused) {
        std::vector<script::StockEdit> cut;
        const auto                     opened = script::open_stock_structure(corpus, kArenaDiscScript, script::NodeClassTable{});
        if (!check(opened.has_value(), "the Arena's disc script opens")) return false;
        for (const auto& e : opened.value().stock)
            if (e.from == kItsOnEvent && cut.size() < 2) cut.push_back({script::StockEditKind::DisableBranch, e.from, e.pin_key, 0});
        const bool edited = c.session().apply(
            persist::author_set_stock_graph_edits(c.document(), kArenaDiscScript, script::stored_stock_edits(cut), "Cut a wire"));
        if (!check(edited, "a wire of it is cut")) return false;
    }
    if (how.ours) ui::allow_scripts_by_others(c.session());

    const fs::path folder = scratch / map;
    fs::create_directories(folder);
    ui::JobRequest request;
    request.kind = ui::JobKind::Export;
    request.export_options.map_name = map;
    request.export_options.output = folder / (map + ".kfclvl");
    request.maps_root = scratch / "maps";
    request.author = "project_export_tests";
    request.copy_into_game = false;
    request.scripts = ui::script_provider(ui::session_script_source(c.session(), ui::snapshot_graphs(*c.session().graphs())));
    if (const Status set = ui::apply_project_export_settings(request, c.session().settings(), map, how.quest); !set.ok()) return print(set), false;
    request.targets = {true, !how.quest.empty()};

    // The export finishes the map's lighting, which needs the graphics card and what the level's own lighting is.
    Result<render::PreviewPtr> viewport = render::PreviewRenderer::create(render::PreviewOptions{});
    if (!check(viewport.has_value(), "the graphics card can light the map")) return false;
    ui::BakeController bake(c.session(), *viewport.value(), std::make_shared<ui::BakeCache>(scratch / "bake_cache"));
    bake.on_document_changed();
    const auto start = std::chrono::steady_clock::now();
    const auto waited = [&] { return std::chrono::steady_clock::now() - start; };
    while (waited() < std::chrono::seconds(3) || ((bake.prewarming() || bake.looking_up()) && waited() < std::chrono::minutes(2))) {
        bake.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    Status                             refused;
    const std::unique_ptr<ui::PlayJob> job = ui::start_play_job(c, std::move(request), std::make_shared<ui::PlayMonitor>(), refused, bake);
    if (!check(job != nullptr, map + " starts to export")) return print(refused), false;
    bool       told = false;
    const auto report = [&] {
        const ui::JobUpdate update = job->poll();
        if (how.skip && update.server) update.server->cancel();
        for (const ui::Issue& issue : update.issues) {
            told |= issue.code == "SCR.CHANGED.PROGRAM";
            std::printf("      %s: %s\n", issue.code.c_str(), issue.message.c_str());
        }
        for (const ui::JobLine& line : update.lines) std::printf("      %s\n", line.text.c_str());
    };
    while (!job->done()) {
        report();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    report();
    std::printf("      %.1f s\n", std::chrono::duration<double>(waited()).count());

    const fs::path pc_file = folder / (map + ".kfclvl");
    const bool     quest_ok = how.quest.empty() || check(quest_files(ui::quest_export_folder(folder, map)), map + " is exported for Quest");
    if (how.refused) return check(told && !fs::exists(pc_file), "the change is refused for PC, and the message names it") && quest_ok;
    const auto parts = dist::read_map_file_parts(pc_file);
    if (!check(parts.has_value(), map + " is exported")) return false;
    std::printf("      %zu programs\n", parts.value().programs.size());
    std::error_code none;
    if (!check(fs::exists(folder / (map + ".server.json"), none) != how.skip, how.skip ? "a skipped server file isn't there" : "its server file is there") || !names_server_file(folder)) return false;
    const bool scripted = !c.session().graphs()->names().empty();
    return check(parts.value().programs.empty() != scripted && parts.value().scripts.empty(), map + (scripted ? " holds programs and no DLL" : " has no scripts, so no programs and no DLL")) && quest_ok;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 5) return std::printf("usage: project_export_tests <corpus> <level_names.json> <scratch> <project.emk2>...\n"), 2;
    const fs::path scratch = fs::absolute(argv[3]);
    _wputenv_s(L"ECHO_APP_DATA", (scratch / "app_data").c_str());
    if (auto levels = persist::read_level_roster(fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv"); levels.has_value())
        persist::install_level_roster(std::move(levels.value()));
    int failed = 0;
    How how;
    for (int i = 4; i < argc; ++i) {
        const std::string_view word = argv[i];
        if (word == "--quest" && i + 1 < argc) how.quest = argv[++i];
        else if (word == "--ours") how.ours = true;
        else if (word == "--refused") how.refused = true;
        else if (word == "--skip") how.skip = true;
        else {
            failed += !export_project(argv[1], argv[2], scratch, argv[i], how);
            how.ours = how.refused = how.skip = false;
        }
    }
    return failed == 0 ? 0 : 1;
}
