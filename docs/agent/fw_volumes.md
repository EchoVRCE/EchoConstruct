# Volumes: the Volume... menu

Every zone in Library > Gameplay is one volume kind. The agent lists them and places one as its tile places it.

- `{"k":"volume_kinds"}` lists each row: `key`, `label`, `base`, `offered`, `why` (a greyed row's reason, or what the row does), `evidence` (V, R or A) and `ingame` (the in-game check that confirms it). Only an `offered` row places.
- `create {from:{volume:{kind, half_size?, params?, points?}}, at}` places the row whose `key` is `kind` and returns the new objects. `params` are the starter's `{name, literal}` (the return zone's x, y and z; an object as `"actor:<nodeid>"`). `points` (world, 2 to 64) lay a push path. `half_size` (metres) sizes a Scripted, Path or from-scratch kind as it is placed.

Examples:
- `{"op":"create","from":{"volume":{"kind":"kill"}},"at":[0,0,0]}`
- `{"op":"create","from":{"volume":{"kind":"push_path","points":[[0,1,0],[10,1,0],[10,6,8]]}},"at":[0,1,0]}`
