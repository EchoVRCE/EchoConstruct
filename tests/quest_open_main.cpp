// QUEST-QI5c: a Quest level opens in the editor session like a PC stock level. Q0 checks the data overlay's rule
// on a fixture; Q1 opens mnu_master_lowspec through EditorSession::open_quest_level, checks that every level row the
// stage plan stages is in the stage and that the audio, script and rules readers read each type the stage holds from
// it, and prints PC twin / Quest plan / stage counts per reader type; Q2 reopens it without restaging; Q3 removes the stage and checks
// the open refuses cleanly; Q4 checks the Quest library's queued open (quest.level.open). --mutant no-overlay drops the overlay after the open, so Q1 must fail; --mutant done-early marks the
// queued open opened before it ran, so Q4 must fail. Q5 saves the level from a scratch copy of its stage, saves it
// again (nothing copied), deletes the copy and reopens the project from its level data; Q6 reopens a save that
// skipped the copy and must be refused. --mutant skip-level-data saves without the copy, so Q5 must fail. Q7
// recovers autosaves of the saved project and of a never-saved stage (deleted first) over their level data;
// --mutant autosave-stage writes the stage's absolute locators instead, so Q7 must fail. Q8: opening the unedited copy
// (the bake's stock fingerprints) or another level leaves the open level's overlay in place; --mutant
// close-clears-overlay clears it after the other open, as close() once did, so Q8 must fail.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <thread>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/json_resource.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/level_data.hpp>
#include <echo/persistence/project.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/renderer/lightmap_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/audio_parts.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <ui/game_rules.hpp>
#include <ui/map_builder.hpp>
#include <ui/mesh_source.hpp>
#include <ui/quest_library.hpp>
#include <ui/session.hpp>

#include "scratch_guard.hpp"

namespace fs = std::filesystem;
using namespace echo;

namespace {

int         g_failures = 0;
std::string g_mutant;
fs::path    g_symbols;   // echo_symbols.tsv beside the exe, as the app passes it to the sound census

void check(bool ok, const std::string& id, const std::string& what) {
    std::printf("%s %s: %s\n", ok ? "PASS" : "FAIL", id.c_str(), what.c_str());
    if (!ok) ++g_failures;
}

std::string first_code(std::span<const Diagnostic> diags) {
    for (const Diagnostic& d : diags)
        if (d.severity == Severity::Blocking) return d.code + ": " + d.message;
    return "(none)";
}

std::string hex_bin(u64 hash) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "0x%016llX.bin", static_cast<unsigned long long>(hash));
    return buffer;
}

void touch(const fs::path& file) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary).put('x');
}

void overlay_rule(const fs::path& scratch) {
    const fs::path corpus = scratch / "q0_corpus", stage = scratch / "q0_stage";
    const u64      level = static_cast<u64>(rad_hash("q0_level")), other = static_cast<u64>(rad_hash("q0_other"));
    touch(corpus / "TypeA" / hex_bin(level));   // the PC twin's own file of a type the stage lacks
    touch(corpus / "TypeB" / hex_bin(other));
    touch(stage / "TypeB" / hex_bin(other));
    touch(corpus / "TypeC" / hex_bin(other));
    set_data_overlay(DataOverlay{corpus, stage, level});
    const bool strict = data_file(corpus, "TypeA", "q0_level", level) == stage / "TypeA" / hex_bin(level);
    const bool stage_first = data_file(corpus, "TypeB", "q0_other", other) == stage / "TypeB" / hex_bin(other);
    const bool falls_back = data_file(corpus, "TypeC", "q0_other", other) == corpus / "TypeC" / hex_bin(other);
    const bool other_corpus = data_file(scratch, "TypeB", "q0_other", other) == scratch / "TypeB" / hex_bin(other);
    const std::size_t listed = data_folder_files(corpus, "TypeB").size();
    set_data_overlay(std::nullopt);
    check(strict && stage_first && falls_back && other_corpus && listed == 1, "Q0",
          "the overlay reads the level's own files from the stage only, other files stage first, and leaves other corpora alone ("
              + std::to_string(strict) + std::to_string(stage_first) + std::to_string(falls_back) + std::to_string(other_corpus) + ", "
              + std::to_string(listed) + " listed)");
}

std::size_t stage_files(const fs::path& stage, std::string_view type) {
    std::size_t n = 0;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(stage / std::string(type), ec)) n += e.path().extension() == ".bin";
    return n;
}

