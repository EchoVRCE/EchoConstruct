# Playbook: layout and building

Build and rebuild arrangements with keyed `layout` specs and the placement ops. A spec is idempotent: re-applying it edits only what changed, and its objects keep their keys across runs, saves, reopens and crash recovery.

## Starting points (the user picks; you cannot create a level)
| Start | Notes |
|---|---|
| Room blank (arena, social, combat, capture point, payload) | A closed stand-in box cut from a stock donor (arena: `mpl_arena_a`). |
| Open floor (true blank) | Only the mode's kits and core actors plus a 0.5 m floor slab and a new sun. |
| Copy of a stock level | Ships as a host copy so stock levels stay untouched. |
Parent and sibling layers show read-only in the Scene panel: you can't edit their objects.

## Must stay in every level
At least one spawn point, exactly one spectator camera, the core actors, and the mode's required objects (`ec_docs {"topics":["gamemodes"]}`).

## Building blocks
- Placed objects you can copy (`copy_of`), kind templates, spawns, triggers, teleports and land zones (`ec_docs {"topics":["objects"]}`).
- Custom props from imported models: `create {from:{model:"<name>"}, at}` (`{"k":"catalog","domain":"models"}` lists them). Kits, props and backdrops: in the editor's Library.

## Regions
`ec_read {"reads":[{"k":"space","queries":[{"q":"regions"}]}]}` gives the level box and, on two-team maps, the team halves and the team axis (from goals, else team spawns), bases, goals and mid. `{"q":"ascii_map"}` draws a small top-down map.

## The layout spec
```json
ec_edit {"label":"Cover pass","layout":{"spec_id":"cover","objects":[
   {"key":"c1","from":{"copy_of":"a:<n>"},"at":[4,0,-20],"yaw":15},
   {"key":"c2","from":{"copy_of":"a:<n>"},"at":[-4,0,-24],"yaw":-15}],
  "symmetry":{"mode":"rotate_180","center":[0,0,0]}},
 "guard":{"max_new_errors":0}}
```
- `spec_id` names the set; each object needs a `key`.
- `symmetry` `rotate_180` adds the half-turned copy of each object (exact for every mesh). It turns about the team axis from the goals or team spawns; a level without them answers `E_NO_TEAM_AXIS`, so pass `center` (the arena centre, `[0,0,0]` on stock arenas).
- Re-applying the same spec changes nothing; moving one object re-places only that one; `prune:true` deletes keys you dropped (dry-run that first).
- The whole spec is one Undo step.

## Placement ops (one call, several ops)
- `place {ids, at|near|between|on, dist, facing, snap:"surface", avoid_overlap}` puts objects by relation; `guard.max_residual_m` rolls back a placement that was not met.
- `array {id|ids, n, step}` makes a row of n counting the original: n-1 new copies along a step or a path.
- `scatter {from, box:{center,half}, n, min_spacing, seed}` fills a box deterministically (the same seed gives the same result).
- `mirror {ids, mode:"rotate_180", swap_team:true}` copies objects to the other team's side.
- `pose {ids, pos, yaw}` and `transform {ids, move, turn}` set or nudge transforms.
- `transform` scale: `scale` is absolute (`2` sets 2,2,2; it does not multiply), `scale_by` multiplies the current scale. A `pivot` (`[x,y,z]`, or `"center"`: the objects' mean position) goes with `turn`, `scale` or `scale_by`: positions turn and scale about it, so the scale change must be the same on x, y and z. Without one (or with `"origin"`) each object turns and scales in place.
- Children that are not targets follow their parent's move, turn and scale, as a gizmo drag does. An object's volume shapes (collision, triggers, a goal's scoring volumes) scale with it; a sphere or a line follows only an even scale, and validate flags an uneven one before Export.
- A goal's scoring area can also be sized directly: the Goal's `goalbox.half` (Scoring box half size) and its sphere radii, with `set_fields`.

## Worked example: six pieces of cover, mirrored, 2 calls
Call 1: `ec_read {"reads":[{"k":"space","queries":[{"q":"regions"}]},{"k":"scene","op":"find","where":{"name":"*cover*"},"limit":5}]}`.
Call 2 (`a:<n>` = a cover object from call 1; `$row.added` is both copies, `$row` alone would be the first):
```json
ec_edit {"label":"Cover row","ops":[
  {"op":"create","from":{"copy_of":"a:<n>"},"at":[0,0,-20],"as":"$c"},
  {"op":"array","id":"$c","n":3,"step":[4,0,0],"as":"$row"},
  {"op":"mirror","ids":["$c","$row.added"],"mode":"rotate_180","center":[0,0,0]}],
 "guard":{"max_new_errors":0,"expect":{"added":"6"}}}
```

