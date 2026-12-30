# Scripting: starter and spec forms

Two ways to write a whole graph in one `ec_edit` graph entry, and a worked example. The graph ops and the rest are in `scripting`.

## Starter form
`{"graph":"g","starter":"<key>","params":{...}}` builds a mode template's graph as New graph from starter does (keys: catalog `mode_templates`). The entry may add `ops` after it; in `ops` it is `graph.from_starter {graph, starter, params?}`.

### Stat modifier starter
`{"graph":"g","starter":"stat_modifier","params":{"stat":"speed","trigger":"match start","value":1.2,"duration":30,"combination":0},"attach":"<player>"}` adds R15 Net Property Modifier Add, networked with a duration. `stat` is one of speed, damage dealt, damage resistance, healing, wraith, stun immunity, scan immunity, explosion immunity, disable objectives. `trigger` is `match start` (On Start), `on spawn` (On Event evt_cbt_player_respawn, the combat respawn event) or `on entering a combat land zone` (On Event evt_entered_combat_land, the land zone's enter event). Neither event is proven to reach the player's graph in game yet. Chassis and body stats live nowhere in data: scripts set them this way. Each stat is node 2's `modtype`, a symbol name from the engine's `CR15NetPropertyModifiersCS` table: `speed mod` (kSpeedModifier, read as a multiplier, default 1), `damage mod` (kDamageModifier, 1), `damage resistance` (kDamageResistance, 0), `heal mod` (kHealModifier, 1), `wraith`, `stun immunity`, `scan immunity`, `explosion immunity`, `disable objectives`. `combination` is the engine's EPropertyCombinationType (its values' meanings are not read yet). A networked Add with hasduration off is refused at check time (SCR.GRAPH.NETWORK_ADD_NO_DURATION): the game raises a script error for it.

### Gravity zone starter
Create a trigger with `enter` and `exit` events first, then `{"graph":"g","starter":"gravity_zone","params":{"enter":"<enter event 0x hash>","exit":"<exit event 0x hash>","x":0,"y":4,"z":0,"interval":0.1},"attach":"level_host"}`. While a player is inside, it sets their velocity to (x, y, z) every interval (y is up); leaving stops it and the game's gravity returns. No native gravity component exists; untested in game: tell the user to test with Play.

## Spec form
`{"graph":"g","spec":{"nodes":{"<key>":{type,at?,lit?}},"exec":[[from,exit?,to]],"data":[[from,out,to,in]]}}` names nodes by key; the reply's `ids` maps keys to node ids. Resubmit the whole spec with `"ids"` to edit: dropped keys are removed, kept nodes keep their ids, wires become exactly the listed ones.

## Worked example: 30 s after the launch, end the round, 2 calls
The launch is `nevt_new_round_started`, in arena and combat; arena sends it again after every goal, so the `round_timer` starter is the better round timer. `nevt_round_start` comes about 19 s earlier, repeats after goals and is never sent by combat.
`ec_read {"reads":[{"k":"script","op":"events","query":"new_round_started"},{"k":"script","op":"events","query":"force_end_round"}]}` gives the two hashes, then:
```json
ec_edit {"label":"Round timer","graphs":[{"graph":"round_timer","create":true,"attach":"level_host","ops":[
  {"op":"add_node","type":"OnEvent","lit":{"event":"0x07fdafd680ee3a56"},"as":"$on"},
  {"op":"add_node","type":"DelayNode","lit":{"time":30},"as":"$wait"},
  {"op":"add_node","type":"SendEventGlobalNode","lit":{"name":"0x6eb64549b82e85ae"},"as":"$end"},
  {"op":"connect_exec","from":"$on","exit":0,"to":"$wait"},
  {"op":"connect_exec","from":"$wait","exit":0,"to":"$end"}]}]}
```

The same graph in the spec form (a spec entry takes graph, spec, ids, attach and verify; no `create`):
```json
ec_edit {"label":"Round timer","graphs":[{"graph":"round_timer","attach":"level_host","spec":{"nodes":{
  "on":{"type":"OnEvent","lit":{"event":"0x07fdafd680ee3a56"}},"wait":{"type":"DelayNode","lit":{"time":30}},
  "end":{"type":"SendEventGlobalNode","lit":{"name":"0x6eb64549b82e85ae"}}},"exec":[["on","wait"],["wait","end"]]}}]}
```

## Stock scripts off, stock graph edits

- `stock_script.set {asset, on}` switches a stock script off (and back on) as the Level scripts panel does; `asset` is its asset key (0x<hex>).
- `stock_script.replace {asset, graph}` switches it off and runs the map's own script `graph` on its object instead.
- `stock_graph.set {asset, edits:[{kind, node, pin?, to?}]}` replaces the script's whole edit list (kind rewire|bypass|disable_branch|delete_node); `[]` removes every edit.
