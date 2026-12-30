// ui6_tests: W6-UI's heals and tones. A project whose script graph this editor cannot read opens without it and saves
// it back byte for byte; a journal entry that does not rebind costs only that undo step; cancelled and nothing-to-do
// findings read neutral, shipped-data findings say so, and E1.OMIT.STALE offers [Reopen map].
// --ui6-mutant open-refuse: the unreadable graph refuses the open again, so "open.graph_unreadable.opens" must FAIL.
// --ui6-mutant journal-all-or-nothing: one bad entry drops the whole history, so "journal.partial_replay" must FAIL.
// --ui6-mutant tone-severity-only: the tone ignores the table and the suffix rule, so "tone.neutral.cancelled" must FAIL.
// --ui6-mutant journal-truncated-refuses: a cut journal refuses the open again, so "journal.truncated_opens" must FAIL.
// --ui6-mutant save-no-retry: the save tries the replace once, so "save.replace_retries" must FAIL.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <share.h>

#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/project.hpp>
#include <ui/controller.hpp>
#include <ui/derived_light_set.hpp>
#include <ui/finding_text.hpp>
#include <ui/help_pages.hpp>
#include <ui/name_rank.hpp>
#include <ui/scene_rows.hpp>
#include <ui/session.hpp>
#include <ui/status_tone.hpp>
#include "scratch_dir.hpp"

using namespace echo;
namespace fs = std::filesystem;

namespace {

int         g_failed = 0;
std::string g_mutant;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failed;
}

void move_and_commit(ui::EditorController& c, ActorId id, float x) {
    const ActorId ids[] = {id};
    c.begin_transform_preview(ids);
    Trs to;
    to.pos = {x, 0.f, 0.f};
    c.preview_transform(id, to);
    c.commit_transform();
}

bool has_diagnostic(std::span<const Diagnostic> diags, Severity severity, std::string_view code) {
    return std::ranges::any_of(diags, [&](const Diagnostic& d) { return d.severity == severity && d.code == code; });
}

// Guards: "kiosk" found no screen, and nothing said why "goal" lists a barrier.
void scene_search() {
    using ui::SceneKind;
    using ui::SceneMatch;
    using Found = std::vector<std::pair<u32, SceneMatch>>;
    std::array<std::string, ui::kSceneKindCount> words;
    words[static_cast<std::size_t>(SceneKind::Screens)] = " kiosks scoreboard";
    std::vector<ui::SceneItem> items(4);
    const auto put = [&](std::size_t at, std::string_view name, SceneKind kind) {
        items[at].name = name;
        items[at].kind = kind;
        items[at].alike = static_cast<u32>(at);
    };
    put(0, "Blue goal", SceneKind::Gameplay);
    put(1, "Barrier", SceneKind::Props);
    put(2, "Terminal", SceneKind::Screens);
    put(3, "Scoreboard", SceneKind::Screens);
    items[1].also = "goal_barrier";
    items[1].scripts = "Door opener";
    const auto found = [&](std::string_view typed) {
        ui::SceneRows out;
        ui::build_scene_rows(items, {}, {}, typed, out, words);
        Found rows;
        for (const ui::SceneRow& row : out.rows)
            if (row.type == ui::SceneRow::Type::Item) rows.emplace_back(row.value, row.why);
        return rows;
    };
    check(found("goal") == Found{{0, SceneMatch::Name}, {1, SceneMatch::GameName}}, "scene.search: says it found a row by the game's name");
    check(found("opener") == Found{{1, SceneMatch::Script}}, "scene.search: finds an object by its script");
    check(found("kiosk") == Found{{2, SceneMatch::Kind}, {3, SceneMatch::Kind}}, "scene.search: kiosk finds the screens");
    check(found("scoreboard") == Found{{3, SceneMatch::Name}}, "scene.search: a screen's own name comes before the other words for screens");
}