std::size_t blocking_count(std::span<const Diagnostic> diags) {
    return std::size_t(std::ranges::count(diags, Severity::Blocking, &Diagnostic::severity));
}

void level_data_round_trip(const fs::path& scratch, const fs::path& stage, const fs::path& pc_corpus, const char* level) {
    std::error_code ec;
    const fs::path  stage_copy = scratch / "stage_copy";
    fs::remove_all(stage_copy, ec);
    fs::copy(stage, stage_copy, fs::copy_options::recursive, ec);
    const fs::path project = scratch / "project" / "quest_level.echo";
    fs::create_directories(project.parent_path(), ec);
    const fs::path level_data = persist::level_data_dir(project);
    ui::EditorSession::mutant_skip_level_data = g_mutant == "skip-level-data";

    ui::EditorSession first;
    Status            saved = first.open_quest_stage(pc_corpus, stage_copy, level);
    if (saved.ok()) saved = first.save_project(project);
    const persist::LevelDataCopy copy = first.level_data_copy();
    const bool moved = first.quest_stage() == level_data && first.carried().files.size() > 0 &&
                       std::ranges::all_of(first.carried().files, [&](const model::CarriedFile& f) { return !f.locator.starts_with(path_utf8(stage_copy)) && !f.locator.starts_with(generic_path_utf8(stage_copy)); });

    ui::EditorSession second;   // the same stage saved again over the level data it already wrote
    Status            resaved = second.open_quest_stage(pc_corpus, stage_copy, level);
    if (resaved.ok()) resaved = second.save_project(project);
    const persist::LevelDataCopy again = second.level_data_copy();

    fs::remove_all(stage_copy, ec);
    ui::EditorSession reopened;
    reopened.set_corpus(pc_corpus);
    const auto        started = std::chrono::steady_clock::now();
    const Status      opened = reopened.open_project(project);
    const auto        open_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    const std::size_t blocking = blocking_count(reopened.diagnostics());
    const Result<std::vector<model::CarriedBlob>> blobs = persist::resolve_carried(reopened.carried(), pc_corpus);
    const bool overlay = data_overlay() && data_overlay()->files_root == level_data && reopened.quest_stage() == level_data;
    check(saved.ok() && moved && copy.copied > 0 && resaved.ok() && again.copied + again.kept == copy.copied && opened.ok() &&
              blocking == 0 && blobs.ok() && overlay && reopened.document().actors.size() == first.document().actors.size(),
          "Q5", std::string(level) + " saved from a copy of its stage copies " + std::to_string(copy.copied) + " files into the project's level data, a second save copies " +
                    std::to_string(again.copied) + " (" + std::to_string(again.kept) + " kept), and with the copy deleted the project reopens in " +
                    std::to_string(open_ms) + " ms (" + std::to_string(blocking) + " Blocking, " + std::to_string(reopened.document().actors.size()) +
                    " actors, carried " + (blobs.ok() ? std::to_string(blobs.value().size()) + " resolve" : first_code(blobs.diagnostics())) + ", " +
                    first_code(opened.diagnostics()) + ")");

    ui::EditorSession::mutant_autosave_stage = g_mutant == "autosave-stage";
    const Status      project_autosave = reopened.autosave({}, true);
    ui::EditorSession from_project;
    from_project.set_corpus(pc_corpus);
    const Status project_recovered = from_project.recover(persist::autosave_path_for(project), project);
    const bool   project_overlay = data_overlay() && data_overlay()->files_root == level_data && from_project.quest_stage() == level_data;

    const fs::path stage7 = scratch / "stage_copy7", untitled = scratch / "recovery" / "quest_level.emk2";
    const fs::path untitled_data = persist::level_data_dir(untitled);
    fs::remove_all(stage7, ec);
    fs::remove_all(untitled_data, ec);
    fs::copy(stage, stage7, fs::copy_options::recursive, ec);
    fs::create_directories(untitled.parent_path(), ec);
    ui::EditorSession unsaved;
    Status            untitled_autosave = unsaved.open_quest_stage(pc_corpus, stage7, level);
    if (untitled_autosave.ok()) untitled_autosave = unsaved.autosave(untitled, true);
    fs::remove_all(stage7, ec);
    ui::EditorSession from_untitled;
    from_untitled.set_corpus(pc_corpus);
    const Status      untitled_recovered = from_untitled.recover(persist::autosave_path_for(untitled), {});
    const std::size_t untitled_blocking = blocking_count(from_untitled.diagnostics());
    const Result<std::vector<model::CarriedBlob>> untitled_blobs = persist::resolve_carried(from_untitled.carried(), pc_corpus);
    const bool untitled_overlay = data_overlay() && data_overlay()->files_root == untitled_data && from_untitled.quest_stage() == untitled_data;
    ui::EditorSession::mutant_autosave_stage = false;
    check(project_autosave.ok() && project_recovered.ok() && project_overlay && untitled_autosave.ok() && untitled_recovered.ok() &&
              untitled_blocking == 0 && untitled_blobs.ok() && untitled_overlay && from_untitled.document().actors.size() == first.document().actors.size(),
          "Q7", std::string(level) + " recovers from its autosave over the level data: a saved project's over " +
                    (project_overlay ? "its level data" : "no level data (" + first_code(project_recovered.diagnostics()) + ")") +
                    ", a never-saved one with its stage deleted with " + std::to_string(untitled_blocking) + " Blocking, " +
                    std::to_string(from_untitled.document().actors.size()) + " actors, carried " +
                    (untitled_blobs.ok() ? std::to_string(untitled_blobs.value().size()) + " resolve" : first_code(untitled_blobs.diagnostics())) +
                    (untitled_overlay ? ", overlay on its level data" : ", no overlay on its level data") + " (" +
                    first_code(untitled_autosave.diagnostics()) + first_code(untitled_recovered.diagnostics()) + ")");
    fs::remove_all(untitled_data, ec);

    ui::EditorSession::mutant_skip_level_data = true;
    const fs::path skipped = scratch / "project" / "skipped.echo";
    const Status   skip_saved = reopened.save_project(skipped);
    ui::EditorSession::mutant_skip_level_data = false;
    const std::optional<DataOverlay> before_refused = data_overlay();
    ui::EditorSession refused;
    refused.set_corpus(pc_corpus);
    const Status not_opened = refused.open_project(skipped);
    check(skip_saved.ok() && !not_opened.ok() && !refused.is_open() && first_code(not_opened.diagnostics()).starts_with("PROJ.LEVEL_DATA.MISSING") &&
              data_overlay() == before_refused,
          "Q6", "a project saved without copying its level data reopens refused (" + first_code(not_opened.diagnostics()) + ")");
}

