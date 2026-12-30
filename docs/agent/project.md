# Project: rules files, level settings, models, names

What the Level panel, Change model and rename do, as ops. Every write is one undo step and refuses as the panel does.

## The rules files: kind `rules`

The level's two rules JSON files are registry entities: `rules:map_settings` and `rules:arena_rules`.
`{"k":"find","kinds":["rules"],"fields":["*"]}` lists every number and boolean in them by its `|` path (for
example `round_time` or `spawn_timers|blue`). The values the rules table knows are editable with its range; the
rest are read-only (`why_readonly` says so), because an edit to them would not survive a save.

- `{"op":"rules.set","file":"arena_rules","path":"round_time","value":300}` sets one value.
- `{"op":"rules.set","file":"map_settings","fields":{"a|b":1,"c":true}}` sets several; all are checked first, so a
  bad one changes nothing.
- `"value":null` puts the stock value back.
- Refusals: `E_FIELD_RANGE` (outside the table's range), `E_FIELD_UNKNOWN` (the file has no such path),
  `E_FIELD_READONLY` (outside the table), `E_FIELD_TYPE`.

## Level settings: kind `level`

One entity, id `level`: `level_name` (read-only), `map_name`, `parent_level` (r14_glb_global_mp or
mpl_combat_war_room), `game_mode` (a preset key such as arena, combat, social; a level with no parent also takes the
preset's parent, as the panel does), `gametype` (read-only; `mode.basics {variant}` sets it), `backdrop` (own,
none, or a level with a backdrop of its own), `environment_light` (true starts from what the map bakes with now),
`launch_arguments` (the map's own start options for Play: `-noovr`, `-windowed`, `-capturevp2`; `""` for none. Any other
option is refused: the user types those into Settings. Not in Undo),
`thread_scratch_mb`, `physics_stack_mb`, `stack_max_allocs`.

- `{"op":"level.set","fields":{"map_name":"hangar_duel","game_mode":"combat"}}`
- A map name uses lower-case letters, digits and `_`, starts with a letter (`E_FIELD_RANGE` otherwise).

## Change model: `model.swap`

`{"op":"model.swap","ids":"$crates","model":"0x8c3e51b2a0d4f7e1"}` places each static prop again from `model`; its
bounds, collision and lighting follow. The model must be a static model of this level or one the Change model
picker offers from another level (`E_MODEL_UNKNOWN`); a target without a Static model card refuses (`E_NOT_STATIC`).

## Make movable, doors and platforms: `prefab.apply`

`{"op":"prefab.apply","id":"$door","prefab":"movable"}` turns an imported Static model into a moving one (collision
follows, network id), in one undo step, keeping its id (`model.movable` is the older alias). `"prefab":"door"` and
`"prefab":"platform"` make it a working door or lift on any map; `ec_read {"k":"catalog","domain":"prefabs"}` lists
the prefabs and their args. Doors and the `door` starter: `ec_docs {"topics":["doors"]}`.
`{"op":"prefab.save","id":"$door","name":"Slow gate","scope":"project"}` saves that object as a prefab Make into lists (`"scope":"user"`: every project; a taken name is `E_EXISTS` unless `"replace":true`). It writes a file, not the level.

## Names and lights

- `{"op":"rename","id":"a:12","name":"west_gate"}` sets an object's display label (its nodeid never changes; `""`
  restores the generated name). `{"op":"rename","id":"l:<handle>","name":"stage_key_light"}` renames a light.
- Lights take `l:<n>` handles (from `find {kinds:["light"]}`) in `transform` (pos, move, yaw, turn; no scale),
  `delete` (lights and objects in separate ops) and `create {from:{copy_of:"l:<handle>"}, at:[x,y,z]}`. An `l:` handle comes
  from the same table as `a:` handles: it names the same light in every session of that level, and its number is not
  the `#<n>` an unnamed light shows.

## Any level JSON file: `file`, `file.set`

The File Editor's whole-file edits. `{"k":"file"}` lists the level's rules list and every edited file (hash, name,
edited); `{"k":"file","hash":"0x..."}` reads one (the edited text, else the game's copy; any JSON file a card names
by hash works). Edits are saved beside the project and ship on export; the game folder is never written.

- `{"op":"file.set","hash":"0x...","edits":[{"old":"\"max_players\": 8","new":"\"max_players\": 10"}]}`: each
  `old` must occur exactly once (`E_EDIT_MATCH`).
- `{"op":"file.set","hash":"0x...","text":"..."}` replaces the whole text; `{"revert":true}` puts the game's copy
  back. The result must be strict JSON (`E_JSON` gives the line and column).

## Cards: `remove_component`

`{"op":"remove_component","id":"a:12","component":"Spawn point"}` takes a card off, as Details does.

## Host level: `level.host`

`{"op":"level.host","host":"<stock level>","replaces":"<its sub-level>"}` loads the map inside a host, as Level does; `"host":""` returns to the map's own level. It is a project setting: Undo does not revert it, so it runs alone (not in a batch).


## Damaged origin records: `origins.rebuild`

`{"op":"origins.rebuild"}` is Settings > Advanced > Repair the notes on objects, the Fix on PRJ.ORIGINS.REFUSED and PRJ.ORIGINS.DAMAGED: one undo step that only adds records. The value counts what was kept, recognised and left unproven; while `publishes_again` is false, Export warns and Publish is refused.