// Guards: the lights that came with a level's light values stand apart from the user's, but only while they are Finished only.
void extra_lights_for_baking() {
    ui::EditorController c;
    if (!c.new_project("emk2_ui6_test", "").ok()) return check(false, "scene.bake_helpers: a new map");
    const bool added = c.add_light(LightKind::Point, model::LightUse::BakedOnly, Trs{}).has_value()
                       && c.add_light(LightKind::Point, model::LightUse::BakedOnly, Trs{}).has_value();
    if (!added) return check(false, "scene.bake_helpers: two lights are added");
    model::Document       doc = c.document();
    ui::DerivedLightTags  tags;
    tags.tags.emplace_back().engine_id = model::light_engine_id(doc.lights[0]);
    const ui::BakeHelpers helpers(tags);
    check(helpers.contains(doc.lights[0]) && !helpers.contains(doc.lights[1]) && helpers.count(doc) == 1 && ui::BakeHelpers({}).count(doc) == 0,
          "scene.bake_helpers: a Finished only light that came with the values is one, the user's own is not");
    check(model::set_use(doc.lights[0], model::LightUse::Both).ok() && !helpers.contains(doc.lights[0]),
          "scene.bake_helpers: with another use it is a light like any other");
}

// Guards the order every search box lists its finds in.
void search_order() {
    struct Row {
        const char* typed;
        const char* first;
        std::vector<std::string> names;
    };
    const Row rows[] = {{"for loop", "For Loop", {"Before Looping", "While For Looper", "For Loop Index", "For Loop"}},
                        {"delay", "Delay", {"Random Delay", "Undelayed", "Delay Node", "Delay"}},
                        {"door", "Door frame", {"Outdoor wall", "Blue door", "Door frame"}},
                        {"light", "Spot light", {"Highlight", "Spot light", "Skylight"}},
                        {" LIGHT ", "Light", {"Lights", "Light"}}};
    for (const Row& row : rows) {
        const auto best = std::ranges::min_element(row.names, {}, [&](const std::string& name) { return ui::name_rank(name, row.typed); });
        check(*best == row.first, (std::string("search.order: \"") + row.typed + "\" finds " + *best + " first").c_str());
    }
    const ui::StepNames steps[] = {{"Event Activating Actor Node ID", "Event Activating Actor Node ID", "Event Activating Actor Node ID", false},
                                   {"When something happens", "On Event", "When something happens when a player enters, event", true}};
    const auto first = std::ranges::min_element(steps, {}, [](const ui::StepNames& step) {
        const ui::StepRank rank = ui::step_rank(step, "event", "event");
        return std::pair(rank.raw, rank.name);
    });
    check(first->shown == "When something happens", "search.steps: \"event\" finds When something happens first");
}

// An old map called mpl_... only said "Something didn't work": the filter for insider words read the map's name.
void given_names_are_no_insider_words() {
    const std::vector<std::string> names{"mpl_arena_a_custom", "Goal mesh"};
    check(!ui::has_banned_problem_word("Open project mpl_yard.emk2: 3 pieces were repaired."), "words.map_file: a map file's name is no insider word");
    check(!ui::has_banned_problem_word("mpl_arena_a_custom: Goal mesh was moved.", names), "words.given: names the maker or the game gave are no insider words");
    check(ui::has_banned_problem_word("Goal mesh has a damaged component.", names) && ui::has_banned_problem_word("mpl_arena_a_custom2 was moved.", names),
          "words.own: the editor's own words still count, and so does a longer name nobody gave");
}

void print_diagnostics(std::span<const Diagnostic> diags) {
    for (const Diagnostic& d : diags) std::printf("      %s: %s\n", d.code.c_str(), d.message.c_str());
}

// A new map with no parent reopens without the level roster. Saved with one actor and `moves` journaled moves.
bool save_new_map(const fs::path& project, int moves) {
    ui::EditorController c;
    if (!c.new_project("emk2_ui6_test", "").ok()) return false;
    const ActorId a = c.session().commands().editor().create_actor(ActorNameHash{61});
    c.session().commands().take_deltas();
    c.session().refresh_hierarchy();
    for (int i = 0; i < moves; ++i) move_and_commit(c, a, 2.f + static_cast<float>(i));
    return c.save_project(project).ok();
}

// Writes `from`'s map again with the given journal and graphs, as an older or newer editor would have.
bool rewrite_project(const fs::path& from, const fs::path& to, std::vector<persist::JournaledCommand> journal,
                     std::vector<persist::ScriptGraphText> graphs) {
    Result<persist::LoadedProject> loaded = persist::load(from);
    Result<model::CarriedSet>      carried = persist::read_carried(from);
    if (!loaded.has_value() || !carried.has_value()) return false;
    return persist::save(loaded.value().doc, loaded.value().settings, journal, carried.value(), graphs, to).ok();
}

