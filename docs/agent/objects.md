# Playbook: objects and templates

Prefer the top of the creation list.

## Ways to create (`create {from:{<source>}, at}`)
| Source | Use for | Notes |
|---|---|---|
| `{"kind":"Spawn point"}` | gameplay objects without a mesh: spawns, volumes, buttons, events | Object template: components on most stock examples are required. Meshed kinds are refused. |
| `{"spawn":"blue"}` | spawn points: `blue`, `orange`, `spectator`, `social` | Built as Add Spawn does. |
| `{"trigger":{"enter":"<event>"}}` | a trigger volume | Optional `enter` and `exit` name the events it sends (a new name is kept as a project event); later, `set_fields` on "Enter event" / "Exit event". |
| `{"teleport":{}}` | a teleport orb and destination | |
| `{"land_zone":{"zone":"arena"}}` | a land zone, `arena` or `combat` | |
| `{"ambient_sound":{"event":"0x0da43843"}}` | a looping sound from the game's banks | Ids from `{"k":"catalog","domain":"sounds"}`; starts at the stock audible distance. |
| `{"sound_point":{}}` | a point scripts play sounds on | |
| `{"light":{"kind":"spot","intensity":2}}` | a light: `point`, `spot` or `directional` | Built as Add Light does (a spot aims down, a sun pitches 50 degrees; `yaw` turns it). Optional `use` (`both`, `live`, `baked`) and any `light.set` field. Returns `l:<handle>`, find's handle (not the LightId); `light.set` takes the op's `$name`. |
| `{"kit":"arena_tubes"}` | a kit, as the Library's Kits drop inserts it | In the kit's own rotation at `at` (no `yaw`); a kit that needs one already placed lands with it. It adds only the pieces the level lacks; `"fill":"all"` refuses there instead. Value `{kit, objects, follows?, scripts?, components?}` (what it switched on or added); a kit that adds nothing is refused (E_NOTHING_CREATED); an unknown key lists the kits. |
| `{"stock":"button"}`, `{"stock":{"kiosk":"<title>","level"?}}` | Add Button; Insert Stock Kiosk | Button: `E_BUSY` (`retry_after`) while the first call surveys. `{"stock":"kiosk"}` lists kiosks. |
| `{"copy_of":"a:<n>"}` | an exact duplicate of a placed object | Keeps edits, links, team, part layout and light rotation; the pivot goes to `at` (origin-pivot mesh: source pivot plus offset); `yaw` adds to the facing. |
| `{"prop":"<name>"}`, `{"prop":{"name","level"?,"n"?}}` | a Library prop, placed as dropping it does | `{"k":"catalog","domain":"props"}` lists them; `level` picks among levels, `n` among repeats. |
Custom props from imported models: `create {from:{model:"<name>"}, at}`. Screens: `screen.new`. `{"k":"catalog","domain":"templates"}` lists the object kinds.

- `{"k":"bodies"}` lists what swaps the player's body (`ec_docs {"topics":["gamemodes"]}` for modes): land zones, launch tubes, and the carried body, equipment and bot rows.
## Components
- `set_fields {id, component, fields:{"<card label>": value}}` uses the card's labels and units; values are range- and enum-checked like the inspector.
- `add_component {id, system}` adds a component and the kind's other required ones; the kind's refusals (e.g. needs a model) fail the op.
- `light.set {id, fields}` edits a light's card (`ec_docs {"topics":["lighting"]}`).
- `display.set_slot {id, slot, item?}` sets what a cosmetic display shows in a slot, one undo step; without `item` it lists `shows` and `choices` (`"return":"full"`).
- `display.set_customization {id, fields}` sets an object's customization row: `chassismodel`, `lbracermodel`, `rbracermodel`, `boostermodel` (a model component or `"none"`), `priority` (1-10), `modelloadtime` (s); one undo step per field. `describe {"kind":"customization"}` lists the model choices; `body_row` lists body and equipment words (read only).
- `ambient_sound.set {id, event?, distance?}` changes an ambient sound (`ec_docs {"topics":["audio"]}`).
- `scene get` shows slot materials (`mats`) and a child's `parent` (the `reparent` handle), not card labels (an unknown `set_fields` label fails with E_FIELD_UNKNOWN, listing them).
- Only stock component types exist.

## Structure and selection
- `reparent {ids, parent}` keeps world transforms and refuses cycles.
- `delete {ids, confirm}`: only what you created or the user named.
- `key.bind {id, key}` gives an object you made a stable key; layouts bind keys for you. Keys survive save, reopen and crash recovery.

## Volumes
Trigger, checkpoint and kill volumes (damage per second) share the enter/exit event fields; capture volumes belong to capture point modes. Collision boxes and panels have "Stops" presets.

`trigger.action` sets what a trigger zone does without a script, `trigger.notices` whom it notices: players, or players and discs.

## Rules
- Put `key` on what you create so re-runs update it.
- Don't rename stock-named objects that wiring finds by name (`mp_echovr_actor`, goals, rules actor).

## Worked example (two-team map): blue and orange spawns plus a trigger between them, 1 call
```json
ec_edit {"label":"Spawns and mid trigger","ops":[
  {"op":"create","from":{"spawn":"blue"},"at":[0,0,-30],"key":"sp_b1","as":"$b"},
  {"op":"mirror","ids":["$b"],"mode":"rotate_180","swap_team":true,"center":[0,0,0]},
  {"op":"create","from":{"trigger":{"enter":"mid_entered"}},"at":[0,1,0],"key":"mid_trig","as":"$t"}],
 "guard":{"max_new_errors":0}}
```