void quest_open(const fs::path& scratch, const fs::path& android, const fs::path& pc_corpus) {
    constexpr const char* kLevel = "mnu_master_lowspec";
    const Result<quest::QuestSource> source = quest::QuestSource::open(android, {}, scratch / "cache");
    check(source.ok(), "Q1", "the Quest source opens (" + first_code(source.diagnostics()) + ")");
    if (!source.ok()) return;

    ui::EditorSession session;
    const auto started = std::chrono::steady_clock::now();
    const Status opened = session.open_quest_level(source.value(), kLevel, pc_corpus, scratch / "cache");
    const auto open_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    if (g_mutant == "no-overlay") set_data_overlay(std::nullopt);
    const fs::path stage = session.quest_stage();
    if (!opened.ok() || !session.is_open() || stage.empty()) {
        check(false, "Q1", std::string("open_quest_level opens ") + kLevel + " (" + first_code(opened.diagnostics()) + ")");
        return;
    }

    // What each reader reads, through the session's corpus as the panels pass it.
    const fs::path& corpus = session.corpus();
    const std::string level = session.settings().level_name;
    const fs::path ambient = importers::corpus_file(corpus, "CAmbientSoundCRWin10", level);
    const fs::path script = importers::corpus_file(corpus, "CScriptCRWin10", level);
    const Result<ui::StockRules> rules = ui::stock_rules(ui::read_balance_list(session.document()), corpus, level);
    const Result<ui::SoundCatalogCensus> sounds =
        ui::census_sound_events(ui::SoundCatalogInputs{.corpus = corpus, .roster = ui::default_level_roster(), .symbols = g_symbols,
                                                       .cache_root = scratch / "sound_cache"});
    const auto reads = data_overlay_reads();
    const auto read_count = [&](std::string_view type) {
        const auto at = reads.find(type);
        return at == reads.end() ? std::size_t{0} : at->second;
    };

    // Evidence per reader type: what the PC twin loads, what the Quest level owns (by plan action) and what the stage holds.
    // A row the plan stages but the stage lacks is a staging gap; a type the stage holds must be read from the stage.
    const Result<dist::StockIndex> pc_index = dist::StockIndex::load(pc_corpus.parent_path(), platform::Platform::Win10);
    const Result<std::vector<quest::QuestLevelEntry>> levels =
        pc_index.ok() ? quest::enumerate_quest_levels(source.value(), pc_index.value(), quest::roster_level_names(), ui::quest_mode_family)
                      : Result<std::vector<quest::QuestLevelEntry>>(std::vector<Diagnostic>(pc_index.diagnostics().begin(), pc_index.diagnostics().end()));
    const auto entry = levels.ok() ? std::ranges::find(levels.value(), std::string_view(kLevel), &quest::QuestLevelEntry::quest_name)
                                   : std::vector<quest::QuestLevelEntry>::const_iterator{};
    if (!levels.ok() || entry == levels.value().end()) {
        check(false, "Q1", std::string(kLevel) + " opens and is in the Quest catalogue (" + first_code(levels.diagnostics()) + ")");
        return;
    }
    const Result<quest::StagePlan> plan =
        quest::plan_quest_level(source.value(), pc_index.value(), session.names().roster_levels(), pc_corpus, *entry);
    if (!plan.ok()) {
        check(false, "Q1", std::string(kLevel) + " opens and its stage plan is made (" + first_code(plan.diagnostics()) + ")");
        return;
    }
    const std::vector<std::pair<u64, u64>> pc_listed = [&] {
        const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(pc_corpus / "carchiveresourceWin10" / (entry->pc_twin + ".bin"));
        const auto entries = bytes.ok() ? dist::load_list_entries(bytes.value()) : std::nullopt;
        return entries.value_or(std::vector<std::pair<u64, u64>>{});
    }();
    std::vector<std::string> pc_own_names{entry->pc_twin};
    for (const auto& derived : {keys::map_settings(entry->pc_twin), keys::arena_rules(entry->pc_twin)})
        if (derived.ok()) pc_own_names.push_back(derived.value().name);
    std::size_t no_pc_type = 0;
    for (const quest::StageItem& item : plan.value().items) no_pc_type += item.pc.type == 0;

    struct ReaderType {
        std::string_view folder;
        std::size_t      reads;
        bool             read_required;
    };
    const ReaderType reader_types[] = {
        {"CAmbientSoundCRWin10", read_count("CAmbientSoundCRWin10"), true},
        {"CWWiseSoundBankResourceWin10", read_count("CWWiseSoundBankResourceWin10"), true},
        {"CSoundCRWin10", read_count("CSoundCRWin10"), false},   // the actors' sound components: read by the import itself
        {codecs::kJsonResourceType, read_count(codecs::kJsonResourceType), true},
        {"CScriptCRWin10", read_count("CScriptCRWin10"), true},
    };
    bool types_ok = true;
    std::string evidence;
    for (const ReaderType& t : reader_types) {
        const u64 type = static_cast<u64>(rad_hash(t.folder));
        std::size_t pc_loads = 0, pc_own = 0, quest_staged = 0, quest_pc_ships = 0, quest_dropped = 0, missing = 0, quest_all = 0;
        for (const auto& [listed_type, name] : pc_listed) pc_loads += listed_type == type;
        for (const std::string& name : pc_own_names) {
            std::error_code ec;
            pc_own += fs::exists(pc_corpus / std::string(t.folder) / (name + ".bin"), ec)
                      || fs::exists(pc_corpus / std::string(t.folder) / hex_bin(static_cast<u64>(rad_hash(name))), ec);
        }
        for (const quest::AndroidKey& key : source.value().keys()) {
            const std::optional<quest::Win10Key> win10 = quest::to_win10(key);
            quest_all += win10 && win10->type == type;
        }
        for (const quest::StageItem& item : plan.value().items) {
            if (item.pc.type != type) continue;
            if (item.action == quest::StageAction::PcShips) ++quest_pc_ships;
            else if (item.action == quest::StageAction::Drop) ++quest_dropped;
            else {
                ++quest_staged;
                std::error_code ec;
                missing += !fs::exists(stage / std::string(t.folder) / hex_bin(item.pc.name), ec);
            }
        }
        const std::size_t held = stage_files(stage, t.folder);
        const bool ok = missing == 0 && quest_dropped == 0 && (!t.read_required || held == 0 || t.reads > 0);
        types_ok = types_ok && ok;
        evidence += "; " + std::string(t.folder) + ": PC loads " + std::to_string(pc_loads) + " (own " + std::to_string(pc_own) + "), Quest data "
                    + std::to_string(quest_all) + ", level rows staged " + std::to_string(quest_staged) + " / PC-shipped "
                    + std::to_string(quest_pc_ships) + " / dropped " + std::to_string(quest_dropped) + ", stage holds " + std::to_string(held)
                    + " (missing " + std::to_string(missing) + "), stage reads " + std::to_string(t.reads) + (ok ? "" : " <-");
    }

    const std::string stage_text = path_utf8(stage);
    const bool ambient_ok = stage_files(stage, "CAmbientSoundCRWin10") == 0 || path_utf8(ambient).starts_with(stage_text);
    const bool script_ok = stage_files(stage, "CScriptCRWin10") == 0 || path_utf8(script).starts_with(stage_text);
    check(ambient_ok && script_ok && types_ok && sounds.ok() && rules.ok(), "Q1",
          std::string(kLevel) + " opens from its stage in " + std::to_string(open_ms) + " ms (" + std::to_string(session.document().actors.size())
              + " actors), every level row the plan stages is in the stage, and each reader type the stage holds is read from it (census "
              + (sounds.ok() ? std::to_string(sounds.value().banks) + " banks" : first_code(sounds.diagnostics())) + ", rules "
              + (rules.ok() ? std::string(rules.value().map_settings ? "map settings read" : "no map settings") : first_code(rules.diagnostics()))
              + ", " + std::to_string(no_pc_type) + " level rows with no PC type" + evidence + ")");

    ui::EditorSession again;
    const auto restarted = std::chrono::steady_clock::now();
    const Status reopened = again.open_quest_level(source.value(), kLevel, pc_corpus, scratch / "cache");
    const auto reopen_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - restarted).count();
    check(reopened.ok() && again.quest_stage_reused() && again.quest_stage() == stage, "Q2",
          "a second open reuses the stage instead of converting again (" + std::to_string(reopen_ms) + " ms, reused "
              + std::to_string(again.quest_stage_reused()) + ", " + first_code(reopened.diagnostics()) + ")");

    const std::optional<DataOverlay>          live = data_overlay();
    ui::BakePipeline                          pipeline;
    const Result<bakes::LightingFingerprints> prints = pipeline.stock_fingerprints(ui::snapshot_for_export(session));
    const bool                                after_copy = data_overlay() == live;
    {
        ui::EditorSession other;
        constexpr const char* kPcLevel = "mpl_arena_a";   // a PC-only level: mnu_master_lowspec ships on Quest alone
        const Status          pc_open = other.open_stock_level(pc_corpus, kPcLevel);
        if (g_mutant == "close-clears-overlay") set_data_overlay(std::nullopt);
        check(pc_open.ok(), "Q8", std::string("the PC ") + kPcLevel + " opens beside the Quest one (" + first_code(pc_open.diagnostics()) + ")");
    }
    const bool after_other = data_overlay() == live;
    check(live.has_value() && live->files_root == stage && prints.ok() && after_copy && after_other, "Q8",
          "the open level's overlay survives its unedited copy (" + std::string(after_copy ? "kept" : "lost") + ", fingerprints "
              + (prints.ok() ? std::string(prints.value().lightmap_empty ? "light map empty" : "light map baked") : first_code(prints.diagnostics()))
              + ") and another level's open (" + (after_other ? "kept" : "lost") + ")");

    level_data_round_trip(scratch, stage, pc_corpus, kLevel);

    std::error_code ec;
    fs::remove_all(stage, ec);
    const std::optional<DataOverlay> before_gone = data_overlay();
    ui::EditorSession gone;
    const Status refused = gone.open_quest_stage(pc_corpus, stage, kLevel);
    const bool clean = !refused.ok() && !gone.is_open() && first_code(refused.diagnostics()).starts_with("QUEST.OPEN.NO_STAGE")
                       && data_overlay() == before_gone;
    check(clean, "Q3", "with the stage folder removed the open refuses cleanly (" + first_code(refused.diagnostics()) + ")");
}

