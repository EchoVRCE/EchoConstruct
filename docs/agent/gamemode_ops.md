# Gamemode ops

The mode.* ops one by one: their arguments, what they answer and how they refuse.

## Ops (one ec_edit = one undo step; dry_run, $refs work)
- `mode.template {key, family?}` sets the base; `mode.setting {key, value}` sets values (`seconds`, `target_score`), range-checked.
- `mode.rule {key, value}` / `{reset:key}` edits a balance rule; keys are `rule_fields` (`E_RULE_UNKNOWN`, `E_RULE_RANGE`), `spawn_timers|<key>` included (each with `group`).
- Make my copy of a settings file (the settings-file picker): `create {from:{settings_copy:{ids}}}`. The stock file the objects load becomes the map's own copy, "<file> (my copy)", and every object loads it, in one undo step; `value.file` names it. The game's file is never written.
- `mode.rules_source {level, drop_lost?}` (combat): the rules start from that level's settings file (read `rules_file`: `name` shipped, `source`, `sources`). Refusals `MODE.RULES_SOURCE.UNKNOWN`, `.FAMILY` (not combat), `.KIT`, `.EDIT_LOST` (ask before `drop_lost:true`). Read `teams`: `count`, `max_players`.
- `mode.basics {family?, submode?, variant?, gametype?, name?, team_size?}`; a rename keeps the graph. `gametype` is any legal name, exact case; `value.runs_as` names the identity the game runs it as (MODE.GAMETYPE.NOVEL warns for a name outside the game's table).
- `mode.part.add {pattern, args}`, `mode.part.set {id, args}`, `mode.part.remove {id}`. Actor args take `$refs` or `actor:<nodeid>`; a screen arg is `screens[].actor` (its first text) or a `screens[].elements` item. Refusals: `E_PART_UNKNOWN`, `_FAMILY`, `_ARGS`, `_SCREEN`. `value.part` is the new id; `value.proof` judges the part as Build places it.
- `mode.build {discard_edits?}` builds the graph. `value.proof` is `proven` or `unchecked` (plus unchecked nodes and a `warning`). `E_GRAPH_EDITED`: hand-edited graph; ask before `discard_edits:true`. `E_OWN_GRAPH`: the Rules graph is the user's own; ask before `replace_own:true` (builds beside it, the user's graph stays attached).
- `mode.unbuild {delete_graph?}` detaches the graph; `mode.reset {}` (Reset to Stock) drops preset, parts, rule edits, graph attachment.
- `mode.fix {codes?}` applies every finding's fix (drops parts the family can't run, gates ungated graphs, sets a free trigger's Enter event) but never builds (`value.left`).
- `mode.create {preset, family?, discard_edits?, replace_own?}`: applies a gamemodes.tsv preset's parts and rules, Builds if no part needs a pick (`value.next` names those). Presets: read `presets`, catalog `gamemode_presets`. Refusals: `E_NOT_FOUND`, `E_PRESET_FAMILY`, `E_GRAPH_EDITED`, `E_OWN_GRAPH`.
- `mode.scoreboard {screen}`: Make scoreboard on a `screens[].actor`, each score and clock part bound to its own text; a `GM.SCOREBOARD.*` refusal changes nothing.
- `mode.menu {screens, next?, back?}`: Make menu. The screens (in page order) get Next and Back buttons, copied from a stock button no level script answers or the named buttons, linked by `button_show_screen` parts; one undo step, a re-run adds nothing. Refusals (`GM.MENU.*`) change nothing. Build the mode afterwards.
