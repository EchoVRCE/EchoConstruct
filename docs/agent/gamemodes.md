# Playbook: gamemodes

Build and check a custom gamemode on any map: base, rules, teams, parts, gametype, scoreboards.
## Model
- Family `arena`, `combat` or `social` (runs no mode logic); combat sub-modes `capture_point`, `payload` (empty = deathmatch).
- Kind: Stock, Modified stock (rule edits), or Custom: a round-ending base (`round_timer`, `first_to_n`) plus parts (patterns with args: scoring, timer, screen score, clock or value, message, button).
- Build writes one mode graph, the Rules graph; each rules request is server-gated (isserver), display parts run everywhere.
- Rules files: arena `mp_arena_rules`, combat `<level>_map_settings`; on combat `mode.rules_source` starts from another level's file.
- Teams: always 2 (Blue, Orange). `2 x team_size` above `teams.max_players` (16) warns MODE.TEAM_SIZE.
## Can and cannot
- Can: any family identity, any rule field value, parts or an own Rules graph or both, own net values, screens showing published or own values.
- Cannot (no engine code): more than 2 teams, per-player score, no-respawn elimination, a new engine identity, own spawn rules, a mode that turns the stock rules off (parts add to them), a live combat score through the stock score.
Say so when the user asks for one of these; offer the nearest thing that exists.
## Read first
`ec_read {"reads":[{"k":"gamemode"}]}` gives `summary`, `win_sentence`, `status` (`complete`/`N to fix`), `settings`, `rule_fields` (with `group`), `rule_edits`, `rules_file`, `teams`, `runs_as`, `parts` (id, pattern, args, authority, proof), `patterns` (family's: params, `tier`, `authority`), `values`, `graph_state` (not_built, current, stale, edited, missing, legacy, orphan), `findings` (code, message, fix), `screens` (`actor`, `elements`: text elements as ready args), `screen_kind`, `templates`, `presets`.
## Ops
Every `mode.*` op with its answers and refusals: `ec_docs {"topics":["gamemode_ops"]}`. Screens, live values and menus: `ec_docs {"topics":["screens"]}`.
## Gametype and graphs
- `mode.basics {gametype}` sets the name Play starts (exact case); `runs_as` is the identity the game runs it as. A name outside the game's table warns MODE.GAMETYPE.NOVEL: whether its rounds start is unchecked in game, so prefer the family's identity unless the user wants the new name.
- No parts and no settings: MODE.NO_RULES_GRAPH is a Warning (the stock rules run the map). Settings with no graph to read them: Blocking.
- A Rules graph the user authored refuses Build with E_OWN_GRAPH. Ask; `mode.build {replace_own:true}` builds the mode graph beside it, and the user's graph stays attached as a level graph.
- GM.VALUE.WRITE_RACE (Warning): a graph writes a published value the stock rules also write.
## Proof and Play
- Until the proof ledger lands, parts with logic read `unchecked` (exports with a warning; tell the user it needs a play-test), so `guard.require_proof:"proven"` fails: use `guard.max_new_errors`, report `tier` and gaps.
- Play of a built mode is unconfirmed in game: never claim it works before the user plays it.
- Combat has no score-increment event: no king-of-the-hill scoring. `clock_text` works on combat (rules publish game_timer, end the round at 0).
- Preset `timed_score_combat`: combat `first_to_n` (server-gated, reads blue_score/red_score, sends nevt_force_start_end once), `clock_text`, two `score_text`; scores are round wins; in-game end unchecked.
## Example: first to 5, 5-minute rounds, scoreboard (family from the read)
```json
ec_read {"reads":[{"k":"gamemode"}]}
ec_edit {"ops":[{"op":"mode.template","key":"first_to_n","family":"<family>"},
{"op":"mode.setting","key":"target_score","value":5},
{"op":"mode.part.add","pattern":"round_timer_end","args":{"seconds":300}},
{"op":"mode.part.add","pattern":"score_text","args":{"team":"blue","screen":"<screens[0].actor>"}},
{"op":"mode.part.add","pattern":"score_text","args":{"team":"orange","screen":"<screens[1].actor>"}},
{"op":"mode.basics","team_size":4},{"op":"mode.fix"},{"op":"mode.build"}],"guard":{"max_new_errors":0}}
ec_read {"reads":[{"k":"gamemode"},{"k":"validate","intent":"play"}]}
```
Arena scores are goals; combat scores are round wins. No screen on the level: first `create {"from":{"kind":"<screen_kind>"},"as":"$scr"}`, then `"screen":"$scr"`.
Required objects: `ec_docs {"topics":["gamemode_parts"]}`.
## Rules
- Don't delete or rename the family's required objects, the rules actor, the mode host or the spectator camera.
- Change only the rules/settings the user named. Prefer stock requests (`nevt_force_end_round`, `nevt_increment_score_blue`) to replacing logic.
- Hand-written graphs: `ec_docs {"topics":["scripting"]}`.
