# Doors and moving objects

An import places as a Static model (baked level geometry, Placement Static 1): a script cannot move it. Make it a door, a platform or a movable object with a prefab (below); the `door` starter is the older eased form.

## Prefabs: Door, Platform, Movable object
Prefabs are per-object recipes (`data/templates/prefabs/prefabs.tsv`; `ec_read {"k":"catalog","domain":"prefabs"}` lists each with its args).
- GUI: right-click the object (in the Scene list or the map), **Make it move**, then Slide, Rotate, Door (sliding), Platform (lift) or Allow scripts to move it.
- Agent: `{"op":"prefab.apply","id":"$door","prefab":"door"}` (or `ids`), with optional `args`: `{"op":"prefab.apply","ids":["$lift"],"prefab":"platform","args":{"offset":[0,4,0],"duration":3,"auto_close":5}}`. Events are a name or `"0x<hash>"`; a dry run returns the plan.
- Door: the stock mover rows (an imported Static model is made movable first, as below) and one `door_stock` graph per object on the level host: it opens on `open_on` (default round start) and closes on `close_on` or `also_close_on` (round restart and round reset), with the `door_open` guard and collision off while open. Platform: the same, solid while it moves. All in ONE undo step.
- Door that waits (`door_timed`): as Door, but it opens `open_after` seconds (default 10) after `open_on`. The round start event comes before the countdown, so a plain door is open before anyone gets there. No auto close.
- Ready to use, a gate with a door that opens when a player comes near: `{"op":"create","from":{"door":true},"at":[0,0,8]}` (Library > Gameplay > Sliding door). For `true` also `{"opens":"near","distance":4,"stays_open":3}`, `{"opens":"round_start","wait":10}` or `{"opens":"event","open_on":...,"close_on":...}`. `added`: gate, door, near's zone. Only a server that runs the map's scripts opens it for all at once.
- Values are per object: a given arg, else the object's own mover rows (offset and duration), else the default.
- Refusals (`E_TARGET`, nothing written): an object a graph already drives (`UI.PREFAB.ALREADY_DRIVEN`, naming the graph: change its triggers on the Animated mover card or with the script ops), an object that draws no model, one whose platform a stock script runs, a level with no script host (each `UI.PREFAB.*`), and the builders' `UI.MOVABLE.*`/`UI.MOVER.*`. An unknown event is `E_EVENT_UNKNOWN`.

## Make an imported model movable
- GUI: right-click it, **Make it move**, **Allow scripts to move it**.
- Agent: `{"op":"prefab.apply","id":"$door","prefab":"movable"}` (or `ids`; `model.movable` is the older alias). A new copy in the same edit: `{"op":"create","from":{"model":"door"},"at":[0,0,12],"as":"$d"},{"op":"prefab.apply","id":"$d.added","prefab":"movable"}`.
- From validation: a graph that shows, hides, moves or switches a Static import is VAL.SCRIPT.TARGET (it is fixed scenery: it doesn't move in the game, and its wall stays solid, on a server too) with `fix` `make_movable`: `{"op":"validate.fix","code":"VAL.SCRIPT.TARGET","intent":"export","id":"$door"}`, or **Let scripts move it** in Check map. One finding per graph: the fix takes all objects in its `ids`. VAL.SCRIPT.TARGET_GAME is the same for one of the game's own static models, which can't be made movable: put an imported model there.
- One undo step; the object keeps its id and nodeid, so graphs that name it still find it. It gets stock's moving arena-door rows: transform staticactor 0, an Instanced model (light group 256) with its culls and bounding sphere, a CPhysicsCR body taken from the model (component_flags 0x20, mass 1), so collision moves with it, and a CR15NetIdCR network id.
- Hiding takes only the picture away (`ShowModelNode`, or the model switched off by `EnableComponentNode`): the object stays solid. An object that should vanish also needs `EnableCollisionNode` right after it (`actor` the object, `model` `0x5b8cc538e22ad937` (ncaPhysics, the body's name), `enable` false; `statics`, `dynamics`, `affectqueries` true), and the same step with `enable` true where it comes back. The zone action Hide an object adds both.
- Refusals: `UI.MOVABLE.NOT_IMPORTED` (not an imported Static model), `UI.MOVABLE.ALREADY`.
- `validate` warns `VAL.MOVABLE.INCOMPLETE` when a moving imported model lacks the body or the net id.

## The door starter
Mint one relay event pair per door, then build the graph on the level host. With `"return":"full"` each mint answers
`ops[i].value.event`, the new event's hash: pass that, never `rad_hash(name)` (a minted hash is the project's own).
```
{"label":"Door events","return":"full","ops":[{"op":"event.mint","name":"door1_open"},{"op":"event.mint","name":"door1_close"}]}
{"label":"Door 1","graphs":[{"graph":"door1","starter":"door","attach":"level_host","params":{"object":"$door",
 "open_on":"nevt_round_start","close_on":"nevt_round_restart","open_relay":"<door1_open's event>","close_relay":"<door1_close's event>",
 "x":0,"y":0,"z":12,"open_x":0,"open_y":3,"open_z":0,"duration":2,"ease":1}}]}
```
- Event params take the event's name as the GUI and `script events` show it (`nevt_round_start`, `nevt_round_restart`; any case), a persisted "unnamed event #n", or `"0x<hash>"` as the exact reference. A name two events share is refused: pass its `"0x<hash>"`. A minted event: its name, or the hash its mint answered. Which event to trigger on, and Transform Set Position's inputs: `ec_docs {"topics":["door_reference"]}`.
- `x`,`y`,`z`: the object's closed (placed) position (`describe`). `open_*`: the offset when open. `duration` in seconds; `ease` 1 eases in and out, 0 is linear. `open_on`/`close_on`: any named event.

Scripted moves and round events: `ec_docs {"topics":["door_events"]}`.

