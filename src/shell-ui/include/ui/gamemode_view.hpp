#pragma once
// F9 G7 (F9_FULL_DESIGN 4.6): what the Gamemode page shows, UI-free, so the page selftest drives the same gestures
// the page's buttons call. The view only reads: presets (G2) or the first-slice mode templates, the parts and their
// proof status (P8), the win sentence and the mode findings with their fixes (G4), the mode graph's state (G3). Every
// gesture goes through those APIs; nothing here decides a check or builds a graph itself.
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/distribution/identities.hpp>
#include <echo/document-model/game_rules.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo_contracts.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/preflight.hpp>

#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::ui {
class EditorController;
}

namespace echo::ui::gamemode {

// One row of the page's mode picker: a preset when presets are available, else a first-slice mode template.
struct ModeOffer {
    std::string              key, title, sentence;
    std::string              submode;   // a combat preset's sub-mode; "" for none
    bool                     preset{};
    bool                     available{};
    std::string              why_not;   // when not available
    script::PatternStatus    status;    // the tier of what Build would generate
    std::vector<std::string> notes;
};

// An element a screen arg can name, as the full literal the picker writes.
struct ScreenChoice {
    foundation::KeyText literal;   // "actor:<nodeid>|<component>|<element>"
    std::string label;     // the element's name, with its component when the object has several screens
};
struct PartArgView {
    std::string name;
    std::string kind;          // "actor", "screen", "event", "value", "team", or the pin type's name
    foundation::KeyText literal;   // "" when unset (the pattern's default applies, if it has one)
    std::string fallback;      // the default's text; "" when the page must pick it
    std::string object_kind;   // actor params with kind=: what "Create" would add
    bool        required{};    // no default
    bool        button{};      // a screen arg read by a press (R15PointerInteractStateExpression): it names a button
    std::vector<ScreenChoice> choices;   // a screen arg set to an object: its text elements, or its buttons; a value arg: the values
    std::string value_class;   // a value arg: the read node it needs (R15NetInt, R15NetReal)
    bool        hears{};       // an event arg the part waits for
    bool        sound{};   // a `sound` param: picked by name from the game's sound list (sound_events)
    std::string note;      // an event arg that no object sends: kNoSender
};

struct PartView {
    u32                      id{};
    std::string              pattern, title, sentence;
    bool                     known{};     // the pattern is in the library
    bool                     display{};   // shows something on a screen (a screen param): the page's UI section
    script::PatternStatus    status;
    std::vector<PartArgView> args;
};

// An event an event arg can pick: one something on the level sends.
struct EventChoice {
    u64         event{};   // the event's hash
    std::string persisted_literal() const;   // what set_part_arg stores: the event's persisted spelling
    std::string label;     // the event's name, then who sends it ("zone_blue: trigger volume enter")
    bool        object{};  // a trigger volume or a button on the level sends it
};
// An authored graph attached on the level, with its proof tier (the mode graph included).
struct LevelGraph {
    std::string           name;
    bool                  mode_graph{};
    script::PatternStatus status;
    std::string           label;   // graph_display_name(name)
};
struct PatternChoice {
    std::string key, title, sentence;
    bool        display{};
    bool        offered{true};   // false: greyed, `why` says why (part_offer)
    std::string why;
    std::string_view note;       // evidence::kNotTestedNote, or empty
};

struct GamemodeView {
    model::mode::ModeSpec         mode;
    std::string                   current_offer;   // the preset it started from, else its template, else ""
    std::vector<ModeOffer>        offers;
    std::string                   unavailable;     // why the picker is empty (no starters, presets refused)
    std::string                   win;
    std::string                   runs_as;         // the identity the game runs the mode as (runs_as)
    std::vector<PartView>         parts;
    std::vector<PatternChoice>    addable;         // patterns offered on the family
    std::vector<std::string>      picks;           // "<part>: <arg>" for each required arg still unset
    std::vector<EventChoice>      events;          // trigger volume and button events first, then script sends
    std::string                   base;            // the base starter's title; "" for none
    std::vector<std::string>      base_settings;   // "<label> = <value>" per starter setting
    std::vector<LevelGraph>       graphs;          // every authored graph attached on the level
    std::vector<PreflightFinding> issues;          // MODE., VAL.MODE. and SCR. findings, as preflight orders them
    std::size_t                   to_fix{};        // issues that stop the export, or a part from ever running
    GraphState                    graph{GraphState::NotBuilt};
    std::optional<script::PatternStatus> logic;    // the attached mode graph's tier, when one is attached
    bool                          presets{};       // offers are G2 presets

