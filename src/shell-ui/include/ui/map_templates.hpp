#pragma once
// The New Map wizard's templates (G4, kit-built since FROMSCRATCH K9). A template is data
// (data/templates/<key>.tsv) that tools/make_templates derives from a stock level and the kits: the
// shell (the source's actors that draw nothing and that no kit supplies: level logic, cameras, lights),
// a box of floor and walls around the gameplay area, the kits inserted at their stock poses and the
// lighting row the map bakes with. Creating a map from it opens the stock level without the kits' pieces (the template's omit list), deletes everything
// outside the shell, adds the box and each kit through add_kit, and starts the undo history there.
#include <echo/document-model/mode_spec.hpp>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/kit.hpp>

namespace echo::script { class GraphStore; struct AuthoredGraph; }

namespace echo::ui {

class EditorController;

struct TemplateKit {
    std::string key;   // a data/kits/<key>.tsv kit
    Trs         at;    // the kit's anchor in the source, so its members land at their stock poses; scale unused
};

// A spawn orb's landing point (combat), moved into the room and labelled in the Hierarchy. The orb's
// approach locators beside it move by the same offset; its mini-map marker stays.
struct TemplateEntry {
    std::string      label;       // "Blue entry 1"
    u64              locator{};   // the orb's destination
    Vec3             pos;         // where the map puts it; it keeps the source's rotation
    std::vector<u64> followers;   // the orb's other locators within kEntryFollowRadius of it in the source
};
inline constexpr f32 kEntryFollowRadius = 10.f;   // the mini-map marker sits 38 m or more away

// An authored graph a map starts with: graphs/<file> beside the template, stored under the file's stem and attached
// to the kept actor `host` under the component name the graph declares (its `instance` row).
struct TemplateGraph {
    std::string file;
    u64         host{};
    friend bool operator==(const TemplateGraph&, const TemplateGraph&) = default;
};
struct TemplateGraphRecipe {
    std::string_view file;
    u64              host{};
};

struct MapTemplate {
    std::string                key;           // "blank_arena": the file's stem
    std::string                title;         // "Blank arena"
    std::string                description;   // the wizard's three sentences: what it is,
    std::string                contents;      // what it holds (names every kit's title),
    std::string                next;          // and what to do with it
    std::string                mode;          // a gameplay preset key: arena, combat, social
    std::string                source;        // the stock level it is cut from
    std::string                parent;        // the parent level a new map starts under
    std::string                stock_name;    // the level name the game runs its sub-mode under without the map loader; empty: source
    Aabb                       box;           // the room's inside
    codecs::ChartDensity       chart;         // the source's measured lightmap chart density
    std::vector<TemplateKit>   kits;          // inserted in order (a requires-kit after the kit it requires)
    std::vector<u64>           keep;          // the shell: nodeids of the source's actors a map keeps, ascending
    std::vector<u64>           omit;          // the source's copies of what the kits supply: the level opens without them, ascending
    std::vector<TemplateEntry> entries;       // blue then orange, each numbered from 1
    std::vector<TemplateGraph> graphs;        // attached after the kits, in order
    std::string                lighting_refused;   // why the source's lighting cannot bake; the wizard greys the template
    std::string                lighting;      // the map's own bake settings over the '*' law, "key=value;..."
    std::string                warning;       // what does not work yet in a map made from it
    // "core": a true blank. The shell is only what the engine needs to load and spawn, and the map gets an open
    // floor and the sun instead of the room. Empty: the full shell, everything of the source that draws nothing.
    std::string                shell;
    // A starter's steps: an agent batch (ec_edit arguments) in folder/<ops>, run after the template is built and
    // before the history starts. Empty: a plain template.
    std::string                ops;
    std::filesystem::path      folder;        // where read_template found it; `graphs` files are under folder/graphs
};

// What make_templates derives each template from.
struct TemplateRecipe {
    std::string_view key;
    std::string_view title;
    std::string_view description;
    std::string_view contents;
    std::string_view next;
    model::gameplay::Mode mode;
    std::string_view source;
    std::span<const std::string_view> kits;   // inserted in this order
    std::string_view lighting;          // MapTemplate::lighting
    std::span<const u64> surround{};    // drawn source pieces the shell keeps (the arena's goal rings and backing dishes)
    std::span<const u64> entries{};     // the spawn orbs' destination locators, each team's three: TemplateEntry
    std::string_view stock_name{};      // MapTemplate::stock_name
    bool             core_shell{};      // MapTemplate::shell "core": a true blank
    std::span<const TemplateGraphRecipe> graphs{};   // MapTemplate::graphs
    std::string_view ops{};             // MapTemplate::ops: a file of data/templates/starters
};
// The blank templates: one per BlankKind and start (new_map_choices).
std::span<const TemplateRecipe> template_recipes() noexcept;
// The starters: a blank's recipe under its own key and words, plus the steps in its ops file. make_templates writes
// them, with their ops files, to <templates>/starters.
std::span<const TemplateRecipe> starter_recipes() noexcept;
inline constexpr std::string_view kStartersFolder = "starters";

// The blank an opened map file was made from, with the lighting settings a new one gets, when the file proves it: the look bit no
// game level has, and a new map's own fill lamp still in its place.
std::optional<std::pair<std::string_view, std::string>> blank_it_was_made_from(const model::Document&, std::string_view source);

// The stock level name a map from `t` takes for players without the map loader: its stock_name, else its source.
const std::string& no_loader_name(const MapTemplate& t) noexcept;

// What the New Map wizard shows under a template's title: its description, contents and next step as
// three short paragraphs, or, when its source level cannot bake, why it cannot be picked.
std::string template_choice_text(const MapTemplate&);

// Derives `recipe`'s template from the open session, which must hold its stock source unedited. `kits` is
// data/kits as kits::read_kits reads it; every recipe kit must be in it.
Result<MapTemplate> derive_template(const EditorController&, const TemplateRecipe&, std::span<const kits::Kit> kits);

void                write_template(std::ostream& out, const MapTemplate&);
Result<MapTemplate> parse_template(std::string_view text);
Result<MapTemplate> read_template(const std::filesystem::path&);
// Every *.tsv under `folder`, by file name; a file that does not parse is reported, not skipped silently.
std::vector<Result<MapTemplate>> read_templates(const std::filesystem::path& folder);
// read_templates of `templates_folder`/starters.
std::vector<Result<MapTemplate>> read_starter_templates(const std::filesystem::path& templates_folder);

// Runs a starter's ops (MapTemplate::ops) on the map create_from_template has just built. A step that fails or that
// this build lacks is skipped and named in a Warning; the map is still created. Registered by app/starter_ops.cpp.
using TemplatePostCreate = std::function<Status(EditorController&, const MapTemplate&)>;
void set_template_post_create(TemplatePostCreate);
// The steps of its starting map the open map was made without, in their own words. Forgotten when a map is opened.
void                         note_skipped_starter_step(const EditorController&, std::string step);
std::span<const std::string> skipped_starter_steps(const EditorController&);
// EditorController::start_history_here for a map just made: that call counts as another document, and the skipped steps stay.
void                         start_new_map_history(EditorController&);
// Told when a template no longer matches the game data (TEMPLATE.STALE and the like), so the editor can rebuild the
// templates from the user's game files. Registered by the shell.
void set_template_stale_handler(std::function<void()>);
void report_template_stale();

// Must-fail switches for templates5_tests: run a starter's steps after the history starts (Undo strips them), or
// refuse the whole map when one step fails.
enum class StarterMutant : u8 { None, OpsUndoable, RefuseOnStep };
inline StarterMutant g_starter_mutant = StarterMutant::None;

// The actors a player meets in `mode`, which the room must hold: the spawns in play, and every goal,
// disc, trigger and combat objective (capture volume, payload, payload track).
std::vector<ActorId> gameplay_actors(const model::Document&, model::gameplay::Mode);
// Those of them standing outside `room`. A blank map is refused when this is not empty.
std::vector<ActorId> outside_room(const model::Document&, model::gameplay::Mode, const Aabb& room);

// The box's mesh: six inward-facing faces, split into tiles of about four metres.
model::MeshBody box_mesh(const Aabb& inside, bool outward = false);

// Creates `map_name` from the template: opens its source from `corpus` without the `omit` actors, names the
// map, sets the mode and `parent`, adds the box, deletes the rest outside the shell with the guarded Delete, removes the source's world
// (codecs::remove_stock_world) so its collision, PVS and lighting come from the map's own objects, inserts
// each kit with EditorController::add_kit (KitFill::All; kits from data/kits as add_kit finds them) and
// moves each entry (TemplateEntry) into the room as one Move and labels it in the Hierarchy, and
// stores the template's lighting row as the level's law. The result is an unsaved map whose undo history
// starts after the template. Needs the controller's edit ops.
// `strip_inherited_sound` removes the sound emitter and ambient sound rows the source level made (IH); kit
// sound rows and the rows on a script host stay. Only tests turn it off, to show the strip is what empties those tables.
Status create_from_template(EditorController&, const std::filesystem::path& corpus, const MapTemplate&,
                            std::string_view map_name, std::string_view parent, bool strip_inherited_sound = true);

// The round script of the game's capture point or payload.
bool is_combat_objective(u64 script);
// The script hears that a combat round's time is up and sends one of the events that name the winner.
bool names_winner_at_time_up(const script::AuthoredGraph&);
// The game's combat rules only announce that the time is up; the objective's script names the winner. True for a map
// that runs those rules with no script that hears it: its match stays in play at 0:00.
bool nothing_ends_combat_round(const model::Document&, const script::GraphStore&, std::string_view map_name);
// Gives such a map a script that ends its match: the objective's own round script where the map holds the game's objective,
// else the blank's deathmatch round, which goes by kills. That one sits in the slot an objective's script takes over.
// Does nothing where the slot holds another script. A round the clock decides then gets its time limit (limit_clock_round).
Status complete_combat_round(EditorController&);
// A combat map without an objective, whose script names the winner when the time is up: nobody wins before that. False for
// rules of the maker's own, and for a chosen combat mode, which has an objective.
bool clock_decides_round(const EditorController&);
// How many seconds such a round lasts while its time limit is off; empty for every other map.
std::optional<double> unlimited_clock_round(const EditorController&);
// Gives such a round 10 minutes. A limit the maker set stays, and so does every other map.
Status limit_clock_round(EditorController&);
// Takes those 10 minutes out again, and the changed mode with them if nothing else was changed. True if they were there; a
// limit the maker typed isn't.
bool take_back_editor_limit(model::mode::ModeSpec&, model::rules::Edits&, std::string_view level_name);

// Each CR type the document's actors carry (platform suffix included), with how many components carry it, by name.
std::vector<std::pair<std::string, u32>> component_census(const model::Document&);
// What a true blank must not carry from its source level, one line each: an actor that is neither of `from_source`
// (the nodeids it kept from the source) nor a piece of a kit instance nor its floor; an actor of `from_source` with a
// visible scenery-only component (particles, decals, glow cards, posters, occluders, screens and UI pages), except a
// mode-required host or an actor a kept script needs (script_required_actors); lights other than the new
// sun and its fill light, or with runtime fog or a shaft; the source's light volumes; and
// the source's reflection probes. Empty for a clean true blank; create_from_template refuses a core-shell map otherwise.
std::vector<std::string> donor_content(const model::Document&, std::span<const u64> from_source, std::span<const kits::Kit> kits,
                                       const std::filesystem::path& corpus, std::string_view source);
// The source actors a true blank made from `source` keeps although they carry scenery types, because its mode
// does not load without them, and those of them the document lacks.
std::vector<u64> mode_required_hosts(std::string_view source);
std::vector<u64> mode_required_missing(const model::Document&, std::string_view source);
bool             is_mode_required_host(u64 nodeid);
// The actors the scripts in `doc` name by parameter (CScriptCR actordata.actor_name). A script finds them as it
// runs, so a true blank keeps them whatever they carry: a combat spawn point's sound locator and spawn effect.
std::unordered_set<u64> script_parameter_targets(const model::Document&);
// The actors a true blank keeps whatever they carry because its scripts need them, the rule kept_nodeids keeps them
// by: those the scripts name by parameter, those the scripts' DLLs name, and the hosts running a script whose DLL
// names one of `source`'s kit goals (the goal explosion and its sound, which react to the goal scoring).
Result<std::unordered_set<u64>> script_required_actors(const std::filesystem::path& corpus, const model::Document&,
                                                       std::span<const kits::Kit> kits, std::string_view source);
// A name a running script of `made` resolves as it starts, which `made` lacks: an actor (`component` zero) or a
// component of a present actor. The game logs "Scriptnode can't find actor/component" for each.
struct ScriptTargetMiss {
    u64      host{};    // the actor running the script
    u64      asset{};
    u64      actor{};
    Symbol64 component{};
    bool     operator==(const ScriptTargetMiss&) const = default;
};
// What the scripts on in `made` name that `source` has and `made` does not: their actordata targets, the actor
// names compiled into their DLLs (nodeids and actor-table aliases), and the components of those actors and of the
// host whose names the DLL holds. Empty when `made` keeps every script target it inherited from `source`.
Result<std::vector<ScriptTargetMiss>> script_target_misses(const std::filesystem::path& corpus, const model::Document& source,
                                                           const model::Document& made);
// What script_target_misses reads from `source` and the corpus, kept between calls: valid for one source document only.
// With it a repeat call costs one pass over the two documents; the DLLs are read once per script asset.
struct ScriptTargetCache {
    struct DllNames {
        std::unordered_set<u64> components;   // the source component names the DLL holds
        std::vector<u64>        actors;       // the source actors it names
    };
    std::optional<std::unordered_map<u64, u64>> actor_of;   // script_actor_names(source)
    std::unordered_set<u64>                     component_names;
    std::unordered_map<u64, DllNames>           dlls;
};
Result<std::vector<ScriptTargetMiss>> script_target_misses(const std::filesystem::path& corpus, const model::Document& source,
                                                           const model::Document& made, ScriptTargetCache&);
// The stock scripts on in `doc` whose DLL names a sub-level `source` streams (dist::stock_level_companions), by
// asset. A true blank switches them off (persist::author_set_stock_script): they would load the source's lobby
// sections, and Play ships no copies of sub-levels nothing streams.
Result<std::vector<u64>> sublevel_streaming_scripts(const std::filesystem::path& corpus, const model::Document&,
                                                    std::string_view source);

}  // namespace echo::ui