// The controller's first status, once the prewarm worker has read the stock set and the edit debounce has passed.
const ui::BakeStatus& settled_status(ui::BakeController& bake) {
    bake.tick();
    for (const auto t0 = std::chrono::steady_clock::now();
         bake.prewarming() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(120);) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        bake.tick();
    }
    for (int i = 0; i < 20 && !bake.status().checked; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        bake.tick();
    }
    return bake.status();
}

// Q10: the never-baked rule is for a light map with no baked page, which the PC level mnu_master ships; opened
// stock it reads "Not baked yet" and can bake.
void empty_light_map_needs_bake(const fs::path& scratch, const fs::path& pc_corpus) {
    constexpr const char* kLevel = "mnu_master";
    ui::EditorSession session;
    const Status opened = session.open_stock_level(pc_corpus, kLevel);
    auto viewport = render::PreviewRenderer::create(render::PreviewOptions{});
    if (!opened.ok() || !session.is_open() || !viewport.has_value()) {
        check(false, "Q10", std::string(kLevel) + " opens stock with a headless viewport (" + first_code(opened.diagnostics()) + ")");
        return;
    }
    ui::BakeController    bake(session, *viewport.value(), std::make_shared<ui::BakeCache>(scratch / "q10_bake_cache"));
    const ui::BakeStatus& status = settled_status(bake);
    const bool light_map_empty = bake.pipeline()->light_map_empty(ui::snapshot_for_export(session));
    check(light_map_empty && status.stale.never_baked && status.can_bake && status.text == ui::kNotBakedText, "Q10",
          std::string(kLevel) + ", whose light map has no baked page, opens never baked and can bake (\"" + status.text
              + "\", light map empty " + std::to_string(light_map_empty) + ", never baked " + std::to_string(status.stale.never_baked)
              + ", can bake " + std::to_string(status.can_bake) + ")");
}