    // Complete (R6): no blocking mode, mode-validation or script finding, and every part runs; unchecked parts are acknowledged at the gate.
    bool complete() const noexcept { return to_fix == 0; }
};

// The view of the controller's mode, rebuilt only when an edit, an undo or a graph edit changed what it reads; the
// reference stays valid until the next call. Not thread-safe: the UI thread and the selftest call it.
const GamemodeView& gamemode_view(const EditorController&, const script::GraphStore*);
// The offer `mode` started from, null for none. Unlike the view it reads none of the map's objects, so a line that is
// on screen all the time may ask.
const ModeOffer* started_from(const EditorController&, const model::mode::ModeSpec& mode);

// A canvas keeps an added element only as its hash. These are the names the mode knows for them, by hash: each part's
// scoreboard pair and every element a screen arg names. Pickers and the screen_elements read show these names.
std::unordered_map<u64, std::string> known_element_names(const model::mode::ModeSpec&);

// "actor:<nodeid 16 hex>", the literal actor and screen args take.
foundation::KeyText actor_literal(const model::Actor&);
// The object a part arg's "actor:" literal names, as the page shows it: its name, never the literal.
std::string literal_actor_label(const model::Document&, const foundation::KeyText& literal);

// What a screen arg can name on `screen`: its text elements, or its buttons for a button arg.
std::vector<ScreenChoice> screen_choices(const model::Document&, const model::Actor& screen, bool button);
// The element combo's preview for `arg` (its choices not empty): the chosen element, or what an unmatched literal means.
std::string screen_element_shown(const PartArgView& arg);
// What "Use selected" writes: the actor-only form when the screen has at most one candidate (with none, Make
// scoreboard adds the text), else the first candidate's full form, so the picker shows which element it is.
foundation::KeyText screen_pick(const model::Document&, const model::Actor& screen, bool button);
// The other screen objects showing the very canvas copy `screen` shows: a scoreboard added to it would show on them
// too. Empty while it shows the stock canvas, since the first edit gives it a copy of its own.
std::vector<std::string> screens_sharing_page(const model::Document&, const model::Actor& screen);
// A stock Text prim to copy, for the canvas `source` copies: (canvas, prim). The page passes the canvas card's donor
// search; nullopt when no stock canvas has one.
using TextDonor = std::function<std::optional<std::pair<u64, u32>>(u64 source)>;
struct ScoreboardMade {
    std::size_t added{};     // elements added; 0 when every one was already there
    bool        stacked{};   // the canvas is narrower than two columns, so each label sits above its value
};
// "Make scoreboard" on `screen`'s first canvas: a label and a value text per score and clock part (scoreboard_plan),
// in the team colours, then each of those parts' screen arg set to its value element. The canvas edits and the mode
// change are ONE undo step. Re-running adds no element and sets the args again. Refused when the mode has no score or
// clock part, the object shows no canvas the editor can read, its canvas is shared (screens_sharing_page), no
// stock text can be copied, or the adds do not apply to the stock canvas bytes `stock_bytes` gives (the export's own
// apply, run first): each refusal changes nothing.
Result<ScoreboardMade> make_scoreboard(EditorController&, ActorId screen, const TextDonor&, const codecs::CanvasBytesLookup& stock_bytes);
// Buttons already on every page to use instead of added copies; "" adds a copy of a stock button.
struct MenuButtons {
    std::string next;
    std::string back;
};
struct MenuMade {
    std::size_t      added{};   // canvas elements added (buttons and their captions); 0 on a re-run
    std::vector<u32> parts;     // the button_show_screen parts linking the pages, in page order
};
// "Make menu": `screens` become pages in that order. Every page but the last gets a Next button that shows the page
// after it, every page but the first a Back button that shows the page before it, each with a caption above it; a
// button_show_screen part per button links them. The buttons are copies of a stock button no script of this level
// answers (screen_edits::stock_button_donor), laid out in each page's own size, or the named buttons. The canvas edits
// and the parts are ONE undo step; a re-run adds no element and no part. Refused (nothing changes): fewer than two
// pages (GM.MENU.ONE_PAGE), a page that is no pressable screen with a readable, unshared canvas, a named button a
// script of this level answers (GM.MENU.DONOR_SCRIPTED), no stock button to copy (GM.MENU.NO_BUTTON_DONOR).
Result<MenuMade> make_menu(EditorController&, std::span<const ActorId> screens, const MenuButtons& named = {});
// The page's gestures. Each is one undo step through the existing APIs.
// A preset (apply_preset: its parts, rules and Build when nothing needs a pick) or a mode template. `discard_edits`
// rebuilds over a hand-edited mode graph (the preset's MODE.GRAPH.EDITED refusal, offered again with this set).
// `replace_own` builds beside the user's own Rules graph (the GM.BUILD.OWN_GRAPH refusal, offered again with this set).
Status apply_offer(EditorController&, script::GraphStore*, std::string_view key, bool discard_edits = false, bool replace_own = false);
// The pattern appended as a part with the next id and its defaults; refused when the family is not offered it.
Status add_part(EditorController&, std::string_view pattern, std::vector<model::mode::PartArg> args = {});
// The one rule for whether a pattern may be added as a part of a mode of `family` (3.12 H3): the family offer
// (script::patterns_for ... .available, with its sentence), then evidence::template_gate(true, key).
// `code`: "" when offered, else "GM.PART.FAMILY", "GM.PART.NOT_OFFERED" (why = the gate's why) or
// "GM.PART.UNKNOWN" (`pattern` null). Add part, mode.part.add and the menu builder call it; presets and mode
// templates are held to it by the fw_parts data check (J6).
struct PartOffer { const script::Starter* pattern{}; bool offered{}; std::string code, why; };
PartOffer part_offer(const script::StarterLibrary&, std::string_view family, std::string_view pattern);
// GM.PART.ONE_PER_MODE when `spec` already holds a part of a one-per-mode pattern (level_music), else nullopt.
std::optional<Diagnostic> one_per_mode_refusal(const model::mode::ModeSpec&, std::string_view pattern);
// A `sound` param's value (3.12): the real name of an event in the editor's sound catalogue, in any case.
// GM.PART.SOUND_UNREAD while the catalogue is not read or empty, GM.PART.SOUND_UNKNOWN for a name it lacks.
// add_part, set_part_arg and the agent's mode.part.add and mode.part.set all ask it.
std::optional<Diagnostic> sound_name_refusal(std::string_view name);
// An event argument given by its short name ("point_zone_in") takes the event's whole name ("<map>/point_zone_in"),
// as set_part_arg and add_part store it. Refuses a short name several events have, with their names.
std::optional<Diagnostic> name_event_args(const EditorController&, const script::Starter&, std::span<model::mode::PartArg>);
// 3.12 edge case: the event params of `part` whose event no object, button or script on the level sends, from the
// cross-reference the page's event picker reads (mode_events); the game's stock rules events count as sent. The
// page shows kNoSender on each such row and ec_read gamemode lists the same sentence.
inline constexpr std::string_view kNoSender = "No object sends this event";
std::vector<std::string> unsent_event_args(const script::Starter&, const model::mode::ModePart&, const script::EventRegistry&);
// J6 routes 4 and 5: every `part` row of `presets_tsv` (data/modes/gamemodes.tsv) and every mode template
// (mode_templates() over each preset family) that the gate rule gates and whose evidence is not V, one line each by
// real name. Presets and templates ship, so the fw_parts data check fails the build on any line.
std::vector<std::string> gated_shipped_parts(std::string_view presets_tsv, const script::StarterLibrary&);
// "Show live value...": a value_text (int), value_clock (real) or value_seconds (a seconds row) part writing `value` or own:<own_name>
// into the text element `screen` (actor:<nodeid>|<component>|<element>), in one undo step.
Status add_value_part(EditorController&, const script::PublishedValue* value, std::string_view own_name, std::string_view own_class,
                      const foundation::KeyText& screen);
// The part's arg set to `literal`; "" removes it, so the pattern's default applies.
Status set_part_arg(EditorController&, u32 part_id, std::string_view arg, const foundation::KeyText& literal);
Status rename_mode(EditorController&, std::string_view name);
// The gametype Play starts and the map file lists first (ModeSpec::gametypes[0]); refused when the map file cannot
// hold it. A novel name is kept and raises MODE.GAMETYPE.NOVEL.
Status set_mode_gametype(EditorController&, std::string_view gametype);
// W3-ERR-MODE: names and values that would refuse are made legal instead.
// `text` with each run of characters a mode name (or, with allow_dot, a gametype) cannot hold turned into one '_',
// cut to 63; "" when `text` holds no legal character at all. A legal name comes back unchanged.
std::string legal_mode_name(std::string_view text, bool allow_dot);
// The name made legal (from the level's name, else "custom_mode", when nothing of it is left) and every gametype
// made legal, with the empty and repeated ones dropped. Returns how many things changed.
std::size_t heal_mode_identity(model::mode::ModeSpec&, std::string_view level_name);
// Every mode setting and rule edit outside its range set to the nearest end (whole numbers rounded). Returns how many.
std::size_t clamp_mode_values(model::mode::ModeSpec&);
// The GiveModeName and ClampRuleValue fixes (app/mode_fixes.cpp registers them): one undo step, refused when
// there is nothing to change.
Status give_mode_name(EditorController&);
Status clamp_rule_values(EditorController&);
// Each gametype the game does not know (MODE.GAMETYPE.NOVEL) swapped for the family's public stock gametype,
// repeats dropped. Returns how many changed; 0 when the family has no public row.
std::size_t use_stock_gametypes(model::mode::ModeSpec&, std::span<const dist::Identity> identities);
// The spawn points blue and orange still need to hold team_size players each (MODE.SPAWNS.SHORT); {0, 0} on social
// or with no team size.
std::array<u32, 2> team_spawn_shortfall(const model::mode::ModeSpec&, std::span<const model::gameplay::Spawn>);
// RULES.MERCY_ORDER: the private mercy lead raised to the public one, both read through `edits` over the stock
// arena body. The edit is dropped when the raised value is the stock one. Returns how many edits changed.
std::size_t order_mercy_leads(std::string_view stock_arena_body, model::rules::Edits& edits);
// The range a spawn id that names no team (VAL.SPAWN.BAD_ID) moves to: the team with fewer spawn points, blue on a
// tie; the social range when the level's spawns are all social.
u32 rehome_range_start(std::span<const model::gameplay::Spawn>);
// The UseStockGametype, FillTeamSpawns and SetParentLevel fixes (app/mode_fixes.cpp). SetParentLevel sets the parent
// the combat checklist names; with none named it gives each team without a spawn point one of its own.
Status use_stock_gametype(EditorController&);
Status fill_team_spawns(EditorController&);
Status set_spawn_parent(EditorController&);
// The finding's fix (apply_fix).
Status fix_issue(EditorController&, const PreflightFinding&);
// Why Build would refuse, read from the live mode build_mode plans from: what the page shows on its Build button.
std::optional<Diagnostic> build_gate(const EditorController&);
// plan_mode_graph then build_mode_graph; `discard_edits` rebuilds over a hand-edited graph.
Status build_mode(EditorController&, script::GraphStore*, bool discard_edits, bool replace_own = false);
Status unbuild_mode(EditorController&, script::GraphStore*);
// The family's stock mode: no preset, template, parts or sub-mode, every rule edit dropped, the mode graph detached
// (kept in the store when edited by hand). One undo step.
Status reset_to_stock(EditorController&, script::GraphStore*);

namespace detail {
// Must-fail lever for gamemode_page_tests: fix_issue answers ok without applying the fix.
enum class ViewMutant : u8 { None, FixNoop, NoEventPicker, ScoreboardActorOnly, NoScreenChoices, ScoreboardSkipTrial,
                               MenuSelfLink, MenuAcceptScriptedDonor, ResetKeepsGraph, BuildGateStoredSpec };
void set_view_mutant(ViewMutant) noexcept;
// Must-fail levers for mode_heal_tests.
enum class ModeHealMutant : u8 { None, NameKeepsEmpty, NoClamp, FindingsNoFix, NovelKept, NoTeamFill, LeadsUnordered, RehomeBlue };
inline ModeHealMutant g_mode_heal_mutant = ModeHealMutant::None;
std::size_t view_rebuilds() noexcept;   // how often gamemode_view rebuilt: the cache test reads it
// Must-fail levers for fw_parts_tests (3.12): a route that checks only the family offer, part_offer without the
// evidence gate, a Build that writes no records, an Unbuild that keeps a recorded Current graph, any sound name taken,
// no GATED_KEPT notice, a copy rebuilder blind to hand edits, no "No object sends this event".
enum class PartsMutant : u8 { None, OfferIgnoresGate, GuiFamilyOnly, AgentFamilyOnly, ReadFamilyOnly, MenuFamilyOnly,
                              BuildNoRecords, UnbuildKeepsRecorded, ShippedCheckSkipped, RecogniserFixedTypes,
                              SoundAnyName, KeptSilent, RebuilderIgnoresEdits, UnsentSilent, ViewIgnoresGate,
                              OnePerModeIgnored };
void        set_parts_mutant(PartsMutant) noexcept;
PartsMutant parts_mutant() noexcept;
}  // namespace detail

}  // namespace echo::ui::gamemode
