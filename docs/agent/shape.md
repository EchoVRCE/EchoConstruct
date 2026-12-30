# Shape: what an object is, how it collides, its faces

Which object this is, what shape it has, how it collides, and which of its triangles to cut. The fields are
`find`/`describe` fields; faces come from the `faces` read and the `face.split` op.

## Identity

Stock objects carry only a hash of their name. Every actor has:

- `name`: its authored or recovered name (empty when none resolves); `name_from` says which: authored, stock,
  name_symbol or generated.
- `label`: never empty: the name, else its kind plus the model or prefab it draws ("Static Mesh lobby_wall_c").
- `model`: the model asset it draws (`mdl:<hex>` when the name is unknown); `prefab`; `source` (prefab, else model):
  group by it to find every copy of the same piece.
- `shape` (computed; `describe {id}` shows it, or ask with `fields`): world `aabb`, oriented `obb`, `triangles`,
  `area`, `facing` (share of area up / down / side / slope), `looks` (floor-like, wall-like, ceiling-like, sloped or
  mixed) and the dominant `materials` by area.
- `requirements` (computed): its stock kind (the kind the stock census counts an object with its components as),
  the components every stock object of that kind carries, which of them it lacks, and any the editor cannot add.
  `add_component` adds the lacking ones; `catalog {"domain":"templates"}` lists every kind with its requirements.

Filters take `glob` (`*` and `?`, any case) on any text field:

    {"k":"find","kinds":["actor"],"filters":[{"field":"model","op":"glob","value":"*wall*"}],"fields":["label","source"]}
    {"k":"find","kinds":["actor"],"fields":["source"],"group_by":"value"}
    {"k":"describe","id":"a:12","kind":"actor"}

## Physics and collision

Details' Physics and Collision sections have their own ops (each a batch step, refusals as Details gives them):
- `physics.set {id|ids, fields}`: knobs bounciness, mass_override, mass, grip_break, grip_break_angle,
  returns_when_idle, idle_reset (null = the stock value; out of range refuses E_FIELD_RANGE) and grabbable.
- `collision.set {id|ids, preset?, stops?, custom?, surface?, shape?}` on imported or carried models: preset block_all,
  none, overlap_grabbable, players_pass, disc_only, teamed_players_only, blue_team_passes, orange_team_passes,
  shots_only; stops {blue_team, orange_team, no_team, disc, hands_and_shots}, all five true (stops) or false (passes),
  read back by the actor field `stops`; custom {flags, type_mask, exclusion};
  surface by its snake_case name; shape exact|convex|simplified (a split part: visible_faces|cut).

## Faces (below object level)

The `faces` read returns the triangles face mode edits, in world space: `{h, mesh_row, triangle, normal, facing, material,
area, centre}`. `facing` is up, down, side (within 30 degrees of horizontal) or slope. A box keeps triangles whose centre
is inside it; a ray returns the one face it hits (invisible markers do not stop it).

    {"k":"faces","box":{"center":[0,1,0],"half":[2,1,2]},"ids":["a:12"],"facing":"up","max":50}
    {"k":"faces","ray":{"from":[0,3,0],"dir":[0,-1,0]}}

`face.split` takes the same terms as a selector instead of `[mesh_row, triangle]` pairs, so one call cuts by region,
direction or material (`delete:true` deletes them). `seed` with `spread` repeats the face tool's buttons from one
triangle: `face` (the clicked face), `connected` (Select connected), `grow` (Grow 30 degrees), `material` (Select same
material). Every term given must hold.

    {"op":"face.split","id":"a:12","faces":{"box":{"center":[4,0.5,0],"half":[1,0.6,3]},"facing":[1,0,0],"within_deg":20},"delete":true}
    {"op":"face.split","id":"a:12","faces":{"seed":[0,4],"spread":"grow"}}

Slice on a plane (the face tool's Slice, with Keep the arrow's side / Keep the other side) is `face.split` with `plane`
instead of `faces`: `at` and `normal` in world space, `keep` `"front"` (the side the normal points into, the default) or
`"back"`. The rest of the model is cut away and capped (`caps:false` leaves it open); one undo step.

    {"op":"face.split","id":"a:12","plane":{"at":[4,1,0],"normal":[1,0,0],"keep":"back"}}
