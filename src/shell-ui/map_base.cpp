#include <echo/foundation/primitives.hpp>
#include <ui/map_base.hpp>

#include <algorithm>
#include <map>

#include <echo/document-model/kit.hpp>
#include <echo/document-model/minted_name.hpp>
#include <ui/map_templates.hpp>
#include <ui/new_map_finish.hpp>
#include <ui/scene_groups.hpp>

namespace echo::ui {
namespace {

constexpr std::string_view kTemplatePrefix = "template:";

template <class T>
Result<T> refuse(const char* code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, code, std::move(message), {}, {}}});
}

template <class T, class From>
Result<T> failed(const From& answer) {
    return Result<T>(std::vector<Diagnostic>(answer.diagnostics().begin(), answer.diagnostics().end()));
}

persist::MapContent content_of(EditorSession::AutosaveSnapshot&& saved) {
    return {std::move(saved.doc), std::move(saved.settings), std::move(saved.carried), std::move(saved.graphs), saved.level_script_host, std::move(saved.minted_events)};
}

std::optional<EditorSession::AutosaveSnapshot> copy_of(const EditorSession& session) { return session.autosave_snapshot("unsaved", true); }

// A template's kits name their objects after the map as it was called then, and a rename leaves those names. The base
// must be made under that first name, or every such object would read as deleted and added again.
std::string first_name(const model::Document& doc) {
    std::map<std::string, std::size_t> names;
    for (const model::Actor& a : doc.actors) {
        if (!persistence::is_minted_name(a.name)) continue;
        if (const std::optional<persistence::MintedName> minted = persistence::parse_minted(a.name); minted && !minted->map.empty()) ++names[minted->map];
    }
    const auto most = std::ranges::max_element(names, {}, &std::pair<const std::string, std::size_t>::second);
    return most == names.end() ? doc.export_name : most->first;
}

// The light values the map was made with: today's would list lamps it never had as deleted.
std::filesystem::path base_lighting_dir(const MapComparison& request) {
    return solved_lighting_dir_of(shipped_solved_lighting_dir(), request.source, request.map.doc);
}

std::string made_from(const MapComparison& request) {
    std::string from = request.source + "\n" + request.base_name + "\n" + echo::generic_path_utf8(request.corpus) + "\n" + echo::generic_path_utf8(request.templates);
    if (!request.source.starts_with(kTemplatePrefix)) from += "\n" + echo::generic_path_utf8(base_lighting_dir(request));
    return from;
}

}  // namespace

Result<MapComparison> comparison_of(const EditorController& c, EditOps ops, std::filesystem::path templates) {
    const EditorSession& session = c.session();
    if (!session.is_open()) return refuse<MapComparison>("CHANGES.NO_MAP", "No map is open.");
    if (!session.quest_stage().empty())
        return refuse<MapComparison>("CHANGES.LEVEL_FILES", "This map was opened from Quest data or from an exported map, and changes to those can't be listed yet.");
    model::mode::ModeSpec mode = session.mode_spec();
    model::rules::Edits   rules = session.rule_edits();
    const bool            limited = take_back_editor_limit(mode, rules, session.settings().level_name);
    if (!rules.empty())
        return refuse<MapComparison>("CHANGES.RULES", "This map changes the game's own rules, and those can't be listed as changes yet.");
    if (!session.file_edits().empty())
        return refuse<MapComparison>("CHANGES.GAME_FILE", "This map ships a changed copy of one of the game's settings files, and those can't be listed as changes yet.");
    std::optional<EditorSession::AutosaveSnapshot> saved = copy_of(session);
    if (!saved) return refuse<MapComparison>("CHANGES.NO_MAP", "This map can't be read right now. Try again in a moment.");

    MapComparison out;
    out.source = session.lighting_source();
    if (out.source.starts_with(kTemplatePrefix)) out.base_name = first_name(session.document());
    out.corpus = session.corpus();
    out.templates = std::move(templates);
    out.names = session.names_shared();
    out.ops = std::move(ops);
    const bool lit = saved->lighting.derived.has_value() || !saved->doc.kept_bakes.empty();
    out.map = content_of(std::move(*saved));
    Result<MapComparison> result(std::move(out));
    if (limited)
        result.add({Severity::Info, "CHANGES.TIME_LIMIT", "The time limit of 10 minutes isn't part of the list. Check map sets it again on the map the list makes.", {}, {}});
    if (lit) result.add({Severity::Info, "CHANGES.LIGHTING", "Finished lighting isn't part of the list. Finish it again on the map the list makes.", {}, {}});
    return result;
}