void graph_unreadable_opens() {
    const echo::test::ScratchDir dir("ui6_graph_unreadable");
    const fs::path saved = dir.path() / "saved.emk2";
    const fs::path broken = dir.path() / "broken.emk2";
    const fs::path resaved = dir.path() / "resaved.emk2";
    const std::string unreadable = "not a graph";
    if (!save_new_map(saved, 0) || !rewrite_project(saved, broken, {}, {{"broken", unreadable}})) {
        check(false, "open.graph_unreadable fixture: a project with an unreadable graph is written");
        return;
    }

    ui::EditorController c;
    const Status opened = c.open_project(broken);
    print_diagnostics(c.session().diagnostics());
    const std::vector<persist::ScriptGraphText> kept = c.session().graph_texts();
    const bool kept_bytes = std::ranges::any_of(kept, [&](const persist::ScriptGraphText& g) { return g.name == "broken" && g.text == unreadable; });
    check(opened.ok() && c.session().is_open() && has_diagnostic(c.session().diagnostics(), Severity::Warning, "UI.OPEN.GRAPH_UNREADABLE")
              && !has_diagnostic(c.session().diagnostics(), Severity::Blocking, "UI.OPEN.GRAPH_UNREADABLE") && kept_bytes,
          "open.graph_unreadable.opens");

    const bool resaved_ok = c.save_project(resaved).ok();
    Result<std::vector<persist::ScriptGraphText>> written = persist::read_script_graphs(resaved);
    check(resaved_ok && written.has_value()
              && std::ranges::any_of(written.value(), [&](const persist::ScriptGraphText& g) { return g.name == "broken" && g.text == unreadable; }),
          "open.graph_unreadable.saved_back: a save writes the unread graph back byte for byte");
}

void journal_partial_replay() {
    const echo::test::ScratchDir dir("ui6_journal_partial");
    const fs::path saved = dir.path() / "saved.emk2";
    const fs::path spliced = dir.path() / "spliced.emk2";
    if (!save_new_map(saved, 2)) {
        check(false, "journal.partial_replay fixture: two moves are saved");
        return;
    }
    Result<persist::LoadedProject> loaded = persist::load(saved);
    if (!loaded.has_value()) {
        check(false, "journal.partial_replay fixture: the saved project loads");
        return;
    }
    // The two moves share a kind; the bad entry goes between them, so the first move is older than it and the
    // second is newer.
    std::vector<persist::JournaledCommand> journal = loaded.value().journal;
    std::size_t second_move = journal.size();
    for (std::size_t i = 1; i < journal.size() && second_move == journal.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j)
            if (journal[j].kind == journal[i].kind) second_move = i;
    }
    if (second_move == journal.size()) {
        check(false, "journal.partial_replay fixture: the saved journal holds the two moves");
        return;
    }
    journal.insert(journal.begin() + static_cast<std::ptrdiff_t>(second_move), persist::JournaledCommand{"no.such.kind", {}});
    if (!rewrite_project(saved, spliced, journal, {})) {
        check(false, "journal.partial_replay fixture: the spliced journal is written");
        return;
    }

    ui::EditorController c;
    const Status opened = c.open_project(spliced);
    const std::span<const Diagnostic> diags = c.session().diagnostics();
    print_diagnostics(diags);
    const bool no_blocking_journal = std::ranges::none_of(
        diags, [](const Diagnostic& d) { return d.severity == Severity::Blocking && d.code.starts_with("PRJ.JOURNAL."); });
    check(opened.ok() && c.session().history().size() == 1 && no_blocking_journal
              && has_diagnostic(diags, Severity::Warning, "PRJ.JOURNAL.ENTRIES_SKIPPED"),
          "journal.partial_replay");
}