// Q9: mpl_arena_a_lowspec opened from its stage reads Stock lighting, as a PC level does: it ships a baked light map
// whose one page has a GI atlas and no ao0. That page loads as one-slice GI with light in its texels, so the viewport
// lights the level from it. Headless: the controller reads its stock set on the prewarm worker and no frame is drawn.
void arena_opens_stock_lit(const fs::path& scratch, const fs::path& android, const fs::path& pc_corpus) {
    constexpr const char* kLevel = "mpl_arena_a_lowspec";
    const Result<quest::QuestSource> source = quest::QuestSource::open(android, {}, scratch / "cache");
    ui::EditorSession session;
    const Status opened = source.ok() ? session.open_quest_level(source.value(), kLevel, pc_corpus, scratch / "cache") : Status{};
    auto viewport = render::PreviewRenderer::create(render::PreviewOptions{});
    if (!source.ok() || !opened.ok() || !session.is_open() || !viewport.has_value()) {
        check(false, "Q9", std::string(kLevel) + " opens from its stage with a headless viewport ("
                               + first_code(source.ok() ? opened.diagnostics() : source.diagnostics()) + ")");
        return;
    }
    const ui::ExportSnapshot snapshot = ui::snapshot_for_export(session);
    ui::BakeController bake(session, *viewport.value(), std::make_shared<ui::BakeCache>(scratch / "q9_bake_cache"));
    const ui::BakeStatus& status = settled_status(bake);
    const bool light_map_empty = bake.pipeline()->light_map_empty(snapshot);

    ui::CorpusLightmapProvider provider(snapshot.corpus, snapshot.level);
    const render::LightmapScene gi = render::build_layer_lightmaps(session.document(), provider);
    double lit_share = 0.0, mean = 0.0;
    if (gi.active() && gi.gi_slices > 0 && !gi.gi_texels.empty()) {
        const std::size_t     slice_bytes = gi.gi_texels.size() / gi.gi_slices;
        const std::vector<u16> rgba = codecs::decode_bc6h_uf16(std::span<const u8>(gi.gi_texels.data(), slice_bytes), gi.gi_width, gi.gi_height);
        std::size_t lit = 0;
        for (std::size_t t = 0; t + 3 < rgba.size(); t += 4) {
            const double l = codecs::half_to_float(rgba[t]) + codecs::half_to_float(rgba[t + 1]) + codecs::half_to_float(rgba[t + 2]);
            mean += l / 3.0;
            if (l > 0.0) ++lit;
        }
        const std::size_t texels = rgba.size() / 4;
        lit_share = texels ? double(lit) / double(texels) : 0.0;
        mean = texels ? mean / double(texels) : 0.0;
    }
    check(status.text == ui::kStockLightingText && !status.stale.never_baked && !light_map_empty && gi.active()
              && gi.encoding == render::GiEncoding::Irradiance && lit_share >= 0.5 && mean > 0.0,
          "Q9", std::string(kLevel) + " opens on its own baked light map (\"" + status.text + "\", never baked "
                    + std::to_string(status.stale.never_baked) + ", light map empty " + std::to_string(light_map_empty) + "; GI "
                    + (gi.active() ? "bound" : "refused: " + gi.why) + ", " + std::to_string(gi.slices_per_set) + " slice(s) per set, "
                    + std::to_string(gi.sets) + " set(s), " + std::to_string(gi.gi_width) + "x" + std::to_string(gi.gi_height)
                    + "; decoded texels lit " + std::to_string(lit_share) + ", mean " + std::to_string(mean) + ")");
}

