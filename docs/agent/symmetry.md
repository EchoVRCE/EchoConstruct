# Playbook: symmetry

Two-team mirrors, N-way copies and turning a group about a point. Coordinates and rotations: the `spatial` topic.

## Turning and N-way copies

- Turn a group about a point, keeping its layout: `transform {ids, turn:{axis:"y", deg:120}, pivot:[x,y,z]}`
  (`pivot:"centroid"` is the mean of their positions; `turn` alone is degrees about +Y; any axis works).
- N-way copies: `mirror {ids, mode:"rotate", deg:120, count:2, center:[x,y,z]}` makes copy k turned k x deg about +Y
  through center (3-way lobbies: deg 120, count 2). Teams are untouched. `mode:"mirror"` with `plane:{point, normal}`
  reflects in any plane.

    {"op":"transform","ids":["a:3","a:4","a:5"],"turn":{"axis":"y","deg":120},"pivot":[0,0,0]}
    {"op":"mirror","ids":["a:7","a:8"],"mode":"rotate","deg":120,"count":2,"center":[0,0,0]}

## Two-team mirrors

- `rotate_180` (the default): a half-turn about the vertical axis through the centre. Exact for every mesh. The centre comes from the goals or team spawns; without them the op answers `E_NO_TEAM_AXIS`: pass `center:[x,y,z]`.
- `mirror` mode: a reflection; exact only for symmetric models, otherwise it falls back to rotate with a warning (`strict:true` makes it an error).
- `swap_team:true` (the default) puts each copy on the other team: a blue or orange spawn takes the other team's next free spawn id, a goal's or flag's team flips. Objects with no team are copied as they are and the result warns `W_NO_TEAM`; a full team answers `E_TEAM_FULL`.

## Worked example (two-team map, e.g. arena): a copy 6 m in front of the blue goal, mirrored, 1 call
```json
ec_edit {"label":"Blue ramp","ops":[
  {"op":"create","from":{"copy_of":"a:<ramp>"},"at":[0,0,-30],"key":"ramp_b","as":"$r"},
  {"op":"place","ids":["$r"],"near":[0,0,-36.04],"dist":6,"facing":[0,0,0],"snap":"surface","avoid_overlap":true},
  {"op":"mirror","ids":["$r"],"mode":"rotate_180","swap_team":true,"center":[0,0,0]}],
 "guard":{"max_residual_m":0.5}}
```