std::filesystem::path template_file(const std::filesystem::path& templates, const std::string& key) {
    const std::filesystem::path file = templates / (key + ".tsv");
    std::error_code             ec;
    return std::filesystem::exists(file, ec) ? file : templates / kStartersFolder / (key + ".tsv");
}

Result<std::shared_ptr<const MapBase>> map_base_for(const MapComparison& request, std::shared_ptr<const MapBase> kept) {
    if (kept != nullptr && kept->made_from == made_from(request)) return Result<std::shared_ptr<const MapBase>>(std::move(kept));
    return make_map_base(request);
}

Result<std::shared_ptr<const MapBase>> make_map_base(const MapComparison& request) {
    using Made = std::shared_ptr<const MapBase>;
    EditorController c;
    forget_scene_data(c);
    c.session().use_names(*request.names);
    c.session().set_corpus(request.corpus);
    c.set_edit_ops(request.ops);
    // A plain level opens in the session alone: the controller would also prepare it for editing.
    if (request.source.starts_with(kTemplatePrefix)) {
        const Result<MapTemplate> read = read_template(template_file(request.templates, request.source.substr(kTemplatePrefix.size())));
        if (!read.has_value()) return refuse<Made>("CHANGES.NO_BASE", "The New map template this map started from is not in this version of EchoConstruct, so its changes can't be listed.");
        if (!read.value().ops.empty()) return refuse<Made>("CHANGES.STARTER", "This map was made from a starter, whose extra steps can't be repeated in the background yet, so its changes can't be listed.");
        if (const Status made = create_from_template(c, request.corpus, read.value(), request.base_name, read.value().parent); !made.ok()) return failed<Made>(made);
        if (const Status finished = finish_new_map(c, read.value()); !finished.ok()) return failed<Made>(finished);
    } else {
        c.session().set_solved_lighting_dir(base_lighting_dir(request));
        if (const Status opened = c.session().open_stock_level(request.corpus, request.source); !opened.ok()) return failed<Made>(opened);
    }
    std::optional<EditorSession::AutosaveSnapshot> saved = copy_of(c.session());
    if (!saved) return refuse<Made>("CHANGES.NO_BASE", "The game level this map started from can't be read.");
    EditorSession::LightingRecord lighting = saved->lighting;
    return Result<Made>(std::make_shared<const MapBase>(MapBase{made_from(request), content_of(std::move(*saved)), std::move(lighting), c.session().mode_spec()}));
}

std::vector<std::string> levels_of_added_kits(const persist::MapContent& base, const persist::MapContent& now) {
    std::vector<std::string> kits, levels;
    for (const model::KitInstance& kit : now.doc.level.kits)
        if (std::ranges::find(base.doc.level.kits, kit.key, &model::KitInstance::key) == base.doc.level.kits.end()) kits.push_back(kit.key);
    if (kits.empty()) return levels;
    for (const Result<kits::Kit>& kit : kits::read_kits(EditorController::kits_directory())) {
        if (!kit.has_value() || std::ranges::find(kits, kit.value().key) == kits.end()) continue;
        if (std::ranges::find(levels, kit.value().source) == levels.end()) levels.push_back(kit.value().source);
    }
    return levels;
}

Result<std::vector<persist::OtherLevel>> open_other_levels(const MapComparison& request, std::span<const std::string> names) {
    using Levels = std::vector<persist::OtherLevel>;
    Levels levels;
    for (const std::string& name : names) {
        EditorSession session;
        session.use_names(*request.names);
        session.set_corpus(request.corpus);
        if (const Status opened = session.open_stock_level(request.corpus, name); !opened.ok()) return failed<Levels>(opened);
        std::optional<EditorSession::AutosaveSnapshot> saved = copy_of(session);
        if (!saved) return refuse<Levels>("CHANGES.NO_BASE", "A game level this map takes objects from can't be read.");
        levels.push_back({name, content_of(std::move(*saved))});
    }
    return Result<Levels>(std::move(levels));
}

Result<MapChanges> changes_of_map(const MapComparison& request, std::shared_ptr<const MapBase> kept) {
    Result<std::shared_ptr<const MapBase>> made = map_base_for(request, std::move(kept));
    if (!made.has_value()) return failed<MapChanges>(made);
    kept = std::move(made.value());
    Result<std::vector<persist::OtherLevel>> others = open_other_levels(request, levels_of_added_kits(kept->content, request.map));
    if (!others.has_value()) return failed<MapChanges>(others);
    Result<persist::ChangeList> list = persist::compare_maps(kept->content, request.map, others.value());
    if (!list.has_value()) return failed<MapChanges>(list);
    return Result<MapChanges>(MapChanges{std::move(kept), std::move(others.value()), std::move(list.value())});
}

}  // namespace echo::ui