// quest.level.open only queues: the request reports pending and opens nothing until the frame drains it, and the
// drained open's outcome is what the quest_levels read then reports. An unknown level keeps this free of staging.
void library_queue(const fs::path& android, const fs::path& pc_corpus) {
    ui::EditorController c;
    ui::QuestLibrary&    library = c.quest_library();
    const Status         source  = library.set_source(android, pc_corpus);
    library.request_open("no_such_level");
    if (g_mutant == "done-early") library.record_open("no_such_level", "opened");
    const bool pending = library.last_open() && library.last_open()->state == "pending" && !c.session().is_open();
    const std::optional<std::string> drained = library.take_open_request();
    const Status refused = drained ? ui::open_library_quest_level(c, *drained) : Status{};
    const auto&  done    = library.last_open();
    check(source.ok() && pending && drained == "no_such_level" && !library.take_open_request() && !refused.ok() && done
              && done->state == "refused" && done->message.starts_with("QUEST.OPEN.UNKNOWN") && !c.session().is_open(),
          "Q4", "a queued open reports pending and opens nothing; once drained the library records it refused ("
                    + (done ? done->state + " " + done->message : std::string("no record")) + ")");
}

}  // namespace

int main(int argc, char** argv) {
    fs::path scratch, android, pc_corpus, roster;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--mutant" && i + 1 < argc) g_mutant = argv[++i];
        else if (a == "--quest" && i + 1 < argc) android = argv[++i];
        else if (a == "--corpus" && i + 1 < argc) pc_corpus = argv[++i];
        else if (a == "--roster" && i + 1 < argc) roster = argv[++i];
        else scratch = a;
    }
    if (g_mutant == "gi-only-page-refused") _putenv_s("ECHO_LIGHTMAP_MUTANT", g_mutant.c_str());
    set_worker_cap(6);   // staging's texture encodes would otherwise take every core
    g_symbols =fs::absolute(fs::path(argv[0])).parent_path() / "echo_symbols.tsv";
    if (scratch.empty() || android.empty() || pc_corpus.empty() || roster.empty()) {
        std::printf("usage: quest_open_tests <scratch> --quest <Android packages> --corpus <PC extract> --roster <level_roster.tsv>\n");
        return 2;
    }
    // Q5's reopen validates the level's parent against the roster, as the editor does after app start.
    if (Result<std::vector<persist::RosterEntry>> levels = persist::read_level_roster(roster); levels.has_value()) persist::install_level_roster(levels.value());
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch, {android, pc_corpus, roster})) return 2;
    fs::create_directories(scratch / "cache", ec);
    for (const fs::path& c : {android, android / "android", android / "rad15" / "android"}) {
        if (fs::is_directory(c / "manifests", ec)) android = c;
    }
    overlay_rule(scratch);
    if (g_mutant != "done-early") quest_open(scratch, android, pc_corpus);   // the Q4 must-fail needs no staging
    if (g_mutant != "done-early") arena_opens_stock_lit(scratch, android, pc_corpus);
    if (g_mutant != "done-early") empty_light_map_needs_bake(scratch, pc_corpus);
    library_queue(android, pc_corpus);
    if (g_failures == 0) fs::remove_all(scratch, ec);
    std::printf("quest_open_tests: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
