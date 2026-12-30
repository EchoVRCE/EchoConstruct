# Rulers and the player's view

View tools. None of them edits the level: no undo step, nothing in a save or an export.

## Rulers

A ruler is a named line between two points that stays in the viewport with its length, as Measure's **Keep** makes
one. Rulers are saved beside the project and come back when it is opened.

- List them: `ec_read {"k":"find","kinds":["ruler"],"fields":["name","length","from","to"]}`. Fields: `name`, `from`, `to`
  (positions in metres), `length`, `across` (level distance), `height` (difference in height), `kept`.
- Keep one: `{"op":"create","from":{"ruler":{"to":[4,1,2],"name":"Doorway"}},"at":[0,1,2]}`. `at` is one end, `to`
  the other. The reply's `added` holds its id, `ruler:<n>`.
- Rename or move one: `{"op":"set_fields","id":"ruler:2","kind":"ruler","fields":{"name":"Gap","to":[0,1,7]}}`.
  Pass `kind:"ruler"` with the id.
- Remove one: `{"op":"set_fields","id":"ruler:2","kind":"ruler","fields":{"kept":false}}`, or
  `{"op":"delete","ids":["ruler:2"]}`. A ruler is editor view state: removing it is not an undo step.

A ruler needs two different points. A level keeps up to 200.

## Player eyes

`{"op":"view.eyes","id":"a:12"}` moves the viewport camera to that spawn point, about 1.6 m up (a standing player's eyes),
looking the way the spawn faces, with a headset's field of view (about 90 degrees). Both numbers are approximate: estimates, not read from the game. Without `id`, each call visits the next
spawn point in level order. `{"op":"view.eyes","on":false}` goes back to the view from before. The reply holds
`spawn`, `eye`, `yaw_deg`, `fov_deg` and `approximate:true` (the eye height and field of view are estimates). It is a verb because there is no field to set: the camera is not an entity
of the level.

The player-size ghost (View, a player-size ghost under the pointer) follows the user's pointer and has no op: to judge
scale, read sizes and distances with an `ec_read` find, or keep a ruler.