// Shortens the journal section's recorded length by one byte, so its last entry ends part way. The container is
// "EMK2PROJ" u16 major u16 minor u32 section_count, then u32 kind u64 offset u64 length per section; kind 2 is the journal.
bool cut_journal_section(const fs::path& project) {
    std::vector<char> bytes;
    {
        std::ifstream in(project, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (bytes.size() < 16) return false;
    u32 sections = 0;
    std::memcpy(&sections, bytes.data() + 12, sizeof sections);
    for (u32 i = 0; i < sections; ++i) {
        const std::size_t at = 16 + std::size_t{i} * 20;
        if (at + 20 > bytes.size()) return false;
        u32 kind = 0;
        std::memcpy(&kind, bytes.data() + at, sizeof kind);
        if (kind != 2) continue;
        u64 length = 0;
        std::memcpy(&length, bytes.data() + at + 12, sizeof length);
        if (length == 0) return false;
        --length;
        std::memcpy(bytes.data() + at + 12, &length, sizeof length);
        std::ofstream out(project, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return static_cast<bool>(out);
    }
    return false;
}

void journal_truncated_opens() {
    const echo::test::ScratchDir dir("ui6_journal_truncated");
    const fs::path               project = dir.path() / "cut.emk2";
    if (!save_new_map(project, 2)) {
        check(false, "journal.truncated_opens fixture: two moves are saved");
        return;
    }
    std::size_t whole_history = 0;
    {
        ui::EditorController whole;
        if (!whole.open_project(project).ok()) {
            check(false, "journal.truncated_opens fixture: the saved map opens");
            return;
        }
        whole_history = whole.session().history().size();
    }
    if (whole_history == 0 || !cut_journal_section(project)) {
        check(false, "journal.truncated_opens fixture: the journal holds the moves and is cut");
        return;
    }
    ui::EditorController c;
    const Status opened = c.open_project(project);
    const std::span<const Diagnostic> diags = c.session().diagnostics();
    print_diagnostics(diags);
    check(opened.ok() && has_diagnostic(diags, Severity::Warning, "PRJ.READ.JOURNAL_TRUNCATED")
              && c.session().history().size() < whole_history,
          "journal.truncated_opens");
}

// A virus scanner or cloud sync holding the map file for a moment: the save waits it out and replaces the file.
void save_replace_retries() {
    const echo::test::ScratchDir dir("ui6_save_retry");
    const fs::path               project = dir.path() / "held.emk2";
    if (!save_new_map(project, 1)) {
        check(false, "save.replace_retries fixture: a map is saved");
        return;
    }
    Result<persist::LoadedProject> loaded = persist::load(project);
    Result<model::CarriedSet>      carried = persist::read_carried(project);
    if (!loaded.has_value() || !carried.has_value()) {
        check(false, "save.replace_retries fixture: the saved map loads");
        return;
    }
    // No sharing at all, so the replace is refused until the handle closes.
    std::FILE* held = ::_wfsopen(project.c_str(), L"rb", _SH_DENYRW);
    if (held == nullptr) {
        check(false, "save.replace_retries fixture: the map file is held open");
        return;
    }
    std::thread release([held] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::fclose(held);
    });
    const Status saved = persist::save(loaded.value().doc, loaded.value().settings, {}, carried.value(), {}, project);
    release.join();
    print_diagnostics(saved.diagnostics());
    std::error_code ec;
    check(saved.ok() && persist::load(project).has_value() && !fs::exists(fs::path(project) += ".writing", ec),
          "save.replace_retries");
}

Diagnostic finding(Severity severity, std::string code, std::string message = "producer words") {
    return Diagnostic{severity, std::move(code), std::move(message), {}, {}};
}

void tones() {
    std::string error;
    if (!ui::load_finding_text(fs::path(ECHO_SOURCE_DIR) / "data" / "ui" / "finding_text.tsv", error)) {
        check(false, ("tones fixture: finding_text.tsv loads: " + error).c_str());
        return;
    }
    check(ui::tone_of(finding(Severity::Blocking, "BAKE.CANCELLED")) == ui::Tone::Neutral
              && ui::tone_of(finding(Severity::Blocking, "BAKE.LIGHTING.DERIVE_CANCELLED")) == ui::Tone::Neutral
              && ui::tone_of(finding(Severity::Warning, "KIT.ALREADY_HAS")) == ui::Tone::Neutral
              && ui::tone_of(finding(Severity::Blocking, "EXPORT.MODEL.HEADER")) == ui::Tone::Error
              && ui::tone_of(finding(Severity::Warning, "PRJ.JOURNAL.ENTRIES_SKIPPED")) == ui::Tone::Warning,
          "tone.neutral.cancelled");

    const std::string shipped = ui::presented_message(finding(Severity::Warning, "MODE.DATA.ROW", "row 7 has no role"));
    check(shipped.find("(MODE.DATA.ROW)") != std::string::npos && shipped.find("Details: row 7 has no role") != std::string::npos
              && shipped.find("your map is fine") != std::string::npos
              && ui::presented_message(finding(Severity::Warning, "EXPORT.MODEL.HEADER", "as said")) == "as said",
          "tone.shipped.wording");

    check(ui::offers_reopen(finding(Severity::Warning, "E1.OMIT.STALE")) && !ui::offers_reopen(finding(Severity::Warning, "BAKE.CANCELLED")),
          "tone.reopen.offered");
    check(!ui::finding_text("UI.OPEN.GRAPH_UNREADABLE").doc.empty(), "finding_text.graph_unreadable.learn_more");
    ui::clear_finding_text();
}

// What a beginner types into the search of the help, and a heading that must be among the first three hits.
void help_answers_beginners() {
    std::vector<ui::HelpSection> sections;
    std::vector<std::string>     places;   // "page#Heading"
    for (const fs::directory_entry& page : fs::directory_iterator(fs::path(ECHO_SOURCE_DIR) / "docs" / "creator")) {
        std::ifstream in(page.path());
        for (std::string line; std::getline(in, line);) {
            if (line.starts_with("#")) {
                const std::string heading = line.substr(line.find(' ') + 1);
                sections.push_back({ui::help_words(heading), {}});
                places.push_back(page.path().stem().string() + "#" + heading);
            } else if (!sections.empty()) {
                sections.back().text += ui::help_words(line);
            }
        }
    }
    const std::pair<const char*, const char*> asked[] = {
        {"How do I make a map?", "first-ten-minutes#Make the map"},
        {"How do I change the color?", "place-and-arrange#Change how something looks and acts"},
        {"How do I delete something?", "place-and-arrange#Remove something"},
        {"add a door", "triggers-and-hazards#Add a door"},
        {"import a model", "import-your-own#Import a file"},
        {"change the score", "teams-and-rules#Set the rules"},
        {"put text on a sign", "screens#Put text and scores on screens"},
        {"Why is my map dark?", "lighting#What can go wrong"},
        {"play with friends", "share#Play it together"},
        {"export to Quest", "quest-export#Export for Quest (beta)"},
        {"door", "triggers-and-hazards#Add a door"},
        {"path", "triggers-and-hazards#Make an object move along a path"},
        {"scoreboard", "screens#Change the text on a screen or scoreboard"},
        {"jumbotron", "screens#Change the text on a screen or scoreboard"},
        {"undo", "place-and-arrange#Undo a step"},
        {"XP", "share#Play it together"},
    };
    for (const auto& [question, wanted] : asked) {
        const std::vector<std::size_t> hits = ui::search_help(sections, question);
        std::string first;
        bool        found = false;
        for (std::size_t i = 0; i < std::min<std::size_t>(hits.size(), 3); ++i) {
            first += (i == 0 ? "" : ", ") + places[hits[i]];
            found = found || places[hits[i]] == wanted;
        }
        check(found, ("help search: " + std::string(question) + " finds " + wanted + " (" + first + ")").c_str());
    }
    check(ui::search_help(sections, "").empty() && ui::search_help(sections, "how do I").size() == ui::search_help(sections, "HOW do i?").size(),
          "help search: nothing for nothing, capitals and marks don't matter");
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--ui6-mutant") == 0) g_mutant = argv[++i];
    }
    const std::vector<std::string> arms{"open-refuse", "journal-all-or-nothing", "tone-severity-only", "journal-truncated-refuses",
                                        "save-no-retry"};
    if (!g_mutant.empty() && std::ranges::find(arms, g_mutant) == arms.end()) {
        std::printf("FAIL  usage: ui6_tests [--ui6-mutant open-refuse|journal-all-or-nothing|tone-severity-only|"
                    "journal-truncated-refuses|save-no-retry]\n");
        return 2;
    }
    ui::detail::g_mutant_open_refuses_unreadable_graph = g_mutant == "open-refuse";
    ui::detail::g_tone_severity_only = g_mutant == "tone-severity-only";
    if (g_mutant == "journal-all-or-nothing") perf::set_mutants("journal_all_or_nothing");
    if (g_mutant == "journal-truncated-refuses") perf::set_mutants("journal_truncated_refuses");
    if (g_mutant == "save-no-retry") perf::set_mutants("save_no_retry");

    search_order();
    scene_search();
    extra_lights_for_baking();
    given_names_are_no_insider_words();
    graph_unreadable_opens();
    journal_partial_replay();
    journal_truncated_opens();
    save_replace_retries();
    tones();
    help_answers_beginners();
    std::printf("%s (%d failed)\n", g_failed == 0 ? "UI6 TESTS PASS" : "UI6 TESTS FAIL", g_failed);
    return g_failed == 0 ? 0 : 1;
}
